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
