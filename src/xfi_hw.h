/*
 * EMU20K1 (Sound Blaster X-Fi) hardware layer for AmigaOS 68k + openpci.
 *
 * Shared by xfprobe and the future AHI driver.  Chip programming follows
 * the Linux ALSA driver sound/pci/ctxfi (GPL-2.0); see xfi_regs.h.
 *
 * Endianness: the chip and its DMA data are little endian, the 68k is big
 * endian.  Register values are swapped in xfi_inl/xfi_outl; anything the
 * card reads from or writes to memory (page table, samples) must be
 * swapped by the caller.
 */
#ifndef XFI_HW_H
#define XFI_HW_H

#include <exec/types.h>
#include <exec/interrupts.h>

struct pci_dev;

/* DMA allocation strategies */
#define XFI_DMA_NONE        0
#define XFI_DMA_OPENPCI3    1   /* AllocateDMAMemoryForBoard (openpci v3+) */
#define XFI_DMA_OPENPCI2    2   /* pci_allocdma_mem(MEM_PCI) */
#define XFI_DMA_PROMETHEUS  3   /* prometheus.library Prm_AllocDMABuffer */

#define XFI_DMAF_ONLY_OPENPCI       1
#define XFI_DMAF_ONLY_PROMETHEUS    2

#define XFI_PAGE            4096UL

/* Board families as in Linux ctatc.c */
#define XFI_MODEL_SB046X    0   /* SB0460 & co: I2C DAC + ADC */
#define XFI_MODEL_SB055X    1   /* GPIO only */
#define XFI_MODEL_SB073X    2
#define XFI_MODEL_UAA       3   /* needs a UAA->X-Fi switch, unsupported */
#define XFI_MODEL_UNKNOWN   4

struct XfiHw;
/* Called from the interrupt server with the GIP bits that were pending.
 * The core acknowledges them after the call. */
typedef void (*XfiIrqFunc)(struct XfiHw *hw, ULONG gip);
typedef void (*XfiDelayFunc)(ULONG ms);

struct XfiHw
{
    struct pci_dev     *dev;
    volatile UBYTE     *io;             /* CPU address of the I/O BAR */
    ULONG               subsys;         /* config 0x2c: ssid << 16 | ssvid */
    UWORD               libver, librev; /* openpci.library */
    UBYTE               model;          /* XFI_MODEL_xxx */
    UBYTE               owned;          /* pci_obtain_card() succeeded */
    UBYTE               dma_kind;
    UBYTE               irq_added;
    UWORD               pci_cmd_orig;   /* PCI_COMMAND before xfi_open */
    UBYTE               dma_leaked;     /* bus master could not be stopped */
    UBYTE               pad1;

    /* DMA block */
    APTR                dma_raw;
    ULONG               dma_rawsize;
    UBYTE              *dma_cpu;        /* 4 KB aligned CPU address */
    ULONG               dma_pci;        /* PCI bus address of dma_cpu */
    ULONG               dma_size;

    /* interrupt */
    struct Interrupt    irq;
    XfiIrqFunc          irq_func;
    APTR                irq_data;
    ULONG               gie;            /* shadow of GIE */
    volatile ULONG      irq_count;      /* calls that were ours */
    volatile ULONG      irq_foreign;    /* calls that were not ours */
    volatile ULONG      irq_limit;      /* 0 = none; above it GIE is cleared */
    volatile UBYTE      irq_storm;      /* limit was hit */
    UBYTE               pad0[3];

    /* waits */
    XfiDelayFunc        delay_ms;       /* must be set before init calls */
    ULONG               poll_limit;     /* max iterations of any busy poll */
    ULONG               i2c_timeouts;   /* ready polls that hit poll_limit */
    ULONG               i2c_max_poll;   /* longest ready poll seen */
    ULONG               last_poll;      /* iterations of the last bounded poll */
};

/* ---- PCI / resources ---- */
extern struct Library *OpenPciBase;
extern struct Library *PrometheusBase;

/* Finds and claims the card; enables I/O decoding but NOT bus mastering. */
const char *xfi_open(struct XfiHw *hw, BOOL force);
/* Turns PCI bus mastering on/off; returns TRUE if the bit reads back. */
BOOL        xfi_bus_master(struct XfiHw *hw, BOOL on);
/* Disables bus mastering (leaks the DMA block if that fails), frees all. */
void        xfi_close(struct XfiHw *hw);
/* PCI bus address of a CPU address inside the DMA block */
ULONG       xfi_dma_phys(struct XfiHw *hw, APTR cpu);
const char *xfi_model_name(UBYTE model);
UBYTE       xfi_model_from_subsys(ULONG subsys);

const char *xfi_dma_alloc(struct XfiHw *hw, ULONG size, ULONG flags);
void        xfi_dma_free(struct XfiHw *hw);
const char *xfi_dma_kind_name(UBYTE kind);

/* Installs the PCI interrupt server with GIE = 0. */
BOOL        xfi_irq_add(struct XfiHw *hw, XfiIrqFunc func, APTR data, const char *name);
void        xfi_irq_rem(struct XfiHw *hw);
void        xfi_set_gie(struct XfiHw *hw, ULONG gie);
/* Acknowledge pending GIP bits without writing 1 to FI/PLL (those set). */
void        xfi_gip_clear(struct XfiHw *hw);
void        xfi_gip_clear_nl(struct XfiHw *hw);

/* ---- Register access ---- */
#define XFI_INLINE static inline __attribute__((always_inline))

XFI_INLINE ULONG xfi_swap32(ULONG v)
{
    __asm__("ror.w #8,%0\n\tswap %0\n\tror.w #8,%0" : "+d"(v));
    return v;
}
XFI_INLINE UWORD xfi_swap16(UWORD v)
{
    __asm__("ror.w #8,%0" : "+d"(v));
    return v;
}
XFI_INLINE ULONG xfi_inl(struct XfiHw *hw, ULONG off)
{
    return xfi_swap32(*(volatile ULONG *)(hw->io + off));
}
XFI_INLINE void xfi_outl(struct XfiHw *hw, ULONG off, ULONG val)
{
    *(volatile ULONG *)(hw->io + off) = xfi_swap32(val);
}
/* Unlocked: interrupt code, or callers inside Disable() */
XFI_INLINE ULONG xfi_rd_nl(struct XfiHw *hw, ULONG reg)
{
    xfi_outl(hw, 0x00, reg);
    return xfi_inl(hw, 0x04);
}
XFI_INLINE void xfi_wr_nl(struct XfiHw *hw, ULONG reg, ULONG val)
{
    xfi_outl(hw, 0x00, reg);
    xfi_outl(hw, 0x04, val);
}
/* Locked (Disable/Enable around the index/data pair) */
ULONG xfi_rd(struct XfiHw *hw, ULONG reg);
void  xfi_wr(struct XfiHw *hw, ULONG reg, ULONG val);
void  xfi_modify(struct XfiHw *hw, ULONG reg, ULONG clr, ULONG set);
ULONG xfi_pci_rd(struct XfiHw *hw, ULONG reg);
void  xfi_pci_wr(struct XfiHw *hw, ULONG reg, ULONG val);

/* ---- Card init steps (Linux hw_card_init order) ---- */
const char *xfi_pll_init(struct XfiHw *hw, ULONG *tries);
const char *xfi_auto_init(struct XfiHw *hw, ULONG *polls);
void        xfi_ring_enable(struct XfiHw *hw);    /* GCTL + GIE/SRCIP clear */
void        xfi_gpio_init(struct XfiHw *hw);      /* GPIOCTL per model */
void        xfi_trn_init(struct XfiHw *hw, ULONG pt_phys);
void        xfi_daio_init(struct XfiHw *hw);      /* I2SCTL/SPOCTL/SPICTL */

/* Codecs.  The I2C block is write only: no acknowledge is visible. */
int         xfi_i2c_unlock(struct XfiHw *hw);     /* step used, -1 = failed */
void        xfi_i2c_lock(struct XfiHw *hw);
BOOL        xfi_i2c_wait(struct XfiHw *hw);
BOOL        xfi_i2c_write(struct XfiHw *hw, ULONG dev, ULONG reg, ULONG data);
const char *xfi_dac_init(struct XfiHw *hw, BOOL unmute);
/* ADC inputs (Linux enum ADCSRC order; mux 0x2a = 1 << input) */
#define XFI_ADC_MIC         0
#define XFI_ADC_LINE        1
#define XFI_ADC_VIDEO       2   /* internal header ("Video"/CD in Linux) */
#define XFI_ADC_AUX         3   /* internal AUX header */
#define XFI_ADC_INPUTS      4
#define XFI_ADC_GAIN_0DB    0xcf    /* 0.5 dB steps, 0x01 -103 dB, 0xff +24 dB */
const char *xfi_adc_init(struct XfiHw *hw, UBYTE input, UBYTE gain_l, UBYTE gain_r);
const char *xfi_adc_select(struct XfiHw *hw, UBYTE input);
const char *xfi_adc_set_gain(struct XfiHw *hw, UBYTE gain_l, UBYTE gain_r);
const char *xfi_adc_init_linein(struct XfiHw *hw);
void        xfi_output_mute(struct XfiHw *hw, BOOL mute);

/* ---- SRC / mixer / mappers ---- */
struct XfiSrcCfg
{
    ULONG state, sf, rsr, rom, ilsz, cisz;
    BOOL  bm, wr, pm, vo;
    ULONG sa, la, ca;   /* device virtual addresses */
    ULONG pitch;        /* 8.24 */
};

ULONG xfi_srcctl(const struct XfiSrcCfg *c);
void  xfi_src_write(struct XfiHw *hw, ULONG idx, const struct XfiSrcCfg *c);
void  xfi_src_stop(struct XfiHw *hw, ULONG idx);  /* state OFF, BM off */
ULONG xfi_src_ca(struct XfiHw *hw, ULONG idx);
void  xfi_src_enable(struct XfiHw *hw, ULONG idx, BOOL on);
/* Linux src_enable_s + commit: SRCENBS sync arm, then SRCENB bit.
 * Returns FALSE, without enabling anything, if SRCENBSTAT stayed busy. */
BOOL  xfi_src_enable_sync(struct XfiHw *hw, ULONG idx);
/* as above for several SRCs of one bank (32 SRCs) in a single commit */
BOOL  xfi_src_enable_mask_sync(struct XfiHw *hw, ULONG bank, ULONG mask);
void  xfi_src_disable_all(struct XfiHw *hw);
void  xfi_amixer_set(struct XfiHw *hw, ULONG out_slot, ULONG in_slot, ULONG y);
void  xfi_srcimap_write(struct XfiHw *hw, ULONG addr, ULONG slot, ULONG next, ULONG user);
void  xfi_daoimap_clear(struct XfiHw *hw);
void  xfi_daoimap_write(struct XfiHw *hw, ULONG addr, ULONG slot, ULONG next);
void  xfi_timer_set(struct XfiHw *hw, ULONG ticks);   /* 0 = off */

/* Stops all SRCs the tools use, timer, GIE, transport; mutes outputs. */
void  xfi_quiesce(struct XfiHw *hw);

#endif /* XFI_HW_H */
