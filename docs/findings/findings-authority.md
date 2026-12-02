# Authority, ownership, spawn/unload and handoff in Shared-Wastelands

Scope: `src/coop-plugin/{zones,spawn,handoff,replicate,net/session}.cpp`, `src/common/{liveowner,ownerroute,ownedmirror,stalecopy,twinsleep,sameidpair,squadwriter}.h`, `src/coop-store/store_main.cpp`.
Everything below was read in code. Anything not directly read is marked **(inferred)**.

---

## 0. The ownership primitives (what "authority" actually is)

- `g_owner` is a `std::map<uid, playerKey>` — the per-session belief about who owns a uid; absent = UNOWNED, deliberately distinct from "owned by host" (`net/session.cpp:252-257`).
- `g_localOwned` is a `std::set<uid>` of uids **this process created or adopted**, never cleared (`net/session.cpp:259-274`). `IsUidMine()` answers from this set only — a remote peer can never claim a uid we authored (`:1447-1456`). `IsUidMineAnyThread()` answers from a 32768-slot lock-free mirror written beside the set (`:1462-1465`, `common/ownedmirror.h:65,183-186`).
- Every person carries a **generation**: `g_mineGen` (lives with `g_localOwned`) and `g_copyGen` (lives with `g_owner`, cleared with it) (`net/session.cpp:275-281`). Higher gen wins everywhere (`liveowner.h:139-143`). A SPAWN carries **no** gen — a copy's gen is stamped by OWNER_MOVED / ROSTER (`net/session.cpp:279`).
- Transfer functions: `ReleaseLocalOwner` moves gen to the copy table, erases from `g_localOwned`, writes `g_owner[uid]=newOwner`, and sends OWNER_MOVED (`:1357-1372`); `TakeLocalOwner` does the inverse, announces the take, clears `CharLastArea` and Medical copy words (`:1373-1389`); `SetLocalOwner` is the creation/adoption form (`:1391-1408`).
- Inbound writes are gated by `RemoteMayWrite`: authorship wins over any remote claim; otherwise the sender must match `g_owner` (`:316-323`).

**Answer to "who runs AI/physics":** AI decisions run on the game where `IsUidMine(uid)`; every other game holds a *puppet*: a real character body whose `AI::periodicUpdate` is skipped by a per-AI gate slot (`ai_spike.cpp:414-431`, gate installed by `SuppressCharacter`, `:876-926`) and whose body is pushed by the mod (`replicate.cpp:3972+`). **Physics is simulated on both games** — the puppet is a real body in the receiving engine's Havok/scene world; the drive reconciles position/floor. So "authority" = who *decides*; it is never "who *simulates physics*".

For world NPCs the owner is not chosen by a player: each game's engine makes its own body, and the game the **world server area map names the area's holder** adopts it (`worldsync.cpp:1830` `SetLocalOwner`, gated by `AnnounceAreaMine`, `:518-530`, over `coopor::AnnounceArea` of `held/mine`, `:507-514`). For NPC *squads* the unit is the squad, not the person: "ONE GAME RUNS EACH NPC SQUAD, and it is the game that runs the squad's leader" (`common/squadwriter.h:1-8`), because Kenshi sleeps/wakes a squad whole by `ActivePlatoon+0xB4` (the squad position); `XferTakeMember` uses the squad position when the leader is present (`squadwriter.h:43-48`).

---

## 1. Where the code actually decides sector ownership (MSG_ZONES/MSG_SECTORMAP are dead)

The premise in the brief is out of date: **the session-link `MSG_ZONES` / `MSG_SECTORMAP` arm no longer exists.** `SessionMsgIsNotebookOnly` drops both on the session link and counts `nbOnlyDropped` (`net/session.cpp:1323-1329`); zones.cpp records the deletion of `ApplyRemoteZones` / `ApplyRemoteSectorMap` / `OwnedByOther` (`zones.cpp:1486-1495`) and the retirement of the host's first-loader owner map and both role arms (`zones.cpp:1411-1413`).

What replaced it:
1. Each game sends **AREAS** to the notebook once a second: its *kept* loaded areas + its player-sector list, with a **loading mark** during a load (`zones.cpp:1421-1455`; `StoreSendAreas`). An empty set is still sent, explicitly because of the post-teleport window (`zones.cpp:1414-1418`).
2. The notebook (`store_main.cpp`) is the only place an area's holder changes: `AreaChargeSweep` (`store_main.cpp:1240-1249,1265-1347`), rule in `coopstore::AreaSweepDecide`, "the first or only game with the area loaded, or the game it was passed to". A holder whose reports stop for `kGraceSec = 10.0` s loses the area (`store_main.cpp:446,1296`); a hand-over gives the old holder a bounded window while it writes (`:1300-1326`).
3. The notebook broadcasts **AREAMAP**; each game applies it in `ApplyRelayAreaMap` (`zones.cpp:2660+`) and answers `HeldByOtherTS` / `MineHeldTS` / `OtherLoadedTS` from it with a **5 s freshness cap** (`zones.cpp:1636,1661,1668`; "no fresh map" = `-1`). `AreaViewTS` composes held/mine/otherLoaded/loadedHere/ring1 in ONE lock (`zones.cpp:2195-2215`).
4. SPAWNs are routed **AREA** by the position they carry; UNLOAD/DESPAWN are routed **WORLD** with the character's last area key and the list of expected receivers (`net/session.cpp:5893-5931`; `:2124-2140`). All of this rides the notebook (`kRouteWorld/kRouteSlot/kRouteArea/kRouteWorldExcept`, `common/liveenvelope.h:43`); the session link is only the fallback to the session peer.

Consequence worth stating plainly: **sector ownership and character ownership are two different clocks.** An area can be "held" by a game whose engine has already unloaded it (up to 10 s grace + 5 s map staleness), and a character can be "owned" by a game whose engine has put its body away.

---

## 2. What happens on each event

### 2.1 Sector unload / reload (and the 10–12 s teleport window)

The announce pass (`worldsync.cpp:1155+`) decides per announced character with `cooplive::AnnounceDecide` (`common/liverelay.h:331-337`): if announced and **not loaded here** → `kAnnUnload`; if not announced and another game has it loaded → `kAnnSpawn` (`:332-337`; hold-for-handover variant `:346-353`).

- Withdrawal: `net::SendUnload(uid, 1)` — `why = kWdWhyAnnounce`, i.e. **the owner still runs the person and only withdraws the receiver's copy** (`worldsync.cpp:1252`; `liveowner.h:335-345`). Re-announce: `SendSpawn` + `g_announced[uid]=1` (`worldsync.cpp:1253-1259`).
- The pass uses the **live engine predicate** `IsPositionLoadedHere` on both legs (E15 fix; `worldsync.cpp:1199-1215` comment; `zones.cpp:1502-1510` → `ZoneManager::isZoneLoadedT`), not the 1 s cached set, because the cached set "lagged a teleport by ~19 s in T219" and produced 26 SPAWN/UNLOAD pairs per uid.

The window itself is documented at the exact mechanism level: after a teleport the engine's zone-loaded flag **and everything downstream of it stay down ~10–12 s** while the town populates (`zones.cpp:593`, repeated at `:628` and `:680`; measured T224: teleport at 186.582 s, own probe `held=0 mine=0 loadedHere=0` at 188.088 s, first `loadedHere=1` at 195.146 s, `mine=1 loadedHere=1` only at 198.140 s — `zones.cpp:2458-2463`).

So the unload/reload sequence for the teleporting game is:
1. t+0: teleport; engine unloads the old area and (later) loads the new one; `IsPositionLoadedHere(old)=0`.
2. Next announce pass (1 Hz, or on the new area map, `worldsync.cpp:1279-1285`): `kAnnUnload` for every announced character in the old area — the other games **destroy their copies**.
3. Meanwhile the teleporting game's own engine has put those squads away (asleep) as its zone unloaded. **Nobody simulates them.**
4. t+10–12 s: the new area's flag comes up; the world server names this game holder (1 s sweep; 5 s map); the sweep re-adopts/re-announces; copies are re-created at their **current** positions (`worldsync.cpp:1253-1259`, `spawn.cpp:1781-1860`).

### 2.2 Player teleport (the ownership side)

The teleport also changes *who holds what*: the old areas drop out of the AREAS report (kept-list rule, `zones.cpp:1428-1450`) and the new ones appear. Until the notebook's 1 s sweep + 1 s map + 5 s freshness line up, other games can still read `HeldByOther` for an area the teleporting game no longer has, and will refuse to run their own NPCs there (`AnnounceAreaMine` → `kAreaOtherHeld`, `worldsync.cpp:518-526`). Their NPCs in that area are put away by their own engine during the same interval. That is a second "neither game" window that has nothing to do with the teleporter's own characters.

### 2.3 Squad handoff

Trigger is **sticky ownership plus the engine's keep rule**: a squad is offered only when `EngineKeepsHere(lx,lz) == 0` (the engine's own `+0xB1/+0xB0` flags for the area and side neighbours, edge strip `kEngineEdgeStrip = 160`, margin `kKeepMarginUnits = 250`, `liveowner.h:958-975`), read live at the squad position (`handoff.cpp:3015-3027`).

- Receiver order: `ReceiversFor` → `AreaReceiverOrder` over ONE locked read of the world server's area map: other **IN_WORLD** games with the area loaded, whose engine would keep the squad there, holder first, then lower slot (`handoff.cpp:1422-1451`; `liveowner.h:1075-1102`). `-1` = hold (no fresh map / no slot).
- No receiver: the squad stays; the engine puts it away and the **RELEASE** road decides (`handoff.cpp:3031-3045`).
- Forced XFER: members built from the mirror, **whole-or-none** (`WorldXferGo`, `liveowner.h:599-678`), sent to `rcv[0]` with `kWholeBitWorld` (`handoff.cpp:3079-3094`).
- Receiver (`ApplyRemoteXfer`): it takes **only uids it already has a live copy of** (`handoff.cpp:3341-3359`); `XferTakeMember` refuses when its engine would not keep the squad/member at that spot (`:3358-3368`); whole-or-none judge (`:3373-3385`). Take = `TakeMemberFromPeer` → `TakeLocalOwner` → `UnpuppetForOwnership` (drops the drive row, un-suppresses, re-fills goals) (`:1465-1492`; `replicate.cpp:5783-5791`). ACK names exactly the taken uids (`:3394`).
- Giver on ACK: members **not** named stay ours ("F447 … releasing an untaken uid left a character that nobody simulated", `handoff.cpp:3434-3446`); taken members: `ReleaseLocalOwner` then `PuppetIfBody` — our body becomes the new owner's puppet, or, with no body (put away), nothing is puppeted (`:3455-3466`, `:1627-1634`).
- Refused/abandoned XFER: 1 s resends, **kMaxResends = 10** → ABANDONED, members stay here, then go to a RELEASE (`handoff.cpp:54-57, 2743-2757`).
- RELEASE (after the engine put the squad away): per-member `AdoptDecide` — **no copy here ⇒ `kDrop`**, and a dropped member's copy is destroyed if it exists (`handoff.cpp:2589-2640`; `liveowner.h:473-483`). With no candidate left the member settles **asleep here** and its UNLOAD goes (`liveowner.h:592-598`, handoff `RelAsleep`).

### 2.4 Reconnect

- Down edge: `g_owner` rows of the peer are captured into `g_departedPending` before the slot is forgotten (`net/session.cpp:1288-1300`; `:332-336`). The cleanup runs as a queued action (never inside the engine's resetGame).
- `PLAYER_GONE`/peer-gone removes exactly that player's rows/copies (`:6957-6988`), with an **NPC take-over** pass: each of the departed player's NPCs that this game holds a copy of is either taken here or kept for the area's taker, with a bounded number of looks and a pass-over to the next receiver (`:6876-6951`). Not taken → the copy is despawned/withdrawn (`:6932-6942`).
- Up edge: re-announce every adopted row (`WorldSyncReannounceAll`, `worldsync.cpp:1266`; `g_reannounceAt=0` at `:1286,1298`), **kAdoptPerTick = 6** rows per tick (`worldsync.cpp:70,1329`). Re-announce is also gated on the fraction wire slot (`WireLacksSlot`) and withheld vs. spawn per `kReannWithhold` (`:1359-1379`).
- The returning game then audits its own people with the other games: a "return check" lists the NPCs it runs, and only a **LIVE answer at a higher gen** makes it yield (`net/session.cpp:2397-2433`); MOVE holds are replayed after the drain (`:4981+`).

### 2.5 Mid-combat ownership change

- The **taker** switches immediately on XFER/RELEASE receipt: `TakeLocalOwner`, `UnpuppetForOwnership`, and `DropOrdersOnTake` — "no order from the member's copy life survives the take", the raid's carried goal is not issued, the AI re-chooses (`handoff.cpp:1465-1492`).
- The **giver** keeps running the character until the ACK arrives (`ReleaseLocalOwner` at `handoff.cpp:3463`). XFER and ACK are separate messages, so there is an unavoidable **one-round-trip window in which both games run the same character's AI**, at two different positions.
- The roster's dual-run rule resolves a standing disagreement: `DualRunResolve` (higher gen, tie → lower slot; `liveowner.h:139-143`), loser does `ReleaseLocalOwner` + `AdoptRemotePuppet` (`net/session.cpp:2417-2433`). But it only fires on a CHECK/ANSWER: owner HASH every `kRosterSec = 5.0` s, holder CHECK at least that often, full quiet CHECK `kRosterQuietSec = 30.0` s, and at most `kRosterConflictMax = 2` re-checks before the recorded owner's word stands (`liveowner.h:71-72,108`). A mid-combat dual run therefore persists for seconds to tens of seconds.
- Combat state itself is not transferred at the take: the copy's health/limbs/stance come from the owner's periodic STATE (`medical.cpp:2146-2168`), so the taker's body keeps its own (copy-life) damage until the next STATE, and the giver's body keeps its momentum — a suppressed character "does not cancel externally-set movement" (`replicate.cpp:13-15`, F062), which is why `DropOrdersOnTake` and the explicit stop exist.

---

## 3. Every place a character is teleported / re-positioned (with thresholds)

| # | Site | Threshold / gate | Code |
|---|---|---|---|
| 1 | Puppet **stuck snap** (pushed 2 windows, went nowhere) | `kProgressWindowTicks=240` (~2 s), `kProgressMin=2.0` units, `kStalledWindows=2`; not prone, not ragdolled, not given up, catchup on | `replicate.cpp:330-335, 4811-4858` |
| 2 | Puppet **far snap** (lost) | `kLostDist = 250.0` units; at a progress-window edge; owner sample younger than `kSnapMaxSampleAgeSec = 3.0` s; target area loaded here; not carried/caged/bed; rate cap `kSnapRateMax=5` per `kSnapRateWindowSec=60`; `kCatchupMaxTries=3` ineffective placements then `catchupGaveUp`; `kSnapMaxStrikes=3` | `replicate.cpp:294-359, 4861-4958`; place call `TeleportOnOwnerFloor` (±20 floor), `:4947` |
| 3 | **Twin adoption** at session start | move only if `moved > 1.0f` units; `c->movement->teleportTo(authorityPos, -1)` | `spawn.cpp:18728-18735` |
| 4 | **Repeat SPAWN over a stale copy** | copy farther than `stalecopy::kStaleDist = 250.0` units from the SPAWN's spot: `kSpawnRebuild` (destroy + create at the SPAWN spot) if that spot is loaded, `kSpawnRetire` if not, ignore if the load test is unknown | `common/stalecopy.h:26,32-39`; `spawn.cpp:3887-3908` |
| 5 | **Far-unloaded retire** (copy's owner target in an area not loaded here) | same 250-unit far gate + fresh sample (3 s) + not attached; copy is retired, not placed | `common/stalecopy.h:97-104`; `replicate.cpp:4892-4915` |
| 6 | **Bed hand-off** put-in (rescuer's spot) | `TeleportCharacter` (engine `Character::teleport` 0x5C9BF0), then `kBedSpotTolerance` check or undo | `spawn.cpp:13147-13158` |
| 7 | **Limp copy in a bed** → owner's streamed spot | `PuppetAuthorityPos` + `TeleportCharacter` | `spawn.cpp:10862` |
| 8 | Player teleport levers (`playerteleport`, `admin move`, `teleport peer`, hire/buyer moves) | engine teleport; refuses a downed character (ragdoll snaps back) | `handoff.cpp:4709-4840`; `hire.cpp:3244`; `items.cpp:47589` |
| 9 | TEST-ONLY `platoonnudge` | re-teleports members that the engine puts back on their old spot for 15 s | `store.cpp:40712-40720, 40869` |

The stuck/far snaps are the "rubberband" mechanism the user sees: a body placed at the owner's last sample, then pushed, then stalled again (walls/paths), then placed again. The rate cap and strike/give-up counters exist because this loop was measured.

---

## 4. Windows where BOTH games simulate the same character

**B1. Save-born twins.** Both games load the same save and therefore each holds its own body of every NPC: "Every game that loaded the same save holds its own body of each of the save's people (a twin)" (`common/twinsleep.h:6-8`). Until one is adopted in place, both bodies run their own AI — the code measures this as "~40 s of independent simulation" before adoption (`spawn.cpp:18728-18730`). `AdoptExistingTwin` only succeeds if this game has a pending CONTEXT whose hand resolves to an unowned body (`spawn.cpp:18671-18678`); it refuses if the body stands in a platoon about to be yielded (`:18679-18706`), and it refuses if the uid table is full — in which case "the character stays with this engine's AI and is not driven" (`:18708-18715`). **All three failures leave two live bodies.**

**B2. Copy present but not puppeted.** `AdoptRemotePuppet` refuses (uid table full / row belongs to another uid) and returns without suppressing: "Left to this engine's AI and never driven" (`replicate.cpp:6988-7003`). `SuppressCharacter` itself can refuse (AI unreadable, or all `kMaxGated = 4096` slots used — `ai_spike.cpp:280,880-884,915`); the caller does not check the result (`replicate.cpp:7012-7013`), so the body is driven *and* deciding.

**B3. The hand-off round trip.** Taker starts AI at XFER receipt (`handoff.cpp:3386-3393`), giver releases only at ACK (`:3463`). One RTT of two AIs, two positions.

**B4. Dual run.** Both claim a uid; resolved only by a ROSTER CHECK/ANSWER at 5 s cadence with 2 conflicts and 30 s quiet checks (`liveowner.h:71-72,108`; `net/session.cpp:2417-2433`). Deferred entirely while `EngineWritesBlocked()` (`:2427`).

**B5. Suppression is not total.** The gate skips `AI::periodicUpdate` only. `AI::frameTick4` is called every frame for every AI and has **no gate**, deliberately: "the same character is having its decisions suppressed and its task field serviced every frame by two different functions" (`ai_spike.cpp:383-412`). So a puppet's task/requirements map is still written locally.

**B6. Physics.** Every copy is a real body in the receiving engine: terrain, collision, ragdoll, falling. The drive only writes a steering direction / path goal / teleport. Two physics simulations of one character always exist.

**B7. The ring-1 / loaded-here presumption.** `MayInventFromView` still grants "an unclaimed area I have loaded is mine", and next to my player (`zones.cpp:2406-2486`), for the engine's off-screen update path (`MayInventHereTS`). The creation gates were narrowed to the named holder only (`MayMakeFromView`, `:2519-2522`), and "nobody presumes" when another player is beside the area (`:2451-2456`), but a fresh-and-empty peer-sector table is counted as the both-presume residual: "for the seconds between this game's linking to the relay and the OTHER game reporting its first sector, the table is FRESH and EMPTY, so both games answer 'nobody beside me' and both may presume" (`zones.cpp:654-668`). That duplicates town crowds (the F514c defect).

## 4b. Windows where NEITHER game simulates the character

**N1. The 10–12 s post-teleport window** (2.1): owner's flag down ⇒ owner sends UNLOAD (`worldsync.cpp:1252`) ⇒ other game destroys copy; owner's engine has the zone unloaded ⇒ squads asleep. Duration = engine load (10–12 s) + announce 1 Hz + world-server 1 s + map 5 s freshness.

**N2. SPAWN into a spot this game's engine would not keep.** No copy is made, the owner record stays, the uid is booked in the lost-copy book and the owner is asked again once the spot is kept (`net/session.cpp:930-933`; `LostCopySpawnNotKept`). If the owner has put the body away meanwhile, nothing runs anywhere.

**N3. Handoff refused and the giver's engine puts the squad away.** Forced XFER to nobody (`handoff.cpp:3031-3045`) or a whole-or-none refusal (`:3064-3077`); RELEASE then drops rows with no copy (`:2639`), settles members asleep and sends their UNLOAD (`liveowner.h:592-598`). The person then exists only as a sleeping record in one game's world data.

**N4. Orphan copy.** A copy with no owner record is kept `kOrphanCopySec = 20.0` s of world-link time, then withdrawn (`liveowner.h:196-203`; `net/session.cpp:2374-2395`). During those 20 s it is a suppressed body driven to a target nobody updates.

**N5. Twin after a withdrawal.** An UNLOAD for a save-born twin is withdrawn, not destroyed (`spawn.cpp:3043-3049`), queued, and held with AI off until the shared squad timer: `kAwaitSec = 30.0`, recheck 10 s, strip gate 30 s, hard bound `kBoundSec = 70.0` (`common/twinsleep.h:60-63`). Up to 30 s of a body nobody simulates, standing where its runner is not; then it is slept outside the kept area or **taken**.

---

## 5. How an NPC is duplicated, or a copy adopted with stale state

**D1. Two bodies, two uids.** Each game's engine body for a world NPC is its own object; a uid is "ONLY A NAME" (`net/session.cpp:305-309`). When ownership moves, the new owner uses *its* body (sweep adoption, `worldsync.cpp:1830`), not the uid the old owner had. Nothing links the two objects except a world squad id/hand — which is why `sameidpair.h` exists: one live platoon per world squad id per game, and a copy built from the record or the save is put away (through the engine's unload) when the other game announces a running copy (`sameidpair.h:1-25,111-121`). The yield is judged from each side and takes the load-age order so both never put theirs away (`:127-156`).

**D2. The pair guard freezes the record.** While two platoons answer to one world id, "neither writes the record … the record keeps its last version … the record goes stale, never overwritten by the smaller copy" (`sameidpair.h:27-33`; `squadwriter.h:386-389` `BlockSquadWrite`). The next load rebuilds the squad from that **stale** record: old position, old membership. That is a legitimate "re-placed / resurrected NPC" source, and it is by design.

**D3. Context-platoon wakes rebuild another game's people.** "A wake rebuilds another game's people from the platoon's own sleeping data, as unregistered bodies the sweep would adopt beside that game's own" (`squadwriter.h:390-399`). The wake is refused unless the last sleep held a person this game runs; a context platoon whose sleep held none of this game's people is removed at that sleep (`ContextSleepDrop`, `:400-407`). Refusal needs the id; without one "the wake goes on and is counted" (`kCtxWakeNoId`).

**D4. A copy adopted with stale state.** Three concrete mechanisms:
- `AdoptExistingTwin` moves the twin **once** to the authority position (`>1.0` unit) and applies the owner's stats only if the SPAWN carried them (`spawn.cpp:1805,18731-18735`); the twin's health/limbs/kit are its own until STATE/limbs/appearance arrive.
- A SPAWN carries position, template, faction, age, 44 stat values, dead/KO flags — **not** generation, not the owner's current move/TASK, not its combat state (`net/session.cpp:5893-5931`; `liveowner.h:17-18` "SPAWN carries no gen"). A copy therefore starts with gen 0 (`g_copyGen` absent) and is re-keyed later by OWNER_MOVED/ROSTER.
- `RepeatSpawnAct` deliberately destroys and rebuilds a copy farther than 250 units from a fresh SPAWN, i.e. it throws away the copy's local state and re-creates it from the SPAWN (`spawn.cpp:3887-3908`), while a "fresh-kept" copy keeps its own position because its owner's MOVE sample is within 250 (`common/stalecopy.h:74-79`).

**D5. Last-resort take.** A twin that stays awake through the timer is **taken** (`kModeTake`, `twinsleep.h:83-90`) — this game adopts it as its own while the other game may still run it. Also `TwinLastResortTake` on a strip sleep that cannot be performed (`spawn.cpp:3104-3109`): duplication is chosen over a frozen body ("No body ends frozen", `twinsleep.h:28-31`).

**D6. UNLOAD breadth.** UNLOAD goes WORLD to every other game (`net/session.cpp:2140`), so one owner's local unload destroys the copy on *all* other games at once; a lost message is covered only by receipts (`liveowner.h:159-192`) and by the roster's NOT-LIVE withdrawal (`net/session.cpp:2453-2475`).

---

## 6. Ranked root causes

1. **Area-holder clock vs. engine clock (unload/teleport churn).** The owner withdraws copies (`kAnnUnload`) the moment its own engine says the position is not loaded, and the world server keeps/assigns holders on a 1 s sweep + 5 s map + 10 s grace (`kGraceSec`, `store_main.cpp:446`). The measured 10–12 s post-teleport dead zone (`zones.cpp:593,628,680,2458-2463`) is exactly that mismatch: copies destroyed, squads asleep, re-SPAWNed seconds later at a new position. Every teleport therefore produces a visible delete/re-create and a re-place of anything still moving. **Highest confidence, biggest user-visible desync.**
2. **Save-born twins and the one-frame re-placement at adoption.** Both games simulate their own body of every save NPC until adoption; adoption teleports the body to the authority's position in one frame (`spawn.cpp:18735`) and, on any of three refusal paths (`:18708-18715`, `replicate.cpp:6988-7003`, `ai_spike.cpp:876-926`), leaves a second body running its own AI. Twins are never destroyed by UNLOAD (`spawn.cpp:3043-3049`) and can be *taken* as a last resort (`twinsleep.h:83-90`), so the duplicate can become permanent. This is the "enemies teleporting on join" and "same enemy on both screens" story.
3. **Ownership handshake overlap + deferred dual-run resolution.** The taker starts AI on XFER receipt; the giver stops at ACK — one RTT of two simulations (`handoff.cpp:3386-3393` vs `:3463`). Standing duplicates are only resolved by ROSTER at 5 s / 30 s cadence with 2 conflicts (`liveowner.h:71-72,108`) and are deferred while engine writes are blocked (`net/session.cpp:2427`). Mid-combat this means two AIs choosing targets for the same person for up to seconds.
4. **Whole-or-none handoff against partial copies (loss, not duplication).** A squad can only be taken by a game that already holds **all** its members' copies (`handoff.cpp:3341-3359`, `raidsq::LentTakeWhole` `:3373-3385`); a single missing copy refuses the whole XFER, the giver's engine puts the squad away, and the RELEASE drops any member without a copy and settles it asleep (`:2639`, `liveowner.h:592-598`). Net effect: characters vanish from both games until their area reloads on the owner. This is the "NPC lost / standing still / not reacting" cluster.
5. **Puppet placement loop (rubberband).** Far snap at `kLostDist = 250` with a 3 s sample age, 5/60 s rate cap, 3 strikes/3 tries (`replicate.cpp:294-359`), plus the engine putting a moved member back on its seat/squad spot (`store.cpp:40712-40720,40869`) and the 160-unit edge-strip put-away (`liveowner.h:958-975`), produce repeated place→push→stall→place cycles seen as teleport/rubberband, especially for puppets whose path is blocked or whose owner is in an unloaded area (retire path, `replicate.cpp:4892-4915`).

Secondary, still evidenced:
6. Stale squad records from the pair guard (`sameidpair.h:27-33`) → NPCs restored at old positions/membership on reload.
7. Context-platoon wakes rebuilding another game's people (`squadwriter.h:390-407`).
8. Ring-1 presumption with a fresh-but-empty peer table duplicating town crowds (`zones.cpp:654-668,2406-2486`).
9. `AI::frameTick4` servicing a puppet's task field every frame with no gate (`ai_spike.cpp:383-412`).
10. The session-link ZONES/SECTORMAP path is gone (`net/session.cpp:1326-1329`); any assumption that the old fallback still covers a notebook outage is false — during a notebook outage the announce pass freezes entirely (`worldsync.cpp:1159-1168`), so nothing is withdrawn or re-announced.

---

## 7. Cross-check notes (claims in comments vs. code)

- "MSG_ZONES/MSG_SECTORMAP" in the brief: **not live** in this tree (dropped as notebook-only, `net/session.cpp:1326-1329`; retirement documented `zones.cpp:1411-1413,1486-1495`).
- "10–12 s window": confirmed by measurement notes and by the live `IsPositionLoadedHere` path (`zones.cpp:593,628,680,2458-2463`; `worldsync.cpp:1199-1215`).
- "Puppet decisions are gated": confirmed, but **only** `AI::periodicUpdate` (`ai_spike.cpp:414-431`); the code itself says the gate is not total (`:383-412`).
- "Handoff moves a squad whole": confirmed as the *intent* (`kWholeBitWorld`, `liveowner.h:599-678`), and confirmed as a hard precondition on copies (`handoff.cpp:3341-3359`) — which is why a partially-announced squad is the loss case, not the duplication case.
- Not read line-by-line, therefore **inferred**: the exact engine-side order of zone unload vs. announce; the actual frequency of each refusal counter in production (only the counters exist, no run data here); `areafresh` lease interactions with the hand-over (`store_main.cpp:1309` referenced, file not read beyond that line).
