# Movement replication in Shared Wastelands: why remote characters desync / rubberband

Scope: `src/common/followplay.h`, `src/coop-plugin/replicate.cpp` (ApplyRemoteMove, FollowFrame,
FollowDriveStep, DrivePuppet, ApplyDriveSpeed, ReplicateTick, snap / catch-up / unstick paths),
`src/coop-plugin/net/session.cpp` (SendMove, MeasureVelocity callers, stamping), plus the transport
and world-server relay paths those calls land on. Every claim below is tied to `file:line`; quotes are
verbatim from the tree at commit `b678fa8` ("Shared Wastelands 0.4.5").

Skeptical note up front: several header/comment claims are **not** what the code does. They are called
out in §7. The most important: the file header says the copy "replays its owner's reported route a small
fixed delay behind, never past the furthest point the owner is known to have reached"
(`src/common/followplay.h:1-3`), but the path destination is deliberately *past* that point
(`followplay.h:327`), the delay is not re-measured while the owner walks (`replicate.cpp:5305-5311`),
and out-of-order reports still overwrite the "owner's newest point" (`replicate.cpp:5284`).

---

## 0. TL;DR

The copy is not simulated from a continuous state stream. It receives **one full snapshot every 12th
frame of the owner's render loop** (9.8 Hz at 118 fps, 1.7 Hz at 20 fps), reconstructs a target by
straight-line interpolation on a delay of 0.15-0.30 s, and then asks a *second, independent game
engine* to walk there with `setDestination` (asynchronous NavMesh job) or a `STEER_BY_DIRECTION` push,
with speed supplied only as a `desiredSpeed` cap. Three different setpoints are in play at once
(the delayed replay target `T`, the newest reported point `N`, and a keep-walking point `N + h*kw`
up to 60 units beyond `N`), with hard thresholds and hysteresis between them. The result is a
limit cycle (stop / sprint / slow), plus routine teleport "corrections" at 250 units (far snap),
5 units (prone), and 2 units (combat window close), with stall detection timed in *frames*, so
detection and correction get 6x slower at 20 fps than at 118 fps.

---

## 1. Sender: cadence, payload, and what is actually measured

### 1.1 Cadence is frame-counted, not time-based

`replicate.cpp:120-123`:

```
// Send cadence. The in-game pump is frame-locked at ~118/s (F071 - NOT the 900/s menu
// figure), so every 12th tick is ~10 Hz ...
const long long kSendEveryTicks = 12;
```

`ReplicateTick` is called once per main-loop frame (`src/coop-plugin/command_channel.cpp:596-620`,
`coop::ReplicateTick();` at 619 with the comment "drives puppets every frame; sends on its own
cadence"), increments `g_tick` (`replicate.cpp:6835`), drives every puppet every frame
(`6851-6861`), and only then gates the send:

`replicate.cpp:6880`: `if (g_tick % kSendEveryTicks != 0) return;`

So the send interval is exactly **12 / ownerFPS**:

| owner FPS | interval | MOVE rate | ideal D = 2×interval | actual D after clamp (0.15–0.30) | D / interval |
|---|---|---|---|---|---|
| 118 (nominal) | 0.102 s | 9.83 Hz | 0.203 s | 0.203 s | 2.0 |
| 60 | 0.200 s | 5.0 Hz | 0.400 s | 0.300 s | 1.5 |
| 40 | 0.300 s | 3.33 Hz | 0.600 s | 0.300 s | 1.0 |
| 30 | 0.400 s | 2.5 Hz | 0.800 s | 0.300 s | 0.75 |
| 20 | 0.600 s | 1.67 Hz | 1.200 s | 0.300 s | 0.50 |

The header's design intent is "two intervals, so one lost report still leaves a real report on either
side of the replayed moment" (`followplay.h:13-14`, `kDelayIntervals = 2.0`, line 61). The 0.30 s cap
(`kDelayMaxSec`, line 60) breaks that intent at **40 fps and below** (D ≤ one interval), and at 20 fps
it is half an interval. The comment at `followplay.h:57` ("16 reports at ~0.1 s = 1.6 s: the delay plus
a lost burst") also assumes 118 fps; at 20 fps those 16 reports span 9.6 s, which is harmless, but the
delay margin is not.

### 1.2 What each MOVE carries

`src/coop-plugin/net/session.cpp:1017-1018`:

```
// MOVE payload: uid(u32) | x,y,z(3f) | velX,velZ(2f) | desiredSpeed(f) | faceX,faceZ(2f) | stamp(u32, the owner's clock in
// milliseconds) = 40 bytes.
```

Built in `SendMove` (`session.cpp:3112-3137`): `char b[40]`, `v[8] = { x, y, z, velX, velZ, desiredSpeed,
faceX, faceZ }`, stamp at offset 36. `desiredSpeed` is the **authority's commanded gait level**, not its
measured speed: `session.cpp:3121-3124` — "the authority's commanded desiredSpeed - the GAIT intent
(walkSpeed for a walker, 999 for a runner) ... -1 = unreadable; 0 is a real level." It is read from
`CharMovement+0xBC` (`replicate.cpp:5372-5381`).

There is **no sequence number, no input/state id, no animation state, no route/goal** in MOVE. The goal
travels separately as INTENT (`replicate.cpp:6938-6953`) and the stop as MSG_MOVESTOP
(`session.cpp:3139-3152`).

### 1.3 Velocity is a finite difference over the send interval

`MeasureVelocity` (`replicate.cpp:5383-5503`) computes `(here - prev)/dt` over two send samples
(`5474-5479`), rejects non-finite (`5485`), rejects `sp > kMaxPlausibleSpeed = 150` as a teleport
(`5489`, constant at 201), and applies a 2.0-start / 1.0-keep hysteresis (`5497`, constants at 162).
Below the threshold it returns **zero** and marks the sample still (`5498`), so any owner genuinely
moving slower than 2 u/s is streamed as standing and its copy stands.

The velocity is therefore an average over 12 frames and is quantised to the send interval. It is used
on the receive side **unsmoothed** for route heading: `followplay.h:18` — "N, h = ... the direction of
the newest moving report's velocity (unsmoothed)"; implemented at `followplay.h:177-191`, which scans
for the newest non-still sample and returns its `vx/vz` directly. The project's own note says raw
samples read 30-52 u/s for a 27 u/s walker (`replicate.cpp:1946-1948`, `4283`); a smoothed
`ownerSpd` exists (`5244-5282`) but is only used by the path/order drive, not by the follow replay's
`h`/`v`.

### 1.4 Reliability and the "unreliable, latest-wins" premise

MOVE is sent `CH_UNRELIABLE` (`session.cpp:3136`). On the direct ENet road that becomes
`ENET_PACKET_FLAG_UNSEQUENCED` (`src/coop-plugin/net/enet_transport.cpp:413-415`, "MOVE is latest-wins;
ordering costs latency"), and when ENet's queue is over its bound the send-bound box keeps **only the
newest value per character** (`enet_transport.cpp:418-421`). That is genuine latest-wins, but it also
means an older sample can be superseded and never arrive.

On the **world-server ("notebook") road** the same send goes through `StoreSendLive`
(`session.cpp:1979`) with `reliable=false`, which is the store link's channel 1
(`src/coop-plugin/store.h:263-265`: "false = unreliable and unsequenced (channel 1, the latest-wins MOVE
and STATE, exactly as on the session link); the world server forwards a LIVE with the reliability it
arrived with"). That is a **store-and-forward hop through a second process**, with its own queue: the
relay holds messages per pair in order while a link is not up (`net/relay_bridge.cpp:315-330`) and
drops unreliable messages when a send buffer is full (`relay_bridge.cpp:291-305`). Queue backlogs up
to 64 MB are tolerated before the pair is closed (`src/common/relaybridge.h:210-211`). So "unreliable,
latest-wins" is only strictly true on the direct road; on the notebook road MOVEs are ordered per pair
and can sit behind a queue, which is jitter the replay clock is not designed for.

### 1.5 Stop messages

`FollowOwnerStopFrame` runs **every frame**, not every 12th (`replicate.cpp:6875`, `6105-6115`). When an
armed (previously moving) character's engine moving flag reads 0 and its body has been still
`kStopStillFrames = 2` frames (`followplay.h:77`), it sends one reliable MSG_MOVESTOP with the exact
position and an owner stamp (`replicate.cpp:6220-6231`, `session.cpp:3139-3152`). This is the only
"edge" event in the movement stream, and it is reliable.

### 1.6 A silent send failure

The send loop only counts success: `if (net::SendMove(...)) { ++g_sent; ++streamed; }`
(`replicate.cpp:6932`). A refused send (transport queue full, notebook link down, `StoreSendLive`
false) is **not retried**; it is only counted in aggregate inside the transport (`g_charLiveFailed`,
`g_liveSendFailed`), not per character, and that character simply misses its 12-frame slot until the
next one. With many owned characters in one frame this is a real, hard-to-see loss source.

---

## 2. Receiver: how the copy is actually moved

### 2.1 Which drive runs

`ApplyRemoteMove` decides `p.follow = PlausibleObj(p.ch) && !IsRetiredObject(p.ch) && !net::IsUidMine(uid)`
(`replicate.cpp:5186`). Every live remote-owned character is therefore a *follow copy*. The follow flag
chooses `FollowDriveStep`; any other row falls back to the older `PathDriveStep`
(`replicate.cpp:2944-2950`). `p.followPlayer = PeerFactionPod(p.ch) == 1` (`5188`) distinguishes a
player's own character copy from an NPC copy.

There are **three distinct ways the body is moved**, and they are mixed at runtime:

1. **Engine pathfinding destination** — `SafeSetDestination` → `CharMovement::setPathGoal`
   (`replicate.cpp:2119-2123`, RVA 0x6607E0). This sets path mode (`+0x378 = 0`) and "queues a request
   the NavMeshMain thread computes" (`replicate.cpp:951-952`). The body is walked by the engine, with
   the engine's own acceleration, turning, collision, doors and arrival.
2. **Straight-line push** — `DriveTowardAim` sets `STEER_BY_DIRECTION` and calls
   `steerDirectly(unit_vector, lim)` (`replicate.cpp:2047`, `2073`), where `lim = distA*distA` is a
   per-frame **distance cap**, because the callee square-roots it (`2049-2059`). There is no speed in
   the vector; magnitude comes only from `desiredSpeed`.
3. **Direct position writes** — `CharMovement::teleportTo` (`replicate.cpp:4845`, `4947`, `4634`),
   the H016 `_setPositionSimple` vtable call per frame in a native combat window
   (`replicate.cpp:4181-4219`), and `AnimationClass::setPosition` for prone bodies (`4650`).

Speed is always a **level**, never a velocity. `replicate.cpp:2077-2085`:

```
// F305 - THE MAGNITUDE. `desiredMotion` is a UNIT direction ...
// `CharMovement::update` supplies the magnitude from a field this drive has never touched: every tick,
// before the mode dispatch, it calls `HavokCharacter::setDesiredSpeed(min(desiredSpeed, speedCap))`.
```

`ApplyDriveSpeed` (`replicate.cpp:1881-1962`) writes `desiredSpeed` every frame (`1953`), defaulting to
`p.authDesired` (the owner's commanded gait). So even with a perfect target, the copy's actual speed is
the engine's response to a cap, filtered through its own acceleration and animation.

### 2.2 The follow replay: T, N, h, D

`FollowFrame` (`replicate.cpp:2573-2624`) runs once per drive frame:

- `p.fTPlay = now - p.fClkOff - p.followD;` (`2591`)
- `p.fMode = followplay::TargetAt(p.trk, p.fTPlay, kExtrapMaxSec, &t);` (`2593`)
- `N` and `h` from the recording: `fHaveH = RouteHeading(...)`, `fHaveN = trk.n > 0`, `fNX/fNZ`
  = newest sample (`2578-2581`).

`TargetAt` (`followplay.h:140-164`) linearly interpolates position and velocity between the two
samples bracketing `tPlay`; past the newest sample it extrapolates along the newest velocity for at
most `kExtrapMaxSec = 0.05` s (`followplay.h:62`, `159-163`) and then **holds**. There is no arc, no
turn model, no acceleration model: a 90-degree turn between two 0.1 s samples is represented as one
diagonal segment.

`D` (`followD`) is `PlaybackDelay(moveIntervalSec)` = `clamp(2*interval, 0.15, 0.30)`
(`followplay.h:228-235`), where `interval` is an EMA of **arrival** intervals
(`replicate.cpp:5300-5302`, 0.8/0.2 weighting, 5 ms floor). Critically, it is recomputed only when the
owner is still or a stop is held:

`replicate.cpp:5305-5311`:
```
// The follow drive's delay is re-read only while the owner stands, so a copy never speeds up or slows down mid-walk
// because the delay moved.
if (p.follow && (followStill || p.stopHeld))
{
    const double d = followplay::PlaybackDelay(p.moveIntervalSec);
    if (d != p.followD) { p.followD = d; ++g_followDRecalc; }
}
```

A character that walks continuously from the moment its puppet is created never re-measures `D`; the
puppet runs on `kDelayDefaultSec = 0.2` (`followplay.h:58`, set in `FollowReset`,
`replicate.cpp:2536`) for its whole life unless the owner stops. This directly contradicts the header's
"the delay D = clamp(kDelayIntervals x the measured report interval ...)" (`followplay.h:13`).

### 2.3 The path destination is deliberately past N

`FollowDest` (`followplay.h:311-329`):

```
const float kw = KeepWalkDist(in.v);
if (gAhead && alongG < alongN + kw) { *dx = in.gx; *dz = in.gz; return kDestGoal; }
*dx = in.nx + in.hx * kw; *dz = in.nz + in.hz * kw;
return kDestKeep;
```

`KeepWalkDist(v) = clamp(v*0.75 + 2, 8, 60)` (`followplay.h:64-67`, `218-225`). For a 27 u/s walker that
is **22.25 units past N**; for a 73 u/s runner it is 56.75 units past. The comment explains the intent:
"a fresh path always lands before the old one ends" (`followplay.h:26-27`). `kw` is computed from the
owner's *unsmoothed* reported speed, which the project itself says reads 30-52 for a 27 u/s walker, so
`kw` jitters between roughly 18 and 60 units on every report, and the destination moves with it.

For an NPC copy (`playerCopy == false`) or a hidden copy, the destination is `N` itself
(`followplay.h:320-323`), and a hidden NPC copy re-plans only after `N` moved
`kNpcHiddenReplanDist = 12.0f` (`followplay.h:97-100`, `343-348`).

### 2.4 Path entry and the budget

A player's copy enters path mode from the owner's **first moving report**, regardless of distance:
`followplay.h:335-341` — `if (playerCopy && ownerMoving && haveH) return true;`. Since `ownerStopped`
is false while the owner walks, the copy stays in path mode (`replicate.cpp:2715-2718`). So in normal
walking, a player's copy is **always path-driven**, not pushed.

Path issues are gated by:

- `kPathEnter = 6.0f`, `kPathLeave = 3.0f` (`replicate.cpp:958-959`);
- `kPathReissueDist = 4.0f` (`960`), `kPathIssueFloorSec = 0.5` per copy (`961`), or
  `cooppath::kMinIssueGapSec` (0.2 s) if the previous path landed;
- a global `kPathBudgetPerFrame = 8` setDestination calls per frame across all copies (`962`);
- `kPathHoldSec = 5.0` s of push after a path that made no progress (`965`);
- `kPathProgressMin = 2.0` units of aim-distance shrink per 240-tick window (`964`, `330`).

With 100+ copies, 8 issues/frame is a real queue; at 20 fps that is 8 issues per 50 ms, and a copy
can wait many frames for its turn (`g_pathBudgetDeferred`, `2877`). The copy's destination therefore
updates in coarse, delayed steps.

### 2.5 The never-past halt

`FollowDriveStep` (`replicate.cpp:2676-2707`):

```
if (!hidden && p.fHaveH && !p.fBehind && (p.stopHeld || p.fHaveN))
{
    const float lx = p.stopHeld ? p.stopX : p.fNX, lz = p.stopHeld ? p.stopZ : p.fNZ;
    if (p.fHeld && !p.stopHeld && NeverPastRestart(...)) p.fHeld = false;
    if (!p.fHeld && p.fCopyAlongV > kFollowPastMovingSpeed && NeverPastHalt(...))
    {
        p.fHeld = true;
        ...
        if (p.pathMode) PathLeave(...);
```

with `NeverPastHalt` true when the copy is within `kPastRange = 30` units of `N` and
`dx*hx + dz*hz > -kPastSlack` (`followplay.h:68-69`, `284-290`), and restart only when `N` is more than
`kRestartAhead = 6.0f` ahead of the copy along `h` (`followplay.h:70`, `292-295`). It applies to any
**visible** copy (`hidden = p.fVum != 1`, `replicate.cpp:2669`; VUM is `Character+0xE4`,
`2521-2527`) that is moving forward faster than `kFollowPastMovingSpeed = 0.5` u/s
(`replicate.cpp:2642`).

This is the key contradiction: the path destination is `N + h*kw` (up to 60 units **past** `N`), but the
halt forbids the copy from getting level with `N`. So the copy is commanded to walk past the owner and
then stopped exactly at the owner's newest reported position, and held there until the owner is 6 units
further along. At 27 u/s the standstill is ~0.22 s (6/27), then the copy must re-enter path mode and
issue a new destination (the previous path was left at the halt) and close the 6-10 unit gap at the
catch-up differential (lag/2 = 3-4 u/s at lag 6-8), which takes ~2 s and ~60 units of travel. The
cycle is therefore a **~2-3 s sprint/wait loop**: ~0.4 s near-stationary at `N`, then a faster-than-owner
walk that slowly closes 6-10 units, then another stop at the new `N`. The `fCopyAlongV` guard means the
halt only arms while the copy is actually moving forward, so the loop is: sprint, cross `N`, halt, wait
for `N` to advance 6, re-plan, sprint again.

For a **hidden** copy the halt is skipped entirely; the engine itself "moves it in big saved-up steps"
(`replicate.cpp:2521-2523`, at most 6 hidden characters fully updated per frame), and the destination
is only re-planned every 12 units. When such a copy becomes visible, it is both far from `N` and has
been moving in steps, and the never-past halt then freezes it wherever it is relative to `N`.

### 2.6 Speed control: the third setpoint

`ApplyDriveSpeed` for a follow copy uses `lag = p.fE`, which `FollowFrame` computes as
`(T - copy)·h` (`replicate.cpp:2616-2623`) — the error against the **delayed** target, not against `N`
or the path destination. Then:

- proportional catch-up (`g_catchup2`, default true, `replicate.cpp:846-851`):
  `boosted = authDesired + lag / kC2Tau` (tau 2.0 s), capped at
  `authDesired * (1.4 → 2.0)` between lag 15 and 25, hard cap 45 (`1902-1913`);
- runboost ceiling raise when `lag > kBoostEnterLag = 4`, released under `kBoostLeaveLag = 1`
  (`followplay.h:71-72`, `replicate.cpp:1859-1877`);
- slow-down when **ahead** of `T`: `PaceFactor(e) = 1 - 0.3 * clamp(-e/10, 0, 1)` for `e < -1.5`
  (`followplay.h:73-75`, `391-399`, applied at `replicate.cpp:1936-1940`).

Now consider a copy that is doing exactly what the path asks: it sits at `N`, which is `v*D` ahead of
`T` (5.4 units for a 27 u/s walker at D=0.2). Its `e = -5.4`, so it is *permanently* slowed by
`1 - 0.3*0.54 = 0.838` (16%). Slowing makes it fall behind `N`, so `lag` becomes positive and the
catch-up boost kicks in. The controller is measuring against one point while the position controller
is aiming at another; the two fight, and the result is a sustained speed oscillation around `N`.

The same loop has hard discontinuities at `lag = 0.75`, `4`, `15`, `25` and `-1.5` units, so even small
target jitter produces visible speed pops.

### 2.7 Arrival stop and the 4 u/s floor

At `dist <= kArriveDist = 1.5` (`replicate.cpp:137`, `4469`) with `authMoving` false, the drive issues
an explicit zero steer and syncs `desiredSpeed` to the owner's (`4491-4509`). This is the correct
"stop where you are" path, but note that `dist` is measured to `p.tx` (the last applied MOVE), not to
the replay target; a copy can be "arrived" at the owner's newest point while its replay target is
elsewhere.

`desiredSpeed` is never commanded below `kAuthSpeedFloor = 4.0` (`replicate.cpp:863`, `1942`): if the
authority's level is 0 (stopped) or -1 (unreadable), the copy is commanded **4 u/s**, not 0. A stopped
owner's copy that is not in the arrival branch therefore creeps.

### 2.8 Latency budget and overshoot

The end-to-end command delay is the sum of:

- **sample quantisation**: the target is built from reports spaced 12 owner frames apart
  (0.1 s at 118 fps, 0.6 s at 20 fps) (`replicate.cpp:120-123`);
- **replay delay** `D` 0.15-0.30 s, plus the min-filter clock's jitter bias (§4.3);
- **transport**: direct ENet RTT, or a full game → notebook → game store-and-forward hop
  (`store.h:258-265`, `store.cpp:45296-45303`, `relay_bridge.cpp:315-330`);
- **path computation**: `setDestination` only queues a request for the **NavMeshMain thread**
  (`replicate.cpp:951-952`), the agent status 4/5 means "waiting for the NavMeshMain result"
  (`2138-2140`), and re-plans are floored at 0.5 s per copy (`961`);
- **engine acceleration/deceleration**, which the drive does not model at all.

Overshoot comes from three places:

1. The path destination is past `N` by `kw` (8-60 units, `followplay.h:327`), so the engine's path is
   planned beyond the owner. Only the never-past halt stops it, and that halt is skipped for hidden
   copies and for copies that are not moving forward > 0.5 u/s.
2. A path re-plan does not stop a walking copy: "Re-issuing does not stop a walking copy (0x145CB0 only
   queues, 0x144C90 swaps waypoints); a copy stops on ARRIVAL at its own path end"
   (`replicate.cpp:971-973`). So the engine's own stopping distance is added to the 8-60 unit lead
   before any correction can act.
3. `kw` is computed from the unsmoothed 12-frame velocity, so the destination itself jumps with the
   owner's speed noise, and the path's "off line" re-plan threshold is 8 units
   (`kPathOffLineMax`, `replicate.cpp:994`), i.e. the copy is allowed 8 units of lateral error before
   it re-plans.

On the push side, `lim = distA*distA` (`replicate.cpp:2009`) is a per-frame distance cap, so the push
cannot overshoot its aim, but it can be *blocked* by geometry forever (the F313/F427 history in
`replicate.cpp:920-925`), which is what the path/unstick/snap machinery exists to fix.

### 2.9 Combat: the AI owns the legs and the drive drags the body

Inside a native combat window (`p.nativeWindow`), `DrivePuppet` returns early after a per-frame
**position reconcile**: it reads `CharMovement::pos` (`+0xC4`) and calls the vtable `+0xC8` setter
toward `p.tx` (`replicate.cpp:4155-4219`), with:

- deadband `kReconcileDeadband = 0.5` (`replicate.cpp:592`, `4159`);
- error decay `1 - exp(-dt/0.15)` (`kReconcileTau`, 577, `4192`);
- pull rate 20 u/s, rising to 60 u/s beyond 5 units (`578-588`, `4193-4194`);
- absolute cap `kReconcileMaxStepAbs = 0.80` per frame (`590`, `4195`).

The code itself flags the consequence at `replicate.cpp:4140-4143`: "the aim point here is the last
STREAMED sample, not the lead-extrapolated point the ordinary drive uses below, so for a fast-moving
character the error floor is speed x send interval. Fighters move slowly; walkers do not." In other
words, in combat the copy is continuously dragged toward a 0.1-0.6 s old point while its own AI walks
it, and the two motions superpose. At window close the copy is snapped to `p.tx` if the drift is at
least `kNcSnapOnlyAbove = 2.0` units (`combat.cpp:8043`, `11213-11216`; `SnapPuppetToAuthority`,
`replicate.cpp:7976-8012`), with no distance cap of its own.

---

## 3. Every condition that causes a visible snap, teleport, or speed change

### 3.1 Teleports / position placements

| # | Trigger | Constants | Where | What the player sees |
|---|---|---|---|---|
| T1 | **Far snap**: distance to `p.tx` > `kLostDist` | `kLostDist = 250.0f` (`replicate.cpp:296`); only at a progress-window edge (`windowRolled`, `4892`), i.e. every `kProgressWindowTicks = 240` frames (`330`); sample age < `kSnapMaxSampleAgeSec = 3.0` (`345`, `3070`); not attached/in a cage (`3075-3080`); rate cap 5 per 60 s (`342-343`, `3081-3085`); not prone/ragdoll/gave-up (`4881-4884`); target area loaded (`4895-4913`) | `replicate.cpp:4861-4958` | Body appears at the owner's current position, up to 250+ units away |
| T2 | **Stuck snap**: 2 consecutive stalled windows | `kStalledWindows = 2` (`333`), `kProgressWindowTicks = 240` (`330`), `kProgressMin = 2.0` units moved (`331`), or "not closing + mostly sideways" with `kNotClosingTowardMax = 0.3` (`357`, `4701-4702`) | `replicate.cpp:4811-4858` | Body jumps to the owner's point after 4 s at 118 fps (24 s at 20 fps) of sliding |
| T3 | **Prone snap**: non-move-driving (prone, not crawling) copy > 5 units | `kProneSnapDist = 5.0f` (`replicate.cpp:1607`), `4533`; max 3 tries (`kSnapMaxTries = 3`, `1622`) | `replicate.cpp:4533-4659` | Downed body teleports 5+ units, or is left wrong after 3 attempts |
| T4 | **Combat window close**: drift ≥ 2 units | `kNcSnapOnlyAbove = 2.0f` (`combat.cpp:8043`, `11215`) | `combat.cpp:11210-11220`; `SnapPuppetToAuthority`, `replicate.cpp:7976-8012` | Body snaps to `p.tx` whenever a fight window closes |
| T5 | **Combat drift close** at `kLostDist` | `kLostDist = 250.0f`, `winbound::DriftClosesWindow` | `replicate.cpp:4054-4063`, `6868-6872`; `combat.cpp:11411-11436` | Fight window ends, drive takes over; the subsequent far snap moves the body |
| T6 | **H016 per-frame reconcile** | deadband 0.5, tau 0.15 s, 20-60 u/s, 0.8 u/frame cap | `replicate.cpp:4155-4219` | Combat copies slide/drag toward a stale sample rather than walk |
| T7 | **FloorStep / TeleportOnOwnerFloor** | owner height ±20 game units (`replicate.cpp:1178`, `4206-4208`) | `replicate.cpp:4467-4468`, `4845`, `4947`, `8002` | Copy pops vertically to the owner's floor |
| T8 | **PlaceHold** after any placement | holds until the write shows or times out (`4451-4463`) | `replicate.cpp:4451-4463` | Copy freezes for a few frames after each placement |
| T9 | **Retire far-unloaded** copy (owner's area not loaded here) | `stalecopy::FarUnloadedRetire` | `replicate.cpp:4896-4913`, `6862-6867` | Character vanishes; reappears later via lost-copy resend |
| T10 | **Owner teleport** (> 50 units between samples) clears the recording | `kOwnTeleportDist = 50.0f` (`replicate.cpp:988`, `5208`) | `replicate.cpp:5208-5209`, `5250` | Destination jumps to the new point; smoothing re-primes |

### 3.2 Speed changes / stop-start

| # | Trigger | Constants | Where |
|---|---|---|---|
| S1 | Never-past halt at `N` / restart at `N` + 6 | `kPastSlack 0.5`, `kPastRange 30`, `kRestartAhead 6`, `kFollowPastMovingSpeed 0.5` | `replicate.cpp:2676-2707`; `followplay.h:68-70`, `284-295` |
| S2 | Behind-schedule mode (aim = `O`, catch-up lag = full distance, never-past off) | enter when `|T-O| > v*(D+0.1)+4`, exit at half (`kBehindPadSec 0.1`, `kBehindPadDist 4`) — 12.1 u for a 27 u/s walker, 26 u for a 73 u/s runner | `followplay.h:90-96`, `469-479`; `replicate.cpp:2601-2611` |
| S3 | Proportional catch-up (follow) | `tau 2.0`, cap `1.4x → 2.0x`, hard cap 45, dead 0.75 | `replicate.cpp:1901-1913`; `846-851` |
| S4 | Runboost ceiling raise/release | enter `lag > 4`, leave `< 1` | `followplay.h:71-72`; `replicate.cpp:1859-1877` |
| S5 | Pace cut when ahead of `T` | 1.5 dead, full at 10, max 30% | `followplay.h:73-75`, `391-399`; `replicate.cpp:1936-1940` |
| S6 | Legacy H020 catch-up (non-follow rows) | enter `20`, leave `4` (8 in path mode), `2x`, cap 45 | `replicate.cpp:834-837`, `1920-1929` |
| S7 | Arrival stop / stop sync | `kArriveDist 1.5`; follow stop radii 0.5 / 1.5 | `replicate.cpp:4469-4509`; `followplay.h:79-85` |
| S8 | Path abandoned → straight push for 5 s | `kPathHoldSec 5.0` | `replicate.cpp:965`, `2752-2758` |
| S9 | `desiredSpeed` floor when the authority level is 0/unknown | `kAuthSpeedFloor 4.0` | `replicate.cpp:1942`, `863` |
| S10 | Never-past stop-point "shortOf" push, then halt | `p.fStopArrive` 0.5 / 1.5 | `replicate.cpp:2691-2698` |

S1-S5 are not edge cases: they are active on **every** walking follow copy, every frame.

---

## 4. Packet loss, out-of-order, late samples, and the clock/delay logic

### 4.1 Loss

Each MOVE is a full snapshot, so a lost one "self-heals on the next tick - no delta chain"
(`replicate.cpp:9-11`). But "self-healing position" is not "no visible error":

- With `D` at or below one send interval (40 fps and below, §1.1), a single lost report leaves a hole
  of **2 intervals** (0.8-1.2 s at 30-20 fps). `TargetAt` will place the target on the straight line
  across that hole (`followplay.h:145-156`), cutting any corner or missing any stop the owner made
  inside it.
- `h` and `v` also freeze at the last moving report (`followplay.h:177-191`), so the along-route
  direction used for the never-past check and the speed error is stale across the hole.
- If the hole is long enough that `|T-O|` exceeds the behind-schedule limit, the copy switches to
  "behind" mode and sprints to `O` with `lag` equal to the whole gap (§4.4/S2). That is the visible
  catch-up lurch.
- If `D` is 0.2 (frozen default, §2.2) and the link hiccups for > 0.25 s, `tPlay` passes the newest
  sample; the target is extrapolated only 0.05 s and then **held** (`followplay.h:157-163`), so the
  copy stands still until the next report lands, then the target jumps forward by the distance
  travelled in the gap (5.4 units per 0.2 s at 27 u/s) and the speed loop lurches.
- Stop messages are reliable, so a lost MOVE around a stop is usually covered; but a MOVE stamped
  before a held stop is dropped whole (`MoveVsStop`, `followplay.h:441-447`, `replicate.cpp:5203-5204`),
  so while a stop is held the recording can be starved of the "owner walked on" report until one
  arrives stamped after the stop and more than `kStopSameDist = 0.5` away (`followplay.h:81`).

### 4.2 Out-of-order: the recording rejects it, the live fields do not

`Push` drops a sample older than the newest and returns 0 (`followplay.h:123-136`), and the caller
counts it (`replicate.cpp:5231`: `if (followplay::Push(&p.trk, sm) == 0) ++g_followOutOfOrder;`).

But the same call then **unconditionally** writes the live "owner's newest point":

`replicate.cpp:5283-5286`:
```
p.tx = x; p.ty = y; p.tz = z; p.ownerSampleAt = NowSeconds();
NoteGiveUpOwnerPoint(p);
p.velX = velX; p.velZ = velZ;
```

There is no stamp check here. So a late, older MOVE:

- moves `p.tx`/`p.tz` **backwards**, and `p.tx` is the point used by
  `BehindScheduleStep` (`2601`), the far/stuck snap target (`4837`, `4939`), the non-follow lead aim
  (`4302`), the arrival test (`4469`), and `OwnerPoint` (`followplay.h:483-487`);
- overwrites `p.velX/p.velZ`, which are used by the non-follow lead and by `authMoving` (`4277-4280`);
- resets `p.lastMoveAt` (`5303`), so a stale sample makes the owner look freshly heard
  (`ageSec` in `4263`, `4338`) and can keep `authMoving` true;
- feeds the smoothing block a displacement across two *non-adjacent* samples (`5247-5250`), which can
  be read as a > 50-unit teleport and reset the owner heading/speed;
- is not recorded, so `N` (track newest, `2581`) and `O` (`p.tx`) can now be **different points** —
  the destination is built from `N` while the behind test uses `O`.

This is the cleanest code-level bug in the movement path, and it is exactly a rubberband: a packet
delivered late makes the copy's destination and snap target jump backwards, then the next in-order
packet jumps them forward again.

### 4.3 Clock and delay

`stampMs` is `NowSeconds()` in whole milliseconds, truncated to 32 bits
(`replicate.cpp:5365-5369`), and unwrapped at the receiver against the last stamp
(`followplay.h:241-255`). `ClockOffsetUpdate` keeps the **minimum** of `arrival - ownerT` over two
half-windows of `kClockWindowSec = 5.0` s (`followplay.h:63`, `258-269`).

A min-filter is biased to the **fastest delivery** in the last 5 s. When a packet arrives faster than
the minimum (or the window rolls), the estimated owner time moves forward; every other packet is then
interpreted as "the owner is further ahead than the recording" and pushes `tPlay` past the newest
sample, where `TargetAt` holds after 0.05 s. The copy waits, then the fast path recurs and the target
jumps. One 5 s window can contain a single fast packet that sets the offset for the whole window.

`D` is added on top: `tPlay = now - offset - D` (`replicate.cpp:2591`). Because `D` is frozen during
walking (§2.2), a mid-walk frame-rate change (e.g. the owner drops from 118 to 40 fps under load) is
never reflected: the copy keeps replaying with the old delay while the sample spacing doubles.

### 4.4 Silence / expiry

`OwnerMovingNow` requires the newest report to be moving and no more than `horizon` old
(`followplay.h:170-174`), where `horizon = 3*interval` clamped to `[0.35, 3.0]` s
(`replicate.cpp:223-224`, `4267-4269`). Silence therefore means "stop where you are", not "walk back"
— that part is sound. But the horizon is 1.8 s at 20 fps: a copy whose owner's stream stops keeps
being driven toward the last point for up to 1.8 s, then goes idle there. If the owner's stream
resumes, the first new MOVE can be far away and the copy is suddenly behind schedule.

A snap is declined outright if the owner's last sample is `kSnapMaxSampleAgeSec = 3.0` s old
(`replicate.cpp:345`, `3070-3074`), so during a 3 s outage the copy cannot even be corrected; after it,
the first window may snap it hundreds of units.

---

## 5. The biggest architectural reasons a copy cannot track its owner smoothly

1. **The stream is a low-rate, frame-counted position snapshot, not state.** 12-frame cadence makes
   the information rate 1.7-9.8 Hz depending on the owner's FPS, with no velocity/acceleration
   continuity and no turn model. Everything downstream is reconstruction.
2. **The reconstruction runs on a fixed 0.15-0.30 s delay that is not actually measured during
   motion** (`replicate.cpp:5305-5311`), and the buffer is capped below the "two intervals" design
   point at ≤ 40 fps (`followplay.h:57-61`). Jitter and loss therefore reach the target directly.
3. **Three inconsistent setpoints.** `T` (delayed replay), `N` (newest report), and `N + h*kw`
   (path destination, up to 60 units past `N`) are all active. The position controller aims past `N`,
   the safety rule forbids passing `N`, and the speed controller measures against `T` (behind `N`).
   Any two of these produce a limit cycle; all three guarantee one.
4. **The actuator is another game engine.** `setDestination` is an asynchronous NavMesh request
   (`replicate.cpp:951-952`, `2138-2140`), `desiredSpeed` is only a cap (`2077-2085`), and the engine's
   arrival semantics stop the body at its path end (`971-973`). The drive cannot command a position or
   a velocity; it can only request a path and a speed level, then wait.
5. **"Correction" is a teleport with huge thresholds and frame-timed detection.** 250 units (far),
   5 units (prone), 2 units (combat close); 2 windows × 240 ticks of stall before the stuck snap —
   4 s at 118 fps but **24 s at 20 fps** — and at most 5 snaps per 60 s before the copy is abandoned
   (`replicate.cpp:296`, `330-345`, `4811-4958`, `3068-3086`). Slow-frame-rate sessions therefore get
   long, visible drift followed by a large jump.
6. **Ordering and clock handling are partial.** The recording protects itself, but the live fields do
   not (§4.2); the clock is a min-filter biased to the fastest packet (§4.3); the delay is not
   re-measured while walking (§2.2).
7. **The notebook adds a store-and-forward process in the middle.** MOVE crosses game → world server →
   game, ordered per pair while queued (`relay_bridge.cpp:315-330`), dropped on a full unreliable
   buffer (`291-305`), and queued behind other live traffic. The latency model in the follow drive
   assumes nothing about this except a min-filter.
8. **Combat hands the legs to the AI and drags the body.** The reconcile aim is the last streamed
   sample (`replicate.cpp:4140-4143`), so the error floor is `speed × send interval`; on window close
   the body is snapped with no distance bound (`7976-8012`).

---

## 6. Ranked root causes

1. **Frame-counted 12-tick snapshot cadence + short, mostly-frozen replay delay + 0.05 s
   extrapolation.** The copy is reconstructing a route from 1.7-9.8 Hz samples on a 0.15-0.30 s delay
   that is not re-measured during walking, with straight-line interpolation between samples.
   `replicate.cpp:120-123`, `5305-5311`; `followplay.h:57-63`, `140-164`, `228-235`.
2. **Contradictory setpoints: path destination past `N`, never-past halt at `N`, speed error against
   `T`.** The destination is `N + h*kw` with `kw` up to 60 units (`followplay.h:327`, `64-67`); the
   halt stops the copy at `N` and only restarts at `N+6` (`replicate.cpp:2676-2707`,
   `followplay.h:68-70`, `284-295`); the speed loop cuts up to 30% when ahead of `T`
   (`replicate.cpp:1936-1940`) and boosts up to 2x/45 when behind (`1901-1913`). The result is a
   periodic sprint/wait limit cycle (roughly 0.4 s near-stationary then a ~2 s faster-than-owner walk
   at 27 u/s), not continuous motion.
3. **Out-of-order MOVEs overwrite the live owner point and velocity.** The recording drops them
   (`followplay.h:129`, `replicate.cpp:5231`) but `p.tx/p.ty/p.tz/velX/velZ/lastMoveAt` are written
   unconditionally (`replicate.cpp:5283-5286`, `5303`), so a late packet yanks the destination, the
   snap target, the behind test and the non-follow aim backwards.
4. **Snap/catch-up is the routine corrective, with huge thresholds and frame-timed detection.** Far
   snap at 250 units (`296`), prone at 5 (`1607`), combat close at 2 (`combat.cpp:8043`), stuck after
   2×240 ticks (`330-333`), rate-capped at 5/60 s (`342-343`), abandoned after 3 failures
   (`4426-4444`, `4725-4736`). At 20 fps a stuck copy drifts for 24 s before the jump.
5. **Driving through a second engine: asynchronous path requests, `desiredSpeed` as a cap, engine
   arrival stops, and a global 8/frame path budget.** `replicate.cpp:951-952`, `2077-2085`,
   `2119-2123`, `961-962`, `971-973`. Even a perfect target cannot be tracked without a control lag
   and overshoot.
6. **Clock/jitter handling:** 5 s min-filter offset (`followplay.h:63`, `258-269`), delay frozen
   during motion (`replicate.cpp:5305-5311`), velocity/heading unsmoothed and quantised to the send
   interval (`followplay.h:177-191`, `replicate.cpp:5474-5499`).
7. **The notebook relay** adds an ordered store-and-forward hop with queueing and unreliable drops
   (`store.h:258-265`, `store.cpp:45296-45303`, `relay_bridge.cpp:291-330`), which the delay logic
   does not model beyond the min-filter.
8. **Combat:** AI-owned legs + per-frame position drag to a stale sample + an unbounded snap at window
   close (`replicate.cpp:4054-4228`, `4140-4143`, `7976-8012`, `combat.cpp:8043`).

---

## 7. Comments that overstate or contradict the code

1. `followplay.h:13` — "the delay D = clamp(kDelayIntervals x the measured report interval ...)".
   Reality: only recomputed when the owner is still or a stop is held (`replicate.cpp:5305-5311`);
   a continuously walking character runs on the default 0.2 s or its last standing value.
2. `followplay.h:13-14` — "two intervals, so one lost report still leaves a real report on either
   side". Reality: `kDelayMaxSec = 0.30` makes D ≤ one interval at 40 fps and half an interval at
   20 fps (`followplay.h:60-61`).
3. `followplay.h:22-23` — destination "N" for a copy the engine updates only in turns; the same
   paragraph says a player's copy uses `K = N + h x KeepWalkDist`, up to 60 units **past** the
   owner, which the never-past rule then forbids (`followplay.h:34`). Both are implemented; they
   disagree.
4. `followplay.h:1-3` / `replicate.cpp:1-11` — "latest-wins" and "a dropped one self-heals". True for
   position; not true for the copy's *motion*, because `p.tx`/`vel` are order-blind (§4.2) and
   correction is a 250-unit teleport (§3.1).
5. `replicate.cpp:120-122` — "every 12th tick is ~10 Hz". Only at 118 fps; at 60 fps it is 5 Hz, at
   20 fps 1.67 Hz (`6880`).
6. `replicate.cpp:330` — `kProgressWindowTicks = 240` "~2 s at the ~118/s in-game pump". It is 12 s at
   20 fps; every stall/snap/unstick timer built on it scales the same way (`937`, `333`, `4811`).
7. `replicate.cpp:4140-4143` — the combat reconcile error floor is `speed x send interval`, stated as
   a known limitation; it is nevertheless active on every combat copy.

---

## 8. Appendix: constants cited

| Constant | Value | File:line |
|---|---|---|
| `kSendEveryTicks` | 12 | `replicate.cpp:123` |
| `kArriveDist` | 1.5 | `replicate.cpp:137` |
| `kMovingEpsilon` | 2.0 u/s | `replicate.cpp:162` |
| `kMaxPlausibleSpeed` | 150 u/s | `replicate.cpp:201` |
| `kVelAgeFloorSeconds` / `Ceil` | 0.35 / 3.0 s | `replicate.cpp:223-224` |
| `kLostDist` | 250 u | `replicate.cpp:296` |
| `kProgressWindowTicks` | 240 frames | `replicate.cpp:330` |
| `kProgressMin` | 2.0 u | `replicate.cpp:331` |
| `kStalledWindows` | 2 | `replicate.cpp:333` |
| `kSnapRateMax` / `WindowSec` | 5 / 60 s | `replicate.cpp:342-343` |
| `kSnapMaxSampleAgeSec` | 3.0 s | `replicate.cpp:345` |
| `kCatchupEnter/Leave/Mul/Cap` | 20 / 4 / 2 / 45 | `replicate.cpp:834-837` |
| `kC2Tau/MaxMul/RampFrom/RampTo/Dead` | 2.0 / 1.4 / 15 / 25 / 0.75 | `replicate.cpp:847-851` |
| `kPathEnter/Leave/Reissue` | 6 / 3 / 4 u | `replicate.cpp:958-960` |
| `kPathIssueFloorSec` | 0.5 s | `replicate.cpp:961` |
| `kPathBudgetPerFrame` | 8 | `replicate.cpp:962` |
| `kPathHoldSec` | 5.0 s | `replicate.cpp:965` |
| `kProneSnapDist` | 5.0 u | `replicate.cpp:1607` |
| `kOwnTeleportDist` | 50 u | `replicate.cpp:988` |
| `kReconcileDeadband` | 0.5 u | `replicate.cpp:592` |
| `kReconcileTau` | 0.15 s | `replicate.cpp:577` |
| `kReconcileMaxRate` / `Boost` | 20 / 60 u/s | `replicate.cpp:578-587` |
| `kReconcileMaxStepAbs` | 0.80 u/frame | `replicate.cpp:590` |
| `kNcSnapOnlyAbove` | 2.0 u | `combat.cpp:8043` |
| `kTrackLen` | 16 | `followplay.h:57` |
| `kDelayDefault/Min/Max/Intervals` | 0.2 / 0.15 / 0.30 / 2.0 | `followplay.h:58-61` |
| `kExtrapMaxSec` | 0.05 s | `followplay.h:62` |
| `kClockWindowSec` | 5.0 s | `followplay.h:63` |
| `kKeepWalkSec/Pad/Min/Max` | 0.75 s / 2 / 8 / 60 | `followplay.h:64-67` |
| `kPastSlack/PastRange/RestartAhead` | 0.5 / 30 / 6 | `followplay.h:68-70` |
| `kBoostEnterLag/LeaveLag` | 4 / 1 | `followplay.h:71-72` |
| `kPaceDeadErr/FullErr/MaxCut` | 1.5 / 10 / 0.3 | `followplay.h:73-75` |
| `kStopStillFrames` | 2 | `followplay.h:77` |
| `kStopArriveDist/Wide` | 0.5 / 1.5 | `followplay.h:79-85` |
| `kStopStallSec` / `kStopProgressMin` | 1.0 s / 0.25 u | `followplay.h:86-89` |
| `kBehindPadSec/PadDist` | 0.1 s / 4.0 u | `followplay.h:90-91` |
| `kNpcHiddenReplanDist` | 12.0 u | `followplay.h:97` |
