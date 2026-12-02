# Combat replication in Shared-Wastelands — desync, teleports, rubberbanding

Evidence-backed findings. Every claim below is anchored to a file:line in
`/opt/data/cache/scratch/Shared-Wastelands`. Where a code comment and the code disagree, the
code is quoted and the disagreement is stated. Constants are quoted verbatim.

Files read: `src/coop-plugin/combat.cpp` (14,694 lines), `src/coop-plugin/replicate.cpp`
(8,546), `src/coop-plugin/medical.cpp` (`detour_applyDamage`), `src/coop-plugin/spawn.cpp`
(`ApplyHealth`), `src/coop-plugin/net/session.cpp` (message entry points),
`src/common/{hitwire,meleewire,fightchoice,blockpick,shotgate,swinggate,windowbound,ragdollrest}.h`.

Frame pump order (matters for every race below), `command_channel.cpp:612-619`:

```
coop::net::SessionTick();   // polls the socket, ENQUEUES
coop::InQueueDrain();       // APPLIES: COMBATMODE, SWING, HIT, SWING_END, BLOCK_PICK ...
coop::ReplicateTick();      // drives puppets every frame; sends on its own cadence
```

All three run on the main thread. The *engine's* AI (`AI::periodicUpdate` →
`CombatClassAI::update` → decide step), the melee hit `Character::hitByMeleeAttack`, the
block picker and the attack-move picker all run on the AI worker thread.

---

## 1. Who simulates a fight, who only plays it back

### 1.1 The owner

The game that runs a character owns everything about it:

* **Position** — streamed every 12th tick (`kSendEveryTicks = 12`, `replicate.cpp:123`), i.e.
  ~10 Hz at the 118 Hz pump, with the current position every time (`replicate.cpp:6932`).
* **Combat mode and target** — edge-detected and sent as COMBATMODE
  (`combat.cpp:11156` `bool edge = (w->lastOn != on) || (on != 0 && targetUid != w->lastTarget);`,
  send at `combat.cpp:11196`).
* **Swings** — `SWING` is sent **only for characters this game runs**:
  `if (mine && g_swingRepl && st == SWORD_SWING && w->lastState != SWORD_SWING ...)`
  (`combat.cpp:10692-10693`), with the move name at `10724-10729` and `SWING_END` at
  `10738-10741`. The header states the rule: *"SENDING is AUTHORITY ONLY"* (`combat.cpp:11138`).
* **Damage** — the *victim's* game decides every melee blow (§2).

There is **no player-character filter** on the COMBATMODE send: the loop walks the whole mirror
(`combat.cpp:10544`), refuses only when the target is not replicated (`11185-11194`), and the
comment at `11177-11184` explicitly reasons about "a puppet in combat mode swinging at a
REPLICATED victim". So an owner's **NPC** fighting a replicated opponent also broadcasts ON.

### 1.2 The copy: suppressed and driven — until a native combat window opens

A copy is a puppet: AI gated (`SuppressCharacter`, `ai_spike.cpp:876-926`; the gate is a table
entry consulted at the top of `AI::periodicUpdate`, `ai_spike.cpp:443-451`) and position-driven
(`DrivePuppet`, `replicate.cpp:3972`).

On a COMBATMODE **ON** edge the mod deliberately stops driving and hands the fight to the
copy's own engine. `ApplyRemoteCombatMode` ON branch:

```
combat.cpp:11513   cc->enterCombat(h, 0, true);                       // local handle, target
combat.cpp:11533   earlyOrdered = InjectAttackOrder(c, target, 5);     // TASK_MELEE_FOCUSED, 5
combat.cpp:11849   const bool ordered = earlyOrdered || (!g_combatOrders && InjectAttackOrder(c, target, 5));
combat.cpp:11850   if (!ordered) { ++g_ncOrderFailed; ++g_ncOpenRefusedNoOrder; }
combat.cpp:11856   if (!SetPuppetNativeWindow(uid, true)) ++g_ncOpenNoPuppet;
combat.cpp:11857   SuppressCharacter(c, false);                       // <-- AI RELEASED
combat.cpp:11858   w->nativeOn = 1; w->nativeOpenTick = g_cmPulseTick;
```

The order is written first *because* the first free decision pass must find it
(`combat.cpp:11819-11820`: "Order FIRST, gate SECOND ... or it chooses for itself (T071's
failure)"). `InjectAttackOrder` issues the task and then allows exactly one decision pass
(`replicate.cpp:7164-7169`), so the copy adopts *that* order on the pass the release makes
possible.

The feature is **on by default**: `bool g_nativeCombat = true;` (`combat.cpp:8001`), justified
in the comment at `7996-8000` — without it a cross-game blow is dropped on both sides.

### 1.3 What the copy's AI is allowed to decide

Everything, with exactly three narrow overrides:

| Decision | Written by the mod? | Evidence |
|---|---|---|
| **Target** (`+0x290`) | **Never.** "The target +0x290 is never written" | `fightchoice.h:42-43`, `combat.cpp:6684` |
| **State** (`+0x1F0`: 3 ready / 9 no target / 10 approach) | Only the decide step's own value; FIGHT_CHOICE does not carry 9/10 through PlanFor | `fightchoice.h:163-168`, `combat.cpp:6813` |
| **Next move** (`+0x1F4`: 0 attack / 1 block / 5 circle / 6 wait) | **Yes**, but only when *both* owner and copy chose state 3 | `PlanFor`: `if (ownerState == 3 && engineState == 3 && Sendable(...)) return kPlanWrite;` (`fightchoice.h:166`) |
| **Swing start** | Player-character copies only: one credit per owner swing | `swinggate.h:59-66` (`kNpc` → `kRun`, i.e. NPC copies are **not** gated) |
| **Block pose** | Only on the *attacker's* copy of the defender, and only if its own picker happens to answer the carried name | `blockpick.h:4-9`, `kTries = 32` (`blockpick.h:39`) |
| **Movement** | Not written — the drive returns before any push | `replicate.cpp:4227-4228` |

And FIGHT_CHOICE only runs at all for a **player-character** copy:

```
combat.cpp:6761   if (uid == 0 || IsUidPlayerCharAnyThread(uid) != 1) return orig_fcDecide(cc);
```

So for an **NPC copy in a window there is no synchronisation of the decision at all** — target,
approach, circle, block, wait and swing timing are all its own.

### 1.4 The window's close

Two kinds, one shared step list (`CloseNativeWindowSteps`, `combat.cpp:11343-11406`), and the
differences are load-bearing:

```
combat.cpp:11351   SuppressCharacter(c, true);                       // gate FIRST
combat.cpp:11355   const int qs = WaitForNoAiPassOn(c, kNcQuiesceMs); // kNcQuiesceMs = 20 ms
combat.cpp:11363-11367  if (winbound::CloseLeavesCombat(kind)) cc->enterCombat(h, 2, false);  // OFF only
combat.cpp:11374   ClearAttackOrder(c);                              // + dropGoals() inside
combat.cpp:11387-11399  if (winbound::CloseEndsAction(kind)) body->finishAction();            // OFF only
combat.cpp:11404   FinishNativeClose(uid, ncw, reason, true);        // place the body
```

`windowbound.h:29-31`: drift close leaves combat mode **and** the action
(`CloseLeavesCombat(kind)`/`CloseEndsAction(kind)` true only for `kCloseOwnerOff`).
`ClearAttackOrder` does `dropAllOrders()` **and** `dropGoals()` (`replicate.cpp:7196,7217`),
which deletes every entry of all five goal lists — the copy has nothing left to choose from.

---

## 2. Damage: who decides, who applies, where the two simulations disagree

### 2.1 The rule (and it is not "the attacker decides")

`meleewire.h:97-109`:

```
kMeleeKeep   - today's rule: the victim's game decides (a blow on a copy makes no result here; a blow on our own is ours);
kMeleeSend   - our player character struck the copy of an NPC another game runs: the hit runs here, a landed blow is sent;
kMeleeIgnore - the copy of another game's player character struck our NPC: that game decides, our result is not applied.
```

Concretely, in `detour_hitByMelee` (`combat.cpp:1124`), `uid = UidOf(self)` is the **victim**:

* **Victim is ours** (`combat.cpp:1136-1225`): the engine's hit runs here, `addWound` applies
  here, the per-part health is read after (`combat.cpp:1198`) and the blow is queued
  (`PendingHit`, ring of `kHitQueueSize = 64`, `combat.cpp:353`) and sent as `HIT`
  (`combat.cpp:5838`). The message carries the result, the move, the block name, the stumble,
  and the per-limb health (`hitwire.h:12-22`).
* **Victim is a copy** (`combat.cpp:1228-1265`): if the attacker is our player character and the
  victim an NPC copy, `kMeleeSend` runs the hit here (block roll, impact, attacker reactions),
  the copy's damage is skipped, and a landed blow (`result == 2`) is sent as MELEE_DECIDED
  (`combat.cpp:1252`). Every other blow on a copy is suppressed:
  `ReadyNotePush(...); ++g_hitsSuppressed; return 0;` (`combat.cpp:1262-1264`).
* **A puppet's blow on a world NPC** is refused outright (`combat.cpp:1284-1291`,
  `g_hitsPuppetThrown`), because the victim has no uid and only one machine would take damage.

The copy's damage is skipped at the source: `medical.cpp` `detour_applyDamage` returns before
`orig_applyDamage` for any character that is not ours (`medical.cpp:763-766`):
`if (uid != 0 && !net::IsUidMineAnyThread(uid)) { ++g_copyDamageSkipped; return; }`.

### 2.2 The replay

`ApplyRemoteHit` (`combat.cpp:1452-1701`) is main-thread. It re-runs the engine's hit on the
victim's copy so the event is visible, but forces the deciding game's answer through two
detours armed for that one call:

```
combat.cpp:1617-1626
    InterlockedExchange(&g_applyingRemote, 1);
    FpArm(victim, blow);            // result, block, stumble from the wire
    const int fightResult = orig_hitByMelee(victim, cutDirection, dmg, attacker, 0, comboId);
    FpDisarm();
```

`detour_fpBlockCheck` returns the carried answer for that thread+CombatClass
(`combat.cpp:1386-1394`), `FpPickStumbleAnswer` searches the engine's own candidates for the
carried stumble name (`combat.cpp:1397-1413`). Then the health is overwritten wholesale from
the wire: `corrected = ApplyHealth(victimUid, parts, partCount, blood);` (`combat.cpp:1667`),
which writes every part's flesh/stun/bandage/splint/age/scale (`spawn.cpp:5544-5585`).

### 2.3 Where the two simulations can disagree

1. **The blow only exists where the swing is replayed.** On the attacker's game the hit on the
   victim's copy returns 0 and sends nothing (§2.1). The wound is produced on the *victim's*
   game, by the *replayed* swing, through `TrySwing` — which has eleven refusals
   (`combat.cpp:9481-9527`: not in combat mode, no target, stagger, already swinging,
   blocking, not AI, `targetTraceBlocked`, no movement, `forcedWP`, no animation,
   `isActionAnimating`). An intent retries for `kSwingIntentTicks = 45` frames
   (`combat.cpp:7877,10785`) or until the credit lapses (`swinggate::kLifeMs = 5000`,
   `swinggate.h:44`) or the owner's `SWING_END` arrives (`combat.cpp:10788`). Every expiry is a
   blow the owner landed and the victim never felt.
2. **The block roll is made at the replaying site.** The defender's block pose is picked
   separately on each game (`blockpick.h:4-8`) and the carried pose is applied *only* on the
   attacker's copy of the defender, and only if its picker answers the name within
   `kTries = 32` rolls (`blockpick.h:39`, `combat.cpp:6526`). On the victim's game the real
   `CombatClass_blockCheck` runs against the victim's own state — so "blocked" on one screen and
   "hit" on the other is a normal outcome, not an exception.
3. **Geometry is evaluated twice.** The replayed swing's arc is tested on the victim's game at
   the copy's position there — a position that has been pulled by the drive (§3) and is at least
   one network hop behind. A swing that connected on the attacker's screen can miss on the
   victim's (no hit call at all → no damage, no message) and vice versa.
4. **Health is only as fresh as the last HIT.** `ApplyHealth` is called from `ApplyRemoteHit`
   only. A HIT that is dropped (ring full, 64 slots, `combat.cpp:1209-1214`), refused for a
   missing attacker (`combat.cpp:1488-1516`), or unplayable (`1536-1583`) leaves the copy at its
   old health until the periodic STATE.
5. **Classification lag lands blows nowhere.** `MeleeDecide` classifies each side on its own
   sweep (`meleewire.h:93-96`); the mismatch cases are counted explicitly
   (`meleeKeptUnclassified`, `meleewire.h:136-141`; `SentUnclassified`,
   `shotgate.h:257-263`) — i.e. the authors already know a blow can be applied by neither game.

---

## 3. Every position correction / snap / teleport path that can run during combat

| # | Path | Trigger / threshold | Where |
|---|---|---|---|
| 1 | **Per-frame reconcile pull** (proportional, toward the owner's last streamed spot) | every frame **inside a native window** | `replicate.cpp:4133-4226` |
| 2 | Window-close snap | drift at close **≥ `kNcSnapOnlyAbove = 2.0f`** units | `combat.cpp:8043,11214-11216` |
| 3 | Drift close (distance bound) | horizontal distance to owner **> `kLostDist = 250.0f`** **and** a fresh owner sample (**< `kSnapMaxSampleAgeSec = 3.0` s**) | `replicate.cpp:296,345,4059`; `winbound.h:17-23`; `combat.cpp:11411-11436` |
| 4 | Snap body placement | `TeleportOnOwnerFloor(uid, 4, mv, Vector3(p.tx,p.ty,p.tz))` — hard set + floor | `replicate.cpp:8002` |
| 5 | Place hold after a placement | holds the ordinary push until the placement shows | `replicate.cpp:8003` (`PlaceHoldStart`) |
| 6 | Far snap (>250) and catch-up snap | unreachable inside a window: the window branch returns at `4227-4228` | `replicate.cpp:4861-4955`, `4685-4750` |
| 7 | Prone snap | **> `kProneSnapDist = 5.0f`**, declined when carried or ragdolled, gives up after `kSnapMaxTries` | `replicate.cpp:1607,4533-4570` |
| 8 | Ragdoll rest move | physics-thread translate, slid in steps | `ragdollrest.h:1-23` |

### 3.1 The reconcile runs during the window — and the comments say it does not

This is the single most important comment/code contradiction in the file.

`replicate.cpp:4044-4046` says:

> *"INSIDE A NATIVE COMBAT WINDOW THE AI OWNS THE LEGS. Measured, not driven ... Correction
> happens at window close (SnapPuppetToAuthority)."*

`windowbound.h:3-4` repeats it: *"a copy in a native combat window is moved by that game's own
AI, not by the drive"*.

But brace-depth checking `DrivePuppet` shows lines `4133-4226` sit **inside** `if (p.nativeWindow)`
(opened at `4054`, closed at `4229`), and that block is the H016 reconcile:

```
replicate.cpp:4143   if (!g_reconcileOn) ++g_rcSkippedOff;
replicate.cpp:4149-4159  else { ... const float err = sqrtf(ex*ex + ez*ez); ... else if (err <= kReconcileDeadband) ... }
replicate.cpp:4192   const float requested = err * (1.0f - expf((float)(-dt / kReconcileTau)));
replicate.cpp:4202   const Ogre::Vector3 np(mp.x + (ex/err)*step, mp.y, mp.z + (ez/err)*step);
replicate.cpp:4208   NudgeFloorSet(setter, mv, np, p.ty, &nfl);
```

with the aim point being the **owner's** position, not the fight target:

```
replicate.cpp:4155-4157
    const Ogre::Vector3 mp = *(const Ogre::Vector3*)((const char*)mv + 0xC4);   // CharMovement::pos
    const float ex = p.tx - mp.x, ez = p.tz - mp.z;
    const float err = sqrtf(ex * ex + ez * ez);
```

and `p.tx/p.tz` are the owner's last streamed MOVE (`PuppetAuthorityPos`, `replicate.cpp:7933-7941`).

Constants (`replicate.cpp:577-592`, `g_reconcileOn = true` at `576`):

```
kReconcileTau          = 0.15f     // error decays as 1 - exp(-dt/tau)
kReconcileMaxRate      = 20.0f     // units per SECOND
kReconcileBoostErr     = 5.0f      // above this, +4 u/s of pull per unit of error
kReconcileMaxRateBoost = 60.0f     // pull-RATE cap
kReconcileMaxStepAbs   = 0.80f     // absolute per-frame ceiling
kReconcileMaxDt        = 0.05
kReconcileDeadband     = 0.5f      // inside this, leave the body alone
```

**Consequence.** For the whole duration of a fight the copy is a body with two masters: the
released AI walking toward *its own* target at locomotion speed, and the reconcile dragging its
`CharMovement::pos` toward *the owner's* spot at up to **60 units/second** (0.8 units/frame).
The two write the same field. This is a spring anchored on the owner: the AI takes a step, the
drive pulls it back, the AI takes the step again — which is exactly rubberbanding. It also
explains swings that connect on one screen and not the other: a copy dragged backwards
mid-arc is out of range on the game that decides the blow (§2.3 point 3).

The window close line even reports these steps, so the behaviour is measured, not hidden:
`rcSteps`, `rcMaxStep`, `rcReqMax`, `rcVisMaxStep3D` (`combat.cpp:11247-11248`), and the
aggregate counts windows whose worst drift passed 5 units (`g_ncParityOver5`, `combat.cpp:8007,
11230`), with a measured 26.8-unit average peak in run B (`combat.cpp:8009`).

The close path's own justification is circular evidence for this: `combat.cpp:11211-11213`
skips the snap because *"with reconciliation the drift at close is ~1-2 units (T104)"* — the
1-2 units are produced by the reconcile pull that is not supposed to be running during the
window. Remove the pull and the drift at close becomes whatever the AI's own chase left, which
is why the snap threshold exists at all.

---

## 4. Does the copy re-acquire targets, move, block, swing on its own?

**All four.** Per §1.3:

* **Targets** — yes. `+0x290` is never written by FIGHT_CHOICE (`fightchoice.h:42-43`). The only
  writer besides the engine is the replay's own `cc->setTarget(target)` inside `TrySwing`
  (`combat.cpp:9548`), which therefore *competes* with whatever the AI chose.
* **Movement** — yes, and the drive returns without pushing (`replicate.cpp:4227-4228`); only
  the reconcile pull still writes (§3.1). `p.pathMode` is dropped at `4064-4067` so the AI's own
  pathing is used.
* **Blocks** — yes. The decide step writes state 3 + next move 1; the block pose is picked by the
  copy's own engine.
* **Swings** — yes. Player-character copies need a credit (`swinggate.h:1-11`), NPC copies do
  not (`kNpc` → `kRun`, `swinggate.h:64`).

**And the copy's own swings never reach the owner.** `SWING` is only sent for `mine`
(`combat.cpp:10692`), and the header says so (`combat.cpp:11138`). Two consequences:

1. A player-character copy's AI *tries* to swing on every opening; the gate declines until a
   credit arrives — so a credit can be burnt by a `ALREADY_SWINGING` arc and the mod then counts
   it **absorbed** and does not retry (`combat.cpp:10834-10843`, `g_swAbsorbedByItsOwn`). The
   owner's blow is gone.
2. An **NPC copy** in a window swings freely, and each connecting blow is applied on *our* game
   in branch A (`combat.cpp:1136-1225`) and a HIT is sent to a game that never made that swing.
   Damage is not double-counted (the attacker's own hit was suppressed), but the *rate* and
   *timing* of damage is the copy's AI's, not the owner's simulation — the owner's screen shows a
   different fight and a different health bar.

The mod measures the "swinging on its own" leak directly: `g_ncSwingsWhileAuthOff`
(`combat.cpp:8022`) counts copy swing starts while the owner last said OFF (`10659`), and
`g_ncWindowSwings` (`8021`) counts them inside a window.

---

## 5. Race conditions: message arrival vs AI passes vs the main thread

1. **The gate is a flag, and the wait for an in-flight pass is 20 ms.**
   `kNcQuiesceMs = 20` (`combat.cpp:8053`); used at `11355` (close), `11326`
   (`CloseAllNativeWindows`), `11836` (retarget). `WaitForNoAiPassOn` returns 2 on timeout
   (`ai_spike.cpp:1103-1109`) and the callers **count it and then clear anyway**
   (`combat.cpp:11356` → `11374` `ClearAttackOrder`, `11397` `finishAction`). One AI pass longer
   than 20 ms and the clears (`dropAllOrders`, `dropGoals`, `finishAction`) race the worker that
   is executing the same object. The code names this class of failure itself: F408, "a delay
   cannot close a race it does not synchronise" (`combat.cpp:11999-12003`).
2. **`enterCombat` is called on the main thread with no gate and no wait.** `combat.cpp:11513`
   runs on every ON edge *before* the window block, including the retarget case where the AI is
   already free-running (`w->nativeOn` true, `11825`). The retarget path at `11833-11842` does
   gate and wait for the *order write*, but not for this.
3. **`ApplyRemoteHit` calls the engine's melee hit from the main thread**
   (`combat.cpp:1622`) "while the worker may be running" — the file says so at
   `13435-13438`, and it is why the ragdoll knock was moved to
   `threadSafeRagdollUpdates` (`13430-13438`, `combat.cpp:1671-1672`) instead of being called
   inline. The hit itself is still inline. Every hit carries skin/animation/medical writes the
   worker can also be touching.
4. **The hit ring drops.** 64 slots (`combat.cpp:353`); `g_hitsDropped` when the writer catches
   the reader (`1209-1215`). A dropped hit is both a missing visual and a missing health
   correction.
5. **Fight-choice holds stall the copy on the worker.** `kHoldMs = 600` (`fightchoice.h:75`):
   with no fresh choice, the decide step is not run and nothing is written, up to 0.6 s per
   wait. `fightchoice.h:31-33` states the cost: *"a longer hold leaves the copy standing in its
   fight stance (no guard: state 4 runs neither swing nor block)"*. `kTrafficMs = 5000`
   (`fightchoice.h:77`) means a copy can wait up to 5 s before concluding the owner is not
   sending and running its own decide step.
6. **The block-pick hold stalls the block window on the worker.** `kHoldMaxMs = 300`
   (`blockpick.h:36`), `kFreshMs = 3000`, `kLateMs = 1000` (`34-35`). A pick that arrives after
   its hold produced a `missKept` stamp is stored already-used and never given to the next pick
   (`blockpick.h:160-173`).
7. **Message ordering vs the drive.** `InQueueDrain` runs before `ReplicateTick`
   (`command_channel.cpp:612-619`), so a COMBATMODE ON applied this frame is followed by a drive
   pass in the same frame — and `SetPuppetNativeWindow` already zeroed the movement
   (`replicate.cpp:7427` `SafeStopMovement`), so the AI starts from a standing body.
8. **The window can be closed by the drive while the AI is mid-swing.** `CloseNativeWindowSteps`
   gates, waits 20 ms, leaves combat and calls `finishAction` (`combat.cpp:11387-11399`), which
   deletes whatever `Task` is current (`11396-11398`). A swing that began microseconds earlier is
   cut mid-animation on one screen only.

---

## 6. Why a fight can end with bodies far from where the other player sees them

1. **The close is a teleport, and it is conditional.** `FinishNativeClose`:
   ```
   combat.cpp:11214   const float driftNow = PuppetWindowDriftNow(uid);
   combat.cpp:11215   const bool snapNeeded = !(driftNow >= 0.0f && driftNow < kNcSnapOnlyAbove);
   combat.cpp:11216   const int snap = !charResolved ? 7 : (snapNeeded ? SnapPuppetToAuthority(...) : 8);
   ```
   with `kNcSnapOnlyAbove = 2.0f` (`combat.cpp:8043`). Under 2 units it deliberately does
   nothing (`11212-11213`: *"a 2-unit snap is itself the hop the visible metric cannot see"*).
   That is defensible for a 1-unit gap; it is not a reconciliation for a fight.
2. **The snap declines in exactly the states a fight ends in.** `SnapPuppetToAuthority` returns
   `5` (ragdoll), `6` (prone not driven), `7` (unresolved), `4` (no movement), `3` (no
   animation) (`replicate.cpp:7990-7996`) — and each is counted (`g_ncSnapDeclined`,
   `combat.cpp:11218`, `g_ncSnapReason[9]`, `8042`). A fight that ends in a knockout therefore
   ends with **no placement at all**.
3. **The drift close keeps everything but the movement.** Combat mode stays on and the action is
   not ended (`windowbound.h:29-31`, `combat.cpp:11363-11387`), while orders and goals are wiped
   (`11374`). The copy is then re-gated, standing in a combat stance, with no goals, and the
   ordinary drive resumes — from wherever the AI left it, walking back at locomotion speed.
4. **The distance bound only fires on a fresh sample.** `PuppetFreshAuthorityPos` requires
   `ageSec < kSnapMaxSampleAgeSec` (`3.0 s`, `replicate.cpp:345,7953`). The documented run
   T1425: copies *"stayed 5,000-6,700 units from their owners until the game quit"*
   (`windowbound.h:5-6`) — the bound did not fire because no fresh sample arrived. `dist` is
   still measured and queued only under that freshness test (`replicate.cpp:4059`).
5. **The AI's target need not be near the owner.** The window opens on the owner's target, but
   the copy's AI keeps its own `+0x290` (`§1.3`); it can walk to a different enemy while the
   owner fights elsewhere. `nativeMaxDrift` (`replicate.cpp:4057`) records how far, and it is
   printed at close (`combat.cpp:11246`).
6. **The last blow may never land.** A dropped HIT (`§5.4`), an unplayable hit
   (`combat.cpp:1536-1583`), or a `kMeleeKeep`-vs-`kMeleeIgnore` classification mismatch
   (`meleewire.h:119-141`) leaves one game with a corpse and the other with a standing enemy.
   The prone snap (`> 5.0` units, `replicate.cpp:1607`) then drives the body that is still
   standing over to the corpse's spot, which is the visible "enemy teleports onto the body"
   artefact.
7. **Knock-down timing differs by design.** The owner's `HIT` carries `knock`, but the fall is
   applied at the K2 safe point (`combat.cpp:1676-1680` → `KnockPush`, drained at
   `threadSafeRagdollUpdates`), i.e. at least a frame later than the wound, while the deciding
   game's own fall happened inside its hit. Two bodies lying down at different moments, then a
   rest-position move from the physics thread (`ragdollrest.h:1-12`).

---

## 7. Ranked root causes

**1. The reconcile pull runs every frame inside the native window, against the owner's streamed
position.** `replicate.cpp:4133-4226` is inside `if (p.nativeWindow)` (brace-verified;
`4054-4229`), contradicting the comments at `4044-4046` and `windowbound.h:3-4`. Up to
`kReconcileMaxRateBoost = 60.0f` u/s and `kReconcileMaxStepAbs = 0.80f` per frame toward
`p.tx/p.tz`, while the released AI walks to its own target. **This is the direct mechanism for
rubberbanding**, and it also moves the copy out of swing range on the game that decides the blow.
Highest confidence, highest user-visible impact, and the code disagrees with its own design note.

**2. The native window hands the entire fight to the copy's AI and only syncs one field.**
`combat.cpp:11857` releases the gate; FIGHT_CHOICE writes only `+0x1F4` (`fightchoice.h:166`) and
only for player-character copies (`combat.cpp:6761`); the target `+0x290` is never written
(`fightchoice.h:42-43`). Two games therefore run two different fights — different targets,
different approach, different block/circle decisions, different swing timing — and for NPC copies
there is **no** decision sync at all. This is the root of "combat desync" as a whole.

**3. Damage exists only on the victim's game, produced by a replayed swing that is gated,
retried and can expire.** `TrySwing` has eleven refusals (`combat.cpp:9481-9527`); an intent
lives `kSwingIntentTicks = 45` frames or until `kLifeMs = 5000` / `SWING_END`
(`combat.cpp:7877,10785-10788`, `swinggate.h:44`); the hit on the attacker's copy is suppressed
and sends nothing (`combat.cpp:1262-1264`). Blocked, staggered, mid-action or out-of-range
replays lose the owner's blow, and the block/dodge roll uses the replaying site's state
(`combat.cpp:1386-1394`, `blockpick.h:4-9`).

**4. The window's close is a conditional teleport, not a reconciliation, and it declines in the
states fights end in.** Snap only above `kNcSnapOnlyAbove = 2.0f` (`combat.cpp:8043,11215`);
`SnapPuppetToAuthority` returns 5/6/7 for ragdoll, prone and unresolved (`replicate.cpp:7990-7996`);
the drift close leaves combat mode and the action running (`windowbound.h:29-31`), so the copy
stands in a fight stance while the drive walks it back. Bodies end a fight hundreds or thousands
of units apart, and the 250-unit bound (`kLostDist`, `replicate.cpp:296`) only fires on a fresh
sample (`kSnapMaxSampleAgeSec = 3.0`, `345`).

**5. Timing and thread seams around the fight.** Main-thread `orig_hitByMelee`
(`combat.cpp:1622`) against a live AI worker (`13435-13438`); a 20 ms quiesce that is counted and
ignored on timeout (`kNcQuiesceMs`, `combat.cpp:8053`, `11355-11374`); `enterCombat` on every ON
edge without a gate (`11513`); a 64-slot hit ring that drops (`353,1209-1215`); `kHoldMs = 600`
of "choose nothing" and `kHoldMaxMs = 300` of held block window on the worker
(`fightchoice.h:75`, `blockpick.h:36`). Each turns a correct decision into a late or lost one.

---

## 8. Caveats on this analysis

* Line numbers are from the tree as it stands; several regions are heavily patched and carry
  comments that assert more than the code does. The two I could disprove are named above
  (§3.1 comment/code, and the `windowbound.h` "moved by that game's own AI, not by the drive").
* Root cause 1 is a code fact (brace-verified) but I did not run the mod; the *magnitude* of the
  pull depends on `err` and on how fast the AI walks, both of which the log fields `rcSteps`,
  `rcMaxStep`, `rcReqMax`, `rcSaturated` would settle per window (`combat.cpp:11247-11268`).
* Root cause 2's "different target" claim follows from `+0x290` never being written; the
  engine's own target arbitration (`0x664AF0`) is not hooked, so it cannot be observed from the
  mod's counters — `targetKept` (`fightchoice.h:172`) is the closest available proxy.
* The hit/damage conclusions assume the engine calls `hitByMeleeAttack` only from the attacker's
  own animation, as the mod's comments state (`combat.cpp:1229-1231`); I did not disassemble the
  binary to re-verify that call site.
