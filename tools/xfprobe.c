/*
 * xfprobe - hardware discovery probe for the Creative Sound Blaster X-Fi
 * (EMU20K1, SB0460 and relatives) on AmigaOS 68k with openpci.library.
 *
 * Runs a series of gated stages and writes everything to a log file that
 * is checkpointed to disk (closed, flushed, reopened) after every stage and
 * before every risky step, so a freeze still leaves a useful log.
 *
 *   0 environment          5 interrupts (forced, interval timer)
 *   1 PCI                  6 codecs (I2C DAC + ADC, outputs muted)
 *   2 registers + stop     7 page table / bus master (play fetch, PTE order)
 *   3 DMA memory           8 internal digital loopback (S16, mixer, S32)
 *   4 chip init            9 audible test tone (only with TONE)
 *
 * Usage: xfprobe [LEVEL=n] [LOG=file] [DMA=AUTO|OPENPCI|PROMETHEUS]
 *                [NOIRQ] [TONE] [FORCE]
 *
 * DMA safety: bus mastering is enabled only after the page table is in
 * place, every page table entry not in use points at a scratch page, and
 * any unexpected write (page table, scratch, play page, wrong page) or PCI
 * bus error stops all further DMA.
 *
 * GPL-2.0 (uses code derived from Linux sound/pci/ctxfi).
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <libraries/openpci.h>
#include <inline/openpci.h>
#include <inline/prometheus_dma.h>

#include "xfi_regs.h"
#include "xfi_hw.h"

#define VERSION_STR "0.3"
#define DATE_STR    "20.12.2026"
static const char vers[] __attribute__((used)) =
    "$VER: xfprobe " VERSION_STR " (" DATE_STR ")";

/* ---------------------------------------------------------------------- */
/* Abort and log state                                                     */
/* ---------------------------------------------------------------------- */

static BOOL aborted;        /* Ctrl-C seen (latched) */
static BOOL log_lost;       /* log file could not be written or reopened */

static BOOL check_abort(void);

static BPTR logfh;
static char logname[256] = "PROGDIR:xfprobe.log";
static struct MsgPort *logport;
static char logbuf[512];

static void Log(const char *fmt, ...)
{
    va_list ap;
    LONG n;

    va_start(ap, fmt);
    n = vsnprintf(logbuf, sizeof(logbuf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n >= (LONG)sizeof(logbuf))
        n = sizeof(logbuf) - 1;
    Write(Output(), logbuf, n);
    if (logfh && Write(logfh, logbuf, n) != n)
        log_lost = TRUE;
}

/* Close the file so the file system commits its length, ask it to write
 * all buffers to disk, then reopen for appending. */
static BOOL log_checkpoint(void)
{
    static BOOL flush_warned;

    if (!logfh)
        return FALSE;
    if (!Close(logfh))
        log_lost = TRUE;
    logfh = 0;
    /* some file systems do not implement ACTION_FLUSH; Close() already
     * committed the data to the handler, so only warn about it */
    if (logport && !DoPkt(logport, ACTION_FLUSH, 0, 0, 0, 0, 0) && !flush_warned)
    {
        flush_warned = TRUE;
        Printf("xfprobe: note: file system ignores ACTION_FLUSH\n");
    }
    logfh = Open(logname, MODE_READWRITE);
    if (!logfh || Seek(logfh, 0, OFFSET_END) < 0)
        log_lost = TRUE;
    if (log_lost)
        Printf("xfprobe: LOG FILE LOST, stopping before the next hardware step\n");
    return !log_lost;
}

static BOOL log_open(void)
{
    logfh = Open(logname, MODE_NEWFILE);
    if (!logfh)
        return FALSE;
    logport = ((struct FileHandle *)BADDR(logfh))->fh_Type;
    return TRUE;
}

/* Announce a step that could hang the machine; make sure the log is on
 * disk first.  Returns FALSE if the step must not be done. */
static BOOL risky(const char *what)
{
    if (check_abort())
        return FALSE;
    Log("  .. about to: %s\n", what);
    if (!log_checkpoint())
        return FALSE;
    Delay(5);
    return !check_abort();
}

/* ---------------------------------------------------------------------- */
/* Time                                                                    */
/* ---------------------------------------------------------------------- */

struct Device *TimerBase;
static struct MsgPort *tport;
static struct timerequest *treq;
static BOOL timer_open;
static ULONG eclock_freq;

static BOOL timer_init(void)
{
    tport = CreateMsgPort();
    if (!tport)
        return FALSE;
    treq = (struct timerequest *)CreateIORequest(tport, sizeof(*treq));
    if (!treq)
        return FALSE;
    if (OpenDevice((STRPTR)TIMERNAME, UNIT_MICROHZ, (struct IORequest *)treq, 0))
        return FALSE;
    timer_open = TRUE;
    TimerBase = treq->tr_node.io_Device;
    return TRUE;
}

static void timer_exit(void)
{
    if (timer_open)
        CloseDevice((struct IORequest *)treq);
    if (treq)
        DeleteIORequest((struct IORequest *)treq);
    if (tport)
        DeleteMsgPort(tport);
}

static void delay_ms(ULONG ms)
{
    treq->tr_node.io_Command = TR_ADDREQUEST;
    treq->tr_time.tv_secs = ms / 1000;
    treq->tr_time.tv_micro = (ms % 1000) * 1000;
    DoIO((struct IORequest *)treq);
}

static unsigned long long now_ticks(void)
{
    struct EClockVal e;
    eclock_freq = ReadEClock(&e);
    return ((unsigned long long)e.ev_hi << 32) | e.ev_lo;
}

static ULONG ticks_to_us(unsigned long long t)
{
    return (ULONG)(t * 1000000ULL / eclock_freq);
}

static BOOL check_abort(void)
{
    if (!aborted && (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C))
    {
        aborted = TRUE;
        Log("  ** Ctrl-C: aborting **\n");
    }
    return aborted || log_lost;
}

/* ---------------------------------------------------------------------- */
/* State                                                                   */
/* ---------------------------------------------------------------------- */

static struct XfiHw hw;
static int fails;
static BOOL chip_touched;   /* chip registers were written */
static BOOL dma_broken;     /* a guard failed: no more DMA at all */
/* Card writes into memory (stages 7b, 8) are always allowed (project
 * decision); the log records whether the DMA path is the one proven by
 * ca0106-ahi (Prometheus DMA arena). */
static BOOL writes_allowed = TRUE;
static const char *f_write_gate = "not decided";

#define NSTAGES 10
static const char *stage_name[NSTAGES] =
{
    "environment", "PCI", "registers", "DMA memory", "chip init",
    "interrupts", "codecs", "page table / bus master", "digital loopback",
    "test tone"
};
static const char *stage_res[NSTAGES];

/* findings for the summary */
static ULONG f_wc_rate, f_timer_rate, f_play_rate, f_rec_rate, f_play32_rate;
static const char *f_pte_order = "not tested";
static const char *f_route = "none";
static int f_fi = -1;
static BOOL fi_sets, fi_toggle, fi_tested, fi_stale;
static int f_rec_mode = -1;             /* capture wiring that wrote */
static const char *f_rec_how = "";
static BOOL f_play_ok;
static BOOL f_dac_ok, f_loop_s16, f_loop_mix, f_loop_s32, f_loop_ossamop;

static void result(const char *what, BOOL ok)
{
    Log("  %-52s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok)
        fails++;
}

static void stage_begin(int n)
{
    Log("\n=== [%d] %s ===\n", n, stage_name[n]);
}

static void stage_end(int n, const char *res)
{
    stage_res[n] = res;
    Log("  RESULT [%d] %s: %s\n", n, stage_name[n], res);
    log_checkpoint();
}

/* ---------------------------------------------------------------------- */
/* DMA block layout and device page table                                  */
/* ---------------------------------------------------------------------- */

#define PG_PT       0   /* device page table, 1024 entries */
#define PG_SCRATCH  1   /* every unused PTE points here */
#define PG_PLAY     2
#define PG_RECA     3
#define PG_RECB     4
#define NPAGES      5

/* device virtual pages (PTE indices); pairs are duplicated so a swapped
 * 64-bit fetch of the table cannot point anywhere else */
#define VA_PLAY     2   /* PTE 2,3 -> PG_PLAY */
#define VA_ORDER    4   /* PTE 4 -> PG_RECA, PTE 5 -> PG_RECB */
#define VA_REC      6   /* PTE 6,7 -> PG_RECA */

#define SCRATCH_PAT 0x5a5a5a5aUL
#define REC_PAT     0xaaaaaaaaUL

static ULONG pte_shadow[1024];      /* what the page table must contain */
static ULONG play_shadow[1024];     /* what the play page must contain */

static UBYTE *page_cpu(ULONG pg)
{
    return hw.dma_cpu + pg * XFI_PAGE;
}

static ULONG page_phys(ULONG pg)
{
    return hw.dma_pci + pg * XFI_PAGE;
}

/* PTEs are 32-bit little endian bus addresses */
static void pte_set(ULONG va_page, ULONG pg)
{
    ULONG v = xfi_swap32(page_phys(pg));
    pte_shadow[va_page] = v;
    ((volatile ULONG *)page_cpu(PG_PT))[va_page] = v;
}

static void page_fill(ULONG pg, ULONG pat)
{
    volatile ULONG *p = (volatile ULONG *)page_cpu(pg);
    ULONG i;

    for (i = 0; i < XFI_PAGE / 4; i++)
        p[i] = pat;
}

static void cache_push(ULONG pg, ULONG npages)
{
    CacheClearE(page_cpu(pg), npages * XFI_PAGE, CACRF_ClearD);
}

static void pt_reset(void)
{
    ULONG i;

    for (i = 0; i < 1024; i++)
        pte_set(i, PG_SCRATCH);
    page_fill(PG_SCRATCH, SCRATCH_PAT);
    cache_push(0, NPAGES);
}

static ULONG page_count_not(ULONG pg, ULONG pat)
{
    volatile ULONG *p = (volatile ULONG *)page_cpu(pg);
    ULONG i, n = 0;

    CacheClearE((APTR)p, XFI_PAGE, CACRF_ClearD);
    for (i = 0; i < XFI_PAGE / 4; i++)
        if (p[i] != pat)
            n++;
    return n;
}

static ULONG page_count_diff(ULONG pg, const ULONG *expect)
{
    volatile ULONG *p = (volatile ULONG *)page_cpu(pg);
    ULONG i, n = 0;

    CacheClearE((APTR)p, XFI_PAGE, CACRF_ClearD);
    for (i = 0; i < XFI_PAGE / 4; i++)
        if (p[i] != expect[i])
            n++;
    return n;
}

static void play_commit(void)
{
    volatile ULONG *p = (volatile ULONG *)page_cpu(PG_PLAY);
    ULONG i;

    for (i = 0; i < 1024; i++)
        p[i] = play_shadow[i];
    cache_push(PG_PLAY, 1);
}

/* ---------------------------------------------------------------------- */
/* PCI status and DMA guards                                               */
/* ---------------------------------------------------------------------- */

static UWORD pci_status(void)
{
    return pci_read_config_word(PCI_STATUS, hw.dev);
}

static void pci_status_clear(void)
{
    pci_write_config_word(PCI_STATUS, 0xf900, hw.dev);
}

static BOOL pci_status_report(const char *when)
{
    UWORD s = pci_status();
    Log("     PCI_STATUS %s: $%04x%s%s%s%s%s\n", when, s,
        (s & 0x8000) ? " PARITY-ERROR" : "",
        (s & 0x4000) ? " SERR" : "",
        (s & 0x2000) ? " MASTER-ABORT" : "",
        (s & 0x1000) ? " TARGET-ABORT(rcvd)" : "",
        (s & 0x0800) ? " TARGET-ABORT(sig)" : "");
    return (s & 0xf900) == 0;
}

static void dma_halt(const char *why)
{
    ULONG i;

    Log("  !! DMA HALTED: %s\n", why);
    for (i = 0; i < 8; i++)
        xfi_src_stop(&hw, i);
    xfi_src_disable_all(&hw);
    xfi_wr(&hw, TRNCTL, 0);
    Log("     bus master off: %s\n", xfi_bus_master(&hw, FALSE) ? "yes" : "NO");
    dma_broken = TRUE;
    fails++;
}

/*
 * Checks everything the card must not have written.  'target' is the page
 * that was legitimately written (PG_RECA/PG_RECB) or -1; 'other' is a
 * second capture page that must be untouched, or -1.
 */
static BOOL guards_ok(const char *when, LONG other)
{
    ULONG pt = page_count_diff(PG_PT, pte_shadow);
    ULONG sc = page_count_not(PG_SCRATCH, SCRATCH_PAT);
    ULONG pl = page_count_diff(PG_PLAY, play_shadow);
    ULONG ot = other >= 0 ? page_count_not((ULONG)other, REC_PAT) : 0;
    BOOL bus = pci_status_report(when);
    BOOL ok = !pt && !sc && !pl && !ot && bus;

    if (!ok)
    {
        Log("     guard: page table %lu, scratch %lu, play page %lu, "
            "other page %lu changed longs\n", pt, sc, pl, ot);
        dma_halt("unexpected memory write or PCI bus error");
    }
    return ok;
}

/* ---------------------------------------------------------------------- */
/* Test signals                                                            */
/* ---------------------------------------------------------------------- */

static const UWORD qsin[257] =
{
        0,   201,   402,   603,   804,  1005,  1206,  1407,  1608,  1809,  2009,  2210,
     2410,  2611,  2811,  3012,  3212,  3412,  3612,  3811,  4011,  4210,  4410,  4609,
     4808,  5007,  5205,  5404,  5602,  5800,  5998,  6195,  6393,  6590,  6786,  6983,
     7179,  7375,  7571,  7767,  7962,  8157,  8351,  8545,  8739,  8933,  9126,  9319,
     9512,  9704,  9896, 10087, 10278, 10469, 10659, 10849, 11039, 11228, 11417, 11605,
    11793, 11980, 12167, 12353, 12539, 12725, 12910, 13094, 13279, 13462, 13645, 13828,
    14010, 14191, 14372, 14553, 14732, 14912, 15090, 15269, 15446, 15623, 15800, 15976,
    16151, 16325, 16499, 16673, 16846, 17018, 17189, 17360, 17530, 17700, 17869, 18037,
    18204, 18371, 18537, 18703, 18868, 19032, 19195, 19357, 19519, 19680, 19841, 20000,
    20159, 20317, 20475, 20631, 20787, 20942, 21096, 21250, 21403, 21554, 21705, 21856,
    22005, 22154, 22301, 22448, 22594, 22739, 22884, 23027, 23170, 23311, 23452, 23592,
    23731, 23870, 24007, 24143, 24279, 24413, 24547, 24680, 24811, 24942, 25072, 25201,
    25329, 25456, 25582, 25708, 25832, 25955, 26077, 26198, 26319, 26438, 26556, 26674,
    26790, 26905, 27019, 27133, 27245, 27356, 27466, 27575, 27683, 27790, 27896, 28001,
    28105, 28208, 28310, 28411, 28510, 28609, 28706, 28803, 28898, 28992, 29085, 29177,
    29268, 29358, 29447, 29534, 29621, 29706, 29791, 29874, 29956, 30037, 30117, 30195,
    30273, 30349, 30424, 30498, 30571, 30643, 30714, 30783, 30852, 30919, 30985, 31050,
    31113, 31176, 31237, 31297, 31356, 31414, 31470, 31526, 31580, 31633, 31685, 31736,
    31785, 31833, 31880, 31926, 31971, 32014, 32057, 32098, 32137, 32176, 32213, 32250,
    32285, 32318, 32351, 32382, 32412, 32441, 32469, 32495, 32521, 32545, 32567, 32589,
    32609, 32628, 32646, 32663, 32678, 32692, 32705, 32717, 32728, 32737, 32745, 32752,
    32757, 32761, 32765, 32766, 32767,
};

/* sin(2*pi*i/1024) * 32767 */
static LONG sin1024(ULONG i)
{
    i &= 1023;
    if (i < 256)  return qsin[i];
    if (i < 512)  return qsin[512 - i];
    if (i < 768)  return -(LONG)qsin[i - 512];
    return -(LONG)qsin[1024 - i];
}

/* amplitude scaled sine, k cycles per 'frames' frames (frames | 1024) */
static LONG tone(ULONG n, ULONG k, ULONG frames, LONG amp)
{
    return (sin1024(n * k * (1024 / frames)) * amp) / 32767;
}

#define PLAY_AMP    8192        /* -12 dBFS */
/* S16: 1024 frames per page; cycles per page */
#define K16_L       21          /* ~984 Hz at 48 kHz -> 42 crossings */
#define K16_R       43          /* ~2016 Hz          -> 86 crossings */
/* S32: 512 frames per page, deliberately different signature:
 * per 1024 recorded frames 10 and 62 cycles -> 20 and 124 crossings */
#define K32_L       5           /* ~469 Hz */
#define K32_R       31          /* ~2906 Hz */

static WORD play16_l[1024], play16_r[1024];    /* reference for bit-exact */

static void fill_play_s16(LONG amp_l, LONG amp_r)
{
    ULONG n;

    for (n = 0; n < 1024; n++)
    {
        WORD l = (WORD)tone(n, K16_L, 1024, amp_l);
        WORD r = (WORD)tone(n, K16_R, 1024, amp_r);
        play16_l[n] = l;
        play16_r[n] = r;
        play_shadow[n] = ((ULONG)xfi_swap16((UWORD)l) << 16) | xfi_swap16((UWORD)r);
    }
    play_commit();
}

static void fill_play_s32(void)
{
    ULONG n;

    for (n = 0; n < 512; n++)
    {
        LONG l = tone(n, K32_L, 512, PLAY_AMP) * 65536L;
        LONG r = tone(n, K32_R, 512, PLAY_AMP) * 65536L;
        play_shadow[2 * n] = xfi_swap32((ULONG)l);
        play_shadow[2 * n + 1] = xfi_swap32((ULONG)r);
    }
    play_commit();
}

/* ---------------------------------------------------------------------- */
/* Signal analysis of a recorded page (1024 S16 LE stereo frames)          */
/* ---------------------------------------------------------------------- */

static WORD rec_l[1024], rec_r[1024];

static void rec_load(ULONG pg, BOOL bigendian)
{
    volatile ULONG *p = (volatile ULONG *)page_cpu(pg);
    ULONG n, v;

    CacheClearE((APTR)p, XFI_PAGE, CACRF_ClearD);
    for (n = 0; n < 1024; n++)
    {
        v = p[n];
        if (!bigendian)
        {
            rec_l[n] = (WORD)xfi_swap16((UWORD)(v >> 16));
            rec_r[n] = (WORD)xfi_swap16((UWORD)v);
        }
        else
        {
            rec_l[n] = (WORD)(v >> 16);
            rec_r[n] = (WORD)v;
        }
    }
}

/* zero crossings with hysteresis, and the peak */
static void chan_stats(const WORD *s, ULONG *cross, LONG *peak)
{
    LONG pk = 0, th, v;
    int state = 0;
    ULONG n, c = 0;

    for (n = 0; n < 1024; n++)
    {
        v = s[n] < 0 ? -(LONG)s[n] : s[n];
        if (v > pk)
            pk = v;
    }
    th = pk / 4;
    for (n = 0; n < 1024; n++)
    {
        if (s[n] > th)
        {
            if (state < 0)
                c++;
            state = 1;
        }
        else if (s[n] < -th)
        {
            if (state > 0)
                c++;
            state = -1;
        }
    }
    *cross = c;
    *peak = pk;
}

static BOOL cross_ok(ULONG c, ULONG cycles)
{
    return c + 3 >= 2 * cycles && c <= 2 * cycles + 3;
}

/* Bit-exact search against the S16 play reference (L and R). */
static void exact_check(void)
{
    ULONG d, n, best_d = 0, exact = 0;
    LONG best_err = 0x7fffffffL, maxdiff = 0, e;

    for (d = 0; d < 1024; d++)
    {
        LONG err = 0;
        for (n = 0; n < 64 && err < best_err; n++)
        {
            e = rec_l[n] - play16_l[(n + d) & 1023];
            err += e < 0 ? -e : e;
            e = rec_r[n] - play16_r[(n + d) & 1023];
            err += e < 0 ? -e : e;
        }
        if (err < best_err)
        {
            best_err = err;
            best_d = d;
        }
    }
    for (n = 0; n < 1024; n++)
    {
        LONG el = rec_l[n] - play16_l[(n + best_d) & 1023];
        LONG er = rec_r[n] - play16_r[(n + best_d) & 1023];
        if (!el && !er)
            exact++;
        if (el < 0) el = -el;
        if (er < 0) er = -er;
        if (el > maxdiff) maxdiff = el;
        if (er > maxdiff) maxdiff = er;
    }
    Log("     best alignment offset %lu frames: %lu/1024 frames bit-exact, "
        "max |diff| %ld\n", best_d, exact, maxdiff);
}

/* Returns TRUE if the page holds the expected tone pair. */
static BOOL analyze(ULONG pg, ULONG kl, ULONG kr, BOOL s16ref, const char *label)
{
    ULONG written = page_count_not(pg, REC_PAT);
    ULONG cl, cr;
    LONG pl, pr;
    BOOL ok;
    volatile ULONG *p = (volatile ULONG *)page_cpu(pg);

    Log("   %s: %lu/1024 longs written by the card\n", label, written);
    Log("     first longs: %08lx %08lx %08lx %08lx %08lx %08lx\n",
        p[0], p[1], p[2], p[3], p[4], p[5]);
    if (written < 1000)
    {
        Log("     capture page not completely written, no analysis\n");
        return FALSE;
    }

    rec_load(pg, FALSE);
    chan_stats(rec_l, &cl, &pl);
    chan_stats(rec_r, &cr, &pr);
    Log("     L: %lu crossings (expect %lu), peak %ld   R: %lu crossings "
        "(expect %lu), peak %ld   (sent peak %d)\n",
        cl, 2 * kl, pl, cr, 2 * kr, pr, PLAY_AMP);
    ok = cross_ok(cl, kl) && cross_ok(cr, kr) && pl > 1000 && pr > 1000;
    if (!ok && cross_ok(cl, kr) && cross_ok(cr, kl))
        Log("     -> channels are SWAPPED (L carries the right tone)\n");
    else if (!ok)
    {
        ULONG bl, br;
        LONG ql, qr;
        rec_load(pg, TRUE);
        chan_stats(rec_l, &bl, &ql);
        chan_stats(rec_r, &br, &qr);
        Log("     as big endian: L %lu crossings peak %ld, R %lu crossings "
            "peak %ld\n", bl, ql, br, qr);
        if (cross_ok(bl, kl) && cross_ok(br, kr))
            Log("     -> recorded data is BIG ENDIAN\n");
        rec_load(pg, FALSE);
    }
    if (ok && s16ref)
        exact_check();
    return ok;
}

/* ---------------------------------------------------------------------- */
/* SRC setups (Linux ctsrc.c / ctatc.c semantics, msr = 1, 48 kHz)         */
/* ---------------------------------------------------------------------- */

#define SRC_PLAY    0   /* interleaved master (L) */
#define SRC_PLAY2   1   /* interleaved slave (R) */
#define SRC_REC     2   /* memory write (OSS mode: interleave master L) */
#define SRC_REC2    3   /* OSS mode only: interleave slave R */

/* Capture wiring.  xfprobe 0.2 fed one SRC straight from the play SRC
 * slots through a 3-entry ring, and the SRC never ran.
 *  REC_LINUX: ctatc.c - one MEMWR SRC, both channels map to it, ring
 *             entries at addresses 0 and 1 only.
 *  REC_OSS:   sbxfi_hwaccess.c SetupAndStartRecordSRC - two SRCs, master
 *             with PM + ILSZ=1 and slave; ring L -> master, R -> slave
 *             plus the 0x80 conjugate entries, ring address = SRC number. */
#define REC_LINUX   0
#define REC_OSS     1
static int rec_mode = REC_LINUX;

#define PITCH_1     0x01000000UL

/* Linux src_default_config_memrd / memwr */
static void src_default(ULONG idx, BOOL wr)
{
    struct XfiSrcCfg c;

    memset(&c, 0, sizeof(c));
    c.state = SRC_STATE_OFF;
    c.bm = TRUE;
    c.wr = wr;
    c.sf = SRC_SF_S16;
    c.cisz = 0x80;
    c.sa = 0;
    c.la = 0x1000;
    c.ca = 0x80;
    c.pitch = PITCH_1;
    xfi_src_write(&hw, idx, &c);
}

static ULONG play_sa;

/* prepare (Linux src_rsc_init for an interleaved pair) */
static void play_prepare(void)
{
    src_default(SRC_PLAY, FALSE);
    src_default(SRC_PLAY2, FALSE);
    xfi_src_enable(&hw, SRC_PLAY, TRUE);
    xfi_src_enable(&hw, SRC_PLAY2, TRUE);
}

/* start (Linux atc_pcm_playback_start) */
static void play_start(ULONG sf)
{
    struct XfiSrcCfg c;

    memset(&c, 0, sizeof(c));
    play_sa = VA_PLAY * XFI_PAGE;
    c.state = SRC_STATE_INIT;
    c.bm = TRUE;
    c.sf = sf;
    c.pm = TRUE;            /* interleave master */
    c.rom = 1;              /* select_rom(1.0) */
    c.ilsz = 1;             /* two interleaved channels */
    c.cisz = 0x100;
    c.sa = play_sa;
    c.la = play_sa + XFI_PAGE;
    c.ca = play_sa + 0x100;
    c.pitch = PITCH_1;
    xfi_src_write(&hw, SRC_PLAY, &c);
}

static void play_stop(void)
{
    xfi_src_stop(&hw, SRC_PLAY);
    xfi_src_stop(&hw, SRC_PLAY2);
}

static void rec_unmap(void)
{
    static const UWORD used[] = { 1, 2, 3, 0x82, 0x83 };
    ULONG i;

    for (i = 0; i < sizeof(used) / sizeof(used[0]); i++)
        xfi_srcimap_write(&hw, used[i], 0, 0, 0);
    xfi_srcimap_write(&hw, 0, 0, 0, 0);     /* Linux init_imap */
}

/* slot_l < slot_r: the ring is kept in ascending slot order */
static void rec_map(ULONG slot_l, ULONG slot_r)
{
    rec_unmap();
    if (rec_mode == REC_LINUX)
    {
        /* input_mapper_add: the first entry replaces init_imap at 0 */
        xfi_srcimap_write(&hw, 1, slot_r, 0, SRC_REC);
        xfi_srcimap_write(&hw, 0, slot_l, 1, SRC_REC);
    }
    else
    {
        /* SetupRecordInputMapper with srcch = 2 */
        xfi_srcimap_write(&hw, SRC_REC, slot_l, SRC_REC2, SRC_REC);
        xfi_srcimap_write(&hw, SRC_REC2, slot_r, 0x80 + SRC_REC, SRC_REC2);
        xfi_srcimap_write(&hw, 0x80 + SRC_REC, slot_l + 0x800,
                          0x80 + SRC_REC2, 0x80 + SRC_REC);
        xfi_srcimap_write(&hw, 0x80 + SRC_REC2, slot_r + 0x800, 0,
                          0x80 + SRC_REC2);
        xfi_srcimap_write(&hw, 0, 0, SRC_REC, 0);
    }
}

static void log_imap(void)
{
    Log("     SRCIMAP 0:%08lx 1:%08lx 2:%08lx 3:%08lx 82:%08lx 83:%08lx\n",
        xfi_rd(&hw, SRCIMAP), xfi_rd(&hw, SRCIMAP + 1 * SRC_STRIDE),
        xfi_rd(&hw, SRCIMAP + 2 * SRC_STRIDE),
        xfi_rd(&hw, SRCIMAP + 3 * SRC_STRIDE),
        xfi_rd(&hw, SRCIMAP + 0x82 * SRC_STRIDE),
        xfi_rd(&hw, SRCIMAP + 0x83 * SRC_STRIDE));
}

static ULONG rec_sa;

/* Linux atc_pcm_capture_start / OSS SetupAndStartRecordSRC.
 * Returns FALSE (capture SRCs stopped) if the sync enable did not happen. */
static BOOL rec_start(ULONG va_page)
{
    struct XfiSrcCfg c;

    xfi_src_enable(&hw, SRC_REC, FALSE);
    xfi_src_enable(&hw, SRC_REC2, FALSE);
    src_default(SRC_REC, TRUE);
    src_default(SRC_REC2, TRUE);
    memset(&c, 0, sizeof(c));
    rec_sa = va_page * XFI_PAGE;
    c.state = SRC_STATE_RUN;
    c.bm = TRUE;
    c.wr = TRUE;
    c.sf = SRC_SF_S16;
    c.sa = rec_sa;
    c.la = rec_sa + XFI_PAGE;
    c.pitch = PITCH_1;
    if (rec_mode == REC_LINUX)
    {
        c.cisz = 0x80;
        c.ca = rec_sa;
        xfi_src_write(&hw, SRC_REC, &c);
    }
    else
    {
        /* OSS: slave Ctl 0x24d CCR 0x80, master Ctl 0x64d|ILSZ CCR 0x100 */
        c.ca = rec_sa + 0x80;
        c.cisz = 0x80;
        xfi_src_write(&hw, SRC_REC2, &c);
        c.pm = TRUE;
        c.ilsz = 1;
        c.cisz = 0x100;
        xfi_src_write(&hw, SRC_REC, &c);
        xfi_src_enable(&hw, SRC_REC2, TRUE);
    }
    if (!xfi_src_enable_sync(&hw, SRC_REC))
    {
        xfi_src_stop(&hw, SRC_REC);
        xfi_src_stop(&hw, SRC_REC2);
        xfi_src_enable(&hw, SRC_REC2, FALSE);
        Log("     SRCENBSTAT stayed busy (%lu polls): capture not started\n",
            hw.last_poll);
        fails++;
        return FALSE;
    }
    return TRUE;
}

static void rec_stop(void)
{
    xfi_src_stop(&hw, SRC_REC);
    xfi_src_stop(&hw, SRC_REC2);
    xfi_src_enable(&hw, SRC_REC, FALSE);
    xfi_src_enable(&hw, SRC_REC2, FALSE);
}

static void dump_src(ULONG idx);

/* registers of the running capture, read before anything is stopped */
static void rec_dump_running(void)
{
    dump_src(SRC_REC);
    if (rec_mode == REC_OSS)
        dump_src(SRC_REC2);
    Log("     SRCENB0=%08lx SRCENBSTAT=%08lx SRCMCTL=%08lx\n",
        xfi_rd(&hw, SRCENB), xfi_rd(&hw, SRCENBSTAT), xfi_rd(&hw, SRCMCTL));
    log_imap();
}

static void dump_src(ULONG idx)
{
    ULONG b = idx * SRC_STRIDE;
    Log("     SRC%lu CTL=%08lx CCR=%08lx CA=%08lx SA=%08lx LA=%08lx CF=%08lx\n",
        idx, xfi_rd(&hw, SRCCTL + b), xfi_rd(&hw, SRCCCR + b),
        xfi_rd(&hw, SRCCA + b), xfi_rd(&hw, SRCSA + b), xfi_rd(&hw, SRCLA + b),
        xfi_rd(&hw, SRCCF + b));
}

/*
 * Follows the current address of one SRC for 'ms' milliseconds, sampling
 * about every 2 ms.  Intervals longer than max_gap_us (could hide a whole
 * loop) are discarded.  Returns bytes per second over the accepted time.
 * The accepted address window is [sa, sa + page + 0x200] (CA runs ahead of
 * the data by up to the cache size).
 */
struct CaStats
{
    ULONG rate, lo, hi, outside, samples, dropped, max_gap_us, acc_us;
    ULONG glitch, glitch_val;   /* bad single reads, corrected by a re-read */
};

#define MIN_ACC_US  100000UL    /* a rate needs >= 100 ms of samples */

/* expected bytes/s; a delta above 2x that over the interval is impossible */
static void measure_ca(ULONG idx, ULONG sa, ULONG ms, ULONG max_gap_us,
                       ULONG expect, struct CaStats *st)
{
    unsigned long long t0, tp, t;
    ULONG ca, pos, ppos, total = 0, gap, el, d, maxd;
    ULONG lim = sa + XFI_PAGE + 0x200;
    BOOL pvalid;

    memset(st, 0, sizeof(*st));
    st->lo = 0xffffffffUL;
    ca = xfi_src_ca(&hw, idx);
    pvalid = ca >= sa && ca <= lim;
    ppos = (ca - sa) % XFI_PAGE;
    t0 = tp = now_ticks();
    do
    {
        delay_ms(2);
        ca = xfi_src_ca(&hw, idx);
        if (ca < sa || ca > lim)
        {
            /* Linux atc_pcm_playback_position knows "bad ca" reads (xfprobe
             * 0.1 saw one CA=0 in 233 reads): re-read before judging */
            ULONG ca2 = xfi_src_ca(&hw, idx);

            if (ca2 >= sa && ca2 <= lim)
            {
                st->glitch++;
                st->glitch_val = ca;
                ca = ca2;
            }
        }
        t = now_ticks();
        gap = ticks_to_us(t - tp);
        tp = t;
        st->samples++;
        if (gap > st->max_gap_us)
            st->max_gap_us = gap;
        if (ca < st->lo) st->lo = ca;
        if (ca > st->hi) st->hi = ca;
        if (ca < sa || ca > lim)
        {
            st->outside++;
            pvalid = FALSE;
        }
        else
        {
            /* offsets within the loop: no underflow across the wrap */
            pos = (ca - sa) % XFI_PAGE;
            d = (pos + XFI_PAGE - ppos) % XFI_PAGE;
            maxd = (ULONG)((unsigned long long)expect * 2 * gap / 1000000ULL);
            if (!pvalid || gap > max_gap_us || d > maxd)
                st->dropped++;
            else
            {
                total += d;
                st->acc_us += gap;
            }
            ppos = pos;
            pvalid = TRUE;
        }
        el = ticks_to_us(t - t0);
    } while (el < ms * 1000 && !check_abort());
    st->rate = st->acc_us >= MIN_ACC_US ?
               (ULONG)((unsigned long long)total * 1000000ULL / st->acc_us) : 0;
}

/* one predicate for every rate check: right rate, never outside, enough data */
static BOOL ca_ok(const struct CaStats *st, ULONG expect)
{
    return st->outside == 0 && st->acc_us >= MIN_ACC_US &&
           st->glitch * 20 <= st->samples &&
           st->rate > expect - expect / 10 && st->rate < expect + expect / 10;
}

static void log_ca(const char *label, const struct CaStats *st, ULONG sa)
{
    Log("  %s: %lu bytes/s over %lu us, CA %08lx..%08lx (window %08lx..%08lx), "
        "%lu/%lu outside, %lu dropped, max gap %lu us\n", label, st->rate,
        st->acc_us, st->lo, st->hi, sa, sa + XFI_PAGE + 0x200, st->outside,
        st->samples, st->dropped, st->max_gap_us);
    if (st->glitch)
        Log("     %lu bad CA read(s) corrected by re-read (last bad value %08lx)\n",
            st->glitch, st->glitch_val);
}

/* ---------------------------------------------------------------------- */
/* Interrupt callback for stage 5                                          */
/* ---------------------------------------------------------------------- */

static volatile ULONG irq_fi, irq_it, irq_bits;
static ULONG irq_ticks;

static void probe_irq(struct XfiHw *h, ULONG gip)
{
    irq_bits |= gip;
    if (gip & FI_INT)
        irq_fi++;
    if (gip & IT_INT)
    {
        irq_it++;
        /* re-arm (as Linux and OSS do on every timer interrupt) */
        xfi_wr_nl(h, TIMR, irq_ticks | TIMR_IE | TIMR_IP);
    }
}

/* ---------------------------------------------------------------------- */
/* Stages                                                                  */
/* ---------------------------------------------------------------------- */

static void list_pci(void)
{
    struct pci_dev *d = NULL;
    int n = 0;

    Log("  PCI devices (wildcard walk):\n");
    while ((d = pci_find_device(0xffff, 0xffff, d)) != NULL && n < 32)
    {
        Log("   %04x:%04x devfn=$%02x class=$%06lx irq=%lu BAR0=$%08lx\n",
            d->vendor, d->device, d->devfn, d->devclass, d->irq,
            d->base_address[0]);
        n++;
    }
    if (!n)
        Log("   (wildcard search not supported by this openpci.library)\n");
}

static BOOL prometheus_seen;

static void stage0(void)
{
    struct Library *prm;
    UWORD attn = SysBase->AttnFlags;

    stage_begin(0);
    Log("  xfprobe %s (%s)\n", VERSION_STR, DATE_STR);
    Log("  exec.library %u.%u, CPU %s, FPU %s\n",
        SysBase->LibNode.lib_Version, SysBase->LibNode.lib_Revision,
        (attn & AFF_68060) ? "68060" : (attn & AFF_68040) ? "68040" :
        (attn & AFF_68030) ? "68030" : (attn & AFF_68020) ? "68020" : "68000/010",
        (attn & (AFF_68881 | AFF_68882 | AFF_FPU40)) ? "yes" : "no");
    Log("  free memory: chip %lu KB, fast %lu KB, largest fast %lu KB\n",
        AvailMem(MEMF_CHIP) >> 10, AvailMem(MEMF_FAST) >> 10,
        AvailMem(MEMF_FAST | MEMF_LARGEST) >> 10);
    prm = OpenLibrary("prometheus.library", 0);
    if (prm)
    {
        Log("  prometheus.library %u.%u present\n", prm->lib_Version, prm->lib_Revision);
        prometheus_seen = TRUE;
        CloseLibrary(prm);
    }
    else
        Log("  prometheus.library not present\n");
    now_ticks();
    Log("  EClock %lu Hz, log file %s\n", eclock_freq, logname);
    stage_end(0, "OK");
}

static BOOL stage1(BOOL force)
{
    const char *err;
    ULONG i;

    stage_begin(1);
    err = xfi_open(&hw, force);
    if (OpenPciBase)
    {
        Log("  openpci.library %u.%u\n", hw.libver, hw.librev);
        list_pci();
    }
    if (hw.dev)
    {
        Log("  X-Fi %04x:%04x devfn=$%02x class=$%06lx irq=%lu\n",
            hw.dev->vendor, hw.dev->device, hw.dev->devfn,
            hw.dev->devclass, hw.dev->irq);
        Log("  subsystem $%08lx -> %s\n", hw.subsys, xfi_model_name(hw.model));
        for (i = 0; i < 6; i++)
            if (hw.dev->base_address[i])
                Log("  BAR%lu cpu=$%08lx size-field=$%08lx cfg=$%08lx\n", i,
                    hw.dev->base_address[i], hw.dev->base_size[i],
                    pci_read_config_long(PCI_BASE_ADDRESS_0 + 4 * i, hw.dev));
        Log("  config space:\n");
        for (i = 0; i < 0x100; i += 16)
            Log("   %02lx: %08lx %08lx %08lx %08lx\n", i,
                pci_read_config_long(i, hw.dev), pci_read_config_long(i + 4, hw.dev),
                pci_read_config_long(i + 8, hw.dev), pci_read_config_long(i + 12, hw.dev));
    }
    if (err)
    {
        Log("  ERROR: %s\n", err);
        fails++;
        stage_end(1, "FAIL");
        return FALSE;
    }
    Log("  PCI_COMMAND was $%04x, now $%04x (bus master off until stage 7)\n",
        hw.pci_cmd_orig, pci_read_config_word(PCI_COMMAND, hw.dev));
    Log("  latency=%u int line/pin=%u/%u\n",
        pci_read_config_byte(PCI_LATENCY_TIMER, hw.dev),
        pci_read_config_byte(PCI_INTERRUPT_LINE, hw.dev),
        pci_read_config_byte(PCI_INTERRUPT_PIN, hw.dev));
    pci_status_report("at start");
    result("card obtained (pci_obtain_card)", hw.owned);
    stage_end(1, "OK");
    return TRUE;
}

static BOOL stage2(void)
{
    ULONG gctl, id0, v, v2, i;
    BOOL ok;

    stage_begin(2);
    Log("  I/O BAR at $%08lx\n", (ULONG)hw.io);
    if (!risky("first register read through the I/O BAR"))
        return FALSE;
    gctl = xfi_rd(&hw, GCTL);
    id0 = xfi_rd(&hw, ID0);
    Log("  GCTL=%08lx PLLCTL=%08lx GPIO=%08lx GPIOCTL=%08lx\n",
        gctl, xfi_rd(&hw, PLLCTL), xfi_rd(&hw, GPIO), xfi_rd(&hw, GPIOCTL));
    Log("  ID0=%08lx ID1=%08lx ID2=%08lx ID3=%08lx\n",
        id0, xfi_rd(&hw, ID1), xfi_rd(&hw, ID2), xfi_rd(&hw, ID3));
    Log("  GIP=%08lx GIE=%08lx TIMR=%08lx WC=%08lx\n",
        xfi_rd(&hw, GIP), xfi_rd(&hw, GIE), xfi_rd(&hw, TIMR), xfi_rd(&hw, WC));
    Log("  TRNCTL=%08lx PTPALX=%08lx I2SCTL=%08lx SRCMCTL=%08lx\n",
        xfi_rd(&hw, TRNCTL), xfi_rd(&hw, PTPALX), xfi_rd(&hw, I2SCTL),
        xfi_rd(&hw, SRCMCTL));
    Log("  SRCENB0..3=%08lx %08lx %08lx %08lx SRCCTL0..2=%08lx %08lx %08lx\n",
        xfi_rd(&hw, SRCENB), xfi_rd(&hw, SRCENB + 0x100), xfi_rd(&hw, SRCENB + 0x200),
        xfi_rd(&hw, SRCENB + 0x300), xfi_rd(&hw, SRCCTL), xfi_rd(&hw, SRCCTL + 0x100),
        xfi_rd(&hw, SRCCTL + 0x200));
    Log("  pci-side 0xcc(lock)=%08lx 0xec(i2c status)=%08lx\n",
        xfi_pci_rd(&hw, XPCI_I2C_LOCK), xfi_pci_rd(&hw, XPCI_I2C_STATUS));

    /* index register read-back (informational) */
    Disable();
    xfi_outl(&hw, XFI_IO_ADDR, GPIOCTL);
    v = xfi_inl(&hw, XFI_IO_ADDR);
    Enable();
    Log("  index register: wrote %08lx, read back %08lx\n", (ULONG)GPIOCTL, v);
    if (hw.libver < 3)
    {
        v2 = pci_inl((ULONG)hw.io + XFI_IO_ADDR);
        Log("  pci_inl(index)=%08lx (raw cross-check)\n", v2);
    }
    ok = gctl != 0xffffffffUL && id0 != 0xffffffffUL;
    result("registers respond (not all ones)", ok);
    if (ok)
    {
        /* a card left running (earlier crashed run) must not keep doing DMA
         * or raising interrupts */
        chip_touched = TRUE;
        xfi_set_gie(&hw, 0);
        xfi_wr(&hw, TIMR, 0);
        for (i = 0; i < 8; i++)
            xfi_src_stop(&hw, i);
        xfi_src_disable_all(&hw);
        xfi_wr(&hw, TRNCTL, 0);
        Log("  safety stop: GIE, TIMR, SRC 0-7, SRCENB, TRNCTL cleared\n");
    }
    stage_end(2, ok ? "OK" : "FAIL");
    return ok;
}

static void dma_try(ULONG flags, const char *label)
{
    const char *err;
    ULONG i, bad = 0;
    volatile ULONG *p;

    err = xfi_dma_alloc(&hw, NPAGES * XFI_PAGE, flags);
    if (err)
    {
        Log("  %-20s: %s\n", label, err);
        return;
    }
    p = (volatile ULONG *)hw.dma_cpu;
    for (i = 0; i < NPAGES * 1024; i++)
        p[i] = i * 0x01010101UL ^ 0xa5a55a5aUL;
    CacheClearE(hw.dma_cpu, NPAGES * XFI_PAGE, CACRF_ClearD);
    for (i = 0; i < NPAGES * 1024; i++)
        if (p[i] != (i * 0x01010101UL ^ 0xa5a55a5aUL))
            bad++;
    Log("  %-20s: %s\n", label, xfi_dma_kind_name(hw.dma_kind));
    Log("     raw=$%08lx size=%lu cpu=$%08lx pci=$%08lx rw-test: %s (%lu bad)\n",
        (ULONG)hw.dma_raw, hw.dma_rawsize, (ULONG)hw.dma_cpu, hw.dma_pci,
        bad ? "FAIL" : "OK", bad);
    xfi_dma_free(&hw);
}

static BOOL stage3(ULONG dmaflags)
{
    const char *err;
    ULONG pg, phys;
    BOOL contig = TRUE;

    stage_begin(3);
    if (dmaflags != XFI_DMAF_ONLY_PROMETHEUS)
        dma_try(XFI_DMAF_ONLY_OPENPCI, "openpci");
    if (dmaflags != XFI_DMAF_ONLY_OPENPCI && hw.libver < 3)
        dma_try(XFI_DMAF_ONLY_PROMETHEUS, "prometheus.library");
    err = xfi_dma_alloc(&hw, NPAGES * XFI_PAGE, dmaflags);
    if (err)
    {
        Log("  ERROR: %s\n", err);
        fails++;
        stage_end(3, "FAIL");
        return FALSE;
    }
    Log("  using %s: cpu=$%08lx pci=$%08lx (%lu pages)\n",
        xfi_dma_kind_name(hw.dma_kind), (ULONG)hw.dma_cpu, hw.dma_pci, (ULONG)NPAGES);
    /* every page must translate to the bus address we will put in a PTE */
    for (pg = 0; pg < NPAGES; pg++)
    {
        phys = xfi_dma_phys(&hw, page_cpu(pg));
        Log("     page %lu cpu=$%08lx -> pci $%08lx\n", pg, (ULONG)page_cpu(pg), phys);
        if (phys != page_phys(pg) || phys < hw.dma_pci)
            contig = FALSE;
    }
    result("DMA block is bus-contiguous", contig);
    if (!contig)
    {
        stage_end(3, "FAIL");
        return FALSE;
    }
    pt_reset();
    if (hw.dma_kind == XFI_DMA_PROMETHEUS ||
        (hw.dma_kind == XFI_DMA_OPENPCI2 && prometheus_seen))
        f_write_gate = "enabled (Prometheus DMA path, proven with CA0106)";
    else
        f_write_gate = "enabled (DMA path not proven before on this bridge)";
    Log("  card memory writes: %s\n", f_write_gate);
    stage_end(3, "OK");
    return TRUE;
}

static BOOL stage4(void)
{
    const char *err;
    ULONG tries = 0, polls = 0, wc0, wc1, us, ptp;
    unsigned long long t0, t1;
    BOOL ok = TRUE;

    stage_begin(4);
    if (!risky("PLL init"))
        return FALSE;
    err = xfi_pll_init(&hw, &tries);
    Log("  PLL: %lu write(s), PLLCTL=%08lx\n", tries, xfi_rd(&hw, PLLCTL));
    result(err ? err : "PLL set to the 48 kHz value", err == NULL);
    if (err)
        ok = FALSE;

    if (!risky("auto-init (GCTL.EAI)"))
        return FALSE;
    err = xfi_auto_init(&hw, &polls);
    Log("  auto-init: %lu polls, GCTL=%08lx\n", polls, xfi_rd(&hw, GCTL));
    result(err ? err : "auto-init done (GCTL.AID)", err == NULL);
    if (err)
    {
        stage_end(4, "FAIL");
        return FALSE;
    }

    xfi_ring_enable(&hw);
    xfi_gpio_init(&hw);
    xfi_output_mute(&hw, TRUE);
    Log("  ring enabled: GCTL=%08lx GPIOCTL=%08lx GPIO=%08lx\n",
        xfi_rd(&hw, GCTL), xfi_rd(&hw, GPIOCTL), xfi_rd(&hw, GPIO));

    /* no SRC may run when the card gets a page table */
    xfi_src_disable_all(&hw);
    if (!risky("transport (page table) init, bus master still off"))
        return FALSE;
    xfi_trn_init(&hw, page_phys(PG_PT));
    ptp = xfi_rd(&hw, PTPALX);
    Log("  transport: PTPALX=%08lx PTPAHX=%08lx TRNCTL=%08lx TRNIS=%08lx\n",
        ptp, xfi_rd(&hw, PTPAHX), xfi_rd(&hw, TRNCTL), xfi_rd(&hw, TRNIS));
    result("PTPALX reads back the page table address", ptp == page_phys(PG_PT));
    if (ptp != page_phys(PG_PT))
    {
        xfi_wr(&hw, TRNCTL, 0);
        dma_broken = TRUE;
        Log("  transport disabled again; no DMA tests will run\n");
        ok = FALSE;
    }

    xfi_daio_init(&hw);
    Log("  DAIO: I2SCTL=%08lx SPOCTL=%08lx SPICTL=%08lx\n",
        xfi_rd(&hw, I2SCTL), xfi_rd(&hw, SPOCTL), xfi_rd(&hw, SPICTL));

    /* wall clock rate */
    wc0 = xfi_rd(&hw, WC);
    t0 = now_ticks();
    delay_ms(100);
    wc1 = xfi_rd(&hw, WC);
    t1 = now_ticks();
    us = ticks_to_us(t1 - t0);
    f_wc_rate = us ? (ULONG)((unsigned long long)(wc1 - wc0) * 1000000ULL / us) : 0;
    Log("  WC %08lx -> %08lx in %lu us = %lu ticks/s = %lu Hz x 4096\n",
        wc0, wc1, us, f_wc_rate, f_wc_rate >> 12);
    result("wall clock running", wc0 != wc1);
    stage_end(4, ok ? "OK" : "PARTIAL");
    return TRUE;
}

static void stage5(void)
{
    unsigned long long t0, t1;
    ULONG us, n;
    BOOL ok_fi = FALSE, ok_it = FALSE;

    stage_begin(5);
    hw.irq_limit = 3000;

    /* 5a GIP write semantics, GIE=0 and no server: nothing can fire.
     * xfprobe 0.1 saw GIP 0 -> 0x600 after writing ~0 (FI and PLL set). */
    xfi_set_gie(&hw, 0);
    {
        ULONG g0, g1, g2, g3, g4;

        g0 = xfi_rd(&hw, GIP);
        xfi_wr(&hw, GIP, 0);
        g1 = xfi_rd(&hw, GIP);
        xfi_wr(&hw, GIP, FI_INT);
        g2 = xfi_rd(&hw, GIP);
        xfi_wr(&hw, GIP, FI_INT);
        g3 = xfi_rd(&hw, GIP);
        xfi_wr(&hw, GIP, 0);
        g4 = xfi_rd(&hw, GIP);
        Log("  5a GIP semantics (GIE=0): start %08lx, wr 0 -> %08lx, wr FI -> "
            "%08lx, wr FI -> %08lx, wr 0 -> %08lx\n", g0, g1, g2, g3, g4);
        fi_sets = (g2 & FI_INT) != 0;
        fi_toggle = (g2 & FI_INT) && !(g3 & FI_INT);
        Log("     FI: write 1 %s, second write 1 %s, write 0 %s; PLL bit "
            "%s by writing 0\n",
            fi_sets ? "sets it" : "does not set it",
            !fi_sets ? "-" : fi_toggle ? "clears it (toggle)" : "keeps it",
            !(g3 & FI_INT) ? "-" : !(g4 & FI_INT) ? "clears it" :
            "has no effect",
            !(g0 & PLL_INT) ? "(was clear)" :
            (g1 & PLL_INT) ? "NOT cleared" : "cleared");
        xfi_gip_clear(&hw);
        Log("     after xfi_gip_clear: GIP=%08lx\n", xfi_rd(&hw, GIP));
    }
    log_checkpoint();

    if (!risky("install PCI interrupt server (GIE=0)"))
        return;
    if (!xfi_irq_add(&hw, probe_irq, NULL, "xfprobe"))
    {
        result("pci_add_intserver", FALSE);
        stage_end(5, "FAIL");
        return;
    }
    result("pci_add_intserver", TRUE);

    /* 5b forced interrupt: only when FI can be set and is clear now */
    irq_fi = irq_it = irq_bits = 0;
    hw.irq_count = hw.irq_foreign = 0;
    hw.irq_storm = 0;
    fi_stale = (xfi_rd(&hw, GIP) & FI_INT) != 0;
    if (!fi_sets && !fi_stale)
    {
        Log("  5b forced interrupt not tested (FI cannot be set)\n");
        fi_tested = FALSE;
        goto timer;
    }
    /* If FI stays latched, enabling it alone must deliver exactly one
     * interrupt (the handler masks GIE.FI): that still proves the path. */
    if (!risky(fi_stale ? "interrupt from latched FI (GIE=FI only)" :
                          "forced interrupt (GIE=FI, GIP=FI)"))
        goto out;
    fi_tested = TRUE;
    Disable();          /* enable and trigger together */
    hw.gie = FI_INT;
    xfi_wr_nl(&hw, GIE, FI_INT);
    if (!fi_stale)
        xfi_wr_nl(&hw, GIP, FI_INT);
    Enable();
    delay_ms(50);
    xfi_set_gie(&hw, 0);
    f_fi = (int)irq_fi;
    Log("  5b %s: FI=%lu ours=%lu foreign=%lu bits=%08lx storm=%u GIP=%08lx\n",
        fi_stale ? "latched FI" : "forced", irq_fi, hw.irq_count,
        hw.irq_foreign, irq_bits, hw.irq_storm, xfi_rd(&hw, GIP));
    ok_fi = irq_fi == 1 && !hw.irq_storm;
    result("exactly one forced interrupt delivered", ok_fi);
    log_checkpoint();

timer:
    /* 5c interval timer, re-armed in the handler */
    xfi_gip_clear(&hw);
    irq_fi = irq_it = irq_bits = 0;
    hw.irq_count = hw.irq_foreign = 0;
    hw.irq_storm = 0;
    irq_ticks = 480;
    if (!risky("interval timer, 480 ticks, re-armed in the handler, 1 s"))
        goto out;
    xfi_set_gie(&hw, IT_INT);
    xfi_timer_set(&hw, irq_ticks);
    t0 = now_ticks();
    delay_ms(1000);
    xfi_set_gie(&hw, 0);
    xfi_timer_set(&hw, 0);
    t1 = now_ticks();
    us = ticks_to_us(t1 - t0);
    n = irq_it;
    f_timer_rate = us ? (ULONG)((unsigned long long)n * irq_ticks * 1000000ULL / us) : 0;
    Log("  5c timer: %lu irqs in %lu us -> %lu ticks/s; ours=%lu foreign=%lu "
        "bits=%08lx storm=%u\n", n, us, f_timer_rate, hw.irq_count,
        hw.irq_foreign, irq_bits, hw.irq_storm);
    ok_it = n >= 20 && !hw.irq_storm;
    result("interval timer interrupts (expect ~100/s at 48000 ticks/s)", ok_it);

out:
    xfi_irq_rem(&hw);
    Log("  server removed, GIP=%08lx\n", xfi_rd(&hw, GIP));
    if (aborted || log_lost)
        stage_end(5, "ABORTED");
    else
        stage_end(5, ok_it && (ok_fi || !fi_tested) ? "OK" :
                     (ok_fi || ok_it) ? "PARTIAL" : "FAIL");
}

static void stage6(void)
{
    const char *err;
    int step;
    BOOL ok;

    stage_begin(6);
    hw.i2c_timeouts = hw.i2c_max_poll = 0;
    step = xfi_i2c_unlock(&hw);
    Log("  I2C unlock: %s (0xcc=%08lx), status 0xec=%08lx\n",
        step == 0 ? "was unlocked" : step == 1 ? "8c/0e sequence" :
        step == 2 ? "ee/aa sequence" : "FAILED",
        xfi_pci_rd(&hw, XPCI_I2C_LOCK), xfi_pci_rd(&hw, XPCI_I2C_STATUS));
    xfi_i2c_lock(&hw);
    result("I2C unlock", step >= 0);
    ok = step >= 0;

    if (hw.model == XFI_MODEL_SB055X)
        Log("  SB055x: GPIO-only codecs, DAC init skipped (outputs stay muted)\n");
    else
    {
        if (!risky("DAC reset and init over I2C (outputs muted)"))
        {
            stage_end(6, "ABORTED");
            return;
        }
        err = xfi_dac_init(&hw, FALSE);
        f_dac_ok = err == NULL;
        Log("  DAC: %s; I2C max ready poll %lu, timeouts %lu, GPIO=%08lx\n",
            err ? err : "init sequence sent", hw.i2c_max_poll, hw.i2c_timeouts,
            xfi_rd(&hw, GPIO));
        result("DAC init (no ack visible; unlock + ready only)", f_dac_ok);
        ok = ok && f_dac_ok;
    }
    err = xfi_adc_init_linein(&hw);
    Log("  ADC: %s; I2C max ready poll %lu, timeouts %lu, GPIO=%08lx ID0=%08lx\n",
        err ? err : "line-in init sent", hw.i2c_max_poll, hw.i2c_timeouts,
        xfi_rd(&hw, GPIO), xfi_rd(&hw, ID0));
    result("ADC init", err == NULL);
    ok = ok && err == NULL;

    xfi_modify(&hw, SRCMCTL, 0, 1);     /* input from the audio ring */
    Log("  SRCMCTL=%08lx\n", xfi_rd(&hw, SRCMCTL));
    stage_end(6, ok ? "OK" : "PARTIAL");
}

static BOOL stage7(void)
{
    struct CaStats st;
    ULONG a, b, ptp, pth, trn, ptbad;
    BOOL ok_play, ok7;
    volatile ULONG *pt = (volatile ULONG *)page_cpu(PG_PT);

    stage_begin(7);
    if (dma_broken)
    {
        Log("  skipped: transport is not usable\n");
        stage_end(7, "SKIPPED");
        return FALSE;
    }

    /* The whole page table is final before the card may master the bus:
     * no entry is changed while DMA can run. */
    xfi_src_disable_all(&hw);
    pt_reset();
    pte_set(VA_PLAY, PG_PLAY);          /* 2,3: play page */
    pte_set(VA_PLAY + 1, PG_PLAY);
    pte_set(VA_ORDER, PG_RECA);         /* 4: page A, 5: page B (order test) */
    pte_set(VA_ORDER + 1, PG_RECB);
    pte_set(VA_REC, PG_RECA);           /* 6,7: page A (loopback) */
    pte_set(VA_REC + 1, PG_RECA);
    fill_play_s16(PLAY_AMP, PLAY_AMP);
    page_fill(PG_RECA, REC_PAT);
    page_fill(PG_RECB, REC_PAT);
    cache_push(0, NPAGES);
    Log("  PTE[0..7] as stored: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
        pt[0], pt[1], pt[2], pt[3], pt[4], pt[5], pt[6], pt[7]);

    ptbad = page_count_diff(PG_PT, pte_shadow);
    ptp = xfi_rd(&hw, PTPALX);
    pth = xfi_rd(&hw, PTPAHX);
    trn = xfi_rd(&hw, TRNCTL);
    Log("  before bus master: table mismatches %lu, PTPALX=%08lx PTPAHX=%08lx "
        "TRNCTL=%08lx\n", ptbad, ptp, pth, trn);
    if ((trn & 0xff) != TRNCTL_32BIT_4K)
        Log("  note: TRNCTL does not read back %02lx (may be write-only)\n",
            TRNCTL_32BIT_4K);
    if (ptbad || ptp != page_phys(PG_PT) || pth != 0)
    {
        result("page table and transport registers verified", FALSE);
        xfi_wr(&hw, TRNCTL, 0);
        dma_broken = TRUE;
        stage_end(7, "FAIL");
        return FALSE;
    }
    pci_status_clear();

    if (!risky("enable PCI bus mastering"))
        goto abort;
    if (!xfi_bus_master(&hw, TRUE))
    {
        result("PCI bus master bit set", FALSE);
        stage_end(7, "FAIL");
        return FALSE;
    }
    Log("  PCI_COMMAND=$%04x\n", pci_read_config_word(PCI_COMMAND, hw.dev));

    /* 7a: playback fetch only */
    play_prepare();
    if (!risky("7a: start playback SRC (card reads page table + play page)"))
        goto abort;
    play_start(SRC_SF_S16);
    delay_ms(20);
    dump_src(SRC_PLAY);
    dump_src(SRC_PLAY2);
    measure_ca(SRC_PLAY, play_sa, 500, 10000, 192000, &st);
    f_play_rate = st.rate;
    log_ca("7a play CA", &st, play_sa);
    dump_src(SRC_PLAY);
    dump_src(SRC_PLAY2);
    Log("     SRCENB0=%08lx GIP=%08lx TRNIS=%08lx\n", xfi_rd(&hw, SRCENB),
        xfi_rd(&hw, GIP), xfi_rd(&hw, TRNIS));
    ok_play = f_play_ok = ca_ok(&st, 192000);
    result("play SRC loops over its page at 48 kHz S16 stereo", ok_play);
    if (!guards_ok("after 7a", PG_RECA) || !guards_ok("after 7a (B)", PG_RECB))
    {
        stage_end(7, "FAIL");
        return FALSE;
    }
    if (!ok_play)
    {
        play_stop();
        Log("  7b skipped: a write test is not safe without a working fetch\n");
        stage_end(7, "FAIL");
        return FALSE;
    }
    if (!writes_allowed)
    {
        Log("  7b skipped: memory write tests are disabled\n");
        stage_end(7, "READ-ONLY OK");
        return FALSE;
    }

    /* 7b: capture write and PTE pair order.  Try the capture wirings in
     * turn (Linux first) until one writes; play SRC keeps running. */
    {
        static const struct { int mode; BOOL mix; } tries[] = {
            { REC_LINUX, TRUE }, { REC_OSS, FALSE },
            { REC_OSS, TRUE }, { REC_LINUX, FALSE }
        };
        ULONG t;

        xfi_amixer_set(&hw, SLOT_AMIXER(0), SLOT_SRC(SRC_PLAY), AMIXER_UNITY);
        xfi_amixer_set(&hw, SLOT_AMIXER(1), SLOT_SRC(SRC_PLAY2), AMIXER_UNITY);
        a = b = 0;
        for (t = 0; t < sizeof(tries) / sizeof(tries[0]); t++)
        {
            rec_mode = tries[t].mode;
            Log("  7b try %lu: %s capture, input %s\n", t + 1,
                rec_mode == REC_OSS ? "OSS two-SRC" : "Linux one-SRC",
                tries[t].mix ? "via AMIXER" : "direct from play SRC");
            if (tries[t].mix)
                rec_map(SLOT_AMIXER(0), SLOT_AMIXER(1));
            else
                rec_map(SLOT_SRC(SRC_PLAY), SLOT_SRC(SRC_PLAY2));
            if (!risky("7b: start capture SRC (card writes memory)"))
                goto abort;
            if (!rec_start(VA_ORDER))
                continue;           /* sync enable busy: try the next one */
            delay_ms(20);
            rec_dump_running();
            measure_ca(SRC_REC, rec_sa, 300, 10000, 192000, &st);
            rec_dump_running();
            rec_stop();
            delay_ms(5);
            log_ca("7b rec CA", &st, rec_sa);
            a = page_count_not(PG_RECA, REC_PAT);
            b = page_count_not(PG_RECB, REC_PAT);
            Log("     changed longs: page A (PTE %u) %lu, page B (PTE %u) %lu\n",
                VA_ORDER, a, VA_ORDER + 1, b);
            if (!guards_ok("after 7b", -1))
                break;
            if (a || b)
            {
                f_rec_rate = st.rate;
                f_rec_mode = tries[t].mode;
                f_rec_how = tries[t].mix ? "via AMIXER" : "direct";
                break;
            }
        }
        rec_unmap();
        if (f_rec_mode >= 0)
            rec_mode = f_rec_mode;
    }
    if (a && !b)
        f_pte_order = "normal (entry N used for page N)";
    else if (b && !a)
        f_pte_order = "PAIR-SWAPPED (entry N^1 used)";
    else if (a && b)
        f_pte_order = "both pages written (unexpected)";
    else
        f_pte_order = "card did not write (no capture data)";
    Log("  PTE order: %s\n", f_pte_order);
    ok7 = (a != 0) != (b != 0) && !dma_broken;
    result("capture wrote into exactly one of the two pages", ok7);
    if (a && b && !dma_broken)
        dma_halt("capture wrote into both pages");
    stage_end(7, ok7 ? "OK" : "FAIL");
    return ok7 && !dma_broken;

abort:
    play_stop();
    stage_end(7, "ABORTED");
    return FALSE;
}

static BOOL loop_run(const char *label, ULONG kl, ULONG kr, BOOL s16ref)
{
    struct CaStats st;
    BOOL ok;

    if (dma_broken || check_abort())
        return FALSE;
    page_fill(PG_RECA, REC_PAT);
    cache_push(PG_RECA, 1);
    if (!risky(label))
        return FALSE;
    if (!rec_start(VA_REC))
    {
        result(label, FALSE);
        return FALSE;
    }
    measure_ca(SRC_REC, rec_sa, 200, 10000, 192000, &st);
    rec_stop();
    delay_ms(5);
    log_ca(label, &st, rec_sa);
    ok = analyze(PG_RECA, kl, kr, s16ref, label);
    if (!guards_ok(label, PG_RECB))
        ok = FALSE;
    result(label, ok);
    log_checkpoint();
    return ok;
}

static void stage8(void)
{
    struct CaStats st;
    BOOL any, ok32;

    stage_begin(8);
    /* page B stays mapped by PTE 5 but nothing may write it any more */
    page_fill(PG_RECB, REC_PAT);
    cache_push(PG_RECB, 1);

    /* 8a direct: play SRC slots -> capture SRC */
    rec_map(SLOT_SRC(SRC_PLAY), SLOT_SRC(SRC_PLAY2));
    f_loop_s16 = loop_run("8a direct SRC->SRC, S16", K16_L, K16_R, TRUE);

    /* 8b through two amixers (unity gain), Linux style */
    xfi_amixer_set(&hw, SLOT_AMIXER(0), SLOT_SRC(SRC_PLAY), AMIXER_UNITY);
    xfi_amixer_set(&hw, SLOT_AMIXER(1), SLOT_SRC(SRC_PLAY2), AMIXER_UNITY);
    rec_map(SLOT_AMIXER(0), SLOT_AMIXER(1));
    f_loop_mix = loop_run("8b SRC->AMIXER->SRC, S16", K16_L, K16_R, TRUE);

    /* 8c OSS variant: mixer op written at the SRC slots */
    if (!f_loop_s16 && !f_loop_mix && !dma_broken)
    {
        xfi_amixer_set(&hw, SLOT_SRC(SRC_PLAY), SLOT_SRC(SRC_PLAY), AMIXER_UNITY);
        xfi_amixer_set(&hw, SLOT_SRC(SRC_PLAY2), SLOT_SRC(SRC_PLAY2), AMIXER_UNITY);
        rec_map(SLOT_SRC(SRC_PLAY), SLOT_SRC(SRC_PLAY2));
        f_loop_ossamop = loop_run("8c direct with OSS-style AMOP at SRC slots",
                                  K16_L, K16_R, TRUE);
    }

    any = f_loop_s16 || f_loop_mix || f_loop_ossamop;
    if (f_loop_mix)
        f_route = "SRC -> AMIXER";
    else if (any)
        f_route = "SRC slot direct";

    /* 8d S32 playback (HiFi), different tone signature.  Playback is left
     * stopped afterwards; stage 9 restarts it if it runs. */
    if (any && !dma_broken && !check_abort())
    {
        if (f_loop_mix)
            rec_map(SLOT_AMIXER(0), SLOT_AMIXER(1));
        else
            rec_map(SLOT_SRC(SRC_PLAY), SLOT_SRC(SRC_PLAY2));
        play_stop();
        delay_ms(5);
        fill_play_s32();
        if (risky("8d: restart playback as S32"))
        {
            play_start(SRC_SF_S32);
            delay_ms(20);
            measure_ca(SRC_PLAY, play_sa, 300, 5000, 384000, &st);
            f_play32_rate = st.rate;
            log_ca("8d play CA (S32)", &st, play_sa);
            ok32 = ca_ok(&st, 384000);
            result("S32 play SRC runs at 384000 bytes/s", ok32);
            f_loop_s32 = loop_run("8d S32 playback -> S16 capture",
                                  2 * K32_L, 2 * K32_R, FALSE) && ok32;
        }
    }
    play_stop();
    rec_unmap();
    if (aborted || log_lost)
        stage_end(8, "ABORTED");
    else
        stage_end(8, (f_loop_s16 || f_loop_mix) ? (f_loop_s32 ? "OK" : "PARTIAL") :
                     any ? "PARTIAL" : "FAIL");
}

static void stage9(void)
{
    ULONG sl, sr;

    stage_begin(9);
    /* Linux feeds the DAO from mixer outputs: use the amixers unless only
     * the direct SRC route was proven by the loopback */
    if (f_loop_mix || !(f_loop_s16 || f_loop_ossamop))
    {
        xfi_amixer_set(&hw, SLOT_AMIXER(0), SLOT_SRC(SRC_PLAY), AMIXER_UNITY);
        xfi_amixer_set(&hw, SLOT_AMIXER(1), SLOT_SRC(SRC_PLAY2), AMIXER_UNITY);
        sl = SLOT_AMIXER(0);
        sr = SLOT_AMIXER(1);
    }
    else
    {
        sl = SLOT_SRC(SRC_PLAY);
        sr = SLOT_SRC(SRC_PLAY2);
    }
    Log("  routing line out 1 from slots $%03lx/$%03lx\n", sl, sr);
    xfi_daoimap_clear(&hw);
    xfi_daoimap_write(&hw, DAO_LINEO1_R, sr, DAO_LINEO1_L);
    xfi_daoimap_write(&hw, DAO_LINEO1_L, sl, DAO_LINEO1_R);
    fill_play_s16(PLAY_AMP / 2, 0);
    if (!risky("restart S16 playback and unmute: ~1 kHz tone LEFT for 2 s"))
        goto out;
    play_start(SRC_SF_S16);
    Log("  >>> listen now: ~1 kHz tone on the LEFT channel\n");
    if (!log_checkpoint() || check_abort())
        goto out;
    xfi_output_mute(&hw, FALSE);
    delay_ms(2000);
    if (!check_abort())
    {
        fill_play_s16(0, PLAY_AMP / 2);
        Log("  >>> listen now: ~2 kHz tone on the RIGHT channel\n");
        log_checkpoint();
        delay_ms(2000);
    }
out:
    xfi_output_mute(&hw, TRUE);
    play_stop();
    xfi_daoimap_clear(&hw);
    Log("  GPIO=%08lx I2SCTL=%08lx\n", xfi_rd(&hw, GPIO), xfi_rd(&hw, I2SCTL));
    Log("  please report: heard LEFT tone? heard higher RIGHT tone? clicks/noise?\n");
    stage_end(9, (aborted || log_lost) ? "ABORTED" : "DONE (result is what you heard)");
}

/* ---------------------------------------------------------------------- */

static void summary(void)
{
    int i;

    Log("\n=== SUMMARY ===\n");
    for (i = 0; i < NSTAGES; i++)
        Log("  [%d] %-26s %s\n", i, stage_name[i],
            stage_res[i] ? stage_res[i] : "not run");
    Log("  model           : %s (subsystem $%08lx)\n", xfi_model_name(hw.model), hw.subsys);
    Log("  openpci         : %u.%u\n", hw.libver, hw.librev);
    Log("  wall clock      : %lu ticks/s (%lu Hz x 4096)\n", f_wc_rate,
        f_wc_rate >> 12);
    Log("  interrupts      : FI %s %d (FI write-1 %s%s), timer %lu ticks/s\n",
        !fi_tested ? "not tested" : fi_stale ? "latched, delivered" :
        "forced, delivered", f_fi, fi_sets ? "sets" : "no effect",
        fi_toggle ? ", toggles" : "", f_timer_rate);
    Log("  play / rec rate : %lu / %lu bytes/s (expect 192000), S32 play %lu "
        "(expect 384000)\n", f_play_rate, f_rec_rate, f_play32_rate);
    Log("  card writes     : %s\n", f_write_gate);
    Log("  capture wiring  : %s %s\n", f_rec_mode < 0 ? "none wrote" :
        f_rec_mode == REC_OSS ? "OSS two-SRC" : "Linux one-SRC", f_rec_how);
    Log("  PTE order       : %s\n", f_pte_order);
    Log("  DAC init        : %s\n", f_dac_ok ? "sent" : "no");
    Log("  loopback        : S16 direct %s, via amixer %s, S32 %s%s\n",
        f_loop_s16 ? "OK" : "no", f_loop_mix ? "OK" : "no",
        f_loop_s32 ? "OK" : "no", f_loop_ossamop ? ", OSS-AMOP variant OK" : "");
    Log("  output route    : %s\n", f_route);
    Log("  DMA             : %s%s\n", dma_broken ? "HALTED by a guard" : "clean",
        hw.dma_leaked ? ", bus master stuck on: DMA memory deliberately leaked" : "");
    Log("  %s (%d failed check%s)%s%s\n", fails ? "PROBLEMS FOUND" : "ALL CHECKS PASSED",
        fails, fails == 1 ? "" : "s", aborted ? ", ABORTED by user" : "",
        log_lost ? ", LOG FILE LOST" : "");
    Log("  log file: %s - please send it back\n", logname);
}

int main(void)
{
    LONG args[6] = { 0, 0, 0, 0, 0, 0 };
    struct RDArgs *rda;
    ULONG level = 9, dmaflags = 0;
    BOOL noirq, tone_on, force;
    int rc = RETURN_OK;

    rda = ReadArgs("LEVEL/N,LOG/K,DMA/K,NOIRQ/S,TONE/S,FORCE/S", args, NULL);
    if (!rda)
    {
        PrintFault(IoErr(), "xfprobe");
        return RETURN_FAIL;
    }
    if (args[0])
        level = *(LONG *)args[0];
    if (args[1])
    {
        strncpy(logname, (char *)args[1], sizeof(logname) - 1);
        logname[sizeof(logname) - 1] = 0;
    }
    if (args[2])
    {
        if (!strcasecmp((char *)args[2], "OPENPCI"))
            dmaflags = XFI_DMAF_ONLY_OPENPCI;
        else if (!strcasecmp((char *)args[2], "PROMETHEUS"))
            dmaflags = XFI_DMAF_ONLY_PROMETHEUS;
    }
    noirq = args[3] != 0;
    tone_on = args[4] != 0;
    force = args[5] != 0;

    if (!timer_init())
    {
        Printf("xfprobe: cannot open timer.device\n");
        timer_exit();
        FreeArgs(rda);
        return RETURN_FAIL;
    }
    if (!log_open())
    {
        Printf("xfprobe: cannot create the log file %s\n"
               "Copy xfprobe to a hard disk drawer, or give LOG=<file on disk>.\n",
               (LONG)logname);
        timer_exit();
        FreeArgs(rda);
        return RETURN_FAIL;
    }
    hw.delay_ms = delay_ms;
    hw.model = XFI_MODEL_UNKNOWN;

    Log("xfprobe %s - Sound Blaster X-Fi (EMU20K1) probe for openpci\n", VERSION_STR);
    Log("args: LEVEL=%lu DMA=%s NOIRQ=%u TONE=%u FORCE=%u\n", level,
        args[2] ? (char *)args[2] : "AUTO", noirq, tone_on, force);
    if (!log_checkpoint())
        goto out;

    stage0();
    if (level < 1 || check_abort() || !stage1(force))
        goto out;
    if (level < 2 || check_abort() || !stage2())
        goto out;
    if (level < 3 || check_abort() || !stage3(dmaflags))
        goto out;
    if (level < 4 || check_abort() || !stage4())
        goto out;
    if (level >= 5 && !check_abort())
    {
        if (noirq)
            Log("\n=== [5] interrupts === skipped (NOIRQ)\n");
        else
            stage5();
    }
    if (level < 6 || check_abort())
        goto out;
    stage6();
    if (level < 7 || check_abort())
        goto out;
    if (stage7() && level >= 8 && !check_abort())
        stage8();
    if (level < 9 || check_abort() || aborted || log_lost)
        goto out;
    /* the tone needs only a working playback fetch (7a), not capture */
    if (tone_on && !f_dac_ok)
        Log("\n=== [9] test tone === skipped: DAC init did not succeed\n");
    else if (tone_on && !dma_broken && f_play_ok)
        stage9();
    else if (tone_on)
        Log("\n=== [9] test tone === skipped: playback fetch did not work\n");

out:
    check_abort();
    if (hw.owned && chip_touched)
    {
        Log("\n  cleanup: stopping SRCs, timer, transport\n");
        xfi_quiesce(&hw);           /* SRCs off, TRNCTL = 0 */
        rec_unmap();
        delay_ms(20);
        /* the table pointer and memory are released only once the card
         * provably cannot master the bus any more */
        if (xfi_bus_master(&hw, FALSE))
        {
            xfi_wr(&hw, PTPALX, 0);
            xfi_modify(&hw, PLLCTL, 0xf000UL, 0);  /* Linux hw_card_stop */
        }
        else
            Log("  !! bus master bit cannot be cleared: page table and DMA "
                "memory are left in place (leaked)\n");
    }
    xfi_close(&hw);         /* irq server, bus master off, DMA memory, card */
    summary();
    if (fails || aborted || log_lost)
        rc = RETURN_WARN;
    if (logfh)
        Close(logfh);
    if (logport)
        DoPkt(logport, ACTION_FLUSH, 0, 0, 0, 0, 0);
    timer_exit();
    FreeArgs(rda);
    return rc;
}
