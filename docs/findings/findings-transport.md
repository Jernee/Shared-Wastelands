# Transport / protocol / timing findings — Shared-Wastelands Kenshi co-op mod

Evidence base: `b678fa8` ("Shared Wastelands 0.4.5"). All line references are to files under
`src/`. Every claim below was read out of the code; where a comment contradicts the code the
comment is called out in §9.

Scope: `coop-plugin/net/session.cpp`, `net/enet_transport.cpp`, `net/steam_transport.cpp`,
`net/transport.h`, `common/sendbound.h`, `common/sendbundle.h`, `common/netthrottle.h`,
`common/clockmath.h`, `common/linkkeep.h`, `common/aoi.h`, `common/aoifilter.h`,
plus the send/receive paths the session layer delegates to (`coop-plugin/replicate.cpp`,
`common/followplay.h`, `common/liverelay.h`, `coop-store/store_main.cpp`,
`third_party/enet/protocol.c`).

### Verification status (read this before quoting a number)

**Verified by reading code** — every `file:line` citation, every constant quoted, the channel
and lane assignment of each message, the two-channel/one-peer ENet host setup, the MTU and
bundle budget, the `NetFull` / budget gate ordering, and the stamp/offset arithmetic.

**Inferred (arithmetic or logical consequence, not observed in a run)** — mark these if they
travel further:

* all drain times in §1.3(b) and §7 (they follow from `65536 / RTT` and from `kNetBytesMax`,
  assuming one `Poll` per frame and no loss);
* "MOVE goes silent then bursts" — the mechanism is verified (`NetFull` → `Put` → newest-per-uid
  coalescing), the visible cadence is inferred;
* the phantom-swing sequence in §6.2 — each step is a verified code path, the composition is
  inferred;
* the `StampUnwrapMs` process-restart wedge (§4.3) and the `fClkOff = 0` step (§4.5) — code
  paths verified, consequences reasoned, not reproduced;
* that a >1 MB message actually occurs on a **session** link (CLOTHING / PARITY_BOX / XFER are
  the candidates; RECORD is notebook-only, `transport.h:64-66`).
* the ~1 000 packets/s figure in §3.2 — `owned characters × 9.83 Hz`, arithmetic.

**Not examined** (out of the time box, and named so nobody assumes coverage): the world
server's own queue drain and per-game link budget in `store_main.cpp` beyond `OnLive`'s lane
preservation; `relaysplit.h`'s Steam piece scheduling; `aoi.h`'s ledger (it is measurement
only, `aoi.h:1-40`, and does not gate delivery — the gate is `aoifilter.h`'s `ForwardDecide`).

---

## 1. Channel and reliability assignment, and head-of-line risk

### 1.1 There are exactly two channels, and they are global, not per-feature

`transport.h:336-340`:

```c
enum Channel
{
    CH_RELIABLE   = 0,
    CH_UNRELIABLE = 1
};
```

Both backends get two channels and no more:

* ENet host, host side — `enet_transport.cpp:197`:
  `host_ = enet_host_create(&addr, 1, 2, 0, 0);` (peer limit **1**, channel limit **2**,
  incoming/outgoing bandwidth **0 = unlimited**). Client side is identical at
  `enet_transport.cpp:217`.
* The world server — `coop-store/store_main.cpp:20421`:
  `enet_host_create(&addr, kMaxConnected + kRefuseSeats, 2, 0, 0)`.

Steam has no channels at all; ordering is a property of the send flag
(`steam_transport.cpp:176-177`):

```c
const int kSendUnreliableNoNagle = 1;   /* Unreliable 0 | NoNagle 1 */
const int kSendReliableNoNagle = 9;     /* Reliable 8 | NoNagle 1 */
```

### 1.2 What each message actually uses

| Message | Lane | Payload | Where |
|---|---|---|---|
| MOVE | `CH_UNRELIABLE` | 40 B | `session.cpp:3136` |
| MOVESTOP | `CH_RELIABLE` | 20 B | `session.cpp:3147` |
| SWING | `CH_RELIABLE` | 8 B + move name | `session.cpp:2976` |
| SWING_END | `CH_RELIABLE` | — | `session.cpp:2984` |
| HIT | `CH_RELIABLE` | 47 B + n×parts×4 + blow | `session.cpp:1685` |
| COMBATMODE | `CH_RELIABLE` | 12 B | `session.cpp:2071` |
| FIGHT_CHOICE / BLOCK_PICK / SHOT_FIRED / HAND | `CH_RELIABLE` | small | `session.cpp:2988-3040` |
| STATE | unreliable *unless* a transition | up to ~1 KB | `session.cpp:2047-2058` |

The ENet flag chosen for the unreliable lane is **UNSEQUENCED**, not plain unreliable
(`enet_transport.cpp:413-415`, repeated at `:516`):

```c
const enet_uint32 flags = (ch == CH_RELIABLE)
    ? ENET_PACKET_FLAG_RELIABLE
    : ENET_PACKET_FLAG_UNSEQUENCED;   // MOVE is latest-wins; ordering costs latency
```

That is the right call for MOVE latency and it is what makes the MOVE/MOVESTOP pair need
something else (timestamps — see §5). Note what it does **not** buy: an unsequenced packet
is emitted the moment ENet reaches it in the queue, with no regard for what reliable
sequence number has been delivered, so **MOVE and every reliable message on the same link
can cross in either direction on the wire** (§7).

### 1.3 Head-of-line blocking: three separate mechanisms

**(a) ENet's reliable window — a hard 64 KB per round trip.**
No bandwidth is ever set (`enet_transport.cpp:197,217` pass `0, 0`), so `host.c:217` takes
the maximum:

```c
if (host->outgoingBandwidth == 0)
    currentPeer->windowSize = ENET_PROTOCOL_MAXIMUM_WINDOW_SIZE;
```

`include/enet/protocol.h:16`: `ENET_PROTOCOL_MAXIMUM_WINDOW_SIZE = 65536`. And
`protocol.c:1470` scales it by the throttle:

```c
enet_uint32 windowSize = (peer->packetThrottle * peer->windowSize) / ENET_PEER_PACKET_THROTTLE_SCALE;
if (peer->reliableDataInTransit + outgoingCommand->fragmentLength > ENET_MAX(windowSize, peer->mtu))
```

So the reliable ceiling of **every** link is 65 536 bytes per RTT:

| RTT | reliable ceiling |
|---|---|
| 40 ms | 1.6 MB/s |
| 80 ms | 800 KB/s |
| 150 ms | 427 KB/s |
| 250 ms | 256 KB/s |

That ceiling is shared by SWING, HIT, COMBATMODE, MOVESTOP, SPAWN, CONTEXT, ITEM_*, ROSTER,
PARITY_*, RECORD and every zone record piece, on channel 0, in FIFO order.

**(b) The mod's own `kNetBytesMax = 1 MB` / `kNetCountMax = 1024` gate — and the 16 KB
budget floor that is supposed to keep it from ever firing.**

`sendbound.h:55-56`:

```c
const long long kNetCountMax = 1024;              /* packets in one link's network queue */
const long long kNetBytesMax = 1024LL * 1024;     /* bytes in one link's network queue */
```

`NetFull` is consulted *before* anything else on both the direct path and the live-first path:

* `sendbound.h:302` — `if (NetFull(netCount, netBytes)) return false;` (Direct)
* `sendbound.h:937` — `if (!any && NetFull(netCount, netBytes)) return false;` (TakeLiveFirst)

Note that `TakeLiveFirst` checks `NetFull` **before** it looks at the unreliable list
(`sendbound.h:937-938`), so when the gate is true even MOVE stops — the "unreliable goes
first" rule does not get a chance to apply.

`NetBytes()` includes packets **sent but not yet acknowledged** — the code says so itself
(`enet_transport.cpp:569-574`): *"NetBytes() (the budget's count) also holds packets sent
and not yet acknowledged"*. A reliable packet leaves `netq_` only in the free callback
(`enet_transport.cpp:54-57`), i.e. at ACK time.

**When it fires.** On the world-server link, live-first mode meters records against a budget
so this gate is normally kept shut (`sendbound.h:312` cuts REST pieces to the room left):

```c
return m_count == 0 && netBytes < m_budget && (!livefirst::CutsInto(whole) || it.type == livefirst::kMsgChunk);
```

`m_budget` comes from `Rate::BudgetLowest()` (`enet_transport.cpp:566-567`) and is
`rate × (lowest RTT + 0.100 s)` clamped to **`kBudgetMin = 16384` … `kBudgetMax = 1048576`**
(`livefirst.h:55-57`, `:488-496`). So on that link ENet holds ≤ 1 MB and usually far less:
`NetFull` is a ceiling that is only touched if the measured rate is high enough to clamp.

On the **session link** there is no live-first mode (`SetLiveFirst(true)` is called only from
`SetStoreLink`, `enet_transport.cpp:720`) and no budget (`m_budget` is only ever written by
`SetBudget`, from `LfTick`). `Take` there is `NetFull`-only (`sendbound.h:501-507`). So a
large reliable message — CLOTHING with a full garment bag, PARITY_BOX, XFER, ROSTER chunks,
RAID_LEND — is handed to ENet as fast as ENet accepts it, and once 1 MB of it is in flight
**every message including MOVE goes to `Put` and waits** until ACKs bring the queue back
under 1 MB. Because MOVE coalesces newest-per-uid (`sendbound.h:18-22`), the visible effect is
a MOVE blackout followed by a burst of one MOVE per character.

The arithmetic that makes this expensive is the 64 KB window from (a):

| message | ENet wire fragments @1364 B | drain time @80 ms RTT (64 KB window) |
|---|---|---|
| 100 KB | 76 | 0.13 s |
| 1 MB | 768 | **1.28 s** |
| 2.6 MB | 1 998 | **3.33 s** |
| 6 MB | 4 612 | **7.68 s** |

(The `kNetCountMax` arm counts *handed frames*; a record over 32 KB is handed in
`kChunkBytes = 32768` pieces — `livefirst.h:52` — so 1 024 of them is ~32 MB and that arm
almost never trips. The **byte** arm is the binding one.)

**And the opposite failure, which is the one actually shipping.** `kBudgetMin = 16384`
(`livefirst.h:55`) is a quarter of ENet's 64 KB window. When the rate estimator has no
measurement yet (`m_rate = 0.0` at `livefirst.h:416`), `BudgetOf` returns 0 and clamps to
**16 KB**, so the record road is deliberately run at 16 KB per RTT: a 2.6 MB record then
needs 166 round trips — **13 s at 80 ms** — before the game has the area it asked for. The
comment at `livefirst.h:404` records the same number from a real run: *"the budget sat at
kBudgetMin and live updates waited ~2 s behind the introductions."* Nothing is broken here;
it is the design choosing a very small number for a link that also carries MOVEs.

The record sizes are not hypothetical: the code names 108 843 B (`sendbound.h:171`),
"2.6 MB zone record" (`sendbound.h:12`), "two pieces of a 6 MB record"
(`steam_transport.cpp:314`).

**(c) Steam: one strictly ordered reliable stream per connection.**
`steam_transport.cpp:24-27` states the mechanism and its consequence:

> *"Steam sends a link's reliable messages strictly in the order it took them, so a live
> message (a movement, a swing) handed to Steam waited behind every byte of an area record
> or a save handed before it - up to the 4 MB buffer."*

`kSendBufferBytes = 4194304` (`steam_transport.cpp:314`). Steam's reliable lane has no
per-channel escape hatch at all, so SWING/HIT behind a record is worse there than on ENet.
Live-first (`sendbound.h:237-277`) was added for the world-server links only; a direct Steam
session link has no such split.

**(d) What *is* protected.** ENet itself does not block unsequenced commands behind a full
reliable window: `protocol.c:1472-1477` does `continue` (skip this reliable command) rather
than `break`, so later commands in the list are still considered. And `sendbound.h:303`
(`return m_count == 0`) only gates *reliable* sends behind the waiting line; the unreliable
branch falls through to a direct send. So on a healthy link MOVE genuinely does pass a
queued reliable message. The blackout in (b) is the mod's bound, not ENet's.

---

## 2. Actual send rates, and how frame-rate dependent they are

`replicate.cpp:123`:

```c
const long long kSendEveryTicks = 12;
```

`replicate.cpp:6835` `++g_tick;` at the top of `ReplicateTick`, and `replicate.cpp:6880`:

```c
if (g_tick % kSendEveryTicks != 0) return;
```

`ReplicateTick` is called **once per rendered frame** from the main-thread pump
(`command_channel.cpp:619`, `coop::ReplicateTick();   // drives puppets every frame; sends on
its own cadence`). The comment at `replicate.cpp:119-122` assumes 118 fps:

> *"The in-game pump is frame-locked at ~118/s (F071 ...), so every 12th tick is ~10 Hz"*

Measured equivalents:

| fps | MOVE rate | sample interval | playback delay `clamp(2×Δ, 0.15, 0.30)` |
|---|---|---|---|
| 118 | 9.83 Hz | 0.102 s | 0.203 s |
| 60 | 5.0 Hz | 0.200 s | 0.300 s (clamped) |
| 45 | 3.75 Hz | 0.267 s | **0.300 s < interval** |
| 30 | 2.5 Hz | 0.400 s | **0.300 s < interval** |
| 20 | 1.67 Hz | 0.600 s | **0.300 s < interval** |

Two consequences that are not commented anywhere in the code:

1. **The send rate is a pure function of frame rate.** A player at 30 fps streams at 2.5 Hz —
   a quarter of the design rate — while their opponent at 118 fps still receives with a
   0.30 s delay budget. The two players' worlds are sampled at different rates and neither
   side knows it (the receiver measures the interval, `followplay.h:228-235`, but only to
   pick the delay, capped at 0.30 s).
2. **Below ~40 fps the playback delay is shorter than one sample interval.**
   `kDelayMaxSec = 0.30` (`followplay.h:60`) caps `kDelayIntervals × interval`
   (`followplay.h:61`, `kDelayIntervals = 2.0`). When the interval exceeds the delay, the
   replay target sits *between the newest sample and the next one that has not arrived*, so
   the drive extrapolates for `kExtrapMaxSec = 0.05` (`followplay.h:62`) and then **holds**,
   every cycle. At 30 fps that is a 0.4 s cadence of "move 0.05 s, freeze 0.35 s". The
   `kTrackLen = 16` buffer (`followplay.h:57`, described as "~0.1 s" reports = 1.6 s) is
   9.6 s at 20 fps, i.e. the buffer is sized for a frame rate that is not guaranteed.

Also note MOVE is sent for **every owned character every 12th frame regardless of whether it
moved** (`replicate.cpp:6895-6932` walks the whole mirror; there is no motion test). At
9.83 Hz with a 5-byte header that is `45 × 9.83 = 442 B/s` per character, ~65 KB/s for a
147-character world (`replicate.cpp:216` names that case).

The stop path is different and correctly event-driven: `FollowOwnerStopFrame`
(`replicate.cpp:6200-6236`) runs **every frame** and sends MOVESTOP only when
`followplay::OwnerStopDue` fires, i.e. engine moving flag 0 and `kStopStillFrames = 2`
(`followplay.h:78`). So MOVESTOP has sub-frame latency while MOVE has 12-frame granularity —
an asymmetry that matters for §7.

---

## 3. Message size, bundling, MTU — and whether a big reliable message delays MOVE

### 3.1 MTU

ENet default: `include/enet/enet.h:216` `ENET_HOST_DEFAULT_MTU = 1392`; `host.c:85`
`host->mtu = ENET_HOST_DEFAULT_MTU;`. Nothing in the mod raises it.

Bundle budget (`sendbundle.h:57-62`):

```c
inline size_t Budget(unsigned int mtu, bool checksum)
{
    ...
    return (size_t)mtu - kEnetProtocolHeader - kEnetSendFragment - (checksum ? kEnetChecksum : 0);
}
```

with `kEnetProtocolHeader = 4`, `kEnetSendFragment = 24` (`sendbundle.h:51-53`) ⇒ **1364 B**
on a 1392 MTU. The frame header is `kHeaderBytes = 5` (`enet_transport.cpp:40`), so a MOVE
is **45 bytes on the wire**.

### 3.2 Bundling

Bundling exists (`sendbundle.h`, M13) but `SetBundling` refuses to turn it on unless the
link is the **world-server** link (`enet_transport.cpp:686`):

```c
const bool want = on && liveDir_ == coopsb::kDirUp && host_ != 0 && peer_ != 0 && state_ == LINK_UP;
```

`transport.h:470-473` says the same: *"A no-op ... for the session link."* So the direct
game-to-game session link sends **one ENet packet per message**. A 10 Hz MOVE from a
100-character world is 100 packets per 100 ms on channel 1 — 1 000 small packets/s, each
carrying a 45-byte frame inside a 1 392-byte-capable datagram, plus one ACK-less unsequenced
command header each. Bundling would help here and is explicitly not enabled.

### 3.3 Fragmentation

`sendbundle.h:31-34` names the trap:

> *"Split, an UNRELIABLE packet is sent as RELIABLE fragments (enet_peer_send, peer.c -
> neither program sets ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT): it would join the guaranteed
> stream and could be held up behind it."*

MOVE at 45 B never fragments, so this only bites the few unreliable messages that can exceed
1364 B — STATE (up to ~1 KB plus pose/limbs blocks, `session.cpp:2044`), which *can* cross
the threshold on a limb-heavy character. When it does, an "unreliable" STATE becomes a
reliable fragment run on channel 0 and is suddenly subject to §1.3(a).

### 3.4 Does a large reliable message delay MOVE?

Three answers, and they disagree:

* **ENet itself: no.** As above, `protocol.c:1472-1477` skips a window-blocked reliable
  command and keeps scanning, and `sendbound.h:303` only gates reliable sends behind the
  waiting line. The comment at `sendbound.h:12-15` — *"a large reliable message (a 2.6 MB
  zone record) waiting here no longer freezes other players' characters"* — is true of the
  *waiting line*.
* **The mod's bound: yes, on the session link.** `NetFull` (§1.3b) is a byte/packet gate
  evaluated before both `Direct` and `Take`, and it counts unacknowledged bytes. On the
  world-server link the live-first budget keeps ENet under 1 MB by construction, so the gate
  is a ceiling there; on the **session link** there is no budget (`Take`, `sendbound.h:501-507`,
  checks `NetFull` only), so a ≥1 MB message makes it true for the whole drain and MOVE
  stops with it.
* **Bandwidth: yes, always.** A 1392 MTU carries one 1364-byte fragment per datagram, and
  `protocol.c:1484-1492` `break`s out of the command loop when the datagram has no room —
  so while a record is going out, each service call spends its datagram on a fragment. MOVE
  goes in the *next* datagram, which is one service call later. At one `Poll` per frame this
  is sub-frame; if the frame rate drops, it is not.

The honest summary: **a big reliable message does not head-of-line-block MOVE at the ENet
API, and the live-first budget keeps it from doing so on the world link; on the session link
the `NetFull` gate does block MOVE for the message's whole drain window, and on every link it
competes for the same 64 KB/RTT ceiling. The budget's 16 KB floor then makes the world link
slow rather than blocking — see §1.3(b).**

---

## 4. Clock synchronisation and timestamps

### 4.1 `clockmath.h` is not this clock

`clockmath.h` is the **in-game day/hour clock** (`day + hours`, `ClockDecide`,
`ClockTuning`, seed windows, 7-day/24-hour bounds — `clockmath.h:42-57`, `:60-76`). It has
nothing to do with network timing, is never called from `session.cpp` or the transports, and
does **not** provide the wrap-safe millisecond arithmetic the wire timestamps use. The wire
clock is a private reimplementation in `followplay.h`. Two clocks, one of them unnamed in the
design documents — a maintenance hazard on its own.

### 4.2 The wire stamp

`replicate.cpp:5365-5370`:

```c
// The owner's clock on the wire: NowSeconds in whole milliseconds, kept to 32 bits (the copy unwraps it, followplay).
static unsigned int FollowStampMs(double sec)
{
    if (!(sec > 0.0)) return 0u;
    return (unsigned int)((unsigned long long)(sec * 1000.0) & 0xFFFFFFFFull);
}
```

`NowSeconds()` is `QueryPerformanceCounter / QueryPerformanceFrequency`
(`replicate.cpp:190-202`) — **seconds since this process started**, not wall time and not a
shared epoch. So the stamp:

* wraps every 2³² ms = **49.7 days of process uptime**;
* has a different origin on every machine (by design — the offset absorbs it);
* is the same clock used for the *receiver's* arrival time (`NowSeconds()` again,
  `replicate.cpp:5192`), which is what makes the offset estimator meaningful.

Only **MOVE** (`session.cpp:3124`, byte 36) and **MOVESTOP** (`session.cpp:3145`, byte 16)
carry a stamp. SWING, SWING_END, HIT, COMBATMODE, FIGHT_CHOICE, BLOCK_PICK, HAND carry
**none**.

### 4.3 Wrap unwrap

`followplay.h:241-253`:

```c
inline double StampUnwrapMs(ClockOff* c, unsigned int stamp)
{
    const double kWrap = 4294967296.0;
    double v = (double)stamp;
    if (c->haveStamp)
    {
        const double cycles = (double)(long long)(c->lastMs / kWrap);
        v = cycles * kWrap + (double)stamp;
        if (v < c->lastMs - kWrap * 0.5) v += kWrap;
        else if (v > c->lastMs + kWrap * 0.5) v -= kWrap;
    }
    if (!c->haveStamp || v > c->lastMs) c->lastMs = v;
    c->haveStamp = true;
    return v;
}
```

The half-wrap comparison is the standard trick, and with `lastMs` never decreasing it is
correct **provided consecutive stamps are less than 24.85 days apart**. A character that
receives no MOVE for longer than half a wrap (impossible in practice) or an owner whose
process restarts (the stamp resets to ~0) both break it. The process-restart case is real:
`ClockReset` is called on owner-slot change (`replicate.cpp:5841`, `:5190`), not on the
owner's process restart, and a restarted owner re-uses the same slot. `lastMs` would then be
~10⁹ and the new stamps ~0; the `v < lastMs - kWrap*0.5` arm does not fire (the gap is only
a few days, not half a wrap), so `v` stays small, `Track::Push` sees `s.t < nw.t`
(`followplay.h:129`) and **drops every MOVE from the new process forever** until
`lastMs` is rebuilt.

### 4.4 Offset estimation — min of two 2.5 s buckets

`followplay.h:258-272`:

```c
inline double ClockOffsetUpdate(ClockOff* c, double arrival, double ownerT)
{
    const double gap = arrival - ownerT;
    ...
    if (!c->have) { c->have = true; c->curMin = gap; c->prevMin = gap; c->bucketAt = arrival; }
    else if (arrival - c->bucketAt >= kClockWindowSec * 0.5 || arrival < c->bucketAt)
    {
        c->prevMin = c->curMin; c->curMin = gap; c->bucketAt = arrival;
    }
    else if (gap < c->curMin) c->curMin = gap;
    return c->curMin < c->prevMin ? c->curMin : c->prevMin;
}
```

`kClockWindowSec = 5.0` (`followplay.h:63`), so the buckets are 2.5 s and the returned offset
is `min(curMin, prevMin)` over up to 5 s.

Properties that matter:

1. **It is a one-way-delay estimator, not a clock sync.** `PING`/`PONG` cannot help: they
   count *frames*, not milliseconds — `session.cpp:593-599`: *"Frames elapsed, NOT
   milliseconds (F071): ... the round trip cannot resolve finer than one tick"*. So there is
   no RTT-based offset and no way to cancel path asymmetry. A route change that makes the
   downstream slower and the upstream faster biases the offset by half the asymmetry,
   permanently, until a lower `gap` sample happens to arrive.
2. **The estimate is non-monotone with no slew limit.** When the bucket rotates, `prevMin`
   replaces the old pair, and the returned value can move *either way* by the whole jitter
   spread in one step. A step in `offset` is a step in `ownerTimeNow = arrival - offset`,
   which is a step in the replay target, which the drive converts into a jump. Nothing
   clamps that rate. `ClockReset` (`followplay.h:239`) is the only discontinuity handler and
   it is only called on owner-slot change.
3. **A single unusually-fast sample poisons 5 s.** Because the estimator is a minimum, one
   packet that takes the short path sets `curMin` low; `ownerTimeNow` is then *later* than
   truth for the life of the bucket, so the copy aims **ahead** of the owner's true position
   by the jitter amplitude — then the "never past" halt (`followplay.h:284-290`,
   `NeverPastHalt`) and the arrival deadband clamp it back. That is textbook rubberbanding.
4. **There is no timeout.** After a 5 s silence the offset is stale by whatever the path did
   in between; the first packet back is measured against the old `curMin` and the jump is
   applied immediately.

### 4.5 What the receiver does with the stamp

`ApplyRemoteMove` (`replicate.cpp:5192-5205`):

```c
if (stamped)
{
    followplay::ClockOff* ck = FollowClockOf(uid, p);
    ownerT = followplay::StampUnwrapMs(ck, stampMs) / 1000.0;
    p.fClkOff = followplay::ClockOffsetUpdate(ck, now, ownerT);
}
else p.fClkOff = 0.0;
...
const int order = followplay::MoveVsStop(p.stopHeld, p.stopT, ownerT, moving, x, z, p.stopX, p.stopZ);
if (order == followplay::kMoveStale) { ++g_followStaleMoveDropped; return; }
```

Note `else p.fClkOff = 0.0;` — **an unstamped MOVE (any peer one protocol behind, or any
MOVE that lost its trailing 4 bytes) sets the clock offset to zero.** That makes
`ownerTimeNow = arrival`, i.e. the copy believes the owner is exactly as far ahead as the
packet is old, and every subsequent stamped MOVE then re-establishes an offset that differs
by the process-start delta — a step of arbitrary size. `OnMove` decides `stamped` purely
from payload length (`session.cpp:1028`: `const bool stamped = m.payload.size() >= 40;`), so
this is reachable from a 36-byte legacy MOVE.

---

## 5. Backlog, congestion, and whether the queues are bounded

### 5.1 The reliable line is explicitly unbounded

`sendbound.h:23-25`:

> *"Every other message (items, money, records, requests, answers...) is MUST-DELIVER: never
> dropped, never merged, never reordered. The waiting list grows instead - that is the
> back-pressure - and the caller logs the link as CONGESTED on the edge (Edge) and again at
> every doubling from kWaitLogFirst waiting messages (GrowthMark)."*

`kWaitLogFirst = 1024` (`sendbound.h:57`). `Put` (`sendbound.h:440-498`) simply
`q.push_back(Entry())` — no cap, no deadline, no eviction. The counters `waitMax`,
`waitNow`, `waitBytesNow` are reported (`enet_transport.cpp:745-747`) but nothing acts on
them.

**This is a deliberate design decision and it is the correct one for must-deliver data. It
is the wrong one for anything with a deadline,** and the message set contains several: HIT,
SWING, SWING_END, COMBATMODE, FIGHT_CHOICE, BLOCK_PICK, SHOT_FIRED, HAND, MOVESTOP. All nine
are must-deliver on channel 0, so a 30 s backlog delivers a 30-second-old combat exchange in
order, one frame late per frame of backlog. The receiver will happily apply a 30 s old SWING
(`kLifeMs = 5000` at `swinggate.h:44` is the only age bound, measured from *arrival*).

### 5.2 Congestion signal, and what it is wired to

`enet_transport.cpp:646-663` (`SbEdgeLog`) emits one line per episode ("is CONGESTED ... Reliable
messages WAIT in order; an unreliable MOVE or STATE passes them and waits only while ENet's
queue is full, newest per character; nothing reliable is dropped"). `GrowthMark` logs every
doubling. Nothing throttles the producer, nothing sheds a stale combat message, nothing
informs the peer.

The only real back-pressure is `SessionPollAndQueue` (`session.cpp:6453`):

```c
if (coop::InQueueSaturated(coop::kOriginSession) != 0 && coop::EngineWritesBlocked()) return false;
```

— i.e. during a load, stop polling. Outside a load, nothing.

### 5.3 Steam has a second, independent queue

`steam_transport.cpp:26-30`: 4 MB send buffer, own reliable queue replayed at every Poll, a
send rate that starts at 512 KB/s and steps once a second between 256 KB/s and 4 MB/s. An
unreliable MOVE refused by Steam is **dropped** (`steam_transport.cpp:905-912`,
`++g_stats.unrelDropped;`). So on Steam, MOVE loss is a deliberate, silent consequence of
congestion — which is defensible for a level, but there is no rate/priority separation
between the MOVE and the record that caused the congestion.

---

## 6. Where MOVE, MOVESTOP, SWING, HIT and COMBATMODE can invert

### 6.1 MOVE vs MOVESTOP — correctly handled

MOVE is unsequenced, MOVESTOP reliable, so either can arrive first; the pair is ordered by
the owner's stamp. `followplay.h:441-446`:

```c
inline int MoveVsStop(bool stopHeld, double stopT, double moveT, bool moving, float mx, float mz, float sx, float sz)
{
    if (!stopHeld) return kMoveApply;
    if (moveT < stopT) return kMoveStale;
    if (moving) return (moveT > stopT && FarFrom(mx, mz, sx, sz, kStopSameDist)) ? kMoveClearsStop : kMoveStale;
    return kMoveApply;
}
```

and the mirror case at `followplay.h:449-455` (`StopAlreadyOver`). **This one is sound** —
with one caveat: `kStopSameDist = 0.5` (`followplay.h:79`) is smaller than one 10 Hz sample's
travel at walking speed (14.3 u/s × 0.102 s = **1.46 u**, `replicate.cpp:130-136`), so the
"trailing report" test only works because the *position* is at the stop point by then, not
because the distance test could distinguish it. Under packet loss plus `kDelayMaxSec`
clamping, this is thinner than it reads.

### 6.2 SWING vs SWING_END vs COMBATMODE — **not** ordered across a road change

All three ride `CH_RELIABLE` on the character stream's road, and the code is explicit that
this is what keeps them in order (`session.cpp:2984`: *"SWING's road and lane, never ahead
of its SWING"*). But the road is a **runtime decision**, recomputed per send by
`CharRoadNow()` (`session.cpp:1932-1935`):

```c
return cooplive::CharStreamRoad(coop::StoreLiveReady(), g_transport != 0 && g_transport->State() == LINK_UP,
                               SessionPeerRelayOk(), coop::LinkPeerSlot());
```

When the notebook link blips (redial, `StoreRedialTick`), the road flips
live → session → live. **Reliable ordering is a property of a link, and two links have no
mutual order.** So:

1. `SWING` sent on the live road (stuck behind a record, §1.3b).
2. Notebook blips; `SWING_END` sent on the session road, arrives first.
3. `ApplyRemoteSwingEnd` (`combat.cpp:11980-11992`) calls `SwingCreditEnd(uid)` — nothing to
   end, and it returns.
4. The original `SWING` arrives. `ApplyRemoteSwing` (`combat.cpp:11939-11979`) does
   `SwingCreditAdd(uid, targetUid, move)` **unconditionally** — there is no sequence number,
   no timestamp and no "was this swing already ended" test.

A credit now exists for a swing that is over. It lives up to `kLifeMs = 5000`
(`swinggate.h:44`) or until the owner's next swing supersedes it (`kCap = 1`,
`swinggate.h:45`). During that window the copy's engine may spend it at its own attack start
— and per `swinggate.h:20-24` the *victim's owner* decides the blow when the attacker's
copy's swing hits, so the result is a `HIT` and a wound the owner never dealt. **That is a
combat desync with a concrete, citable path.**

The same shape applies to `MSG_HAND`, `MSG_BLOCK_PICK`, `MSG_FIGHT_CHOICE`, `MSG_SHOT_FIRED`
— all reliable, none stamped, all road-switchable.

### 6.3 HIT vs MOVE — HIT has no time reference at all

`HIT` is reliable (so it cannot be lost) but carries no stamp, and it is applied to whatever
position the receiver's copy happens to hold at the moment it drains. The victim's owner
decides the blow (`session.cpp:1681` comment: *"a HIT is the VICTIM'S OWNER's report
... to every game that holds a copy"*), so the sequence is:

`owner's copy hits → victim owner applies wound → HIT broadcast`

If the attacker's copy was `D + jitter` behind (D = 0.15–0.30 s, §2), the copy's swing
starts at a position the owner left up to 0.3 s ago — 4.3 units at 14.3 u/s. Whether the
engine's attack start answers "a technique for this gap" (`swinggate.h:7-12`) depends on the
copy's distance to its target *at that instant*, and that distance is a function of the
playback delay and of the last MOVE that survived §1.3(b). **Combat outcomes are therefore a
function of transport jitter, not of game state.**

### 6.4 COMBATMODE vs MOVE

`SendCombatMode` is reliable and sent from `CombatModeTick` every frame on edge
(`command_channel.cpp:626`), while MOVE is unsequenced. A `COMBATMODE on` can therefore arrive
*before* the MOVE that puts the copy within weapon range, and a `COMBATMODE off` can arrive
*after* MOVEs that already carry the character away. Neither carries a stamp, so the receiver
cannot tell which is stale. The only mitigation in the code is that the copy's AI is released
only while combat mode is on (`combat.cpp:11438`, `ApplyRemoteCombatMode`) — so a stale `on`
means a copy deciding for itself, and a stale `off` means a frozen copy.

### 6.5 Delivery, not ordering: AREA routing drops reliable combat messages

Every character-stream type except DESPAWN/UNLOAD is routed `kRouteArea`
(`liverelay.h:313-316`), addressed by the **sender's** current sector (`session.cpp:1964-1980`;
`AreaKeyAt` = `cooplive::AreaKey(SectorOf(x,z))`, `worldsync.cpp:2315`). The relay forwards
"to every other admitted game in the world with the named sector in its delivery area"
(`store_main.cpp:5010-5013`), and its own bookkeeping names the failure: *"Every LIVE lands in
exactly one of relayed / noSlot / badRoute / badLen / noTarget / alone / **areaNone** /
notInWorld"* (`store_main.cpp:5015-5016`). Area sets are reported at 1 Hz (`MSG_ZONES`,
`transport.h:52-54`) and published as `AREAMAP`. So for up to ~1 s after a game loads a
sector, a reliable `HIT` or `SWING` addressed to that sector is **handed to a relay with no
destination and dropped** — reliability only covers the link it was sent on, not the last hop
that does not exist.

---

## 7. A worked latency budget

For the "enemy teleports / rubberbands" report, at 118 fps, 60 ms RTT, no loss:

| term | value | source |
|---|---|---|
| sampling | 0.102 s | `replicate.cpp:123`, `6880` |
| queue at sender (`InQueue` → ENet) | ≤ 1 frame | `command_channel.cpp:612-619` |
| ENet delivery | ~30 ms one-way | — |
| playback delay D | 0.203 s | `followplay.h:58-61` |
| **total display lag** | **≈ 0.33 s** | |

At 30 fps the same table gives D = 0.30 s clamped < interval 0.4 s, plus a stuck-then-hold
cycle every 0.4 s. On a direct (session-link) game, a >1 MB reliable message adds 1.3 s or
more of total MOVE blackout; on a world-road game the same message adds that much latency to
the *world*, not to MOVE (§1.3b).

Worst realistic case, all of it reachable at once: 30 fps host, 150 ms RTT, one 2.6 MB area
record being delivered, one 5 s stall in the middle.

| term | value |
|---|---|
| sampling | 0.40 s |
| playback delay | 0.30 s (clamped, < interval) |
| offset staleness after the stall | up to 5 s of `min()` window plus one unclamped step |
| record-driven `NetFull` blackout (session link only) | 5.8 s (2.6 MB ÷ 64 KB × 150 ms) |
| **worst observed display lag** | **0.7 s steady, multiple seconds on the record/stall events** |

---

## 8. Ranked root causes

Ordered by how much of the reported symptom each one explains, and by how certain the code
evidence is. Every item is reachable on the shipped configuration.

1. **The sampling and replay architecture is frame-rate coupled, and its delay budget is
   below its own sample interval at ordinary frame rates.**
   `replicate.cpp:123` (`kSendEveryTicks = 12`), `:6835`, `:6880`; `followplay.h:57-62`
   (`kDelayMinSec = 0.15`, `kDelayMaxSec = 0.30`, `kDelayIntervals = 2.0`,
   `kExtrapMaxSec = 0.05`).
   At 118 fps MOVE is 9.83 Hz with a 0.203 s replay delay. At 60 fps it is 5 Hz with the
   delay clamped to 0.30 s; at 30 fps it is 2.5 Hz with a 0.30 s delay against a 0.40 s
   interval, so the target is between samples every cycle, extrapolated for 0.05 s and then
   held. Add the arrival deadband: `kArriveDist = 1.5f` (`replicate.cpp:137`) against a
   per-sample step of 1.46 u (14.3 u/s × 0.102 s), which the file's own comment calls
   *"THE JANK"* and describes as "about five start-stop transitions a second"
   (`replicate.cpp:129-140`). **This is the always-on stutter, and it is the one that gets
   worse the lower the frame rate.**

2. **The clock offset is a min-of-two-2.5 s-buckets one-way estimate: non-monotone, no slew
   limit, no timeout, no reset on silence or on a road change — and it silently falls back
   to zero for an unstamped MOVE.**
   `followplay.h:258-272` (`kClockWindowSec = 5.0`), `:238-239` (`ClockReset` is called only
   from `FollowReset`), `replicate.cpp:5192-5203` (the `else p.fClkOff = 0.0;` arm),
   `session.cpp:1028` (`stamped` is a payload-length test). A single fast sample biases
   owner-time forward for 5 s; a bucket rotation steps it by the jitter spread; a 5 s stall
   leaves it stale and the first packet back snaps. `PING` cannot correct it — it counts
   frames, not milliseconds (`session.cpp:593-599`). **This is the "aim ahead, then snap
   back" rubberband, and it is the only mechanism in the code that produces a *backward*
   jump without a lost sample.**

3. **Combat messages are reliable-but-untimed on one shared FIFO channel, and can invert
   against their own terminators across a road switch.**
   SWING/HIT/COMBATMODE/MOVESTOP are all `CH_RELIABLE` (`session.cpp:1685`, `:2071`, `:2976`,
   `:3147`) and none carries a stamp; only MOVE and MOVESTOP do. The road is re-chosen per
   send (`session.cpp:1932-1935`), so a SWING on the live road and its SWING_END on the
   session road have no mutual order — and `ApplyRemoteSwing` (`combat.cpp:11939`) adds a
   swing credit with no sequence or timestamp check, after `ApplyRemoteSwingEnd`
   (`combat.cpp:11980`) may already have ended it. Credits live `kLifeMs = 5000`
   (`swinggate.h:44`) and `kCap = 1` (`:45`); per `swinggate.h:20-24` the victim's owner
   decides the blow, so a phantom credit becomes a real wound. Separately, `HIT` carries no
   time reference at all, so it is judged against whatever copy position the last surviving
   MOVE produced — a function of the delay in item 1. **This is the combat desync.**

4. **Queue behaviour at both ends of the range: a 1 MB `NetFull` blackout on the session
   link, and a 16 KB budget floor on the world link.**
   `sendbound.h:55-56` (`kNetCountMax = 1024`, `kNetBytesMax = 1 MB`), `:302`, `:937`;
   `enet_transport.cpp:569-574` (unacknowledged bytes count); `livefirst.h:55-57`
   (`kBudgetMin = 16384`, `kBudgetMax = 1048576`, `kAheadSec = 0.100`); `protocol.c:1470`
   and `host.c:217` (64 KB window); `enum { kClassLatest ... }` coalescing at
   `sendbound.h:18-22`. On the session link a >1 MB reliable message stops every send,
   MOVE included, for its whole drain (1 MB = 1.28 s, 6 MB = 7.68 s at 80 ms RTT) and
   releases MOVE as a burst. On the world link the budget prevents that but can sit at
   16 KB — a quarter of ENet's window — so a 2.6 MB record needs ~166 round trips.

5. **MOVE itself is unprotected on the unreliable lane.** Steam drops an unreliable MOVE
   when its 4 MB send buffer is full (`steam_transport.cpp:905-912`, `:314`), and steps its
   send rate between 256 KB/s and 4 MB/s (`:26-30`). On ENet the shipped throttle terms
   (`accel 32 / decel 0`, `netthrottle.h:36-48`, applied at connect `enet_transport.cpp:371-375`)
   keep the packet throttle at full and so avoid ENet's unreliable-drop arm
   (`protocol.c:1524-1530`) — but that is a tuning constant, and `netthrottle on` restores
   ENet's defaults, which *do* drop unreliable packets in runs.

6. **AREA routing drops reliable combat messages for sectors whose delivery set has not
   propagated, and reliability cannot cover that.**
   `liverelay.h:313-316` (every char-stream type goes `kRouteArea`), `session.cpp:1964-1980`,
   `store_main.cpp:5010-5016` (the relay's own `areaNone` bucket), 1 Hz area reports
   (`transport.h:52-54`). A `HIT` sent to a sector with no destination game is accepted by
   `Send` and never delivered — there is no retry because the sender believes it succeeded.

*Secondary, and cheap to fix while in here:*

* Bundling is disabled on the session link (`enet_transport.cpp:686`), so a 100-character
  world sends ~1 000 tiny UDP packets/s where ~10 bundles would do.
* `clockmath.h` (in-game day/hour clock) and `followplay.h` (wire ms clock) are two unrelated
  clock implementations in one codebase with no shared constants.
* `FollowStampMs` (`replicate.cpp:5365-5370`) is a 49.7-day wrap with no epoch agreement, and
  `StampUnwrapMs` (`followplay.h:241-253`) wedges permanently on an owner process restart.
* `SendState` mixes lanes: a transition STATE is reliable unless anything waits on the direct
  link (`session.cpp:2046-2058`), so the same logical event is ordered differently depending
  on unrelated traffic.

---

## 9. Where the comments overstate the code

| Comment | Reality |
|---|---|
| `sendbound.h:12-15` "a large reliable message ... no longer freezes other players' characters" | True of the waiting line; false of `NetFull`, which the same file defines 40 lines below. |
| `enet_transport.cpp:656-657` "an unreliable MOVE or STATE passes them and waits only while ENet's queue is full" | `NetFull` is exactly "ENet's queue is full", and it is full for the entire drain of a ≥1 MB message. |
| `replicate.cpp:119-122` "~118/s ... ~10 Hz" | Correct only at 118 fps; nothing enforces or reports the actual rate, and `kDelayMaxSec` makes the design invalid below 40 fps. |
| `session.cpp:2984` "never ahead of its SWING" | True on one road; the road is recomputed per send and can change mid-swing. |
| `transport.h:470-473` bundling "for the world-server link … a no-op for the session link" | Accurate, and that is the problem: the session link is the one sending N packets per tick. |
| `followplay.h:11-12` "the clock = the smallest (arrival - stamp) ... so a later report reads late by exactly its jitter" | The estimator is a minimum over a rolling 5 s and is returned as `min(cur, prev)`; it is not stable under jitter and steps at bucket edges. |
