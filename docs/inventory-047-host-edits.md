# inventory-047: host edits in another player's container

Branch `inventory-047`, on top of `inventory-046` (upstream 0.4.6 + the hand-back merge hotfix `4e9e3a6`).
Three commits:

| commit | concern |
|---|---|
| `299686b` | a box request goes to the owner the drain booked, not to nobody (`ItemRequestTargetSlot`) |
| `ce142a6` | P105 asker: a landed hold or a land the writer never answers is given up (`HdAskTick`) |
| `5b18510` | a lone change riding an open P105 request is booked apart (`boxOwnerRides`), not called "not sent" |

No protocol change: no new message, field or trailer, and the game and world-server protocol versions are unchanged.
`combat.cpp` and the hand-back merge (`ItHandbackMergeBuild` / `HandbackMerge*`) are untouched.

## The report

The host (slot 0) dragged one item inside slot 1's Storage Chest
(`1459-gamedata.base@29,37@-134995,254497,2143`). The host sent `P105 hold 545784555` and `land 545784556`. The drain then
logged five `op=1 ... this lone change is not sent (boxOwnerUnpaired)` lines. No grant, refusal or "asked again" line followed for
those ids. About 0.2 s later the parity answer said `answer already here ... not swapped`.

## What the code says, hypothesis by hypothesis

### 1. "Route the lone change to the known writer instead of dropping it": partly wrong, changed in a narrower form

The drag itself was **not** dropped. It is the `s_hd` one-tick shape (REMOVE + ADD of one object inside one box another game
writes), and `HdOneTick` sends it as HOLD + LAND. The `boxOwnerUnpaired` branch only sees the *other* entries of that drain: lone
op 0/1/2/3 changes with no second half.

A lone change has **no request form**. `ItemRequestMsg` (TAKE / GIVE / HOLD / LAND) always names an owner half and a taker half,
and a HOLD for a lone REMOVE would leave the writer holding an item with no LAND to come. Routing such a change to the writer
would need a new message kind and new writer-side handling, which is a protocol change. So this branch still publishes nothing,
and the "only the writer writes the record" rule holds.

What changed (`5b18510`):

- **Open request on the box.** When a HOLD or LAND of ours is open on the box (`HdBoxPending`), the change *rides* that request.
  The writer applies the drop, and the re-ask reads the box after the answer. It is counted as `itemOwner[...,ownerRides]` and
  logged as `... rides the P105 request open on that box ... (boxOwnerRides)`.
- **No request open.** The change is still `boxOwnerUnpaired`, now logged as `a lone change with no request open on that box:
  not sent, the writer's copy is asked for`.
- The decision is `coophold::LoneChangeRides`.

The request the drag *does* send is now aimed by the owner rule even when the live read fails (point 2).

### 2. "`ItemRequestTargetSlot` answers -1 when the owner is known": right in general, probably not what happened here

`ItemRequestTargetSlot` and the drain's `ItBoxVerdict` both read the same owner rung (`ItOwnerRungAt`) on the same building. In the
reported drain the rung said `kBoxHeld`, slot 1, so the HOLD very likely did go to slot 1.

The hole is real, though. When the live read gives no answer (the box not resolved by key, its position unread, the owner's map
stale or unresolved), the function fell to `ItemAreaWriterSlot`. That returns -1 where this game holds the area, and
`ItemAddrDecide(kItemToArea, ..., -1)` then sends to `kAddrOwnerUnknown`, which means the **session peer**, whoever that is.

Now (`299686b`), a missing live answer uses the owner booked for the key by the drain's own verdict (`ItOwnKeyRead`, class
`kOwnPeer`, slot). A live "this game writes it" (`kBoxMine`) or "not player-owned" (-1) still goes to the area rule, so a stale
booked owner never overrides a live answer. The decision is `coophold::RequestOwnerSlot`.

### 3. "A landed-but-unanswered HOLD is immortal": right in substance, the mechanism differs slightly

`HdAskTick` skipped every HOLD with `landed != 0`, because its LAND row carries the timer, and a LAND answer ends the HOLD
(`HoldRowDone`). Two holes remained:

- a LAND asked again every 10 s **forever**, with no cap;
- a landed HOLD whose LAND row was no longer open had **no timer at all**.

Either way the HOLD row stayed open. `HdBoxPending` then kept `ItBoxHasPendingMoves` true for that box, so every deferred re-ask
and every parity swap of it waited for good while this copy showed the edit.

Now (`ce142a6`), `coophold::AskRowTimer` decides each row:

| row | before | now |
|---|---|---|
| HOLD granted | no timer | no timer |
| HOLD on the cursor, unanswered | asked again every 10 s | same |
| HOLD landed, its LAND open | skipped (the LAND carries it) | same |
| HOLD landed, no LAND open | **skipped forever** | **given up at its timeout** |
| LAND, unanswered | asked again forever | asked again, **given up after 6 silent tries** (about 70 s) |

A landed HOLD is deliberately **not** sent again. A HOLD sent after its own LAND is the overtaking order that fold 2 guards
(`HoldPreStep`). If the writer's record of the first HOLD had been evicted (a 16-row ring), the re-sent HOLD could lift a
matching item off the old square for a hold that will never land. That is the one place this deviates from the brief's "same
re-ask as a land".

A give-up does four things:

- ends the HOLD and every LAND of it, so the box is no longer pending;
- puts a cursor item back the way the REFUSED path does (`P105ReturnPod` behind `HdGuard`);
- re-reads the box, plus a T-159 target box (`HdAskBox`);
- logs through `HdSay`, the same rate-limited gate as every other P105 line.

Any answer resets the silent count. A "busy" or "not the writer" wait is never counted as silence: the writer's own
`kLandNotWriterFinal` still ends that case.

### 4. "The immediate re-ask erases the change while a request is open": not supported by the code, no change made

- **The re-ask is not immediate.** `ItDropReask` only puts the key on `g_parityDeferKeys`. `ItParityTick` step 3 asks it only once
  `ItBoxHasPendingMoves` is 0, and that includes `HdBoxPending`, so it waits for every open HOLD or LAND on the box.
- **The swap is gated too.** `ItParityApply` defers the swap itself on `ItBoxHasPendingMoves`.
- **The logged answer swapped nothing.** `answer already here ... not swapped` is the T-1451 early return. It means the live box's
  digest equals the writer's answer, and `ItParityDigest` hashes section, x, y, record, count and quality. So at 2508.175 the
  host's chest was cell-for-cell the writer's.
- **Most likely the edit landed.** The writer probably applied HOLD + LAND before serving the ask that came after them on the same
  road. The other reading is that something else had already put the host's copy back.

The hand-back merge machinery is for "this game becomes the writer" and is not involved. Wiring it into ordinary answers would
change 0.4.6 behaviour, and the deferral above already covers the open-request case.

**Inconsistency worth knowing.** For that re-ask to go out within 0.2 s, both P105 rows must already have been done, which
normally means an answer was processed. Either the rows were ended by an edge, or the answer lines were held by the `HdSay`
rate gate (`[ITEMS] hd line`, keyed by the line's prefix, so "hold N sent" and "hold N granted" share a key), or the ask came from
one of the other `ItParityAskOne` callers. **Check the log for `[ITEMS] hd line` held-line counts around 2507.9.**

## Tests

`t_inv047_host_edits` (`src/coop-test/suite_part3.cpp`, registered in `suite.h` and `test_main.cpp`):

- **Target slot:** the owner is live, booked only, unknown, booked as this game, live-mine over a stale booking, and live-area
  over a stale booking.
- **Timer:** a granted HOLD is not due; a landed HOLD with its LAND open is skipped; a landed, unanswered HOLD with no LAND open
  waits, then is due (given up); a LAND below the cap is asked again; a LAND at the cap is given up; a cursor HOLD is never given
  up.
- **Lone change:** it rides only with a request open and an owner slot known.

`t_inv046_handback_merge` and every other test are unchanged.

## Log lines that prove the fix in the next run (`shared_wastelands_log.txt`)

Repeat the drag inside the other player's chest, as the host.

1. `[ITEMS] P105 hold N sent: box '1459-…' ...` with **no** "send FAILED" suffix, then `[ITEMS] P105 land M (hold N) sent: ...`.
2. Instead of `... this lone change is not sent (boxOwnerUnpaired)`, the drain's extra entries should read
   `... belongs to player slot1, whose game is here and writes it - this change rides the P105 request open on that box ...
   (boxOwnerRides)`.
3. One of the following, within a few seconds:
   - `[ITEMS] P105 hold N granted by the writer x1 (its land is already sent)` and `[ITEMS] P105 land M (hold N) answered where=exact`.
     This is success.
   - `... REFUSED <reason> ...`. The writer said no, and the reason is named.
   - `[ITEMS] P105 land M (hold N) asked again (try K, the same id)` every 10 s, then
     `[ITEMS] P105 land M (hold N) GAVE UP: box '…' - no answer from its writer after 6 tries 10 s apart; this copy of the box is
     re-read from the writer (gaveUpSilent=1)`. This means the request is not reaching the writer, or its answer is not reaching
     us. Read the writer's (slot 1) log for `P105 hold N from slot0`.
4. On the writer's log (slot 1): `[ITEMS] P105 hold N from slot0 ...` for the same id. If this is missing, the request never
   arrived, and point 2 of this doc is the first place to look.
5. In the REPORT line, check `cursorHold[...,gaveUpSilent]` (should stay 0 on a healthy link) and `itemOwner[...,ownerRides]`
   (should rise when you drag inside the other player's chest).

If an answer line is missing while the rows clearly ended, look for the held-line count of the `[ITEMS] hd line` gate. That gate,
not the protocol, may be hiding the answer.

## Not verified without a compiler

- **Nothing was built.** There is no Windows toolchain here. The pure helpers in `holdwire.h` and `t_inv047_host_edits` were
  compiled and run locally with `g++ -std=c++98 -pedantic` at each of the three commits (0 failures). The `items.cpp` edits were
  reviewed by reading only.
- **`ItOwnKeyRead` visibility.** It is defined in the reopened unnamed namespace at about line 9559 of `items.cpp` and called from
  `coop::ItemRequestTargetSlot` at about line 42700. Both are inside `coop`, the same arrangement as the existing
  `ItOwnerRungAt` call there.
- **The 6-try cap** is a judgment call (about 70 s). A writer that holds the item in escrow but whose answers are all lost keeps
  it until its own edge (zone write, hand-back, teardown) ends the hold. The re-read box shows this copy what the writer shows.
- **What the five `op=1` lone entries are** cannot be told from the code. They might be the engine re-filing items around the
  drop. Point 1 only changes how they are booked and logged.
