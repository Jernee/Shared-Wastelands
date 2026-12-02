/* src/common/snapplay.h - REFERENCE ONLY, not compiled by the mod's build.
 *
 * A pure C++03 snapshot buffer for the design in docs/netcode-review-0.4.5.md (WP2).
 * No engine, no OS, no globals. The offline suite can drive it directly.
 *
 * One rule: owner time is a fixed tick counter plus an epoch. A new epoch resets the
 * buffer and the offset; an older seq is dropped for every purpose.
 */
#ifndef SW_SNAPPLAY_REFERENCE_H
#define SW_SNAPPLAY_REFERENCE_H

#include <math.h>
#include <string.h>

namespace snapplay {

const int kBuf = 32;                 /* 32 samples: 1 s at 30 Hz, 3 s at 10 Hz */
const double kTickHz = 30.0;
const double kMaxExtrapTicks = 1.5;  /* 50 ms at 30 Hz */
const double kClockWindowTicks = 150.0; /* 5 s at 30 Hz */
const double kSlewTicksPerSec = 1.0;

struct Snap
{
    unsigned int   epoch;
    unsigned int   tick;
    unsigned short seq;
    float x, y, z;
    float vx, vz;
    float desired;
    float faceX, faceZ;
};

struct Buf
{
    Snap s[kBuf];
    int first;          /* index of the oldest */
    int n;
    unsigned int epoch;
    unsigned short newest;
    bool haveNewest;
};

inline bool SeqNewer(unsigned short a, unsigned short b)
{
    return (short)(a - b) > 0;
}

inline void Reset(Buf* b, unsigned int epoch)
{
    b->first = 0; b->n = 0; b->epoch = epoch; b->newest = 0; b->haveNewest = false;
}

inline bool FiniteF(float v) { return v == v && v < 3.0e38f && v > -3.0e38f; }

inline bool Push(Buf* b, const Snap& s)
{
    if (!FiniteF(s.x) || !FiniteF(s.y) || !FiniteF(s.z) ||
        !FiniteF(s.vx) || !FiniteF(s.vz) || !FiniteF(s.desired) ||
        !FiniteF(s.faceX) || !FiniteF(s.faceZ)) return false;

    if (b->haveNewest && s.epoch != b->epoch)
    {
        if (s.epoch < b->epoch) return false;
        Reset(b, s.epoch);
    }
    if (!b->haveNewest) { b->epoch = s.epoch; }
    if (b->haveNewest && !SeqNewer(s.seq, b->newest)) return false;

    if (b->n < kBuf)
    {
        b->s[(b->first + b->n) % kBuf] = s;
        ++b->n;
    }
    else
    {
        b->s[b->first] = s;
        b->first = (b->first + 1) % kBuf;
    }
    b->newest = s.seq;
    b->haveNewest = true;
    return true;
}

inline const Snap& At(const Buf& b, int i) { return b.s[(b.first + i) % kBuf]; }

/* The sample at owner tick t, between the two reports either side. Past the newest, move on
 * along its velocity for at most maxExtrapTicks, then hold. Before the oldest, hold the oldest. */
inline bool SampleAt(const Buf& b, double ownerTick, double delayTicks, double maxExtrapTicks, Snap* out)
{
    if (b.n <= 0 || out == 0) return false;
    const double t = ownerTick - delayTicks;
    const Snap& o = At(b, 0);
    if (t <= (double)o.tick) { *out = o; return true; }

    for (int i = 0; i + 1 < b.n; ++i)
    {
        const Snap& a = At(b, i);
        const Snap& c = At(b, i + 1);
        if (t > (double)c.tick) continue;
        const double span = (double)c.tick - (double)a.tick;
        const float u = span > 0.0 ? (float)((t - (double)a.tick) / span) : 1.0f;
        out->epoch = c.epoch;
        out->tick = (unsigned int)t;
        out->seq = c.seq;
        out->x = a.x + (c.x - a.x) * u;
        out->y = a.y + (c.y - a.y) * u;
        out->z = a.z + (c.z - a.z) * u;
        out->vx = a.vx + (c.vx - a.vx) * u;
        out->vz = a.vz + (c.vz - a.vz) * u;
        out->desired = a.desired + (c.desired - a.desired) * u;
        out->faceX = a.faceX; out->faceZ = a.faceZ;
        return true;
    }

    const Snap& nw = At(b, b.n - 1);
    double over = t - (double)nw.tick;
    if (over < 0.0) over = 0.0;
    if (over > maxExtrapTicks) over = maxExtrapTicks;
    *out = nw;
    out->tick = (unsigned int)((double)nw.tick + over);
    out->x = nw.x + nw.vx * (float)(over / kTickHz);
    out->z = nw.z + nw.vz * (float)(over / kTickHz);
    return true;
}

/* localTick - ownerTick, a minimum over a 5 s window, with a slow upward slew and an
 * immediate step down when a faster sample arrives. Reset on an epoch change. */
struct Clock
{
    bool have;
    double offset;
    double best;
    double windowStart;
    double lastLocal;
};

inline void ClockReset(Clock* c) { c->have = false; c->offset = 0.0; c->best = 0.0; c->windowStart = 0.0; c->lastLocal = 0.0; }

inline double ClockUpdate(Clock* c, double localTick, double ownerTick)
{
    const double gap = localTick - ownerTick;
    if (gap != gap) return c->have ? c->offset : 0.0;
    if (!c->have)
    {
        c->have = true; c->offset = gap; c->best = gap; c->windowStart = localTick; c->lastLocal = localTick;
        return c->offset;
    }
    if (localTick - c->windowStart >= kClockWindowTicks || localTick < c->windowStart)
    {
        c->best = gap; c->windowStart = localTick;
    }
    else if (gap < c->best) c->best = gap;

    if (c->best < c->offset) c->offset = c->best;          /* a faster path: step down now */
    else if (c->best > c->offset)                          /* a slower path: slew up */
    {
        double dt = localTick - c->lastLocal;
        if (dt < 0.0) dt = 0.0;
        if (dt > kClockWindowTicks) dt = kClockWindowTicks;
        const double step = kSlewTicksPerSec * dt / kTickHz;    /* 1 tick per second of local time */
        c->offset += step;
        if (c->offset > c->best) c->offset = c->best;
    }
    c->lastLocal = localTick;
    return c->offset;
}

}   // namespace snapplay

#endif
