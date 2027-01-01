/*
 * MCPX APU Voice Processor - Standalone extraction from xemu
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

#include "apu_state.h"
#include "apu.h"
#include "fpconv.h"

/* #define DEBUG_MCPX */

#ifdef DEBUG_MCPX
#define DPRINTF(fmt, ...) fprintf(stderr, fmt, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/* ============================================================
 * Voice list register table
 * ============================================================ */

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, /* 2D */
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, /* 3D */
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, /* MP */
};

/* ============================================================
 * Notify status helper
 * ============================================================ */

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    hwaddr notify_offset = d->regs[NV_PAPU_FENADDR];
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15;

    stb_phys(address_space_memory, notify_offset, (uint8_t)status);
    stb_phys(address_space_memory, notify_offset - 1, 1);

    qatomic_or(&d->regs[NV_PAPU_ISTS],
               NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

/* ============================================================
 * Filter helpers
 * ============================================================ */

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    memset(&d->vp.filters[v].eq, 0, sizeof(d->vp.filters[v].eq));
    memset(d->vp.filters[v].air, 0, sizeof(d->vp.filters[v].air));
    memset(d->vp.filters[v].lfo_phase, 0, sizeof(d->vp.filters[v].lfo_phase));
    d->vp.filters[v].lfo_armed = false;
    d->vp.filters[v].gain_valid = false;     /* a new voice rises from nothing over its first frame */
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    if (d->vp.filters[v].resampler) {
        src_reset(d->vp.filters[v].resampler);
    }
    d->vp.filters[v].rs_have = 0;
    d->vp.filters[v].rs_pos = 0.0f;
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);
    return m || mcpx_apu_debug_is_muted(v);
}

/* ============================================================
 * Utility functions
 * ============================================================ */

static float clampf(float v, float mn, float mx)
{
    if (v < mn) return mn;
    if (v > mx) return mx;
    return v;
}

/* A volume (1/64 dB steps down) as a gain: straight lines between whole dB, and below -48 dB one line down to nothing
 * at -63 dB, as on the console. Worked out once: powf for eight of them a voice and frame was a share of the APU
 * thread on phones (2026-12-11). */
static float attenuate(uint16_t vol)
{
    static float tab[0x1000];
    static int ready;
    vol &= 0xFFF;
    if (!ready) {
        for (int i = 0; i < 0x1000; i++) {
            int whole = i >> 6;
            float part = (i & 63) / 64.0f;
            float a = powf(10.0f, whole / -20.0f), b = powf(10.0f, (whole + 1) / -20.0f);
            tab[i] = i < 48 * 64 ? a + (b - a) * part
                   : i < 63 * 64 ? powf(10.0f, 48 / -20.0f) * (63 * 64 - i) / (15.0f * 64.0f) : 0.0f;
        }
        ready = 1;
    }
    return tab[vol];
}

/* ============================================================
 * Voice register accessors (read/write voice struct in RAM)
 * ============================================================ */

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    return (ldl_le_phys(address_space_memory, voice + offset) & mask) >>
           ctz32(mask);
}

static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    uint32_t v = ldl_le_phys(address_space_memory, voice + offset) & ~mask;
    stl_le_phys(address_space_memory, voice + offset,
                v | ((val << ctz32(mask)) & mask));
}

/* The voice the frame thread is on: its fields' address, looked up once a voice a frame (mcpx_apu_vp_frame). It reads
 * some sixty of them a voice, and looking the page up for each was a sixth of the sound thread on a phone's cores
 * (2026-12-26). Only the frame thread may use these two; the front end's methods run on the title's threads. */
static uint8_t *s_vs;

static inline uint32_t vs_get(MCPXAPUState *d, uint16_t v, hwaddr offset, uint32_t mask)
{
    if (!s_vs) return voice_get_mask(d, v, offset, mask);
    return (*(volatile uint32_t *)(s_vs + offset) & mask) >> ctz32(mask);
}

static inline void vs_set(MCPXAPUState *d, uint16_t v, hwaddr offset, uint32_t mask, uint32_t val)
{
    volatile uint32_t *p;
    if (!s_vs) { voice_set_mask(d, v, offset, mask, val); return; }
    p = (volatile uint32_t *)(s_vs + offset);
    *p = (*p & ~mask) | ((val << ctz32(mask)) & mask);
}

/* ============================================================
 * Voice off / lock
 * ============================================================ */

static void voice_off(MCPXAPUState *d, uint16_t v)
{
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (stream) {
        assert(v < MCPX_HW_MAX_VOICES);
        assert(d->vp.ssl[v].ssl_index <= 1);
        notifier += d->vp.ssl[v].ssl_index;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

/* Per voice, as in xemu. A title's VOICE_LOCK arrives on its own thread while
 * the frame thread holds d->lock across every voice of a frame, so taking
 * d->lock here made each lock wait out the whole frame. The title only has to
 * wait while the voice processor is working on the voice it locks. */
static void voice_spin_lock(MCPXAPUState *d, uint16_t v)
{
    while (InterlockedCompareExchange(&d->vp.voice_spin[v], 1, 0))
        SwitchToThread();
}

static void voice_spin_unlock(MCPXAPUState *d, uint16_t v)
{
    InterlockedExchange(&d->vp.voice_spin[v], 0);
}

static void voice_lock(MCPXAPUState *d, uint16_t v, bool lock)
{
    assert(v < MCPX_HW_MAX_VOICES);
    voice_spin_lock(d, v);
    d->vp.voice_locked[v] = lock;
    voice_spin_unlock(d, v);
    qemu_cond_signal(&d->cond);
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    return d->vp.voice_locked[v] != 0;
}

/* ============================================================
 * HRIR coefficient setter
 * ============================================================ */

static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               uint8_t value)
{
    int entry = d->vp.hrtf.current_entry;
    d->vp.hrtf.entries[entry].hrir[channel][coeff_idx] = hrtf_tap(value);
    d->vp.hrtf.entries[entry].writes++;
}

/* ============================================================
 * Front-End method dispatch
 * ============================================================ */

/* RECOMP_APU_ROUTE also traces stream feeding: each SSL the title hands a
 * voice (segments and their total samples), and each time a stream voice
 * runs dry, stamped in ms. Capped at 4000 lines. */
static int s_ssl_min_voice;
static int ssl_trace_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *m = getenv("RECOMP_APU_SSL_MIN_VOICE");
        on = apu_env_on("RECOMP_APU_ROUTE");
        s_ssl_min_voice = m ? atoi(m) : 0;
    }
    return on;
}
static unsigned s_ssl_lines;
static void ssl_trace(MCPXAPUState *d, const char *what, int v, int ssl)
{
    unsigned samples = 0;
    int base, count, i;
    static uint16_t per_voice[MCPX_HW_MAX_VOICES];
    if (!ssl_trace_on() || s_ssl_lines >= 8000 || v < s_ssl_min_voice
        || v >= MCPX_HW_MAX_VOICES || per_voice[v] >= 3000) return;
    per_voice[v]++;
    s_ssl_lines++;
    base = d->vp.ssl[v].base[ssl];
    count = d->vp.ssl[v].count[ssl];
    for (i = 0; i < count; i++) {
        hwaddr a = d->regs[NV_PAPU_VPSSLADDR] + (hwaddr)(base + i) * 8;
        samples += (ldl_le_phys(address_space_memory, a + 4) & 0xffff) + 1;
    }
    {
        /* Loudness of the first segment's data as handed over (16-bit). */
        int peak = 0;
        uint32_t nz = 0;
        if (count > 0) {
            hwaddr a = d->regs[NV_PAPU_VPSSLADDR] + (hwaddr)base * 8;
            uint32_t off = ldl_le_phys(address_space_memory, a);
            uint32_t len = (ldl_le_phys(address_space_memory, a + 4) & 0xffff) + 1;
            const int16_t *s = (const int16_t *)mcpx_apu_phys(off);
            for (uint32_t k = 0; s && k < len && k < 4096; k++) {
                int x = s[k] < 0 ? -s[k] : s[k];
                if (x > peak) peak = x;
                if (x > 8) nz++;
            }
            fprintf(stderr, "[APU-SSL] %lu ms v=%d data off=%08X peak=%d loud=%u/%u\n",
                    (unsigned long)GetTickCount(), v, off, peak, nz, len);
        }
    }
    fprintf(stderr, "[APU-SSL] %lu ms v=%d %s ssl=%d base=%d count=%d samples=%u"
            " playing=%d/%d\n", (unsigned long)GetTickCount(), v, what, ssl, base,
            count, samples, d->vp.ssl[v].ssl_index, d->vp.ssl[v].ssl_seg);
}

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;

    d->regs[NV_PAPU_FEDECMETH] = method;
    d->regs[NV_PAPU_FEDECPARAM] = argument;
    unsigned int selected_handle, list;

    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK:
        voice_lock(d, (uint16_t)d->regs[NV_PAPU_FECV], argument & 1);
        break;

    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = argument;
        break;

    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           d->regs[top_reg]);
            d->regs[top_reg] = selected_handle;
        } else {
            unsigned int antecedent_voice =
                GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);
            assert(antecedent_voice != 0xFFFF);

            uint32_t next_handle = voice_get_mask(
                d, (uint16_t)antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, (uint16_t)antecedent_voice,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0;
        d->vp.ssl[selected_handle].ssl_index = 0;

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }

        voice_reset_filters(d, (uint16_t)selected_handle);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        uint16_t rr;
        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_OFF:
        voice_off(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_OFF_HANDLE));
        break;

    case NV1BA0_PIO_VOICE_PAUSE:
        voice_set_mask(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE),
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        break;

    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry =
            GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        break;

    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = argument;
        break;

    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_VBIN, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV0, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV1, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVF, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF, argument);
        break;

    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        /* voice_process reads the entry itself, and again whenever it is written */
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE,
                       GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE));
        break;
    }

    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_DELAY:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_LFO_DELAY, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_MOD:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_MOD, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.inbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.outbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        ssl_trace(d, "set", current_voice, ssl);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        ssl_trace(d, "set", current_voice, ssl);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_SSL: {
        assert((argument & 0x3f) == 0);
        assert(argument < (MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE));
        d->vp.ssl_base_page = argument;
        break;
    }

    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (uint8_t)((argument >> 0) & 0x1f);
        d->vp.hrtf_submix[1] = (uint8_t)((argument >> 8) & 0x1f);
        d->vp.hrtf_submix[2] = (uint8_t)((argument >> 16) & 0x1f);
        d->vp.hrtf_submix[3] = (uint8_t)((argument >> 24) & 0x1f);
        break;

    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = (uint8_t)(argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        break;

    case SE2FE_IDLE_VOICE:
        if (d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FETRAPREASON;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
            /* Latched here, once per trap; update_irq no longer re-derives
             * it from FECTL (see there). */
            qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
            d->set_irq = true;
            apu_irq_stats.traps++;
        }
        break;

    default:
        /* Handle range-based cases that can't use case ranges in MSVC */
        if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
            assert(d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT);
            slot = (method - NV1BA0_PIO_SET_HRIR) / 4;
            uint8_t left0 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
            uint8_t right0 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
            uint8_t left1 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
            uint8_t right1 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
            int coeff_idx = slot * 2;
            set_hrir_coeff_tar(d, 0, coeff_idx, left0);
            set_hrir_coeff_tar(d, 1, coeff_idx, right0);
            set_hrir_coeff_tar(d, 0, coeff_idx + 1, left1);
            set_hrir_coeff_tar(d, 1, coeff_idx + 1, right1);
        } else if (method == NV1BA0_PIO_SET_HRIR_X) {
            assert(d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT);
            uint8_t left30 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
            uint8_t right30 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
            int16_t itd = (int16_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
            set_hrir_coeff_tar(d, 0, 30, left30);
            set_hrir_coeff_tar(d, 1, 30, right30);
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
        } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
                   method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
            assert((method & 0x3) == 0);
            hwaddr addr = d->regs[NV_PAPU_VPSSLADDR]
                          + (d->vp.ssl_base_page * 8)
                          + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
            stl_le_phys(address_space_memory, addr, argument);
        } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
                   method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
            assert((method & 3) == 0);
            slot = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
            d->vp.submix_headroom[slot] =
                (uint8_t)(argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        } else if ((method >= NV1BA0_PIO_SET_OUTBUF_BA &&
                    method < NV1BA0_PIO_SET_OUTBUF_BA + 32) ||
                   (method >= NV1BA0_PIO_SET_OUTBUF_LEN &&
                    method < NV1BA0_PIO_SET_OUTBUF_LEN + 32)) {
            /* Outbuf base/length - ignore for now */
        } else {
            /* Unknown method - silently ignore */
            DPRINTF("Unknown FE method: 0x%08X arg=0x%08X\n", method, argument);
        }
        break;
    }
}

/* ============================================================
 * VP MMIO read/write (exposed to apu_core.c)
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque; (void)size;

    switch (addr) {
    case NV1BA0_PIO_FREE:
        return 0x80; /* Always pretend queue is empty */
    default:
        break;
    }
    return 0;
}

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    /* Dispatch known methods through fe_method */
    fe_method(d, (uint32_t)addr, (uint32_t)val);
}

/* ============================================================
 * SGE data pointer resolution
 * ============================================================ */

/* Which copy each scatter-gather entry names.
 *
 * Here a physical page number below 64 MB can name two pages: a heap page
 * (its number is its address) and a page of the separate contiguous window.
 * mcpx_apu_phys settles that from a record kept per page, and where a heap
 * page with the number was named (MmGetPhysicalAddress) while the window page
 * with it is allocated too, it answers RAM. That is wrong for a window buffer
 * whose numbers a named heap block shares: the title's movie player keeps its
 * sound ring in Halo 2's pinned window block, and when a sound bank in the
 * heap had been named on the same numbers, the VP played the bank's RAM copy
 * of those pages while Bink wrote the window copy -- the title-screen attract
 * movie came out silent, or cut in and out where only some of the ring's
 * pages collided, depending on where things landed that run (2026-12-20).
 *
 * DirectSound fills an entry right after naming its page, so the name made
 * last for that page says which copy the entry means. Entries are scanned
 * every 4th frame (sge_scan) and when the VP reads them (get_data_ptr); an
 * entry whose value changed takes that answer then, for an ambiguous page
 * only; any other page keeps mcpx_apu_phys's rule.
 * The answer rides in bits 32-33 of the address get_data_ptr returns
 * (1 RAM, 2 window), which mcpx_apu_phys reads before masking. */
#define SGE_TRACK 4096u
const volatile uint8_t *xbox_PhysLastTranslationMap(void);   /* kernel_memory.c */
const volatile uint8_t *xbox_ContiguousPageMap(void);        /* xbox_memory_layout.c */
int xbox_PhysRamPageNamed(uint32_t pa);
static uint32_t s_sge_val[SGE_TRACK];
static uint8_t  s_sge_kind[SGE_TRACK];
static uint8_t  s_sge_seen[SGE_TRACK];

static uint8_t sge_kind_for(uint32_t prd)
{
    uint32_t a = prd & 0x0FFFFFFFu;
    uint8_t last;
    if (a >= (64u << 20) || !xbox_PhysRamPageNamed(a) || !xbox_ContiguousPageMap()[a >> 12])
        return 0;
    last = xbox_PhysLastTranslationMap()[a >> 12];
    return last == 1 || last == 2 ? last : 0;
}

static void sge_capture(unsigned int entry, uint32_t prd)
{
    uint8_t k = sge_kind_for(prd);
    static int said;
    if (k && s_sge_kind[entry] != k && said < 12) {
        said++;
        fprintf(stderr, "[APU] SGE %u -> %08X: page named both as RAM and window; the entry means the %s\n",
                entry, prd, k == 2 ? "window" : "RAM");
    }
    s_sge_val[entry] = prd;
    s_sge_kind[entry] = k;
    s_sge_seen[entry] = 1;
}

static int vp_silent(void);   /* below: RECOMP_APU_SILENT */

/* Once a frame: entries the title rewrote since the last look take their
 * answer while the title's own name for the page is still the latest. */
static void sge_scan(MCPXAPUState *d)
{
    static unsigned int frame;
    hwaddr base = d->regs[NV_PAPU_VPSGEADDR];
    const uint8_t *page = NULL;
    unsigned int i;
    if (!base || ++frame % 4u) return;   /* every 4th frame: ~2.7 ms */
    if (vp_silent()) return;             /* a dedicated server reads no samples: which copy an entry means is moot */
    for (i = 0; i < SGE_TRACK; i++) {
        uint32_t prd;
        hwaddr at = base + i * 8u;
        if (!page || !(at & 0xFFFu))      /* the table's pages, one lookup each */
            page = mcpx_apu_phys(at & ~(hwaddr)0xFFFu);
        prd = *(const uint32_t *)(page + (at & 0xFFFu));
        if (!s_sge_seen[i] || s_sge_val[i] != prd)
            sge_capture(i, prd);
    }
}

static hwaddr get_data_ptr(hwaddr sge_base, unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address =
        ldl_le_phys(address_space_memory, sge_base + entry * 4 * 2);
    hwaddr r = prd_address + addr % TARGET_PAGE_SIZE;
    if (entry < SGE_TRACK) {
        if (!s_sge_seen[entry] || s_sge_val[entry] != prd_address)
            sge_capture(entry, prd_address);
        if (s_sge_kind[entry])
            r = (uint32_t)r | ((hwaddr)s_sge_kind[entry] << 32);
    }
    return r;
}

/* ============================================================
 * Envelope processing
 * ============================================================ */

/* One of a voice's two envelopes, a step a frame (1,500 a second). Its level moves in 2048ths; RAM holds the byte the
 * console shows. Shapes measured on hardware by others: the attack is a line over 16 R frames; decay and release fall
 * by e^(-1/2R) a frame; a release leaves that curve at 11 R for a line that ends at 15 R. The filter envelope rests at
 * 0 when off, the loudness one at full. */
static float voice_step_envelope(MCPXAPUState *d, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    const bool loudness = count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT;
    uint32_t cur = vs_get(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask), next = cur;
    uint32_t count, left;
    float level = 1.0f;

    if (cur == NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF) {
        level = loudness ? 1.0f : 0.0f;
        vs_set(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        vs_set(d, v, lvl_reg, lvl_mask, loudness ? 0xFF : 0);
        return level;
    }
    if (cur == NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE) {
        if (loudness) voice_off(d, v);
        return 0.0f;
    }
    count = left = vs_get(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);

    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY:
        level = 0.0f;
        if (count) left = count - 1; else next++;
        break;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint32_t len = 16 * vs_get(d, v, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        left = count < 0xFFFF ? count + 1 : count;
        if (left < len) {
            level = (float)left / (float)len;
        } else {
            next++;
            left = 16 * vs_get(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
        }
        break;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD:
        if (count) left = count - 1; else next++;
        break;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint32_t r = vs_get(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        float rest = vs_get(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL) / 255.0f;
        if (r) {
            left = count < 0xFFFF ? count + 1 : count;
            level = expf(-(float)left / (2.0f * r));
        }
        if (!r || level <= rest) {
            if (r) level = rest;
            next++;
            left = 0;
        }
        break;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint32_t s = vs_get(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        vs_set(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        vs_set(d, v, lvl_reg, lvl_mask, s);
        return s / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        /* the count runs down from 16 R; the level byte stays where the release began */
        uint32_t r = vs_get(d, v, rr_reg, rr_mask);
        uint32_t t = 16 * r > count ? 16 * r - count : 0;
        float from, line;
        if (!r || t >= 15 * r) {
            vs_set(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur + 1);
            vs_set(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
            return 0.0f;
        }
        vs_set(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count ? count - 1 : 0);
        from = (float)vs_get(d, v, lvl_reg, lvl_mask) / 255.0f;
        line = from * (float)(15 * r - t) / (1024.0f * r);
        if (t >= 11 * r) return line;
        level = from * expf(-(float)t / (2.0f * r));
        return level > line ? level : line;
    }

    default:
        fprintf(stderr, "[APU] Unknown envelope state 0x%x\n", cur);
        return 0.0f;
    }

    if (next != cur) vs_set(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, next);
    vs_set(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, left);
    vs_set(d, v, lvl_reg, lvl_mask, (uint32_t)(level * 255.0f));
    return level;
}

/* A voice's two slow oscillators (tremolo, vibrato, a moving filter), a step a frame: triangles that rise first, each
 * starting after its own delay. down: volume steps (1/64 dB), pitch and cutoff: 1/4096 octave. */
static void voice_step_lfos(MCPXAPUState *d, uint16_t v, float *down, float *pitch, float *cutoff)
{
    MCPXAPUVoiceFilter *f = &d->vp.filters[v];
    uint32_t env = vs_get(d, v, NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFFu);
    uint32_t mod = vs_get(d, v, NV_PAVS_VOICE_TAR_LFO_MOD, 0xFFFFFFFFu);
    float w[2] = { 0.0f, 0.0f };
    *down = *pitch = *cutoff = 0.0f;
    if (!f->lfo_armed) {
        uint32_t misc = vs_get(d, v, NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFFu);
        uint32_t wait = vs_get(d, v, NV_PAVS_VOICE_PAR_LFO_DELAY, 0xFFFFFFFFu);
        f->lfo_wait[0] = misc & NV_PAVS_VOICE_CFG_MISC_LFOA_DELAY ? (uint16_t)(wait & 0x7FFF) : 0;
        f->lfo_wait[1] = misc & NV_PAVS_VOICE_CFG_MISC_LFOF_DELAY ? (uint16_t)(wait >> 16 & 0x7FFF) : 0;
        f->lfo_armed = true;
    }
    for (int k = 0; k < 2; k++) {
        if (f->lfo_wait[k]) { f->lfo_wait[k]--; continue; }
        f->lfo_phase[k] += (uint16_t)(env >> (k ? 22 : 12) & 0x3FF);
        /* a quarter turn on, the triangle is the distance from the far side */
        w[k] = 1.0f - fabsf((float)(int16_t)(f->lfo_phase[k] - 0x4000)) / 16384.0f;
    }
    if (!mod) return;                                   /* nearly every voice */
    *down   = (int8_t)(mod & 0xFF) * 8.0f * w[0];
    *pitch  = ((int8_t)(mod >> 8 & 0xFF) * w[0] + (int8_t)(mod >> 24 & 0xFF) * w[1]) * 32.0f;
    *cutoff = (int8_t)(mod >> 16 & 0xFF) * 256.0f * w[0];
}

/* ============================================================
 * Per-voice source statistics (RECOMP_APU_TRACE)
 *
 * What each voice fed the mixer over the last second: its format word, where
 * its data was read from and how that address resolved, the amplitude
 * envelope and the first two volumes/bins, plus the RMS and zero-crossing
 * rate of the fetched samples. The zero-crossing rate separates music
 * (~0.1-0.2) from white noise (~0.5) without a spectrum, so a voice that
 * reads garbage shows up by itself.
 *
 * RECOMP_APU_VOICE_DUMP=<voice> also writes that voice's fetched samples,
 * before gain, as raw s16 stereo 48 kHz to RECOMP_APU_VOICE_DUMP_FILE
 * (default voice_dump.raw in the working directory).
 * ============================================================ */

struct VpVoiceStat {
    uint32_t frames, zc;
    double   sq;
    float    last, ea, rate;
    uint32_t addr, fmt;
    uint16_t vol0, vol1;
    uint8_t  bin0, bin1;
    const char *cls;
};
static struct VpVoiceStat s_vstat[MCPX_HW_MAX_VOICES];
static int s_vstat_on = -1;
static int s_vdump_voice = -1;      /* -2: every voice, one file each */
static FILE *s_vdump;
static FILE *s_vdump_all[MCPX_HW_MAX_VOICES];
static uint8_t s_vdump_failed[MCPX_HW_MAX_VOICES]; /* open failed: no retry */
static char s_vdump_prefix[512];
static unsigned s_vstat_frames, s_vstat_secs;

static void vp_stat_init(void)
{
    const char *e;
    s_vstat_on = apu_env_on("RECOMP_APU_TRACE");
    e = getenv("RECOMP_APU_VOICE_DUMP");
    if (e && *e) {
        const char *path = getenv("RECOMP_APU_VOICE_DUMP_FILE");
        if (!strcmp(e, "all")) {
            /* RECOMP_APU_VOICE_DUMP=all: <file>.<voice>.raw for each voice
             * that renders anything (voice slots are not stable between
             * runs, so a sound cannot be picked by number in advance). */
            s_vdump_voice = -2;
            snprintf(s_vdump_prefix, sizeof(s_vdump_prefix), "%s",
                     path && *path ? path : "voice_dump");
            fprintf(stderr, "[APU] voice dump: every voice -> %s.<voice>.raw\n",
                    s_vdump_prefix);
            return;
        }
        s_vdump_voice = atoi(e);
        s_vdump = fopen(path && *path ? path : "voice_dump.raw", "wb");
        fprintf(stderr, "[APU] voice dump: voice %d -> %s\n", s_vdump_voice,
                s_vdump ? (path && *path ? path : "voice_dump.raw") : "(open failed)");
    }
}

static void vp_stat_samples(uint32_t v, const float samples[][2], int n,
                            hwaddr first_addr, uint32_t fmt)
{
    struct VpVoiceStat *s = &s_vstat[v];
    if (s_vstat_on < 0) vp_stat_init();
    if (!s_vstat_on && (int)v != s_vdump_voice && s_vdump_voice != -2) return;
    if (n <= 0) return;
    if (s->frames == 0) {
        s->addr = (uint32_t)first_addr;
        s->cls = mcpx_apu_phys_class(first_addr);
        s->fmt = fmt;
    }
    for (int i = 0; i < n; i++) {
        float x = samples[i][0];
        s->sq += (double)x * x;
        if ((x < 0) != (s->last < 0)) s->zc++;
        s->last = x;
    }
    s->frames += (uint32_t)n;
    if (s_vdump_voice == -2 && !s_vdump_all[v] && !s_vdump_failed[v]) {
        char name[600];
        snprintf(name, sizeof(name), "%s.%u.raw", s_vdump_prefix, (unsigned)v);
        s_vdump_all[v] = fopen(name, "wb");
        s_vdump_failed[v] = s_vdump_all[v] == NULL;
    }
    {
        FILE *df = s_vdump_voice == -2 ? s_vdump_all[v]
                 : (int)v == s_vdump_voice ? s_vdump : NULL;
        int16_t out[NUM_SAMPLES_PER_FRAME * 2];
        int m = n < NUM_SAMPLES_PER_FRAME ? n : NUM_SAMPLES_PER_FRAME;
        if (!df)
            return;
        for (int i = 0; i < m; i++) {
            for (int c = 0; c < 2; c++) {
                float x = samples[i][c] * 32767.0f;
                if (x > 32767.0f) x = 32767.0f;
                if (x < -32768.0f) x = -32768.0f;
                out[2 * i + c] = (int16_t)x;
            }
        }
        fwrite(out, sizeof(int16_t) * 2, (size_t)m, df);
    }
}

static void vp_stat_report(void)
{
    if (s_vstat_on <= 0 && s_vdump_voice == -1) return;
    if (++s_vstat_frames % 1500) return;
    /* Flush the dumps once a second, trace or not: a watchdog _exit or a
     * crash skips the stdio buffers. */
    if (s_vdump) fflush(s_vdump);
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (s_vdump_all[v]) fflush(s_vdump_all[v]);
    if (s_vstat_on <= 0) return;
    s_vstat_secs++;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpVoiceStat *s = &s_vstat[v];
        if (!s->frames) continue;
        fprintf(stderr, "[APU-VSTAT] t=%us v=%u fmt=%08X stream=%u st=%u ss=%u cs=%u spb=%u"
                " rate=%.3f ea=%.2f vol=%03X/%03X bin=%u/%u addr=%08X %s"
                " frames=%u rms=%.0f zcr=%.2f\n",
                s_vstat_secs, v, s->fmt,
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK)),
                s->rate, s->ea, s->vol0, s->vol1, s->bin0, s->bin1, s->addr,
                s->cls ? s->cls : "?", s->frames,
                sqrt(s->sq / s->frames) * 32768.0, (double)s->zc / s->frames);
        s->frames = 0; s->zc = 0; s->sq = 0;
    }
}

/* ============================================================
 * Ring monitor (RECOMP_APU_RING)
 *
 * A title that streams compressed audio decodes it on the CPU into a looping
 * PCM buffer voice and keeps writing ahead of the play cursor. If the writer
 * falls behind, the VP plays the previous lap's data again: no digital zero,
 * nothing a check on the mix can see, and only a stutter to the ear.
 *
 * Each looping PCM buffer is split into 1 KB blocks, and the samples the VP
 * fetches are hashed per block as it plays them. When the cursor leaves a
 * block it played whole, that hash is compared with the one from the
 * block's previous play. Once some block of a buffer has played differently
 * on two laps, the buffer is a ring (one loaded once and looped -- a sound
 * effect -- never changes and is never judged). In a ring, a non-silent
 * block that plays exactly as it did one lap before is a stale-lap replay.
 *
 * "lead" is how far ahead of the cursor the writer is: the blocks after the
 * one being entered whose memory has changed since they were last played,
 * in source frames.
 *
 *   [APU-RING] stale v=<voice> blk=<b>/<n> lap=<laps> ms=<wall ms>
 *       first 200 stale-lap replays
 *   [APU-RING] t=<s> v=<voice> bytes=<ring size> entries=<blocks played>
 *       stale=<this second> stale_total=<run> lead_min=<frames> lead_avg=<frames>
 *       once a VP second for each ring that played
 * ============================================================ */

#define RING_BLK      1024u
#define RING_MAX_BLKS 1024u

struct VpRing {
    uint32_t ba, bytes, nblk;
    uint32_t cur;                 /* block being played, ~0: none */
    uint32_t cur_frames;          /* frames of it played so far */
    uint64_t acc;                 /* hash of those frames */
    bool     acc_sound;
    uint32_t laps;
    bool     dynamic;
    uint32_t entries, stale, stale_total;
    uint32_t lead_min, lead_n;
    uint64_t lead_sum;
    uint64_t played[RING_MAX_BLKS];   /* hash of its last whole play */
    uint64_t mem[RING_MAX_BLKS];      /* memory hash when it was last entered */
    uint8_t  seen[RING_MAX_BLKS];     /* bit 0: played, bit 1: mem valid */
};
static struct VpRing *s_ring[MCPX_HW_MAX_VOICES];
static int s_ring_on = -1;
static unsigned s_ring_logged;
static unsigned s_ring_frames, s_ring_secs;

static uint64_t ring_hash_block(MCPXAPUState *d, uint32_t ba, uint32_t off,
                                uint32_t len)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    while (len) {
        uint32_t lin = ba + off;
        uint32_t run = TARGET_PAGE_SIZE - lin % TARGET_PAGE_SIZE;
        if (run > len) run = len;
        const uint8_t *p = mcpx_apu_phys(
            get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, lin));
        uint32_t i = 0;
        for (; i + 8 <= run; i += 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < run; i++)
            h = (h ^ p[i]) * 0x100000001B3ull;
        off += run;
        len -= run;
    }
    return h;
}

/* The cursor left block r->cur. */
static void ring_close_block(struct VpRing *r, uint32_t v, uint32_t frames_per_blk)
{
    uint32_t b = r->cur;
    if (b == ~0u || r->cur_frames < frames_per_blk)
        return;                              /* not played whole */
    if (r->seen[b] & 1) {
        if (r->acc != r->played[b]) {
            r->dynamic = true;
        } else if (r->dynamic && r->acc_sound) {
            r->stale++;
            r->stale_total++;
            if (s_ring_logged < 200) {
                s_ring_logged++;
                fprintf(stderr, "[APU-RING] stale v=%u blk=%u/%u lap=%u ms=%llu\n",
                        v, b, r->nblk, r->laps,
                        (unsigned long long)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) / 1000));
            }
        }
    }
    r->played[b] = r->acc;
    r->seen[b] |= 1;
}

/* The VP fetched n frames of a looping PCM buffer voice, the first at
 * offset first; frames are frame_bytes apart in the buffer. */
static void vp_ring_check(MCPXAPUState *d, uint32_t v, uint32_t ba,
                          uint32_t ebo, uint32_t frame_bytes, uint32_t first,
                          const float samples[][2], int n)
{
    struct VpRing *r;
    uint32_t bytes = (ebo + 1) * frame_bytes;
    uint32_t fpb;

    if (s_ring_on < 0)
        s_ring_on = apu_env_on("RECOMP_APU_RING");
    if (!s_ring_on || v >= MCPX_HW_MAX_VOICES || bytes < 2 * RING_BLK ||
        frame_bytes == 0 || RING_BLK % frame_bytes)
        return;
    fpb = RING_BLK / frame_bytes;
    r = s_ring[v];
    if (!r) {
        r = s_ring[v] = calloc(1, sizeof(*r));
        if (!r) return;
        r->ba = ~0u;
    }
    if (r->ba != ba || r->bytes != bytes) {   /* a new buffer on this voice */
        uint32_t keep_total = r->stale_total;
        memset(r, 0, sizeof(*r));
        r->ba = ba;
        r->bytes = bytes;
        r->nblk = bytes / RING_BLK;           /* a partial last block is skipped */
        if (r->nblk > RING_MAX_BLKS) r->nblk = RING_MAX_BLKS;
        r->cur = ~0u;
        r->lead_min = ~0u;
        r->stale_total = keep_total;
    }

    for (int i = 0; i < n; i++) {
        uint32_t b = (first + (uint32_t)i) / fpb;
        if (b != r->cur) {
            ring_close_block(r, v, fpb);
            if (b < r->cur && r->cur != ~0u)
                r->laps++;
            r->cur = b;
            r->cur_frames = 0;
            r->acc = 0x9E3779B97F4A7C15ull;
            r->acc_sound = false;
            if (b < r->nblk) {
                /* Entering b: the writer's lead, then b's memory hash. */
                uint64_t h = ring_hash_block(d, ba, b * RING_BLK, RING_BLK);
                r->entries++;
                if (r->dynamic) {
                    uint32_t k, lead = 0;
                    for (k = 1; k < r->nblk; k++) {
                        uint32_t bb = (b + k) % r->nblk;
                        if (!(r->seen[bb] & 2))
                            break;
                        if (ring_hash_block(d, ba, bb * RING_BLK, RING_BLK) == r->mem[bb])
                            break;
                        lead++;
                    }
                    lead *= fpb;
                    if (lead < r->lead_min) r->lead_min = lead;
                    r->lead_sum += lead;
                    r->lead_n++;
                }
                r->mem[b] = h;
                r->seen[b] |= 2;
            }
        }
        if (b >= r->nblk)
            continue;
        {
            uint32_t w[2];
            memcpy(w, samples[i], sizeof(w));
            r->acc = (r->acc ^ (((uint64_t)w[0] << 32) | w[1])) * 0x100000001B3ull;
            r->acc ^= r->acc >> 29;
            if (w[0] | w[1]) r->acc_sound = true;
            r->cur_frames++;
        }
    }
}

static void vp_ring_report(unsigned secs)
{
    if (s_ring_on <= 0) return;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpRing *r = s_ring[v];
        if (!r || !r->entries || !r->dynamic) {
            if (r) r->entries = 0;
            continue;
        }
        fprintf(stderr, "[APU-RING] t=%us v=%u bytes=%u entries=%u stale=%u"
                " stale_total=%u lead_min=%u lead_avg=%llu\n",
                secs, v, r->bytes, r->entries, r->stale, r->stale_total,
                r->lead_n ? r->lead_min : 0,
                (unsigned long long)(r->lead_n ? r->lead_sum / r->lead_n : 0));
        r->entries = 0;
        r->stale = 0;
        r->lead_min = ~0u;
        r->lead_sum = 0;
        r->lead_n = 0;
    }
}


/* ============================================================
 * Stream starvation monitor (RECOMP_APU_STARVE)
 *
 * A stream voice whose current SSL holds no segments plays nothing until the
 * title queues one (voice_get_samples, count == 0 on a persistent voice).
 * Counted per voice, with each starve spell's length in VP frames, and the
 * frames where the whole VP output was digital zero right after sound:
 *   [APU-STARVE] t=<s> v=<voice> frames=<starved> spells=<n> max=<frames>
 *   [APU-STARVE] t=<s> gaps=<silent frames after sound> gap_starving=<of
 *       them, frames with some stream voice starving>
 * ============================================================ */
static int s_starve_on = -1;
static uint32_t s_starve_frames[MCPX_HW_MAX_VOICES];
static uint32_t s_starve_spells[MCPX_HW_MAX_VOICES];
static uint32_t s_starve_run[MCPX_HW_MAX_VOICES];
static uint32_t s_starve_max[MCPX_HW_MAX_VOICES];
static uint32_t s_starve_this_frame;
static float s_vpeak_prev[MCPX_HW_MAX_VOICES], s_vpeak_cur[MCPX_HW_MAX_VOICES];
static uint8_t s_vwhy[MCPX_HW_MAX_VOICES];   /* 0 mixed, 1 paused, 2 inactive in fetch, 3 inactive after, 4 muted, 9 not visited */
static float s_vea[MCPX_HW_MAX_VOICES];
static int s_vcount[MCPX_HW_MAX_VOICES];
static unsigned s_gap_logs;
static uint32_t s_gap_frames, s_gap_starving, s_starve_vframes, s_starve_secs;
static uint32_t s_since_loud = 1000;
static int starve_on(void)
{
    if (s_starve_on < 0) {
        const char *e = getenv("RECOMP_APU_STARVE");
        s_starve_on = (e && *e && strcmp(e, "0")) ? 1 : 0;
    }
    return s_starve_on;
}
static void starve_mark(uint32_t v)
{
    if (!starve_on() || v >= MCPX_HW_MAX_VOICES) return;
    s_starve_frames[v]++;
    if (s_starve_run[v]++ == 0) s_starve_spells[v]++;
    if (s_starve_run[v] > s_starve_max[v]) s_starve_max[v] = s_starve_run[v];
    s_starve_this_frame++;
}
static void starve_fed(uint32_t v)
{
    if (v < MCPX_HW_MAX_VOICES) s_starve_run[v] = 0;
}
static void starve_frame_end(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    if (!starve_on()) return;
    bool loud = false;
    for (int b = 0; b < NUM_MIXBINS && !loud; b++)
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            if (mixbins[b][i] != 0.0f) { loud = true; break; }
    /* a silent frame within 32 frames of sound counts as a gap frame */
    if (loud) {
        s_since_loud = 0;
    } else if (s_since_loud < 32) {
        if (s_since_loud == 0 && s_gap_logs < 80) {
            s_gap_logs++;
            fprintf(stderr, "[APU-GAP] #%u vframe=%u:", s_gap_logs, s_starve_vframes);
            for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++)
                if (s_vpeak_prev[v] > 0.0f)
                    fprintf(stderr, " v%u(prev=%.4f why=%u ea=%.3f got=%d)", v,
                            s_vpeak_prev[v], s_vwhy[v], s_vea[v], s_vcount[v]);
            fprintf(stderr, "\n");
        }
        s_since_loud++;
        s_gap_frames++;
        if (s_starve_this_frame) s_gap_starving++;
    }
    s_starve_this_frame = 0;
    memcpy(s_vpeak_prev, s_vpeak_cur, sizeof(s_vpeak_prev));
    memset(s_vpeak_cur, 0, sizeof(s_vpeak_cur));
    memset(s_vwhy, 9, sizeof(s_vwhy));
    if (++s_starve_vframes % 1500) return;
    s_starve_secs++;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        if (!s_starve_frames[v]) continue;
        fprintf(stderr, "[APU-STARVE] t=%u v=%u frames=%u spells=%u max=%u\n",
                s_starve_secs, v, s_starve_frames[v], s_starve_spells[v], s_starve_max[v]);
        s_starve_frames[v] = s_starve_spells[v] = s_starve_max[v] = 0;
    }
    fprintf(stderr, "[APU-STARVE] t=%u gaps=%u gap_starving=%u\n",
            s_starve_secs, s_gap_frames, s_gap_starving);
    s_gap_frames = s_gap_starving = 0;
}

/* ============================================================
 * Sample fetching from voice buffers
 * ============================================================ */

/* RECOMP_APU_SILENT=1 (a dedicated server: nobody listens). Voices still move on -- their positions, loops, ends
 * and stream buffers, which the title follows -- but no sample is read or decoded, and no filter, 3D sound or
 * mixing runs. */
static int vp_silent(void)
{
    static int silent = -1;
    if (silent < 0) {
        const char *e = getenv("RECOMP_APU_SILENT");
        silent = e && e[0] == '1';
    }
    return silent;
}
int mcpx_apu_vp_silent(void) { return vp_silent(); }   /* apu_dsp.c: no output mixdown either */

/* The block each voice decoded last. A block is 65 samples and a frame asks for about 30, so each was decoded two or
 * three times over; the same bytes give the same samples. Frame thread only, like everything below. */
static struct {
    uint8_t bytes[72];                  /* one block a channel, as the console's own formats have */
    int16_t pcm[140];                   /* what the decoder writes for 72 bytes: 137 mono, 65 a channel stereo */
    uint8_t size, channels;             /* size 0: nothing kept */
} s_adpcm_last[MCPX_HW_MAX_VOICES];

static int voice_get_samples(MCPXAPUState *d, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size = vs_get(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 };
    unsigned int container_size_index = vs_get(
        d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool paused = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    bool loop = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                               NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    uint32_t ebo = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    unsigned int samples_per_block =
        1 + vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;

    int ssl_index = 0, ssl_seg = 0, page = 0, count = 0;
    int seg_len = 0, seg_cs = 0, seg_spb = 0, seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;

    int adpcm_block_index = -1;
    /* Room for the largest block the MCPX accepts (see the check below). */
    uint32_t adpcm_block[36 * ADPCM_MAX_BLOCKS / 4];
    int16_t adpcm_buf[65 * ADPCM_MAX_BLOCKS * 2];
    const int16_t *adpcm_decoded = adpcm_buf;

    vs_set(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) return -1;

    if (stream) {
        if (!persist) {
            int eacur = vs_get(d, (uint16_t)v, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                voice_off(d, (uint16_t)v);
                return -1;
            }
        }

        assert(!loop);
        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        if (count == 0) {
            vs_set(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                voice_off(d, (uint16_t)v);
            } else {
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE +
                                  d->vp.ssl[v].ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            if (ssl_trace_on() && s_ssl_lines < 8000 && !s_starve_run[v] && (int)v >= s_ssl_min_voice) {
                s_ssl_lines++;
                fprintf(stderr, "[APU-SSL] %lu ms v=%u dry ssl=%d\n",
                        (unsigned long)GetTickCount(), v, d->vp.ssl[v].ssl_index);
            }
            starve_mark(v);
            return -1;
        }
        starve_fed(v);

        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] + page * 8;
        segment_offset = ldl_le_phys(address_space_memory, addr);
        segment_length = ldl_le_phys(address_space_memory, addr + 4);
        assert(segment_offset != 0);
        assert(segment_length != 0);
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }
        assert(seg_len > 0);
        ebo = seg_len - 1;
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    if (adpcm) {
        /* The block is 36 bytes per channel times the descriptor's 5-bit
         * samples-per-block field, read into the fixed buffers above. A
         * value past what they hold overran the stack. */
        if (samples_per_block > ADPCM_MAX_BLOCKS) {
            static int warned;
            if (!warned++)
                fprintf(stderr, "[APU] voice %u: ADPCM samples per block %u "
                        "is above %d; voice skipped\n",
                        v, samples_per_block, ADPCM_MAX_BLOCKS);
            return -1;
        }
        block_size = 36;
    } else {
        block_size = container_size;
    }
    block_size *= samples_per_block;

    int sample_count = 0;
    hwaddr stat_addr = 0, at;
    const uint8_t *page_ptr = NULL;
    uint32_t page_lin = 0;
    if (vp_silent()) {             /* step the position only: the samples would go nowhere */
        if (cbo <= ebo && num_samples_requested > 0) {
            uint32_t left = ebo - cbo + 1;
            sample_count = left < (uint32_t)num_samples_requested ? (int)left : num_samples_requested;
            cbo += (uint32_t)sample_count;
        }
    } else
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        if (sample_count == 0 && s_vstat_on != 0) {
            uint32_t lin = adpcm ? (cbo / ADPCM_SAMPLES_PER_BLOCK) * (uint32_t)block_size
                                 : cbo * (uint32_t)block_size;
            stat_addr = stream ? segment_offset + lin
                               : get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                              0xFFFFFFFF, ba + lin);
        }
        if (adpcm) {
            unsigned int block_index = cbo / ADPCM_SAMPLES_PER_BLOCK;
            unsigned int block_position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            if (adpcm_block_index != (int)block_index) {
                uint32_t linear_addr = block_index * (uint32_t)block_size;
                if (stream) {
                    hwaddr addr = segment_offset + linear_addr;
                    memcpy(adpcm_block, mcpx_apu_phys(addr),
                           block_size);
                } else if (((ba + linear_addr) & 0xFFFu) + block_size <= 0x1000u &&
                           !((at = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, ba + linear_addr)) & 3u) &&
                           (at & 0xFFFu) == ((ba + linear_addr) & 0xFFFu)) {
                    /* the whole block in one page: one look-up */
                    memcpy(adpcm_block, mcpx_apu_phys_fast(at), block_size);
                } else {
                    linear_addr += ba;
                    for (unsigned int word_index = 0;
                         word_index < (9 * samples_per_block); word_index++) {
                        hwaddr addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR],
                                                   0xFFFFFFFF, linear_addr);
                        adpcm_block[word_index] =
                            ldl_le_phys(address_space_memory, addr);
                        linear_addr += 4;
                    }
                }
                if (block_size <= sizeof(s_adpcm_last[v].bytes)) {
                    adpcm_decoded = s_adpcm_last[v].pcm;
                    if (s_adpcm_last[v].size != block_size || s_adpcm_last[v].channels != channels ||
                        memcmp(s_adpcm_last[v].bytes, adpcm_block, block_size)) {
                        adpcm_decode_block(s_adpcm_last[v].pcm, (uint8_t *)adpcm_block, block_size, channels);
                        memcpy(s_adpcm_last[v].bytes, adpcm_block, block_size);
                        s_adpcm_last[v].size = (uint8_t)block_size;
                        s_adpcm_last[v].channels = (uint8_t)channels;
                    }
                } else {
                    adpcm_decode_block(adpcm_buf, (uint8_t *)adpcm_block, block_size, channels);
                }
                adpcm_block_index = block_index;
            }

            /* the rest of the block, as far as it is wanted; the loop steps past the last one */
            {
                uint32_t run = ADPCM_SAMPLES_PER_BLOCK - block_position, left = ebo - cbo;
                const int16_t *s = adpcm_decoded + block_position * channels;
                if (run > (uint32_t)(num_samples_requested - sample_count))
                    run = (uint32_t)(num_samples_requested - sample_count);
                if (run - 1 > left) run = left + 1;
                for (uint32_t k = 0; k < run; k++, s += channels) {
                    samples[sample_count + k][0] = int16_to_float(s[0]);
                    samples[sample_count + k][1] = int16_to_float(s[channels - 1]);
                }
                sample_count += (int)run - 1;
                cbo += run - 1;
            }
            continue;
        } else {
            hwaddr addr;
            uint32_t lin = (stream ? (uint32_t)segment_offset : ba) + cbo * (uint32_t)block_size;
            if (sample_size == NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 && container_size == 2 &&
                (lin & 0xFFFu) + 2u * channels <= 0x1000u) {
                /* 16-bit samples: the page is looked up once, not each sample */
                if (!page_ptr || lin >> 12 != page_lin) {
                    at = stream ? segment_offset + cbo * block_size
                                : get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, lin);
                    page_ptr = (at & 0xFFFu) == (lin & 0xFFFu) ? mcpx_apu_phys_fast(at) - (lin & 0xFFFu) : NULL;
                    page_lin = lin >> 12;
                }
                if (page_ptr) {
                    const uint16_t *s = (const uint16_t *)(page_ptr + (lin & 0xFFFu));
                    samples[sample_count][0] = int16_to_float((int16_t)s[0]);
                    samples[sample_count][1] = stereo ? int16_to_float((int16_t)s[1]) : samples[sample_count][0];
                    continue;
                }
            }
            if (stream) {
                addr = segment_offset + cbo * block_size;
            } else {
                uint32_t linear_addr = ba + cbo * (uint32_t)block_size;
                addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF,
                                    linear_addr);
            }

            for (unsigned int channel = 0; channel < channels; channel++) {
                uint32_t ival;
                float fval;
                switch (sample_size) {
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                    ival = ldub_phys(address_space_memory, addr);
                    fval = uint8_to_float((uint8_t)(ival & 0xff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                    ival = lduw_le_phys(address_space_memory, addr);
                    fval = int16_to_float((int16_t)(ival & 0xffff));
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int24_to_float(ival);
                    break;
                case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                    ival = ldl_le_phys(address_space_memory, addr);
                    fval = int32_to_float(ival);
                    break;
                default:
                    fval = 0.0f;
                    break;
                }
                samples[sample_count][channel] = fval;
                addr += container_size;
            }
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    if (!vp_silent())
    vp_stat_samples(v, samples, sample_count, stat_addr,
                    vs_get(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT,
                                   0xFFFFFFFF));
    if (!stream && loop && !adpcm && sample_count > 0 && !vp_silent())
        vp_ring_check(d, v, ba, ebo, (uint32_t)block_size,
                      cbo - (uint32_t)sample_count, samples, sample_count);

    if (cbo >= ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                /* Move to next segment */
            } else {
                int next_index = (ssl_index + 1) % 2;
                if (ssl_trace_on() && seg_len <= 400 && (int)v >= s_ssl_min_voice) {
                    static unsigned done_lines;
                    const int16_t *s = (const int16_t *)mcpx_apu_phys(segment_offset);
                    int peak = 0;
                    for (int k = 0; s && k < seg_len + 1; k++) {
                        int x = s[k] < 0 ? -s[k] : s[k];
                        if (x > peak) peak = x;
                    }
                    if (done_lines++ < 6000)
                        fprintf(stderr, "[APU-SSL] %lu ms v=%u done off=%08X peak=%d\n",
                                (unsigned long)GetTickCount(), v,
                                (unsigned)segment_offset, peak);
                }
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                cbo = lbo;
            } else {
                cbo = ebo;
                voice_off(d, (uint16_t)v);
            }
        }
    }

    vs_set(d, (uint16_t)v, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

/* ============================================================
 * Voice resampling (8-tap Lanczos in place of libsamplerate)
 *
 * libsamplerate is stubbed; voice_resample below interpolates between
 * source frames at the pitch's ratio with an 8-tap Lanczos (a = 4) kernel,
 * keeping its position and the last eight frames across calls in the
 * voice's filter state.
 *
 * GitHub issue #37 ("muffled" sound): this was linear interpolation, which
 * rolls the top octave off -- 44.1 kHz material came out 3.5 dB down at
 * 16 kHz and 4.6 dB at 20 kHz, and its images showed up above 18 kHz. A
 * recording of the 00a cutscene against xemu (libsamplerate) measured
 * exactly that: -3.6 dB at 14-18 kHz, +7.5 dB of images above 18 kHz.
 * Lanczos-4 is flat to 16 kHz and -1 dB at 18 kHz for 44.1 kHz sources.
 * ============================================================ */

#define RS_TAPS   8
#define RS_PHASES 1024
static float s_rs_kernel[RS_PHASES + 1][RS_TAPS];
static int s_rs_kernel_ready;

static float rs_lanczos(float x)
{
    const float a = (float)(RS_TAPS / 2), pi = 3.14159265358979f;
    if (x < 0.0f) x = -x;
    if (x < 1e-6f) return 1.0f;
    if (x >= a) return 0.0f;
    return a * sinf(pi * x) * sinf(pi * x / a) / (pi * pi * x * x);
}

/* Row p holds the weights of hist[0..7] for an output at p / RS_PHASES past
 * hist[3]; each row sums to 1, so a constant passes unchanged. */
static void rs_kernel_init(void)
{
    int p, k;
    for (p = 0; p <= RS_PHASES; p++) {
        float frac = (float)p / RS_PHASES, sum = 0.0f;
        for (k = 0; k < RS_TAPS; k++) {
            s_rs_kernel[p][k] = rs_lanczos((float)(k - 3) - frac);
            sum += s_rs_kernel[p][k];
        }
        for (k = 0; k < RS_TAPS; k++)
            s_rs_kernel[p][k] /= sum;
    }
    s_rs_kernel_ready = 1;
}

/* Are n floats all zero? Two thirds of Halo 2's playing voices carry plain silence (28 playing, 18 silent, 2026-12-26):
 * a silent voice moves on like any other, but there is nothing to filter or to add. */
static int all_zero(const float *x, int n)
{
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        uint32_t w[8], o = 0;
        memcpy(w, x + i, sizeof w);
        for (int k = 0; k < 8; k++) o |= w[k];
        if (o << 1) return 0;                       /* the sign alone is still zero */
    }
    for (; i < n; i++) if (x[i] != 0.0f) return 0;
    return 1;
}

static int voice_resample(MCPXAPUState *d, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    /* `rate` is the output to source ratio the VP's pitch encodes
     * (libsamplerate's src_ratio): 1.088 for 44.1 kHz material at the 48 kHz
     * frame rate, so each output consumes 1/rate source samples. Fetching one
     * source sample per output, as an early stub did, played everything a
     * semitone and a half high, 8.8 % too fast -- and drained each stream
     * buffer faster than the title filled it (periodic dropouts).
     *
     * State per voice: the last eight source samples (rs_hist) and the
     * output's position rs_pos in [0,1) past rs_hist[3]. A voice starts with
     * three samples of silence in front of its first (the kernel's left
     * half) and its next four already read (the right half): no delay, but
     * the last four samples of a voice that ends are not played (0.09 ms at
     * 44.1 kHz). Source samples arrive from voice_get_samples in the voice's
     * own units; a shortfall (the voice ended or its stream ran dry) returns
     * the outputs that could be made, and a fetch failure with nothing made
     * is passed through as it was. */
    MCPXAPUVoiceFilter *f = &d->vp.filters[v];
    /* the history in front of the new samples: an output reads its eight straight from there */
    float line[RS_TAPS + NUM_SAMPLES_PER_FRAME * 4 + 4][2];
    float (*src)[2] = line + RS_TAPS;
    const int max_src = NUM_SAMPLES_PER_FRAME * 4 + 4;
    float step;
    int need, got, in, out, quiet;

    if (!s_rs_kernel_ready) rs_kernel_init();
    if (!(rate > 0.0f)) rate = 1.0f;
    step = 1.0f / rate;

    if (!f->rs_have) {
        int i;
        got = voice_get_samples(d, v, src, 5);
        /* A first fetch that gets fewer than five samples returns no output
         * and drops them: the next call fetches afresh. */
        if (got < 5) return got < 0 ? got : 0;
        memset(f->rs_hist, 0, sizeof(f->rs_hist));
        for (i = 0; i < 5; i++) {
            f->rs_hist[3 + i][0] = src[i][0];
            f->rs_hist[3 + i][1] = src[i][1];
        }
        f->rs_pos = 0.0f;
        f->rs_have = 1;
    }

    /* Source samples the next requested_num outputs will step past, exactly:
     * output k sits at rs_pos + k * step, and every whole unit that position
     * reaches before the last output is a source sample consumed. The last
     * output's own step is left pending in rs_pos for the next call, so
     * nothing fetched here goes unused -- fetching floor(rs_pos + n * step)
     * instead over-read by up to one sample a frame, which was dropped: the
     * music came out 3 % fast. A voice pitched far up wants more than the
     * buffer holds; make fewer outputs rather than lose source, so such a
     * voice comes out short (and late) each frame. */
    for (;;) {
        need = (int)floorf(f->rs_pos + (float)(requested_num - 1) * step);
        if (need <= max_src || requested_num <= 1) break;
        requested_num /= 2;
    }
    if (need > max_src) need = max_src;
    if (need < 0) need = 0;

    got = need > 0 ? voice_get_samples(d, v, src, need) : 0;
    if (got < 0) got = 0;

    if (vp_silent()) {
        /* A dedicated server: the same steps through the source as below, so positions, loops and stream
         * buffers move exactly as they would, but no history and no 8-tap kernel (voice_get_samples left src
         * unfilled, and nothing reads these outputs). The kernel was most of the server's audio thread. With
         * every source sample there (the usual case), the outputs step past exactly `need` of them: one sum
         * instead of the per-output walk (its last bits of rounding differ; nobody hears a server's position). */
        if (got >= need && requested_num > 0) {
            f->rs_pos += (float)requested_num * step - (float)need;
            if (f->rs_pos < 0.0f) f->rs_pos = 0.0f;
            out = requested_num;
            goto done;
        }
        {   /* Short of source (the buffer ends inside this frame; a voice pitched far up steps past dozens of
             * samples per output): output k needs floor(rs_pos + k * step) <= got, so the outputs made are the k
             * with rs_pos + k * step < got + 1, and every sample fetched is stepped past. The walk this replaces
             * moved one source sample at a time and was most of what was left of the server's audio thread. */
            double x = ((double)got + 1.0 - (double)f->rs_pos) / (double)step;
            out = x <= 0.0 ? 0 : (int)ceil(x);
            if (out > requested_num) out = requested_num;
            f->rs_pos += (float)out * step - (float)got;
            if (f->rs_pos < 0.0f) f->rs_pos = 0.0f;
        }
        goto done;
    }

    memcpy(line, f->rs_hist, sizeof(f->rs_hist));
    quiet = all_zero(line[0], (RS_TAPS + got) * 2);
    for (in = 0, out = 0; out < requested_num; out++) {
        const float *w, *h;
        ApuV4 w0, w1, a;
        float t[4];
        while (f->rs_pos >= 1.0f) {
            if (in >= got) goto played;
            in++;
            f->rs_pos -= 1.0f;
        }
        if (quiet || f->rs_pos == 0.0f) {
            /* on a source sample (every output of a 48 kHz voice, whose
             * step is 1): the kernel is 1 there and 0 on the others */
            samples[out][0] = line[in + 3][0];
            samples[out][1] = line[in + 3][1];
            f->rs_pos += step;
            continue;
        }
        w = s_rs_kernel[(int)(f->rs_pos * RS_PHASES + 0.5f)];
        h = line[in];
        w0 = v4_load(w); w1 = v4_load(w + 4);
        a = v4_add(v4_add(v4_mul(v4_lo2(w0), v4_load(h)), v4_mul(v4_hi2(w0), v4_load(h + 4))),
                   v4_add(v4_mul(v4_lo2(w1), v4_load(h + 8)), v4_mul(v4_hi2(w1), v4_load(h + 12))));
        v4_store(t, a);
        samples[out][0] = t[0] + t[2];
        samples[out][1] = t[1] + t[3];
        f->rs_pos += step;
    }
played:
    memcpy(f->rs_hist, line[in], sizeof(f->rs_hist));
done:
    if (out == 0 && got == 0) {
        /* Nothing new and nothing left to interpolate: the voice has stopped
         * or its stream is empty. voice_process treats 0 as an underrun and
         * a negative as the end; the voice's active bit says which. */
        int active = vs_get(d, v, NV_PAVS_VOICE_PAR_STATE,
                                    NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        return active ? 0 : -1;
    }
    return out;
}

/* ============================================================
 * Voice processing (main per-voice function)
 * ============================================================ */

static void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int output_channels = channels;
    bool paused = vs_get(d, v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (v < MCPX_HW_MAX_VOICES) { s_vwhy[v] = 1; s_vcount[v] = 0; }
    if (paused) return;

    /* Step filter envelope */
    float ef_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    if (ef_value < 0.0f) ef_value = 0.0f;
    if (ef_value > 1.0f) ef_value = 1.0f;

    int16_t p = (int16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                         NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = (int8_t)vs_get(d, v, NV_PAVS_VOICE_CFG_ENV0,
                                        NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    float lfo_down, lfo_pitch, lfo_cutoff;
    voice_step_lfos(d, v, &lfo_down, &lfo_pitch, &lfo_cutoff);
    float rate = 1.0f / powf(2.0f, (p + ps * 32 * ef_value + lfo_pitch) / 4096.0f);
    dbg->rate = rate;

    /* Step amplitude envelope */
    float ea_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    if (ea_value < 0.0f) ea_value = 0.0f;
    if (ea_value > 1.0f) ea_value = 1.0f;

    float samples[NUM_SAMPLES_PER_FRAME][2];
    memset(samples, 0, sizeof(samples));

    bool multipass = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    dbg->multipass = multipass;

    if (multipass) {
        /* Read from multipass bin */
        int mp_bin = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        dbg->multipass_bin = (uint8_t)mp_bin;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            samples[i][0] = mixbins[mp_bin][i];
            samples[i][1] = mixbins[mp_bin][i];
        }
        bool clear_mix = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX) != 0;
        if (clear_mix) {
            memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
        }
    } else {
        int empty = 0;
        for (int sample_count = 0; sample_count < NUM_SAMPLES_PER_FRAME;) {
            int active = vs_get(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) { s_vwhy[v] = 2; return; }
            int count = voice_resample(d, v, &samples[sample_count],
                                       NUM_SAMPLES_PER_FRAME - sample_count, rate);
            if (count < 0) { s_vcount[v] = -1 - sample_count; break; }
            s_vcount[v] += count;
            /* An active voice that keeps producing nothing is an underrun,
             * not a reason to spin. Asking it again at once cannot change the
             * answer, and this loop holds d->lock: Burnout 3's vehicle select
             * sat here indefinitely while the title waited in voice_lock. */
            if (count == 0 && ++empty > 4) break;
            sample_count += count;
        }
    }

    int active = vs_get(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    s_vea[v] = ea_value;
    if (!active) { s_vwhy[v] = 3; return; }

    /* Get volume bins */
    int bin[8];
    bin[0] = vs_get(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = vs_get(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = vs_get(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = vs_get(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = vs_get(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = vs_get(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    }

    uint16_t vol[8];
    vol[0] = (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
    vol[6] = (uint16_t)(vs_get(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8);
    vol[6] |= (uint16_t)(vs_get(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4);
    vol[6] |= (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (uint16_t)(vs_get(d, v, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8);
    vol[7] |= (uint16_t)(vs_get(d, v, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4);
    vol[7] |= (uint16_t)vs_get(d, v, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = (uint8_t)bin[i];
        dbg->vol[i] = vol[i];
    }
    if (s_vstat_on > 0) {
        s_vstat[v].ea = ea_value;
        s_vstat[v].rate = rate;
        s_vstat[v].vol0 = vol[0]; s_vstat[v].vol1 = vol[1];
        s_vstat[v].bin0 = (uint8_t)bin[0]; s_vstat[v].bin1 = (uint8_t)bin[1];
    }

    /* RECOMP_APU_ROUTE: a line whenever a voice's format, bins or volumes
     * change -- where each voice sends its sound. Capped at 600 lines. */
    {
        static int route_on = -1;
        static unsigned route_lines;
        static uint32_t route_key[MCPX_HW_MAX_VOICES];
        if (route_on < 0) route_on = apu_env_on("RECOMP_APU_ROUTE");
        if (route_on > 0 && route_lines < 600) {
            uint32_t fmt = vs_get(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu);
            uint32_t key = fmt * 2654435761u;
            for (int i = 0; i < 8; i++)
                key = (key ^ ((uint32_t)bin[i] << 12 ^ vol[i])) * 16777619u;
            if (key != route_key[v]) {
                route_key[v] = key;
                route_lines++;
                fprintf(stderr, "[APU-ROUTE] v=%u fmt=%08X mp=%d ea=%.2f rate=%.3f"
                        " bins/vol %u:%03X %u:%03X %u:%03X %u:%03X %u:%03X %u:%03X"
                        " %u:%03X %u:%03X hr=%u/%u\n",
                        (unsigned)v, fmt, multipass, ea_value, rate,
                        bin[0], vol[0], bin[1], vol[1], bin[2], vol[2], bin[3], vol[3],
                        bin[4], vol[4], bin[5], vol[5], bin[6], vol[6], bin[7], vol[7],
                        (unsigned)d->vp.submix_headroom[bin[0]],
                        (unsigned)d->vp.submix_headroom[bin[1]]);
            }
        }
    }

    if (voice_should_mute(v)) { s_vwhy[v] = 4; return; }
    s_vwhy[v] = 0;

    if (vp_silent()) return;      /* moved on above; filters, 3D sound and mixing only make sound */

    bool quiet = all_zero(samples[0], NUM_SAMPLES_PER_FRAME * 2);

    /* A placed voice is one sound, whatever it holds: its first channel. Its first four sends are the left ear twice
     * (front, rear) and the right ear twice, and are silent while it has no ear filter; the others carry the sound
     * itself. Until 2027-01-01 the ears took turns over the sends, so with this game's order (front left, rear left,
     * front right, rear right) both front speakers played the left ear. */
    const bool placed = v < MCPX_HW_MAX_3D_VOICES;
    int ear_entry = HRTF_NULL_HANDLE;
    if (placed) {
        ear_entry = (int)vs_get(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET, NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        if (ear_entry >= HRTF_ENTRY_COUNT) ear_entry = HRTF_NULL_HANDLE;
        if (stereo) for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) samples[i][1] = samples[i][0];
        channels = output_channels = 1;
    }
    const bool eared = ear_entry != HRTF_NULL_HANDLE;
    const bool two_sounds = channels == 2;

    /* The voice's filters: 1 low-pass, 2 equalizer, 3 both (a mono voice without an ear filter only). */
    int fmode = vs_get(d, v, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);
    bool lpf = eared || two_sounds ? fmode == 1 : (fmode & 1) != 0;
    bool eq  = eared || two_sounds ? fmode == 2 : (fmode & 2) != 0;
    if (lpf || eq) {
        /* the filter envelope and the first oscillator move the frequency */
        float bend = (int8_t)vs_get(d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV1_EF_FCSCALE)
                     * 256.0f * ef_value + lfo_cutoff;
        for (int pass = 0; pass < 2; pass++) {
            sv_filter *two = pass ? d->vp.filters[v].eq : d->vp.filters[v].svf;
            if (!(pass ? eq : lpf)) { two[0].set = two[1].set = 0; continue; }
            for (int ch = 0; ch < (two_sounds ? 2 : 1); ch++) {
                sv_filter *f = &two[ch];
                uint32_t w = vs_get(d, v, pass && !eared && !two_sounds ? NV_PAVS_VOICE_TAR_FCB
                                                                        : NV_PAVS_VOICE_TAR_FCA + ch * 4, 0xFFFFFFFFu);
                float fc = (int16_t)(w & 0xFFFF) + bend;
                float to = clampf(fc == 0.0f ? 1.0f : powf(2.0f, fc / 4096.0f), 0.0009765625f, 1.0f);
                float from = f->set ? f->f : to, step = (to - from) / NUM_SAMPLES_PER_FRAME;
                f->f = to; f->set = 1;
                if (quiet && f->b == 0.0f && f->l == 0.0f) continue;     /* silence in, nothing ringing */
                if (!pass) {
                    /* under 1/256 a voice would ring on for seconds, over 1 the filter can run away */
                    float q = clampf((w >> 16) / 32768.0f, 1.0f / 256.0f, 1.0f);
                    if (q == 1.0f && from == 1.0f && to == 1.0f) {       /* wide open: what goes in comes out */
                        f->l = samples[NUM_SAMPLES_PER_FRAME - 1][ch];
                        f->b = f->l - samples[NUM_SAMPLES_PER_FRAME - 2][ch];
                        continue;
                    }
                    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                        samples[i][ch] = sv_step(f, from + step * i, q, samples[i][ch]);
                } else {
                    float q = 1.0f / (float)(1 << vs_get(d, v, NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EQ_Q));
                    float g = (int16_t)(w >> 16) / 8192.0f * q;
                    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                        float x = samples[i][ch], band = f->b;      /* as it was before this sample */
                        sv_step(f, from + step * i, q, x);
                        samples[i][ch] = x + g * band;
                    }
                }
                sv_settle(f);
            }
            if (!two_sounds && !quiet) for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) samples[i][1] = samples[i][0];
            else if (!two_sounds && (two[0].b != 0.0f || two[0].l != 0.0f))
                for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) samples[i][1] = samples[i][0];
            if (quiet) quiet = all_zero(samples[0], NUM_SAMPLES_PER_FRAME * 2);     /* a filter may still ring */
        }
    } else {
        d->vp.filters[v].svf[0].set = d->vp.filters[v].svf[1].set = 0;
        d->vp.filters[v].eq[0].set = d->vp.filters[v].eq[1].set = 0;
    }

    /* Distance and walls take the highs: one low-pass for the sound itself, one for the sends 5 and 7. */
    float room[NUM_SAMPLES_PER_FRAME];
    bool room_own = false;
    if (eared && fmode != 0 && !quiet) {
        uint32_t w = vs_get(d, v, NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFFu);
        float *y = d->vp.filters[v].air;
        float a0 = (w & 0xFFFF) / 65536.0f, a1 = (w >> 16) / 65536.0f;
        room_own = (vol[5] != 0xFFF || vol[7] != 0xFFF) && w != 0;
        if (room_own) for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            room[i] = y[1] = samples[i][0] + (y[1] - samples[i][0]) * a1;
        if (a0 != 0.0f) for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            samples[i][0] = samples[i][1] = y[0] = samples[i][0] + (y[0] - samples[i][0]) * a0;
        else y[0] = samples[NUM_SAMPLES_PER_FRAME - 1][0];
        if (fabsf(y[0]) < 1e-12f) y[0] = 0.0f;
        if (fabsf(y[1]) < 1e-12f) y[1] = 0.0f;
    }

    /* Each bin's level at the end of this frame and of the last one */
    float gain[8], gain0[8];
    bool heard = false;
    {
        MCPXAPUVoiceFilter *f = &d->vp.filters[v];
        for (int b = 0; b < 8; b++) {
            float hr = (float)(1 << d->vp.submix_headroom[bin[b]]);      /* the ears' own headroom does nothing */
            float g = ea_value;
            int down = vol[b];
            if (lfo_down != 0.0f && down != 0xFFF) {
                down += (int)floorf(lfo_down);
                down = down < 0 ? 0 : down > 0xFFF ? 0xFFF : down;
            }
            g *= attenuate((uint16_t)down) / hr;
            gain[b] = g;
            gain0[b] = f->gain_valid ? f->gain_prev[b] : 0.0f;
            f->gain_prev[b] = g;
            if (g != 0.0f || gain0[b] != 0.0f) heard = true;
        }
        f->gain_valid = true;
    }
    /* somebody else reads the samples: the starve report, the VP monitor */
    if (s_starve_on > 0 || d->monitor.point == MCPX_APU_DEBUG_MON_VP) heard = true;

    /* HRTF processing for 3D voices. RECOMP_APU_HRTF=0 turns it off: it is
     * on by default (xemu's), and so far checked on one title. */
    static int hrtf_on = -1;
    if (hrtf_on < 0) {
        const char *e = getenv("RECOMP_APU_HRTF");
        hrtf_on = !(e && e[0] == '0');
    }
    float ears[NUM_SAMPLES_PER_FRAME][2];
    bool ears_quiet = true;
    if (eared && !(g_config.audio.hrtf && hrtf_on)) {
        memcpy(ears, samples, sizeof(ears));
        ears_quiet = quiet;
    } else if (eared) {
        HrtfFilter *h = &d->vp.filters[v].hrtf;
        if (h->handle != ear_entry || h->writes != d->vp.hrtf.entries[ear_entry].writes) {
            h->handle = ear_entry;
            h->writes = d->vp.hrtf.entries[ear_entry].writes;
            hrtf_filter_set_target_params(h, d->vp.hrtf.entries[ear_entry].hrir, d->vp.hrtf.entries[ear_entry].itd);
        }
        if (quiet && all_zero(h->ch[0].hist, HRTF_BUFLEN) && all_zero(h->ch[1].hist, HRTF_BUFLEN)) {
            if (!h->settled) hrtf_filter_arrive(h);     /* silence through a silent filter */
            h->fresh = 0;
        } else if (!heard) {
            hrtf_filter_skip(h, samples);               /* no level in any bin: only remember the samples */
        } else {
            hrtf_filter_process(h, samples, ears);
            ears_quiet = false;
        }
    }

    /* Mix into bins */
    for (int b = 0; b < 8 && !(quiet && ears_quiet); b++) {
        /* The volumes are target registers: the hardware moves the level
         * toward them rather than jumping. Stepping to each frame's level
         * every 32 samples turned a voice whose volume the title changes
         * every frame (an engine that follows the revs) into a buzz at the
         * frame rate. Ramp from the gain the last frame ended on. */
        float g = gain[b], g0 = gain0[b];
        float step = (g - g0) / NUM_SAMPLES_PER_FRAME;
        const float (*from)[2] = (const float (*)[2])samples;
        int side = b % output_channels;
        if (g == 0.0f && g0 == 0.0f) continue;      /* most voices use two or three of the eight */
        if (placed && b < 4) {
            if (ears_quiet) continue;
            from = (const float (*)[2])ears;
            side = b / 2;
        } else if (quiet) {
            continue;
        } else if (room_own && (b == 5 || b == 7)) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) mixbins[bin[b]][i] += (g0 + step * (i + 1)) * room[i];
            continue;
        }
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[bin[b]][i] += (g0 + step * (i + 1)) * from[i][side];
    }
    if (s_starve_on > 0) {
        float pk = 0.0f;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            float a = fabsf(samples[i][0]), b2 = fabsf(samples[i][1 % output_channels]);
            if (a > pk) pk = a;
            if (b2 > pk) pk = b2;
        }
        s_vpeak_cur[v] = pk * ea_value;
    }

    /* VP monitor mix */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        float g = 0.0f;
        for (int b = 0; b < 8; b++) {
            float hr = (float)(1 << d->vp.submix_headroom[bin[b]]);
            float bg = attenuate(vol[b]) / hr;
            if (bg > g) g = bg;
        }
        g *= ea_value;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            sample_buf[i][0] += g * samples[i][0];
            sample_buf[i][1] += g * samples[i][1];
        }
    }

    (void)voice_list;
}

/* ============================================================
 * VP Frame - Process all voice lists
 *
 * Simplified single-threaded version (no worker threads initially)
 * ============================================================ */

/* RECOMP_APU_TRACE: every 60 VP frames, each active voice's play offset and
 * end offset, in samples (CBO and EBO as the VP holds them). A title that
 * times video or game events off a voice's play position follows this
 * clock; set against the flip count it shows whether audio runs fast or
 * slow relative to the frames. */
static unsigned s_pos_frames;

static void vp_trace_positions(MCPXAPUState *d)
{
    if (s_vstat_on < 0)
        vp_stat_init();
    if (s_vstat_on <= 0 || ++s_pos_frames % 60)
        return;

    for (int list = 0; list < 3; list++) {
        uint32_t h = d->regs[voice_list_regs[list].top];
        for (int i = 0; h != 0xFFFF && i < MCPX_HW_MAX_VOICES; i++) {
            uint16_t v = (uint16_t)h;
            if (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                               NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE))
                fprintf(stderr, "[APU] voice %u pos=%u/%u\n", (unsigned)v,
                        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                                       NV_PAVS_VOICE_PAR_OFFSET_CBO),
                        voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT,
                                       NV_PAVS_VOICE_PAR_NEXT_EBO));
            h = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
        }
    }
}

void mcpx_apu_vp_frame(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));

    for (int list = 0; list < 3; list++) {
        hwaddr top, current, next;
        top = voice_list_regs[list].top;
        current = voice_list_regs[list].current;
        next = voice_list_regs[list].next;

        d->regs[current] = d->regs[top];

        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            if (i >= MCPX_HW_MAX_VOICES) {
                DPRINTF("Voice list contains invalid entry!\n");
                break;
            }

            uint16_t v = (uint16_t)d->regs[current];
            d->regs[next] = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);

            if (!voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
                /* One trap at a time: once the front end is trapped, a second
                 * idle voice in the same frame would overwrite FEDECPARAM
                 * before the ISR has read the first. The rest trap on later
                 * frames, after the ISR has resumed the front end. */
                if ((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
                        != NV_PAPU_FECTL_FEMETHMODE_TRAPPED)
                    fe_method(d, SE2FE_IDLE_VOICE, v);
            } else {
                /* Process voice directly (single-threaded) */
                hwaddr at = d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE;
                voice_spin_lock(d, v);
                s_vs = (at & 0xFFFu) + NV_PAVS_SIZE <= 0x1000u ? mcpx_apu_phys_fast(at) : NULL;
                voice_process(d, mixbins, d->vp.sample_buf, v, list);
                voice_spin_unlock(d, v);
            }
            d->regs[current] = d->regs[next];
        }
    }

    sge_scan(d);
    starve_frame_end(mixbins);
    vp_trace_positions(d);
    vp_stat_report();
    if (s_ring_on > 0 && ++s_ring_frames % 1500 == 0)
        vp_ring_report(++s_ring_secs);

    /* VP monitor output */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        src_float_to_short_array((float *)d->vp.sample_buf, isamp,
                                 NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2 * i];
            d->monitor.frame_buf[off + i][1] += isamp[2 * i + 1];
        }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
}

/* ============================================================
 * VP Init / Finalize / Reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    /* Single-threaded - no worker dispatch needed */
    (void)d;
}

/* Shutdown, after the frame thread has stopped: close the voice dumps, free
 * the ring monitors and clear the statistics, so a new instance reads the
 * switches again and starts from nothing. */
void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    (void)d;
    if (s_vdump)
        fclose(s_vdump);
    s_vdump = NULL;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        if (s_vdump_all[v])
            fclose(s_vdump_all[v]);
        s_vdump_all[v] = NULL;
        free(s_ring[v]);
        s_ring[v] = NULL;
    }
    memset(s_vdump_failed, 0, sizeof(s_vdump_failed));
    memset(s_vstat, 0, sizeof(s_vstat));
    s_vstat_on = -1;
    s_vdump_voice = -1;
    s_vstat_frames = s_vstat_secs = s_pos_frames = 0;
    s_ring_on = -1;
    s_ring_logged = 0;
    s_ring_frames = s_ring_secs = 0;
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset((void *)d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }
}
