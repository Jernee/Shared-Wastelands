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

**REPORT tokens:**

- `itemQuick[recorded,refusedNotThisRoad,refusedUnread,refusedFull,refusedOffMain,rowsNotJob,putBack,lost,escaped,takeRides,takeReask,takeStands,passedNotThisRoad,passedRowOpen,refusedUnreadSide,unknownBox]`:
  we want `recorded` > 0, `lost` = `escaped` = `takeStands` = 0, and `takeRides` > 0 after a take whose removal rang separately.
  Fifth pass: `refusedNotThisRoad` = 0, and `passedRowOpen` > 0 after a click whose follow-up call came. Sixth pass:
  `refusedUnreadSide` > 0 only after a backpack / unreadable-window click on his box, and `unknownBox` = 0.
- `askStuck[rows,boxes]`.
- `boxLiveHeld[request,…]` should stop climbing.
