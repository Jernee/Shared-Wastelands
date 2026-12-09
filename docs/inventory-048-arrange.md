# inventory-048: Arrange in another player's container snaps back

Branch `inventory-048`, on top of `inventory-047`. Three code commits:

| commit | concern |
|---|---|
| `9124b8e` | the pure decision: `coopinv::ArrangeMerge` (+ `ArrangeUnitsOff`, `ArrangeLive`, `ArrangeApplies`) and `t_inv048_arrange` |
| `dd6eb98` | the drain journals this game's in-box changes on a box another game writes; an ordinary answer is merged over them |
| `72cbb24` | one bulk-change line per box per drain (journalled or dropped) |

No protocol change: no new message, field or trailer, and the protocol versions are unchanged. `combat.cpp` is untouched. The
hand-back merge (`HandbackMerge`, `HandbackMergeHeld`, `HandbackRows`, `HandbackLayout`) is unchanged. `ItHandbackMergeBuild`
has a new optional last argument; with it absent, the function runs the same code in the same order as before.

## The report

The host (slot 0) pressed **Arrange** in slot 1's Storage Chest (`1459-gamedata.base`, `box.29.37.#47cfcf7e…`). The items
reordered and then snapped back at once, with the window still open. The log at 714.402 shows two HOLD + LAND pairs, one HOLD
with no LAND logged, and lone `op=1` / `op=0` lines that ride the open request (`boxOwnerRides`), followed by
`3 more lines like this … were not written`. Then:

- `[PARITY] open answer … status=contents items=24` at 714.576;
- `answer already here … not swapped` at 714.620.

Nothing was refused.

## What the engine does (question 1: does Arrange reach the mod?)

**Yes.** There are no decomp notes in this tree (`docs/decomp_*` and `decomp_*.txt` do not exist), so this is read from the hooks
and the log, not from a disassembly of the button.

- The mod sees box changes only through `InventorySection::_addItem` 0x748BE0, `InventorySection::removeItem` 0x748EE0,
  `InventoryItemBase::addQuantity` 0x75D6E0 and `Inventory::takeItemOut` 0x749E10 (`InstallItems`). Arrange has no hook of its
  own.
- The 714.402 drain contains exactly what those hooks produce for a rearrangement:
  - a REMOVE + ADD of one object inside one box gives the one-tick shape (`s_hd`), which `HdOneTick` sends as HOLD + LAND;
  - every other entry is a lone op 0 / 1 / 2 (the `boxOwnerRides` lines). A stack merge rings op 1 + op 2. A re-add of a
    different object rings op 0.
- So Arrange goes through the seams the mod already hooks. A separate seam to hook is **not** needed.

One thing is not settled: whether Arrange ever moves an item without ringing any of the four hooks, for example by rewriting a
grid cell directly. The new bulk line (below) answers this in the next run. If its op counts are well below the number of items
that visibly moved, there is a silent path. The place to look then is whatever the Arrange button's handler calls on the
`InventorySection`.

## What was wrong (questions 2 and 3)

The brief's hypothesis was half right.

1. **The in-box ops were not journalled.**
   - The hand-back journal (`InvNetHoldMove`) is fed only in the drain's `kBoxNoAnswer` arm, while a hand-back or the stored
     record's apply waits. It never sees a box another game writes.
   - The lone ops ride the open request in the log line only. They are **never sent**: a lone change has no request form, and
     047 left that as is. The writer therefore never had them.
2. **The swap did not consult any journal at all.**
   - `ItHandbackMergeBuild` returned 0 at its first line for anything but a hand-back's answer or the stored record's apply.
   - So an ordinary answer is a **plain swap**: every item out, the writer's rows in, and a window refresh. A plain swap that
     succeeds writes **no line**.
   - The sequence was:
     1. the riding ops queued `ItDropReask(kDropReaskOwnerLone)`;
     2. once the HOLD / LAND rows were answered, `ItBoxHasPendingMoves` went to 0 and the re-ask went out;
     3. the 714.576 answer was swapped in silently: the snap back;
     4. a second answer (the window's own ask, or a LAND answered off its cell, which re-asks the box through `kAnReaskBox`) found
        the box already equal at 714.620.
3. **The merge's inputs could already represent the move.** `coopinv::HeldMove` carries section, cell, record and units, and the
   box is its map key. No new type was needed, only a decision that does not use a baseline.

## What changed

### The journal (`items.cpp`, beside `ItHandbackMergeBuild`)

`ItArrangeNote` is called from the drain for every change of this game's on a box another game writes:

- both halves of a one-tick HOLD + LAND when source and target are the **same** box (`kArrRoadOneTick`);
- the owner's lone arm (`kBoxHeld`, another player's box whose game is here) (`kArrRoadOwner`);
- the area's lone arm (`kBoxHeld`, a world box another game holds) (`kArrRoadArea`).

Each change becomes a `HeldMove` keyed by box. Its record comes from the entry, from this drain's ADD of the same object
(`ItDrainSidHint`, the same lookup the held arm uses), or, for an op 2 or op 3, from the stack still at the cell.

| limit | value | what happens past it |
|---|---|---|
| changes per box | 256 | the journal is marked over its cap, and no answer is merged over it |
| boxes | 32 | the oldest journal is evicted, said |
| journal life | 30 s after the last change | the journal ends, said at the next answer |

A change inside a pack is not journalled, and is counted. The journal is cleared at world teardown.

### The merge (`coopinv::ArrangeMerge`, `invnet.h`)

- A record that a journalled move touched keeps **this game's rows at this game's cells**.
- **Every count is the holder's**: this game's rows of a touched record are trimmed or grown to the holder's units
  (`HandbackRows`), so a record that only changed cell is one row, never two.
- A record that no move touched is the holder's rows. The existing `HandbackLayout` moves such a row only off a cell this game's
  rows hold.
- A move whose record could not be named touches nothing.

Because counts always follow the writer, a lone add the writer never had (a Shift+Right-Click into the chest, the 527.883 steel
bars) is still not made on this copy. It is named instead (`ArrangeUnitsOff`). That loss is a separate defect and is unchanged
here.

### The answer (`ItParityApply`)

`ItArrangeFor` decides the answer's road (`coopinv::ArrangeApplies`): no hand-back waiting, not the stored record's apply, no live
pull, no rows owed to the safety net, and a live journal. When it says merge, `ItHandbackMergeBuild` builds the merged box from
the journal. The existing layout check, merged swap (with its put-back on a failed remove) and window refresh then run. Unlike a
hand-back:

| case | what happens |
|---|---|
| the merge succeeds | no safety-net baseline is set, no rows are owed, `ItHandbackApplied` is called as for a plain swap, and **nothing is published** (only the writer writes the box record) |
| the merge cannot be built (`-2`) | the answer goes in as it is, as before, with `arrange NOT kept`. Never `ItHandbackKeepOwn`, which would make this game publish |
| the swap does not start, or an item will not leave | this copy stands, the box is asked again, and the line is `arrange swap STOOD` |
| the swap mismatches | asked once more, as for a plain swap |

### The bulk line (`ItArrangeBulkFlush`, at the end of `ItemsTickDrain`)

One line per box whose changes in this drain were two or more, or had one not journalled. It gives the key, the op counts, the
road counts, the tick and the drain number, how many were JOURNALLED and DROPPED and why, and the records that are not a pure
rearrangement. It is an error line when any change was dropped.

### Rate limits

Three new gates, `s_rlArrangeLines`, `s_rlArrangeApplyLines` and `s_rlArrangeJrnLines`, each per box key through
`QuietLogDecide` / `RateLogOut` / `RateLogErr`: five full lines a minute per key, then the held count. `arrange merge LOST` is an
`ErrorLog`, as `handback merge LOST` is.

## The lines that prove it (`shared_wastelands_log.txt`, the host)

Press Arrange in slot 1's chest as the host, with slot 1's game present.

1. Right after the `P105 hold … sent` lines:

   ```
   [ITEMS] arrange box '<key>': N change(s) by this game in one drain (tick T, drain D) on a box another game writes
       [op0=… op1=… op2=… op3=…; holdLand=… ownerLone=… areaLone=…] - N JOURNALLED (an answer within 30 s keeps this game's
       cells, the holder's counts), 0 DROPPED; journal moves=N
   ```

   `0 DROPPED` is what we want. If `op0 + op1 + op2 + op3` is far below the number of items that moved, Arrange has a path the
   hooks do not see (see "What the engine does").
2. When the answer comes (where 0.4.6 snapped back):

   ```
   [ITEMS] arrange kept key=<key> - the writer's answer merged over this game's in-box changes: R row(s) of this game's at
       their own cells, H of the holder's; every count is the writer's, nothing is sent
   ```

   The layout must stay. A later `answer already here` for the same key is fine.
3. Failure lines, any of which means the layout went back or stood for a stated reason: `arrange NOT kept key=… - <why>`,
   `arrange merge WAITS`, `arrange swap STOOD`, `arrange merge LOST` (an error: an item is gone from this copy).
4. More than 30 s later, at the next answer (for example, reopening the chest):
   `[ITEMS] arrange journal key=<key> ended - …; this answer is the writer's box as it is`. From then on the chest shows the
   writer's layout (see the risks below).
5. In the REPORT line:
   `itemArrange[noted,unnamed,inPack,over,evicted,expired,merged,asIs,plain,stood,lost,bulk,lines,boxes]`.
   - `merged` should rise once per racing answer.
   - `plain`, `stood` and `lost` should stay 0.
   - `asIs` counts answers where the writer already had this game's cells.

## Risks, and what I could not verify without a compiler

- **Nothing in the plugin was built.** There is no Windows toolchain here.
  - `invnet.h` with the real `t_inv046_handback_merge` and `t_inv048_arrange` bodies, extracted from `suite_part3.cpp`, was
    compiled and run with `g++ -std=c++98 -pedantic`: 0 failures.
  - The new `items.cpp` journal block and `ItDrainSidHint` were compiled verbatim against small stand-ins for the engine types,
    at both code commits, and exercised.
  - `ItParityApply`, `ItHandbackMergeBuild` and the drain hooks were reviewed by reading only.
  - Every string literal the suite's source-text checks look for is still present: 8095 literals, with the same set unmatched
    before and after.
- **Highest risk: this copy's cells now differ from the writer's** for up to 30 s, and until the next answer after that.
  - The writer's own later publications address cells (op 1 / 2 by section and x,y). Arriving on a copy whose cells differ, they
    can hit the wrong cell or an empty one.
  - Whether the receiving apply checks the record at the cell before removing was not confirmed by reading.
  - The next answer outside the journal re-bases the copy. The hand-back merge already accepts this kind of divergence: holder
    rows moved to a free cell.
- **The writer still does not get the arrangement.** The layout survives on the host's screen, but the owner's game keeps its own
  layout, and the host sees it again once the journal ends. Making the writer arrange too needs the lone in-box changes sent as
  requests. A lone REMOVE + ADD of the same record and count could be a HOLD + LAND, and a stack merge a HOLD + LAND `how=merged`.
  That is a change in what the drain sends, deliberately not done here.
- **The 30 s window is a judgement call.** It covers the drop re-ask (5 s apart), the LAND's off-cell re-ask and the window's own
  ask. A longer window keeps a stale layout longer.
- **The one-tick journal notes both halves before `HdOneTick` runs.** They are journalled even if its HOLD is not sent. The
  answer then still has the writer's counts, so no unit can appear twice.
