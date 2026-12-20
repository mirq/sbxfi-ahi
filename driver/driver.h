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
 * DMA block: page table, scratch page (target of every unused PTE) and one
 * play page.  The play page is mapped by the PTE pair VA_PLAY/VA_PLAY+1,
 * exactly the layout xfprobe 0.2 verified on an SB0460 (stage 7a).  It
 * holds two halves of PLAY_HALF frames of S16 LE stereo.
 */
#define PG_PT           0
#define PG_SCRATCH      1
#define PG_PLAY         2
#define DMA_PAGES       3
#define VA_PLAY         2               /* device virtual page of the buffer */
#define PLAY_HALF       512             /* frames per half (4 bytes each) */

#define SRC_PLAY        0               /* interleave master (left) */
#define SRC_PLAY2       1               /* interleave slave (right) */

/* interval timer period in 48 kHz ticks between CA polls (~2.7 ms) */
#define POLL_TICKS      128

struct XFDrv
{
    struct XfiHw            hw;         /* must be first */
    struct AHIAudioCtrlDrv *ac;
    struct Interrupt        play_int;
    struct timerequest     *treq;
    struct MsgPort         *tport;
    UBYTE                   timer_open;
    volatile UBYTE          playing;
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
    APTR                    mixtmp;     /* mixer output, ahiac_BuffSize */
    ULONG                  *stage;      /* S16 LE stereo FIFO in fast RAM */
    ULONG                   stage_cap;  /* frames */
    ULONG                   mix_cap;    /* frames that fit in mixtmp */
    ULONG                   stage_frames;

    LONG                    outvol;     /* AHI Fixed */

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
