# inventory-048: Arrange in another player's container snaps back

Branch `inventory-048`, on top of `inventory-047`.

| commit | concern |
|---|---|
| `9124b8e` | first pass, pure: `coopinv::ArrangeMerge` (+ `ArrangeUnitsOff`, `ArrangeLive`, `ArrangeApplies`) and `t_inv048_arrange` |
| `dd6eb98` | first pass: the drain journals this game's in-box changes on a box another game writes; an ordinary answer is merged over them |
| `72cbb24` | first pass: one bulk-change line per box per drain |
| `c078f39` | second pass: **the arrangement goes to the writer** as one HOLD + LAND batch per box; the review's findings fixed |
| (this commit) | second pass: this file |

The second pass is added on top. Nothing is amended.

No protocol change: no new message, field or trailer, and the protocol versions are unchanged. The batch is made of the
`ITEM_REQUEST` HOLD (dir 2) and LAND (dir 3) messages that a drag inside a box already sends. `combat.cpp` is untouched. The
hand-back merge (`HandbackMerge`, `HandbackMergeHeld`, `HandbackRows`, `HandbackLayout`) is unchanged. `ItHandbackMergeBuild`
with no `arrange` argument runs the same code in the same order as before. Only the writer publishes the box record: this game
sends requests, never a box move or a record.

## The report

The host (slot 0) pressed **Arrange** in slot 1's Storage Chest (`1459-gamedata.base`, `box.29.37.#47cfcf7e…`). The items
reordered, then snapped back at once with the window still open. The log at 714.402 shows two HOLD + LAND pairs, one HOLD with no
LAND logged, and lone `op=1` / `op=0` lines riding the open request (`boxOwnerRides`). Then came
`[PARITY] open answer … status=contents items=24` at 714.576 and `answer already here … not swapped` at 714.620.

## What now happens, end to end

1. **Press Arrange.** Kenshi's Arrange reaches the drain through the four hooked seams (`InventorySection::_addItem`,
   `removeItem`, `InventoryItemBase::addQuantity`, `Inventory::takeItemOut`). Per moved item that is a REMOVE + ADD of one object
   (the drain's one-tick shape, `s_hd`). Per stack merge it is a REMOVE of the consumed stack plus a count rise on the surviving
   one (lone changes).
2. **The moves are worked out** (`coopinv::ArrangeSends`, at the drain's end, per box). The drain lists every in-box change of
   the box: the one-tick pairs, which are **held back** from their ring turn, and the lone changes. Per object, its first cell
   and its last cell are compared:

   | shape in the drain | sent as |
   |---|---|
   | an object removed first and added last (however many times it went round) | HOLD at its first cell, LAND placed at its last |
   | an object only removed, plus a count rise on an object still in the box (stack merge) | HOLD at the gone stack's cell, LAND **merged** onto the risen stack's last cell |
   | an object only removed, plus an object only added, same record and count (a re-add) | HOLD at the old cell, LAND placed at the new |
   | a move that ends where it began | nothing (covered) |
   | anything else: a split, a count fall, a lone add or remove (Shift+Right-Click), an unnamed record | **not sent** (no request form), journalled as before |

   A remove reads no fields, so a gone stack is named by its pair. A count rise is named from the live box at the stack's
   **last** cell, not the cell where the rise rang. Ring pointers are compared only, never read.
3. **The moves are sent as one batch** (`ItArrangeSendFlush`). Every HOLD goes first, then every placement's LAND, then every
   merge's LAND. The writer lifts every moved item before it puts any down, so each LAND finds its cell empty and lands
   `where=exact`. Sent one by one, as the one-tick moves went before, a LAND whose cell the next item still filled landed back
   on its old cell (`coophold::LandPlan`: `kLpOld`). That was part of the snap back.
   - The batch goes whole or not at all (`coophold::BatchRoomOk`). The request table needs 2 rows per move, and the batch is
     capped at **24 moves** because the writer's hold table (32) must take every HOLD at once.
   - A batch that does not fit is **not sent**. Its one-tick moves then go one by one, exactly as before this branch (no worse
     than 0.4.7), its lone changes stay on this copy only, and the bulk line is an error line (`BATCH NOT SENT`).
4. **The writer applies them.** `HdServeHold` checks the record at each old cell, lifts the item and publishes the removal.
   `HdServeLand` places or merges the item at the new cell and publishes that. Both publications are tagged, so this game absorbs
   them, and every other game applies them. The writer's own box record now holds the new layout.
5. **This copy keeps its cells until the writer answers.** Every sent LAND is linked to its record (`ItArrangeLandLink`).
   - While a LAND is out, the box's answers wait anyway (`ItBoxHasPendingMoves`). An answer that still gets through is merged
     over the journal: this game's cells, the writer's counts.
   - A LAND answered `exact` keeps its record (`coophold::LandKeptExact`).
   - A LAND **refused**, **landed elsewhere** (`old` / `free` / `kept`) or **given up** takes its record out of the journal
     (`coopinv::ArrangeDropRecord`). The writer's cell for that record then stands, and the box is re-read (the existing
     `kAnReaskBox`).
   - The last LAND answered, with nothing unsent: the journal **ends**.
6. **The layout persists across a reopen.** The next answer, from the drop re-ask or from reopening the chest, is the writer's
   box. It already has this game's cells, so it is either `answer already here` or a swap that lays the same layout.

The journal now covers only the window between sending and the writer's answer (`coopinv::ArrangeLive`: live while a LAND is
out). The 30 s window is kept **only** for changes that went to no request, as in the first pass.

## The review's findings (Gemini 4 Neon, and the user's decisive one)

| finding | what was done |
|---|---|
| **decisive**: the writer never got the arrangement | fixed: the batch above |
| MAJOR 1: the `-2` fallback counted `plain` and `asIs` both | fixed: `else if` |
| MAJOR 2: a merge equal to the live box still tore the box down | fixed: before the swap, the merge is tested against the live box with the same test as `answer already here` (`shopwin::AnswerAlreadyHere` on the merge's digest and count). Equal: not swapped, counted `asIs` and `same`, line `arrange kept … NOT swapped` |
| MAJOR 3: a one-tick move was journalled before its HOLD / LAND was answered, so a refusal was overridden | fixed: every in-box LAND is linked to its record. A refusal, a landing elsewhere or a give-up drops the record from the journal. The one-tick site now also checks `s_box == kBoxHeld` and the same box key; `HdOneTickOk` (`HdEligible`) already admits only `kBoxHeld`, so `ItArrangeNote` is reached only for a box another game writes (stated in its comment) |
| MAJOR 4: a single change inside a pack was an error line | fixed: the bulk line is an error only when the batch did not fit, a move of it was not sent, or the journal passed its cap |
| MINOR 5: `arrange kept` was said, and counted, before the swap was known to have matched | fixed: said after `swapped != 0`; a mismatch is the existing `swap MISMATCH` line |
| MINOR 6: a pure stack merge was reported `unnamed` and "not a pure rearrangement"; a count rise was named from a cell that may hold another item by then | fixed: the gone stack takes the record of the rise it fed (and its units when it was drained to 0), and a rise is named at the stack's last cell. "Not a pure rearrangement" counts only this drain's moves (NIT 13) |
| MINOR 7: the 256-change cap: `lastAt` moved on a dead journal; contradictory text; a silent end at the answer | fixed: `lastAt` is not moved past the cap; the line says "not kept on this copy"; the answer says `arrange NOT kept … passed the cap`. A journal now ends when its LANDs are answered, so repeated Arrange clicks no longer pile up |
| MINOR 8: `op4` missing from the breakdown | fixed |
| MINOR 9: the expiry line ran before `ArrangeApplies`; an eviction of an ended journal was called "ENDED early" | fixed: another road's answer (hand-back, record apply, pull, rows owed) is decided first and leaves the journal untouched; an ended journal is evicted quietly |
| MINOR 10: test gaps | fixed: the holder has more units; a record over several local stacks trimmed; the split's `ArrangeUnitsOff`; mixed valid / uncountable `ArrangeUnitsOff`; a refused record not kept. **Not done:** test 3 still does not run `HandbackLayout` end to end (the layout's own tests in `t_inv046_handback_merge` cover it) |
| NIT 11: `ItArrangeBulk` value-init | fixed: explicit constructor |
| NIT 12: signed tick compare in the eviction | fixed: unsigned age from `now` |
| NIT 14: `arrange merge LOST` unthrottled | fixed: its own gate `s_rlArrangeLostLines`, still an error line |
| NIT 15: hint asymmetry at the one-tick site | fixed: both halves get the ADD's record (else the REMOVE's) |

## Third pass: the second review (Gemini 4 Neon) of the batch

The user checked three claims against the tree and ruled them out: `HdSendHold` gates on `baseSid` only, not on `fields` (MAJOR 1); `HdOneTick` has one declaration (NIT 14a); `HdSendLand`'s 9th argument has its default (NIT 14b). A name-only `fe` keeps `fields == 0` on purpose: `fields = 1` would claim a read 0x2A block whose quality, charges and so on are zeros.

| finding | what was done |
|---|---|
| MAJOR 2: `ItArrangeLand` had no `gen`, so a stale answer could land on a new journal of the same key | fixed: each link stores its journal's `gen`. An answer whose gen is not the live journal's is only counted (`stale`) and touches nothing |
| MAJOR 3: a placement carried the count after a merge had raised it (`Qty -> Remove -> Add`), so the batch summed to more than exists | fixed: `coopinv::ArrangeWriterUnits` gives the count the writer holds at the old cell. That is the `qtyBefore` of the first count change before the object left, else the remove's count. The merge carries its own rise |
| MAJOR 4: `ItArrangeDefer` could register half a pair (a pack half) | fixed: both halves are checked (pack, box, same key, room) before either is listed, and a failed second listing takes the first back out. A one-tick pair with a pack half is not journalled, not listed and not linked (`ItArrangePackPair`). It goes as before, counted `inPack` and `packPair` |
| MAJOR 5: a merge whose gone stack drained to 0 (op 2) before its remove rang left that op 2 uncovered | fixed: `coopinv::ArrangeDrainedBy` finds that fall. It is matched by the count it drained, covered with the merge, and named with its record. In the journal `coopinv::ArrangeMergeUnitsOnce` folds it into the remove, so the units are counted once |
| MAJOR 6: refusal and disconnect cleanup | checked: a refused HOLD leaves its LAND row open. The writer answers it, or its timer gives it up after `kSilentAskCap` silent re-asks. Both reach `ItArrangeLandAnswered`, and so does a peer that goes away. The one road with no answer was `HdEdge` (save start, load, leave), which drops the rows. `ItArrangeLandSweep` now answers every linked LAND whose row is gone as given up (line `arrange lands SWEPT`). The world's teardown clears every arrange table (`ItArrangeClear`). A HOLD granted after its LAND was refused sends the LAND again unlinked, which is harmless: that record already left the journal at the refusal |
| MINOR 7: an Arrange repeated on an arranged box left a dead journal growing to the cap | fixed: a drain that sends nothing, leaves nothing unsent and has nothing out ends the journal (`IDLE` line, `idle`) |
| MINOR 8: `ItArrangeHereAtEnd` scanned only rows from `i` on | fixed: the whole drain, as `ArrangeSends` groups it |
| MINOR 9: an immediate one-tick move counted as `sent` but not as one of the `sends` | fixed: `ItArrangeLandLink(..., countSend = 1)` at the one-tick site counts it in both |
| MINOR 10: tests | `t_inv048_arrange_send` 3b (the drained merge with its op 2, its journal units, a drained count that is not the rise, a fall that leaves units) and 4b (`Qty -> Remove -> Add`, and no rise first) |
| NIT 11 / 12 | the dead `mv.push_back` is gone; `ItArrangeDeferredOn` bounds its key with `strnlen(key, kBoxKeyCap)` |

## Lines that prove it on the next in-game test (`shared_wastelands_log.txt`, the host)

Press Arrange in slot 1's chest as the host, with slot 1's game present, then close and reopen the chest.

1. **Right after the drain**, the requests, all HOLDs before any LAND (`[ITEMS] hd line` gate):

   ```
   [ITEMS] P105 hold <h1> sent: box '<key>' <sec> x,y '<sid>' xN (on this player's cursor; the writer lifts it)
   [ITEMS] P105 hold <h2> sent: …
   …
   [ITEMS] P105 land <l1> (hold <h1>) sent: -> <sec> x,y how=placed xN
   …
   [ITEMS] P105 land <lk> (hold <hk>) sent: -> <sec> x,y how=merged xN      (stack merges, last)
   ```

   followed by the bulk line:

   ```
   [ITEMS] arrange box '<key>': C change(s) by this game in one drain (tick T, drain D) on a box another game writes
       [op0=… op1=… op2=… op3=… op4=…; holdLand=… ownerLone=… areaLone=…] - S of S move(s) SENT to the writer as HOLD + LAND
       (every HOLD first; the box keeps this layout once the writer answers them exact); 0 change(s) with no request …
   ```

   `S of S` and `0 change(s) with no request` are what we want. If `op0 + op1 + op2 + op3` is far below the number of items that
   visibly moved, Arrange has a path the hooks do not see.
2. **The writer's answers** (host log):

   ```
   [ITEMS] P105 hold <h> granted by the writer xN (its land is already sent)
   [ITEMS] P105 land <l> (hold <h>) answered where=exact at x,y
   ```

   On slot 1's log, `[ITEMS] P105 land … -> <sec> x,y how=placed where=exact` once per move.
3. **The journal ends** once the last LAND is answered:

   ```
   [ITEMS] arrange journal key=<key> ANSWERED - the writer answered every move sent (S exact, 0 refused or elsewhere); its box
       carries this layout, the journal ends and its next answer goes in as it is
   ```

4. **On reopen**: `[PARITY] answer already here key=<key> …`, or a silent swap, and the layout is the arranged one.
5. **REPORT**:
   `itemArrange[noted,unnamed,inPack,over,evicted,expired,merged,asIs,plain,stood,lost,bulk,lines,boxes,sends,sent,notSent,exact,off,ended,same,unsent,drainFull,landFull,stale,idle,swept,packPair]`.
   We want `sends == sent == exact`, `ended` ≥ 1, and `notSent`, `off`, `plain`, `stood`, `lost`, `drainFull`, `landFull` all 0.
   `idle` rises by one for each Arrange pressed on a box that is already arranged. `stale` and `swept` are 0 in a plain test.

Failure lines, each with its reason:

- `BATCH NOT SENT` (more than 24 moves, or a busy table);
- `arrange move key=… 'sid' (land L) REFUSED or given up` / `landed old, not where this game put it` (that record is the
  writer's);
- `arrange NOT kept`, `arrange merge WAITS`, `arrange swap STOOD`, `arrange merge LOST`.

## Risks, and what I could not verify without a compiler

- **Nothing in the plugin was built.** There is no Windows toolchain here.
  - `invnet.h` and `holdwire.h` with the real bodies of `t_inv046_handback_merge`, `t_inv047_host_edits`, `t_inv048_arrange`
    and `t_inv048_arrange_send`, extracted from `suite_part3.cpp`, were compiled and run with `g++ -std=c++98 -pedantic`: 0
    failures, no warnings. Two deliberate mutations of the new rules (the drained merge, the batch room) each made a test fail.
  - The new `items.cpp` arrange block (journal, batch, LAND answers, bulk line, `ItArrangeFor`) was compiled verbatim with
    `g++ -std=c++98` against stand-ins for the engine types and `HdSendHold` / `HdSendLand` / `HdOneTick`, and driven through
    these cases:
    - a swap plus a stack merge: 3 HOLDs, then 2 placed LANDs, then 1 merged LAND; the gone stack named; the journal kept while
      LANDs are out, a record dropped when its LAND landed `old`, and the journal ended at the last answer;
    - a 27-move batch: not sent, its 26 one-tick moves one by one, an error line;
    - a lone pack change: not an error;
    - a single drag: exactly `HdOneTick`'s HOLD + LAND, no bulk line;
    - an unsent change: kept, then ended after 30 s.
  - The drain sites, `HdNoteConfirm`, `HdAskTick` and `ItParityApply` were reviewed by reading only.
  - Every string literal the suite's source-text checks look for is still in `items.cpp`.
- **Highest risk: holding a box's one-tick moves back to the drain's end.** Every whole-item one-tick move inside a box another
  game writes, a plain single drag included, now leaves at the end of the drain instead of at its ring turn. The requests are the
  same (same HOLD, same LAND, same fields, same room check). What changed is the moment. A lone change of that box later in the
  same drain still reads it as riding (`ItArrangeDeferredOn` in `LoneChangeRides`). A drop the engine split (the T-1417 clamp
  record) and a one-tick split are not held back. If anything in the send loop relied on a same-box HOLD already being open, it
  would show as `boxOwnerUnpaired` where `boxOwnerRides` was expected.
- **The writer's copy must still be this game's pre-Arrange copy.** Each HOLD names the record at the old cell. If the writer's
  player changed the box meanwhile, that HOLD is refused `gone` and the record is dropped from the journal (the writer's cell
  stands). If an item the writer added sits on a target cell, that LAND lands `old` or `free`, and that record is the writer's.
  Either way it is said, and only that record goes back.
- **A pairing guess is checked by the writer.** A gone object with no record of its own is paired by count with a new object
  (or by the record of the stack it merged into). A wrong pair names the wrong record at that cell. The writer refuses it
  (`another record is there`), and the record falls back to the writer's cell. It is never doubled.
- **More than 24 moves in one drain** (a very full chest): not sent, said `BATCH NOT SENT`, and the box keeps the first pass's
  behaviour (local layout for 30 s, then the writer's). Sending in several batches needs an order that frees each batch's target
  cells, which is not done here.
- **Not verified**: whether Kenshi's Arrange ever re-adds a *different* object for an item that only moved (handled as a re-add
  above), or ever moves an item without ringing any hook.
