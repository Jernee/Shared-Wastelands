/* Reference test for docs/reference/snapplay.h. Build:
 *   g++ -std=c++03 -Wall -Wextra -o snapplay_test snapplay_test.cpp && ./snapplay_test
 */
#include "snapplay.h"
#include <stdio.h>
#include <assert.h>

using namespace snapplay;

static Snap Make(unsigned epoch, unsigned tick, unsigned short seq, float x, float vx)
{
    Snap s;
    s.epoch = epoch; s.tick = tick; s.seq = seq;
    s.x = x; s.y = 0.0f; s.z = 0.0f; s.vx = vx; s.vz = 0.0f;
    s.desired = 27.0f; s.faceX = 1.0f; s.faceZ = 0.0f;
    return s;
}

int main()
{
    Buf b; Reset(&b, 7);

    /* interpolation */
    assert(Push(&b, Make(7, 0, 1, 0.0f, 27.0f)));
    assert(Push(&b, Make(7, 1, 2, 0.9f, 27.0f)));
    assert(Push(&b, Make(7, 2, 3, 1.8f, 27.0f)));
    Snap out;
    assert(SampleAt(b, 1.5, 0.0, kMaxExtrapTicks, &out));
    assert(out.x > 1.3f && out.x < 1.4f);   /* halfway 0.9..1.8 */

    /* out of order is dropped */
    assert(!Push(&b, Make(7, 1, 2, 99.0f, 0.0f)));
    assert(b.n == 3);

    /* seq wrap: 65534, 65535, 0, 1 are increasing */
    Buf w; Reset(&w, 3);
    assert(Push(&w, Make(3, 10, 65534, 0.0f, 1.0f)));
    assert(Push(&w, Make(3, 11, 65535, 1.0f, 1.0f)));
    assert(Push(&w, Make(3, 12, 0, 2.0f, 1.0f)));
    assert(Push(&w, Make(3, 13, 1, 3.0f, 1.0f)));
    assert(w.n == 4);

    /* a later epoch resets, an older one is refused */
    assert(Push(&w, Make(4, 0, 0, 0.0f, 1.0f)));
    assert(w.n == 1 && w.epoch == 4);
    assert(!Push(&w, Make(3, 20, 10, 0.0f, 1.0f)));

    /* loss: tick 2 missing, sample at 1.5 still interpolates 1..3 */
    Buf l; Reset(&l, 1);
    assert(Push(&l, Make(1, 0, 1, 0.0f, 27.0f)));
    assert(Push(&l, Make(1, 1, 2, 0.9f, 27.0f)));
    assert(Push(&l, Make(1, 3, 3, 2.7f, 27.0f)));
    assert(SampleAt(l, 2.0, 0.0, kMaxExtrapTicks, &out));
    assert(out.x > 1.7f && out.x < 1.9f);

    /* past the newest: extrapolate then hold */
    assert(SampleAt(l, 10.0, 0.0, kMaxExtrapTicks, &out));
    assert(out.x > 4.0f && out.x < 4.1f);   /* 2.7 + 1.5 ticks at 27 u/s = 4.05 */

    /* clock: a faster sample steps down, a slower path slews up */
    Clock c; ClockReset(&c);
    double o1 = ClockUpdate(&c, 100.0, 90.0);   /* gap 10 */
    assert(o1 == 10.0);
    double o2 = ClockUpdate(&c, 101.0, 91.5);   /* gap 9.5 -> step down */
    assert(o2 == 9.5);
    double o3 = ClockUpdate(&c, 102.0, 93.0);   /* gap 9 -> 9 */
    assert(o3 == 9.0 && o3 <= o2);

    printf("snapplay reference tests: OK\n");
    return 0;
}
