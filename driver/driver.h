/*
 * sbxfi.audio - AHI driver for the Creative Sound Blaster X-Fi (EMU20K1,
 * SB0460 family) on openpci.library, AmigaOS 68k.
 *
 * GPL-2.0-or-later.
 */
#ifndef SBXFI_DRIVER_H
#define SBXFI_DRIVER_H

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/interrupts.h>
#include <devices/timer.h>
#include <devices/ahi.h>
#include <libraries/ahi_sub.h>

#include "xfi_hw.h"

#define LIB_NAME        "sbxfi.audio"
#define LIB_VERSION     4
#define LIB_REVISION    0
#define LIB_VERSTR      "4.0"
#define LIB_DATE        "20.12.2026"
#define LIB_IDSTRING    "sbxfi.audio 4.0 (" LIB_DATE ") Sound Blaster X-Fi (EMU20K1) via openpci"

struct XFBase
{
    struct Library      lib;
    UWORD               pad;
    BPTR                seglist;
};

/*
 * DMA block: page table, scratch page (target of every unused PTE), two
 * play pages and two capture pages.  xfprobe 0.3 showed normal PTE order
 * (entry N -> page N) on an SB0460/Prometheus, so each VA page maps its
 * own page.  Play: two halves of PLAY_HALF frames, S16 (4 bytes, one page)
 * or S32 HiFi (8 bytes, two pages).  Capture: S16, two halves of REC_HALF
 * frames over two pages.
 */
#define PG_PT           0
#define PG_SCRATCH      1
#define PG_PLAY         2               /* and 3 */
#define PG_REC          4               /* and 5 */
#define DMA_PAGES       6
#define VA_PLAY         2               /* device virtual pages = PG_xxx */
#define VA_REC          4
#define PLAY_HALF       512             /* frames per half */
#define REC_HALF        1024            /* frames per half, S16 stereo */

#define SRC_PLAY        0               /* interleave master (left) */
#define SRC_PLAY2       1               /* interleave slave (right) */
#define SRC_REC         2               /* capture (MEMWR), xfprobe 7b */
#define SRC_IN_L        3               /* ARCRW, fed by the I2S input (DAI) */
#define SRC_IN_R        4
#define AMIX_REC_L      2               /* input SRCs -> capture SRC */
#define AMIX_REC_R      3

/* interval timer period in 48 kHz ticks between CA polls (~2.7 ms) */
#define POLL_TICKS      128

struct XFDrv
{
    struct XfiHw            hw;         /* must be first */
    struct AHIAudioCtrlDrv *ac;
    struct Interrupt        play_int;
    struct Interrupt        rec_int;
    struct timerequest     *treq;
    struct MsgPort         *tport;
    UBYTE                   timer_open;
    volatile UBYTE          playing;
    volatile UBYTE          recording;
    volatile UBYTE          rec_cur_half;
    UBYTE                   recsel;
    volatile UBYTE          cur_half;   /* half the card is fetching */
    UBYTE                   pad1;
    volatile UBYTE          storm;      /* timer storm: playback stopped */
    UBYTE                   pad0[3];
    volatile ULONG          last_wc;    /* WC at the last timer interrupt */
    volatile ULONG          fast_irqs;  /* consecutive too-early interrupts */
    volatile ULONG          crossings;  /* half changes seen by the IRQ */
    ULONG                   served;     /* crossings handled by the soft int */

    ULONG                   rate;       /* AHI mixing rate */
    ULONG                   pitch;      /* rate / 48000 in 8.24 */
    ULONG                   play_sa;    /* device VA of the buffer */

    ULONG                   buftype;    /* AHIST_xxx of the mixing buffer */
    UBYTE                   hw_s32;     /* card plays S32 (HiFi) */
    UBYTE                   pad2[3];
    ULONG                   fsize;      /* card frame: 4 (S16) or 8 (S32) */
    ULONG                   half_bytes; /* PLAY_HALF * fsize */
    APTR                    mixtmp;     /* mixer output, ahiac_BuffSize */
    ULONG                  *stage;      /* card-format FIFO in fast RAM */
    ULONG                   stage_cap;  /* frames */
    ULONG                   mix_cap;    /* frames that fit in mixtmp */
    ULONG                   stage_frames;

    LONG                    outvol;     /* AHI Fixed */
    ULONG                   input;      /* AHIC_Input */
    LONG                    gain;       /* AHIC_InputGain (Fixed) */
    UBYTE                   adc_ok;     /* ADC init succeeded */
    volatile UBYTE          i2c_busy;   /* HardwareControl I2C in progress */
    UBYTE                   pad3[2];

    /* recording */
    ULONG                   rec_sa;     /* device VA of the capture buffer */
    volatile ULONG          rec_crossings;
    ULONG                   rec_served;
    ULONG                  *recbuf[2];  /* big endian copies for AHI */
    struct AHIRecordMessage recmsg;
    ULONG                   overruns;

    /* statistics */
    volatile ULONG          ticks;
    ULONG                   underruns;
    ULONG                   overloads;
};

/* lib.c */
void *memcpy(void *d, const void *s, unsigned long n);
void *memmove(void *d, const void *s, unsigned long n);
void *memset(void *d, int c, unsigned long n);

/* audio.c */
ULONG drv_AllocAudio(struct TagItem *tags, struct AHIAudioCtrlDrv *ac);
void  drv_FreeAudio(struct AHIAudioCtrlDrv *ac);
ULONG drv_Start(ULONG flags, struct AHIAudioCtrlDrv *ac);
void  drv_Update(ULONG flags, struct AHIAudioCtrlDrv *ac);
void  drv_Stop(ULONG flags, struct AHIAudioCtrlDrv *ac);
LONG  drv_GetAttr(ULONG attr, LONG arg, LONG def, struct TagItem *tags,
                  struct AHIAudioCtrlDrv *ac);
ULONG drv_HardwareControl(ULONG attr, LONG arg, struct AHIAudioCtrlDrv *ac);
void  drv_Cleanup(void);

extern struct ExecBase *SysBase;
extern struct Library  *UtilityBase;
extern const char       LibIdString[];

#endif
