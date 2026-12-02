# Shared Wastelands 0.4.5 — netcode review: movement and combat desync

**Reviewed commit:** `b678fa8` (0.4.5), `Jernee/Shared-Wastelands` (fork of `Melaus123/Shared-Wastelands`).
**Date:** 2026-12-02.
**Scope:** movement desync, combat desync, enemies teleporting in combat, enemies rubberbanding in combat, and the systemic issues behind them.
**Method:** static review of the source at the commit above. No in-game run was possible here, so every behavioural claim is tied to a file:line; anything inferred is marked as such. This is a design review and an implementation brief, not a patch.

---

## 0. TL;DR

The four symptoms are not four independent bugs. They are the predictable output of four design choices:

1. **A remote character is still a fully simulated character.** The receiving game suppresses its AI *decisions* but keeps its locomotion, pathfinder and physics, then tries to steer it toward delayed position samples. A simulated body cannot be made to reproduce another body's path this way. The code's own comment admits the controller has no stable operating point: the arrival deadband produces "about five start-stop transitions a second, on exactly the puppets that are working" (`replicate.cpp:125-140`).
2. **A fight is simulated twice.** `nativecombat` is on by default (`combat.cpp:8001`). On combat mode the copy's AI gate is *released* and the normal drive is suspended, so the copy fights with its own AI; throughout the window a reconcile pull drags it toward the owner's stale position at 20–60 u/s, and when the window closes it is teleported if the drift is at least 2 units (`replicate.cpp:4044-4245`, `combat.cpp:11821-11880`, `replicate.cpp:7976`). That pull is the rubberband, and the close snap is the teleport. For an NPC copy there is not even a decision sync: `FIGHT_CHOICE` applies only to player-character copies (`combat.cpp:6761`), and the target field `+0x290` is never written (`fightchoice.h:42-43`).
3. **Error is recovered by snapping, not by smoothing.** A copy more than 250 units from its owner is teleported (`kLostDist`, `replicate.cpp:296`, `4861`); a combat window closes with a teleport if drift is at least 2 units (`combat.cpp:8043`, `11215`); spawn, handoff and zone paths place bodies outright.
4. **Live traffic shares one unbounded FIFO with bulk records.** On the direct session link a reliable message of 1 MB or more trips the mod's own `NetFull` gate and **stops every send, including MOVE, for the message's whole drain** — 1.28 s per MB at 80 ms RTT (`sendbound.h:55-56`, `302`, `937`; `enet_transport.cpp:569-574`). The reliable queue is explicitly unbounded (`sendbound.h:23-25`), and combat events have no timestamps, so a SWING delivered 30 s late still creates a fresh 5 s credit on arrival. Bundling is disabled on the session link (`enet_transport.cpp:686`), so a 100-character world emits ~1,000 small packets/s.

| What the player reports | Most likely causes |
|---|---|
| Remote player slides, lags, stop-starts, takes corners wide, then snaps | R1, R4, R7, R9 |
| Enemy rubberbands during a fight (slides back and forth) | R2 (the reconcile pull inside the window) |
| Enemy teleports at the end of a fight, or onto a body | R2, R3, R11 |
| Blows land late, miss when they looked like hits, or hit from nowhere | R5, R10 |
| Everyone freezes for seconds, then remote characters burst/jump | R8 |
| NPCs vanish or teleport when someone joins/teleports; same NPC on both screens | R11 |
| Extra crowd of NPCs in a town both players are at | R11 (ring-1 presumption / twins) |
| A fight continues after one side stopped or died | R10 (stale SWING credit) |
| Large-group fight: enemies slide, converge from all sides, teleport into melee and hit | R13, R2, R3 |

Tuning these constants makes the artifacts rarer or smaller. It cannot remove them, because the copy is being asked to *simulate* its way to a position instead of *being* at that position, and because the transport can hold a live fight behind a record transfer.

**If you only do two things:** ship WP0 (transport hygiene) and WP1 (fixed-rate, sequenced MOVE). They do not change who simulates what, so they are low-risk, and they remove the worst stutters: the frame-rate-coupled 2.5 Hz at 30 fps, the out-of-order backstep, the 1–6 s MOVE blackout behind a record, and the 30 s stale combat events. The architectural fix (WP3–WP7) is what removes rubberbanding and combat teleports; WP0/WP1 make the current design as good as it can be while that work lands.

The fix is a change of control law, not more probes:

* remote-owned characters become **ghosts**: AI-gated, path-free, position-driven from a fixed-rate snapshot buffer;
* all remote characters share one **playout delay**, so relative geometry (and therefore fights) stays coherent;
* combat decisions stay with each character's owner; copies **play** combat, they do not decide it;
* damage is validated by the victim's owner against a short position history (rewind);
* corrections are continuous and bounded; teleports remain only for explicit teleports and load boundaries.

The rest of this document documents the current behaviour (section 1), ranks the root causes (section 2), specifies the target model (section 3), breaks it into work packages (section 4), defines acceptance tests (section 5), and ends with a paste-ready brief for Claude Opus 5.5 (section 7).

---

## 1. What the code does today

### 1.1 Authority and streaming

Kenshi's world is divided into sectors of 4608 units (`zones.cpp:44-45`). The world server's **AREAMAP** decides which game invents and simulates the NPCs of a sector: each game reports its kept/loaded areas once a second, the notebook's sweep names a holder, and every game applies the broadcast map (`zones.cpp:1421-1455`, `2660+`; `store_main.cpp:1240-1347`). The old session-link `MSG_ZONES`/`MSG_SECTORMAP` path is dead (`session.cpp:1323-1329`; `zones.cpp:1486-1495`). Player-faction characters are owned by their player.

The owner streams **every owned character that has been announced to the peer**:

* `ReplicateTick` walks the mirror and calls `SendMove` for each (`replicate.cpp:6910-6940`);
* the cadence is every 12th main-loop tick (`kSendEveryTicks = 12`, `replicate.cpp:123`; the gate is `replicate.cpp:6880`);
* the comment assumes a ~118 Hz pump, i.e. ~10 Hz. The same file elsewhere plans for a 20 fps authority (`replicate.cpp:160-200`) and states the interval is `12 / authorityFPS` — 0.6 s at 20 fps (`replicate.cpp:219-222`). `ReplicateTick` is called once per rendered frame (`command_channel.cpp:596-619`). The real rate is therefore **`FPS / 12`**: ~10 Hz at 118 fps, 5 Hz at 60 fps, 2.5 Hz at 30 fps, 1.67 Hz at 20 fps. The interval is not fixed time, and nothing enforces or reports the actual rate.

A MOVE is 40 bytes (`session.cpp:3112-3122`):

```
uid u32 | x,y,z f32 | velX,velZ f32 | desiredSpeed f32 | faceX,faceZ f32 | stamp u32
```

It is sent on the unreliable lane (`transport.h:336-339`) with `ENET_PACKET_FLAG_UNSEQUENCED` (`enet_transport.cpp:516`), so datagrams may arrive out of order. **There is no sequence number.** The receiver treats each MOVE as a level: the *last arrival* overwrites `p.tx/p.ty/p.tz` and `lastMoveAt` (`replicate.cpp:5310-5325`), while the follow recording separately rejects an older *stamp* (`followplay.h:180-200`). An older packet that arrives late therefore moves the aim backward and refreshes the staleness clock, even though it is dropped from the recording.

### 1.2 How a copy is moved

The copy's AI decisions are gated by `SuppressCharacter` (`ai_spike.cpp:876`), which blocks `AI::periodicUpdate` on the AI worker. The gate does **not** stop locomotion: a suppressed character keeps walking on its last steering vector (`replicate.cpp:1984-2010`), which is why the drive has to stop it explicitly.

The follow drive (`src/common/followplay.h`) records the owner's reports with owner timestamps and replays them at `now - clockOffset - D`:

* `D = 2 × measured report interval`, clamped to **0.15–0.30 s** (`followplay.h:66-70`, `225-232`). The interval is measured from arrivals, but the delay is **only re-read while the owner stands or a stop is held** (`replicate.cpp:5305-5311`); a continuously walking character runs on the default 0.2 s or its last standing value. At 40 fps and below the 0.30 s cap makes `D` shorter than one sample interval, so the target sits between the newest sample and the next one and the drive extrapolates 50 ms, then holds, every cycle.
* interpolation is a straight line between samples; extrapolation is capped at **50 ms** (`kExtrapMaxSec`, `followplay.h:68`);
* the clock offset is the minimum `(arrival - owner time)` over a 5 s window (`followplay.h:258-272`).

The copy is then moved by one of three mechanisms:

1. **Pathfinder.** For a player's copy, `FollowPathEnter` returns true whenever the owner is moving and a heading exists (`followplay.h:330-336`). The engine pathfinds the copy to a point ahead of the delayed sample. Path entry is at 6 units, exit at 3 (`replicate.cpp:958-959`). Path requests are asynchronous and budgeted (`PathServeRank`, `PathTakesLeftover`), so the copy can stand still while the path is planned, then walk.
2. **Direct push.** `steerDirectly` toward the aim with a per-frame cap (`DriveTowardAim`, `replicate.cpp:1970-2075`). `desiredSpeed` is raised to catch up: up to 2× and a **45 u/s cap** (`replicate.cpp:836-837`), with `runboost` able to exceed the owner's run speed.
3. **Never-past halt.** The copy is stopped when it is level with the newest reported point along the heading (`followplay.h:290-301`; `FollowDriveStep`, `replicate.cpp:2655`), and restarted only when the owner is 6 units ahead (`kRestartAhead`). This produces stop-start motion at exactly the speeds where the replay is otherwise healthy.

The copy's animation is fed from its own position by `CharMovement::update` — the code states this at `replicate.cpp:4133-4136` — so its gait is a function of how the *local* body moved, not of the owner's animation.

### 1.3 Combat

`g_nativeCombat = true` (`combat.cpp:8001`).

On `MSG_COMBATMODE` ON, the game:

* enters combat mode with the target handle (`combat.cpp:11520-11550`);
* injects a `TASK_MELEE_FOCUSED` order (`InjectAttackOrder`);
* **releases the AI gate** (`SuppressCharacter(c, false)`);
* sets the puppet's native-window flag, which stops the normal path/push drive (`replicate.cpp:4044-4060`); the combat reconcile below still runs.

Inside the window the copy's own combat AI owns the legs and the fight. The normal drive is out, but the H016 reconcile still measures drift (`replicate.cpp:4044-4120`) and applies a continuous position pull:

* error × `1 - exp(-dt / 0.15)`;
* cap 20 u/s, boosted to 60 u/s beyond 5 units of error;
* absolute cap 0.8 units/frame, deadband 0.5 units (`replicate.cpp:576-590`, `4180-4245`).

On the owner's OFF edge, or when drift exceeds 250 units on a fresh sample, the window closes:

* gate the AI, wait out the in-flight pass, clear orders (`CloseNativeWindowSteps`, `combat.cpp:11343-11410`);
* `FinishNativeClose` teleports the copy if drift is at least 2 units (`combat.cpp:8043`, `11207-11240`).

Damage is split by direction (`src/common/meleewire.h`):

* an NPC's blow on a player character, and a blow between two player characters, are decided by the **victim's** game (`HIT` is the victim owner's report);
* a player character's blow on an NPC that another game runs is decided by the **attacker's** game, because the attacker's engine is the one that ran `hitByMeleeAttack` on the NPC's copy; the NPC's owner then applies the wound (`MELEE_DECIDED`).

In both cases the deciding engine sees the other body as a **delayed copy**, and there is no range rewind. For the attacker-decided case that is structural: the hit is rolled against the copy. For the victim-decided case the victim is real but the attacker's copy is late, so the swing can be detected at the wrong place/time. That is why a blow can land that the victim's player did not see, or miss when it looked like a hit.

### 1.4 Failure recovery

The main corrective paths:

| Path | Trigger | Action | Evidence |
|---|---|---|---|
| Far snap | `dist > kLostDist` (250) on a fresh sample at a progress-window edge | `TeleportOnOwnerFloor` to the owner's last point | `replicate.cpp:296`, `4861-4960` |
| Native close snap | window closes with drift ≥ 2 | `SnapPuppetToAuthority` → teleport to owner's point | `combat.cpp:8043`, `11215`, `replicate.cpp:7976` |
| Stuck/catch-up snap | stalled progress window | placement at the owner's point | `replicate.cpp:4700-4720` |
| Spawn/adoption | SPAWN or take-over | `TeleportCharacter` to the owner's position | `spawn.cpp:13147` |
| Zone unload | owner in an area not loaded here | retire or re-place | `replicate.cpp:4888-4900` |

Each of these is a visible discontinuity. The 250-unit far snap is large enough to be unmistakable; the 2-unit close snap is smaller but fires at the end of any fight where the two simulations drifted by more than a couple of metres.

### 1.5 Transport

Two lanes (`transport.h:336-339`):

* `CH_RELIABLE` (0): ENet reliable, ordered, **one global FIFO** for every message class.
* `CH_UNRELIABLE` (1): ENet unreliable, `UNSEQUENCED`. MOVE is 45 bytes on the wire; there is no bundling on the session link (`enet_transport.cpp:686`), so a 100-character world emits ~1,000 small packets/s.

The reliable lane has three compounding problems:

1. **A hard 64 KB per-RTT window.** No bandwidth is set, so ENet uses `ENET_PROTOCOL_MAXIMUM_WINDOW_SIZE = 65536` (`enet_transport.cpp:197,217`; `protocol.c:1470`). At 80 ms RTT that is 800 KB/s shared by SPAWN, CONTEXT, CLOTHING, PARITY, RECORD, HIT, SWING, COMBATMODE and everything else.
2. **The mod's own `NetFull` gate** (`kNetBytesMax = 1 MB`, `kNetCountMax = 1024`, `sendbound.h:55-56`) is checked **before** the unreliable branch (`sendbound.h:302`, `937`), and it counts bytes sent but not yet acknowledged (`enet_transport.cpp:569-574`). On the session link there is no live-first budget, so a reliable message ≥ 1 MB blocks **every send including MOVE** for its whole drain: 1.28 s per MB at 80 ms RTT, 5.8 s for a 2.6 MB record at 150 ms. MOVE then resumes as a burst (newest-per-uid coalescing).
3. **The reliable queue is explicitly unbounded** (`sendbound.h:23-25`): "the waiting list grows instead — that is the back-pressure". Nothing expires, sheds, or prioritises. HIT, SWING, SWING_END, COMBATMODE, FIGHT_CHOICE, BLOCK_PICK, SHOT_FIRED and HAND are all must-deliver on that queue, and **none carries a timestamp**. A 30 s backlog therefore delivers a 30-second-old combat exchange in order, and the receiver applies it (`swinggate.h:44` has a 5 s life measured from *arrival*, not from the event).

On Steam the problem is worse: one strictly ordered reliable stream per connection (`steam_transport.cpp:24-27`), a 4 MB send buffer (`:314`), and unreliable MOVE is silently dropped when the buffer is full (`:905-912`).

AREA routing adds a delivery gap that reliability cannot cover: every character-stream type is routed `kRouteArea` by the sender's current sector (`liverelay.h:313-316`), and the world server forwards to games whose 1 Hz area report names that sector (`store_main.cpp:5010-5016`). For up to ~1 s after a game loads a sector, a reliable HIT or SWING can be handed to a relay with **no destination and dropped**; the sender believes it succeeded. The relay's own counters name this bucket `areaNone`.

The timing clock is a separate weakness: the wire stamp is `QueryPerformanceCounter` milliseconds since *process start*, kept to 32 bits (`replicate.cpp:5365-5370`), so it wraps at 49.7 days and has a different origin per process. The offset is `min(arrival - ownerTime)` over two 2.5 s buckets (`followplay.h:258-272`) with no slew limit, no timeout, and no reset on silence; an unstamped MOVE sets the offset to **zero** (`replicate.cpp:5192-5203`, `session.cpp:1028`), which is a step of arbitrary size. `StampUnwrapMs` also wedges permanently if an owner process restarts and reuses the same slot: the new stamps are small, the old `lastMs` is large, and every MOVE from the new process is dropped as stale (`followplay.h:241-253`, `Track::Push` at `129`). `PING` cannot correct any of this: it counts frames, not milliseconds (`session.cpp:593-599`).

---

## 2. Root causes

### R1. The receiving copy is a simulated body, not a replay

**Symptom:** remote characters slide, lag, stop-start, take corners differently, and rubberband while walking; the faster the owner, the worse.

**Mechanism:** the copy has its own locomotion and pathfinder. The drive changes its *destination* and *speed*, not its position. The engine decides the actual path, acceleration, collision response and animation. Even with a perfect target, the body's trajectory is a different function of time than the owner's. Add a 0.15–0.30 s delayed target and a 1.5-unit arrival deadband, and the controller limit-cycles: the owner advances ~1.45 units per 10 Hz sample, which is less than the deadband, so a correctly tracking copy is repeatedly declared "arrived" and stopped (`replicate.cpp:125-140`).

**Why tuning cannot fix it:** a control loop whose actuator is a pathfinder cannot track a trajectory; it can only converge to a sequence of points. Convergence takes time, overshoots, and is different around every obstacle.

### R2. The combat window releases a second AI into the same fight

**Symptom:** combat desync; enemies that teleport or snap at the end of a fight; enemies that slide/rubberband during it; fights that end with bodies far from where the other player sees them.

**Mechanism:** `nativecombat` releases the copy's AI and suspends the drive, so the copy runs its own combat decisions while the owner runs the real ones. The two simulations diverge immediately (target choice, footwork, swing timing, block). For an NPC copy there is **no** decision sync at all: `FIGHT_CHOICE` applies only to player-character copies (`combat.cpp:6761`) and the target field `+0x290` is never written (`fightchoice.h:42-43`). Meanwhile the H016 reconcile runs **inside** the native window — `replicate.cpp:4133-4226` sits inside the `if (p.nativeWindow)` block, despite the comment at `4044-4046` claiming the AI owns the legs — and pulls the copy toward the owner's last sample at up to 60 u/s while the copy's AI is still walking it. That is a tug-of-war, and it is the direct rubberband. At close, if the drift is ≥ 2 units, the copy is teleported to the owner's point.

**Why tuning cannot fix it:** two AIs with different inputs cannot be kept in agreement by a position spring. The spring is what makes the divergence visible as rubberbanding instead of a clean separation.

### R3. Error recovery is snap-based

**Symptom:** enemies teleport in combat; remote players jump when they catch up.

**Mechanism:** the far snap at 250 units, the native-close snap at 2 units, the stuck snap, and the spawn/handoff placements all move the body discontinuously. The system treats a discontinuity as a correction, but the player sees it as a teleport. The 250-unit threshold is far beyond any plausible walking correction, so the only way to reach it is a genuine simulation divergence (a fight, a zone change, a path failure), which is exactly when a teleport is most damaging.

### R4. Frame-rate-coupled cadence and unsequenced samples

**Symptom:** the same scene is smooth on one machine and janky on another; movement degrades when either player's frame rate drops; occasional backward jitter.

**Mechanism:** MOVE is sent every 12th tick, not every fixed interval. At 60 fps that is 5 Hz; at 30 fps 2.5 Hz. The follow delay is derived from the measured interval and clamped at 0.30 s, so at low frame rates the buffer cannot cover one lost report. There is no sequence number; the unreliable lane is unsequenced; the receiver's raw target is last-arrival-wins. An out-of-order packet moves the aim backward and refreshes `lastMoveAt`, defeating the staleness logic.

### R5. A delayed copy is used as if it were the present, for AI and hit decisions

**Symptom:** enemies attack where you were; hits land or miss inconsistently; "the enemy ignores me" / "the enemy hits me from nowhere"; a swing that looks out of range connects.

**Mechanism:** whichever game decides a blow, it does so against a copy of the other body that is 0.15–0.30 s behind. In the attacker-decided case (player → another game's NPC) the hit is rolled on the attacker's engine against the delayed NPC; in the victim-decided case (NPC → player, player → player) the victim is real but the attacker's copy is late, so the engine's hit is evaluated at the wrong place and time. There is no rewind: the messages carry the outcome, not the attack's timestamp and position. At a walking speed of 27 u/s, 0.2 s is 5.4 units — several melee reach bands. The mod already has the data to fix this (owner stamps on MOVE, positions on both sides) but does not use it for damage.

### R6. Ownership and zone churn can re-place a character mid-fight

**Symptom:** an enemy vanishes/teleports when a player crosses a sector boundary, teleports, hands off a squad, or reconnects; sometimes two copies of the same NPC; sometimes neither game simulates it.

**Mechanism:** a fight has no ownership lease. Sector ownership, the 10–12 s post-teleport loaded-flag window, twin adoption and the two-phase handoff can all move or delete the body under a fight. R11 gives the full mechanism; WP7 gives the fix.

### R7. The controller has no stable operating point

**Symptom:** constant small jitter even on a LAN with no packet loss.

**Mechanism:** the arrival deadband (1.5 units) is larger than the per-sample advance at walking speed (1.45 units at 10 Hz), so a healthy copy is repeatedly "arrived" and stopped. The fix in the current code (lead extrapolation) helps while moving, but the stop/start interaction with the pathfinder, the never-past halt and the catch-up boost remains. The same file's own comment calls the deadband "the jank" and describes "about five start-stop transitions a second, on exactly the puppets that are working" (`replicate.cpp:125-140`). Two contradictory setpoints make it worse: the path destination is deliberately *past* the newest reported point `N` by up to 60 units (`followplay.h:327`), while the never-past rule halts the copy *at* `N` and only restarts when the owner is 6 units ahead (`followplay.h:68-70`, `284-295`). The copy is told to walk past a line it is forbidden to cross.

### R8. Live traffic shares one unbounded FIFO with bulk records

**Symptom:** everyone freezes for 1–6 seconds at a time, then remote characters burst/jump; combat events arrive late and out of context; the problem is worst when joining, loading an area, or when a character's appearance/clothing changes.

**Mechanism:** a ≥1 MB reliable message trips `NetFull` before the unreliable branch, and MOVE stops with it for the whole drain (`sendbound.h:55-56`, `302`, `937`; `enet_transport.cpp:569-574`). ENet's 64 KB/RTT window makes that drain long (1.28 s per MB at 80 ms RTT; 5.8 s for 2.6 MB at 150 ms). The queue is unbounded and FIFO, so a stale SWING/HIT behind a record is delivered tens of seconds late and still applied. On Steam there is one ordered reliable stream and a 4 MB buffer, so the same record blocks combat events outright. Bundling is disabled on the session link, multiplying packet count and loss exposure.

### R9. The clock offset can step, drift, or wedge

**Symptom:** a remote character aims ahead of where it should be for a few seconds, then snaps back; after a host restart or reconnect, a character stops updating entirely.

**Mechanism:** the offset is `min(arrival - ownerTime)` over two 2.5 s buckets, with no slew limit and no timeout (`followplay.h:258-272`). One unusually fast packet sets the offset for 5 s, so the copy aims *ahead* by the jitter amplitude; when the bucket rotates the offset can step by the whole jitter spread, which the drive turns into a jump. An unstamped MOVE sets the offset to zero (`replicate.cpp:5192-5203`). `StampUnwrapMs` never decreases `lastMs`; an owner process restart reuses the slot, produces small stamps, and every new MOVE is dropped as older than the newest (`followplay.h:241-253`, `129`). `PING` cannot measure milliseconds (`session.cpp:593-599`).

### R10. Reliable combat events are untimed, and can invert across a road switch

**Symptom:** phantom swings/hits, a blow that lands with no visible cause, a fight that continues after one side stopped, "the enemy attacked me after it was dead".

**Mechanism:** SWING, SWING_END, HIT, COMBATMODE, FIGHT_CHOICE, BLOCK_PICK, SHOT_FIRED and HAND are reliable but carry **no timestamp and no sequence number**. The character stream's road is re-chosen per send (`session.cpp:1932-1935`), so a SWING on the live road and its SWING_END on the session road have no mutual order. If SWING_END arrives first, `ApplyRemoteSwingEnd` finds nothing to end; when the SWING arrives later, `ApplyRemoteSwing` adds a swing credit unconditionally (`combat.cpp:11939`), and the credit lives up to 5 s (`swinggate.h:44`). The victim's owner can then spend it as a real wound. The same applies to COMBATMODE ON/OFF arriving around the MOVEs that establish range. AREA routing can drop a reliable HIT/SWING for a sector whose delivery set has not propagated (`liverelay.h:313-316`, `store_main.cpp:5010-5016`), and the sender is not told.

### R11. Ownership churn deletes and re-creates characters

**Symptom:** enemies vanish or teleport when a player teleports, joins, reconnects, or hands off a squad; the same enemy appears on both screens; NPCs stand still or stop reacting; a squad is lost until its area reloads.

**Mechanism:** sector ownership and character ownership run on different clocks. After a teleport the owner's own `IsPositionLoadedHere` reads 0 for ~10–12 s (`zones.cpp:593`, `628`, `680`; measured T224 at `2458-2463`); the announce pass then sends `UNLOAD` for every character in the old area (`worldsync.cpp:1252`), so the other game **destroys its copies**, while the owner's engine has the squads asleep. For 10–12 s **nobody simulates them**; then they are re-SPWNed at their new positions. Separately, save-born twins run their own AI on both games until adoption, and adoption moves the twin to the authority's position in one frame (`spawn.cpp:18728-18735`); three refusal paths leave two live bodies permanently (`spawn.cpp:18708-18715`, `replicate.cpp:6988-7003`, `ai_spike.cpp:876-926`). A handoff starts the taker's AI on XFER receipt and stops the giver's at ACK, so both simulate the same character for one RTT (`handoff.cpp:3386-3393`, `3463`); a standing dual run is resolved only by ROSTER at 5 s/30 s cadence (`liveowner.h:71-72`, `108`). A whole-or-none handoff refuses if one member's copy is missing, and the RELEASE then drops the rest (`handoff.cpp:3341-3359`, `2639`), so a partially announced squad can vanish from both games.

### R12. Suppression is not total, and physics is simulated on both games

**Symptom:** a "puppet" still reacts to things its owner never saw; its task state changes on its own; it can be pushed, fall, or get stuck in terrain the owner never touched.

**Mechanism:** `SuppressCharacter` gates only `AI::periodicUpdate` (`ai_spike.cpp:876-926`). `AI::frameTick4` runs every frame for every AI with no gate (`ai_spike.cpp:383-412`), so the puppet's task/requirements field is still serviced locally. Every copy is also a real body in the receiving engine's Havok/scene world, so terrain, collision, ragdoll and falling are simulated twice. "Authority" in this codebase means who *decides*, never who *simulates*.

### R13. Large groups turn every mechanism into a crowd effect

**Symptom:** one-on-one combat is rough; a 20-vs-20 is chaos — enemies slide through each other, converge on the player from all sides, and pop into melee range and hit.

**Mechanism:** every NPC copy gets its own native window and its own free-running AI, and each chooses its own target (`+0x290` is never written, `fightchoice.h:42-43`; `FIGHT_CHOICE` does not apply to NPC copies, `combat.cpp:6761`). In a large fight, dozens of copies can decide to chase the player while their owners fight someone else. The H016 reconcile then drags each copy toward a different owner position at up to 60 u/s while its AI walks toward the player — a crowd of bodies each pulled in two directions. The path budget is 8 requests/frame for every copy (`replicate.cpp:962`), so a large fight starves pathing and falls back to the 45 u/s push. The hit queue is 64 entries (`combat.cpp:353`), so a big exchange drops hits. And because the victim's game rolls a blow on the copy's swing, a copy that has walked to the player can wound them while its owner is far away; when the drift passes 250 units the window closes and the copy is teleported to its owner's position, which can be right next to the player — the "teleports up to you and hits you" report.

This is the single most important reason the native window must not be the default for NPCs: it lets a copy fight a war its owner is not fighting.

---

## 3. Target model

### 3.1 Separate latency from divergence

There are two different things a player can notice:

* **Latency:** a remote character is 100 ms behind. This is unavoidable and, if constant, looks natural.
* **Divergence:** the remote character takes a different path, stops, slides, or jumps. This is fixable and is what players call desync.

The current code tries to hide latency by speeding the copy up, then hides the resulting divergence with teleports. The target model accepts a fixed latency and makes the copy's trajectory a pure function of the received snapshots, so divergence is zero by construction (apart from the sampling error inside the buffer).

### 3.2 One playout clock for all remote characters

Every remote-owned character is sampled on its owner's clock and played at `now - D` on the receiver, using the same `D` for all characters. This preserves relative geometry: two remote characters walking together stay together, and a fight between them looks coherent. A per-character delay (or, worse, a per-character speed controller) destroys that.

Recommended values:

| Context | Snapshot rate | Playout delay |
|---|---|---|
| In combat, or within 15 m of a player | 20–30 Hz | 60–100 ms |
| Same loaded sector, not near | 10 Hz | 100 ms |
| Other loaded sectors / idle | 2 Hz | 100 ms |

The delay is a property of the buffer, not of the character. At 20 Hz, a 100 ms buffer is two samples; at 30 Hz, three. With a 2% loss rate, a 100 ms buffer covers one lost sample.

### 3.3 Snapshot format

Keep it small, fixed and self-identifying:

```
u32 uid | u16 seq | u32 epoch | u32 ownerTick (fixed 30 Hz) | i16 x,y,z (cm, sector-relative) |
i16 vx,vz (cm/s) | u8 flags | u8 facing (256-angle) | u8 gait (desiredSpeed quantised)
```

That is 28 bytes with 4-byte alignment; the current 40-byte MOVE can shrink. Quantization to centimetres is below the engine's visible precision at Kenshi's scale, and a sector origin (4608 units) keeps the range at ±327 m. If a character leaves the sector, send an absolute jump event (a new sector origin) or reset the sequence.

Use a **fixed tick counter**, not a process-relative millisecond clock: `ownerTick` increments at a fixed 30 Hz on the owner and is carried in every MOVE and every combat event. `epoch` is a random value chosen at process start; a receiver that sees a new epoch resets its buffer and offset for that owner. This removes the 49.7-day wrap, the process-restart wedge and the "unstamped MOVE sets offset 0" failure in one stroke.

Add `u16 seq` even if the rest stays 40 bytes. The receiver keeps the highest seq per uid (wrap-aware) and drops older snapshots for **all** purposes, including `p.tx`/`lastMoveAt`.

Every combat event (SWING, SWING_END, HIT, COMBATMODE, FIGHT_CHOICE, BLOCK_PICK, SHOT_FIRED, HAND) carries the same `(epoch, ownerTick)` pair. Events older than 1 s are **dropped, not applied**: a swing credit is ephemeral, and a 30 s old combat message is worse than no message.

### 3.4 Ghost playback

For every remote-owned character that is not in an excluded state (ragdoll, carried, in a bed/cage, being attached), the receiver:

1. samples the snapshot buffer at `now - D`;
2. computes the delta to the current body position;
3. writes the body position directly to the sampled point, using the existing `NudgeFloorSet` / `CharMovement::_setPositionSimple` primitive (already used by the combat reconcile at `replicate.cpp:4180-4245`, with floor handling);
4. zeroes steering and leaves the path (the existing `SafeStopMovement` / `SafeLeavePath`);
5. writes `desiredSpeed` from the snapshot so the gait/animation matches the owner's speed;
6. applies facing from the snapshot, not only when stationary.

No pathfinder call, no `steerDirectly` toward a target, no catch-up boost. The engine's animation is fed from the position delta, so the walk cycle follows the replayed movement. The ghost still has a physics body; it can push and be pushed, but it does not decide where to go.

Why this is safe with the existing code: the combat window already does exactly this kind of per-frame position write (`setPositionSimple` + `NudgeFloorSet`) at up to 60 u/s and reports no crash or animation failure in the code's own comments (`replicate.cpp:4133-4136`, `4180-4245`). The change is to use the same primitive for *all* remote characters, at walking speed, instead of only inside a fight.

Excluded states keep today's handlers:

* ragdolled bodies: physics is non-deterministic; let them settle, then place on the owner's point (`SnapPuppetToAuthority` already refuses ragdolls, `replicate.cpp:8005`);
* carried bodies, beds, cages, seats: the attachment system owns the transform;
* a character being adopted/taken over: one placement, then ghost.

### 3.5 Combat: per-character authority, playback and rewind

**Authority rule:** the owner of a character is the only game that decides that character's wounds, death and combat state. Attacks are *proposals* from the attacker's game to the victim's owner. Today this is half-built: the victim's game already decides NPC→player and PvP blows, and the attacker's game decides player→NPC blows (`src/common/meleewire.h`). The target is symmetric: **every blow is decided by the victim's game**, using the attacker's swing event and a rewind of the attacker's position to the swing's timestamp. That removes the attacker-decided special case and makes the delayed copy irrelevant to the outcome.

**On the copy:** never release the AI gate. The copy is a ghost that plays what its owner sends:

* combat mode + target: enter the stance, face the target (`MSG_COMBATMODE`);
* swing start/end: `ApplyRemoteSwing` already writes the engine's own `nextMove`/`STARTUP`/`technique` without AI (`combat.cpp:11960+`);
* block pose: `MSG_BLOCK_PICK`;
* fight choice: `MSG_FIGHT_CHOICE` — note it currently applies only to player-character copies (`combat.cpp:6761`); either extend it to NPC copies or do not rely on it for them;
* hand item: `MSG_HAND`;
* hit reaction: `ApplyRemoteHit` applies the wound and the engine plays the flinch;
* position and facing: the ghost snapshot stream.

The copy does not choose a target, does not path, does not block on its own, and does not roll damage. It is a puppet in the literal sense. The engine's combat state machine still runs once `ApplyRemoteSwing` starts it — the code states the attack path begins at three field writes and does not go through `decisionState` (`combat.cpp:11960-11990`) — so the swing animates without the AI being released.

**Damage validation on the victim's owner:**

* keep a 1 s ring of the victim's own positions, and a 1 s ring of each nearby attacker's positions (from MOVE snapshots);
* add `attackTick` (with the same `epoch`) to `MSG_SWING`, `MSG_HIT` and `MSG_MELEE_DECIDED`, and the attacker's position at the swing;
* when the swing reaches its impact frame, read the attacker's position at `attackTick` and the victim's position at the same time, clamp the rewind to 300 ms, and check the distance against the engine's own melee band (the code already reads `meiMin`/`meiMax`, `combat.cpp:7032`, `10944-10948`) plus a tolerance;
* accept or reject; count both;
* fail open if the history is missing (first contact, join), but log `damageUnverified`;
* never rewind further than 300 ms (it would let a player hit through a wall or around a corner).

For ranged attacks, use the same rule with the bolt's launch time and the victim's history.

This removes the reason the native window exists: the copy no longer needs to fight "for real" because the fight is decided on the victim and only *shown* on the copy.

### 3.6 Correction policy

* Deadband: 0.10 m.
* Continuous correction: proportional gain with a time constant of ~0.15 s, capped at 8 u/s (walking) / 12 u/s (combat), max 0.25 m per frame.
* Error > 2 m: blend over 0.5 s, do not snap.
* Error > 20 m, or an explicit owner teleport (sample jump > 50 m), or a load boundary: one placement, then a 300 ms fade-in.
* **Never snap during combat.** If the error is > 5 m during combat, end the engagement (drop the target) rather than teleport; the ghost keeps playing the owner's position.
* Log every correction > 0.5 m with the cause and the uid.

### 3.7 Ownership pinning

* A uid is pinned to its owner while it has a combat target or combat mode is on, and for 10 s after.
* No handoff, unload, retire or re-place for a pinned uid. The owner keeps streaming it even if its sector is being unloaded; the copy keeps the last snapshot.
* If the owner must go away (disconnect, world load), the copy is hidden or frozen, not teleported to a guess.
* Sector ownership changes only affect which game *simulates* NPCs; they never re-place a character that is already replicated and engaged.
* **A zone-loaded flag going down is not a reason to UNLOAD.** The 10–12 s post-teleport dead zone is the engine populating the new town, not evidence that the character is gone. Mark the copy `dormant`, keep its last snapshot, and resume when the owner's stream returns; only an explicit DESPAWN or a real owner departure retires it.
* **Twin adoption is a handshake, not a teleport.** Both bodies exist; one must be put away before the other is adopted. Do not move a twin 40 s into its life in one frame; freeze it, announce, adopt, then place it from the owner's snapshot with a fade. Any refusal path must keep the twin suppressed and parked, not free-running.
* **Handoff is two-phase.** The giver stops AI and sends a "frozen" acknowledgment *before* the taker starts; no round-trip window with two AIs. A partial take is allowed per member (each member is acked individually), or the giver keeps running the untaken members until each is settled; the current whole-or-none precondition plus a RELEASE that drops the rest is how squads vanish.
* **Dual run is a bug, not a state to resolve later.** If the roster discovers two owners, the lower-gen body is frozen that frame, not at the next 5 s check. `AI::frameTick4` must also be gated for a puppet, or its task field will keep changing under the owner.

### 3.8 Transport scheduling

Two queues, not one, and a hard reservation for live traffic:

* **Live queue** (MOVE, MOVESTOP, SWING, HIT, COMBATMODE, FIGHT_CHOICE, BLOCK_PICK): never blocked by bulk. MOVE coalesces newest-per-uid; combat events are small and drop-after-1-second.
* **Bulk queue** (SPAWN, CONTEXT, CLOTHING, PARITY, RECORD, ROSTER, item transfers): chunked, rate-limited, and **always leaves headroom** for the live queue.

Concretely:

* `NetFull` must be consulted **after** classifying the message: a MOVE or a SWING is never refused because a record is in flight.
* On the session link, enable bundling (`SetBundling` currently refuses unless the link is the world server, `enet_transport.cpp:686`). A 1,000-packet/s tick becomes ~10 bundles.
* On Steam, chunk every bulk message (e.g. 16 KB) and interleave a live send between chunks; the 4 MB reliable stream otherwise blocks combat events behind a record.
* Reliable combat events routed by AREA must get a delivery acknowledgment from the world server, or fall back to the session link when the destination area is not yet published. "Sent" must not mean "accepted by a relay that has nowhere to forward it".
* Cap the reliable backlog by **age and class**: an event older than 1 s is dropped and counted, not delivered. A record can wait; a swing cannot.

### 3.9 Clock

Use `(epoch, ownerTick)` from 3.3, not `QueryPerformanceCounter` milliseconds:

* `ownerTick` is a fixed 30 Hz counter on the owner; `epoch` changes on process start.
* The receiver estimates `localTick - ownerTick` with a **monotone, slew-limited** filter: take the minimum over a 5 s window, move up slowly (e.g. 1 tick per second), allow an immediate step only when the minimum *decreases* by more than a threshold (a route change), and reset everything on an epoch change.
* Never derive owner time from an unstamped message. If a message has no `(epoch, ownerTick)`, it is rejected, not treated as "now".
* `PING` should measure milliseconds (or ticks), not frames; with a tick clock it is only a diagnostic, not the offset source.

---

## 4. Work packages

Each package is independently shippable and reversible. Do them in order; do not start combat work until WP0–WP4 have been measured in game.

### WP-HG — hotfixes that can ship before the rewrite

These are deliberately small and reversible. HG-1 is the one to try first for large-group fights; it is a one-condition change and directly targets the free-running NPC copy.

**HG-1 — no native window for an NPC copy.** In `ApplyRemoteCombatMode`, an NPC copy keeps its AI gate and never opens a window. It still enters combat stance and target, and its swings are played by `MSG_SWING`. This removes the clone that walks to the player, slides, and teleports into melee range. Patch: `docs/hotfixes/hg1-npc-native-windows.patch`.

**HG-2 — no reconcile inside a window.** If a player-character copy still uses a window, skip the H016 pull for that frame: the AI owns the legs, and the window close handles the rest. This removes the tug-of-war slide; the copy may drift, but it does not get dragged backward every frame.

**HG-3 — no discontinuous placement into a player's melee bubble.** If a snap target is within ~5 m of a local player character, blend over 300 ms instead of teleporting; if the copy is already inside the bubble, do not snap it out. This stops the "pop-in and hit" even when a placement is otherwise justified.

**HG-4 — reject a blow whose attacker was out of range at the swing tick.** Minimal version of WP6: when a HIT/MELEE_DECIDED arrives, compare the attacker's last known position at the swing's `attackTick` with the victim's; reject if outside the melee band + 1 m. This is what makes a teleported copy's swing not count.

**Acceptance for HG-1:** `[NC] window OPEN` for an NPC copy is zero; `[NC] window CLOSE reason=drift` is zero in a 20-vs-20; no `[M2] far SNAP` during a fight; the player still takes damage from the owner's NPCs (played through `SWING`/`HIT`).

### WP0 — Transport hygiene: live traffic must never wait behind bulk (3–5 days)

**Files:** `src/common/sendbound.h`, `src/coop-plugin/net/enet_transport.cpp`, `src/coop-plugin/net/steam_transport.cpp`, `src/common/livefirst.h`, `src/coop-plugin/net/session.cpp`.

**Change:**

* Classify every send as LIVE or BULK. Check `NetFull` only for BULK; a LIVE message is always accepted (it coalesces or drops by class).
* On the session link, enable bundling (remove the `liveDir_ == kDirUp` restriction at `enet_transport.cpp:686`). Verify the bundle budget against the 1364-byte MTU.
* On Steam, chunk bulk messages and interleave a live send between chunks; do not hand a multi-MB record to the 4 MB reliable stream in one call.
* Give SWING/HIT/COMBATMODE/FIGHT_CHOICE/BLOCK_PICK an age bound: if they have waited more than 1 s in the reliable queue, drop them and count it. They are state edges, not history.
* For AREA-routed reliable events, require an acknowledgment from the world server, or resend on the session link if no destination was published. Log `areaDropped` and retry.
* Add a `[NETQ]` line: live queue depth/bytes, bulk queue depth/bytes, longest wait, dropped-by-age.

**Test:** inject a 6 MB bulk message while a scripted fight runs; MOVE and SWING must continue, and no swing credit may arrive after its SWING_END.

**Acceptance:** zero MOVE blackout > 100 ms during a 6 MB transfer; zero events applied more than 1 s old; no `areaDropped` without a retry.

### WP1 — Fixed-rate, sequenced MOVE (1–2 days)

**Files:** `src/coop-plugin/replicate.cpp`, `src/coop-plugin/net/session.cpp`, `src/coop-plugin/net/transport.h`.

**Change:**

* Replace the `g_tick % 12` send gate with a time accumulator per character (or a global accumulator plus per-character rate tiers). Use `NowSeconds()` (already used in `ReplicateTick`).
* Add `u16 seq`, `u32 epoch` and `u32 ownerTick` (fixed 30 Hz) to `SendMove`/MOVE. Keep the existing stamp for compatibility; seq is new.
* On receive, store `lastSeq`/`lastEpoch` per uid; drop any MOVE that is not newer (wrap-aware). On an epoch change, reset the buffer and offset for that owner. Do not update `p.tx`, `p.ty`, `p.tz`, `p.velX`, `p.velZ` or `p.lastMoveAt` for a dropped sample.
* Rate tiers: 30 Hz for characters in combat or within 15 m of a player; 10 Hz for other characters in loaded sectors; 2 Hz for idle/far. A tier change is a per-character decision in the send loop, not a protocol change.
* Send the same `(epoch, ownerTick)` on MOVESTOP and every combat event; reject an event older than 1 s on arrival.

**Test:** offline sequence-wrap/reorder unit test; in-game `moveSent`/`moveRecv` counters should show the expected rate and no `moveHeld` regressions.

**Acceptance:** at 30 fps and at 118 fps, the same character produces the same snapshot rate (within 5%).

### WP2 — Snapshot buffer module (2–3 days)

**Files:** new `src/common/snapplay.h`, `src/coop-test/suite_part*.cpp`.

**Change:** a pure C++03 header, in the style of `followplay.h`. A tested reference implementation is in `docs/reference/snapplay.h` with `docs/reference/snapplay_test.cpp` (compile with `g++ -std=c++03 -Wall -Wextra`); port it into `src/common/` and add it to the offline suite.

```cpp
namespace snapplay {
const int kBuf = 32;
struct Snap { unsigned int epoch; unsigned int tick; unsigned short seq; float x,y,z,vx,vz,desired,faceX,faceZ; };
struct Buf { Snap s[kBuf]; int first, n; unsigned int epoch; unsigned short newest; bool haveNewest; };

bool Push(Buf*, const Snap&);                  // rejects older seq/epoch, handles wrap
bool SampleAt(const Buf&, double ownerNowTick, double delayTicks, Snap* out);
bool Newest(const Buf&, Snap* out);
}
```

Interpolation: linear position and velocity between the two samples around the playout time; no extrapolation past the newest sample for more than 1.5 ticks (50 ms at 30 Hz); hold after that. Clock offset: a slew-limited minimum filter over a 5 s window, reset on epoch change; put it in `snapplay.h` and have `followplay.h` include it.

**Test:** sweep reorder, loss, duplicate, wrap and clock-jitter cases; assert the sampled position never moves backward in owner time and never exceeds the true path by more than the sample spacing.

**Acceptance:** all offline tests pass; the module has no engine or OS dependency.

### WP3 — Ghost playback for player-character copies (3–5 days)

**Files:** `src/coop-plugin/replicate.cpp` (`DrivePuppet`, `FollowDriveStep`, `FollowFrame`), new `GhostStep` in the same file or a new `ghostplay.cpp`.

**Change:**

* Add a runtime switch `ghostplay on|off` (default off until A/B).
* For a `followPlayer` copy, when ghostplay is on and the copy is not excluded (ragdoll/carried/bed/cage/attached), replace the path/push/never-past block with:
  * sample the buffer at `now - D`;
  * compute delta to current position;
  * if `|delta| < 0.10` → stop and return;
  * else `NudgeFloorSet(setter, mv, target, ownerY, &nfl)`;
  * `SafeLeavePath`/`SafeStopMovement` once when entering ghost mode, then no steering;
  * write `desiredSpeed` from the snapshot;
  * apply facing from the snapshot.
* Keep the pathfinder only for a resync (`|delta| > 20 m`) and for spawn; after a resync, fade in over 300 ms.
* Keep the existing `followplay` recording and stop logic for NPC copies until WP3 is proven; then extend to all copies.

**Test:** in-game A/B on a LAN and a 100 ms simulated latency link; measure `posErrP95`, `posErrMax`, `corrRateMax`, `snaps`.

**Acceptance:** 95th-percentile position error < 0.5 m at walking speed and < 1.0 m at run speed; zero far snaps in 10 minutes; no visible stop-start on a straight walk.

### WP4 — Remove snap-based recovery (1–2 days)

**Files:** `src/coop-plugin/replicate.cpp`, `src/coop-plugin/combat.cpp`.

**Change:**

* With ghostplay on, **no far snap at all**: the ghost is at the owner's position by construction. Keep the 250-unit far snap only for copies still on the old path drive, and do not snap one in combat; close the engagement instead.
* Remove the `FinishNativeClose` snap entirely: let the ghost drive close the gap. If the window is still enabled for A/B, close it without a placement.
* Replace the catch-up boost and never-past halt for ghost copies with the continuous correction policy (3.6).
* Keep the prone/ragdoll placements (they are the only way to settle a downed body) but blend them over 300 ms where the engine allows.

**Acceptance:** `snapFar` and `ncSnapDone` are zero in a 10-minute walk/fight run; no `[M2] far SNAP` lines.

### WP5 — Combat playback, no native window (1–2 weeks)

**Files:** `src/coop-plugin/combat.cpp`, `src/coop-plugin/replicate.cpp`.

**Change:**

* After the playback path works for one character, default `g_nativeCombat` to false. Keep the switch for A/B.
* On `COMBATMODE` ON: enter combat mode and set the target, but **do not** release the AI gate and **do not** open a window. The ghost drive keeps the copy at the owner's position.
* Ensure `ApplyRemoteSwing` can start a swing on a gated puppet without an AI pass (it already writes the three fields; verify the gate ordering at `combat.cpp:11960+`).
* Drive block poses from `MSG_BLOCK_PICK`, fight choices from `MSG_FIGHT_CHOICE`, hand items from `MSG_HAND`, hit reactions from `ApplyRemoteHit`.
* Remove the "combat window" bookkeeping from the drive (or leave it dormant under the switch).

**Test:** 20 scripted fights (player vs NPC, NPC vs NPC, player vs player) with both clients logging damage events; compare the sequence of wounds and KOs.

**Acceptance:** both clients agree on every wound (victim, body part, amount within rounding) and on the KO/death order; no position correction > 1 m during a fight; zero windows opened.

### WP6 — Victim-authoritative damage with rewind (3–5 days)

**Files:** `src/coop-plugin/combat.cpp`, `src/common/hitwire.h`, `src/common/meleewire.h`, `src/common/shotwire.h`, `src/common/snapplay.h`.

**Change:**

* Make every melee blow victim-decided. The attacker's game sends `MSG_SWING` (move name, target, `attackTick`, attacker position); the victim's owner starts the same swing on its copy of the attacker (`ApplyRemoteSwing`), lets its own engine run `hitByMeleeAttack` with its real victim, and applies the result. The attacker's game skips its local damage on the copy (as it already skips copy damage in `medical.cpp`).
* Keep a 1 s position history per replicated character on each game (the snapshot buffer already has it for remote characters; add a local ring for the game's own characters).
* Add `attackTick` (with the same `epoch`) to `MSG_SWING`, `MSG_HIT` and `MSG_MELEE_DECIDED`.
* On the victim's owner, rewind the attacker's position to `attackTick`, clamp the rewind to 300 ms, and check the distance against the engine's melee band (`meiMin`/`meiMax`, `combat.cpp:7032`) or the bolt's range. Apply or reject; count both. `MSG_MELEE_DECIDED` can remain as a fallback for a while, behind a switch, but must not double-apply.
* Fail open only when no history exists; log `damageUnverified`.

**Test:** a scripted "attacker walks past a victim and swings" case at 0, 100, 200 and 300 ms of artificial latency; the hit should land only when the rewind distance is inside the band.

**Acceptance:** no hit is applied that is more than one melee band outside the victim's position at the attack tick; the false-negative rate at 100 ms latency is below 1%; both clients agree on every wound.

### WP7 — Ownership pinning (3–5 days)

**Files:** `src/coop-plugin/zones.cpp`, `src/coop-plugin/handoff.cpp`, `src/coop-plugin/net/session.cpp`, `src/common/liveowner.h`.

**Change:**

* Add a per-uid "combat lease": set on COMBATMODE ON or when a target is acquired; cleared 10 s after COMBATMODE OFF and no target.
* `ReleaseLocalOwner`/`TakeLocalOwner`, `MSG_UNLOAD`, and the sector-owner map must refuse to move a leased uid; queue the handoff and apply it when the lease expires.
* On a sector unload, keep the copy and its last snapshot; do not retire an engaged character. On reload, place it at the owner's latest snapshot.
* **Stop UNLOAD-on-zone-flag.** Separate "the engine has not loaded this area yet" from "the character is gone". A `dormant` copy keeps its row and snapshot; a later SPAWN does not re-place it unless the owner's position actually moved > 2 m.
* **Twin adoption:** park the twin (AI gated, no orders) as soon as it is recognised; do not let it run for 40 s. Adopt only after the owner's SPAWN, and place it from the snapshot with a fade; every refusal path must leave it parked, not free-running.
* **Handoff:** two-phase freeze/take with per-member acks. Remove the whole-or-none precondition, or keep the giver simulating untaken members until each is settled; never send the whole squad to RELEASE because one copy is missing.
* **Dual run:** resolve on discovery, not on a 5 s/30 s roster cadence.
* **Suppression:** gate `AI::frameTick4` for a puppet too, or accept that its task field is written locally and stop treating suppression as total.

**Test:** a fight that starts on one side of a sector boundary and moves across it; a player teleport during a fight; a handoff of a squad whose leader is fighting; a join that loads the same save as a running world.

**Acceptance:** no ownership change for a uid during a fight; no copy retirement/re-spawn; no teleport across the boundary; no twin runs its own AI after adoption is possible.

### WP8 — Measurement and acceptance harness (2–3 days)

**Files:** `src/coop-plugin/replicate.cpp` (report), `src/coop-plugin/combat.cpp`, `src/coop-test/`.

**Change:**

* One `[NET2]` line per 5 s with: snapshots sent/received per tier, p50/p95 position error, max correction rate, snaps, windows, rejected hits, rewind distance.
* Offline: `snapplay` tests; a deterministic two-body simulation that asserts the ghost never exceeds the correction cap and never moves backward in owner time.
* In-game: a scripted walk (straight, corners, stairs, door, crowd) and a scripted fight, run on LAN and with a 100 ms/2% loss link.

**Acceptance:** the metrics above are available in the log; a run can be judged without a video.

---

## 5. Acceptance criteria

| Area | Metric | Target |
|---|---|---|
| Movement, LAN | p95 position error, walking | < 0.5 m |
| Movement, 100 ms/2% loss | p95 position error, walking | < 0.8 m |
| Movement, run | p95 position error | < 1.0 m |
| Movement | far snaps per 10 min | 0 |
| Movement | stop-start transitions per second on a straight walk | 0 |
| Transport | MOVE blackout during a 6 MB bulk transfer | no blackout > 100 ms |
| Transport | combat events applied more than 1 s after their tick | 0 |
| Transport | AREA-routed reliable events dropped without retry | 0 |
| Clock | backward target jumps without a lost sample, per 10 min | 0 |
| Combat | windows opened | 0 (nativecombat off) |
| Combat | position correction > 1 m during a fight | 0 |
| Combat | wounds agreed between clients | 100% |
| Combat | hits applied outside the melee band | 0 |
| Ownership | ownership changes during a fight | 0 |
| Ownership | copy retirements/re-spawns during a fight | 0 |

If a target cannot be met, the reason must be visible in the `[NET2]` line; do not hide it by raising a threshold.

---

## 6. Risks, non-goals, guardrails

**Risks**

* Per-frame position writes for every remote character may expose engine behaviour that the combat window only exercised for a few fighters: physics pushes, floor placement, animation foot-slide. Mitigate with the `ghostplay` switch and a staged rollout (player copies first, NPCs second).
* A ghost that does not collide can be walked through. Accept for co-op; if it matters, keep the physics body and let it be pushed, but never let it choose its own path.
* Combat playback may look less dynamic than the native AI. Measure; the native window can stay as an optional "cinematic" mode, but it must not be the default for gameplay.
* Rewind validation can reject legitimate hits under jitter. Fail open with a counter, and tune the tolerance against the engine's own band, not a hardcoded number.

**Non-goals**

* Do not rewrite the world server or the persistence layer.
* Do not change the address tables or engine offsets.
* Do not add more probes before the control law changes; the code already has more instrumentation than most shipping games, and the counters show the problem.
* Do not "fix" static copies by releasing the AI; that trades a static copy for a divergent one.

**Guardrails for the implementing agent**

* C++03 / VS2010 v100: no `auto`, no `nullptr`, no range-for, no C++11 library.
* Engine writes on the main thread only; keep the existing `__try`/`__except` guards and POD-only wrappers.
* Pure logic goes in `src/common/*.h` with offline tests in `src/coop-test/`; no engine or OS calls there.
* Build with `src/coop-plugin/build.bat`; the offline suite is step 0 and must pass before the DLL links.
* One work package per commit, with the switch default off until the A/B proves it.
* Do not mass-reformat; this codebase's comments are its design record.

---

## 7. Paste-ready brief for Claude Opus 5.5

> You are working on **Shared Wastelands 0.4.5**, a C++03/VS2010 Kenshi multiplayer mod at `Jernee/Shared-Wastelands` (commit `b678fa8`). Read `docs/netcode-review-0.4.5.md` first; it contains the evidence and the design.
>
> **The problem.** Remote characters are still simulated bodies steered toward delayed samples, and combat is simulated twice (the copy's AI is released in a "native window"). This produces movement rubberbanding, combat desync, teleporting enemies and enemies that snap at the end of fights. Do not tune the existing constants; change the control law.
>
> **Your job, in order:**
>
> 0. **WP0 — transport hygiene.** Classify sends as LIVE vs BULK; never let `NetFull` or a bulk record block MOVE/SWING/HIT. Enable bundling on the session link. Chunk bulk on Steam and interleave live sends. Drop combat events older than 1 s instead of delivering them. Ack AREA-routed reliable events or fall back to the session link. Add a `[NETQ]` line.
> 1. **WP1 — fixed-rate, sequenced MOVE.** Replace the `g_tick % 12` send cadence with a time accumulator (30 Hz in combat/near, 10 Hz sector, 2 Hz far). Add `u16 seq`, `u32 epoch` and `u32 ownerTick` (fixed 30 Hz); on receive, drop any sample that is not newer for that uid and do not update the raw target for a stale sample. Carry the same `(epoch, ownerTick)` on every combat event.
> 2. **WP2 — `src/common/snapplay.h`.** A pure C++03 snapshot buffer with sequence-wrap, epoch reset, slew-limited clock offset, interpolation and a bounded extrapolation. Add offline tests to `src/coop-test/`.
> 3. **WP3 — ghost playback.** Behind a `ghostplay` switch, drive player-character copies by sampling the buffer and writing the body position with the existing `NudgeFloorSet`/`_setPositionSimple` primitive (the one the combat reconcile already uses at `replicate.cpp:4180-4245`). No pathfinder, no `steerDirectly`, no catch-up boost. Zero steering, write `desiredSpeed` from the snapshot, apply facing. Keep ragdoll/carried/bed/cage exclusions.
> 4. **WP4 — remove snap recovery.** No far snap at 250 units; no close-window snap; bounded continuous correction instead. Keep placements only for explicit teleports and load boundaries.
> 5. **WP5 — combat playback.** Default `nativecombat` off. The copy stays AI-gated and plays the owner's combat state through the existing messages (`COMBATMODE`, `SWING`, `BLOCK_PICK`, `FIGHT_CHOICE`, `HAND`, `HIT`). Do not open a native window.
> 6. **WP6 — victim-authoritative damage with rewind.** Make every melee blow decided by the victim's game: the attacker sends the swing (move, target, `attackTick`, position), the victim's owner runs `hitByMeleeAttack` with its real victim and a 1 s position history, validates range with a ≤300 ms rewind against the engine's melee band, and applies or rejects. `MELEE_DECIDED` may stay as a fallback behind a switch but must not double-apply.
> 7. **WP7 — pin ownership** for a uid in combat (and 10 s after): no handoff, unload, retire or re-place.
>
> **Constraints.** C++03 only. Main-thread engine writes; keep `__try` guards. Pure logic in `src/common` with offline tests. Build with `src/coop-plugin/build.bat`; the suite is step 0. One work package per commit. Every switch default off until A/B proves it. Do not touch address tables or offsets. Do not add probes before the control law changes.
>
> **Definition of done for the movement phase:** on a straight walk at 30 fps and at 118 fps, the remote copy's p95 position error is < 0.5 m, the correction rate never exceeds 8 u/s, and there are zero far snaps in 10 minutes. For the combat phase: 20 fights, both clients agree on every wound and KO, zero native windows, zero position corrections > 1 m during a fight. Report the real `[NET2]` numbers, not a summary.

---

## Appendix A — constants that matter

| Constant | Value | Where | Meaning |
|---|---|---|---|
| `kSendEveryTicks` | 12 | `replicate.cpp:123` | MOVE every 12th main-loop tick |
| `kLostDist` | 250 | `replicate.cpp:296` | far-snap distance |
| `kArriveDist` | 1.5 | `replicate.cpp:137` | arrival deadband |
| `kCatchupEnter` | 20 | `replicate.cpp:834` | catch-up entry |
| `kCatchupMul` / `kCatchupCap` | 2.0 / 45 | `replicate.cpp:836-837` | speed boost |
| `kPathEnter` / `kPathLeave` | 6 / 3 | `replicate.cpp:958-959` | pathfinder hysteresis |
| `kOwnTeleportDist` | 50 | `replicate.cpp:988` | owner-sample teleport threshold |
| `kReconcileTau` | 0.15 | `replicate.cpp:577` | combat pull time constant |
| `kReconcileMaxRate` / boost | 20 / 60 | `replicate.cpp:578-587` | combat pull rate |
| `kReconcileMaxStepAbs` | 0.8 | `replicate.cpp:590` | per-frame pull cap |
| `kReconcileDeadband` | 0.5 | `replicate.cpp:592` | combat pull deadband |
| `kNcSnapOnlyAbove` | 2.0 | `combat.cpp:8043` | close-window snap threshold |
| `kDelayMinSec` / `kDelayMaxSec` | 0.15 / 0.30 | `followplay.h:58-61` | replay delay clamp |
| `kExtrapMaxSec` | 0.05 | `followplay.h:62` | extrapolation cap |
| `kRestartAhead` | 6.0 | `followplay.h:70` | never-past restart |

## Appendix B — evidence index

* Send cadence and the jank admission: `replicate.cpp:120-140`, `6880`.
* The code's own `12 / authorityFPS` statement: `replicate.cpp:219-222`.
* 40-byte MOVE and fields: `session.cpp:3112-3122`.
* Unsequenced unreliable lane: `enet_transport.cpp:516`; lanes `transport.h:336-339`.
* Follow delay, clock, interpolation: `followplay.h:66-70`, `180-232`, `258-272`.
* Player copy always pathfinds while the owner moves: `followplay.h:330-336`.
* Path hysteresis: `replicate.cpp:958-959`.
* Catch-up speed: `replicate.cpp:836-837`, `1881-1960`.
* Never-past halt: `followplay.h:290-301`; `replicate.cpp:2655-2740`.
* Native combat default: `combat.cpp:8001`.
* Window open (AI released, normal drive out, reconcile still runs): `combat.cpp:11821-11880`; `replicate.cpp:4044-4060`.
* Window close and snap: `combat.cpp:11207-11240`, `11343-11410`, `8043`.
* Combat pull inside the window: `replicate.cpp:4133-4226`.
* FIGHT_CHOICE only for player-character copies: `combat.cpp:6761`; target never written: `fightchoice.h:42-43`.
* Far snap: `replicate.cpp:296`, `4861-4960`, `7976`.
* Direct position primitive and floor handling: `replicate.cpp:1164-1175`, `1296-1320`, `4180-4245`.
* AI gate: `ai_spike.cpp:876-925`.
* Suppressed body keeps walking: `replicate.cpp:1984-2010`.
* Damage split: `src/common/meleewire.h:97-109`; `combat.cpp:1124-1291`, `1452-1701`.
* Sector size and ownership: `zones.cpp:44-45`, `2440-2500`.
* Zone-load window after teleport: `zones.cpp:2457-2465`.
* `NetFull` and the 1 MB gate: `sendbound.h:55-56`, `302`, `937`; unacknowledged bytes `enet_transport.cpp:569-574`.
* Unbounded reliable queue: `sendbound.h:23-25`.
* Bundling disabled on the session link: `enet_transport.cpp:686`.
* ENet 64 KB window: `enet_transport.cpp:197,217`; `protocol.c:1470`.
* Steam ordered reliable stream: `steam_transport.cpp:24-27`, `314`, `905-912`.
* AREA routing and `areaNone`: `liverelay.h:313-316`; `store_main.cpp:5010-5016`.
* Clock stamp, unwrap and offset: `replicate.cpp:5365-5370`, `5192-5203`; `followplay.h:241-272`.
* SWING/SWING_END road switch and credit: `session.cpp:1932-1935`; `combat.cpp:11939`, `11980`; `swinggate.h:44`.
* Post-teleport dead zone and UNLOAD-on-announce: `zones.cpp:593`, `628`, `680`, `2458-2463`; `worldsync.cpp:1252`.
* Twin adoption and one-frame placement: `spawn.cpp:18708-18735`; `twinsleep.h:1-12`.
* Handoff overlap and whole-or-none: `handoff.cpp:3341-3393`, `3463`; `liveowner.h:71-72`, `108`.
* Suppression is not total (`AI::frameTick4` ungated): `ai_spike.cpp:383-412`, `876-926`.

## Appendix C — detailed subsystem reports

The four deep dives behind this review are checked in beside it:

* `docs/findings/findings-movement.md` — MOVE cadence, follow drive, clock, snap paths, 20 fps arithmetic.
* `docs/findings/findings-combat.md` — native window, AI release, damage replay, snap paths, the reconcile-inside-window contradiction.
* `docs/findings/findings-transport.md` — channels, `NetFull`, ENet/Steam queueing, clock offset, ordering and AREA delivery.
* `docs/findings/findings-authority.md` — ownership primitives, the notebook AREAMAP, the 10–12 s dead zone, twins, handoff overlap, dual-run windows.

A tested reference for the new snapshot buffer lives in `docs/reference/snapplay.h` + `docs/reference/snapplay_test.cpp` (C++03, compiles with `g++ -std=c++03 -Wall -Wextra`; it is not part of the mod's build).

They are evidence documents, not instructions; where a comment and the code disagree, they quote the code.
