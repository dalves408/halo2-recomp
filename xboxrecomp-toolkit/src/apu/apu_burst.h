/* How much an audio device takes at once. A speaker takes one device buffer after another, evenly. A Bluetooth
 * link takes a long stretch in one go (40 ms and more), then nothing for as long: a queue that holds less than
 * such a stretch runs dry in every one of them, and the rest of it is silence (issue #105). The device thread
 * reports each pull here; pulls that follow each other much faster than they play are one burst. What bursts
 * need beyond two pulls (20 ms, common for speakers, and the marks hold it) is asked for on top of the pacing marks (mcpx_apu_pace_step).
 * Plain arithmetic, no SDL: tested with made-up devices. */
#ifndef APU_BURST_H
#define APU_BURST_H

#include <stdint.h>

#define BURST_MAX      16       /* pulls in one burst that are told apart */
#define BURST_FREE     2        /* pulls the pacing marks hold anyway */
#define BURST_REPEAT   3        /* a burst counts once it came this often within a second: the first fill of the device does not */
#define BURST_CAP      7680     /* samples asked for at most (160 ms) */
#define BURST_KEEP     10       /* seconds of smaller bursts before less is asked for */

typedef struct {
    int64_t last_us;            /* the last pull */
    int     run;                /* pulls in the burst that is going on */
    int     count[BURST_MAX + 1];   /* bursts of at least n pulls in this second */
    int     samples;            /* pulled in this second */
    int     want, peak, calm;   /* pulls to hold; the largest in the calm seconds; how many of those */
} ApuBurst;

/* One pull of n samples at 48 kHz. Returns the samples to hold beyond the usual marks. */
static inline int apu_burst_pull(ApuBurst *b, int64_t now_us, int n)
{
    int i, most = 1;
    int64_t play_us = (int64_t)n * 1000000 / 48000;

    if (n <= 0) return 0;
    if (!b->want) b->want = 1;
    if (b->last_us && now_us - b->last_us < play_us / 3)
        b->run++;
    else
        b->run = 1;
    b->last_us = now_us;
    if (b->run <= BURST_MAX) b->count[b->run]++;
    for (i = 2; i <= BURST_MAX; i++) if (b->count[i] >= BURST_REPEAT) most = i;
    if (most > b->want) { b->want = most; b->peak = b->calm = 0; }      /* at once: every burst until then has a hole */
    b->samples += n;
    if (b->samples >= 48000) {
        if (most >= b->want) b->peak = b->calm = 0;
        else {
            if (most > b->peak) b->peak = most;
            if (++b->calm >= BURST_KEEP) { b->want = b->peak; b->peak = b->calm = 0; }
        }
        for (i = 0; i <= BURST_MAX; i++) b->count[i] = 0;
        b->samples = 0;
    }
    i = (b->want - BURST_FREE) * n;
    return i < 0 ? 0 : i > BURST_CAP ? BURST_CAP : i;
}

#endif /* APU_BURST_H */
