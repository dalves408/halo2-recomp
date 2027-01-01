/*
 * MCPX APU State Structures (adapted from xemu)
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include "apu_shim.h"
#include "apu_regs.h"
#include "apu_debug.h"

/* ============================================================
 * DSP CPU registers
 * ============================================================ */

#define DSP_REG_MAX     0x40
#define DSP_XRAM_SIZE   4096
#define DSP_YRAM_SIZE   2048
#define DSP_PRAM_SIZE   4096
#define DSP_MIXBUFFER_SIZE 1024
#define DSP_PERIPH_SIZE 128

/* ============================================================
 * DSP Core State (from dsp_cpu.h)
 * ============================================================ */

typedef struct dsp_core_s {
    bool is_gp;
    bool is_idle;
    uint32_t cycle_count;

    uint16_t instr_cycle;

    uint32_t pc;
    uint32_t registers[DSP_REG_MAX];

    /* stack[0=ssh], stack[1=ssl] */
    uint32_t stack[2][16];

    uint32_t xram[DSP_XRAM_SIZE];
    uint32_t yram[DSP_YRAM_SIZE];
    uint32_t pram[DSP_PRAM_SIZE];
    const void *pram_opcache[DSP_PRAM_SIZE];

    uint32_t mixbuffer[DSP_MIXBUFFER_SIZE];

    /* peripheral space */
    uint32_t periph[DSP_PERIPH_SIZE];

    uint32_t loop_rep;
    uint32_t pc_on_rep;

    /* Interruptions */
    uint16_t interrupt_state;
    uint16_t interrupt_instr_fetch;
    uint16_t interrupt_save_pc;
    uint16_t interrupt_counter;
    uint16_t interrupt_ipl_to_raise;
    uint16_t interrupt_pipeline_count;
    int16_t interrupt_ipl[12];
    uint16_t interrupt_is_pending[12];

    /* callbacks */
    uint32_t (*read_peripheral)(struct dsp_core_s *core, uint32_t address);
    void (*write_peripheral)(struct dsp_core_s *core, uint32_t address, uint32_t value);

    uint32_t num_inst;
    uint32_t cur_inst_len;
    uint32_t cur_inst;

    char str_disasm_memory[2][50];
    uint32_t disasm_memory_ptr;
    bool exception_debugging;

    uint32_t disasm_prev_inst_pc;
    bool disasm_is_looping;

    uint32_t disasm_cur_inst;
    uint16_t disasm_cur_inst_len;

    char disasm_str_instr[256];
    char disasm_str_instr2[523];
    char disasm_parallelmove_name[64];

    uint32_t disasm_registers_save[64];
} dsp_core_t;

/* ============================================================
 * DSP DMA State (from dsp_dma.h)
 * ============================================================ */

typedef void (*dsp_scratch_rw_func)(
    void *opaque, uint8_t *ptr, uint32_t addr, size_t len, bool dir);
typedef void (*dsp_fifo_rw_func)(
    void *opaque, uint8_t *ptr, unsigned int index, size_t len, bool dir);

typedef struct DSPDMAState {
    dsp_core_t *core;

    void *rw_opaque;
    dsp_scratch_rw_func scratch_rw;
    dsp_fifo_rw_func fifo_rw;

    uint32_t configuration;
    uint32_t control;
    uint32_t start_block;
    uint32_t next_block;

    bool error;
    bool eol;
} DSPDMAState;

/* ============================================================
 * DSP State (from dsp_state.h)
 * ============================================================ */

typedef struct DSPState {
    dsp_core_t core;
    DSPDMAState dma;
    int save_cycles;
    uint32_t interrupts;
    bool is_gp;
} DSPState;

/* ============================================================
 * SVF (State Variable Filter) - from vp/svf.h
 * ============================================================ */

/* The voice filter of the console: two integrators, linear, a gain of one in the passband (measured on hardware by
 * others, 2027-01-01; before, its input was scaled down by up to 3 dB and its middle bent). f = 2^(cutoff/4096),
 * q the damping. l is the low-pass, b the band-pass that the equalizer adds to the sound. */
typedef struct {
    float f;            /* at the end of the last frame: f slides over a frame */
    float b, l;
    int   set;          /* f holds something */
} sv_filter;

static inline float sv_step(sv_filter *sv, float f, float q, float in)
{
    sv->b += f * (in - sv->l - q * sv->b);
    sv->l += f * sv->b;
    return sv->l;
}

/* what rings on below a 24-bit sample is silence (and keeps the numbers out of the slow denormal range) */
static inline void sv_settle(sv_filter *sv)
{
    if (fabsf(sv->b) < 2e-7f && fabsf(sv->l) < 2e-7f) sv->b = sv->l = 0.0f;
}

/* ============================================================
 * HRTF Filter - from vp/hrtf.h
 * ============================================================ */

#include "apu_simd.h"

#define HRTF_SAMPLES_PER_FRAME  NUM_SAMPLES_PER_FRAME
#define HRTF_NUM_TAPS           31
#define HRTF_MAX_DELAY_SAMPLES  42
#define HRTF_BUFLEN             (HRTF_NUM_TAPS + HRTF_MAX_DELAY_SAMPLES)

typedef struct {
    struct {
        float hist[HRTF_BUFLEN];            /* the last samples of the frames before, oldest first */
        float hrir_coeff_cur[HRTF_NUM_TAPS];
        float hrir_coeff_tar[HRTF_NUM_TAPS];
    } ch[2];
    float itd_cur;
    float itd_tar;
    int settled;        /* 1: cur is tar, until new targets come */
    int fresh;          /* 1: a new voice, which starts on its first targets */
    int handle;         /* the entry the targets came from, and its count of writes then */
    uint32_t writes;
} HrtfFilter;

static inline void hrtf_filter_init(HrtfFilter *f) {
    memset(f, 0, sizeof(*f));
    f->fresh = 1;
    f->handle = -1;
}

static inline void hrtf_filter_clear_history(HrtfFilter *f) {
    memset(f->ch[0].hist, 0, sizeof(f->ch[0].hist));
    memset(f->ch[1].hist, 0, sizeof(f->ch[1].hist));
    f->fresh = 1;
}

/* A tap of an ear filter, as the console reads it: a sign, three bits of exponent and four of mantissa, 1/2048 to
 * 31/32 (measured on hardware by others). Read as plain signed bytes (before 2027-01-01) the filters lost their tone. */
static inline float hrtf_tap(uint8_t t)
{
    int e = (t >> 4) & 7, m = t & 15;
    float v = (float)(e ? (16 + m) << (e - 1) : m) * (1.0f / 2048.0f);
    return (t & 0x80) ? -v : v;
}

/* The taps count as written: how loud each ear is, is part of where a sound is. */
static inline void
hrtf_filter_set_target_params(HrtfFilter *f, float hrir_coeff[2][HRTF_NUM_TAPS],
                              float itd) {
    f->itd_tar = fmaxf(-(float)HRTF_MAX_DELAY_SAMPLES,
                        fminf(itd, (float)HRTF_MAX_DELAY_SAMPLES));
    memcpy(f->ch[0].hrir_coeff_tar, hrir_coeff[0], sizeof(f->ch[0].hrir_coeff_tar));
    memcpy(f->ch[1].hrir_coeff_tar, hrir_coeff[1], sizeof(f->ch[1].hrir_coeff_tar));
    f->settled = 0;
}

static inline void hrtf_filter_arrive(HrtfFilter *f)
{
    f->itd_cur = f->itd_tar;
    memcpy(f->ch[0].hrir_coeff_cur, f->ch[0].hrir_coeff_tar, sizeof(f->ch[0].hrir_coeff_cur));
    memcpy(f->ch[1].hrir_coeff_cur, f->ch[1].hrir_coeff_tar, sizeof(f->ch[1].hrir_coeff_cur));
    f->settled = 1;
}

/* out[i] = sum over the taps of c[k] * x[i - k], for n outputs (n a multiple of 4) */
static inline void hrtf_fir(const float *c, const float *x, float *out, int n)
{
    int i = 0, k;
    for (; i + 16 <= n; i += 16) {
        ApuV4 a0 = v4_set(0.0f), a1 = a0, a2 = a0, a3 = a0;
        for (k = 0; k < HRTF_NUM_TAPS; k++) {
            const float *p = x + i - k;
            const ApuV4 w = v4_set(c[k]);
            a0 = v4_mla(a0, w, v4_load(p));
            a1 = v4_mla(a1, w, v4_load(p + 4));
            a2 = v4_mla(a2, w, v4_load(p + 8));
            a3 = v4_mla(a3, w, v4_load(p + 12));
        }
        v4_store(out + i, a0); v4_store(out + i + 4, a1);
        v4_store(out + i + 8, a2); v4_store(out + i + 12, a3);
    }
    for (; i < n; i += 4) {
        ApuV4 a0 = v4_set(0.0f);
        for (k = 0; k < HRTF_NUM_TAPS; k++) a0 = v4_mla(a0, v4_set(c[k]), v4_load(x + i - k));
        v4_store(out + i, a0);
    }
}

/* A whole frame at once. The taps and the delay go to their targets in a straight line over the frame, as on the
 * console. So a sample's sum is that of the targets plus a falling share of that of the distances to them, and both
 * are plain filters over the frame, four samples at a time (a share per sample would cost a third of a phone's sound
 * thread). The delay picks which of their outputs a sample takes (the two next to it, mixed by its fraction).
 * in and out may be the same. */
static inline void hrtf_filter_process(HrtfFilter *f,
                                       float in[][2],
                                       float out[][2]) {
    enum { N = HRTF_SAMPLES_PER_FRAME, H = HRTF_BUFLEN, T = HRTF_NUM_TAPS };
    float line[H + N + 4], tarsum[N + HRTF_MAX_DELAY_SAMPLES + 8], difsum[N + HRTF_MAX_DELAY_SAMPLES + 8];
    float dif[T], g[N], frac[N];
    int at[N], n, k, ch, moving;
    float itd_dif;

    if (f->fresh) { hrtf_filter_arrive(f); f->fresh = 0; }
    moving = !f->settled;
    itd_dif = f->itd_cur - f->itd_tar;
    for (n = 0; n < N; n++) g[n] = 1.0f - (float)n / N;
    for (ch = 0; ch < 2; ch++) {
        const float *cur = f->ch[ch].hrir_coeff_cur;
        const float *tar = f->ch[ch].hrir_coeff_tar;
        int lo = N, hi = -H, cnt;
        memcpy(line, f->ch[ch].hist, sizeof(f->ch[ch].hist));
        for (n = 0; n < N; n++) line[H + n] = in[n][ch];
        memset(line + H + N, 0, 4 * sizeof(float));             /* the last group of four may reach past the frame */
        for (n = 0; n < N; n++) {
            float d = moving ? f->itd_tar + itd_dif * g[n] : f->itd_cur;
            int di;
            if (ch) d = -d;
            if (!(d > 0.0f)) d = 0.0f;
            if (d > (float)HRTF_MAX_DELAY_SAMPLES) d = (float)HRTF_MAX_DELAY_SAMPLES;
            di = (int)d;
            frac[n] = d - (float)di;
            at[n] = n - di;
            if (at[n] < lo) lo = at[n];
            if (at[n] > hi) hi = at[n];
        }
        lo--;                                                   /* the sample before, for the fraction */
        if (lo < T - 1 - H) lo = T - 1 - H;
        cnt = (hi - lo + 1 + 3) & ~3;
        if (lo + cnt > N + 4) lo = N + 4 - cnt;
        hrtf_fir(tar, line + H + lo, tarsum, cnt);
        if (moving) {
            for (k = 0; k < T; k++) dif[k] = cur[k] - tar[k];
            hrtf_fir(dif, line + H + lo, difsum, cnt);
            for (n = 0; n < N; n++) {
                int p = at[n] - lo, q = p ? p - 1 : 0;
                float a = tarsum[p] + g[n] * difsum[p], b = tarsum[q] + g[n] * difsum[q];
                out[n][ch] = a + (b - a) * frac[n];
            }
        } else {
            for (n = 0; n < N; n++) {
                int p = at[n] - lo, q = p ? p - 1 : 0;
                out[n][ch] = tarsum[p] + (tarsum[q] - tarsum[p]) * frac[n];
            }
        }
        memcpy(f->ch[ch].hist, line + N, sizeof(f->ch[ch].hist));
    }
    if (moving) hrtf_filter_arrive(f);
}

/* A frame nobody hears: only the history moves on. */
static inline void hrtf_filter_skip(HrtfFilter *f, float in[][2])
{
    enum { N = HRTF_SAMPLES_PER_FRAME, H = HRTF_BUFLEN };
    if (!f->settled) hrtf_filter_arrive(f);
    f->fresh = 0;
    for (int ch = 0; ch < 2; ch++) {
        float line[H + N];
        memcpy(line, f->ch[ch].hist, sizeof(f->ch[ch].hist));
        for (int n = 0; n < N; n++) line[H + n] = in[n][ch];
        memcpy(f->ch[ch].hist, line + N, sizeof(f->ch[ch].hist));
    }
}

/* ============================================================
 * ADPCM Decoder - from vp/adpcm.h
 * ============================================================ */

static inline int adpcm_decode_block(int16_t *outbuf, const uint8_t *inbuf,
                                      size_t inbufsize, int channels) {
    #define ADPCM_CLIP(data, mn, mx) \
        if ((data) > (mx)) data = mx; \
        else if ((data) < (mn)) data = mn;

    static const uint16_t step_table[89] = {
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,
        34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
        157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,
        724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,
        3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,
        15289,16818,18500,20350,22385,24623,27086,29794,32767
    };
    static const int index_table[] = { -1, -1, -1, -1, 2, 4, 6, 8 };

    int samples = 1, chunks;
    int32_t pcmdata[2];
    int8_t index[2];

    if (inbufsize < (uint32_t)channels * 4) return 0;

    for (int ch = 0; ch < channels; ch++) {
        *outbuf++ = pcmdata[ch] = (int16_t)(inbuf[0] | (inbuf[1] << 8));
        /* The fourth header byte is RESERVED, not validated: the MCPX does not
         * refuse a block over it, and titles ship blocks where it is non-zero
         * (Jet Set Radio Future ends every ADPCM buffer in a 0x08 pad, and
         * 3.5-4.4% of its blocks were silenced by this test). The step index
         * is clamped for the same reason -- and it must be clamped, not
         * trusted, because step_table has 89 entries. Refusing either returned
         * 0 AFTER the first sample of each channel had been written. */
        index[ch] = (int8_t)inbuf[2];
        ADPCM_CLIP(index[ch], 0, 88);
        inbufsize -= 4;
        inbuf += 4;
    }

    chunks = (int)(inbufsize / (channels * 4));
    samples += chunks * 8;

    while (chunks--) {
        for (int ch = 0; ch < channels; ++ch) {
            for (int i = 0; i < 4; ++i) {
                int step = step_table[index[ch]], delta = step >> 3;
                if (*inbuf & 1) delta += (step >> 2);
                if (*inbuf & 2) delta += (step >> 1);
                if (*inbuf & 4) delta += step;
                if (*inbuf & 8) delta = -delta;
                pcmdata[ch] += delta;
                index[ch] += index_table[*inbuf & 0x7];
                ADPCM_CLIP(index[ch], 0, 88);
                ADPCM_CLIP(pcmdata[ch], -32768, 32767);
                outbuf[i * 2 * channels] = (int16_t)pcmdata[ch];

                step = step_table[index[ch]]; delta = step >> 3;
                if (*inbuf & 0x10) delta += (step >> 2);
                if (*inbuf & 0x20) delta += (step >> 1);
                if (*inbuf & 0x40) delta += step;
                if (*inbuf & 0x80) delta = -delta;
                pcmdata[ch] += delta;
                index[ch] += index_table[(*inbuf >> 4) & 0x7];
                ADPCM_CLIP(index[ch], 0, 88);
                ADPCM_CLIP(pcmdata[ch], -32768, 32767);
                outbuf[(i * 2 + 1) * channels] = (int16_t)pcmdata[ch];
                inbuf++;
            }
            outbuf++;
        }
        outbuf += channels * 7;
    }
    #undef ADPCM_CLIP
    return samples;
}

/* ============================================================
 * VP State (from vp/vp.h)
 * ============================================================ */

typedef struct MCPXAPUState MCPXAPUState;

typedef struct MCPXAPUVPSSLData {
    uint32_t base[MCPX_HW_SSLS_PER_VOICE];
    uint8_t count[MCPX_HW_SSLS_PER_VOICE];
    int ssl_index;
    int ssl_seg;
} MCPXAPUVPSSLData;

typedef struct MCPXAPUVoiceFilter {
    uint16_t voice;
    float resample_buf[NUM_SAMPLES_PER_FRAME * 2];
    SRC_STATE *resampler;
    /* Resampler state (voice_resample, 8-tap Lanczos): the last eight source
     * samples, the output sitting between rs_hist[3] and rs_hist[4] at
     * rs_pos in [0,1), and whether the history has been filled yet. */
    float rs_hist[8][2], rs_pos;
    int   rs_have;
    sv_filter svf[2], eq[2];
    float air[2];           /* the distance low-passes: of the sound itself, of its room sends */
    uint16_t lfo_phase[2], lfo_wait[2];
    bool lfo_armed;
    HrtfFilter hrtf;
    float gain_prev[8];     /* each bin's gain at the end of the last frame */
    bool gain_valid;
} MCPXAPUVoiceFilter;

typedef struct VoiceWorkItem {
    int voice;
    int list;
} VoiceWorkItem;

typedef struct VoiceWorker {
    QemuThread thread;
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    float sample_buf[NUM_SAMPLES_PER_FRAME][2];
    VoiceWorkItem queue[MCPX_HW_MAX_VOICES];
    int queue_len;
} VoiceWorker;

typedef struct VoiceWorkDispatch {
    QemuMutex lock;
    int num_workers;
    VoiceWorker *workers;
    bool workers_should_exit;
    QemuCond work_pending;
    uint64_t workers_pending;
    QemuCond work_finished;
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    VoiceWorkItem queue[MCPX_HW_MAX_VOICES];
    int queue_len;
} VoiceWorkDispatch;

typedef struct MCPXAPUVPState {
    MemoryRegion mmio;
    VoiceWorkDispatch voice_work_dispatch;
    MCPXAPUVoiceFilter filters[MCPX_HW_MAX_VOICES];

    int ssl_base_page;
    MCPXAPUVPSSLData ssl[MCPX_HW_MAX_VOICES];
    uint8_t hrtf_headroom;
    uint8_t hrtf_submix[4];
    uint8_t submix_headroom[NUM_MIXBINS];
    float sample_buf[NUM_SAMPLES_PER_FRAME][2];
    volatile uint8_t voice_locked[MCPX_HW_MAX_VOICES];
    volatile LONG voice_spin[MCPX_HW_MAX_VOICES];   /* see voice_spin_lock */

    struct {
        int current_entry;
        struct {
            float hrir[2][HRTF_NUM_TAPS];
            float itd;
            uint32_t writes;        /* counts them, so a voice reads the entry again only when it changed */
        } entries[HRTF_ENTRY_COUNT];
    } hrtf;

    uint32_t inbuf_sge_handle;
    uint32_t outbuf_sge_handle;
} MCPXAPUVPState;

/* ============================================================
 * GP/EP State (from dsp/gp_ep.h)
 * ============================================================ */

typedef struct MCPXAPUGPState {
    bool realtime;
    MemoryRegion mmio;
    DSPState *dsp;
    uint32_t regs[0x10000];
} MCPXAPUGPState;

typedef struct MCPXAPUEPState {
    bool realtime;
    MemoryRegion mmio;
    DSPState *dsp;
    uint32_t regs[0x10000];
} MCPXAPUEPState;

/* ============================================================
 * Main APU State (from apu_int.h)
 * ============================================================ */

struct MCPXAPUState {
    /*< private >*/
    PCIDevice parent_obj;
    /*< public >*/

    bool exiting;
    bool set_irq;

    QemuThread apu_thread;
    QemuMutex lock;
    QemuCond cond;
    QemuCond idle_cond;
    bool pause_requested;
    bool is_idle;

    MemoryRegion *ram;
    uint8_t *ram_ptr;
    MemoryRegion mmio;

    MCPXAPUVPState vp;
    MCPXAPUGPState gp;
    MCPXAPUEPState ep;

    uint32_t regs[0x20000];

    /* The sequencer's sample counter (what XGSCNT reads back). Resets when
     * the title writes XGSCNT; advances 48 kHz while the sequencer runs. */
    uint64_t sample_count;

    int ep_frame_div;
    int sleep_acc_us;
    int frame_count;
    int64_t frame_count_time_ms;
    int64_t next_frame_time_us;
    int pace_q_seen;            /* device queue at the last pacing decision */
    int64_t pace_drain_us;      /* when that queue last fell or sat below high */
    bool pace_stalled;          /* device stopped consuming: host-clock pacing,
                                 * periods dropped (mcpx_apu_pace_step) */
    bool seq_ran;               /* the VP has rendered since the sequencer last
                                 * stayed off (mcpx_apu_frame_kind) */
    bool seq_off;               /* the sequencer reads off; since seq_off_us */
    int64_t seq_off_us;

    struct {
        struct {
            int backoff, ok, speedup;
        } pacing;
        struct {
            int64_t last_us;
            int64_t min_us, max_us, sum_us;
            int count;
        } deviation;
        int queued_bytes_min, queued_bytes_max;
        int64_t queued_bytes_sum;
        int queued_bytes_count;
    } throttle;

    struct {
        McpxApuDebugMonitorPoint point;
        int16_t frame_buf[256][2];
        int16_t frame6_buf[256][6];   /* the same period in 5.1 (apu_out.c), for a six-channel device */
        void *stream; /* SDL_AudioStream* - stubbed */
        int queued_bytes_low, queued_bytes_high;
    } monitor;
};

/* ============================================================
 * Forward declarations for APU sub-module functions
 * ============================================================ */

/* VP functions */
void mcpx_apu_vp_init(MCPXAPUState *d);
void mcpx_apu_vp_finalize(MCPXAPUState *d);
void mcpx_apu_vp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);
void mcpx_apu_vp_reset(MCPXAPUState *d);

/* DSP functions (stubbed) */
void mcpx_apu_dsp_init(MCPXAPUState *d);
void mcpx_apu_dsp_finalize(MCPXAPUState *d);
void mcpx_apu_update_dsp_preference(MCPXAPUState *d);
void mcpx_apu_dsp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);
void mcpx_apu_dsp_ack_poll(MCPXAPUState *d);
void mcpx_apu_dsp_gprst_write(uint32_t val);

/* Monitor (host output): call after each 32-sample frame; on the last frame
 * of an EP period it adds the software mixer and test tone to frame_buf and
 * hands those 256 samples to the device. */
void mcpx_apu_monitor_frame(MCPXAPUState *d);

/* Frame-thread pacing at an EP-period boundary: 0 = render the next period
 * now, else microseconds to wait before asking again. See apu_core.c. */
int64_t mcpx_apu_pace_step(MCPXAPUState *d, int64_t now_us);
/* The period pace_step admitted was rendered: spend its credit. A pass that
 * renders nothing (front end trapped) spends none. */
void mcpx_apu_pace_rendered(MCPXAPUState *d);

/* What the frame thread does with the next 32-sample frame, from SECTL and
 * FECTL: render it through the VP, nothing while the front end is trapped or
 * the sequencer is briefly stopped, or a lightweight frame (software mixer and
 * test tone only). See apu_core.c. */
enum {
    APU_FRAME_RENDER,
    APU_FRAME_TRAPPED,
    APU_FRAME_HELD,
    APU_FRAME_LIGHT,
};
int mcpx_apu_frame_kind(MCPXAPUState *d, int64_t now_us);

/* Host starvation accounting (RECOMP_AUDIO_HOST; see apu_core.c). The
 * deficit is the wall clock since the baseline, in samples, less what the
 * device consumed; ref is the part of it already accounted for, as
 * reported loss or as jitter and clock drift. Only a device that ran dry
 * (its queue seen empty: an underrun) can have inserted silence, so a rise
 * with no dry spell behind it is the device's clock, never loss. */
typedef struct {
    int64_t  t0_us;             /* baseline wall time */
    uint64_t played0;           /* device samples consumed at the baseline */
    int64_t  deficit;           /* at the last step, samples */
    double   ref;               /* deficit accounted for, samples */
    int64_t  ref_us;            /* last step */
    int      dry;               /* ran dry since the last report */
} ApuStarve;
void apu_starve_rebase(ApuStarve *s, int64_t now_us, uint64_t played);
/* One submit: the samples of silence the device inserted since the last
 * report, once they exceed `jitter` (one device buffer), else 0. `dry`: the
 * device ran dry since the previous step. */
int64_t apu_starve_step(ApuStarve *s, int64_t now_us, uint64_t played,
                        int jitter, int dry);

/* Debug globals */
extern MCPXAPUState *g_state;
extern struct McpxApuDebug g_dbg, g_dbg_cache;
extern int g_dbg_voice_monitor;
extern uint64_t g_dbg_muted_voices[4];

/* RECOMP_APU_TRACE: idle-voice traps against the frames that ran. Traps are
 * counted under the APU lock, the rest by the frame thread. */
typedef struct {
    unsigned traps;             /* front-end traps latched (fe_method) */
    unsigned se_frames;         /* VP/DSP frames run (se_frame), cumulative */
    unsigned fe_trapped_frames; /* frames that found FECTL trapped */
} ApuIrqStats;
extern ApuIrqStats apu_irq_stats;
