# Brief for Claude Opus 5.5 — Shared Wastelands netcode fixes

Read `docs/netcode-review-0.4.5.md` first. It contains the evidence (file:line) and the design.

## Problem

Remote characters are still simulated bodies steered toward delayed samples, and combat is simulated twice (the copy's AI is released in a "native window"). This produces movement rubberbanding, combat desync, teleporting enemies and enemies that snap at the end of fights. Do not tune the existing constants; change the control law.

## Work, in order

0. **Hotfix first: HG-1 — no native window for an NPC copy.** In `ApplyRemoteCombatMode`, gate the early `InjectAttackOrder` and the native-window block on `IsUidPlayerCharAnyThread(uid) == 1`. An NPC copy keeps its AI gate, stays driven to its owner's position, and plays the owner's swings through `MSG_SWING`. This removes the free-running clone that slides to the player and teleports into melee range in large fights. Patch: `docs/hotfixes/hg1-npc-native-windows.patch`. A/B by restoring the condition.
1. **Transport hygiene.** Classify sends as LIVE vs BULK. Never let `NetFull` or a bulk record block MOVE/SWING/HIT. Enable bundling on the session link. Chunk bulk on Steam and interleave live sends. Drop combat events older than 1 s instead of delivering them. Ack AREA-routed reliable events or fall back to the session link. Add a `[NETQ]` line.
2. **Fixed-rate, sequenced MOVE.** Replace the `g_tick % 12` cadence with a time accumulator (30 Hz combat/near, 10 Hz sector, 2 Hz far). Add `u16 seq`, `u32 epoch`, `u32 ownerTick` (fixed 30 Hz). On receive drop any non-newer sample and do not update the raw target for it. Carry `(epoch, ownerTick)` on every combat event.
3. **`src/common/snapplay.h`.** Pure C++03 snapshot buffer: sequence wrap, epoch reset, slew-limited clock offset, interpolation, bounded extrapolation. Offline tests in `src/coop-test/`.
4. **Ghost playback** behind a `ghostplay` switch. For player-character copies, sample the buffer and write the body position with the existing `NudgeFloorSet`/`_setPositionSimple` primitive (the one the combat reconcile already uses at `replicate.cpp:4180-4245`). No pathfinder, no `steerDirectly`, no catch-up boost. Zero steering, `desiredSpeed` from the snapshot, facing from the snapshot. Keep ragdoll/carried/bed/cage exclusions.
5. **Remove snap recovery.** With ghostplay on, no far snap at all; no close-window snap; bounded continuous correction instead. Placements only for explicit teleports and load boundaries.
6. **Combat playback.** After the playback path works for one character, default `nativecombat` off. The copy stays AI-gated and plays the owner's state through the existing messages (`COMBATMODE`, `SWING`, `BLOCK_PICK`, `FIGHT_CHOICE`, `HAND`, `HIT`). No native window.
7. **Victim-authoritative damage with rewind.** Every melee blow is decided by the victim's game: the attacker sends the swing (move, target, `attackTick` + `epoch`, position); the victim's owner runs `hitByMeleeAttack` with its real victim and a 1 s position history, validates range with a <=300 ms rewind against the engine's melee band, and applies or rejects. `MELEE_DECIDED` may stay as a fallback behind a switch but must not double-apply.
8. **Pin ownership** for a uid in combat (and 10 s after): no handoff, unload, retire or re-place. Stop UNLOAD-on-zone-flag; use a dormant copy. Two-phase handoff; park twins; resolve dual runs on discovery; gate `AI::frameTick4` for puppets.

## Constraints

C++03 / VS2010 v100 only. Main-thread engine writes; keep `__try` guards and POD-only wrappers. Pure logic in `src/common` with offline tests. Build with `src/coop-plugin/build.bat`; the offline suite is step 0. One work package per commit. Every switch default off until A/B proves it. Do not touch address tables or offsets. Do not add probes before the control law changes. Do not mass-reformat.

## Definition of done

**Movement:** on a straight walk at 30 fps and 118 fps, remote-copy p95 position error < 0.5 m, correction rate <= 8 u/s, zero far snaps in 10 minutes, zero stop-start transitions on a straight walk.

**Combat:** 20 fights; both clients agree on every wound and KO; zero native windows; zero position corrections > 1 m during a fight; zero hits applied outside the melee band.

**Transport:** no MOVE blackout > 100 ms during a 6 MB transfer; no combat event applied more than 1 s after its tick; no AREA-routed event dropped without retry.

Report the real `[NET2]` numbers, not a summary.
