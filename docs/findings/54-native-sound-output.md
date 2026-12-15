# 54. Sound played by the port: output and XMA decoding, no fake Xbox

The game mixes its own sound. The last step, handing each mixed block to the
console, used to go through the SDK's emulated Xbox audio device. The port
now answers those calls itself and plays the blocks through SDL
(`src/audio/sound_out.*`, on by default; `--sound_out_native=false` = the
SDK's path, kept for comparisons). With this, the game's sound output makes
no calls to the emulated Xbox (the Xbox calls meter, findings/32, shows 0).

The XMA decoder, the emulated "sound chip" that unpacks the compressed
sounds, is replaced too (s.5): the game's sound makes no calls to the
emulated Xbox at all now.

## 1. How the game's sound reaches the speakers

Radical's audio engine plays every sound through Microsoft's XAudio library,
statically linked into `default.xex` (code around `0x82470000-0x82490000`).
XAudio mixes everything into one block at a time:

| | |
|---|---|
| block | 256 samples per channel = 5.33 ms |
| channels | 6 (5.1), XAudio's order: front left, front right, centre, LFE, back left, back right |
| rate | 48 kHz |
| samples | 32-bit floats, big-endian, **planar** (all 256 of channel 0, then channel 1, ...) |

XAudio's render-driver object (vtables `0x8201BCAC` / `0x8201BC90`) talks
to the console through kernel calls, each made from exactly one instruction:

| Call | Instruction | In | Registers |
|---|---|---|---|
| `XAudioRegisterRenderDriverClient` | `0x824817C4` | `sub_82481768` | r3 = {callback, argument}, r4 = where the handle goes |
| `XAudioSubmitRenderDriverFrame` | `0x824819F0` | `sub_824819A8` | r3 = handle, r4 = the block |
| `XAudioUnregisterRenderDriverClient` | `0x82481794` | `sub_82481768` (re-register) | r3 = handle |
| same | `0x8248190C` | `sub_82481890` (destructor) | r3 = handle |
| `XAudioGetVoiceCategoryVolumeChangeMask` | `0x8247F0C0` | `sub_8247F088` (before every block) | r3 = handle, r4 = mask out |
| `XAudioGetVoiceCategoryVolume` | `0x8247F0F0` | same, per set mask bit | r3 = category, r4 = float out |

The console calls the registered callback (`0x82485A50` in this game) every
time it wants another block; XAudio mixes and submits it. The callback gets
a pointer to its argument, not the argument itself.

The kernel exports are called directly from these instructions, so there's
no game function to override at the boundary: midasm hooks (manifest
"SOUND OUT") run our code right before each call and jump over it.

## 2. What the port does

* A guest thread of ours, **Sound Out**, runs the game's callback whenever
  the speakers have room for another block: a *credit*. It must be a guest
  thread because the callback is game code (`XHostThread`, as the SDK's
  "Audio Worker").
* The submit hook copies the block into a queue, already byte-swapped.
* SDL's device callback takes blocks from the queue, converts them for the
  device and gives a credit back. With no block ready it plays a block of
  silence: a **gap** (the log says how many per minute).
* 8 credits by default (`--sound_out_buffer_blocks`, 3-32) = up to 43 ms on
  the way, the SDK's own default.
* The category-volume questions are answered "nothing changed" and 1.0,
  like the SDK (consoles had dashboard volume categories; a PC has none).

The first version reproduces the SDK's output stage on purpose, so the
sound doesn't change in this step:

* The device is opened the same way: 5.1 is asked for first, and only a
  device that then reports 1-2 channels gets a stereo fold done by us (ITU
  weights, as the SDK). On a PipeWire "Analog Stereo" output the opened
  device reports 6 channels, so the 5.1 block goes out as is and the
  **system** folds it to stereo. Asking the default device before opening
  says 2, and doing our own fold there made the front channels about 6 dB
  louder: noticed in the first test run and changed back.
* Same clamp to -1..1.

## 3. Checks

* Same save, one minute each path, the mixed blocks dumped
  (`--debug_audio_dump`): equal length (31.1 s for the same stretch) and
  equal loudness per channel.
* A minute of play: 11,253 blocks played (real time is 11,250), 2-3 gaps,
  around the level load.
* Xbox calls meter: `XAudioRegister/Submit/Unregister`, the volume calls:
  0 (the SDK path: 187 submits and 187 volume questions per second).

## 4. Next: the XMA decoder

The compressed sounds (XMA, the 360's hardware format) are unpacked by the
SDK's emulation of the console's decoder chip, which runs on its own thread
with its own timing. The game reaches it only through the XMA helper library
(`0x8247D4D8-0x8247E540`, findings/04). Both earlier audio bugs were in that
emulation (findings/04: a one-block-late decoder hung the loading screen;
findings/19: 5.1 cutscene dialogue cut after 3.4 s).

Who uses the chip (2026-10-31, a temporary counter on the context
allocator `sub_8247D4F0` during a minute of play): **only Radical's own
sound objects**. Every context came from `sub_8234BE88` (call at
`0x8234C090`). XAudio's own XMA voice code (`sub_824894E8`, `sub_82489B90`,
`sub_8248AC28`) never ran: XAudio only mixes PCM. Radical's sound object
unpacks a sound into its own 8192-sample rings through the context
(findings/04 step 3: `0x8234C220` feeds input, `0x8234C398` pulls output,
`0x8234C580` fills N samples, `0x8234C740` seeks / skips the lead-in,
`0x8234C8A8` reads N bytes; destructor `sub_8234BC58`).

So the native cut is that object: its methods rewritten to decode the
sound's XMA data with a software decoder straight into the same rings, with
no context, no lock / kick registers and no chip emulation at all.

## 5. The XMA decoder: Radical's stream, decoded in software

`src/audio/xma_native.cpp` (glue to the game's object) +
`src/audio/xma_stream.{h,cpp}` (the decoder core: blocks in, PCM out, no
guest memory). On by default; `--xma_native=false` = the game's own code
and the SDK's chip emulation (read when each sound object is created).

The object, `audio::hal::hw::XmaDecoder` (vtable `0x8200A9E8`, a `Stream`
whose Read hands out 16-bit PCM, a filter over an `RsdFileStream`), decoded
with Ghidra:

| Method | Function | Does |
|---|---|---|
| constructor | `sub_8234BE88` | reads the 12-byte size header + XMA header H + seek table from the inner stream; allocates 2 input buffers (physical), the rings, **creates the chip context** at `0x8234C090` |
| destructor | `sub_8234BC58` | frees rings, input buffers, releases the context (`sub_8247D6F0`) |
| Read (slot 6) | `sub_8234C8A8` | seek if pending, frames = bytes / (2 x channels), clamped to the sound's end; fill |
| fill | `sub_8234C580` | loop: pull, feed, copy each stream's ring into the caller's buffer (stream k at channel `2k`), else busy-wait 50 us |
| feed | `sub_8234C220` | when the context has a free input buffer: read the next block (inner Read) and hand it to the context |
| pull | `sub_8234C398` | copy what the chip decoded into the rings |
| seek | `sub_8234C740` | seek table (`sub_8234BDC8`): block + frames into it; reset the context, move the inner stream, read and discard those frames |

Object fields: `+0x04` inner stream (slot 5 Seek, slot 6 Read), `+0x08` seek
table (u32 per block = sample count at its end), `+0x14` H, `+0x1C` data
size, `+0x24` data offset, `+0x28` input buffers, `+0x30` next buffer,
`+0x38` bytes fed, `+0x3C` rings (0x18 per stream: buffer of 8192 frames of
big-endian int16, frames written, write position, frames read, read
position), `+0x40` position, `+0x44` total channels, `+0x48` seek pending.
H: `+1` streams, `+4` lead-in frames (384), `+8` end frame, `+0x0C` rate,
`+0x18` block size (64 KB), `+0x24` seek table entries, `+0x28 + 4k`
channels of stream k. The `.rsd` file has the same 12-byte sizes + H + table
at `0x800`.

What changed: the constructor no longer creates a context (midasm hook
`CrashMomXmaNoContext`, jumping over the call); feed does nothing (pull reads
blocks itself through the inner stream exactly when a stream needs one);
pull decodes with FFmpeg's single-frame XMA decoder (the one the SDK's chip
emulation uses) straight into the rings; seek restarts our decoder at the
block and drops the frames before the target. Read and fill stay the game's.

The format, as the core walks it: 64 KB blocks of 2048-byte packets; each
block starts every stream afresh, stream k's first packet is packet k, a
packet's skip count says how many packets of other streams follow; a
stream's payloads form a bit stream of frames (15-bit length, the frame,
its last bit = "another frame starts in this packet", else the next frame
starts at the next packet's first-frame offset); 512 samples per frame,
the decoder's output 192 samples ahead of the stream's numbering
(realigned with a carry; 192 samples of silence at the very end, as the
SDK). The decoder needs the file's exact rate (e.g. 47,994 Hz for a 48 kHz
cutscene track): rounding it to the chip's four rates changed 12 of 97
sounds.

Checks:

* Every sound object's output captured (a temporary hook on Read, one file
  per object) with our decoder and with the SDK's chip, same save: 171 of
  171 sounds bit-identical (incl. 3-minute music streams); a second save
  with a cutscene: 182 of 182. Later runs pick random sound variants
  (another grunt of the same length), so runs are compared as sets: the
  pairs that differ are different sounds (correlation ~0).
* 5.1 cutscene tracks (3 streams; no test save reaches one quickly):
  `tools/xma_test` decodes an `.rsd` with the core outside the game; against
  the system FFmpeg's full XMA2 decoder (the file's data wrapped in an
  `XMA2WAVEFORMATEX` RIFF), two cutscene tracks, all 3 streams, whole
  length: the same sound, 1-4 units apart at most on a 32,767 scale (float
  rounding between FFmpeg versions), aligned by the 384-frame lead-in.
* 3 minutes of play: no errors, no stalls; the Xbox calls meter shows 0
  `XMACreateContext` / `XMAReleaseContext` (the SDK path: ~170 a minute).

```bash
cmake --build --preset linux-amd64-relwithdebinfo --target xma_test
out/build/linux-amd64-relwithdebinfo/xma_test <file.rsd> <scratch>/out   # -> out_s<k>.raw
```

Game data (extracted `.rsd` files, decoded audio) stays out of the repo.

## 6. A latent bug in the original: writing past a ring's end

The game's pull (`sub_8234C398`) takes the room in a ring as 8192 frames
whenever the ring is **empty**, wherever its write position is. With the
write position at 7000 and 2000 frames ready on the chip, it copies frames
7000-9000: about 800 frames past the end of the ring's heap block, and the
reader later finds stale samples at 0-800. It needs an empty ring and more
ready frames than are left before the ring's end; in the A/B runs above it
never happened (the SDK's outputs match ours exactly, and ours can't do it).
On the console the chip's small output buffer made it rarer still.

It is a candidate for the audio-heap damage seen once in a playtest (a crash
freeing a sound object's buffers right after a music change: the next heap
chunk's header overwritten), not a proven cause. The port's pull counts the
free space up to the ring's end, so the overwrite can't happen any more.

## 7. Output device and speakers (Options -> Audio)

With the output stage the port's own, two rows under an **Output** heading
in Options -> Audio choose where and how the sound plays. Both switch live:
the device is closed and opened again (well under a second; the game's
mixer just waits) and kept in `user/settings.toml`.

| Row | Setting | Values |
|---|---|---|
| Output Device | `sound_device` (a device name, empty = default) | **System Default** (SDL's default device, which follows the system when it switches, e.g. headphones plugged in) or any connected playback device, by name |
| Speakers | `sound_speakers` 0-4 | **Automatic**, Stereo, Headphones, 5.1 Surround, 7.1 Surround |

What each speaker layout sends:

* **Automatic** (the default): unchanged from s.2. 5.1 is asked for and
  handed over as is; the system (SDL, PipeWire, Windows) fits it to the
  speakers. Only a device that reports 1-2 channels once opened gets the
  port's stereo mix.
* **Stereo**: 2 channels, the port's own fold (ITU-R BS.775): front left /
  right at full level, centre and surround at -3 dB, LFE left out (it only
  repeats the low end of the other channels). Full level, so it is as loud
  as a system's own fold; a peak over full scale goes through a soft knee
  (untouched below 0.8, `tanh` above) instead of a flat cut.
* **Headphones**: the stereo mix + crossfeed. On speakers each ear also
  hears the other speaker, a little later and duller; on headphones a sound
  panned hard to one side sits inside one ear. Each side, low-passed at
  700 Hz (one-pole), 6 dB down and 0.3 ms (14 samples) late, is added to
  the other side, then the level is brought down to 0.8 so the added low end
  doesn't make it louder (the Bauer / bs2b recipe, simplified).
* **5.1 Surround**: 6 channels in SDL's 5.1 order (the same as XAudio's). A
  device with fewer channels gets SDL's own fold.
* **7.1 Surround**: 8 channels (SDL's order FL FR FC LFE BL BR SL SR). The
  game's surround pair plays on both the side and the back pair, each at
  -3 dB (same total power), so no pair is silent.

The device list is read each time the row is shown (`SDL_GetAudioPlaybackDevices`);
the value box gets a short name (controller filler and the vendor before a
`/` dropped, 16 letters), the card under the rows the full one. A chosen
device that isn't connected keeps its place as "Not Connected", and the
sound plays on the system default meanwhile (a warning in the log).

**Watchdog**: a device opened by name that's unplugged stops asking for
sound, and SDL doesn't move it to another device. When no block has been
taken for 2 s with every credit out, the Sound Out thread opens the device
again: by name if it's back, else the system default. With no device at all
it tries every 10 s, quietly.

Checks (test copy, console-driven Options): each layout switched live in a
running level (the log's `Sound out: playing on ...` line shows 2 / 6 / 8
channels sent), another device chosen and back, a launch with a device
name that doesn't exist (warning, then the default; Headphones for a minute:
11,256 blocks, 0 gaps). The layouts' sound itself still needs ears: on
headphones, Headphones should keep hard-panned sounds from sitting inside
one ear.

## 8. Movie volume

The Bink movies (the boot intros, the story cartoons) never followed the
Music, Dialogue or SFX volume: they don't play through Radical's buses.
Radical's movie player `PlayerBink` (vtable `0x8201609C`, found with
`tools/rtti_vtables.py`) gives Bink its own volume:

| Slot | Function | What it does |
|---|---|---|
| 6 | `sub_82428E58` | open: picks the audio tracks (count `+0xD8`, ids `+0xDC`), then calls slot 11 with `+32` |
| 8 | `sub_82428FA8` | close: `BinkClose` of the handle at `+0x1C`, which becomes 0 |
| 11 | `sub_82428908` | SetVolume(f1): stores f1 at `+32`, then `BinkSetVolume(handle, track, int(f1 x f1 x 65536))` (`sub_824BE190`, called from here only) for each track |

The movie screen calls slot 11 every frame while a movie plays (0.9 in the
boot movies, measured), always with the designer's value.

The port (`options/global_options.cpp`, setting `volume_movies`, **Options ->
Audio -> Movies**, 0-5 stars, default 3 like the others): a handler on slot 11
(the renderer interceptor already wraps every `PlayerBink` method) multiplies
f1 by the square root of stars x 0.2, so the sound itself (f1 squared) ends
at stars x 0.2 of the original. The player keeps the game's own value at
`+32`, so the next call isn't scaled twice. A change in Options reaches a
playing movie at once (slot 11 is called again for the last player, unless
it was closed). Log: "Movies: volume 0.697 (the game's 0.900, 3 stars)" when
the value changes. Checked by the log on the boot movies; the loudness itself
by ear.

## 9. Movie audio split by track (2026-12-15)

The Movies volume row is gone: a movie's sound now follows the game's own
sliders. Every movie has four audio tracks (found for the voice-language work,
findings/49): ids 0 / 2 / 3 are the surround mix (front, LFE, back) holding the
music AND the sound effects premixed, and one dialogue track (1 = English,
4-13 the other languages). Music and effects share those tracks, so they can't
be set apart; the split is Music stars -> tracks 0 / 2 / 3, Dialogue stars ->
the dialogue track.

`PlayerBink::SetVolume` (`sub_82428908`) is replaced by the handler from
section 8: it keeps the game's f1 at +32 like the original, then for each id in
the track list (+0xD8 count, +0xDC ids) calls `BinkSetVolume` (`sub_824BE190`,
r3 = handle +0x1C, r4 = track, r5 = volume) with the original's
`int(f1 * f1 * 65536)` (65536 = the float at 0x82016088) times that track's
share (stars x 0.2). The log line "Movies: track volumes" lists id=volume per
track when they change. `volume_movies` stays defined (old settings files still
load) but is no longer read.
