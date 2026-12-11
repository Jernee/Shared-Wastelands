/* inv2a (user decision 2026-09-26) - THE INVENTORY SAFETY NET, its PURE part.
   The mod publishes an inventory change only when one of its hooked engine functions sees it. Some engine routes write
   straight into an item (inv1-inventory-change-audit.md: Inventory::takeOneItemOnly 0x749FF0 lowers the SOURCE stack by a
   direct write; kit charges and food bites are direct float writes), so the other game never hears of them. The net keeps,
   per inventory this game is the authority of, the LAST-ANNOUNCED contents (the BASELINE: what the other game was told), and
   every few seconds compares the live contents with it. A difference is sent as the ordinary ITEM_MOVE a normal change
   would have produced.
   THE BASELINE FOLLOWS THE WIRE. Every ITEM_MOVE the plugin publishes is applied to the baseline with ApplyOp - the same op
   the receiver applies to its copy - so a normal, already-sent change is never caught a second time.
   Identity is the slot (section, x, y), exactly as on the wire (items.h ItemMoveMsg). What the wire carries:
     op 0 ADD    - the stack size and the 0x2A fields, CHARGES INCLUDED;
     op 1 REMOVE - the whole stack at the slot;
     op 2 QTY    - the surviving stack's ABSOLUTE quantity;
     op 3 SPLIT  - units taken out of the stack at the slot.
   A charges change on an item that stays put has NO wire representation: Diff reports it (kOpCharges, or chargesChanged on
   a kOpQty) and the plugin counts it as `uncarried` (effort inv2b decides).
   Header-only; the plugin (items.cpp) and the offline suite (coop-test) include it. No C++11. */
#ifndef COOP_INVNET_H
#define COOP_INVNET_H

#include <string>
#include <vector>
#include <algorithm>
#include <map>

namespace coopinv {

struct Slot
{
    std::string section; int x, y;
    std::string sid;       /* the item's base record sid */
    int qty;
    float charges;         /* Item +0x118 */
    Slot() : x(0), y(0), qty(0), charges(0.0f) {}
};

const int kOpAdd = 0;       /* the wire's op numbers, on purpose */
const int kOpRemove = 1;
const int kOpQty = 2;
const int kOpSplit = 3;     /* never produced by Diff (a quantity change is sent absolute); ApplyOp follows it */
const int kOpCharges = 4;   /* items9 (protocol 78): ITEM_MOVE op 4 CHARGES (src/common/itemstatwire.h) - was uncarried */

struct Op
{
    int kind;
    std::string section; int x, y;
    std::string sid;       /* add / qty / charges: the live item's; remove: the baseline's */
    int qtyFrom, qtyTo;
    float chFrom, chTo;
    int chargesChanged;    /* kOpQty: the charges moved as well (not carried by op 2) */
    Op() : kind(0), x(0), y(0), qtyFrom(0), qtyTo(0), chFrom(0.0f), chTo(0.0f), chargesChanged(0) {}
};

/* charges to 0.01, as an integer; a NaN or an absurd value reads as 0 (the same rule as cooppar::ParityQuality100) */
inline int Charges100(float c)
{
    if (!(c == c) || c > 1.0e6f || c < -1.0e6f) return 0;
    const double d = (double)c * 100.0;
    return (int)(d >= 0.0 ? d + 0.5 : d - 0.5);
}
inline int SlotCmp(const std::string& sa, int xa, int ya, const std::string& sb, int xb, int yb)
{
    const int c = sa.compare(sb);
    if (c != 0) return (c < 0) ? -1 : 1;
    if (xa != xb) return (xa < xb) ? -1 : 1;
    if (ya != yb) return (ya < yb) ? -1 : 1;
    return 0;
}
inline bool SlotLess(const Slot& a, const Slot& b) { return SlotCmp(a.section, a.x, a.y, b.section, b.x, b.y) < 0; }
inline int FindSlot(const std::vector<Slot>& v, const std::string& section, int x, int y)
{
    for (size_t i = 0; i < v.size(); ++i)
        if (SlotCmp(v[i].section, v[i].x, v[i].y, section, x, y) == 0) return (int)i;
    return -1;
}
inline Op MakeOp(int kind, const Slot& s, int qFrom, int qTo, float cFrom, float cTo)
{
    Op o;
    o.kind = kind; o.section = s.section; o.x = s.x; o.y = s.y; o.sid = s.sid;
    o.qtyFrom = qFrom; o.qtyTo = qTo; o.chFrom = cFrom; o.chTo = cTo;
    return o;
}

/* BASELINE vs CURRENT -> the ops that make the other game's copy equal to CURRENT. Order independent (both sides are sorted
   by slot first). Emitted removes first, then quantity / charges changes, then adds - so an add into a slot a remove frees,
   and a slot whose item changed kind (remove + add), both apply cleanly on the receiver. */
inline void Diff(const std::vector<Slot>& baseIn, const std::vector<Slot>& curIn, std::vector<Op>* out)
{
    out->clear();
    std::vector<Slot> b(baseIn), c(curIn);
    std::stable_sort(b.begin(), b.end(), SlotLess);
    std::stable_sort(c.begin(), c.end(), SlotLess);
    std::vector<Op> rem, mid, add;
    size_t i = 0, j = 0;
    while (i < b.size() || j < c.size())
    {
        int cmp = 0;
        if (i >= b.size()) cmp = 1;
        else if (j >= c.size()) cmp = -1;
        else cmp = SlotCmp(b[i].section, b[i].x, b[i].y, c[j].section, c[j].x, c[j].y);
        if (cmp < 0) { rem.push_back(MakeOp(kOpRemove, b[i], b[i].qty, 0, b[i].charges, b[i].charges)); ++i; continue; }
        if (cmp > 0) { add.push_back(MakeOp(kOpAdd, c[j], 0, c[j].qty, c[j].charges, c[j].charges)); ++j; continue; }
        const Slot& bs = b[i];
        const Slot& cs = c[j];
        ++i; ++j;
        if (bs.sid != cs.sid)
        {
            rem.push_back(MakeOp(kOpRemove, bs, bs.qty, 0, bs.charges, bs.charges));
            add.push_back(MakeOp(kOpAdd, cs, 0, cs.qty, cs.charges, cs.charges));
            continue;
        }
        const int chg = (Charges100(bs.charges) != Charges100(cs.charges)) ? 1 : 0;
        if (bs.qty != cs.qty)
        {
            Op o = MakeOp(kOpQty, cs, bs.qty, cs.qty, bs.charges, cs.charges);
            o.chargesChanged = chg;
            mid.push_back(o);
        }
        else if (chg != 0) mid.push_back(MakeOp(kOpCharges, cs, bs.qty, cs.qty, bs.charges, cs.charges));
    }
    out->insert(out->end(), rem.begin(), rem.end());
    out->insert(out->end(), mid.begin(), mid.end());
    out->insert(out->end(), add.begin(), add.end());
}

/* ONE PUBLISHED OP APPLIED TO A BASELINE - the receiver's own reading of each op (items.h). `qty` is the message's quantity
   field, `sid` / `charges` matter for an add only (and `charges` for kOpCharges). 1 = the baseline changed or the op was
   an add; 0 = the slot was not in the baseline (nothing to follow). */
inline int ApplyOp(std::vector<Slot>* base, int op, const std::string& section, int x, int y,
                   const std::string& sid, int qty, float charges)
{
    const int k = FindSlot(*base, section, x, y);
    if (op == kOpAdd)
    {
        Slot s; s.section = section; s.x = x; s.y = y; s.sid = sid; s.qty = (qty > 0) ? qty : 1; s.charges = charges;
        if (k >= 0) (*base)[(size_t)k] = s; else base->push_back(s);
        return 1;
    }
    if (k < 0) return 0;
    if (op == kOpRemove) { base->erase(base->begin() + k); return 1; }
    if (op == kOpQty)
    {
        if (qty <= 0) base->erase(base->begin() + k); else (*base)[(size_t)k].qty = qty;
        return 1;
    }
    if (op == kOpSplit)
    {
        const int left = (*base)[(size_t)k].qty - qty;
        if (left <= 0) base->erase(base->begin() + k); else (*base)[(size_t)k].qty = left;
        return 1;
    }
    if (op == kOpCharges) { (*base)[(size_t)k].charges = charges; return 1; }
    return 0;
}

/* A CATCH the net has dealt with (sent, or counted uncarried), folded into the baseline so it is never caught twice.
   Idempotent after a send (the send itself already followed the wire through ApplyOp). */
inline void ApplyCatch(std::vector<Slot>* base, const Op& o)
{
    if (o.kind == kOpRemove) { ApplyOp(base, kOpRemove, o.section, o.x, o.y, o.sid, 0, 0.0f); return; }
    if (o.kind == kOpAdd) { ApplyOp(base, kOpAdd, o.section, o.x, o.y, o.sid, o.qtyTo, o.chTo); return; }
    if (o.kind == kOpQty) ApplyOp(base, kOpQty, o.section, o.x, o.y, o.sid, o.qtyTo, 0.0f);
    ApplyOp(base, kOpCharges, o.section, o.x, o.y, o.sid, 0, o.chTo);
}

/* inv2b (user decision 2026-09-26): THE DIRECT STACK-COUNT WRITERS, their pure halves.
   Inventory::takeOneItemOnly 0x749FF0 lowers a source stack of MORE than one by a direct `qty -= 1` (a stack of one leaves through
   the watched removeItem instead). 1 = the survivor's absolute quantity `after` is published as the ordinary op 2; anything else
   (unchanged, a stack of one, a drop that is not exactly one) is not this write and is never guessed at. */
inline int TakeOneLowered(int before, int after)
{
    return (before > 1 && after == before - 1) ? 1 : 0;
}
/* inv2c: Inventory::buyItem 0x749AF0 (an NPC shopper: Task_Shopping 0x337CC0 -> AI::buySomething 0x9A05E0) makes a one-unit
   clone for the buyer and lowers the SELLER's stack of two or more by a direct `qty -= 1`; a stack of one goes whole through the
   watched removeItem, and every refusal puts the unit back (`qty += 1`). `gotClone` = the call returned an object that is not the
   stack itself. 1 = the stack's absolute quantity `after` is published as the ordinary op 2; anything else is never guessed at. */
inline int BuyLowered(int before, int after, int gotClone)
{
    return (gotClone != 0 && TakeOneLowered(before, after) != 0) ? 1 : 0;
}
/* T-608 / T-534 (F1042): AN NPC PURCHASE RUNS ONLY WHERE IT CAN BE PUBLISHED. Inventory::buyItem is the whole purchase (the unit,
   the cats on both sides); a purchase from a box this game does not write cannot be published (the drain drops it and the box
   differs for good), and a copy's purchase belongs to its own game. Returning 0 without running the engine's purchase is the
   engine's own refusal: nothing moves, no money changes.
   NpcBuyBoxClass names the seller: `keyed` = a box this mod can name (a keyed building, linked game); `mine` = its verdict is
   "this game writes it"; `offMainWait` = the verdict is the off-main-thread "owner not readable here" wait (ItBoxVerdict's
   UnreadRung defer); `ownerUnread` = the box's owner class was never read on the main thread. */
/* T-608 (owner decision 971 b): `peerOwned` = another player's counter whose own game writes it (on the main thread: the owner rung
   says held by its owner; off it: the owner class last read is another player's) - the purchase is SENT to that game, which makes
   the sale (kBuyBoxPeerOwner). */
const int kBuyBoxNone = 0, kBuyBoxMine = 1, kBuyBoxNotMine = 2, kBuyBoxUnread = 3, kBuyBoxPlayerWait = 4, kBuyBoxPeerOwner = 5;
inline int NpcBuyBoxClass(int keyed, int mine, int offMainWait, int ownerUnread, int peerOwned = 0)
{
    if (keyed == 0) return kBuyBoxNone;
    if (mine != 0) return kBuyBoxMine;
    if (peerOwned != 0) return kBuyBoxPeerOwner;
    if (offMainWait == 0) return kBuyBoxNotMine;   /* another game writes it, or nobody does now: refused on every game */
    return (ownerUnread != 0) ? kBuyBoxUnread : kBuyBoxPlayerWait;
}
/* kBuyRun: the engine's purchase runs. kBuyRefuseCopy: the buyer is a copy of another game's character. kBuyRefuseNotWriter: the
   box is not this game's to write. kBuyRefuseLearn: refused, and the main thread is asked to read the box's owner class (a
   refused purchase rings nothing that would read it, so without the ask the box would be refused on every game for good).
   kBuyRunPlayerBox: a player-owned box off the main thread - its writer is decided by the owner rung, which reads only on the
   main thread; the purchase runs and the drain decides, as before this gate (counted apart). The mod's own applies always run. */
/* kBuySendOwner (T-608, decision 971 b): the local purchase is refused and the purchase is sent to the counter owner's game. */
const int kBuyRun = 0, kBuyRefuseCopy = 1, kBuyRefuseNotWriter = 2, kBuyRefuseLearn = 3, kBuyRunPlayerBox = 4, kBuySendOwner = 5;
inline int NpcBuyGate(int applying, int copyBuyer, int boxClass)
{
    if (applying != 0) return kBuyRun;
    if (copyBuyer != 0) return kBuyRefuseCopy;
    if (boxClass == kBuyBoxNone || boxClass == kBuyBoxMine) return kBuyRun;
    if (boxClass == kBuyBoxUnread) return kBuyRefuseLearn;
    if (boxClass == kBuyBoxPlayerWait) return kBuyRunPlayerBox;
    if (boxClass == kBuyBoxPeerOwner) return kBuySendOwner;
    return kBuyRefuseNotWriter;
}
inline int NpcBuyRefused(int gate) { return (gate == kBuyRefuseCopy || gate == kBuyRefuseNotWriter || gate == kBuyRefuseLearn || gate == kBuySendOwner) ? 1 : 0; }
/* T-608: ONE VISIT, ONE COUNT. A refused purchase sends the shopper on to another item (AI::buySomething bumps its `bought` before
   the purchase, so one visit makes several tries). A try is a NEW visit unless the same buyer was refused at the same box within
   `windowMs` (wrap-safe ticks). */
inline int NpcBuyNewVisit(int sameBuyer, int sameKey, unsigned int lastMs, unsigned int nowMs, unsigned int windowMs)
{
    if (sameBuyer == 0 || sameKey == 0) return 1;
    return ((unsigned int)(nowMs - lastMs) >= windowMs) ? 1 : 0;
}
/* T-608: ONE PURCHASE IN FLIGHT PER NPC. busy[0..cap) holds the buyers with a purchase sent and not yet answered (0 = a free slot).
   >= 0: admitted into that slot; kNbAdmitSame: this buyer already has one in flight (its other tries are refused quietly);
   kNbAdmitFull: no slot free (refused, counted). */
const int kNbAdmitSame = -1, kNbAdmitFull = -2;
inline int NpcBuyAdmit(const void* const* busy, int cap, const void* buyer)
{
    int freeAt = kNbAdmitFull;
    for (int i = 0; i < cap; ++i)
    {
        if (busy[i] == buyer && buyer != 0) return kNbAdmitSame;
        if (busy[i] == 0 && freeAt < 0) freeAt = i;
    }
    return freeAt;
}
/* T-608: THE BUYING GAME'S MAIN-THREAD CHECK before the request goes. Sent only when the counter resolves here, the link is up,
   the owner rung says the counter's OWNER's game writes it (heldByOwner) and its owner is another player (peerOwned). Anything
   else - owner offline, area not loaded there, no owner resolved - is refused: never a local sale that pays a stand-in. */
/* fold 2 (review M1): the engine's own two checks run HERE, before the owner sells, as Inventory::buyItem runs them before anything
   moves - budgetRead: the NPC's money read (it rides the request as its budget; the owner refuses a unit price above it); roomOk:
   1 the NPC's inventory takes one unit, 0 it does not ("No room"), -1 the item is no longer on this game's copy of the counter. */
const int kNbSend = 0, kNbNoCounter = 1, kNbNoLink = 2, kNbNotOwnerGame = 3, kNbBuyerGone = 4, kNbNoBudget = 5, kNbNoRoom = 6,
          kNbNotOnCounter = 7, kNbReasons = 8;
inline int NpcBuySendDecide(int buyerLive, int counterFound, int linked, int heldByOwner, int peerOwned, int budgetRead = 1, int roomOk = 1)
{
    if (buyerLive == 0) return kNbBuyerGone;
    if (counterFound == 0) return kNbNoCounter;
    if (linked == 0) return kNbNoLink;
    if (heldByOwner == 0 || peerOwned == 0) return kNbNotOwnerGame;
    if (budgetRead == 0) return kNbNoBudget;
    if (roomOk < 0) return kNbNotOnCounter;
    if (roomOk == 0) return kNbNoRoom;
    return kNbSend;
}
/* A refusal storm stays readable: say refusal number `n` (1-based) when it is one of the first `first`, then every `every`th. */
inline int RefusalSay(long long n, long long first, long long every)
{
    if (n <= 0) return 0;
    if (n <= first) return 1;
    return (every > 0 && n % every == 0) ? 1 : 0;
}
/* The per-box re-ask limiter (ItParityTick step 3, which every dropped box change now goes through): 1 = a key last asked at
   `last` (have = 0: never asked) may be asked again at `now`. Millisecond ticks, wrap-safe; it ages out by time alone. */
inline int ReaskDue(int have, unsigned int last, unsigned int now, unsigned int gapMs)
{
    return (have == 0 || (unsigned int)(now - last) >= gapMs) ? 1 : 0;
}
/* Research consume 0x82DA30 replayed over the stacks its two getItem calls returned, in call order (gapB 4a): while need > 0 -
   need < qty: that stack is lowered to qty - need by a direct write (nothing rings) and the consume stops; otherwise the whole
   stack goes through the watched removeItemAutoDestroy and need -= qty. Returns the lowered stack's index (its new quantity in
   *after); -1 no stack was lowered (every one went whole, nothing was fetched, or need was met exactly); -2 the list disagrees
   with the engine's loop (a stack fetched after the lowered one) - never publish on a disagreement. */
inline int ConsumePartial(const int* qty, int n, int need, int* after)
{
    if (qty == 0 || after == 0) return -1;
    for (int i = 0; i < n; ++i)
    {
        if (need <= 0) return -1;
        if (need < qty[i])
        {
            if (i != n - 1) return -2;
            *after = qty[i] - need;
            return i;
        }
        need -= qty[i];
    }
    return -1;
}

/* A hand-back answered with contents: the holder's rows fill in around this game's box, never over it.
   0.4.6 fix (base storage desync): the merge used to count only per record (sid) and lay the holder's rows at the holder's cells
   first, with nothing of this game's laid unless a record's count had changed. An Arrange moves cells and no count, so the holder's
   rows went in as they were and the old layout came back; an item put in before the baseline was read had no count change either and
   was swapped out (the item vanished). Now each record's COUNT is decided first (HandbackMerge: the safety net's baseline;
   HandbackMergeHeld: the moves held during the wait), and the rows are built by HandbackRows:
   - this game's rows go in first, each at its own cell, up to the record's count (a lower count trims this game's last rows);
   - a record's count above what this game has grows this game's first row of it (no second row of the same record because only its
     cells differ), never by more than the holder has of it;
   - a record this game has no row of comes from the holder's rows, first rows first, up to the count - laid at the holder's cell
     when it is free, else at a free one (HandbackLayout, with this game's rows as the fixed set).
   out, in laying order: this game's rows (from 1, index into now), then the holder's (from 0, index into holder), each with its count.
   1 = the merged box differs from the holder's rows; 0 = it is the holder's rows as they are (out is those rows, from 0). */
struct MergeRow { int from; size_t index; int qty; };
/* one row as the merged box would hold it: (section, x, y, record, count), for the "is it the holder's box" compare */
struct MergeKey { std::string section; int x, y; std::string sid; int qty; };
inline bool MergeKeyLess(const MergeKey& a, const MergeKey& b)
{
    const int c = SlotCmp(a.section, a.x, a.y, b.section, b.x, b.y);
    if (c != 0) return c < 0;
    if (a.sid != b.sid) return a.sid < b.sid;
    return a.qty < b.qty;
}
inline MergeKey MergeKeyOf(const Slot& s, int qty)
{
    MergeKey k; k.section = s.section; k.x = s.x; k.y = s.y; k.sid = s.sid; k.qty = qty;
    return k;
}
inline int HandbackRows(const std::vector<Slot>& holder, const std::vector<Slot>& now, const std::map<std::string, long long>& target,
                        std::vector<MergeRow>* out)
{
    out->clear();
    std::map<std::string, long long> left(target), hsum;
    for (size_t i = 0; i < holder.size(); ++i) hsum[holder[i].sid] += holder[i].qty;
    std::map<std::string, size_t> firstOurs;   /* record -> its first row in out */
    for (size_t j = 0; j < now.size(); ++j)
    {
        if (now[j].qty <= 0) continue;
        long long& l = left[now[j].sid];
        if (l <= 0) continue;
        const int g = (l < (long long)now[j].qty) ? (int)l : now[j].qty;
        MergeRow r; r.from = 1; r.index = j; r.qty = g;
        if (firstOurs.find(now[j].sid) == firstOurs.end()) firstOurs[now[j].sid] = out->size();
        out->push_back(r); l -= g;
    }
    for (std::map<std::string, size_t>::const_iterator f = firstOurs.begin(); f != firstOurs.end(); ++f)
    {   /* the holder has more of a record this game has: this game's first row of it grows, by no more than the holder has */
        long long& l = left[f->first];
        if (l <= 0) continue;
        const long long cap = hsum[f->first];
        const long long g = (l < cap) ? l : cap;
        if (g > 0) (*out)[f->second].qty += (int)g;
        l = 0;
    }
    for (size_t i = 0; i < holder.size(); ++i)
    {
        if (holder[i].qty <= 0 || firstOurs.find(holder[i].sid) != firstOurs.end()) continue;
        long long& l = left[holder[i].sid];
        if (l <= 0) continue;
        const int g = (l < (long long)holder[i].qty) ? (int)l : holder[i].qty;
        MergeRow r; r.from = 0; r.index = i; r.qty = g;
        out->push_back(r); l -= g;
    }
    std::vector<MergeKey> mk, hk;
    for (size_t r = 0; r < out->size(); ++r)
    {
        const MergeRow& m = (*out)[r];
        mk.push_back(MergeKeyOf((m.from == 1) ? now[m.index] : holder[m.index], m.qty));
    }
    for (size_t i = 0; i < holder.size(); ++i)
        if (holder[i].qty > 0) hk.push_back(MergeKeyOf(holder[i], holder[i].qty));
    std::sort(mk.begin(), mk.end(), MergeKeyLess);
    std::sort(hk.begin(), hk.end(), MergeKeyLess);
    int same = (mk.size() == hk.size()) ? 1 : 0;
    for (size_t r = 0; same != 0 && r < mk.size(); ++r)
        if (SlotCmp(mk[r].section, mk[r].x, mk[r].y, hk[r].section, hk[r].x, hk[r].y) != 0 || mk[r].sid != hk[r].sid || mk[r].qty != hk[r].qty)
            same = 0;
    if (same == 0) return 1;
    out->clear();
    for (size_t i = 0; i < holder.size(); ++i)
        if (holder[i].qty > 0) { MergeRow r; r.from = 0; r.index = i; r.qty = holder[i].qty; out->push_back(r); }
    return 0;
}
/* A TRUSTED baseline - the safety net's last-announced contents, which the other games have too (a baseline that was already there
   when the hand-back asked; InvNetHoldBase keeps it). Per record, the holder's count plus this game's change since it (now less base),
   never below zero; the rows by HandbackRows. */
inline int HandbackMerge(const std::vector<Slot>& holder, const std::vector<Slot>& base, const std::vector<Slot>& now,
                         std::vector<MergeRow>* out)
{
    std::map<std::string, long long> target;
    for (size_t i = 0; i < holder.size(); ++i) target[holder[i].sid] += holder[i].qty;
    for (size_t j = 0; j < now.size(); ++j) target[now[j].sid] += now[j].qty;
    for (size_t i = 0; i < base.size(); ++i) target[base[i].sid] -= base[i].qty;
    for (std::map<std::string, long long>::iterator t = target.begin(); t != target.end(); ++t)
        if (t->second < 0) t->second = 0;
    return HandbackRows(holder, now, target, out);
}
/* A move this game made on a box while its hand-back waited (the drain's held arm, InvNetHoldMove), as the ring held it, with the
   item's record read where the move itself carried none (a remove or a count change reads no fields). */
struct HeldMove
{
    int op;
    std::string section; int x, y;
    std::string sid;
    int qty, qtyBefore;    /* the message's quantity; op 2: the stack's count before it (0 = not read) */
    HeldMove() : op(0), x(0), y(0), qty(0), qtyBefore(0) {}
};
/* the units of one held move, signed (put in > 0, taken out < 0). 1 = known; 0 = not (no record, no count, op 2 with no count
   before) - the caller does not merge over a box it cannot count. */
inline int HeldUnits(const HeldMove& m, long long* units)
{
    *units = 0;
    if (m.op == kOpCharges) return 1;
    if (m.sid.empty()) return 0;
    if (m.op == kOpAdd) { *units = (m.qty > 0) ? m.qty : 1; return 1; }
    if (m.op == kOpRemove || m.op == kOpSplit) { if (m.qty <= 0) return 0; *units = -(long long)m.qty; return 1; }
    if (m.op == kOpQty) { if (m.qtyBefore <= 0 || m.qty < 0) return 0; *units = (long long)m.qty - m.qtyBefore; return 1; }
    return 0;
}
/* A FRESH baseline - read from the live box when the hand-back began (InvNetHoldBase), so it may already hold a move of this game's
   or already lack one (the move's ring ticket says nothing reliable about which). It is not used for counting: per record, the
   holder's count plus the units of every move this game held during the wait, never below zero; the rows by HandbackRows.
   - an item put in (held op 0) stays, whether or not the baseline read it;
   - an item taken out (a workbench take: held op 1 / 3, or op 2 down) is taken from the holder's count, so the holder's row of it
     is not laid back as a second copy beside the one the taker now carries;
   - an Arrange (no count change) keeps this game's cells;
   - a row this game's copy has and the holder's has not, with no move of this game's behind it, is the holder's removal while this
     game was away (a stale copy): it goes, as it did before this fix.
   -1 = a held move could not be counted (nothing is merged; the caller keeps this game's box). */
inline int HandbackMergeHeld(const std::vector<Slot>& holder, const std::vector<Slot>& now, const std::vector<HeldMove>& held,
                             std::vector<MergeRow>* out)
{
    out->clear();
    std::map<std::string, long long> target;
    for (size_t i = 0; i < holder.size(); ++i) target[holder[i].sid] += holder[i].qty;
    for (size_t k = 0; k < held.size(); ++k)
    {
        long long u = 0;
        if (HeldUnits(held[k], &u) == 0) return -1;
        if (u != 0) target[held[k].sid] += u;
    }
    for (std::map<std::string, long long>::iterator t = target.begin(); t != target.end(); ++t)
        if (t->second < 0) t->second = 0;
    return HandbackRows(holder, now, target, out);
}

/* A move this game made on a box before it saved the box's baseline for a hand-back is already in that baseline; it is taken back
   out here, so the merge and the safety net see it as a move made during the wait. Each op as the drain's ring holds it:
     op 0 ADD     - the row at the cell (same record) leaves the baseline;
     op 1 REMOVE  - the removed stack (record, count) comes back at its cell, which must be free in the baseline;
     op 2 QTY     - the row's count goes back by the change (qtyBefore = the stack's count before it, 0 = not read);
     op 3 SPLIT   - the units taken out go back onto the row;
     op 4 CHARGES - nothing to take back (the merge counts items, not charges).
   1 = taken back; 0 = it could not be (the caller then does not trust the baseline for a merge). */
inline int UnapplyOp(std::vector<Slot>* base, int op, const std::string& section, int x, int y, const std::string& sid, int qty,
                     int qtyBefore)
{
    const int k = FindSlot(*base, section, x, y);
    if (op == kOpAdd)
    {
        if (k < 0 || (*base)[(size_t)k].sid != sid) return 0;
        base->erase(base->begin() + k);
        return 1;
    }
    if (op == kOpRemove)
    {
        if (k >= 0 || sid.empty() || qty <= 0) return 0;
        Slot s; s.section = section; s.x = x; s.y = y; s.sid = sid; s.qty = qty;
        base->push_back(s);
        return 1;
    }
    if (op == kOpQty)
    {
        if (k < 0 || qtyBefore <= 0) return 0;
        const int q = (*base)[(size_t)k].qty - qty + qtyBefore;
        if (q <= 0) return 0;
        (*base)[(size_t)k].qty = q;
        return 1;
    }
    if (op == kOpSplit)
    {
        if (k < 0 || qty <= 0) return 0;
        (*base)[(size_t)k].qty += qty;
        return 1;
    }
    return (op == kOpCharges) ? 1 : 0;
}

/* THE MERGED BOX LAID OUT BEFORE ANYTHING IS REMOVED. secs: the box's sections with their grids (w x h cells); holder: the holder's
   rows at their own cells; ours: this game's rows in laying order, each with its footprint (w x h). The holder's rows go in first
   and must all fit where they are (one layout); each of ours then goes at its own cell when that is free, else at the first free
   cell of its section in the engine's own order (y outer, x inner), and its x,y are set to where it goes.
   1 = the whole set fits; 0 = it does not (a row off its grid, a section the box has not, an overlap among the holder's rows, or
   no free cell for one of ours) - the caller removes nothing. */
struct LaySec { std::string name; int w, h; LaySec() : w(0), h(0) {} };
struct LayItem { std::string section; int x, y, w, h; LayItem() : x(0), y(0), w(0), h(0) {} };
inline int LaySecIndex(const std::vector<LaySec>& secs, const std::string& name)
{
    for (size_t s = 0; s < secs.size(); ++s)
        if (secs[s].name == name) return (int)s;
    return -1;
}
inline int LayFree(const std::vector<char>& g, int gw, int gh, int x, int y, int w, int h)
{
    if (x < 0 || y < 0 || w < 1 || h < 1 || x + w > gw || y + h > gh) return 0;
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i)
            if (g[(size_t)((y + j) * gw + (x + i))] != 0) return 0;
    return 1;
}
inline void LayMark(std::vector<char>* g, int gw, int x, int y, int w, int h)
{
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) (*g)[(size_t)((y + j) * gw + (x + i))] = 1;
}
inline int HandbackLayout(const std::vector<LaySec>& secs, const std::vector<LayItem>& holder, std::vector<LayItem>* ours)
{
    std::vector<std::vector<char> > grid(secs.size());
    for (size_t s = 0; s < secs.size(); ++s)
    {
        if (secs[s].w < 1 || secs[s].h < 1 || secs[s].w > 256 || secs[s].h > 256 || secs[s].w * secs[s].h > 4096) return 0;
        grid[s].assign((size_t)(secs[s].w * secs[s].h), 0);
    }
    for (size_t i = 0; i < holder.size(); ++i)
    {
        const LayItem& it = holder[i];
        const int s = LaySecIndex(secs, it.section);
        if (s < 0) return 0;
        const LaySec& sc = secs[(size_t)s];
        if (LayFree(grid[(size_t)s], sc.w, sc.h, it.x, it.y, it.w, it.h) == 0) return 0;
        LayMark(&grid[(size_t)s], sc.w, it.x, it.y, it.w, it.h);
    }
    for (size_t i = 0; i < ours->size(); ++i)
    {
        LayItem& o = (*ours)[i];
        const int s = LaySecIndex(secs, o.section);
        if (s < 0) return 0;
        const LaySec& sc = secs[(size_t)s];
        int fx = -1, fy = -1;
        if (LayFree(grid[(size_t)s], sc.w, sc.h, o.x, o.y, o.w, o.h) != 0) { fx = o.x; fy = o.y; }
        for (int y = 0; fx < 0 && y < sc.h; ++y)
            for (int x = 0; fx < 0 && x < sc.w; ++x)
                if (LayFree(grid[(size_t)s], sc.w, sc.h, x, y, o.w, o.h) != 0) { fx = x; fy = y; }
        if (fx < 0) return 0;
        o.x = fx; o.y = fy;
        LayMark(&grid[(size_t)s], sc.w, fx, fy, o.w, o.h);
    }
    return 1;
}

/* inventory-048 (Arrange in another player's box snaps back): AN IN-BOX REARRANGEMENT BY A GAME THAT DOES NOT WRITE THE BOX. Kenshi's
   Arrange, a stack merge or split inside the box, a one-tick drag from cell to cell: removes, adds and count changes inside one box,
   none of them through the cursor. Only part of it reaches the writer (a HOLD + LAND per one-tick move; a lone change has no request
   form), so the writer's answer has the old cells, and an ordinary answer went in as a plain swap: the layout came back. These moves
   are journalled per box (HeldMove: section, cell, record, units) and the answer is merged over them:
   - a record one of the moves touched keeps this game's rows at this game's cells;
   - every count is the HOLDER's (a rearrangement changes no count, and this game does not write the box): this game's rows of a
     touched record are trimmed or grown to the holder's units (HandbackRows), never a second copy of a record that only changed cell;
   - a record no move touched is the holder's rows, as a plain swap lays them (the layout moves one only off a cell this game holds);
   - a move whose record could not be named touches nothing (that record is the holder's).
   1 = the merged box differs from the holder's rows; 0 = it is the holder's rows as they are (nothing touched, or the holder already
   has this game's cells). out as HandbackRows (from 1 = index into now, from 0 = index into holder). */
inline int ArrangeMerge(const std::vector<Slot>& holder, const std::vector<Slot>& now, const std::vector<HeldMove>& moves,
                        std::vector<MergeRow>* out, int* touchedRecords = 0)
{
    std::map<std::string, int> touched;
    for (size_t k = 0; k < moves.size(); ++k)
        if (!moves[k].sid.empty() && moves[k].op != kOpCharges) touched[moves[k].sid] = 1;
    if (touchedRecords != 0) *touchedRecords = (int)touched.size();
    std::map<std::string, long long> target;   /* the holder's count of every record */
    for (size_t i = 0; i < holder.size(); ++i) target[holder[i].sid] += holder[i].qty;
    std::vector<Slot> ours(now);   /* same rows, same indexes: an untouched record's rows count 0, so HandbackRows lays the holder's */
    for (size_t j = 0; j < ours.size(); ++j)
        if (touched.find(ours[j].sid) == touched.end()) ours[j].qty = 0;
    return HandbackRows(holder, ours, target, out);
}
/* the records whose journalled units do not sum to zero (or cannot be counted): not a pure rearrangement - units put in from or taken
   to a character (a Shift+Right-Click). They are named in the log; ArrangeMerge still lays the holder's count of them. */
inline int ArrangeUnitsOff(const std::vector<HeldMove>& moves)
{
    std::map<std::string, long long> net;
    std::map<std::string, int> bad;
    for (size_t k = 0; k < moves.size(); ++k)
    {
        if (moves[k].sid.empty() || moves[k].op == kOpCharges) continue;
        long long u = 0;
        if (HeldUnits(moves[k], &u) == 0) bad[moves[k].sid] = 1; else net[moves[k].sid] += u;
    }
    int off = 0;
    for (std::map<std::string, long long>::const_iterator n = net.begin(); n != net.end(); ++n)
        if (n->second != 0 || bad.find(n->first) != bad.end()) ++off;
    for (std::map<std::string, int>::const_iterator b = bad.begin(); b != bad.end(); ++b)
        if (net.find(b->first) == net.end()) ++off;
    return off;
}
/* the journal of a box stands for an answer while it has moves and is not over its cap, and
   - a move of it is sent to the writer and not answered yet (pending): the writer's answers until then may still carry the old cells;
   - or a move of it could not be sent (unsent: no request form, or the batch did not go) and its last move is younger than keepMs
     (wrap-safe ticks): the answers that race it (the re-ask the drop queues, the window's own ask) come inside it.
   Every move sent and answered exact, nothing unsent: the writer's box IS this layout - the journal ends (0), and every later answer
   goes in as it is (it carries this game's cells). */
inline int ArrangeLive(int moves, int over, int pending, int unsent, unsigned int lastAt, unsigned int now, unsigned int keepMs)
{
    if (moves <= 0 || over != 0) return 0;
    if (pending > 0) return 1;
    if (unsent <= 0) return 0;
    return ((unsigned int)(now - lastAt) < keepMs) ? 1 : 0;
}
/* a move the writer refused, or landed off this game's cell (where != exact): its record is the writer's from now on - every journalled
   move naming it leaves the journal, so ArrangeMerge lays the holder's rows of it. The moves removed. */
inline int ArrangeDropRecord(std::vector<HeldMove>* moves, const std::string& sid)
{
    if (sid.empty()) return 0;
    int dropped = 0;
    std::vector<HeldMove> keep;
    for (size_t k = 0; k < moves->size(); ++k) { if ((*moves)[k].sid == sid) ++dropped; else keep.push_back((*moves)[k]); }
    if (dropped != 0) moves->swap(keep);
    return dropped;
}

/* inventory-048 (second pass): THE ARRANGEMENT GOES TO THE WRITER, as the P105 requests a drag already makes - a HOLD of the item at
   its old cell, then a LAND at its new one, inside the same box - never as a publication (only the writer writes the box). One
   drain's in-box changes of one box, in ring order, each with the object it rang on (obj: compared only, never read; 0 = unknown, a
   change on its own). Per object: its first remove (where it was) and its last add (where it is), when those are its first and last
   moves. The moves the writer can be asked:
   - a MOVED object (first a remove, last an add - a one-tick move, however often it went round): its old cell to its new one;
   - a STACK MERGE: a GONE object (only removed) and a count rise on an object still here at the end, onto that stack's last cell,
     how merged - the gone one's record unnamed (a remove reads no fields) or the same, its count the rise, or 0 (drained first);
   - a GONE object and a NEW one (only added) of the same record and count (a re-add of another object): old cell to new cell;
   - a move that ends where it began sends nothing (covered).
   Anything else (a split, a count fall, a lone add or remove - units in from or out to a character, a change whose record is not
   named) has no request form: counted in *unsent, and left to the journal as before.
   out: every placement, then every merge (a merge's target stack may itself be placed by the batch). The caller sends every HOLD
   before any LAND, so a cell another moved item leaves is empty on the writer by the time a LAND names it. Returns out->size(). */
const int kArrSendPlace = 0, kArrSendMerge = 1;
struct ArrangeOp
{
    int op;
    std::string section; int x, y;
    std::string sid;
    int qty, qtyBefore;
    unsigned long long obj;
    ArrangeOp() : op(0), x(0), y(0), qty(0), qtyBefore(0), obj(0) {}
};
struct ArrangeSend
{
    int from;              /* the op the HOLD names: the item's old cell */
    int to;                /* the op that names the LAND's record: the add, or the count rise of a merge */
    int how;               /* kArrSendPlace / kArrSendMerge */
    std::string sid;       /* the record */
    std::string toSection; int toX, toY;
    int units;             /* a placement: the units the WRITER has at the old cell (before any change of this drain); a merge: the rise */
    int fall;              /* a merge: the count change that drained the gone stack to 0 before its remove rang (covered with it); -1 none */
    ArrangeSend() : from(-1), to(-1), how(0), toX(0), toY(0), units(0), fall(-1) {}
};
inline int ArrangeSameCell(const ArrangeOp& a, const ArrangeOp& b) { return (a.section == b.section && a.x == b.x && a.y == b.y) ? 1 : 0; }
/* third pass: the units the WRITER holds of object group g at its old cell (origin a) - none of this drain's changes are on the writer
   yet, so a count change of it before it left (a merge rising onto it, sent as its own merge) is not in them: the first such change's
   count before, else the remove's count, else the add's (b). */
inline int ArrangeWriterUnits(const std::vector<ArrangeOp>& ops, const std::vector<int>& grp, int g, int a, int b)
{
    for (int i = 0; i < a; ++i)
        if (grp[(size_t)i] == g && ops[(size_t)i].op == kOpQty && ops[(size_t)i].qtyBefore > 0) return ops[(size_t)i].qtyBefore;
    if (ops[(size_t)a].qty > 0) return ops[(size_t)a].qty;
    return (b >= 0) ? ops[(size_t)b].qty : 0;
}
/* third pass: the count change of gone object group g (origin a) that drained it to 0 before its remove rang (the engine empties the
   stack it merges away, then removes it at count 0); -1 none. Only a fall to 0 just before the remove: a fall that leaves units is
   units out to somewhere else, no request form. */
inline int ArrangeDrainedBy(const std::vector<ArrangeOp>& ops, const std::vector<int>& grp, int g, int a)
{
    if (ops[(size_t)a].qty > 0) return -1;
    for (int i = a - 1; i >= 0; --i)
    {
        if (grp[(size_t)i] != g) continue;
        if (ops[(size_t)i].op == kOpQty && ops[(size_t)i].qty == 0 && ops[(size_t)i].qtyBefore > 0) return i;
        if (ops[(size_t)i].op != kOpCharges) return -1;
    }
    return -1;
}
/* third pass: a merge's gone stack in the JOURNAL, its units counted once. Its remove takes off what left its cell (units, the rise it
   fed) when it rang at count 0; a fall to 0 that drained it first (fallAt) is folded into that remove - its count change becomes 0 -
   so the record's units sum as the merge's (before: a remove at 0 read as units unknown, or the fall and the remove both took them
   off). removeAt / fallAt index moves, -1 none; a remove that has its count is left as it is. */
inline void ArrangeMergeUnitsOnce(std::vector<HeldMove>* moves, int removeAt, int fallAt, int units)
{
    if (removeAt < 0 || (size_t)removeAt >= moves->size() || units <= 0) return;
    HeldMove& r = (*moves)[(size_t)removeAt];
    if (r.op != kOpRemove || r.qty > 0) return;
    r.qty = units;
    if (fallAt >= 0 && (size_t)fallAt < moves->size())
    {
        HeldMove& f = (*moves)[(size_t)fallAt];
        if (f.op == kOpQty && f.qty == 0 && f.qtyBefore > 0) f.qty = f.qtyBefore;
    }
}
/* every add / remove of object group g is covered (sent, or a move that ends where it began) */
inline void ArrangeCover(const std::vector<ArrangeOp>& ops, const std::vector<int>& grp, int g, std::vector<int>* covered)
{
    for (size_t i = 0; i < ops.size(); ++i)
        if (grp[i] == g && (ops[i].op == kOpAdd || ops[i].op == kOpRemove)) (*covered)[i] = 1;
}
inline int ArrangeSends(const std::vector<ArrangeOp>& ops, std::vector<ArrangeSend>* out, int* unsent)
{
    out->clear();
    *unsent = 0;
    const int n = (int)ops.size();
    std::vector<int> grp((size_t)n, -1), covered((size_t)n, 0);
    std::map<unsigned long long, int> byObj;
    int groups = 0;
    for (int i = 0; i < n; ++i)
    {
        if (ops[(size_t)i].obj != 0)
        {
            std::map<unsigned long long, int>::const_iterator f = byObj.find(ops[(size_t)i].obj);
            if (f != byObj.end()) { grp[(size_t)i] = f->second; continue; }
            byObj[ops[(size_t)i].obj] = groups;
        }
        grp[(size_t)i] = groups++;
    }
    std::vector<int> firstMv((size_t)groups, -1), lastMv((size_t)groups, -1), origin((size_t)groups, -1), last((size_t)groups, -1), usedG((size_t)groups, 0);
    for (int i = 0; i < n; ++i)
    {
        const int o = ops[(size_t)i].op;
        if (o != kOpAdd && o != kOpRemove) continue;
        const size_t g = (size_t)grp[(size_t)i];
        if (firstMv[g] < 0) firstMv[g] = i;
        lastMv[g] = i;
    }
    for (int g = 0; g < groups; ++g)
    {
        if (firstMv[(size_t)g] >= 0 && ops[(size_t)firstMv[(size_t)g]].op == kOpRemove) origin[(size_t)g] = firstMv[(size_t)g];
        if (lastMv[(size_t)g] >= 0 && ops[(size_t)lastMv[(size_t)g]].op == kOpAdd) last[(size_t)g] = lastMv[(size_t)g];
    }
    std::vector<ArrangeSend> places, merges;
    /* 1. moved objects */
    for (int g = 0; g < groups; ++g)
    {
        const int a = origin[(size_t)g], b = last[(size_t)g];
        if (a < 0 || b < 0) continue;
        const std::string& sid = !ops[(size_t)b].sid.empty() ? ops[(size_t)b].sid : ops[(size_t)a].sid;
        if (ArrangeSameCell(ops[(size_t)a], ops[(size_t)b]) == 0 && sid.empty()) continue;   /* no record named: not sent */
        usedG[(size_t)g] = 1;
        ArrangeCover(ops, grp, g, &covered);
        if (ArrangeSameCell(ops[(size_t)a], ops[(size_t)b]) != 0) continue;
        ArrangeSend s;
        s.from = a; s.to = b; s.how = kArrSendPlace; s.sid = sid;
        s.toSection = ops[(size_t)b].section; s.toX = ops[(size_t)b].x; s.toY = ops[(size_t)b].y;
        s.units = ArrangeWriterUnits(ops, grp, g, a, b);   /* third pass: not the add's count - a rise before it is its own merge */
        places.push_back(s);
    }
    /* 2. stack merges: a count rise on an object here at the end, fed by a gone object - its exact count first (its remove's, or the
       count a fall to 0 just before its remove took off it), then one of unknown count (a remove at 0 with no fall seen). A fall that
       drained it is covered with it: its units are the merge's, counted once (the remove at 0 counts none). */
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < n; ++i)
        {
            const ArrangeOp& q = ops[(size_t)i];
            if (covered[(size_t)i] != 0 || q.op != kOpQty || q.qtyBefore <= 0 || q.qty <= q.qtyBefore) continue;
            const int tg = grp[(size_t)i];
            if (lastMv[(size_t)tg] >= 0 && last[(size_t)tg] < 0) continue;   /* the stack itself is gone at the end */
            const int at = (last[(size_t)tg] >= 0) ? last[(size_t)tg] : i;   /* the stack's last cell */
            const std::string& sid = !q.sid.empty() ? q.sid : ops[(size_t)at].sid;
            if (sid.empty()) continue;
            const int d = q.qty - q.qtyBefore;
            for (int g = 0; g < groups; ++g)
            {
                const int a = origin[(size_t)g];
                if (g == tg || usedG[(size_t)g] != 0 || a < 0 || last[(size_t)g] >= 0) continue;
                const ArrangeOp& r = ops[(size_t)a];
                if (!r.sid.empty() && r.sid != sid) continue;
                const int fall = ArrangeDrainedBy(ops, grp, g, a);
                const int u = (r.qty > 0) ? r.qty : (fall >= 0 ? ops[(size_t)fall].qtyBefore : 0);
                if (pass == 0 ? (u != d) : (u != 0)) continue;
                usedG[(size_t)g] = 1;
                ArrangeCover(ops, grp, g, &covered);
                if (fall >= 0) covered[(size_t)fall] = 1;
                covered[(size_t)i] = 1;
                ArrangeSend s;
                s.from = a; s.to = i; s.how = kArrSendMerge; s.sid = sid; s.fall = fall;
                s.toSection = ops[(size_t)at].section; s.toX = ops[(size_t)at].x; s.toY = ops[(size_t)at].y; s.units = d;
                merges.push_back(s);
                break;
            }
        }
    /* 3. a gone object and a new one: the same record (or the gone one unnamed) and the same count */
    for (int g = 0; g < groups; ++g)
    {
        const int a = origin[(size_t)g];
        if (usedG[(size_t)g] != 0 || a < 0 || last[(size_t)g] >= 0) continue;
        for (int h = 0; h < groups; ++h)
        {
            const int b = last[(size_t)h];
            if (h == g || usedG[(size_t)h] != 0 || b < 0 || origin[(size_t)h] >= 0) continue;
            if (ops[(size_t)b].sid.empty() || ops[(size_t)b].qty != ops[(size_t)a].qty) continue;
            if (!ops[(size_t)a].sid.empty() && ops[(size_t)a].sid != ops[(size_t)b].sid) continue;
            usedG[(size_t)g] = 1; usedG[(size_t)h] = 1;
            ArrangeCover(ops, grp, g, &covered); ArrangeCover(ops, grp, h, &covered);
            if (ArrangeSameCell(ops[(size_t)a], ops[(size_t)b]) == 0)
            {
                ArrangeSend s;
                s.from = a; s.to = b; s.how = kArrSendPlace; s.sid = ops[(size_t)b].sid;
                s.toSection = ops[(size_t)b].section; s.toX = ops[(size_t)b].x; s.toY = ops[(size_t)b].y; s.units = ops[(size_t)b].qty;
                places.push_back(s);
            }
            break;
        }
    }
    for (int i = 0; i < n; ++i)
        if (covered[(size_t)i] == 0 && ops[(size_t)i].op != kOpCharges) ++*unsent;   /* a charges change moves nothing */
    *out = places;
    out->insert(out->end(), merges.begin(), merges.end());
    return (int)out->size();
}
/* an ordinary answer (not a hand-back's, not the stored record's own apply, not a pull, no rows owed to the safety net - each has its
   own merge or bookkeeping) is merged over the box's live journal. 1 = merge; 0 = the answer's road as before. */
inline int ArrangeApplies(int handbackWaiting, int boxApplyMerge, int pullLive, int netOwed, int journalLive)
{
    if (handbackWaiting != 0 || boxApplyMerge != 0 || pullLive != 0 || netOwed != 0) return 0;
    return (journalLive != 0) ? 1 : 0;
}

}   /* namespace coopinv */

#endif
