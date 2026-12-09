# inventory-049: Shift+Right-Click must be a request, and a stuck ask must not starve a box

Branch `inventory-049`, on top of `inventory-048`. No protocol change: no new message, field or trailer. `combat.cpp` is untouched.
This game still only sends requests. It never publishes another player's box record.

| commit | concern |
|---|---|
| `feaf9d0` | code and tests: the quick transfer's gate and put-back (defect A), the ask's wall clock (defect B) |
| (this commit) | this file |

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
  - **One exception:** a granted HOLD whose item is still on this player's cursor. The player is still carrying it.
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
| **shift-add / right-click give** into the box | **request-able and wired (this branch)** | `detour_rclickTrade` + `rcgive::ClickGate` (unrecordable → refused, never made) → `ItRcGiveEnd` row → `ItRcGiveRun` → `ItCrossTransfer`; not a job → `ItRcQuickNotJob` (put back onto our stack) |
| **shift-take / right-click take** out of the box | **request-able and wired (this branch)**; one gap, below | same gate and row → `ItCrossTransfer` take, `ItRcMergedTakeUndo` for a take merged onto our stack |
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

1. **A take row that is not a job.** The unit already landed on our character, and that character's change keeps its own road (it
   is published as ours), so a duplicate can still appear. It is said
   (`quick transfer take … is NOT a request: <reason>`) but not undone. Undoing it would take our character's gain back into
   the box copy. That road was not built here.
2. **Lone changes with no click behind them** (worker / machine output, a split no pass ties). Only the box copy is fixed, by
   the writer's record. Nothing on our side is put back item by item.
3. **The click gate refuses more than before.** Every unrecordable click on a box another game writes is refused, for example
   a right-click between the owner's box and a character this game does not run, or a pack window against that box. The
   player hears the engine's "no trade" refusal. On an area-held, non-player box this also applies (same verdict).
4. **Why the user's original click was not recorded is still not known.** The new lines will name it.
5. **Nothing in the plugin was built.** No Windows toolchain here. See Tests.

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
line, then `right-click take: … the other game is asked, as for a drag (rcGive take)` and `settle take … outcome=yes`. No later
`op=1 … a lone change` for that box. If one appears, the `ESCAPED` line names the row it belonged to.

**The refinery** (`1532831-rebirth.mod@29,37@-133194,249488,1776`):

```
[ITEMS] P105 hold|land <id> ENDED BY THE CLOCK: box '1532831-…' - open 45 s (cap 45 s) after N re-ask(s); the writer kept answering without closing it (notWriter / busy) - this copy of the box is re-read from the writer and its record goes in (askStuck rows=…)
[BOX] live apply key=1532831-… gen=168 items=2: RELEASED - the request that held this box (request-open) was ended by the clock after 45 s, so the writer's record goes in now …
```

followed by the box's ordinary apply / load trace with 2 ore. The `held=request-open` line must not repeat past about 45 s.

**REPORT tokens:**

- `itemQuick[recorded,refusedNotThisRoad,refusedUnread,refusedFull,refusedOffMain,rowsNotJob,putBack,lost,escaped]`: we want
  `recorded` > 0 and `lost` = `escaped` = 0.
- `askStuck[rows,boxes]`.
- `boxLiveHeld[request,…]` should stop climbing.
