# inventory-049: Shift+Right-Click must be a request, and a stuck ask must not starve a box

Branch `inventory-049`, on top of `inventory-048`. No protocol change: no new message, field or trailer. `combat.cpp` is untouched.
This game still only sends requests. It never publishes another player's box record.

| commit | concern |
|---|---|
| `feaf9d0` | code and tests: the quick transfer's gate and put-back (defect A), the ask's wall clock (defect B) |
| `b3db484` | this file |
| fourth pass (code) | the clock's two blockers, the take side of defect A, one line budget per severity |
| fourth pass (docs) | this file updated |

## Defect A: what the engine's quick transfer does

What the code and the decomp notes in `items.cpp` / `rcgive.h` say about the seam:

- **Right-click is `InventoryGUI::RClickAutoTrade` 0x713150. Shift+Right-Click is the engine's shift loop 0x713D60**, which calls
  0x713150 again, once per unit, while it answers OK. The right release 0x713E50 reaches it too. Every call goes through
  `detour_rclickTrade` *before* the engine moves anything. That is the seam: one place, before the move, on the main thread.
- One call moves one unit:
  - **On a stack of two or more, the source count is lowered with a raw write that rings nothing.** The unit is a `copyItem`
    copy, which lands as a new object (op 0) or is added onto a matching stack (op 2).
  - The last unit leaves through `removeItem` (op 1).

  So the source side is invisible to the drain. Only the call's own record (`ItRcGiveRow`, T-1079) knows which character and
  cell the units came from.
- The drain turns a row into a job (`ItRcGiveDrainPass` → `ItRcGiveJobBuild` → `ItRcGiveRun`). The job either undoes the units
  and asks the other game exactly as a drag does (`ItCrossTransfer`, the give / take request: the "right-click give … the other
  game is asked, as for a drag" line), or takes its back road (`ItRcMoveBack`).

## What was wrong

- **A click the row could not record still went ahead.** That covers a window that does not read as a character or box (a
  pack, a stand-in), an item that does not read, no row left, or a box and a character this game does not run.
- On a box another game writes, such a click's box change reached the drain's lone-change arm. There it was "not sent … the
  writer's copy is asked for", which is the 527.883 line.
- The units the raw write took off our character were then gone: the steel bars. A take's unit stayed on our character next to
  the writer's copy (duplicated), or was dropped (deleted).
- A row that was recorded but did not become a job (`ItRcGiveJobBuild` returned 0) was dropped silently. Its lowered source count
  was then **published** (`ItRcDropRow` → `ItRcFlushSource`), which made the loss official.
- **Not established:** which of these hit the user's five bars. The excerpt has no `right-click give` line, so the click never
  became a request. The new lines below say which reason it was.

## What changed (defect A)

1. **The gate at the seam** (`rcgive::ClickGate`, called in `detour_rclickTrade`). `ItRcGiveBegin` now reads both windows apart and
   asks `ItRcBoxHeldNow` (→ `ItBoxVerdict == kBoxHeld`, the same verdict the drain uses: owner rung, then area rule) of either
   window's box.
   - On such a box, a click goes ahead **only when it is recorded** (one side ours, item read, row free, main thread). Anything
     else is refused with the engine's own refusal result (`kRcRefusedResult`), so the engine moves nothing.
   - Boxes this game or nobody writes keep exactly the two old refusals (off main with a click of this road, no row left).
   - This is the "cannot form a request → never let it stand" rule at the earliest point: the change is never made.
2. **A recorded row becomes the drag's request** through the existing road (`ItRcGiveRun` → `ItCrossTransfer`). No new wire.
   `rcgive::QuickRequestOf` states the request shape per destination object:
   - give / take;
   - op 3 (units off a stack that stays) or op 1 (the whole object);
   - the units;
   - a take merged onto our own stack asks only its gained units.

   A piece the request road cannot take is put back by the existing back road (`ItRcMoveBack`). That covers a pack half, a count
   that does not add up, or another record in the destination: `rcgive::Decide` → `kBack`.
3. **A recorded row that is not a job** (`ItRcQuickNotJob`, `rcgive::DroppedRowBack`). `ItRcGiveJobBuild` now returns its reason
   (`kJbNotApplies`, `kJbNoChange`, `kJbTurnTaken`, `kJbSourceCap`) and counts every change it saw in the destination inside the
   row's window.
   - A **give with nothing seen in the box** and our stack still in its cell: the units are raised back onto our stack
     (`ItRcRaisePod`) *before* the drop publishes the stack's count. Nothing is lost.
   - Our stack gone: said as lost (ERROR).
   - Anything else is said, with its reason.
4. **An escape detector.** A box change inside a held row's window that still reaches the owner lone-change arm is an ERROR line
   (`ItQxRowFor`). Any road the click record misses will show itself in the next test.

## Defect B: the stuck ask

- **Cause.** `HdAskTick`'s give-up (inventory-047, `coophold::AskRowTimer`) fires only on an unbroken silence: every answer resets
  `silent`. A writer answering `notWriter` / `busy` re-asked forever. A granted HOLD with no LAND had no timer at all.
  `HdBoxPending` → `ItBoxOwnRequestOpen` kept the box `request-open`, so `BoxLiveChoice` never let the writer's gen 168 in.
  (`g_pend` give / take rows are not the cause: `ItPendExpire` lapses them at 10 s.)
- **Fix.**
  - Every P105 row records `openedAt` at its first send (`HdAskOpenedNote`). Re-asks keep the same id and do not restart it.
  - `coophold::AskRowStuck` ends a row open `kAskOpenCapMs` = **45 s**, answered or not, through the same give-up path:
    - its HOLD / LAND partner ends too;
    - a cursor item is put back;
    - an Arrange LAND is answered as given up;
    - the box is re-asked.
  - **Two exceptions** (fourth pass: the second one is new):
    - a granted HOLD whose item is still on this player's cursor. The player is still carrying it.
    - a granted HOLD whose LAND row is open (`landOpen`, the same test `AskRowTimer` reads). The drop has happened and that LAND
      has its own clock. Before, holding an item 45 s and then dropping it ended the HOLD on the next tick, and the 0 s old LAND
      with it, so a valid drop was aborted.
  - **The age is wrap-safe** (fourth pass, `coophold::AskOpenMs`). `HdTick` reads `now` once, then `HdQueueTick` can open a row
    whose `openedAt` is later than `now`. A plain `now - openedAt` was then about 4.29e9 ms, and the row died the tick it was
    born. The age is now a signed difference, negative counts as 0, and an `opened` flag replaces the `openedAt == 0 → 1` clamp.
  - The box key is noted (`g_askStuckKeys`). Its next record goes in with **no after-request wait**
    (`coopbrec::BoxLiveStuckRelease` in `BoxLiveApplyOne`), because that ask will never be served. A new ask on the box clears
    the note.
  - Worst case for a frozen box: about 45 s, plus one drain.

## Coverage map: every way a box changes on a game that is not its writer

"Request-able and wired" means the change goes to the writer as a request. "Cannot be requested, therefore reverted locally" means
this game's copy does not keep it. Some cases are **neither, fully**, and are marked so. Usually the box copy is replaced by the
writer's record (`ItDropReask` → P109 re-read), but the character half is not put back item by item.

| change | status | enforced by |
|---|---|---|
| drag, character ↔ box (pickup, drop) | request-able and wired | the drain's pointer pairing (`s_pair`) → `ItCrossTransfer`; the held drop `g_heldPend` / `HdMergedAt` (a drop merged onto a stack) |
| drag inside the box (another cell) | request-able and wired | P105 HOLD + LAND: `HdSendHold` / `HdSendLand`, `HdOneTickOk`; in a batch `ItArrangeDefer` / `ItArrangeSendFlush` |
| **shift-add / right-click give** into the box | **recorded and carried; follow-up calls pass through; unrecordable first attempt refused; a click whose other window cannot be read refused** (fifth / sixth pass) | `detour_rclickTrade` + `rcgive::ClickGate` + `rcgive::ClickAct` (a follow-up call for an open row, `ItRcRowOpenFor`, or both windows read and not this road → passes untouched; an unrecordable first attempt → refused, never made; sixth pass: the other window unreadable, e.g. a backpack, shape `kQsUnreadSide` → refused, never passed; all of this on the main thread only, see the sixth pass) → `ItRcGiveEnd` row → `ItRcGiveRun` → `ItCrossTransfer`; not a job → `ItRcQuickNotJob` (put back onto our stack) |
| **shift-take / right-click take** out of the box | **recorded and carried; follow-up calls pass through; unrecordable first attempt refused; an unreadable other window refused** (fifth / sixth pass; the gate as for a give). Fourth pass: the box's removal rides the take's own request; a take that is not a request is undone; one residual (source cap), below | same gate and row → `ItCrossTransfer` take (the T-164 take request, `T-1260 take … from uid 0`), `ItRcMergedTakeUndo` for a take merged onto our stack. The box's removal at the owner lone arm → `ItBoxTakeFor` + `rcgive::TakeRemovalRides`: it rides that take (open in `g_pend`, or yes and awaiting the writer's change in `g_showAwait`). It is not booked `boxOwnerUnpaired`, not put in the Arrange batch, and the box is re-read after the answer. A row on that box whose first change is another row's turn runs at its next free change (`ItRcGiveJobBuild`). A take row that is still not a job → `rcgive::DroppedTakeBack`: no change on our character → this copy of the box is re-read from its writer (`kDbReask`); its units on our character → ERROR `kDbStands` |
| **shift-click between a worn pack and his box** (seventh pass) | **recorded and carried** when the pack is on a character this game runs: pack → his box is a give, his box → pack is a take, the clicked cell kept as section and cell (`backpack_content 5,7`). A pack with no character to name is **refused, with its case named** | `ItRcSide` → `ItRcPackSide`: the pack item's own location (read as `ItAddresseeFrom`'s pack arm reads it), its parent found by the bag road's `ItBagResolveEntry` (no second walk). The side is the wearer (`kKindChar`, `bagPath.has 1`), the form a ring pack entry takes at the drain, so `ItRcSameSide` / `ItHalfResolve` / `ItCrossTransfer`'s `localBag` carry it. `rcgive::PackPieceCounts`: a change inside the row's own pack counts as a piece (a take into the pack is paired, not the back road). Refused cases (`rcgive::PackSideOf`): unparented (ground / copy before placement), inside another pack, inside a box, no parent found, off the main thread |
| **his box while our quick transfer is in flight** (seventh pass) | **held** (`held=request-open`) from the click until the answer, then the after-request wait; a box with nothing in flight applies as before | `g_qxOpen` (`ItQxOpenNew` at `ItRcGiveEnd`, `ItQxNoteSends` after each `ItCrossTransfer` in `ItRcGiveRun`, ended by `ItRcGiveDrainPass` / `ItQxOpenSettle` when no request was made) → `ItQxOpenOn` → `ItBoxOwnRequestOpen` (live apply, `coopbrec::BoxLiveChoice` `kBlvHoldRequest`) and `ItBoxHasPendingMoves` (the parity open answer). `rcgive::QuickRowHolds`: recorded ≤ 3 s, sent while a `g_pend` id is open, ≤ 15 s. `BoxAskOpened` at the click takes the after-request generation. **Eighth pass:** an answered row is not freed; it waits for the writer's record (`kQoAwait`, `held=after-request`), see below |
| **the cell a quick give lands in on his box** (eighth pass) | **shown at the cell the request names, or not shown at all**; never a cell this game picked on its own | `ItQxShowInBox` (from `ItShowStart`, after the undo and the escrow), `rcgive::QuickCellRule`; removed on a refusal / lapse by `ItQxShowInBoxEnd` (from `ItShowSettle`). Table of shapes in the eighth-pass section |
| split inside the box (units to another cell) | request-able and wired | the one-tick split pass (op 3 + clone op 0) → HOLD (units) + LAND, `HdOneTickOk` |
| split dragged out (part of a stack onto the cursor) | request-able and wired | `HdSplitPickup` → HOLD for the units; its drop → LAND or `ItCrossTransfer` |
| stack merge inside the box | request-able and wired | Arrange batch: `coopinv::ArrangeSends` merged LAND (`ItArrangeSendFlush`); a dragged merge: `HdMergedAt` |
| Arrange (the engine's sort) | request-able and wired, up to 24 moves | `ItArrangeSendFlush` (`coophold::BatchRoomOk`). **Over the cap / busy table:** `BATCH NOT SENT`; one-tick moves go one by one, lone changes stay on this copy, journalled ≤30 s, then the writer's record replaces them (box reverted by re-read, not per item) |
| AI / worker haul, character → box (a hauler's dump) | request-able and wired | the net: `ItRcNetPass` / `ItRcNetSplit` (one give per object) → `ItCrossTransfer` |
| AI take-one, box → character | request-able and wired | `cooptake1::Route` → `kT1Transfer` (`ItCrossTransfer`) or `kT1Consume` (`ItTakeOneConsume`, asks the writer to consume) |
| AI / worker change the net cannot pair (a production worker's add into a refinery, a split nothing ties) | **cannot be requested; NOT reverted per item** | owner lone arm: dropped (`boxOwnerUnpaired`, `ItBoxTraceDrop`), box re-read `ItDropReask(kDropReaskOwnerLone)`. The writer's record replaces this copy (with defect B fixed, it now actually goes in). The worker's own side is not put back |
| loot (a research copy taken from a box) | cannot be requested by design; local only, never published | `ItLootDrainEntry` / `ItLootWatchDrainEntry` (loot2c: absorbed, never a cross-transfer). Looting another player's box with the mouse is the drag / right-click rows above |
| craft / machine output appearing in the box | **cannot be requested; NOT reverted per item** | lone change, owner or area arm (`boxOwnerUnpaired` / `boxUnpaired`), box re-read `ItDropReask`; the writer's own production fills its record |
| auto-sort | no separate engine path found | the only sort reaching a box is Arrange (above). The shop stand-in's `autoArrange` inside `updateInventory` runs under `ShopTraderInventory::Updating` on a stand-in, not a box |
| a put into a box whose world copy holds items this game cannot make | refused (never made) | `BoxPutRefusedGui` / `BoxPutRefusedObj` (before the engine), `s_putNo` in the drain |

### What is not covered, plainly

1. **A take row that is not a job: one residual.** Fourth pass: the cases are now these.
   - Another row's turn: the row runs at its next free change, so it becomes a job.
   - No change on our character: this copy of the box is undone by re-reading it from its writer.
   - **The source cap** (the box rang more than `kRcEntCap` = 64 changes of the clicked object inside one click's window): the
     units stand on our character with no request. This is said as an ERROR (`… a DUPLICATE is possible`, `takeStands`), not
     undone. Taking units back off our character with no job would mean a new back road with no live piece list. That is not
     safe to write blind, without a compiler.
   - A unit that landed on our character **outside** the click's ring window is not seen by the row at all. Our character
     publishes it as ours.
2. **Lone changes with no click behind them** (worker / machine output, a split no pass ties). Only the box copy is fixed, by
   the writer's record. Nothing on our side is put back item by item.
3. **The click gate refuses more than before.** Every unrecordable click on a box another game writes is refused, for example
   a right-click between the owner's box and a character this game does not run, or a pack window against that box. The
   player hears the engine's "no trade" refusal. On an area-held, non-player box this also applies (same verdict).
4. **Why the user's original click was not recorded is still not known.** The new lines will name it.
5. **Nothing in the plugin was built.** No Windows toolchain here. See Tests.
6. **Not reproduced here: the exact cactus sequence.** Nothing in the code shows how a granted take leaves the writer's copy
   holding the item. The taker's lone arm only re-reads the box. The one concrete fault found is the one fixed: the lone arm did
   not count a take request as open, so the removal was booked "no request open" and put into the Arrange batch, whose sends go to
   the writer. The fourth-pass lines below say which road the next test's removal takes.

## Fourth pass: what took which road

| item | implemented |
|---|---|
| BLOCKER 1, the clock kills a granted HOLD and its newborn LAND | `AskRowStuck(kind, granted, onCursor, landOpen, openMs, cap)` keeps a granted HOLD whose LAND is open. `HdAskTick` passes its `landOpen`. The cursor exception is unchanged. |
| BLOCKER 2, unsigned underflow | `coophold::AskOpenMs(opened, openedAt, now)` is a signed age, with a negative age read as 0. `HdAsk::opened` replaces the clamp. |
| BLOCKER 3, the take side | **Both roads, per case.** A take that has a request (the T-164 take, unanswered or yes-awaiting): **the box's removal rides that request** (`TakeRemovalRides`). A take that has no request: the click is refused at the gate if it cannot be recorded. If it was recorded but is not a job, **it is undone locally**: the box copy is re-read from its writer, or it is said as standing (source cap only, above). `DroppedRowBack` no longer returns `kDbNone` for every take. |
| MAJOR 4, one budget for two severities | `ItQxSay()` now covers the routine lines only (`recorded`, `RIDES`). `ItQxErrSay(kind)` gives each ERROR kind its own budget (each refusal reason, not a job, put back, lost, escaped, takeReask, takeStands), with the first 20 lines then every 100th (`rcgive::SayNth`). |

## Fifth pass: the gate refuses only what is its business

**What the in-game test showed** (the second install, the 049 DLL checked by hash, the other player present, 18 minutes). The
safety half held: no dupes, no lost items, zero `boxOwnerUnpaired`, zero lone-change drops. But **nothing moved**. Every click logged
one `quick transfer recorded` and then one or more `quick transfer REFUSED`. Some had `armed=0` (`the clicked item could not be read`,
1 ms after the recorded call). Some had `src=0`, `shape=0` (`neither or both windows are this game's own characters`). Every refusal sets
`ret[0] = kRcRefusedResult`, and the engine reads that as "the trade failed". So the refused follow-up call aborted the click the
first call had just recorded.

**The rule now** (`rcgive::ClickAct(gate, heldBox, shape, armed, rowOpen)`, run after `ClickGate`). Only a FIRST attempt by this game
to move something into or out of a box another game writes, when that attempt cannot be recorded, is refused. Every other call
passes through untouched: the original `RClickAutoTrade` runs, `ret` is upstream's, and `kRcRefusedResult` is never set.

| call | answer |
|---|---|
| shape neither a give nor a take of this game's (`src=0` / `dst=0`, both ours, neither ours) | **pass** (`pass: notThisRoad`), whatever else the gate said. **Sixth pass: superseded for `src=0` / `dst=0`** - an unreadable window is `kQsUnreadSide` and is refused on his box (below); only both-read, both-ours / neither-ours passes |
| `armed=0`, a row already open for this click (`ItRcRowOpenFor`: the same box key, shape, source and destination windows; the item is not in the key, and a row whose source object is gone counts) | **pass** (`pass: row already open`): the engine's follow-up call. This includes no row left. **Not off the main thread** (sixth pass correction): `heldBox` and the row lookup are main-thread only, so off the main thread `heldBox` is 0 and the old rule applies - a give or take is refused (`kQgOffMain`, a follow-up call included), anything else goes |
| `armed=0`, no row for this click, his box, a give or a take | **refused**, as before (the unrecordable first attempt) |
| `armed=1` that cannot be recorded (no row left, its row full, e.g. the 33rd unit of a Shift+Right-Click) | **refused**, as before. A read item names something the call would move, so it is a first attempt even with a row open |
| a box this game or nobody writes | unchanged: the two old refusals (off the main thread, no row left) |

The row lookup runs only on the main thread (`g_rcRow` is main-thread data, and `heldBox` is only ever set there). A pass is
counted `itemQuick passed[notThisRoad,rowOpen]`. Its Info line is said at most once a minute, with the branch that ran. The
`REFUSED` ERROR line (rate-limited per kind) is now said only for a refused call. `refusedNotThisRoad` is no longer counted.

**Residuals.**
- A follow-up call is recognised by its row. If the drain had already taken the row between the two calls (they are about 1 ms
  apart in the log), the follow-up has no row and is refused as before. The next log's `passed` / `refused` counts show whether this
  happens.
- A pass runs the engine's own call unrecorded. For a not-this-road call nothing of it is this game's. For a follow-up call the item
  it names is already gone from its cell.

## Sixth pass: an unreadable window is not "not this road", and it is never silent

`ItRcSide` returns 0 when a window has no inventory, its owner is neither a character nor a building, or its addressee is neither a
character nor a box - a backpack's window is one. Before, the click's shape stayed `kQsNotThisRoad`, and on his box `ClickAct` passed
it untouched and unrecorded: a right-click between a backpack and his box was defect A again.

| call | answer |
|---|---|
| a window unreadable (`srcRead=0` or `dstRead=0`, shape `kQsUnreadSide` = 3), his box in the other window (`heldBox=1`), **no row open** for this click | **refused** (`kQgUnreadSide`, counted `refused[unreadSide]`, on the `REFUSED` ERROR line) |
| a window unreadable, his box in the other window, **the item is gone (`armed=0`) and a row is already open for this click** (`rowOpen=1`) | **passes** (`kQaPassRowOpen`). That call is the engine's follow-up for a click recorded a millisecond earlier and the row carries it; refusing it cancels a transfer already on its way - the fifth pass's "nothing moved" bug. An `armed=1` call is a first attempt and is still refused |

`ItRcRowOpenFor` matches a row when a side could not be read: the unreadable side has no entry to compare, so the box key alone is used. Without that, `rowOpen` would always be 0 for `kQsUnreadSide` and the pass above would be dead code in the plugin - the reviewer caught exactly that in the first cut of this rule.
| a window unreadable, no box another game writes | **goes**, as before (upstream keeps what it did) |
| both windows read, not this game's (both ours / neither ours) | **pass** (`pass: notThisRoad`), as in the fifth pass |
| off the main thread | `heldBox` is never set there, so the old rule: a give or take refused (`kQgOffMain`), anything else goes. No call off the main thread is passed as a follow-up |

- **The box-unknown line.** A refusal with `heldBox=0` while a window could not be read says
  `[ITEMS] quick transfer refused, box unknown: windows unreadable (srcRead=… dstRead=… shape=… armed=… gate='…') - the engine moved nothing`
  (ErrorLog, its own 60 s timer, counted `unknownBox`). With today's gate no call reaches it: with `heldBox=0` an unreadable
  window is never a give or take, so neither old refusal applies. It is a guard, so that a future refusal of that kind is never silent.
- Each pass kind (`notThisRoad`, `rowOpen`) has its own 60 s timer.
- A net row (`ItRcNetRow`) sets `heldBox = 0`, a released row (`ItRcGiveDrainPass`, `ItRcGiveRowsDrop`) clears it, and
  `ItRcGiveJobBuild`'s next-free-turn arm runs only for `r.net == 0`.
- `ItRcQuickNotJob` says `change(s) seen on our character` for a take (its `dstSeen` counts our character), `… in the box` for a give.
- `rcgive::ClickShape` compares normalized booleans.
- The `kQgNotThisRoad` arm of the `REFUSED` counter is unreachable (`ClickAct` passes it). It stays, marked so.

**Residual, and the one to watch.** The fifth-pass test saw `src=0` calls on his box right after a `recorded` line. If those were
the engine's follow-up calls of a recorded give, and not a backpack, they are now refused, and the refusal aborts the recorded click
(the fifth pass's "nothing moved"). The proving lines below say how to tell.

## Seventh pass: a worn pack is a window this game can own; a box does not flicker under our own request

**A. The pack.** The sixth pass refused every click between a worn pack and his box (`shape=3`, "e.g. a backpack"). The cause was
`ItRcSide`'s first gate, which dropped `kOwnBackpack`. A pack's window now goes to `ItRcPackSide`:

- it reads the pack item's own section and cell (POD, guarded, as `ItAddresseeFrom` reads them);
- it asks `ItBagResolveEntry` for the parent: the same pointer compare, memo and nested-pack tagging the drain uses;
- the side becomes the wearer, with `bagPath` naming the pack. That is the form a pack move's ring entry takes after the drain
  resolves it, so the row compares with the ring and resolves through the path everywhere downstream. Nothing new on the wire:
  our pack half stays local (`ItPending::localBag`), and the request names his box's cell.

`ItRcGiveJobBuild` used to leave every destination change inside a pack uncounted, which sent a take into a pack down the back
road. Now a change inside the row's own pack (same parent cell) counts (`rcgive::PackPieceCounts`). Any other pack change is
still uncounted, as before.

| pack | answer |
|---|---|
| worn by (or carried on) a character this game runs, his box in the other window | give (pack → box) or take (box → pack), recorded and asked of the writer |
| worn by a character this game does not run | both read, not ours: `pass: notThisRoad`, as for that character's own window |
| on the ground, or filled on a copy before placement (no `isInInventory` / section / cell) | refused, `pack: … a pack in no inventory (on the ground, or filled on a copy before it was placed)` |
| inside another pack / inside a box / no loaded character or box holds it / off the main thread | refused, each named |

`ItBagResolveEntry`'s own `bag noParent` ERROR is silenced for the click (`g_bagResolveQuiet`): its count still goes up, and the
`REFUSED` line names the case instead, on its existing budget. The walk's success counters (`bag parentChar`) now include clicks.
`BoxPutRefusedGui` passes no `packWhy` and never walks.

**B. The hold.** `g_pend` rows already held the box (`ItBoxOwnRequestOpen`). Nothing held it between the click and the drain's
send, and a take's box side rings nothing there (a raw write), so `ItBoxHasPendingMoves` could not see it. Each click row on his
box now opens an entry (`g_qxOpen`):

- **recorded** → **sent**: the `g_pend` ids its job opened;
- **ended** when they are all gone (answered or lapsed), when the row is not a request, or by the clock: 3 s recorded, 15 s sent.

While an entry is open, `ItBoxOwnRequestOpen` says 1, so the live apply holds with `held=request-open`, and `ItBoxHasPendingMoves`
says 1, so the parity open answer waits. `BoxAskOpened` runs at the click, so the after-request wait starts from the click's
generation. A record kept while the entry was open still waits, after the answer, for a newer one (≤ 10 s, the existing rule).

**Residual, not closed.** A writer record written before the writer served our request, but **received only after** the answer,
has a generation above every generation we kept while the request was open, so it applies. Telling it apart would need the
answer to carry the writer's generation (a protocol change) or a contents test. If the flicker remains with the lines below
present, this is the case.

## Eighth pass: the hold ends on the record, and the cell is not invented here

**The report** (in game on `79d6573d`): box moves work, worn packs work both ways. On a box another game writes, a deposit
appears, disappears for 2-3 s and comes back, and a Shift+Right-Click comes back in a different cell, usually the second free
one. The box's owner sees every change at once.

**What the code shows the vanish is made of.** There are two parts. The brief named only the first. The second turned up while
tracing the give.

1. **The hold ended on the answer** (the brief's cause A). `QuickRowEnd` freed the row as soon as its `g_pend` request was
   answered. A record the writer wrote before serving the request could still arrive. It was above every generation kept while the
   request was open, so the after-request rule let it in, and the box lost the change on screen.
2. **This game did not show the give at all during the flight.** Not in the brief. For a give into a box another game writes,
   `ItCrossTransfer` undoes the engine's placement at the drain. `ItShowStart` (`kShowGive`) then moves the units into escrow,
   which is in no inventory. From the drain until the writer's record was applied, the box showed nothing of the give. Fixing 1
   alone would not have closed the gap.

**Why the cell moved.** Every give already names a cell: `ItemRequestMsg::ownerX/ownerY` is the cell this game's engine used.
The writer's `ItOwnerGive` → `ItPlace` puts a new object in exactly that cell when it is free on its own copy, and moves it only
when the cell is taken. Two ways the cell was taken there:

- **Our previous deposit.** It sat in escrow here, so its cell looked free to our engine on the next click. The writer already
  had it in that cell, so the new item went to the next free one. That is the "second free slot" pattern.
- **Our copy was behind the writer.** For example, gen 70 held `after-request` while this game showed gen 69.

### A. The third state: answered, waiting for the record (`kQoAwait`)

| state | holds how | ends |
|---|---|---|
| recorded (`kQoRecorded`) | `held=request-open` | sent, or not a request, or 3 s |
| sent (`kQoSent`) | `held=request-open` | answered: every request refused → **ended**; any yes, or a lapse → **awaiting**. 15 s cap |
| **awaiting** (`kQoAwait`, new) | **`held=after-request`**: the live apply (`BoxLiveApplyOne`) and the parity open answer (`ItParityApply`, deferred) take no record that does not show the change | a record **shows** the change (`kQoShown`) → it goes in; **grace** 4 s after the answer (`kQoGrace`, ERROR line); the **15 s cap** since the click (`kQoCapped`) |

- **The test** (`rcgive::QuickRecordShows`): `expect = base + delta`.
  - `delta` is +units for a give and -units for a take.
  - `base` is the units of the row's item in the newest kept record (`coop::BoxKeptSidUnits`) when the row's first request went
    out. The changes of the other open rows on the same box and item are added to it, so two quick clicks in a row each wait for
    their own units.
  - A give is shown once the record holds at least `expect`. A take is shown once it holds at most `max(expect, 0)`.
  - With no kept record to compare against (`baseHave` 0), the first record goes in, which is the old rule.
- **Who reports the answer.** `ItShowSettle` (every answer and lapse passes through it) tells the row its answers through
  `ItQxOpenAnswerNote`, as yes, refused or lapsed. A row whose requests were all refused ends at the answer, so a refusal never
  waits out the grace (`rcgive::QuickAnsweredNext`).
- **The grace (4 s)** stays under the request table's 10 s lapse. It covers a writer that says yes but whose record never reaches
  the units, for example because its own player moved the same item meanwhile. The 3 s / 15 s caps are unchanged and stay absolute.
- `QuickRowHolds(kQoAwait, …)` is 0. An awaiting row is not "request open", so `ItBoxHasPendingMoves` (loot, snapshots, the
  parity push) is not held by it. Only the two record applies read it, through `ItQxAwaitHolds`.

### B. The cell rule: shown at the cell the request names, or not shown

After the undo and the escrow, `ItShowStart` calls `ItQxShowInBox` for a quick give (`g_qxCellH`, set by `ItRcGiveRun` around its
`ItCrossTransfer`). That function puts **a copy of the escrowed item into his box at exactly the request's cell**. The copy goes in
behind the applying guard, so nothing rings and nothing is published. It is placed only by the engine's fit test and is never
moved elsewhere. The writer places its own object in that cell, so the record that replaces the box changes nothing on screen.
A shown copy also takes that cell here, so the next click cannot pick it again, which closes the second-free-slot case.

| shape (quick transfer on a box another game writes) | cell | shown here during the flight |
|---|---|---|
| give, a **new object** in the box (op 3 off a stack that stays, or op 1 the whole stack), our copy shows the writer's newest record | the cell our engine used, named in the request; the writer places it there | **yes, in exactly that cell** (`kQcShown`) |
| give of units **onto a stack already in the box** (the engine's merge; also `kPrMergedGive`) | the stack's cell, named; the writer builds a new stack in a cell of its own choosing (`ItOwnerGive` never merges at the build) | **no** (`kQcRise`): it appears when the record brings it |
| give of a **backpack** (`bagSent`), or into a pack inside the box | named | **no** (`kQcPack`) |
| give while **our copy is behind** the writer's newest kept record (`BoxShowsNewestRecord` 0) | named, but chosen on an older layout | **no** (`kQcBehind`) |
| give whose copy could not be made or placed in exactly that cell | named | **no** (`kQcNotMade`) |
| give that does not show at once at all (`ShowWanted` 0: priced, recreated, keepToday) | named | no, as before |
| **take** out of his box (into our character or our worn pack) | the cell it is taken from (its source), named | lifted out of that cell at once (the existing show road); our side is ours |

No shape shows an item in a cell this game picked by itself. On a **yes** the copy is left in place
(`ItQxShowInBoxEnd keep`, `cellKept`) and the writer's record replaces the box. On a **refusal or a lapse** the copy comes out
again, but only if it is still the object in its cell with the same item (`cellRemoved`). Our units then go back from escrow
exactly as before.

**Residuals.**

- **The engine's own placement.** It is still visible from the click to the drain (one tick). For a shape marked "no" above, the
  item then disappears until the writer's record. That gap is the request round trip plus the writer's next record.
- **A concurrent change by the writer's player.** If they take the named cell in the same instant, the writer moves our item and
  the record shows it in the other cell. Also, a record whose units of the item do not reach `expect` for that reason holds until
  the grace (ERROR `awaitGrace`).
- **A copy left in the box after a yes is only a display.** It is replaced by the record. If the player drags it out before the
  record lands, that is an ordinary take request of an item the writer holds by then.
- **Not compiled:** the whole `items.cpp` side (`ItQxShowInBox`, `ItQxShowInBoxEnd`, `ItQxBoxCopyPod`, `ItQxAwaitHolds`,
  `ItQxAwaitEnd`, `ItQxOpenAnswerNote`, the `ItQxOpenOn` / `ItQxOpenSent` changes, `BoxKeptSidUnits`, `BoxShowsNewestRecord`, the
  live apply and parity hooks, `itemQuick8`). It was reviewed by hand only. There is no forward declaration inside the anonymous
  namespace: every new function precedes its callers, and the two `coop` helpers are declared in `items.h`, as `BoxAskOpened` is.

## Tests

- **New:** `t_inv049_quick_transfer` and `t_inv049_stuck_ask` in `suite_part3.cpp`, registered in `suite.h` / `test_main.cpp`.
  - `t_inv049_quick_transfer` covers the shape, the request (the 527.883 shape: a new object of 1 plus four +1 rises → one
    piece of 5, paired, op 3), the gate (held / not held, each refusal, the 33rd unit), and put-back (`DroppedRowBack`, the
    pack half, a short count, another record → `kBack`).
  - `t_inv049_stuck_ask` covers the clock rule, a busy-answered LAND that the silent give-up never ends but the clock does at
    45 s, and Iron Refinery IV's gen 151 / 168 through `BoxLiveChoice` with and without the release.
- **Run here:** the bodies of `t_inv046_handback_merge`, `t_inv047_host_edits`, `t_inv048_arrange`, `t_inv048_arrange_send` and the
  two new tests were extracted with their helpers. They were compiled with `g++ -std=c++11` against the real `rcgive.h`,
  `holdwire.h`, `boxrec.h`, `invnet.h` and `boxowner.h`, and run: **0 failures**. (`rcgive.h` already uses `std::to_string`, so
  the harness is C++11; VS2010 has it.) The full suite needs `io.h` and was not built.
- **Three mutations** each made a new test fail:
  - the clock exempting every granted HOLD;
  - the gate letting an unread click go;
  - the put-back raising a gone stack.
- **Fourth pass, run here.** `suite_part3.cpp` was compiled whole with `g++ -std=c++11` and a shim for the MSVC names
  (`_snprintf`, `_Interlocked*`, `_findfirst`). The six tests ran: `t_inv046_handback_merge`, `t_inv047_host_edits`,
  `t_inv048_arrange`, `t_inv048_arrange_send`, `t_inv049_quick_transfer` and `t_inv049_stuck_ask`. Result: **0 failures**.
  - New cases in `t_inv049_stuck_ask`: granted + LAND open + 45 s (and 450 s) → kept; granted + no LAND + off the cursor + 45 s →
    ended; `landOpen` keeps neither an ungranted HOLD nor a LAND; `openedAt` one tick ahead of `now` → 0 s, not stuck;
    `openedAt == 0` is a real reading; the GetTickCount wrap.
  - New cases in `t_inv049_quick_transfer`: a take with a live request → its removal (op 1, a fall, a split) rides it; no take of
    that item → a lone change; an add / rise never rides; a take with no request form → refused at the gate; a take row not a job
    → `kDbReask` / `kDbStands`, never `kDbNone`; the line budget (a refusal after 25 routine lines is said).
  - **Four mutations** each failed a new test: dropping the `landOpen` exception; the unsigned age; `DroppedRowBack` returning
    `kDbNone` for a take; the removal never riding.
- **Fifth pass, run here.** `suite_part3.cpp` was compiled whole with `g++ -std=c++11` and the MSVC shim (`io.h`, `_snprintf_s`,
  `_finite`, `_Interlocked*`), linked with `cfgtext.cpp`, `clockmath.cpp`, `storemeta.cpp` and `writerladder.cpp`, and the
  inventory tests were run: `t_inv2b_direct_writes`, `t_inv2a_net_diff`, `t_inv046_handback_merge`, `t_inv047_host_edits`,
  `t_inv048_arrange`, `t_inv048_arrange_send`, `t_inv049_quick_transfer`, `t_inv049_stuck_ask` and `t_inv4_owner_writer`.
  Result: **0 failures**.
  - New block `3b` in `t_inv049_quick_transfer` (`ClickAct`):
    - shape not ours → pass, on or off the main thread, never refused;
    - `armed=0` with an open row → pass (give and take);
    - `armed=0`, no row, their box → refused;
    - off main / no row left on a follow-up call → pass, but on a first attempt → refused;
    - a read item whose row is full → refused;
    - a box this game writes → the old two refusals;
    - the pass names (`pass: notThisRoad`, `pass: row already open`).
  - **Three mutations** each failed it: a not-this-road call refused; a row-open pass for a read item; a follow-up off the main
    thread refused.
- **Sixth pass, run here.** `t_inv049_quick_transfer` and `t_inv049_stuck_ask` extracted with `rcgive.h`, `holdwire.h` and
  `boxrec.h`, compiled with `g++ -std=gnu++11`, run: **0 failures**. The whole-suite shim build of the fifth pass was not repeated.
  New cases in block `3b`:
  - `ClickShapeRead`: either window unread → `kQsUnreadSide`; both read → `ClickShape` as before;
  - `ClickShape` normalizes its booleans;
  - an unreadable window and his box → `kQgUnreadSide`, refused (with an open row and with a read item too);
  - an unreadable window and no box another game writes → goes, on and off the main thread;
  - both read, not ours → `pass: notThisRoad`;
  - `QuickRequestOf(kQsUnreadSide, …)` → no request.
- **Not compiled (sixth pass):** the `items.cpp` side (`ItRcGiveBegin`'s shape, the box-unknown line, the per-kind timers, the
  `heldBox` clears, the take wording, the two new report counters). It was reviewed by hand only.
- **Not compiled (fifth pass):** the `items.cpp` side (`ItRcRowOpenFor`, the detour's pass branch and its Info line, the two new
  report counters). It was reviewed by hand only.
- **Not compiled (fourth pass):** the `items.cpp` side (`HdAskTick`, `ItRcQuickNotJob`'s take arm, `ItRcGiveJobBuild`'s next
  free turn, `ItBoxTakeFor` and the lone arm, `ItQxErrSay`). It was reviewed by hand only. CI's VS2010 build is the first compile.
- **Not compiled:** the `items.cpp` changes (the detour gate, `ItRcQuickNotJob`, `ItQxRowFor`, the `HdAskTick` clock,
  `BoxLiveApplyOne`'s release). They were reviewed by hand only. CI's VS2010 build is the first compile.

- **Seventh pass, run here.** `suite_part3.cpp` compiled whole with `g++ -std=gnu++11` and the MSVC shim, linked with `cfgtext`,
  `clockmath`, `storemeta` and `writerladder`. Eight tests ran: `t_inv046_handback_merge`, `t_inv047_host_edits`,
  `t_inv048_arrange`, `t_inv048_arrange_send`, `t_inv049_quick_transfer`, `t_inv049_stuck_ask`, `t_inv2a_net_diff` and the new
  `t_inv049_pack_and_hold`. Result: **0 failures**.
  - `t_inv049_pack_and_hold` covers every `PackSideOf` case and its name.
  - Both pack directions through `ClickShapeRead` / `ClickGate` / `ClickAct`, plus a pack's follow-up call, a pack with no parent
    (refused on his box, goes elsewhere) and their pack (not this road).
  - `PackPieceCounts`: a take into our pack is paired; another pack's change is not counted.
  - `QuickRowHolds` / `QuickRowEnd` through `BoxLiveChoice`: recorded and sent hold `request-open`, the answer releases it into
    `after-request`, the newer record applies, and nothing open applies.
- **Not compiled (seventh pass):** the `items.cpp` side (`ItRcPackSide`, `ItRcSide`'s `packWhy`, the refusal and recorded
  words, `g_qxOpen` and its hooks in `ItRcGiveEnd` / `ItRcGiveDrainPass` / `ItRcGiveRun` / `ItBoxOwnRequestOpen` /
  `ItBoxHasPendingMoves` / `BoxLiveApplyOne`, the `itemQuick7` token). It was reviewed by hand only; CI's VS2010 build is the
  first compile.

- **Eighth pass, run here.** `suite_part3.cpp` compiled whole with `g++ -std=gnu++11` and the MSVC shim, linked with `cfgtext`,
  `clockmath`, `storemeta` and `writerladder`. Eight tests ran: `t_inv046_handback_merge`, `t_inv047_host_edits`,
  `t_inv048_arrange`, `t_inv048_arrange_send`, `t_inv049_quick_transfer`, `t_inv049_stuck_ask`, `t_inv049_pack_and_hold` and
  `t_inv2a_net_diff`. Result: **0 failures**.
  - New block 5 in `t_inv049_pack_and_hold`:
    - answered + record unchanged → still holds;
    - answered + record shows the change → releases;
    - answered + grace gone → releases;
    - every request refused → ends at the answer;
    - a take's test, clamped at 0;
    - no base → the first record goes in;
    - the 15 s cap is absolute, and the grace is under 10 s;
    - the reaper's test;
    - the log's gen 71 (still 5 units) held `after-request` where the after-request rule alone let it in, and gen 72 (10 units)
      applied.
  - New block 6: every `QuickCellRule` case and its name.
  - **Four mutations** each failed a new test: the record always "shows"; the grace never ends; the answer frees the row as
    before; a rise is shown.
- **Not compiled (eighth pass):** the `items.cpp` side, listed in the eighth-pass section. CI's VS2010 build is the first compile.

## Lines that prove it on the next in-game test (`shared_wastelands_log.txt`)

**Shift+Right-Click add** (host, steel bars into slot 1's chest, slot 1 present):

```
[ITEMS] quick transfer recorded: a give of '579-gamedata.base' from uid <U> into box '1459-…' (another game writes it), source cell main <x>,<y> - the drain asks its writer as for a drag …
[ITEMS] right-click give: '579-gamedata.base' x5 from uid <U> into box '1459-…' (source cell …) (off a stack that stays), 1 object(s) in the destination - paired by record and units; the other game is asked, as for a drag (rcGive give)
```

Then slot 1 grants it, and the box record comes back holding the bars. What we must **not** see is
`a lone change with no request open on that box`. If the click could not be recorded, we see instead (ERROR, with the reason and
the bracketed reads) the following, and nothing moved:

```
[ITEMS] quick transfer REFUSED on box '1459-…' (another game writes it): <reason> [windows read src=… dst=… shape=… armed=… rowFree=…] - the engine moved nothing …
```

A row that did not become a job: `[ITEMS] quick transfer give of '…' xN (C call(s)) into box '…' is NOT a request: <reason> … PUT BACK onto uid <U>'s stack …`.
Anything that still slips through: `[ITEMS] quick transfer ESCAPED its row: …`.

**Shift+Right-Click take** (cactus out of the chest): the `quick transfer recorded: a take of '96014-rebirth.mod' out of box '1459-…'`
line, then `right-click take: … the other game is asked, as for a drag (rcGive take)` and `settle take … outcome=yes`. If the box's
removal reaches the lone arm, it must now read:

```
[ITEMS] quick transfer take's box change RIDES take request <id>: box '1459-…' op=1 main <x>,<y> qty=… '96014-rebirth.mod' - the writer removes it by answering that take; not booked a lone change, not put in the Arrange batch, the box re-read after the answer (itemQuick takeRides=…)
```

with the same `<id>` as the `T-1260 take <id>` line, and **no** `a lone change with no request open on that box` for it. A take
row that did not become a job reads `… is NOT a request: … this copy of the box is UNDONE: re-read from its writer …` (takeReask),
or, only at the source cap, `… a DUPLICATE is possible …` (takeStands).

**The clock, a drop after a long hold** (pick an item out of his box, hold it 45 s or more, drop it in the box):

```
[ITEMS] P105 hold <id> open <N> s, past the clock's cap - KEPT: granted and its LAND row is open (the drop is in flight; that LAND has its own clock)
```

then the LAND's answer. There must be **no** `P105 hold <id> ENDED BY THE CLOCK` for that hold.

**The refinery** (`1532831-rebirth.mod@29,37@-133194,249488,1776`):

```
[ITEMS] P105 hold|land <id> ENDED BY THE CLOCK: box '1532831-…' - open 45 s (cap 45 s) after N re-ask(s); the writer kept answering without closing it (notWriter / busy) - this copy of the box is re-read from the writer and its record goes in (askStuck rows=…)
[BOX] live apply key=1532831-… gen=168 items=2: RELEASED - the request that held this box (request-open) was ended by the clock after 45 s, so the writer's record goes in now …
```

followed by the box's ordinary apply / load trace with 2 ore. The `held=request-open` line must not repeat past about 45 s.

**Fifth pass, a right-click / Shift+Right-Click on his box:** the item moves. The log reads `quick transfer recorded: …`,
then at most once a minute:

```
[ITEMS] quick transfer on box '1875-…' (another game writes it) pass: row already open - the gate said 'the clicked item could not be read …', the call runs untouched [windows read src=1 dst=1 shape=2 armed=0 rowFree=0 rowOpen=1] (itemQuick passed[notThisRoad,rowOpen]=0,N; at most one such line a minute)
```

A `quick transfer REFUSED` right after a `recorded` line for the same click must not appear. If it does with `rowOpen` absent, see
the drain residual in the fifth-pass section.

**Sixth pass, a right-click between a backpack and his box:** nothing moves, and the log says so (ERROR, rate-limited per kind):

```
[ITEMS] quick transfer REFUSED on box '1875-…' (another game writes it): the other window could not be read (no inventory, or neither a character nor a box - e.g. a backpack): whether the click is this game's is unknown [windows read src=0 dst=1 shape=3 armed=0 rowFree=0] - the engine moved nothing …
```

No `pass: notThisRoad` line with `src=0` or `dst=0` may appear any more. **The regression to look for:** this `REFUSED … shape=3`
line about 1 ms after a `recorded` line for a click between our character and his box (not a backpack), with that click's item
not reaching his box. That means the engine's follow-up call reads the source window as unreadable, and the gate now aborts it.

**Seventh pass, pack → his box** (Shift+Right-Click out of our character's worn pack):

```
[ITEMS] quick transfer recorded: a give of '<sid>' from uid <U> (in the pack at <section> <x>,<y> on it) into box '1459-…' (another game writes it), source cell backpack_content 5,7 - the drain asks its writer … (itemQuick recorded=… pack[side]=…)
[ITEMS] quick transfer in flight on box '1459-…' (a give of '<sid>'): the row is open - the box's live apply holds the writer's records until its answer (request-open)
[ITEMS] right-click give: … (rcGive give)
[ITEMS] quick transfer in flight on box '1459-…' (a give of '<sid>'): request <id> sent - the box's live apply holds until it is answered
```

**His box → pack:** the same lines, with `a take of '<sid>' out of box '1459-…' (another game writes it) into uid <U> (in the pack at … on it)` and `rcGive take`.
Neither direction may print `shape=3` any more for a pack on our character.

**A pack with no parent:** `[ITEMS] quick transfer REFUSED on box '…': the other window could not be read … [pack: src=a pack in no inventory (on the ground, or filled on a copy before it was placed) dst=- (itemQuick pack[side,refused]=…,…)] [windows read src=0 …]`.

**The hold** (the non-writer's log, during the flight):

```
[BOX] live apply key=1459-… gen=42 items=4 held=request-open by our quick transfer (sent, waiting for its answer; itemQuick hold[held]=…) (this game's box is gen=…)
[ITEMS] quick transfer in flight on box '1459-…' (…): ended - its request(s) are no longer open (answered, or lapsed by the request table) after <N> ms - the writer's next record goes in …
[BOX] live apply key=1459-… gen=<newer> … held=none applied …
```

In the flight window there must be **no** `held=none applied` for that box. `held=after-request` between the two is expected.
`ENDED BY THE CLOCK` (ERROR, `hold[capped]`) means a row was never drained or never answered.

**REPORT tokens:**

- `itemQuick[recorded,refusedNotThisRoad,refusedUnread,refusedFull,refusedOffMain,rowsNotJob,putBack,lost,escaped,takeRides,takeReask,takeStands,passedNotThisRoad,passedRowOpen,refusedUnreadSide,unknownBox]`:
  we want `recorded` > 0, `lost` = `escaped` = `takeStands` = 0, and `takeRides` > 0 after a take whose removal rang separately.
  Fifth pass: `refusedNotThisRoad` = 0, and `passedRowOpen` > 0 after a click whose follow-up call came. Sixth pass:
  `refusedUnreadSide` > 0 only after a backpack / unreadable-window click on his box, and `unknownBox` = 0.
- Seventh pass: `itemQuick7[packSide,packRefused,holdHeld,holdAnswered,holdCapped,holdFull]`. We want `packSide` > 0 after a pack click, `holdHeld` > 0 during a flight, and `holdCapped` = `holdFull` = 0.
- `askStuck[rows,boxes]`.
- `boxLiveHeld[request,…]` should stop climbing.

**Eighth pass, a Shift+Right-Click deposit into his box** (the non-writer's log). The give is shown at once, and the hold runs past
the answer until the record lands:

```
[ITEMS] quick transfer give <id> of '580-gamedata.base' x5 into box '1459-…' main <x>,<y>: shown in the box at the cell the request names (the writer places it there) (itemQuick8 cellShown=… cellNotShown=…)
[BOX] live apply key=1459-… gen=<g> items=5 held=request-open by our quick transfer (sent, waiting for its answer; …)
[ITEMS] quick transfer in flight on box '1459-…' (a give of '580-gamedata.base'): answered after <N> ms (yes 1, refused 0) - the box's live apply now holds every record that does not show the change yet (held=after-request: at least 10 of '580-gamedata.base'; grace 4000 ms) …
[BOX] live apply key=1459-… gen=71 items=5 held=after-request by our quick transfer (answered; this record does not show its change yet - it waits for one that does, at most 4000 ms after the answer; itemQuick8 awaitHeld=…) …
[ITEMS] quick transfer in flight on box '1459-…' (…): ended - the writer's record shows the change <M> ms after the answer (… ms after the click) - it goes in (itemQuick8 awaitShown=…) …
[BOX] live apply key=1459-… gen=72 items=6 held=none same (boxLiveSame=…)      <- or "held=none applied", with the item in the same cell
```

- **Proof of A:** `held=after-request … by our quick transfer` continues **after** the `answered after` line, and **no**
  `held=none applied` for that box comes between the answer and the `record shows the change` line.
- **Proof of B:** the item is in the box from the click to the end, in the cell named on the `quick transfer give … main <x>,<y>`
  line. `held=none same` at the record is the cleanest proof: the writer's contents already matched ours, so nothing was laid.
  `held=none applied` with the item in that cell is also right.
- A `not shown: …` line names the case (rise, pack, behind, not made). For those the item appears only with the record, in the
  writer's cell.
- If the writer refuses: `… was not taken by its writer: the copy shown at … is taken out again` and
  `its request(s) were refused … nothing to wait for`.
- If `no record of the writer showed the change within 4000 ms` (ERROR, `awaitGrace`) appears, the writer said yes but its record
  never reached the units. That is the residual to look at.

**REPORT token (eighth pass):** `itemQuick8[awaitHeld,awaitShown,awaitGrace,awaitRefused,cellShown,cellNotShown,cellRemoved,cellKept]`.
We want `awaitShown` and `cellShown` > 0 after deposits, and `awaitGrace` = 0. `cellRemoved` > 0 only after a refused or lapsed
give.

## Deferred: where a shift+right-click's remainder lands (player decision)

A shift+right-click of N units arrives as more than one move, all planned against the box's layout at
the instant of the click: the units that fill an existing partial stack, and the remainder in a cell that
was free *before* that fill merged. So on the writer's screen a new stack lands and then merges into the
existing one, and the remainder sits one slot later than the first free cell after the merge.

A plain right-click never shows this: each unit is its own click, planned against a layout that has
already caught up.

The merge itself is correct and the remainder lands in a valid free cell. Fixing the cell would mean
deferring the remainder's request until the merge is answered and the layout re-read, then overriding
the cell the engine chose - the most invasive change in this work, against a row model built on one
shift-click being one row. Deferred by the player's decision, not forgotten. The log line that shows a
click in this state is `not shown: this game's copy is behind the writer's newest record (the cell was
chosen on an older layout)`.
