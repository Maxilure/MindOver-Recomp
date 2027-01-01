# 72. Online co-op synchronization

Two games can agree on the attack, disagree about contact and still end up
showing the same health. This investigation separates those observations.
It covers the state synchronization branch, two local Linux processes and
players on foot. No change to online gameplay or the wire format.

## 1. What the logs measure

* An owner's body state entry (`sub_820C1578` or `sub_820C1BB8`) queues
  message 14. Match by player, body and sequence number, including repeated
  entries into the same state. Record receipt inside
  `action_sync::OnReceive` and compare with the resulting node and variant
  in `ForceState` during `sub_820C1170`. The existing sent and applied lines
  alone cannot distinguish loss in transit from a skipped entry.
* The damage handler (`sub_82132FF8`, `src/gameplay/game_mods.cpp`) prints
  at most one Hits line per pair per 250 ms. It covers several message
  subtypes. A line precedes the final decision. Count negative hitpoint
  requests separately at `sub_821349E0` in `src/cheats/cheats.cpp`, classify
  the victim as local or a copy, and check the health on both processes.
* `state_sync::SyncCheckLocked` compares the copy with the newest received
  position. Its normal warning requires a difference over 3 units for a
  second or a sustained co-op state mismatch. A short contact can differ
  without triggering a warning. Sample every update and compare with the
  owner's timestamped outgoing positions as well.

## 2. Test procedure and wrong turns

Use independent game installations with copied controls, saves and settings.
Start both near the same Wumpa Island spawn with online tracing, wait for
both loads and the initial grace period, then have the guest leave mask
form. Verify both players are on foot on both screens. The console records
positions with `track` and plays the same local controller recording with
`replay`. Controller 1 is routed to the local online slot after replay.
Compare log times only on a shared clock.

The first location near z = -291 let a player fall and return as a mask.
Its 14 state 999 entries produced no ordinary body applications. Masks
have a separate path in `mask_sync.cpp`. Counting these as lost attacks
would be wrong. A second setup with the players side by side showed 53 of
53 body entries applied across both directions but no contact. Place the
first attacker at (364, 3.8, -278) and the defender at (364, 3.8, -276.3)
on **both** processes, allow one second to settle and check facing. Moving
a body with `goto` does not reset its facing. Use the first trial after
loading for the contact comparison.

## 3. Contact versus actual damage

The first 13 s recording starts with eight light presses 330 ms apart,
then includes charged attacks, jumps, spin and movement reversals. Each
row is one run. Rates are requested caps, not guaranteed frame rates.
Requests are sums in HP, expressed as positive amounts of damage.

| Host / guest fps cap | Attacker | Body entries applied / sent | Damage requested on attacker PC | Damage on defender PC | Final defender HP on both |
|---|---|---:|---:|---:|---:|
| 60 / 30 | P1 | 29 / 29 | 11 | 10 | 80 |
| 30 / 60 | P2 | 27 / 27 | 14 | 14 | 76 |
| 120 / 30 | P1 | 29 / 29 | 8 | 9 | 81 |
| 60 / 60 | P1 | 27 / 27 | 9 | 8 | 82 |

All 112 attacker entries in these four windows arrived and were applied.
In the 60 / 30 run both logs showed six Hits lines. The actual negative
requests were 1, 1, 2, 3, 1, 1, 2 against the copy and 1, 2, 3, 1, 1, 2
against the local defender. Node 358, sequence 4, was received and applied
on the defender's PC. The second one-point request about 0.91 s into the
replay occurred only on the attacker’s PC. At equal caps the same one-point
difference occurred. At the higher host cap the difference reversed. The
120 cap run achieved roughly 84–88 host fps during the first exchange.

Each machine evaluates contact locally. For player versus player, the
defender owns health. Damage on a copy is temporary, limited to leave at
least 1 HP, and corrected from the owner's snapshot. Message 9 sends
certain enemy hits, not player-versus-player contacts. Message 11 is for
guest damage to world entities. Replaying one more damage delta on the
defender would double count shared contacts. These tests establish where
the results diverge. They do not establish whether collision geometry,
the active attack frame or a hurt-state condition decided each miss.

## 4. Two state changes between frames

A second recording alternated directions and attacks on both PCs for 15 s.
At host 30 / guest 60, P2 sent 41 body entries. All 41 arrived. The host
applied 39. Sequences 59 and 60 (Ground 316 then Heavy Windup 429) were
sent 16 ms apart and received in the same millisecond. The copy entered
429 on its next update. Sequences 79 and 80 repeated the pattern 14 ms
apart. P1 in the other direction applied 43 of 43. At caps 120 / 30 the
faster host's copy on the guest skipped two more 316 entries (12 and 11 ms).

`src/net/action_sync.cpp` holds one `Wanted` per player and body. A newer
entry replaces the previous one before the tree reads it. This explains
the missing intermediate Ground entries in these runs. It does not prove
that every skipped state needs to play. A queue that plays only one entry
per frame can fall behind, and forcing stale transitions during a mask or
mount change can affect the wrong body. Identify which entries have
lasting effects before changing that policy.

## 5. Motion and timing

`state_sync.cpp` sends a snapshot when a controller poll finds that the
configured interval has elapsed. It sets the last send time to that poll.
A 60 Hz setting therefore does not promise 60 packets per second. In the
60 / 30 contact trial the host sent 591 snapshots in 13 s (45.5 Hz), all
received at 379 distinct millisecond timestamps. Each network poll gives
its packets the same receive time. The interpolation target is 25 ms
behind receive time, with up to 140 ms of extrapolation. Grounded copies
also blend toward that target. Fight-tree entries take effect at the next
eligible update on a separate schedule.

For each copy sample, linearly interpolate the owner's sent positions on
the shared log clock. Compare at the same time, then find the constant
offset minimizing mean squared position error over the recording. The
offset is an estimate of motion delay, including sampling and smoothing.
It is not a network round-trip measurement or proof of what caused a miss.

| Recording | Caps host / guest | Body | Fitted delay | 95th percentile same-time distance |
|---|---|---|---:|---:|
| First contact | 60 / 60 | P1 | 32 ms | 0.315 units |
| First contact | 120 / 30 | P1 | 54 ms | 0.560 units |
| Simultaneous reversals | 60 / 60 | P1 / P2 | 31 / 28 ms | 0.430 / 0.420 units |
| Simultaneous reversals | 120 / 30 | P1 / P2 | 44 / 32 ms | 0.733 / 0.442 units |

At 60 / 60 both bodies applied all 43 entries each in the simultaneous
trial. None of the four contact runs raised the one-second drift warning.
The 95th percentile is over an entire recording, not just the hit frames.

## 6. Reliable messages can leave a hole

This is a separate failure mode from section 4. In `udp_transport.cpp`,
`Poll` acknowledges the newest reliable sequence observed. The sender
retires all pending messages through that sequence. Receiving 3 before 2
therefore acknowledges 2 implicitly. A late 2 fails the newer-than test.

An offline test compiled the current `SeqNewer`, receive decision and
pending-queue removal code with synthetic sequence numbers. It modelled
the contiguous offset check in `session_start::OnReceive`. A 20,205-byte
save uses 21 chunks at 1,000 bytes per chunk. For each case, send the
prefix below, then 4 through 21, then retry any pending messages.

| Prefix | Delivered | Contiguous chunks accepted | Pending |
|---|---:|---:|---:|
| 1, 2, 3 | 21 | 21 | 0 |
| 1, 2, 2, 3 | 21 | 21 | 0 |
| 1, 3 | 20 | 1 | 0 |
| 1, 3, 2 | 20 | 1 | 0 |

The receiver requires `offset == g_have`. A missing middle chunk can leave
the guest waiting for the rest of the file with no retry pending. This was
an offline logic test. Section 8 reproduces the failure in a live transfer.

## 7. Follow-up experiments

1. **Contact.** Trace the active attack frame, collision decision, victim
   reaction and HP together for the second light strike. Test a single
   confirmation from the defender keyed to the attack and individual
   contact. Keep the defender's menu and friendly-fire checks. A move can
   hit more than once. Verify each legitimate hit once, including repeated
   hits and rejected contacts, before changing combo or reaction handling.
2. **Delivery.** Test a contiguous acknowledgement with a bounded reorder
   buffer, retransmission of gaps and duplicate suppression. Include loss
   of the first packet, lost acknowledgements, sequence wrap and reconnects.
   Verify a complete save byte for byte on disposable copies. Avoid delaying
   fresh motion snapshots behind a missing file chunk.
3. **Movement.** Compare timing based on owner simulation ticks with the
   current receive-time sampling. Record pose and actions on the same
   timeline. Retest paired frame rates, including a slower receiver.
4. **World and lifecycle.** Verify that a replacement player in a reused
   slot can start a new action sequence. The roster clears the remote slot
   while action state has its own lifetime. Check the heavy-prop report
   against actual destruction on the host, since `world_sync::AfterHitpointsChange`
   sends death at zero HP. Check challenge starts against the shared movie
   exit. None of these three reports was reproduced in this test.

These checks used real-time replays on loopback. Timing varied across
runs. The table is a set of reproductions, not an error rate or evidence
that frame cap alone caused the difference. Separate computers, Windows,
WAN conditions, players 3–4, ridden titans and real packet loss remain open.

## 8. Save transfer under controlled UDP loss

Two Linux game processes on the same machine ran on separate copies of the
save directory. The guest started with an empty save directory. In the
control run its temporary session save matched all 20,205 bytes on the host.
In a second run a test shim dropped the first send of the chunk at offset
1,000. The players stayed connected and the guest continued receiving world
snapshots. The guest's start status stayed at 1,000 of 20,205 bytes over
the observation window. It had no session save to load.

A C++ harness compiled the transport and injected the loss or reordering at
its send call. The two sockets were bound to loopback. With the current
transport, dropping the first or second of 21 chunks left 0 or 1 contiguous
chunks and no retransmission. Putting the third ahead of the second left
one contiguous chunk. Dropping the last chunk did recover because no later
ACK covered it. Losing the first ACK also recovered through a later ACK.

An experimental receiver buffers up to 32 future sequence numbers per peer
and acknowledges only through the end of the contiguous sequence. When the
timer fires, the sender retries its oldest unacknowledged datagram first.
In the 21-chunk test this recovered every transfer, with 22 data sends in
each loss or reordering case. A receiver that accepted only the exact next
sequence without buffering needed 41–42 sends for early loss. The
unreliable snapshot sent alongside each transfer arrived on the first poll
in all three versions. The prototype was tested in the harness. Production
integration still needs wraparound, a bounded send window, multiple
consecutive losses, and compatibility checks with the old wire behavior.

## 9. Reusing a player slot retains the old action counter

The host stayed in the level for two guest departure tests. In the first,
the same guest process left and rejoined. The owner's action numbers
continued at 37 after the host last accepted 36. The host applied the
rejoined player's new states.

In the second, a fresh game process replaced the departing guest in P2.
The host's last accepted P2 body sequence was 37. The second guest's
sequences 1 through 36 arrived and all were rejected. P2 was visible on foot
and the position continued to update. The action log had no newly applied
P2 state for that interval.

The roster paths clear `RemoteSlot`, while `action_sync::OnReceive` uses
the independent `g_wanted[slot][body]` to reject old sequences.
`action_sync::Reset` clears that array on a whole-session leave. Releasing
a remote slot on the host does not call it. A slot release needs to
invalidate cached state on the host and remaining guests before the
replacement's first action. Mask and titan messages also compare
per-slot sequences and should be covered in a replacement test. The tests
here used an orderly leave followed by a reconnect. A timeout or reconnect
while old packets are in flight remains untested.

## 10. World entities and area boundaries

During the same-process reconnect baseline, the guest made one damage
request for an ordinary entity (ID 23 in that session). The host applied
the damage, sent a death at zero HP, and the guest received it. Both peers
reported a mojo total of 11 before the guest left. This exercises one
shared entity and pickup path. Heavy props and challenge-generated
entities still need their own tests.

A separate run loaded a save with P1 riding a Ratcicle. Both peers reported
62/70 HP and the same mount. After a short movement sequence their latest
reported positions were within 0.008 world units. This did not exercise
mounting, dismounting or passing a titan between players.

In a separate two-peer run, the copied house fixture opened an intro movie.
Both test controllers advanced the movie. P1 walked out of the house and
the guest applied the host's destination (level 1, entry 1). Both peers
reported transition epoch 1 and the same two player positions after loading.
The guest bound all 28 entities advertised by the host in the new area.
The initial house-route attempts did not reach the exit. One reused a save
slot whose current contents were from another area. The other followed an
old movement sequence from a different spawn.

On a normal area change, `session_sync` resets the world and enemy input
tables. `world_sync::Reset` restarts entity IDs at one, while the enemy
action table in `action_sync` retains entries indexed by those IDs.
`EnemyDriving` checks whether an entry exists and does not check its age
or level. This permits an old action to match a newly bound entity before
its first action packet arrives. A focused follow-up should trace the
entity ID, level and fight tree node during the first snapshots after a
transition. This is a source finding without an observed wrong animation.

## 11. Ordered delivery and slot release

The transport now uses cumulative ACKs for contiguous sequences. Each peer
keeps at most 32 sent packets in flight and can hold reordered payloads
within that window. Acknowledgements outside the sent window are ignored.
The sender retries the oldest unacknowledged packet. Receiving it releases
any already-buffered successors in sequence, so save chunks reach
`session_start` in offset order. Unreliable snapshots still bypass the
window. The session requires protocol 4, since older receivers ACK past
gaps and can process forwarded actions ahead of roster updates.

The host's departure and kick paths and the guests' roster update now
retire the remote slot through the same cleanup function. It clears the
last received and last applied sequence for both player and titan bodies,
and clears the old slot's mask, titan, and temporary animation hold state.
The other slots retain their state. The host's ordered stream delivers the
roster change before actions forwarded from the new occupant.

The Linux socket regression recovered all payloads under first, middle and
last packet loss, a lost ACK, reordered delivery, and two gaps. It also
tested an 80-packet burst, sequenced delivery across wrap from 65535 to 1,
and independent snapshot delivery while a gap was open.

The normal Linux build was also run in two isolated processes on workspace
1. The guest started with an empty save directory. It received all 20,205
bytes in both the control and the dropped-chunk run. The temporary session
save matched the host file byte for byte. After the dropped chunk, the
guest finished the startup movies and entered gameplay from the recovered
session save using the standard main-menu load path.

For slot reuse, the host last applied sequence 37 from the first P2. That
player left and a fresh process took P2 while the host stayed in the level.
The host applied 32 matching states from the replacement at or below 37,
including attack states 350 and 358 at sequences 11 and 12. This check
covered two processes on Linux loopback. Windows, WAN latency, and a third
observer during replacement were not tested.

## 12. Partner contacts use the defender's result

A second 60 / 60 localhost trace logged the native damage message and the
hitpoint call separately during the same light-attack recording. The
first swing (state 350) sent its damage message on both machines. On the
second swing, the attacker entered state 358 variant 403 and the defender
entered the same copied state 13 ms later. Only the attacker's simulation
sent the type 12 / subtype 0 damage message against its copy of P2. It
requested a one-point change. No corresponding message reached the
defender's damageable. Both machines routed their other contacts through
the same behaviour dispatch (return address `0x82103D38`) and damage
change (return address `0x821334DC`). The mismatch therefore occurred
before the health routine and before the defender's friendly-fire or
menu checks. Attack state replication does not reproduce every collision
against independently updated bodies. In the earlier tracked 60 / 60 run,
the nearest pose samples to the disputed strike differed as well. The
attacker measured about 1.01 units to its copy of the defender in the XZ
plane. At the equivalent elapsed time in the defender's playback of the
same attack state, the distance to its copy of the attacker was about 1.30
units. The exact overlap or timing check that omitted the second contact
was not isolated.

`sub_82132FF8` now processes a partner hit only on the PC that owns the
defender. On that PC, the normal hit message runs through the game's
guard, reactions, damage and combo logic, subject to the existing
friendly-fire and menu checks. A contact against a copy is dropped before
any predicted damage, stagger or combo change. The defender's usual
fight-tree messages carry the hurt state (941 in the on-foot test) and
its snapshots carry the health. Each game shows the same result without
sending a second damage delta or deduplicating by attack number. This
preserves repeat hits from one attack. Enemy and offline hits keep their
existing paths. Protocol 5 requires both peers to follow the new rule.
(Since section 24.4 a contact against a copy is played for show, and either
of the two PCs may report it.)

The completed Linux loopback suite used disposable saves on workspace 1.
At caps 60 / 60 with the host attacking and 30 / 60 with the guest
attacking, each final run recorded five native hurt reactions and eight
damage on the defender. All five numbered hurt states played on the
other machine in each run, and both copies agreed on 82/90 HP. Friendly
fire disabled and the defender in Pause both rejected native contact
messages and left the defender at 90/90 HP on both machines.

An early reverse-direction test had no confirmed hits because the target
was behind the guest when it came out of mask form. The replay fixture
now places the defender using the attacker's current heading. A pause
trial also began while P2 was still a mask. The test now requires P2 to
be on foot before placing the actors. The suite exercises two players
on foot. Ridden titans, three or four players, Windows and WAN conditions
remain untested for this change.

## 13. Replay multiple player states in order

The overwrite in section 4 occurred after the transport had delivered both
packets. `action_sync::OnReceive` now queues the received player states per
slot and body. It retains the newest sequence separately for duplicate
suppression and for deciding whether a remote tree is driven. At
`sub_820C1170` the replica drains the queue in sequence, using the
game's original enter and exit actions for each entry. It then runs one
regular tree update. A brief state can run its enter and exit actions
within that update without occupying its own rendered frame. This avoids
extending a short transition by a full frame at a lower FPS cap.

The queue keeps up to 16 entries within 250 ms of each other at receipt.
While a copy cannot be driven, it keeps only its latest pending destination.
A copy temporarily taking its own pocketing decisions discards the pending
remote states. The mask exit can consume its backflip from a queued batch
before normal on-foot replay resumes. A change of tree owner or body, or
the tree becoming a rider that follows a master, stops the batch.
Retiring the player slot clears both queues and sequence records. The
existing age and missing-link checks still apply. The player packet
layout and the enemy state path are unchanged.

The rebuilt Linux game ran the simultaneous reversal and attack recording
on workspace 1. The receiver logs matched the sequence, destination,
variant and exit for the on-foot entries on each peer.

| Host / guest FPS caps | Host entries applied / sent | Guest entries applied / sent | Pairs entered in one update |
|---|---:|---:|---:|
| 30 / 60 | 45 / 45 | 43 / 43 | 2 on the host |
| 120 / 30 | 44 / 44 | 43 / 43 | 1 on the guest |

All three pairs contained Ground 316 followed by Heavy Windup 429, the
pattern that lost the Ground entry in section 4. The receiving tree
entered both nodes before its next normal update. The host at the 120
cap averaged about 85–88 FPS during this replay. The tests were on Linux
loopback with two players on foot. They do not cover mounted animations
or an extended network stall.

The replacement-guest regression and the 60 / 60 partner combat check
also passed with the queue enabled. The host applied 32 entries from the
replacement at or below the old counter of 36. In combat, the copy played
all five confirmed hurt states and both peers reported 82/90 HP.

## 14. Capture time and interpolation for player movement

A second movement benchmark logged the owner's post-physics position, the
snapshot send and receive times, and the copy's post-physics position. It
ran on one Linux machine so the two processes' steady clocks could be
compared. The first recording makes short movements with reversals. The
second mixes movement, jumps and attacks. Friendly fire was off so one
player's knockback did not distort the comparison.

In the old build the 60 Hz send setting produced about 45–46 snapshots
per second at 60 FPS. The timer restarted after each late controller poll,
losing the overshoot into the next period. The 30 FPS owner's samples
also often described the previous physics step. In the reversal recording,
the median time from the owner's last completed physics update to snapshot
capture was 29.6–30.3 ms for the 30 FPS senders. After delivery, snapshots
read in a single poll shared a receive timestamp, even if sampled on
different ticks. The receiver then looked 25 ms behind that timeline and
blended its physics position toward the target. That delay was present
on loopback as well as over a network.

The new send timer carries its deadline forward without sending catch-up
bursts. During gameplay on foot or on a titan, the owner's body publishes
a due snapshot after physics. The controller poll continues to send when
there is no active physics producer, including in menus and loading.

Protocol 6 adds an eight-byte steady-clock timestamp at player snapshot
offset +66. The host relays the owner's timestamp. Each receiver estimates
its offset to the other clock from the earliest arrivals and adapts a
short playback buffer to late arrivals. It uses only the newest arrival
per slot per poll for the clock estimate. The positions in the interpolation
buffer retain their original spacing. This estimates a common timeline
without assuming equal clock epochs or treating round-trip time as a
one-way delay.

The curve limits its position tangents at stops and reversals. The game
still receives the owner's interpolated velocity for its next physics
step. Short prediction gaps coast and then fade to a stop. A pause in
sampling, area or co-op state change, mounting or dismounting, or
teleport starts a fresh spatial path. Remote physics waits for the same
riding state on both peers. The ground sweep still controls terrain contact.

The first prototype rebuilt the timeline and kept sending at controller
polls. At 30 / 60 the old 62 ms fitted delay for P1 only dropped to 55 ms.
The timestamp still described a pose already about 30 ms old. The final
sender reduced median capture age to about 0.01–0.05 ms in the mixed
replays. The first prototype also fed the derivative of each limited
curve segment back into physics. That can change abruptly where two
segments select different tangents at the same endpoint. The final build
uses the shared snapshot velocity at those endpoints.

The table shows the mixed replay on workspace 1. Fitted delay is the
constant time shift that best aligns each copy with the owner's physics
trajectory. The last two columns are the 95th percentile of same-time
horizontal position error, in world units.

| Host / guest FPS caps | P1 delay, old → new | P2 delay, old → new | P1 position error, old → new | P2 position error, old → new |
|---|---:|---:|---:|---:|
| 60 / 60 | 37 → 16 ms | 37 → 20 ms | 0.26 → 0.12 | 0.31 → 0.16 |
| 120 / 30 | 44 → 10 ms | 64 → 24 ms | 0.30 → 0.13 | 0.50 → 0.22 |
| 30 / 60 | 62 → 27 ms | 43 → 7 ms | 0.47 → 0.24 | 0.32 → 0.12 |

At 60 / 60 the mixed replay's per-frame horizontal displacement error at
the 95th percentile stayed at 0.05 and 0.06 units. At 120 / 30 it fell
from 0.13 and 0.07 to 0.07 and 0.06. At 30 / 60 it went from 0.08 and
0.13 to 0.09 and 0.06. The 30 / 60 guest's vertical error went from 0.19
to 0.23 units. None of the final runs logged a drift warning. The
120-capped host ran at about 74 FPS in the final mixed recording and
about 84–88 FPS in comparable baseline samples. These are recorded runs
at the same caps, with timing and performance varying between runs.

A synthetic clock test also exercised independent clock epochs, variable
arrival times with several captures per poll, and resuming after a stall.
The live tests used two on-foot players on Linux loopback. WAN paths,
Windows, riding titans and moving-platform motion were not exercised.

On the final executable, the 30 / 60 animation replay and the 60 / 60
partner-combat regression also passed on workspace 1. The defender and
its copy agreed on all five hurt states and the final 82/90 HP.

## 15. Enemy outcomes and breakable stages

The stone slab on the path to the Ratcicle Kingdom was initially in state
0 on both peers, with strength protection 15. A mounted attack produced
state 1 on the host. After the host sent the generic zero-HP message, the
guest went to state 2 and then state 3 while the host returned to state 0.
The trace sampled the native state byte and hitpoints separately. HP alone
could describe either a temporary hit or a lasting break.

`xexdis` showed that the ordinary HP mutator `sub_821349E0` writes HP and
its ratio. The Breakable update `sub_821959F0` instead reads the state of
the Pure3D StateProp and uses `sub_82195AE0` to apply that stage's
protection. Breakable vtable `0x820348EC` has its damageable at +180 and
state-prop behavior at +184. The behavior's drawable at +0x50 points
through +0x1C to the StateProp. Its state byte is at +0x5C. The state
table's begin/end pointers are verified by `sub_8218DE38`. The native
setter `sub_823807B8` updates the stage and invokes the drawable/collision
callbacks. See also the protection investigation in finding 61.

The host evaluates native damage contacts against breakables for all
players, using each attack's real strength. A guest applies the host's
reliable stage with the native setter before running the prop's update.
(Section 24.4: a guest's own contacts now reach the host too, and show their
flash and sound.)
The prop's initialization placement and actor-name hash identify the
instance. Several plants share a hash, and a plant's matrix can move as
it breaks. Tracking the moving matrix as an identity created extra IDs
every frame, so each loaded instance keeps its first placement. The host
retains changed stages for a new peer and keeps breakables out of the
enemy HP stream.

Enemy snapshots are sequenced per entity so chunks from the same host
frame can all be used. A reliable death records the host's last snapshot
sequence. The receiver retains it when death arrives before a pose, and
an earlier positive-HP snapshot cannot overwrite it. Enemy snapshots,
damage requests, deaths, fight-tree entries and prop stages carry an area
epoch in protocol 7. Reliable deaths and prop stages from the announced
next area can wait for a guest that's still in the previous area. The
fight-tree buffer is cleared when those IDs can be reused. The Ratcicle
combat trace also showed an enemy transition overwritten by the next
transition before the guest's tree ran. The player replay queue from
section 13 now also retains these short bursts for enemy copies.

Controlled decoder tests covered stale poses, death before the first
pose, legitimate newer positive HP, snapshot chunks at one sequence,
sequence wraparound, and results for old and pending areas. Live testing
used disposable saves on workspace 1 with the host capped at 60 FPS and
the guest at 45 FPS. Ten guest hits reduced the same Ratcicle from 70 to
47 HP on both peers. A host-triggered test kill then brought both to
0 HP. The guest applied all 31 host fight-tree entries for that enemy.
The slab rebounded twice through stages 1 and 0 under weak hits, then
reached stages 2 and 3 on both peers under a mounted host attack.

This path syncs entities that exist on both peers. It has no authority
over a challenge script spawning a different wave on each peer. The live
area-transition attempt stopped during the introductory movie before the
doorway. Area-epoch ordering was exercised in the decoder test. WAN,
Windows, and prop contacts made by a remote ridden titan remain untested.

## 16. Arena choices, scripted enemy waves and mounted guest prop hits

The same interaction with Coco reached the cartoon on both peers. In the
baseline the host skipped it and entered the next cinematic, while the
guest stayed in the movie. A second baseline advanced the guest separately.
The two movie exits were 3.44 s apart. That save's scene begins the
parts-collection mission, so it was used to reproduce the movie split.
The combat arena provides a separate fixture for the enemy wave itself.

The front end already has a movie-exit notification (492 → 494). The old
notification required `InPlay()` at that instant. It never reached the
guest in the host-only skip trial. The movie update now records the
current story movie's path hash, read from `CMoviePlayer` +28. Its own
stop method is slot 6, `sub_822C49C8`, which sets the stop flag at +296.
The peer asks that method to stop a matching movie in the same area epoch.
Its movie and front-end code then complete the exit. In the fixed trial
the guest received the stop after 51 ms and exited after 740 ms without
local input. Both peers reached and left the next cinematic.

The arena picker result is stored as two words in the front end, +8556
for the mini-game type and +8560 for the selected level. The native
launch requirement `sub_822A2CA8` compares and consumes both. The
display requirement `sub_822A18A0` on guests waits for the host's
result. It then supplies the same values to the native launch requirement.

`CActionSpawnEnemy` uses `sub_8229BEE8` for its ready check and
`sub_8229BF40` to spawn. The host runs both normally. The guest waits
for the host's successful spawn, then checks local asset readiness
through the base action `sub_8229AAF0` and runs its native enemy action.
The message identifies the action by the objective's 64-bit name at
+8/+12 and the action's index in the event chain rooted at +0x10.
The result actor comes from action +16. Both instances use the same
world entity ID, even when runtime name suffixes differ. Protocol 8
also marks these actors in the world snapshot so proximity matching
does not bind them to a different spawn.

For the slab test, player 2 took a Ratcicle out of the pocket and used
light and heavy attacks from the guest. The host broadcast stage 2 and
then stage 3 for the slab (hash `60AB9A4B`). The guest's reads of the
native stage confirmed both, 22 ms and 26 ms after the corresponding
host results. These Linux loopback tests used workspace 1, disposable
saves and FPS caps of 60 on the host and 45 on the guest.

## 17. Far players, rider links, copy jumps and the side prompt

### Far players: the zone streaming

The game streams a level's zones around one zone, the camera focus
player's (findings/70 s.9). Online both PCs keep player 1 as that
focus. Without a fix:

* the guest's own player died on the guest's own PC as soon as it left
  player 1's neighbourhood (Ratcicle Kingdom, save from the start of the
  area: two zones away from player 1 = a step into an unloaded zone, the
  physics' death message);
* the host's copy of a far guest stood frozen with 0 health while the
  guest played on (copies can't walk into ground the PC hasn't loaded),
  and the host, which runs the enemies for everyone, had none of them
  around the guest.

Split screen's answer applies: setting `online_far_players` (default on)
keeps every player's zone and its neighbours loaded on every PC, and a
player's body stepping into a zone still on its way in is held back, not
killed (`split_screen::KeepsEveryPlayersZone`). One online addition: a
remote player's copy is stuck at the edge of what this PC loaded, so its
own zone never moves on. The owner's last reported position
(`net::GetRemoteOwnerPosition`) picks a zone too: the game's own lookup
`sub_822E6AA0` finds the zone holding that point, loaded or not.

Checked with two copies on Linux loopback: player 1 four jumps away
(94 to 140 units each, 9 of 16 zones), then player 2 the same way. Both
PCs loaded the same zones, both copies stayed within 0.01 units of their
owners, a guest alone far from the host got the area's enemies spawned by
the host (with `coop_any_player_triggers`) and fought them: hits counted
both ways, every health value equal on both PCs.

Split screen itself stays off online (`split_screen::Wanted`): each PC has
one player of its own and its own camera. With the setting on, an online
host's screen used to split into its own player and a view for the other
PC's player.

### A copy's big jump

A copy more than 28 units from its owner is snapped to the owner's spot.
Only the physics position moved. The collision sweep runs from the body's
matrix position, so after a jump across a ridge the copy stopped at the
first wall every frame and stayed 55 units behind for good. The snap now
also moves the matrix and re-zones the body (the console goto's way).

### Rider links on a titan's copy

A fight-tree change with a type-6 node, or a master change
(`sub_820C1BB8`), uses the slave tree at +0x98 without a check. A guest
crashed every time when the host's rider died while still riding (the
titan moved without its physics by a console goto, then fell into the ice
pit): the titan's copy was still in its ridden state, the rider's copy
had already turned into a mask, and a message to the titan took a type-6
exit with no slave (read of 0x48). Online only, such a change is skipped
and logged; the owner's next state follows. The titan left behind on the
guest then stays as a frozen leftover (world_sync reports it as existing
only on that PC); a normal titan death syncs.

### The side prompt per screen

The announcement beside the HUD (dig spots) is started by trigger volumes
that count the camera's focus player, player 1, on both PCs. Online each
screen now shows it only while its own player stands in the spot, as the
one-player text in that player's button pictures: "players in the spot"
is this PC's player only, the per-player lines are off, the page isn't
drawn (`prompt_icons::SidePromptHiddenHere`) and its slide-in sound is
muted (`OnlineMuteSideShow`) while this PC's player isn't in the spot.
Checked at the Wumpa dig spot: player 1 alone, both, player 2 alone after
player 1 left, with `coop_any_player_triggers` on and off.

## 18. Four PCs in the desert: switches removed, a frozen pause, deaths (2026-12-18)

**No more switches for online features.** Online play keeps every player's
ground loaded on every PC (section 17), copies obey their owner's actions,
masks and titans follow announcements, enemies copy the host's states: these
are what online IS, so their launch flags are gone (`online_far_players`,
`online_action_sync`, `online_mask_events`, `online_titan_events`,
`online_enemy_states` / `_puppets` / `_guest_enemy_ai`; the last two older
enemy designs are unreachable code now). Split screen is off while online
(every PC shows its own player), and its Options rows grey out there with
"Not Available in Online Mode". The lobby's "Anyone Starts the Story" rule
is gone too: online, any player starts the story's scenes and uses things
near them, always (`coop_any_player_triggers` counts as on while a session is
open; a far player who couldn't would be stuck). Lobby rules left: Friendly
Fire, Partner Hits Break Combos, Allow Cheats.

**The test.** Four copies on one PC (host + 3 guests, ~1.1 GB of RAM each),
save in the desert, god mode on every PC, players teleported ~400 units
apart into zones no PC had loaded, run around, back again. Every PC loaded
the zones around every player, all four PCs agreed on every player's spot
to within 0.05 units and on every enemy (7 of them, same health and spot),
and the zones nobody stood near any more were let go (physical free back up).
Kit: `notes/scratch-tools/online-far/` `up4.sh`, `p`, `snap.sh` (private).

**A pause nobody could close (fixed).** A guest's player died; on the other
three PCs the game opened the PAUSE SCREEN, owned by that player, and stayed
paused for good. The automatic re-join (state_sync's START pulse for a "not
joined" player, local or remote) pressed START in the very frame of the
death, when the in-play decision (GameRunning 489) still counted the player
as in game: START = exit 516, the pause, "who pressed START" = that player.
On their own PC it closed again; elsewhere it belonged to a remote player
whose START / B never arrive. Also during the game's "Please Wait"
countdown the pulses opened and closed the pause on the dying player's own
PC. Now: the pulses start 1 s after a player is out (the countdown refuses
START for longer anyway), the in-play decision refuses a pause whose START
was such a pulse (`net::JoinPulsing`), and online a pause opens only for
this PC's own player (`background_input.cpp`).

**Deaths reach the copies at once.** An owner who died (or dropped out) is
"not joined" on their own PC at once, but that state was never announced
(the join path handled 0 -> in game only): the copies stood where the player
died until they came back as a mask ~5 s later. `mask_sync` announces state
0 now, and a copy still in game drops out the game's own way
(`lost_controller::DropOut`); joining back is the join path's as before.
Tested: the copies were out within ~1 s and back as masks ~1 s after their
owner.

**Not online's.** Three deaths in this run were the level's own: two pits
near (0, -5, -378) and (-75, -4, -378), and a spot at (8.2, -10.3, -288.7)
where standing still kills after ~5 s; offline with one player all three
do the same (fall, respawn at the checkpoint). Teleports onto objects'
spots (zone object lists) mostly landed over drops: test spots must come
from places a player actually stood.

**Titans far apart (same day).** P3 on a Roller ~450 units from the host's P1
on a Spike: riding, the ONE shared pocket swapped from both ends (Roller in,
TK out; then P1's Spike in, the Roller out under P1), both getting off at
once, the left titans becoming the host's enemies: every PC agreed
(positions within ~1.8 units while moving, exact once still).

* **A cheat-spawned titan in the floor (fixed).** The F5/console spawn went
  to the other PCs WITHOUT its spot: each PC put its own copy ahead of ITS
  view of the player, 5 units apart, and a knocked-out titan's copy is never
  pulled to the host's spot (no physics update while down). A guest jacked
  its Spike standing in the floor and fell through the level. The message
  now carries the spot the sender used (sent at the actual spawn, after the
  section loaded); the copies matched exactly.
* **The host crashed in an AI's "walk to a target" (guarded).** A rider died
  next to the start's Roller; ~4 s later the Roller's CApproachBehaviour
  (vtable 0x82032624, Update sub_82179848, mode +56 == 1) read its target
  from a list (+40) whose entry was null (read of 0x60). Now an empty
  target = its own "no target" mode for that frame (titan_sync.cpp,
  always on). Not reproduced a second time (the Roller didn't go for the
  dead rider), so the guard is untested in the act.
* **Console `goto` of a rider** moved only the titan's picture: a titan's
  physics part is not at actor +308. `PhysicsOf` (debug_console.cpp) now
  also looks through the actor's words for a CPhysicsBehaviour pointing
  back at it: a Spike teleported 450 units arrived exactly, on every PC.

**A level change with players far apart.** Ratcicle Kingdom (save 39), P2
and P3 teleported 550-660 units away, P1 walked into the exit by the start:
all four PCs went to Wumpa Island together and every player arrived at the
entrance; no errors, no deaths, no drift.


## 19. Options that grey out in a session (2026-12-19)

Split screen already greyed out online (s.18). Three more rows of the
Options screen grey out while `net::Active()`, each with its reason in the
warning line (`options_settings.cpp`), and Restart Now asks once more:

| Row | Reason shown | Why |
|---|---|---|
| Gameplay → Friendly Fire | host: "Set in Session Settings before hosting."; guest: "Only the host can change this setting." (`SessionRuleReason`) | A rule of the session (`net/lobby.h` THE SESSION'S RULES): a guest plays with the host's value (`ApplyHostRules`, undone by `RestoreOwnRules` when it leaves), and the host's bits are sent with the lobby state only. Changed mid-session, PCs would play by different rules. |
| Gameplay → Partner Hits | the same (or, offline, "Friendly Fire is off" as before) | The lobby's second rule. |
| Gameplay → Co-op Camera | "Not Available in Online Mode" | Online every PC's camera follows its own player: `coop_camera.cpp` skips the zoom-out while `net::Active()`, so the row did nothing. |
| Language → Restart Now (X) | stays usable; a SECOND question after Yes to the first (`Row::x_confirm2`): host "This will close the online session and disconnect everyone. Restart?", guest "You will leave the online session. Restart?" | A restart drops this PC from the session; a host's closes it for everyone. In the main menu (no first question) the second one is asked alone. |

Kept usable on purpose: Reduce Motion (an accessibility setting: each PC
removes its own scripted slow motion; a guest and its host may then run a
slow-motion moment at different speeds until the host's state catches up,
not measured), Simple / Keep Spinning (decided by the owner PC, s.17),
and every picture / sound / control row (this PC only).

Controls → Window Not Focused gains a warning under "Pause": "The game keeps going online." (the
game doesn't pause: `net/session_sync.h` NON-PAUSING MENUS, the pause
menu opens, play goes on). Not greyed: "Pause" still opens the pause
menu when the window loses the focus (`input/background_input.cpp`), and
only this PC's play is involved.

Tested with two copies on one PC (host + guest, save 2, Wumpa Island): the
three rows greyed on both, the host's and the guest's second restart
questions shown in the game's box, No keeps the session, the guest's Yes
restarts its copy and the host drops that player out (the restarted copy
then joins again by itself, its command line still holds the join). The
greyed rows' texts are drawn by the overlay, which photos don't hold:
those were checked in the code only. A host's Yes was not run.

RESTART LEAVES THE SESSION (2026-12-20, `app_restart.cpp`): the Linux
restart (execv) only closed the socket, so nobody heard it go; a test copy
started with `--online_host` then hosted again on the same port and the
guests' links simply carried on, and the new run opened the lobby. Now
every restart says goodbye first (`net::Shutdown`, as the Windows path and
closing the window already did; the transport sends its disconnect notice
three times) and drops `--online_host` / `--online_join` from the new
command line with `--load_save`. Tested: host Yes, Yes -> the guest logs
"the host ended the session" in the same millisecond and goes back to the
title, the host restarts into an ordinary boot and its main menu.

## 20. Steam networking: friends join by name, no port forwarding

*(Changed since by [section 22](#22-sessions-who-can-join-how-many-and-when-the-door-closes):
a host opens one network instead of two, open lobbies are picked from a list
instead of typed, invites go through a Steam lobby.)*

The UDP transport reaches a host only when its port is open to the internet
(port forwarding) or both PCs share a VPN. Steam's networking avoids that: a
packet is addressed to a Steam ID, and Steam finds a direct path or relays it
through Valve's servers (SDR). Two backends now sit behind `ITransport`
(`src/net/transport.h`):

* `SteamTransport` (`src/net/steam_transport.cpp`) sends over
  `ISteamNetworkingMessages`. It keeps the UDP transport's promises to the
  session code: on a guest the host is peer 1 from `Connect()` on, a host hears
  `kConnected` at a new Steam ID's first packet, and `kDisconnected` comes
  after 16 s of silence or at once on a goodbye. One byte in front of each
  payload frames it (1 = data, 2 = goodbye). Steam does the resending and
  ordering of reliable packets.
* `HostTransport` (same file) opens both: UDP on `online_port` and Steam when
  available. A host never picks a mode. Steam peers get ids from `0x10000000`
  up, so the id tells which transport carries a peer.

**Steam is loaded at run time** (`src/net/steam_api.*`): `libsteam_api.so` /
`steam_api64.dll` is opened from next to the game with `dlopen` /
`LoadLibrary`, and the few functions of Steam's "flat" C API that we use are
looked up by name. No Steamworks SDK file is in the repository or needed to
build. If the library is missing, Steam isn't running or Direct IP is picked,
the game logs why and online play uses direct IP only. Each interface accessor
has a list of version names (`SteamAPI_SteamFriends_v018`, `_v017`), newest
first, because Steam libraries rename them as interfaces grow. Init tries
`SteamAPI_InitFlat` (SDK 1.58+), then `SteamAPI_Init`, then
`SteamAPI_InitSafe` (the only one some 1.56-1.57 libraries export).

The hand-written struct layouts: a `SteamNetworkingIdentity` is only filled
and read through the library's own `SteamNetworkingIdentity_SetSteamID64` /
`_GetSteamID64`. A received `SteamNetworkingMessage_t` holds its data pointer
at +0, its size at +8 and the sender's identity at +16. A session request
holds the sender's identity at +0. The session-request handler is set as a
global config value (204, `Callback_MessagesSessionRequest`), and Steam calls
it from `SteamAPI_RunCallbacks`. A host accepts a session only from Steam
friends unless `online_steam_friends_only` is off. A guest accepts one request
only: from the host it joined (`steam::ExpectHost`, set by
`SteamTransport::Connect`, cleared by `Close`). Steam closes a session that
has been idle and opens it again from whichever side sends next; before this,
a guest refused every request ("not hosting"), so a session that Steam
reopened from the host's side was dropped.

On Windows the library path is turned into text with `u8string()`:
`std::filesystem::path::string()` throws for a folder name with letters
outside the system code page (a game installed under a user folder with such
a name).

**App id:** `online_steam_app_id`, default 480 (Valve's public test app
"Spacewar"). It goes into `SteamAppId` / `SteamGameId` before init, so no
`steam_appid.txt` is needed. Every player must use the same id. Steam then
shows the player as playing Spacewar.

**Joining:** a hosting game sets the rich-presence key `mor_hosting` = 1, and
friends in the same app can read it. Join Game's text field takes a hosting
friend's Steam name (letters and digits compared, case ignored, an unambiguous
start is enough), a 17-digit Steam ID, or nothing when exactly one friend is
hosting. Text with a dot or a colon is always an address. A name no hosting
friend has falls through to the address rules, so `localhost` still works.
`--online_join=steam:<id>` joins from the command line.

**Checks:** the console command `steam` prints the state and the hosting
friends. `steam selftest` sends a packet to this PC's own Steam ID and reports
whether it came back intact, which proves the message layout with the Steam
library in use. Tested so far: direct-IP hosting through `HostTransport`
(two copies, guest killed = host drops it after the timeout), and the library
loading against three real `libsteam_api.so` builds (every function found;
init reports Steam's own error when the client isn't running), and with Steam
running: `steam selftest` PASS (26 bytes back in ~0.2 s: message layout and the
session callback work), hosting turns the rich presence on and leaving turns
it off. The self-test found the per-frame Steam tick running only during a
session; it now runs from the controller-state wrapper every frame
(`save_library.cpp`). Retested after the `ExpectHost` change with Steam open: `steam selftest` PASS
on host and guest (26 bytes in ~215 ms), the host's `mor_hosting` set while
hosting and cleared by leaving, direct IP between two copies unchanged.
Not tested yet: a Steam session between two accounts
(it needs two PCs: one Steam client signs in one account), Windows.

### 20.1 Network in Play Online, and saying why Steam can't be used

Play Online has a fourth item, **Network: Steam / Direct IP** (setting
`online_network`, 0 = Steam). A switches it before hosting or joining.

* **Steam**: a host opens Steam and direct IP. Join Game takes a Steam name.
  The player's name is the Steam name, so Change Name is hidden while Steam
  works.
* **Direct IP**: the host opens UDP alone, Join Game takes addresses only, and
  Steam is never started (nobody shows as playing Spacewar). Change Name is
  shown.

Steam starts at boot only when Steam is picked. A failed start is tried again
on the next Host, Join or switch to Steam, so opening Steam after the game
works.

**When Steam can't be used** the reason is named in the player's language:
Steam's file missing next to the game (`steam_api64.dll` /
`libsteam_api.so`), the file too old, or Steam not running / not signed in.

* Picking Steam opens the game's own full-screen **storage message**: Load
  Game's "no game data" screen (state 263 `NoGameDataScreen`, page
  `FE_TRG_Message_Frontend`, the dimmed frame behind its `Message` text and
  "Continue"). Play Online takes that state's own way in (exit 262 -> 263: an
  exit node can be taken from any state). Our words replace the message in
  its first frames. The state's own decision handles A (exit 265 -> main menu
  68), and a new B press by any player takes the same exit
  (`input_record::LastRead`). The cursor comes back on Network. "Couldn't host
  on port N" uses the same screen. Both used to be message-bar cards, which
  exist only in a level: raised in the main menu they waited in the queue
  unseen. A first version used the Quit Game question box; it was a smaller
  panel, not the storage-message look.
* In Join Game, a plain word (no dot or colon, not `localhost`) on Steam is a
  Steam name. With Steam unusable the connection card says why. Before, such a
  word was tried as a computer name over direct IP and failed with "Couldn't
  reach the host". The card's reason line is now drawn at the host line's
  size (0.8, was 0.6).

The self-test also found that Steam's per-frame tick ran only during an online
session. It now runs from the controller-state wrapper every frame
(`save_library.cpp`, socket 0).

Tested with one copy (photos): both Network values, Change Name showing only
on Direct IP; without Steam's file the storage-message screen, A and B leaving
it, and the Join Game reason. "Couldn't host" on that screen is not tested
(it needs the port taken). With Steam open: hosting turns the rich presence on and
leaving turns it off. Two copies over direct IP still connect.

### 20.2 Steam invites and "Join Game" from the friends list

Hosting only set a private rich-presence key (`mor_hosting`), so Steam itself
had nothing to offer: no "Invite to Game" on a friend, no "Join Game" on the
host. Steam shows both only when the game sets its own rich-presence key
`connect`. A host now sets `connect = "+mor_join <host Steam ID>"` (cleared
with `mor_hosting` when hosting stops).

The accepted invite / clicked "Join Game" reaches a running game as callback
337, `GameRichPresenceJoinRequested_t` (+0 the friend's Steam ID, +8 the
256-byte connect text). Steam's usual callback route is a C++ class, so the
port switches the library to MANUAL DISPATCH (`SteamAPI_ManualDispatch_Init`
right AFTER `SteamAPI_Init`: called before, the library answers "must init
library first" and every callback is lost; each frame `ManualDispatch_RunFrame`, then
`GetNextCallback` / `FreeLastCallback` over `CallbackMsg_t` {int32 user,
int32 id, uint8* param, int32 size}). In that mode the networking session
request (1251) is read from the same queue too; the config callback stays set,
and a doubled accept is harmless. A library without manual dispatch falls back
to `SteamAPI_RunCallbacks` and has no invites (`steam` in the console says
"invites off").

Play Online takes the host (`steam::TakeJoinRequest`) once the main menu has
input and no session is open, and joins it the way a typed Steam name does.
During play a bar card says to quit to the main menu; inside a session the
invite is refused with a card.

Limit: with app id 480, an invite accepted while the friend's port is NOT
running makes Steam launch Spacewar. The friend starts the port first (it
signs in to Steam at boot), then accepts.

## 21. Names over the heads instead of numbers

Online, the marker over each player shows the lobby name where the original has
its "1" / "2" banner; the coloured arrow under it is untouched
(`src/players/marker_names.*`, setting `online_marker_names`, on by default).
Offline co-op keeps the numbers.

The marker's draw (`sub_8226D358`) is two quads through `sub_8225F108`: the arrow
(texture `+20`), then the banner (texture `+12`, return address `0x8226D8F8`).
Its set-up also looks up the *other* player's number into `+16`, which nothing
draws. That spare, reference-counted field now holds a name texture:

* a data patch adds four empty 512 x 64 textures to the in-game menu packages,
  built from player 1's banner. Their fixed palette is 16 brightnesses x 16
  opacities, so a new name only writes pixels;
* the name is drawn there from the disc's `Titans_Small` font, white with a dark
  edge, when it's first needed or changes;
* the banner's quad gets that texture and the name's shape: 0.45 of the banner's
  height, and at most 2.2 banner heights wide (long names come out smaller).

A name near the side of the picture slides sideways to stay whole, while the
arrow stays over the head. For a player off screen the original turns the
marker toward them; the name stays level there, beside the arrow (canvas
units, y up). A name with no letter in the game's font keeps the number. Names
are at most 16 characters (`net::lobby::OwnName`).

Checked on one machine: four copies (16 letters, accents, a name in another
alphabet, players off screen, one copy killed), two copies through a level
change, and offline co-op.

### 21.1 "Waiting to join back" in a dead player's corner

After a death the HUD corner says "Please Wait 5 .. 1", then "Join Game" and a
button (findings/26 section 24). On the other players' screens that named
nobody and offered a button nobody there could press. Online, the corner of a
connected player who was in this level and is out now reads "<name>" over
"Waiting to join back", where the portrait normally is
(`marker_names::AfterCorner`, after the corner's update `sub_82269480`). The
waiting player's own screen keeps the countdown and the button.

The text is written the way the game's setter does it, into the drawn string
(`+156`) each frame, borrowed: nothing to free. It ends when the player is back or
leaves the session. `online_marker_names` turns it off together with the names.

Checked with four copies: the host out and back, three guests dying at once,
and one copy killed while waiting.

These tests also turned up two rejoin bugs, older than this text and both
fixed: sections 21.2 and 21.3.

### 21.2 Everyone a mask, nobody on foot

**The symptom.** Player 1 a mask, players 2-4 on foot: all three die in the same
moment, and a few seconds later all four players are masks.

**Why.** The game never lets the last Crash on foot leave: that death restarts
at the checkpoint. Online, each PC knows its own player's death first. Each of
the three still saw the other two standing, so each dropped out the ordinary way
and rejoined as a mask, on a copy whose owner was a mask too. The copies could
not leave either ("last Crash on foot": refused), and that was asked only once.

**The change** (`net/mask_sync.cpp`, `KeepSomeoneOnFoot`). When, by the players'
own announcements, nobody connected has been on foot for 1.5 s, the
lowest-numbered player who is a mask comes out of it (sub-state 4). Every PC
picks the same player, and only that player's PC acts. A refused drop out of a
copy is asked again every second, its masks moved to the player on foot first.

### 21.3 A player who can't rejoin

**The symptom.** START (pressed, or the automatic one) is accepted as a join
again and again, and the player stays out for good.

**Why.** The join's check `sub_822355B0` refuses while the partner's sub-state is
7, dying (`0x822355FC`). A copy gets its owner's death replayed, which sets 7,
but not the checkpoint restart that ends it: it ran around in full health,
"dying" for ever, and nobody could join next to it.

**The change.** The announcement's state byte carries "dying right now" (`0x80`;
protocol version 9). A copy still at 7 one second after its owner isn't is set
back to 9 (nothing going on).

**Checked** with two and four copies: three dying at once, all four at once, one
copy killed meanwhile, both of two players at once with the host waiting before
START (stuck before the change, back after it), and the only player on foot
dying (the checkpoint restart, as before). All PCs agreed on who was a mask.
("As before" was not enough: section 24.6.)

## 22. Sessions: who can join, how many, and when the door closes

### 22.1 Session Settings

Host Game offers New Game, Load Game and **Session Settings**: the Options
screen with one tab of its own (`options_settings::HostTabs`). Its rows are
ordinary saved settings, so they apply to every session hosted later. Nothing
changes them once the lobby is open (section 23.3):

| Row | Setting | Values |
| --- | --- | --- |
| Who Can Join | `online_access` | Friends Only, Friends of Friends, Invite Only (greyed out as "Anyone" on Direct IP) |
| Max Players | `online_max_players` | 1 to 4, the host included; places beyond it read "Closed" in the lobby |
| Friendly Fire, Partner Hits, Allow Cheats | as before | the session's rules |

The host decides at every Hello (`lobby::CheckAccess`), in this order: version,
kicked, started, full, who can join. "Friends of friends" means a friend of any
player in the session. A host can't read its guests' friend lists, so it asks
them (message 42, answered by 43) and stays silent to the newcomer for up to
3 s; the Hello repeats every 250 ms anyway.

Two things had to change for that to hold:

* **One network per session.** A host used to open Steam and UDP together, and
  a typed address then walked past "Friends Only". It now opens the one picked
  in Play Online.
* **`ITransport::Admit`.** Broadcasts used to reach every connected peer, also
  one still waiting at the door or already refused. A waiting guest could even
  have received the host's save. Broadcasts now reach admitted peers only, and
  the host ignores everything but Hello from the others.

### 22.2 The session closes when the game starts

A player who joins in the middle of a level isn't synchronized (yet), so Start
closes the session: nobody joins after it, and nobody who dropped out comes
back. More players = save, quit, host again. A late Hello is refused with its
own reason (6), shown as "The host has started the session."
`debug_online_late_join` reopens the door for the test kits that join a running
level. The lobby screen opening again clears the state.

### 22.3 Join Game on Steam: a list

Every lobby member that may show it writes the rich-presence key `mor_lobby`
("1;host id;players;limit;access;rules;host name|game", at most 250 bytes).
Friends in the same app can read it, and Join Game lists what they find, with
the rules of the selected lobby under it. In a "Friends of Friends" session the
guests write it too: that is how a player sees the lobby of a host who isn't
their friend ("with <friend>"). One entry per host; the host's own word wins.

### 22.4 Invites come from Steam itself

Steam's friends list offers "Invite to Game" to a player who is in a **Steam
lobby** (`ISteamMatchmaking`), so the host keeps one open for the whole session
(`steam::KeepRoom`; "room" in the code, because "lobby" is the port's own
screen). It is *friends only*, or *private* for an Invite Only session. Nobody
enters a private one without an invite, so being in it is the proof the host
checks (`steam::InRoom`), with 3 s of patience because a Hello can overtake
Steam's news. The game itself never travels through it.

An accepted invite arrives as callback 333 (`GameLobbyJoinRequested_t`: lobby,
friend). The port enters that lobby (callback 504), reads the host's Steam ID
from its data (`mor_host`; a lobby without it belongs to another developer's
test of app 480) and joins the host as usual. A lobby whose host has left
answers "The host ended the session." The Steam lobby stays open during play on
purpose: a late invite then still reaches the host, who says that the session
has started. This replaces the `connect` key and callback 337 of section 20.2.

### 22.5 One message screen

Connecting, every failure and the end of a session use the game's own
full-screen storage message (state 263, section 20.1). The glass card that
showed part of them is gone. While connecting its button says Cancel; it gets
the game's word back with `sub_823731D0(text, 0)`, which makes a text look its
string up in the bank again. Entry is possible from the lobby's screen too
(state 96, `LobbyScreenExit`), and a host's Welcome goes straight on to the
lobby (exit 77).

### 22.6 Network without Steam's file

With Steam picked and its library missing, Play Online read "Network: Steam"
next to the Direct IP items, and Join Game opened the *name* screen: the first
Host / Join asked for a player name once, on the same typing screen as the
address. The item now says what is really used, the name is its own item
("Name: ..."), and nothing asks for it unprompted.

An update replaces the whole `program/` folder, the library with it: both
launchers now carry it over (`update::KeepSteamFile`).

### 22.7 Checks

Up to three copies on one Linux PC. Two Steam accounts can't run on one PC, so
the Steam paths ran against a **stand-in library** with the same exported
functions (identities, friends, rich presence, lobbies and messages kept in a
shared folder):

* list, join, full, limit of 2 and 3, a guest's friend through the list and
  through a guest's own Steam invite;
* Invite Only: invited in, uninvited refused, late invite after Start refused;
* a guest killed in play and refused on return; a guest killed in the lobby and
  its place taken by another; Cancel; Kick; the host leaving the lobby and
  quitting its level, then hosting again;
* Direct IP: an incomplete address, a wrong port, no Steam library.

Not tested: real Steam between two accounts (above all that its friends list
offers the invite), Windows.

## 23. A guest's camera, late joins, and leaving

### 23.1 The camera that stopped following

A guest could play as a mask with a good camera, step out, and from then on the
camera stood still for good. Online the volume camera runs with only this PC's
player in its list of interest records (`RunOnlineCamera`, `split_screen.cpp`),
so that other players don't pull it. But the camera takes its *target* from the
record of the game's **focus player** (`sub_82107290` -> `sub_82109770`), and the
focus was still player 1, whose record was no longer in the list: no record, no
new target. As a mask the guest looks at its carrier, player 1, so it seemed fine.

For the run the focus list (camera +492) and the game's focus player (+40) are
now this PC's player too, and put back right after. Checked by comparing the
camera's target with the players' places in two saves: as a mask, on foot, in a
jump, with the host walking away, riding a titan, dying and coming back, and
after the guest's own death. Before, the target never moved.

### 23.2 Joined on one PC, a second before the others

A guest was in the game 1.2 s before the host saw it. The host waits a second
between two join presses for the same player, and started that second when it
first *heard* the guest was in, instead of when its copy of the guest went out.
Counted from the copy, the two PCs now join it about 0.05 s apart. (Joining as a
mask on player 1 is the original's own way in.)

### 23.3 The screens

* **One panel.** The rules' panel of the lobby is gone: Session Settings is the
  one place to set them. In a level, Players has two tabs, *Players* and
  *Settings*; the second shows the session's settings to everyone, the host too,
  and changes nothing. It sits on the pause menu's own glass.
* **Join Game looks like a list**: no player numbers, no empty places, and the
  heading says to choose one.
* **No lobby before "Connecting to"**: the host's answer can come while the list
  still slides out, and the screen redrew itself as the lobby. A screen on its
  way out now keeps its picture. The message screen's first frame showed the
  game's own words ("No Crash: Mind Over Mutant save data present."); they are
  invisible until ours are written.
* Host Game's choices slide in and out like every other list.

### 23.4 The host is gone

The level used to be cut to the title screen in 0.3 s without a word. Now the
picture fades to black (the front end's own fade, +140 speed / +144 how black),
the level quits behind it, the message screen says why, and Continue opens the
main menu; the title screen is skipped. A player's own quit still goes to the
title, as offline.

Only the running game and the pause menu used to give way. A guest in a screen
*behind* the pause menu (Options, Players, Tutorials, the map) or in one of the
house's stayed there with the host gone. Those screens now close by the exit
their Back button takes (`ScreenWayOut`, `leave_session.cpp`). Checked with the
host quitting its game, closed, and with its process killed (15 s of silence first), the guest in
play, on the map and in the pause menu's Options / Players screen. The house's
screens and the save list use the same code but were not tried.

## 24. One world: scripts, orbs, hits, titans and one loading screen

Reports from two-player sessions: enemies of a wave on one screen only, mojo
and broken props missing on the other, a player frozen in a titan, punches
between players without a flash or a sound, a titan's meter that differed, and
nothing in the level that could be used. All of it was looked at with the same
game on two to four PCs' worth of copies, compared line by line. Protocol 14.

### 24.1 The level's scripts

A level's scripts (*objectives*: a chain of questions and actions,
`world/objective_steps.h`) ran on every PC for themselves. In the fight after a
cutscene the host's went on to the second wave while the guest's still waited at
its step 11, "one enemy of the group left?", so those enemies never came there.

The host now sends the step every script stands at (`net/objective_sync.h`,
message 44). A guest's script that spawns enemies **follows**: its questions are
answered by the host's position. One that changes the shared world **catches
up**: it answers for itself, but a question the host is past is a yes. Personal
ones (tutorials, hints, exits, save totems...) are left alone. Actions are never
skipped, only run sooner. An enemy the host removes goes everywhere (message 45).

Three more parts of the same thing:

* **"In this spot" comes from the player's own PC** (`net/trigger_sync.h`,
  message 49). A cutscene stops everybody where they stand: the owner one step
  inside the spot that starts it, the host's copy one step outside. The host's
  cutscene came 5 s later.
* **Two of the same character in a cutscene** wasn't only an online fault: see
  finding 70, section 26d.
* **An enemy removed twice** crashed a guest, see 24.6.

### 24.2 Mojo and health

Three causes, all measured (`net/orb_sync.h`):

1. every PC rolled its own dice for what a prop or an enemy drops (one plant: 8
   orbs on the host, 7 on the guest, of other kinds, elsewhere);
2. a pickup was matched by place: it removed every orb of the kind within 3
   units, went on for 5 s, and missed orbs lying elsewhere;
3. a partner's copy walking past an orb became its collector and was then
   refused, so nobody could take it.

Now the host rolls once (message 47) and every orb has a name: number k of drop
n, thrown with random numbers made from the two. A pickup names its orb (message
48). Copies attract nothing.

### 24.3 The stun meter and "nothing can be used"

Each hit drains the meter over a titan's head (`sub_8214EBF8`), and each PC
drained its own by the hits it happened to see. The host's value now goes out
with the enemy snapshots, and the guests show it.

A titan down on one screen and up on the other has no jack button there. That
was one of the ways to stand in front of something that can't be used. The
others:

* both players press B within the network's delay and become masks **of each
  other**: they carried each other off, and one ended up a mask on nobody. A
  copy now only becomes a mask where somebody can carry it;
* both players jack the **same titan**: each rode it on their own PC and stood
  frozen on the other. The lowest player number keeps it, the other gets off;
* the host is out and the only body left belongs to a PC that is gone: the host
  stood in front of a Crash that answered to nobody, with the "Join Game" corner
  already faded out. The local player is now called back in.

A press of B near something usable that doesn't have the player in range leaves
a line in the log now (`debug/use_trace.h`): the report didn't say which of
these it was, and there may be another.

### 24.4 Hits

The flash and the sound come out of the same routine as the damage, and that
ran on the defender's PC only. A contact with another PC's player now runs it
**for show**: flash and sound, no health. The attacker's and the defender's PC
each report what they saw (`net/hit_sync.h`, message 50); a hit counts when
either saw it, and once.

The same for a guest's hits on breakable props and on enemies. For enemies only
the *damage* used to be sent: where the host's copy of the guest swung past, a
titan lost health but its meter didn't move. Such a hit is sent whole now, also
a mask's shots and the ones a titan makes with parts outside its own body (the
attack's damager is then an actor of its own).

Found on the way: **nothing could hurt a guest's jacked titan**. It was still on
the list of the host's enemies, whose health a guest may not change. The game
doesn't update the health part of a ridden titan, which is where it would have
been taken off that list.

### 24.5 One loading screen

A PC that had loaded started playing at once, in a world the others didn't have
yet. Now it stays on the loading screen until the host says go
(`net/loading_sync.h`, message 46). It is held in the last step of the game's
own load, so not one frame of the level has run.

Every player's paw prints walk across the picture in their colour. A player who
is in walks off the edge and stays gone. The corner says "Players Loaded [1/2]",
or whose PC is missing when it is only one.

![The loading screen with two players: both still loading, and one waiting for the other](../images/online-loading-paws.jpg)

Nobody waits for ever: a PC that leaves or crashes is dropped after its
goodbye or 16 s of silence and the others go on; one that answers but doesn't
get in is removed after two minutes; with the host gone the guests leave the
usual way (section 23.4).

### 24.6 The last player dies

With everybody out the level restarts at its checkpoint. A dying player's PC
never says "out" (the restart comes first), so the others never counted that
death: with the host out and the guest the last one, only the guest's fight
started over, and it was pulled back into the host's. When the owner says they
are dying and nobody else is in, the death now counts on every PC.

That restart then crashed the guest, two of two times. Its own restart had
removed the enemies and made new ones, some at the same addresses, when the
host's "those are gone" arrived: the new ones, half set up, were removed too. A
guest now forgets an enemy the moment its own game removes it
(`GuestActorGone`).

### 24.7 Checks

Two copies unless noted, 50 ms of delay, 15 ms of jitter and 2 % loss where it
says lag:

| Checked | Result |
|---|---|
| The fight, 34 rounds with lag: waves, restart, a guest jacking | same steps and enemies all the way |
| The guest's PC killed in that fight | the host's goes on |
| Everybody dead 8 times, the guest last or the host last | restart on both, no crash |
| Health, multiplier and mojo picked up by either | same numbers on both |
| A PC killed while collecting | the rest can still be collected |
| Titans: meter, knock-down, jack, punching a player and being punched | same health on both, each hit once |
| Four copies, two of them killed, one while riding | the others agree, the titan can be jacked |
| Lobby, Start, one PC loading 5 s longer, the host killed later | one screen, one start; the message, then the main menu |
| Split screen: jack, get off, a controller unplugged | as before |

**Open:** both players dying within the network's delay of each other: no
restart, the players just come back, and the PCs agree again after some seconds.
Not tried: a real network, Windows.

## 25. Titans, restarts, attacks and dolls: what a playtest still showed

Eight things that were right on one PC and wrong on the other for a while. Most
had the same shape: the other PC was told *what* happened, but not where, or
when, or that it was its turn to act on it.

### 25.1 The player who carries the mask dies

One player on foot, the other a mask on their back. The carrier dies: nobody is
left on foot, the level restarts at the checkpoint. It did on the carrier's PC.
On the other one the old enemies stayed, then were corrected one by one.

Two reasons. The other PC's own player was "in the game" (as a mask), so the
rule from section 24.6 (nobody else in) didn't apply: a mask doesn't count now,
as in the original's own rule. And with a little delay the death was never seen:
the port writes "alive" for every other PC's player each frame, and the copy of
the dying player, being put into its owner's states, never died by itself.

Now the owner's PC says "dead" (message 18, bit 0x40 = its own alive byte is 0).
The level's rule on the other PCs reads that word, once per death, and runs as
usual: its second of waiting, then the restart.

### 25.2 Off a titan and back on

A titan somebody got off is an enemy again, and each PC had to find out by its
name and place which of the others' enemies it was. One that was spawned, came
out of a pocket or was in the save has another name on every PC: the guest's was
linked to nothing, so its next jack named no titan and the host made a second
one. Now the "get off" itself is the link: the host says which number its titan
of that step has (message 51), and the guest's gets the same.

### 25.3 The countdown of a titan left behind

A titan without a rider dies after some seconds. Each PC counted for itself, so
a jack made in time on one PC could reach the other just after the titan had
died there: it dropped its mojo, and the rider was given a new one.

The host's count decides now. When it runs out, the host waits for as long as a
jack could still be under way (a little over twice the round trip, 0.25 to
0.9 s; up to 2.5 s while a guest says it is jumping on, message 53). Then it says so (message 54),
and from there the titan can't be jacked on any PC.

### 25.4 Pocket, take out, swap

A player's repeated "yes, pocketed" was taken as a new press and played twice.
It is one step now, valid only while the titan it names is still the one ridden.
The health of a titan in the pocket goes along (message 52); before, a hurt one
came out full on the other PC.

### 25.5 Attacks: where, and which way

A state that starts an attack was played at once, the body's place and facing
came with the next position message. An attack takes its direction in its first
frame, so a turn right before it was missed. And a copy held up by something on
its way was put right only after a second: the largest gap seen was 9.7 units.

Every fight state now brings place and facing with it, for players, titans and
enemies. The copy turns before it attacks, and one that is held up for 0.35 s
is moved to its owner's place.

### 25.6 Dolls, and the jacked look

* A voodoo doll picked up by another player flies to them, like mojo does.
* A jacked titan's glowing eyes and face are switched on by its script, in a
  state that a copy skips when it is taken out of the pocket or swapped to. The
  port asks for the effect itself when it isn't running
  (`CJackingBehaviour::EnableJackedEffects`, `sub_8214DD20`).

### 25.7 Checks

Two copies unless noted, with 30 to 60 ms of delay, jitter, and 1 to 2 % loss:

| Checked | Result |
|---|---|
| The carrier dies, 8 times in a row, host or guest | the same new enemies on both |
| Three copies, one killed in the fight, the carrier dies before and after | the same |
| Off and on again after 1.2 to 3 s, host and guest, 10 times | same titan every time |
| The same in another area, 70 units away | same titan, same health |
| On again 3 to 7 s after leaving, around the end of the countdown | same titan, no second one |
| Pocket, take out, swap, a hurt titan | kind, pocket and health equal at each step |
| Facing at the start of 9 attacks | 0 to 3 degrees apart |
| An enemy titan's states, and hit while it holds its heavy attack | 80 ms later, within 0.45 units |
| The fight with loss | 88 states sent, 87 played, half within 92 ms, 95 % within 210 |
| Dolls, picked up by either | the flight on the other PC, the count on both |
| The guest's PC killed on a titan | the host drops them out and plays on |
| One PC, two players | as before |

**Open:** an enemy knocked through the air can be up to 4.7 units apart until it
lands. A lost packet makes its state up to 0.7 s late. Not tried: a real
network, Windows.

## 26. Steam's library hid the controllers (2026-12-24)

With Steam picked in Play Online and its library next to the game, no
controller was listed any more: not at the start, and not after plugging it in
again. With `--online_network=1` (direct IP, Steam never touched) the same
controller was there.

**Cause.** `SteamAPI_Init` writes into the game's environment, as Steam does
for a game it launches. A small library that logged every `setenv` call showed
`steamclient.so` writing, among others:

| Variable | Effect on SDL |
|---|---|
| `SDL_GAMECONTROLLER_IGNORE_DEVICES` | a long list of controllers to act blind to; the connected one was hidden by it |
| `SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1` | use Steam's virtual controller instead |
| `SDL_GAMECONTROLLER_USE_BUTTON_LABELS`, `SDL_JOYSTICK_HIDAPI_STEAMXBOX`, `SteamVirtualGamepadInfo` | details of the same |

Steam starts before our controller code, so SDL read all of it. No virtual
controller appeared for a game started outside Steam: the real one was hidden
and nothing replaced it. The device itself was not locked (an exclusive grab
from another program succeeded while Steam had it open).

**Fix.** `ControllerEnvironment` in `src/net/steam_api.cpp` remembers these
five before `SteamAPI_Init` and puts them back right after. A game started
FROM Steam has them already before that point: they stay, so Steam Input keeps
working there.

**Checks (Linux).** Steam on: controller missing before, listed after ("5
controller settings it made put back" in the log). With an ignore list set
before the start, as Steam would: still respected. Not tested: Windows, and a
real start from Steam with its virtual controller.

**Windows was wrong:** there the same fix took the last controller away.
Section 28.

## 27. Ten problems from a playtest: one view per PC, and what split screen had already solved (2026-12-24)

A long online session between Linux and Windows brought ten reports. Most of
them had one root: the original game knows **one** screen, so it has one
camera, one listener, one "focus player" and one area it draws. Split screen
([70](70-split-screen.md)) had to give each player their own of all of these.
Online, each PC still ran the original's version, and that follows player 1.

| What the original has once | Split screen | Online, now |
|---|---|---|
| Camera | one state per player, swapped in and out | this PC's player only (`RunOnlineCamera`) |
| Focus player (game object +40: drawn area, zones, listener) | the view's player while it is drawn | always this PC's player (`KeepOnlineFocus`) |
| Ears | the nearest view's listener | this PC's player (`CrashMomOnlineEars`, 0x822D68E0) |
| "Which way is the stick?" | that player's camera | the owner's camera, sent along with their controls |
| Dig spots | only the digger goes | only the digger goes |
| Scene that moves everybody | one step for all | one step, announced to every PC |

Protocol 16; messages 55 (warp) and 56 (progress). Sections 27.1-27.9 are the
reports, 27.10 is what the tests found on top.

### 27.1 The house empties itself

One player used the face machine in Crash's house, and on the other PC every
usable thing disappeared. That machine takes the user to another screen by
**unloading their level**. The host's PC destroys its actors then, and
`world_sync` told the guests "this one is gone" for each. Now the game's
"destroy all actors" (`sub_820B2D10`) marks the time, and nothing destroyed in
it is announced (`LevelGoesAway`).

### 27.2 Digging takes everybody along

The spot's script ran on every PC, because a use of an interactable is played
again for the partners. Screens and dig spots now belong to the PC that used
them (`InteractionOpensScreen`), the "force everybody into the backpack" step
only hears the digger (`IsDigObjective`), and the teleport step moves one body.

### 27.3 Ears

The listener sat on the line from the camera to the first player in the
camera's list = player 1 everywhere. Measured with two players 54 units apart:
the guest's ears were 9 units from the host and 46 from their own player; now
2.4 from their own.

### 27.4 The story left a guest behind

Three separate gaps: the "mission changed" steps ran only where the talk had
happened (now STORY steps, the host's word); a collectible taken far away never
counted for the others (`progress_sync`: flags, missions, the current mission);
and a teleport ("somebody is in this spot -> move the players") moved only the
PC whose player stood in it. Such a WARP is now announced and runs everywhere.

### 27.5 Upgrades counted twice

The partner's level-up arrived as a new total **and** the script's own "+1" ran
here as well. The steps that add (`sub_822E0F98`, `sub_822E0FF0`) are answered
once per event.

### 27.6 One frozen frame while hanging or climbing

A copy gets its owner's stick, but the game read it through *this* PC's camera:
left could mean "into the wall", and the animation had no speed. The owner's
camera now travels with the controls. The host moves sideways, both PCs watched:

| | Host's PC | Guest's PC |
|---|---|---|
| Climbing wall, mean movement of the skeleton per frame, before | 0.63 | 0.17 |
| Climbing wall, the same, now | 0.63 | 0.62 |
| Ledge, frames in which the skeleton stands still, before | 0-1 % | 6-25 % |
| Ledge, the same, now (10 moves) | 0 % | 0 % |

A ledge is not marked in the level: it is every edge between a wall
(normal y within 0.2756 of 0) and a floor (normal y over 0.7071) whose
materials don't forbid it (`sub_8224D6F8`). A script over the loaded collision
meshes listed all of them, which is how a test spot was found.

### 27.7 Attacks facing the wrong way

A copy holds its owner's facing for the start of a hit. It was let go only once
the snapshots came within 7 degrees of it. In a half turn they step over that,
and the copy kept the old way for 0.19 s longer. Of 19 attacks with a real turn,
6 were wrong for 17-18 % of the hit, all of them turns of 135 or 180 degrees.
Now none of 40 (half without delay, half with 50 ms and 2 % loss).

### 27.8 Watching, and the reticle

A dead player's PC follows the lowest partner on foot (`OnlineViewPlayer`),
camera, ears and area together. Somebody back on foot no longer keeps the
mask's reticle.

### 27.9 Back to the first menu

Left, removed, host gone or lost: the main menu opens on its first items. Tried
through the lobby with three copies: a guest quits, the host quits, the host
removes one, the host's PC is killed; then a second game in the same run.

### 27.10 Found by the tests

* **Loading for good.** Two players in a door at the same moment gave the area
  change two numbers, and each PC waited for the other's. One door has one
  number now, and a wait with no load behind it closes itself.
* **Copies frozen after every small scene.** Other players' bodies are left
  alone while a cutscene places everybody: 4-5 s from every "cinematic" step.
  The game runs that step at a scene's *end* too. So after each scene the
  partners stood still for 5 s, in the test 52 units from their owners. The wait
  now ends with the scene: back in place after 0.4-0.7 s.
* **A lost PC teleports everybody.** A guest's PC was killed 0.35 s into a
  teleport. The last known spot lay inside the trigger, the body was put back
  there after each trip, and everyone was sent off again every 5 s until the
  connection timed out. A PC silent for over 1 s no longer moves its body.
* **Two players wedged into each other** after some teleports, offline too:
  [26](26-more-local-players.md) section 76.
* **A frozen host** (once, while loading a second game) left a log that simply
  stopped. Not reproduced in the same steps. `debug/hang_watch` now writes the
  game's own call stack when the main loop stands still for 12 s, and again
  after 30.

### 27.11 Checks

Two and three copies on one PC, about half of the runs with somebody lost, dead
or leaving. Split screen against the build before, same input: 1,143 frames for
two players, camera and bodies identical. Four players on one screen: dig,
teleport, level-up, door.

**Open:** a real network and Windows; the frozen host's cause. The build BEFORE
this work ended itself once about a second after launch (the C library found
damaged memory, in the sound thread). Both builds then ran clean under glibc's
strict memory checker (start, a save, a walk through a door), so its cause is
unknown and may still be in the game.

## 28. Windows: Steam's controller is the only one left (2026-12-25)

After section 26's fix, a Windows player's controller did nothing. Two logs of
the same build on the same PC, three minutes apart:

| `steam_api64.dll` next to the game | Log |
|---|---|
| no | "Xbox One Controller = player 1" |
| yes | "5 controller settings it made put back", then only "Keyboard and mouse" |

**Cause.** Section 26 took from Linux that no virtual controller comes for a
game started outside Steam. On Windows one does, by another road:

* Valve's documentation on [gamepad emulation](https://partner.steamgames.com/doc/features/steam_controller/steam_input_gamepad_emulation_bestpractices):
  on macOS and Linux a driver provides it, on Windows Steam's overlay hooks
  XInput, DirectInput, RawInput and Windows.Gaming.Input inside the game and
  puts an emulated Xbox controller there.
* That overlay is always in the game. Disassembled, `SteamAPI_Init` in
  `steam_api64.dll` ends with: is `gameoverlayrenderer64.dll` loaded? If not,
  load it from Steam's folder. The only app left out is number 769, Steam
  itself. Who started the game plays no part.
* SDL drops Steam's controller (USB maker `28de`, model `11ff`) unless
  `SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD` is set
  (`SDL_ShouldIgnoreGamepad`), and reads that variable afresh every time. It
  was one of the five put back.

So the overlay had replaced the real controller, and the replacement was
refused.

**Fix** (`ControllerEnvironment`, `src/net/steam_api.cpp`). On Windows two of
the five stay as Steam wrote them: the one above, and `SteamVirtualGamepadInfo`,
a file that says which real controller each virtual one stands for. The ignore
list is still put back, for controllers Steam doesn't take over. Linux is
unchanged.

**One controller, two players?** With the ignore list gone, a controller that
SDL reads by a road the overlay doesn't cover could show up twice, as itself
and as Steam's copy, and take two places. `SteamDuplicates`
(`src/input/native_controllers.cpp`) skips one real controller for each copy:
the model the copy names, or, for a copy that names none, one on Steam's list.
The button pictures follow the real model behind a copy.

**The log now says what is connected**, at the start, after five seconds and at
every change: `Native controllers: connected: ...`, on Windows with what XInput
answers in this process (`slot 1 = 28de:11ff` = Steam's stands there), and
whether the overlay is in the game.

**Checks (Linux).** The skipping rule with controllers made inside a test
program (SDL's virtual joysticks): none, copy only, copy + original in both
orders, a second controller Steam doesn't handle, two copies: 8 of 8 as
intended. Then the game itself, with a stand-in for Steam's library that writes
the same settings, and test controllers with the makers' real numbers:

| State | Result |
|---|---|
| setting missing (Windows before this fix, as far as SDL is concerned) | Steam's controller isn't listed at all |
| setting there, Steam's copy + the original + another controller | two players, the original skipped, button presses arrive through the copy |
| the copy doesn't say what it stands for | the same, by Steam's list |
| the copy appears during play and goes again | the same player keeps playing, first on the copy, then on the original |

**Open:** real Steam on Windows. The cause is read from the two logs, Valve's
documentation and the code of both libraries; nobody has seen the fix work there
yet.

## 29. Mirrored bodies, a full list, digging and spectating (2026-12-25)

Eight things from the first long session on exp-3, each reproduced with two
copies on one PC (60 ms delay between them, frame rates of 60 to 400), fixed and
measured again. Seven were ours; the eighth turned out to be the original's own
timing.

### 29.1 Models switched inside out

![A mirrored enemy on the host's and the guest's screen](../images/online-inside-out-copies.jpg)

Enemies, now and then a partner, stood there showing their insides until they did
something. Joint rotations, scales and animations were all sound. The world
matrix wasn't: the host's copy of such an enemy had determinant -1, the guest's
+1.

**The game mirrors bodies on purpose.** An animation made for one side is played
for the other side on a body flipped left to right. Message `0x11` says so (kind
0 = toggle, else the value at `+0x14`), and two parts of a character listen:

| Part | What it does |
|---|---|
| physics, `sub_8217E330` | bit `0x08` of the byte at `+0x110` of its placement record; the matrix writer `sub_8217BC40` then writes the right-hand row negated |
| drawing, `sub_8218AEC8` | bit `0x80` of the drawable's `+0x194`: the other side of each triangle is the outside |

Every place that turns a copy the way its owner faces it wrote a plain matrix, so
"draw the other side" was left without the flip it belongs to. Enemies start
mirrored about every second time, and an action often toggles it back.

**Fix:** one function for all three places (`src/net/copy_facing.*`) that keeps
the flip. Counted over the skeletons of new enemies: before, 94 of 94 mirrored
samples on the guest were drawn wrong; after, 0 of 399.

### 29.2 A story trigger that never fires

In front of N. Gin's lab nothing happened, on either PC. The level's script was
right where it should be, but the trigger volume it waits for was "none".

All trigger volumes of the loaded areas stand in one list (`0x825A549C` begin,
end, room), and a script looks for its volume there once, when an area has
finished loading. The list has room for **84**; `sub_82175A98` leaves out what
doesn't fit without a word. One player's area and its neighbours never need more.
Online play and split screen keep the areas around every player, and on Wumpa
Island that is 84 of 84 with the lab's volume left out. Which trigger is lost
depends on the way the players came, so it can be any of them.

**Fix:** before a volume goes on with the list full, the list moves to an array
four times the size (`src/world/trigger_volume_hooks.cpp`). The scene now starts
on both PCs with the host as a mask, out of the game, or far away.

### 29.3 Digging

* **The partner's see-through ground on your own screen.** Only split screen's
  views hid other players' holes. One picture per PC is a view like that too
  (`split_screen.cpp`, the single-view road), also for the buried orbs around a
  hole. Checked with one player going in at the moment the other comes out.
* **Left behind at a door.** A script that moves everybody to another place of
  the level skipped whoever was digging. In the original that can't happen:
  with one picture everybody else becomes the digger's mask. Now the digger comes
  up first and along (`BringUpDigger`), in split screen as well.
* **Digging in the open.** A player who lets go of a mask asks the level flag
  `PlayerDigging` whether to appear under the ground. One flag for the level: with
  a digger anywhere, or one who left without the spot's exit, every mask did so
  wherever it was, over and over. The question means "is the one carrying me
  digging?", and that is answered now.
* **Doors inside a level** follow the rule of level exits: refused, with the
  card, while a partner has a menu open, stands at a save totem or is in a
  conversation. A door that catches somebody who is falling always works.

### 29.4 Out of the game: the body on a shoulder, the camera on a rock

* **The body.** The owner's fight state "dead, out of the game" (1055) reached the
  partner's PC a moment before the news that they are out, at high frame rates
  always. Put on a copy that still counted as playing, it hid and attached him
  once, and the real drop-out right after found him hidden already and left his
  parts switched on. The states of being out (1051, 1053, 1055) are now left to
  the drop-out itself.
* **The camera.** A dig carries the partner's copy through the ground, past the
  level's death zone (`CDeathTriggerVolumeBehaviour`, `sub_8213D120`). The zone's
  message also tells the camera to stay where it is while somebody falls, and
  that point stayed on the copy for good. Whoever watched that partner from then
  on, dead or as their mask, looked at a rock. A copy's life is its own PC's
  decision, so the zone's message no longer reaches it unless that PC says they
  are dying. Both PCs' cameras are now within 0.3 units of each other through
  digs, masks and deaths.

### 29.5 Skipping movies

* **The flashing prompt.** A guest's PC presses START by itself until its player
  is in the game. During a movie START shows and hides the Skip prompt: eight
  times in nine seconds. No such presses in cutscenes and movies any more.
* **The loud skip.** A finished vote answered "yes" in every frame until the movie
  was gone, and each yes started the sound again. Peak level right after the
  skip: 28,735 of 32,767 before, 2,873 now. One yes per skip.

### 29.6 Collectibles: not late

A pickup was measured in both directions. The partner's count, message and
counter follow the collector's by the network delay and a frame or two (0.14 s at
60 ms delay; in the session itself the doll cards came 0.03 to 0.05 s apart).
What makes them feel late is the original: an item flies half a second before it
counts, and the first capacitron's script waits two seconds between "Capacitron
Collected" and "1/6".

### 29.7 Open

A door during a partner's conversation uses the same check as the save totem,
which was tested; the conversation itself wasn't.

## 30. The other PC goes away while someone is at the outfit chest

Two copies in Crash's house, one of them stopped dead:

- **The guest's PC**, at the chest's question: the host plays on, the guest drops
  out after the usual 15 s, and the chest opens again for the host.
- **The host's PC**, with the guest at the question: the guest was **stuck**. The
  page was closed for them, but the question box is an object of its own (front end
  +172) and outlived it: it stood behind "The host isn't responding" and kept every
  press to itself. Leaving a session now puts an open question away, whichever
  screen asked it (`net/leave_session.cpp PutQuestionAway`, the box's own reset
  `sub_8225E1D8`, no answer given).

Also checked: both at the chest at once, each with their own page; the outfit
shows on the other PC half a second later.

## 31. A stuck level, two tilts, gloves without power and a loud pause (2026-12-31)

A long session, a Windows host and a Linux guest with a round trip of about
0.3 s. Two copies on one PC with the same delay (`debug_net_lag_ms`) reproduced
most of what it showed.

### 31.1 The first Ratcicle fight never began

**Seen:** two Ratcicles in the cutscene, one of them left standing there
afterwards, nobody to fight, the level stuck. Two rules of the port, each right
for what it was made for, met a script they didn't know.

The scene is told by two scripts at once. One shows a calm Ratcicle from afar and
takes him away again 0.15 s into the scene; the other, after the scene, is the
fight:

| script `6A611C14..` | script `6742B409..` |
|---|---|
| `CActionSpawnEnemy` (group `50000EA6`) | `CRequirementTriggerVolume` |
| flag, `CRequirementWait` 0.15 | `CActionSpawnEnemy` |
| `CActionClearSpawnGroup` `50000EA6` | "nobody of the group is left" |
| | `CActionTeleportActor`, victory scene |

* **The second Ratcicle:** "an area in use is not cleared" (findings/70 s.26)
  refused the clean-up, because players stood there. Its exception for cutscenes
  (section 24) looked for the cutscene in the same script; here it is in another.
  Now a script's clean-up always happens when the script spawned into that group
  itself, or spawns enemies, or plays a scene or a movie. What stays protected
  are the areas' housekeeping scripts (volumes, clears, props, villagers).
* **No fight:** a teleport inside a level counts as a "door", and a door is
  refused while a partner is in a menu (section 29). The teleport at the END of the
  fight made its trigger a door, a cutscene counts as "in a menu", and the
  partner's PC was still 0.3 s inside it: "shut until everybody has stepped out",
  and the volume is the whole arena. Now a way out counts only when no enemy is
  spawned or waited for between the trigger and it (of 31 scripts with a way out
  on Wumpa Island, this one alone changes), and in the last moments of a scene a
  door only waits, without the card and without being shut.

Checked at 0.3 s: the guest walks in; the host stands at the save totem's
question meanwhile; the guest's PC is killed during the scene. One Ratcicle each
time, the fight runs, and after the jack the script goes on to the victory scene.

**And then the guest's game crashed**, every time, once the fight could be won
(delay or not). The script fades the picture in the very moment the titan is
jacked, and a fade is drawn like the loading screen:

* the host's PC took it for a load and announced the jack only 4 s later, inside
  the victory scene;
* the guest's window "leave the copies alone during a scene" was over after 5 s,
  the scene takes 8: player 1's copy was put on the titan while the scene held both;
* a copy gets on without going through the jack's own states, so the titan stayed
  "stunned". That state ends after some 9 s with the titan's DEATH, and the death
  calls an enemy's script function (`SpawnStuff`) on its rider, who has none.

Now a script's fade is no load (`session_sync::OnlyAFade`: the front end never
leaves 489): the jack is said and made at once. The window lasts as long as the scene
is on the screen. A copy that has just got on takes the owner's titan state at once,
scene or not, and an owner's newest titan state is never "too old". A titan the
scene did remove is made anew. Checked with the host and with the guest as the
rider: health 70 of 70 on both PCs, the copy 0.00 to 0.06 units from its owner while it
walks and attacks.

### 31.2 Balancing platforms: the host's tilt

Everybody's weight counts on every PC and adds up (0.067 and 0.056 rad after 2.4 s
for one player each, 0.156 for both). But each PC worked out the tilt alone, from
copies that walk where their owners were a moment ago, and the big stone platform
hardly springs back, so every difference stayed. Two players walking about on it
for 22 s, the difference between the two PCs:

| | mean | worst |
|---|---|---|
| no delay | 0.002 rad | 0.004 rad |
| 0.3 s, before | 0.079 rad | 0.210 rad (12 degrees) |
| 0.3 s, now | 0.002 rad | 0.019 rad |

`net/platform_sync`: the host sends the angles and speeds of moving platforms 20
times a second; a guest still works them out itself and is eased toward them.

### 31.3 The red gloves (4x damage)

A guest with the gloves hit for 1 on the host, a host with them for 4. The gloves
are a second state of Crash's fight tree (`HLDamageMultiplier`, 18 s), started by
the pickup's amount; the host counts a guest's blows by its own copy of that
player, and that copy was given nothing. Copies get this one kind (0x0C) now: 4 per
punch on both PCs, and everybody sees the gloves.

### 31.4 One player's business on another's PC

* **Dig music:** one byte in the music manager (+0x3D) says "somebody digs". It is
  answered for the player this PC shows, during the manager's update.
* **A partner's mojo flying to this PC's corner:** orbs a script hands straight to
  a player (a reward) never went through the pickup messages, so they made the
  whole flight on every PC. That last part is for the collector's own screen.
* **Pause:** offline a pause fades everything to silence. Online nothing was done
  (holding the sounds let them all out at once on closing, and scripts wait for
  spoken lines). `net/pause_quiet` turns each playing sound's own volume down
  instead (voice +0x58), but for the menu's: silence within a second, nothing
  piles up, scripts go on.
* **Hits on a paused player:** punch, heavy, spin, jump attack, dash and a ridden
  titan's blows, in both directions at 0.3 s: none does anything. Not reproduced.

### 31.5 Session Settings: Skip Conversations

A skip ends the conversation on every PC, so it is a rule of the session now
(`net/lobby.h`, a fourth one; protocol 18). The Gameplay row is greyed out in a session.

### 31.6 Not reproduced

* **No names over the heads for the host until the first cutscene.** The log says
  both were drawn. A stale picture on the graphics card fits; the texture is sent
  twice more now, and the log says when a name is missing.
* **Coco without her "!".** The mark is one message, sent once, to an actor
  spawned moments before. It is sent twice more now (`net/villager_marks`).

