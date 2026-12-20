/*
 * sbxfi.audio - AHI sub-driver implementation (playback).
 *
 * Playback: SRC 0 (interleave master) with SRC 1 loops over one 4 KB page
 * of S16 LE stereo, reached through the card's page table.  The page holds
 * two halves.  The X-Fi has no half-buffer interrupt, so - like Linux
 * ctxfi - the interval timer fires every POLL_TICKS 48 kHz ticks; the
 * handler reads the SRC fetch address (CA) and, when it has moved into the
 * other half, causes a software interrupt that runs the AHI player and
 * mixer hooks and refills the half that was just fetched.
 *
 * Any mixing rate is played by the SRC itself (pitch = rate / 48000).
 * Output: SRC -> AMIXER (volume) -> DAO line out 1 (front), as Linux.
 *
 * Chip programming follows Linux sound/pci/ctxfi (cthw20k1.c, ctatc.c),
 * verified on an SB0460 with xfprobe.
 *
 * GPL-2.0-or-later.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <devices/timer.h>
#include <utility/hooks.h>
#include <proto/exec.h>
#include <proto/utility.h>

#include "driver.h"
#include "xfi_regs.h"

extern const char LibName[];

static struct XFDrv *Active;

static const ULONG Freqs[] =
{
    8000, 11025, 16000, 22050, 32000, 44100, 48000
};
#define NFREQS  (sizeof(Freqs) / sizeof(Freqs[0]))

/* ---------------------------------------------------------------------- */

static inline ULONG call_timer(APTR func, struct AHIAudioCtrlDrv *ac)
{
    register ULONG d0 __asm("d0");
    register APTR a0 __asm("a0") = func;
    register struct AHIAudioCtrlDrv *a2 __asm("a2") = ac;
    __asm__ volatile ("jsr (%1)"
                      : "=r"(d0), "+a"(a0)
                      : "a"(a2)
                      : "d1", "a1", "cc", "memory");
    return d0;
}

static inline ULONG swap16x2(ULONG v)
{
    return ((v & 0x00ff00ffUL) << 8) | ((v >> 8) & 0x00ff00ffUL);
}

/* task context only (AllocAudio/FreeAudio): timer.device wait */
static void drv_delay(ULONG ms)
{
    struct XFDrv *d = Active;

    if (!d || !d->timer_open)
        return;
    d->treq->tr_node.io_Command = TR_ADDREQUEST;
    d->treq->tr_time.tv_secs = ms / 1000;
    d->treq->tr_time.tv_micro = (ms % 1000) * 1000;
    DoIO((struct IORequest *)d->treq);
}

static ULONG nearest_freq_index(ULONG f)
{
    ULONG i, best = 0, bd = 0xffffffffUL;

    for (i = 0; i < NFREQS; i++)
    {
        ULONG dd = f > Freqs[i] ? f - Freqs[i] : Freqs[i] - f;
        if (dd < bd)
        {
            bd = dd;
            best = i;
        }
    }
    return best;
}

/* Linux ctatc.c select_rom */
static ULONG select_rom(ULONG pitch)
{
    if (pitch > 0x00428f5cUL && pitch < 0x01b851ecUL)
        return 1;
    if (pitch == 0x01d66666UL || pitch == 0x01d66667UL)
        return 2;
    if (pitch == 0x02000000UL)
        return 3;
    return 0;
}

static ULONG ahi_frame_size(ULONG buftype)
{
    switch (buftype)
    {
        case AHIST_M16S: return 2;
        case AHIST_S16S: return 4;
        case AHIST_M32S: return 4;
        case AHIST_S32S: return 8;
        default:         return 0;
    }
}

/* AHI mixing buffer -> S16 LE stereo (32-bit mixes keep the top 16 bits) */
static void convert(struct XFDrv *d, const void *src, ULONG *o, ULONG n)
{
    switch (d->buftype)
    {
        case AHIST_S16S:
        {
            const ULONG *s = src;
            while (n--)
                *o++ = swap16x2(*s++);
            break;
        }
        case AHIST_M16S:
        {
            const UWORD *s = src;
            while (n--)
            {
                ULONG w = xfi_swap16(*s++);
                *o++ = (w << 16) | w;
            }
            break;
        }
        case AHIST_S32S:
        {
            const ULONG *s = src;
            while (n--)
            {
                ULONG l = s[0] >> 16, r = s[1] >> 16;
                s += 2;
                *o++ = swap16x2((l << 16) | r);
            }
            break;
        }
        case AHIST_M32S:
        {
            const ULONG *s = src;
            while (n--)
            {
                ULONG w = xfi_swap16((UWORD)(*s++ >> 16));
                *o++ = (w << 16) | w;
            }
            break;
        }
    }
}

/* ---------------------------------------------------------------------- */
/* Interrupt side                                                          */
/* ---------------------------------------------------------------------- */

#define HALF_BYTES      (XFI_PAGE / 2)
/* a refill is only copied if the card is at least this far from the end
 * of the half it fetches (and so from the half being written) */
#define COPY_MARGIN     256

static ULONG ca_half(struct XFDrv *d, ULONG ca)
{
    return (ca - d->play_sa) >= HALF_BYTES;
}

static BOOL ca_valid(struct XFDrv *d, ULONG ca)
{
    /* Linux "bad ca": an occasional read outside the buffer happens */
    return ca >= d->play_sa && ca < d->play_sa + XFI_PAGE;
}

/* shuts the timer source off for good (interrupt context or Disable()d) */
static void timer_kill_nl(struct XFDrv *d)
{
    d->playing = 0;
    d->hw.gie = 0;
    xfi_wr_nl(&d->hw, GIE, 0);
    xfi_wr_nl(&d->hw, TIMR, 0);
}

/* hardware interrupt (PCI server), gip = enabled pending bits */
static void drv_irq(struct XfiHw *hw, ULONG gip)
{
    struct XFDrv *d = (struct XFDrv *)hw;
    ULONG ca, half, wc;

    if (!(gip & IT_INT))
        return;
    if (!d->playing)
    {
        xfi_wr_nl(hw, TIMR, 0);     /* stopping: do not re-arm */
        return;
    }
    /* storm guard: the wall clock (48 kHz x 4096) must advance by about
     * POLL_TICKS between timer interrupts */
    wc = xfi_rd_nl(hw, WC);
    if (wc - d->last_wc < ((ULONG)POLL_TICKS << 12) / 4)
    {
        if (++d->fast_irqs > 64)
        {
            timer_kill_nl(d);
            /* no more refills: stop the SRCs so no stale audio loops */
            xfi_wr_nl(hw, SRCCTL + SRC_PLAY * SRC_STRIDE, 0);
            xfi_wr_nl(hw, SRCCTL + SRC_PLAY2 * SRC_STRIDE, 0);
            d->storm = 1;
            return;
        }
    }
    else
        d->fast_irqs = 0;
    d->last_wc = wc;

    /* re-arm, as Linux and OSS do on every timer interrupt */
    xfi_wr_nl(hw, TIMR, POLL_TICKS | TIMR_IE | TIMR_IP);
    d->ticks++;
    ca = xfi_rd_nl(hw, SRCCA + SRC_PLAY * SRC_STRIDE) & SRCCA_MASK;
    if (!ca_valid(d, ca))
        return;
    half = ca_half(d, ca);
    if (half != d->cur_half)
    {
        d->cur_half = half;
        d->crossings++;             /* one refill owed per crossing */
        Cause(&d->play_int);
    }
}

/*
 * Mix until the stage holds a full half.  All mixing passes run inside one
 * PreTimer/PostTimer pair (see ca0106-ahi: per-pass timing reads as 100%
 * CPU and makes AHI skip blocks).
 */
static void play_mix(struct XFDrv *d)
{
    struct AHIAudioCtrlDrv *ac = d->ac;
    BOOL skip = FALSE, timed = FALSE;

    if (d->stage_frames >= PLAY_HALF)
        return;
    if (ac->ahiac_PreTimer)
    {
        timed = TRUE;
        if (call_timer((APTR)ac->ahiac_PreTimer, ac))
        {
            skip = TRUE;            /* CPU limit hit: play silence */
            d->overloads++;
        }
    }
    while (d->stage_frames < PLAY_HALF)
    {
        ULONG n;
        ULONG *out;

        CallHookPkt(ac->ahiac_PlayerFunc, ac, NULL);
        n = ac->ahiac_BuffSamples;
        out = d->stage + d->stage_frames;
        if (n == 0 || n > d->mix_cap || d->stage_frames + n > d->stage_cap)
        {
            /* should not happen; pad with silence instead of overflowing */
            n = PLAY_HALF - d->stage_frames;
            memset(out, 0, n * 4);
            d->stage_frames += n;
            break;
        }
        if (skip)
            memset(out, 0, n * 4);
        else
        {
            CallHookPkt(ac->ahiac_MixerFunc, ac, d->mixtmp);
            convert(d, d->mixtmp, out, n);
        }
        d->stage_frames += n;
    }
    if (timed)
        call_timer((APTR)ac->ahiac_PostTimer, ac);
}

/* copies one half from the stage into the play page */
static void play_copy(struct XFDrv *d, ULONG half)
{
    ULONG *dst = (ULONG *)(d->hw.dma_cpu + PG_PLAY * XFI_PAGE + half * HALF_BYTES);
    ULONG *src = d->stage;
    ULONG i, rest;

    for (i = 0; i < PLAY_HALF; i++)
        dst[i] = src[i];
    CacheClearE(dst, HALF_BYTES, CACRF_ClearD);
    rest = d->stage_frames - PLAY_HALF;
    if (rest)
        memmove(d->stage, d->stage + PLAY_HALF, rest * 4);
    d->stage_frames = rest;
}

/*
 * Software interrupt: refill the half the card is not fetching.  The
 * target comes from the latest position, and the position is checked
 * again after mixing: if the card has reached (or nearly reached) the
 * target meanwhile, the refill is dropped (the mixed data stays in the
 * stage and goes into the next free half).
 */
static void play_soft(struct XFDrv *d __asm("a1"))
{
    ULONG target, ca, pos, gen;

    if (!d->playing)
        return;
    gen = d->crossings;
    if (gen == d->served)
        return;                     /* nothing new since the last refill */
    if (gen - d->served > 1)
        d->underruns++;             /* a crossing went by unserved */
    d->served = gen;
    target = d->cur_half ^ 1;
    play_mix(d);
    if (!d->playing)
        return;

    /* the card must still be in the other half, not close to its end;
     * otherwise drop this refill (fail closed, samples stay staged) */
    ca = xfi_src_ca(&d->hw, SRC_PLAY);
    if (!ca_valid(d, ca))
        ca = xfi_src_ca(&d->hw, SRC_PLAY);
    if (!ca_valid(d, ca))
    {
        d->underruns++;
        return;
    }
    pos = (ca - d->play_sa) % HALF_BYTES;
    if (ca_half(d, ca) == target || pos > HALF_BYTES - COPY_MARGIN)
    {
        d->underruns++;
        return;
    }
    play_copy(d, target);
}

/* ---------------------------------------------------------------------- */
/* Card setup                                                              */
/* ---------------------------------------------------------------------- */

static UBYTE *page_cpu(struct XFDrv *d, ULONG pg)
{
    return d->hw.dma_cpu + pg * XFI_PAGE;
}

static ULONG page_phys(struct XFDrv *d, ULONG pg)
{
    return d->hw.dma_pci + pg * XFI_PAGE;
}

static void set_volume(struct XFDrv *d)
{
    ULONG y = (ULONG)(((unsigned long long)AMIXER_UNITY * (ULONG)d->outvol) >> 16);

    xfi_amixer_set(&d->hw, SLOT_AMIXER(0), SLOT_SRC(SRC_PLAY), y);
    xfi_amixer_set(&d->hw, SLOT_AMIXER(1), SLOT_SRC(SRC_PLAY2), y);
}

/* Linux src_default_config_memrd */
static void src_default(struct XFDrv *d, ULONG idx)
{
    struct XfiSrcCfg c;

    memset(&c, 0, sizeof(c));
    c.state = SRC_STATE_OFF;
    c.bm = TRUE;
    c.sf = SRC_SF_S16;
    c.cisz = 0x80;
    c.sa = 0;
    c.la = 0x1000;
    c.ca = 0x80;
    c.pitch = 0x01000000UL;
    xfi_src_write(&d->hw, idx, &c);
}

static void play_hw_stop(struct XFDrv *d)
{
    xfi_src_stop(&d->hw, SRC_PLAY);
    xfi_src_stop(&d->hw, SRC_PLAY2);
}

/* Linux hw_card_init order, as run by xfprobe stages 2, 4 and 6 */
static const char *card_init(struct XFDrv *d)
{
    struct XfiHw *hw = &d->hw;
    volatile ULONG *pt;
    const char *err;
    ULONG i, dummy;

    /* safety stop: nothing may run from a previous user */
    xfi_set_gie(hw, 0);
    xfi_wr(hw, TIMR, 0);
    for (i = 0; i < 8; i++)
        xfi_src_stop(hw, i);
    xfi_src_disable_all(hw);
    xfi_wr(hw, TRNCTL, 0);

    if ((err = xfi_pll_init(hw, &dummy)) != NULL)
        return err;
    if ((err = xfi_auto_init(hw, &dummy)) != NULL)
        return err;
    xfi_ring_enable(hw);
    xfi_gpio_init(hw);
    xfi_output_mute(hw, TRUE);
    xfi_src_disable_all(hw);

    /* page table: every entry -> scratch page, the play pair -> play page */
    pt = (volatile ULONG *)page_cpu(d, PG_PT);
    for (i = 0; i < 1024; i++)
        pt[i] = xfi_swap32(page_phys(d, PG_SCRATCH));
    pt[VA_PLAY] = xfi_swap32(page_phys(d, PG_PLAY));
    pt[VA_PLAY + 1] = xfi_swap32(page_phys(d, PG_PLAY));
    memset(page_cpu(d, PG_SCRATCH), 0, 2 * XFI_PAGE);   /* scratch + play */
    CacheClearE(page_cpu(d, 0), DMA_PAGES * XFI_PAGE, CACRF_ClearD);

    xfi_trn_init(hw, page_phys(d, PG_PT));
    if (xfi_rd(hw, PTPALX) != page_phys(d, PG_PT) || xfi_rd(hw, PTPAHX) != 0)
    {
        xfi_wr(hw, TRNCTL, 0);
        return "page table address does not read back";
    }
    xfi_daio_init(hw);

    if (hw->model != XFI_MODEL_SB055X)
    {
        if ((err = xfi_dac_init(hw, FALSE)) != NULL)
            return err;
    }

    /* routing: SRC 0/1 -> AMIXER 0/1 -> line out 1 (Linux front) */
    set_volume(d);
    xfi_daoimap_clear(hw);
    xfi_daoimap_write(hw, DAO_LINEO1_R, SLOT_AMIXER(1), DAO_LINEO1_L);
    xfi_daoimap_write(hw, DAO_LINEO1_L, SLOT_AMIXER(0), DAO_LINEO1_R);

    if (!xfi_bus_master(hw, TRUE))
        return "cannot enable PCI bus mastering";
    return NULL;
}

static void card_stop(struct XFDrv *d)
{
    struct XfiHw *hw = &d->hw;

    xfi_quiesce(hw);            /* mute, GIE/TIMR off, SRCs off, TRNCTL 0 */
    xfi_daoimap_clear(hw);
    drv_delay(20);
    /* the table pointer goes only once the card cannot master any more */
    if (xfi_bus_master(hw, FALSE))
    {
        xfi_wr(hw, PTPALX, 0);
        xfi_modify(hw, PLLCTL, 0xf000UL, 0);    /* Linux hw_card_stop */
    }
}

/* ---------------------------------------------------------------------- */
/* AHI entry points                                                        */
/* ---------------------------------------------------------------------- */

static void drv_release(struct XFDrv *d)
{
    if (d->hw.owned && d->hw.dma_cpu)
        card_stop(d);
    xfi_close(&d->hw);      /* removes irq, frees DMA, releases card */
    if (d->timer_open)
        CloseDevice((struct IORequest *)d->treq);
    if (d->treq)
        DeleteIORequest((struct IORequest *)d->treq);
    if (d->tport)
        DeleteMsgPort(d->tport);
    FreeVec(d);
}

ULONG drv_AllocAudio(struct TagItem *tags, struct AHIAudioCtrlDrv *ac)
{
    struct XFDrv *d;
    ULONG pg;

    (void)tags;
    ac->ahiac_DriverData = NULL;

    Forbid();
    if (Active)
    {
        Permit();
        return AHISF_ERROR;
    }
    d = AllocVec(sizeof(*d), MEMF_PUBLIC | MEMF_CLEAR);
    Active = d;
    Permit();
    if (!d)
        return AHISF_ERROR;

    d->ac = ac;
    d->outvol = 0x10000;
    d->hw.delay_ms = drv_delay;
    d->hw.model = XFI_MODEL_UNKNOWN;

    d->tport = CreateMsgPort();
    if (d->tport)
        d->treq = (struct timerequest *)CreateIORequest(d->tport, sizeof(*d->treq));
    if (!d->treq || OpenDevice(TIMERNAME, UNIT_MICROHZ, (struct IORequest *)d->treq, 0))
        goto fail;
    d->timer_open = 1;

    if (xfi_open(&d->hw, FALSE))
        goto fail;
    if (xfi_dma_alloc(&d->hw, DMA_PAGES * XFI_PAGE, 0))
        goto fail;
    for (pg = 0; pg < DMA_PAGES; pg++)
        if (xfi_dma_phys(&d->hw, page_cpu(d, pg)) != page_phys(d, pg))
            goto fail;              /* not bus-contiguous */

    if (card_init(d))
        goto fail;

    d->play_int.is_Node.ln_Type = NT_INTERRUPT;
    d->play_int.is_Node.ln_Pri = 32;
    d->play_int.is_Node.ln_Name = (char *)LibName;
    d->play_int.is_Data = d;
    d->play_int.is_Code = (void (*)(void))play_soft;

    if (!xfi_irq_add(&d->hw, drv_irq, d, LibName))
        goto fail;

    d->rate = Freqs[nearest_freq_index(ac->ahiac_MixFreq)];
    ac->ahiac_MixFreq = d->rate;
    d->pitch = (ULONG)(((unsigned long long)d->rate << 24) / 48000);
    d->play_sa = VA_PLAY * XFI_PAGE;

    xfi_output_mute(&d->hw, FALSE);

    ac->ahiac_DriverData = d;
    return AHISF_KNOWSTEREO | AHISF_MIXING | AHISF_TIMING;

fail:
    drv_release(d);
    Forbid();
    Active = NULL;
    Permit();
    return AHISF_ERROR;
}

void drv_FreeAudio(struct AHIAudioCtrlDrv *ac)
{
    struct XFDrv *d = ac->ahiac_DriverData;

    if (!d)
        return;
    drv_Stop(AHISF_PLAY | AHISF_RECORD, ac);
    drv_release(d);
    ac->ahiac_DriverData = NULL;
    Forbid();
    Active = NULL;
    Permit();
}

ULONG drv_Start(ULONG flags, struct AHIAudioCtrlDrv *ac)
{
    struct XFDrv *d = ac->ahiac_DriverData;
    struct XfiSrcCfg c;
    ULONG afs, maxn;

    if (!d)
        return AHIE_UNKNOWN;
    if (flags & AHISF_RECORD)
        return AHIE_UNKNOWN;        /* no recording yet */
    drv_Stop(flags, ac);
    if (!(flags & AHISF_PLAY))
        return AHIE_OK;

    d->buftype = ac->ahiac_BuffType;
    afs = ahi_frame_size(d->buftype);
    if (!afs)
        return AHIE_BADSAMPLETYPE;
    /* the mixer may write ahiac_BuffSize bytes per pass, no more */
    d->mix_cap = ac->ahiac_BuffSize / afs;
    maxn = ac->ahiac_MaxBuffSamples;
    if (d->mix_cap > maxn)
        maxn = d->mix_cap;
    d->stage_cap = PLAY_HALF + maxn;
    d->mixtmp = AllocVec(ac->ahiac_BuffSize + 16, MEMF_PUBLIC | MEMF_CLEAR);
    d->stage = AllocVec(d->stage_cap * 4, MEMF_PUBLIC | MEMF_CLEAR);
    if (!d->mixtmp || !d->stage)
    {
        drv_Stop(AHISF_PLAY, ac);
        return AHIE_NOMEM;
    }
    d->stage_frames = 0;

    /* start on silence; the first half crossings fill it (as ca0106) */
    memset(page_cpu(d, PG_PLAY), 0, XFI_PAGE);
    CacheClearE(page_cpu(d, PG_PLAY), XFI_PAGE, CACRF_ClearD);
    d->playing = 1;

    /* Linux src_rsc_init + atc_pcm_playback_prepare/start (xfprobe 7a) */
    src_default(d, SRC_PLAY);
    src_default(d, SRC_PLAY2);
    xfi_src_enable(&d->hw, SRC_PLAY, TRUE);
    xfi_src_enable(&d->hw, SRC_PLAY2, TRUE);

    memset(&c, 0, sizeof(c));
    c.state = SRC_STATE_INIT;
    c.bm = TRUE;
    c.sf = SRC_SF_S16;
    c.pm = TRUE;                /* interleave master */
    c.rom = select_rom(d->pitch);
    c.ilsz = 1;                 /* two interleaved channels */
    c.cisz = 0x100;
    c.sa = d->play_sa;
    c.la = d->play_sa + XFI_PAGE;
    c.ca = d->play_sa + 0x100;
    c.pitch = d->pitch;

    d->cur_half = 0;            /* both halves start silent */
    d->crossings = d->served = 0;
    d->fast_irqs = 0;
    d->storm = 0;
    xfi_src_write(&d->hw, SRC_PLAY, &c);

    /* CA polling timer */
    xfi_gip_clear(&d->hw);
    d->last_wc = xfi_rd(&d->hw, WC);
    xfi_set_gie(&d->hw, IT_INT);
    xfi_timer_set(&d->hw, POLL_TICKS);
    return AHIE_OK;
}

void drv_Update(ULONG flags, struct AHIAudioCtrlDrv *ac)
{
    /* PlayerFreq/BuffSamples changes are picked up per mixing pass */
    (void)flags;
    (void)ac;
}

void drv_Stop(ULONG flags, struct AHIAudioCtrlDrv *ac)
{
    struct XFDrv *d = ac->ahiac_DriverData;

    if (!d || !(flags & AHISF_PLAY))
        return;
    /* one interrupt-free section: after it the timer cannot re-arm (the
     * handler only re-arms while playing and GIE is 0) */
    Disable();
    timer_kill_nl(d);
    xfi_gip_clear_nl(&d->hw);
    Enable();
    /* Called from task context with interrupts enabled (AHI does): on a
     * single 68k a soft interrupt Cause()d before this point has run when
     * Enable() returned, and any later one sees playing == 0 and returns,
     * so the buffers can go. */
    play_hw_stop(d);
    xfi_src_enable(&d->hw, SRC_PLAY, FALSE);
    xfi_src_enable(&d->hw, SRC_PLAY2, FALSE);
    if (d->mixtmp)
        FreeVec(d->mixtmp);
    if (d->stage)
        FreeVec(d->stage);
    d->mixtmp = NULL;
    d->stage = NULL;
}

LONG drv_GetAttr(ULONG attr, LONG arg, LONG def, struct TagItem *tags,
                 struct AHIAudioCtrlDrv *ac)
{
    (void)ac;
    (void)tags;
    switch (attr)
    {
        case AHIDB_Bits:
            return 16;
        case AHIDB_Frequencies:
            return NFREQS;
        case AHIDB_Frequency:
            return (ULONG)arg < NFREQS ? (LONG)Freqs[arg] : 48000;
        case AHIDB_Index:
            return (LONG)nearest_freq_index((ULONG)arg);
        case AHIDB_Author:
            return (LONG)"sbxfi-ahi contributors";
        case AHIDB_Copyright:
            return (LONG)"GPL-2.0-or-later; chip setup from Linux ALSA ctxfi";
        case AHIDB_Version:
            return (LONG)LibIdString;
        case AHIDB_Annotation:
            return (LONG)"Sound Blaster X-Fi (EMU20K1) front line output, "
                         "hardware sample rate conversion";
        case AHIDB_Record:
        case AHIDB_FullDuplex:
            return FALSE;
        case AHIDB_Realtime:
            return TRUE;
        case AHIDB_MaxPlaySamples:
            return def + 2 * PLAY_HALF;
        case AHIDB_MinOutputVolume:
            return 0;
        case AHIDB_MaxOutputVolume:
            return 0x10000;
        case AHIDB_Inputs:
            return 0;
        case AHIDB_Outputs:
            return 1;
        case AHIDB_Output:
            return (LONG)"Line out (front)";
        default:
            return def;
    }
}

ULONG drv_HardwareControl(ULONG attr, LONG arg, struct AHIAudioCtrlDrv *ac)
{
    struct XFDrv *d = ac ? ac->ahiac_DriverData : NULL;

    if (!d)
        return FALSE;
    switch (attr)
    {
        case AHIC_OutputVolume:
            if (arg < 0)
                arg = 0;
            if (arg > 0x10000)
                arg = 0x10000;
            d->outvol = arg;
            set_volume(d);
            return TRUE;
        case AHIC_OutputVolume_Query:
            return d->outvol;
        case AHIC_Output:
            return arg == 0;
        case AHIC_Output_Query:
            return 0;
        default:
            return FALSE;
    }
}

void drv_Cleanup(void)
{
}
