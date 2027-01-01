/*
 * APU output stage: the mixbins the voice processor filled, turned into what
 * the host plays. On an Xbox the GP DSP program does this (crosstalk bins,
 * I3DL2 reverb, the speaker mix) and the EP encodes it; both are stubs here,
 * so this stage stands in for them.
 */
#ifndef APU_OUT_H
#define APU_OUT_H

#include <stdint.h>

/* Speaker setup: what apu_out_frame makes. */
enum {
    APU_OUT_STEREO = 0,      /* two speakers: a downmix of the 5.1 bed */
    APU_OUT_HEADPHONES = 1,  /* headphones: the 5.1 bed placed around the head (binaural) */
    APU_OUT_SURROUND = 2,    /* 5.1 speakers: six channels to the device */
};

extern volatile int   g_apu_out_mode;     /* APU_OUT_*; set by the host */
extern volatile float g_apu_out_master;   /* linear gain on everything, 0..1 */
extern volatile int   g_apu_out_reverb;   /* 1: the I3DL2 send (bin 10) goes through a room reverb */

/* A room as a title describes it (I3DL2 terms; levels in dB, times in seconds). -64 dB and less is silence. */
typedef struct {
    float room_db, room_hf_db;      /* the whole room, and its highs beside its lows at hf_hz */
    float early_db, early_delay;    /* the reflections, and when the first one comes */
    float late_db, late_delay;      /* the tail, and when it starts after the first reflection */
    float decay, hf_ratio;          /* seconds to -60 dB, and the highs' part of that */
    float diffusion, hf_hz;
    float gain[4];                  /* how much of it FL FR BL BR play (linear) */
} ApuOutRoom;

/* Set by the title's code: fills in the (up to) two rooms the listener hears. Called on the sound thread about every
 * 11 ms; NULL leaves one mid-sized room. */
extern void (*volatile g_apu_out_rooms)(ApuOutRoom room[2]);

/* Bins 11-31 feed a title's effects; their returns come back on other bins. g_apu_out_return[bin]: the bin (0-10) an
 * effect gives its input back on, at full level, or 0xFF: unknown, played even left, odd right. */
enum { APU_OUT_BOTH = 11,      /* half to each front speaker */
       APU_OUT_RADIO = 12 };   /* speech by radio: distorted, from every speaker */
extern volatile uint8_t g_apu_out_return[32];

/* One 32-sample frame. Writes the stereo (or binaural) mix into st and the
 * six-channel mix (FL FR C LFE BL BR) into six; either may be NULL. */
void apu_out_frame(const float mixbins[][32], int nbins, int16_t st[][2], int16_t six[][6]);

#endif
