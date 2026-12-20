/*
 * EMU20K1 (Sound Blaster X-Fi) hardware layer for AmigaOS 68k + openpci.
 *
 * Chip and codec programming is ported from the Linux ALSA driver
 * sound/pci/ctxfi/cthw20k1.c (Copyright (C) 2008 Creative Technology Ltd,
 * GPL-2.0-only).  The openpci / DMA / interrupt glue comes from
 * ca0106-ahi.  This file is distributed under GPL-2.0.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <proto/exec.h>

#include <libraries/openpci.h>
#include <inline/openpci.h>
#include <inline/prometheus_dma.h>

#include "xfi_regs.h"
#include "xfi_hw.h"

#ifndef MEM_PCI
#define MEM_PCI             0x1
#endif
#ifndef MEM_NONCACHEABLE
#define MEM_NONCACHEABLE    0x2
#endif

struct Library *OpenPciBase;
struct Library *PrometheusBase;

/* ------------------------------------------------------------------------ */
/* Interrupt glue: exec wants Z cleared when the server handled the irq.    */
/* ------------------------------------------------------------------------ */

ULONG xfi_irq_entry(struct XfiHw *hw) __attribute__((used));

__asm__(
"	.text\n"
"	.even\n"
"	.globl	_xfi_irq_stub\n"
"_xfi_irq_stub:\n"
"	move.l	a1,-(sp)\n"
"	jsr	_xfi_irq_entry\n"
"	addq.l	#4,sp\n"
"	tst.l	d0\n"
"	rts\n");

extern void xfi_irq_stub(void);

/* GIP: the source bits are write-1-to-clear, but the probe found that
 * writing 1 to FI (bit 9) and PLL (bit 10) SETS them (stage 5, xfprobe
 * 0.1: GIP 0 -> 0x600 after writing ~0).  So never write ~0: acknowledge
 * the pending source bits and write 0 at FI/PLL. */
void xfi_gip_clear_nl(struct XfiHw *hw)
{
    ULONG g = xfi_rd_nl(hw, GIP);

    if (g != 0xffffffffUL)
        xfi_wr_nl(hw, GIP, g & ~(FI_INT | PLL_INT));
}

void xfi_gip_clear(struct XfiHw *hw)
{
    Disable();
    xfi_gip_clear_nl(hw);
    Enable();
}

ULONG xfi_irq_entry(struct XfiHw *hw)
{
    ULONG gip = xfi_rd_nl(hw, GIP);

    /* Only claim enabled sources: exec stops the server chain at the first
     * handler that claims the interrupt, so a stale latched bit must not
     * swallow another card's interrupt on a shared line. */
    if (gip == 0xffffffffUL || !(gip &= hw->gie))
    {
        hw->irq_foreign++;
        return 0;
    }
    hw->irq_count++;
    if (gip & FI_INT)
    {
        /* the forced interrupt is a one-shot test: never let it repeat */
        hw->gie &= ~FI_INT;
        xfi_wr_nl(hw, GIE, hw->gie);
    }
    if (hw->irq_func)
        hw->irq_func(hw, gip);
    xfi_wr_nl(hw, GIP, gip & ~(FI_INT | PLL_INT));
    if (hw->irq_limit && hw->irq_count > hw->irq_limit)
    {
        /* storm guard: silence the card completely */
        hw->gie = 0;
        xfi_wr_nl(hw, GIE, 0);
        xfi_wr_nl(hw, TIMR, 0);
        xfi_gip_clear_nl(hw);
        hw->irq_storm = 1;
    }
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Locked register access                                                   */
/* ------------------------------------------------------------------------ */

ULONG xfi_rd(struct XfiHw *hw, ULONG reg)
{
    ULONG v;
    Disable();
    v = xfi_rd_nl(hw, reg);
    Enable();
    return v;
}

void xfi_wr(struct XfiHw *hw, ULONG reg, ULONG val)
{
    Disable();
    xfi_wr_nl(hw, reg, val);
    Enable();
}

void xfi_modify(struct XfiHw *hw, ULONG reg, ULONG clr, ULONG set)
{
    Disable();
    xfi_wr_nl(hw, reg, (xfi_rd_nl(hw, reg) & ~clr) | set);
    Enable();
}

ULONG xfi_pci_rd(struct XfiHw *hw, ULONG reg)
{
    ULONG v;
    Disable();
    xfi_outl(hw, XFI_IO_PCI_ADDR, reg);
    v = xfi_inl(hw, XFI_IO_PCI_DATA);
    Enable();
    return v;
}

void xfi_pci_wr(struct XfiHw *hw, ULONG reg, ULONG val)
{
    Disable();
    xfi_outl(hw, XFI_IO_PCI_ADDR, reg);
    xfi_outl(hw, XFI_IO_PCI_DATA, val);
    Enable();
}

static void xfi_delay(struct XfiHw *hw, ULONG ms)
{
    if (hw->delay_ms)
        hw->delay_ms(ms);
}

/* ------------------------------------------------------------------------ */
/* PCI                                                                      */
/* ------------------------------------------------------------------------ */

UBYTE xfi_model_from_subsys(ULONG subsys)
{
    UWORD ssvid = subsys & 0xffff;
    UWORD ssid = subsys >> 16;

    if (ssvid != XFI_VENDOR)
        return XFI_MODEL_UNKNOWN;
    switch (ssid)
    {
        case XFI_SSID_SB046X:   return XFI_MODEL_SB046X;
        case XFI_SSID_SB055X_A:
        case XFI_SSID_SB055X_B: return XFI_MODEL_SB055X;
        case XFI_SSID_SB073X_A:
        case XFI_SSID_SB073X_B: return XFI_MODEL_SB073X;
    }
    if ((ssid & XFI_SSID_UAA_MASK) == XFI_SSID_UAA)
        return XFI_MODEL_UAA;
    return XFI_MODEL_UNKNOWN;
}

const char *xfi_model_name(UBYTE model)
{
    switch (model)
    {
        case XFI_MODEL_SB046X: return "SB046x (X-Fi XtremeMusic/Platinum/Fatal1ty)";
        case XFI_MODEL_SB055X: return "SB055x (X-Fi XtremeAudio)";
        case XFI_MODEL_SB073X: return "SB073x";
        case XFI_MODEL_UAA:    return "UAA / Vista-compatible (unsupported)";
        default:               return "unknown 20K1 board";
    }
}

const char *xfi_open(struct XfiHw *hw, BOOL force)
{
    UWORD cmd;
    ULONG bar;

    if (!OpenPciBase)
    {
        OpenPciBase = OpenLibrary("openpci.library", 2);
        if (!OpenPciBase)
            return "cannot open openpci.library v2+";
    }
    hw->libver = OpenPciBase->lib_Version;
    hw->librev = OpenPciBase->lib_Revision;
    if (!hw->poll_limit)
        hw->poll_limit = 200000;

    hw->dev = pci_find_device(XFI_VENDOR, XFI_DEVICE_20K1, NULL);
    if (!hw->dev)
        return "no EMU20K1 (1102:0005) found on the PCI bus";

    hw->subsys = pci_read_config_long(PCI_SUBSYSTEM_VENDOR_ID, hw->dev);
    hw->model = xfi_model_from_subsys(hw->subsys);
    if (hw->model == XFI_MODEL_UAA)
        return "card is in UAA mode; the X-Fi core switch is not implemented";
    if (hw->model != XFI_MODEL_SB046X && !force)
        return "card is not an SB046x (use FORCE to try anyway)";

    bar = hw->dev->base_address[0];
    if (!bar)
        return "BAR0 is not mapped";
    if (!(pci_read_config_long(PCI_BASE_ADDRESS_0, hw->dev) & 1))
        return "BAR0 is a memory BAR, expected I/O (UAA mode?)";
    hw->io = (volatile UBYTE *)(bar & ~3UL);

    if (!pci_obtain_card(hw->dev))
        return "card is in use by another driver (pci_obtain_card failed)";
    hw->owned = 1;

    /* I/O decoding only: bus mastering stays off until the caller has a
     * valid page table (xfi_bus_master) */
    cmd = pci_read_config_word(PCI_COMMAND, hw->dev);
    if (cmd == 0xffff)
        return "PCI config space does not respond";
    hw->pci_cmd_orig = cmd;
    cmd = (cmd | PCI_COMMAND_IO) & ~PCI_COMMAND_MASTER;
    pci_write_config_word(PCI_COMMAND, cmd, hw->dev);
    cmd = pci_read_config_word(PCI_COMMAND, hw->dev);
    if (cmd == 0xffff || (cmd & PCI_COMMAND_MASTER) || !(cmd & PCI_COMMAND_IO))
        return "cannot set PCI_COMMAND (I/O on, bus master off)";
    return NULL;
}

BOOL xfi_bus_master(struct XfiHw *hw, BOOL on)
{
    UWORD cmd = pci_read_config_word(PCI_COMMAND, hw->dev);

    if (cmd == 0xffff)
        return FALSE;
    if (on)
        cmd |= PCI_COMMAND_MASTER;
    else
        cmd &= ~PCI_COMMAND_MASTER;
    pci_write_config_word(PCI_COMMAND, cmd, hw->dev);
    if (on)
        pci_set_master(hw->dev);
    cmd = pci_read_config_word(PCI_COMMAND, hw->dev);
    if (cmd == 0xffff)
        return FALSE;
    return on ? (cmd & PCI_COMMAND_MASTER) != 0 : (cmd & PCI_COMMAND_MASTER) == 0;
}

ULONG xfi_dma_phys(struct XfiHw *hw, APTR cpu)
{
    if (hw->dma_kind == XFI_DMA_PROMETHEUS)
        return (ULONG)Prm_GetPhysicalAddress(cpu);
    return (ULONG)pci_logic_to_physic_addr(cpu, hw->dev);
}

void xfi_close(struct XfiHw *hw)
{
    xfi_irq_rem(hw);
    if (hw->owned && hw->dev)
    {
        /* never free DMA memory while the card may still master the bus */
        if (!xfi_bus_master(hw, FALSE))
        {
            hw->dma_kind = XFI_DMA_NONE;    /* leak it on purpose */
            hw->dma_leaked = 1;
        }
    }
    xfi_dma_free(hw);
    if (hw->owned && OpenPciBase)
        pci_release_card(hw->dev);
    hw->owned = 0;
    hw->dev = NULL;
    if (PrometheusBase)
    {
        CloseLibrary(PrometheusBase);
        PrometheusBase = NULL;
    }
    if (OpenPciBase)
    {
        CloseLibrary(OpenPciBase);
        OpenPciBase = NULL;
    }
}

/* ------------------------------------------------------------------------ */
/* DMA memory (same strategies as ca0106-ahi)                               */
/* ------------------------------------------------------------------------ */

const char *xfi_dma_kind_name(UBYTE kind)
{
    switch (kind)
    {
        case XFI_DMA_OPENPCI3:   return "openpci AllocateDMAMemoryForBoard";
        case XFI_DMA_OPENPCI2:   return "openpci pci_allocdma_mem(MEM_PCI)";
        case XFI_DMA_PROMETHEUS: return "prometheus Prm_AllocDMABuffer";
        default:                 return "none";
    }
}

static BOOL xfi_dma_finish(struct XfiHw *hw, APTR raw, ULONG rawsize, ULONG need, UBYTE kind)
{
    ULONG cpu = ((ULONG)raw + XFI_PAGE - 1) & ~(XFI_PAGE - 1);
    ULONG phys;

    if (cpu + need > (ULONG)raw + rawsize)
        return FALSE;
    if (kind == XFI_DMA_PROMETHEUS)
        phys = (ULONG)Prm_GetPhysicalAddress((APTR)cpu);
    else
        phys = (ULONG)pci_logic_to_physic_addr((APTR)cpu, hw->dev);
    if (!phys || (phys & (XFI_PAGE - 1)))
        return FALSE;

    hw->dma_raw = raw;
    hw->dma_rawsize = rawsize;
    hw->dma_cpu = (UBYTE *)cpu;
    hw->dma_pci = phys;
    hw->dma_size = need;
    hw->dma_kind = kind;
    return TRUE;
}

const char *xfi_dma_alloc(struct XfiHw *hw, ULONG size, ULONG flags)
{
    ULONG need = (size + XFI_PAGE - 1) & ~(XFI_PAGE - 1);
    APTR raw;
    ULONG i;

    if (hw->dma_kind != XFI_DMA_NONE)
        return "DMA memory already allocated";

    if (!(flags & XFI_DMAF_ONLY_PROMETHEUS))
    {
        if (hw->libver >= 3)
        {
            raw = AllocateDMAMemoryForBoard(hw->dev, need + XFI_PAGE,
                                            MEM_PCI | MEM_NONCACHEABLE);
            if (!raw)
                raw = AllocateDMAMemoryForBoard(hw->dev, need + XFI_PAGE, MEM_PCI);
            if (raw)
            {
                if (xfi_dma_finish(hw, raw, need + XFI_PAGE, need, XFI_DMA_OPENPCI3))
                    goto done;
                ReleaseDMAMemoryForBoard(hw->dev, raw, need + XFI_PAGE);
            }
        }
        else
        {
            raw = pci_allocdma_mem(need, MEM_PCI);
            if (raw)
            {
                if (xfi_dma_finish(hw, raw, need, need, XFI_DMA_OPENPCI2))
                    goto done;
                pci_freedma_mem(raw, need);
            }
            raw = pci_allocdma_mem(need + XFI_PAGE, MEM_PCI);
            if (raw)
            {
                if (xfi_dma_finish(hw, raw, need + XFI_PAGE, need, XFI_DMA_OPENPCI2))
                    goto done;
                pci_freedma_mem(raw, need + XFI_PAGE);
            }
        }
    }

    if (!(flags & XFI_DMAF_ONLY_OPENPCI) && hw->libver < 3)
    {
        if (!PrometheusBase)
            PrometheusBase = OpenLibrary("prometheus.library", 2);
        if (PrometheusBase)
        {
            raw = Prm_AllocDMABuffer(need);
            if (raw)
            {
                if (xfi_dma_finish(hw, raw, need, need, XFI_DMA_PROMETHEUS))
                    goto done;
                Prm_FreeDMABuffer(raw, need);
            }
        }
    }
    return "no PCI DMA memory available (Prometheus: DMASIZE tooltype; "
           "openpci 3+: GRANTDIRECTACCESS=Yes)";

done:
    for (i = 0; i < hw->dma_size; i += 4)
        *(volatile ULONG *)(hw->dma_cpu + i) = 0;
    CacheClearE(hw->dma_cpu, hw->dma_size, CACRF_ClearD);
    return NULL;
}

void xfi_dma_free(struct XfiHw *hw)
{
    switch (hw->dma_kind)
    {
        case XFI_DMA_OPENPCI3:
            ReleaseDMAMemoryForBoard(hw->dev, hw->dma_raw, hw->dma_rawsize);
            break;
        case XFI_DMA_OPENPCI2:
            pci_freedma_mem(hw->dma_raw, hw->dma_rawsize);
            break;
        case XFI_DMA_PROMETHEUS:
            Prm_FreeDMABuffer(hw->dma_raw, hw->dma_rawsize);
            break;
        default:
            return;
    }
    hw->dma_kind = XFI_DMA_NONE;
    hw->dma_raw = NULL;
    hw->dma_cpu = NULL;
    hw->dma_pci = 0;
    hw->dma_size = 0;
}

/* ------------------------------------------------------------------------ */
/* Interrupts                                                               */
/* ------------------------------------------------------------------------ */

void xfi_set_gie(struct XfiHw *hw, ULONG gie)
{
    Disable();
    hw->gie = gie;
    xfi_wr_nl(hw, GIE, gie);
    Enable();
}

BOOL xfi_irq_add(struct XfiHw *hw, XfiIrqFunc func, APTR data, const char *name)
{
    if (hw->irq_added)
        return TRUE;
    hw->irq_func = func;
    hw->irq_data = data;
    xfi_set_gie(hw, 0);
    xfi_wr(hw, TIMR, 0);
    xfi_gip_clear(hw);

    hw->irq.is_Node.ln_Type = NT_INTERRUPT;
    hw->irq.is_Node.ln_Pri = 0;
    hw->irq.is_Node.ln_Name = (char *)name;
    hw->irq.is_Data = hw;
    hw->irq.is_Code = (void (*)(void))xfi_irq_stub;
    if (!pci_add_intserver(&hw->irq, hw->dev))
        return FALSE;
    hw->irq_added = 1;
    return TRUE;
}

void xfi_irq_rem(struct XfiHw *hw)
{
    if (!hw->irq_added)
        return;
    xfi_set_gie(hw, 0);
    xfi_wr(hw, TIMR, 0);
    xfi_gip_clear(hw);
    pci_rem_intserver(&hw->irq, hw->dev);
    hw->irq_added = 0;
    hw->irq_func = NULL;
}

void xfi_timer_set(struct XfiHw *hw, ULONG ticks)
{
    if (ticks > TIMR_TICKS_MAX)
        ticks = TIMR_TICKS_MAX;
    if (ticks)
        ticks |= TIMR_IE | TIMR_IP;
    xfi_wr(hw, TIMR, ticks);
}

/* ------------------------------------------------------------------------ */
/* Card init (Linux hw_card_init)                                           */
/* ------------------------------------------------------------------------ */

const char *xfi_pll_init(struct XfiHw *hw, ULONG *tries)
{
    ULONG i;

    for (i = 0; i < 3; i++)
    {
        if (xfi_rd(hw, PLLCTL) == PLLCTL_48K)
            break;
        xfi_wr(hw, PLLCTL, PLLCTL_48K);
        xfi_delay(hw, 40);
    }
    if (tries)
        *tries = i;
    return i >= 3 ? "PLL initialization failed (PLLCTL does not read back)" : NULL;
}

const char *xfi_auto_init(struct XfiHw *hw, ULONG *polls)
{
    ULONG gctl, i;

    gctl = xfi_rd(hw, GCTL);
    xfi_wr(hw, GCTL, gctl & ~GCTL_EAI);
    xfi_wr(hw, GCTL, gctl | GCTL_EAI);
    xfi_delay(hw, 10);
    for (i = 0; i < 400000; i++)
    {
        gctl = xfi_rd(hw, GCTL);
        if (gctl & GCTL_AID)
            break;
    }
    if (polls)
        *polls = i;
    return (gctl & GCTL_AID) ? NULL : "auto-init failed (GCTL.AID never set)";
}

void xfi_ring_enable(struct XfiHw *hw)
{
    xfi_modify(hw, GCTL, 0,
               GCTL_EAC | GCTL_DBP | GCTL_TBP | GCTL_FBP | GCTL_ET);
    xfi_delay(hw, 10);
    xfi_set_gie(hw, 0);
    xfi_wr(hw, SRCIP0, 0);
    xfi_delay(hw, 30);
}

void xfi_gpio_init(struct XfiHw *hw)
{
    ULONG v;

    switch (hw->model)
    {
        case XFI_MODEL_SB055X: v = 0x13fe; break;
        case XFI_MODEL_SB073X: v = 0x00e6; break;
        case XFI_MODEL_UAA:    v = 0x00c2; break;
        default:               v = 0x01e6; break;
    }
    xfi_wr(hw, GPIOCTL, v);
}

void xfi_trn_init(struct XfiHw *hw, ULONG pt_phys)
{
    xfi_wr(hw, PTPALX, pt_phys);
    xfi_wr(hw, PTPAHX, 0);
    xfi_wr(hw, TRNCTL, TRNCTL_32BIT_4K);
    xfi_wr(hw, TRNIS, 0x200c01);
}

void xfi_daio_init(struct XfiHw *hw)
{
    xfi_wr(hw, SPOCTL, 0);
    xfi_wr(hw, I2SCTL, I2SCTL_INIT_48K);
    xfi_wr(hw, SPOCTL, 0x05);       /* S/PDIF out A, 24 bit, 48 kHz */
    xfi_wr(hw, SPICTL, 0);
    xfi_delay(hw, 1);
    xfi_wr(hw, SPICTL, 0x0a0a0a0a);
    xfi_delay(hw, 1);
}

/* ------------------------------------------------------------------------ */
/* Codecs                                                                   */
/* ------------------------------------------------------------------------ */

int xfi_i2c_unlock(struct XfiHw *hw)
{
    if ((xfi_pci_rd(hw, XPCI_I2C_LOCK) & 0xff) == 0xaa)
        return 0;
    xfi_pci_wr(hw, XPCI_I2C_LOCK, 0x8c);
    xfi_pci_wr(hw, XPCI_I2C_LOCK, 0x0e);
    if ((xfi_pci_rd(hw, XPCI_I2C_LOCK) & 0xff) == 0xaa)
        return 1;
    xfi_pci_wr(hw, XPCI_I2C_LOCK, 0xee);
    xfi_pci_wr(hw, XPCI_I2C_LOCK, 0xaa);
    if ((xfi_pci_rd(hw, XPCI_I2C_LOCK) & 0xff) == 0xaa)
        return 2;
    return -1;
}

void xfi_i2c_lock(struct XfiHw *hw)
{
    if ((xfi_pci_rd(hw, XPCI_I2C_LOCK) & 0xff) == 0xaa)
        xfi_pci_wr(hw, XPCI_I2C_LOCK, 0x00);
}

BOOL xfi_i2c_wait(struct XfiHw *hw)
{
    ULONG i;

    for (i = 0; i < hw->poll_limit; i++)
        if (xfi_pci_rd(hw, XPCI_I2C_STATUS) & XPCI_I2C_READY)
            break;
    hw->last_poll = i;
    if (i > hw->i2c_max_poll)
        hw->i2c_max_poll = i;
    if (i >= hw->poll_limit)
    {
        hw->i2c_timeouts++;
        return FALSE;
    }
    return TRUE;
}

/* Linux i2c_write; nothing is submitted if the block never got ready */
BOOL xfi_i2c_write(struct XfiHw *hw, ULONG dev, ULONG reg, ULONG data)
{
    if (!xfi_i2c_wait(hw))
        return FALSE;
    xfi_pci_wr(hw, XPCI_I2C_DEV, dev);
    xfi_pci_wr(hw, XPCI_I2C_DATA, (data << 8) | (reg & 0xff));
    return TRUE;
}

/* Writes a list of (reg, data) pairs; stops at the first failure. */
static BOOL xfi_i2c_seq(struct XfiHw *hw, ULONG dev, const UBYTE *seq, ULONG n)
{
    ULONG i;

    for (i = 0; i < n; i++)
        if (!xfi_i2c_write(hw, dev, seq[2 * i], seq[2 * i + 1]))
            return FALSE;
    return TRUE;
}

void xfi_output_mute(struct XfiHw *hw, BOOL mute)
{
    if (hw->model == XFI_MODEL_SB055X)
        return;     /* different polarity, not handled */
    if (mute)
        xfi_modify(hw, GPIO, GPIO_OUT_UNMUTE, 0);
    else
        xfi_modify(hw, GPIO, 0, GPIO_OUT_UNMUTE);
}

static const UBYTE dac_reset_seq[] = { 0x01, 0x80, 0x02, 0x10 };
static const UBYTE dac_48k_seq[] = { 0x06, 0x24, 0x09, 0x24, 0x0c, 0x24, 0x0f, 0x24 };

/* Linux hw_reset_dac */
static const char *xfi_reset_dac(struct XfiHw *hw)
{
    ULONG i, gpio;

    if (xfi_i2c_unlock(hw) < 0)
        return "I2C unlock failed (reg 0xcc never reads 0xaa)";
    if (!xfi_i2c_wait(hw))
    {
        xfi_i2c_lock(hw);
        return "I2C never ready before DAC reset";
    }
    xfi_pci_wr(hw, XPCI_I2C_STATUS, 0x05);

    /* to be effective, the DAC needs to be reset twice */
    for (i = 0; i < 2; i++)
    {
        xfi_delay(hw, 100);
        gpio = xfi_rd(hw, GPIO) & 0xffff & ~GPIO_DAC_RESET;
        xfi_wr(hw, GPIO, gpio);
        xfi_delay(hw, 1);
        xfi_wr(hw, GPIO, gpio | GPIO_DAC_RESET);
    }
    if (!xfi_i2c_seq(hw, XFI_I2C_DAC, dac_reset_seq, sizeof(dac_reset_seq) / 2))
    {
        xfi_i2c_lock(hw);
        return "I2C ready poll timed out during DAC reset";
    }
    xfi_i2c_lock(hw);
    return NULL;
}

/* Linux hw_dac_init (48 kHz) */
const char *xfi_dac_init(struct XfiHw *hw, BOOL unmute)
{
    const char *err;
    ULONG gpio;

    if (hw->model == XFI_MODEL_SB055X)
    {
        if (unmute)
        {
            gpio = xfi_rd(hw, GPIO) & 0xffff;
            xfi_wr(hw, GPIO, (gpio & 0xffbf) | 2);
        }
        return NULL;
    }

    xfi_output_mute(hw, TRUE);
    err = xfi_reset_dac(hw);
    if (err)
        return err;
    if (xfi_i2c_unlock(hw) < 0)
        return "I2C unlock failed before DAC setup";
    xfi_pci_wr(hw, XPCI_I2C_STATUS, 0x05);
    if (!xfi_i2c_wait(hw) ||
        !xfi_i2c_seq(hw, XFI_I2C_DAC, dac_48k_seq, sizeof(dac_48k_seq) / 2))
    {
        xfi_i2c_lock(hw);
        return "I2C ready poll timed out during DAC setup";
    }
    xfi_i2c_lock(hw);
    if (unmute)
        xfi_output_mute(hw, FALSE);
    return NULL;
}

/* Linux adc_init_SBx(ADC_LINEIN, mic20db = 0) */
/* Linux adc_init_SBx (SB046x): ADC mux register 0x2a selects the analog
 * input, 0x1c/0x1e are the left/right ADC gain (0xcf = 0 dB, 0.5 dB
 * steps, as the WM8775 on the CA0106), GPIO8 = analog, GPIO7 = mic. */
static const UBYTE adc_mux[XFI_ADC_INPUTS] =
{
    [XFI_ADC_MIC] = 0x01, [XFI_ADC_LINE] = 0x02,
    [XFI_ADC_VIDEO] = 0x04, [XFI_ADC_AUX] = 0x08
};

static ULONG adc_gpio(ULONG gpio, UBYTE input)
{
    gpio = (gpio & 0xfe7f) | GPIO_ANALOG_IN;
    if (input == XFI_ADC_MIC)
        gpio |= 0x0080;             /* GPIO7: mic */
    return gpio;
}

const char *xfi_adc_init(struct XfiHw *hw, UBYTE input, UBYTE gain_l, UBYTE gain_r)
{
    ULONG gpio;
    BOOL ok;

    if (input >= XFI_ADC_INPUTS)
        return "bad ADC input";
    if (hw->model == XFI_MODEL_SB055X)
    {
        /* Linux adc_input_select_SB055x also programs the codec over
         * I2C, which is not ported: analog in only, no recording */
        if (input != XFI_ADC_LINE)
            return "SB055x: only line in is supported";
        gpio = xfi_rd(hw, GPIO) & 0xffff;
        xfi_wr(hw, GPIO, (gpio & 0xec73) | GPIO_ANALOG_IN);
        return "SB055x: ADC codec setup not implemented";
    }
    if (hw->model == XFI_MODEL_SB073X || hw->model == XFI_MODEL_UAA)
        return "ADC init for SB073x/UAA (hendrix scheme) not implemented";
    if (xfi_i2c_unlock(hw) < 0)
        return "I2C unlock failed before ADC setup";
    if (!xfi_i2c_wait(hw))
    {
        xfi_i2c_lock(hw);
        return "I2C never ready before ADC setup";
    }
    xfi_pci_wr(hw, XPCI_I2C_STATUS, 0x05);
    ok = xfi_i2c_write(hw, XFI_I2C_ADC, 0x0e, 0x08) &&
         xfi_i2c_write(hw, XFI_I2C_ADC, 0x18, 0x0a) &&
         xfi_i2c_write(hw, XFI_I2C_ADC, 0x28, 0x86) &&
         xfi_i2c_write(hw, XFI_I2C_ADC, 0x2a, adc_mux[input]) &&
         xfi_i2c_write(hw, XFI_I2C_ADC, 0x1c, gain_l) &&
         xfi_i2c_write(hw, XFI_I2C_ADC, 0x1e, gain_r);
    if (ok && !(xfi_rd(hw, ID0) & 0x100))
        ok = xfi_i2c_write(hw, XFI_I2C_ADC, 0x16, 0x26);
    if (ok)
        ok = xfi_i2c_wait(hw);      /* last write completed */
    xfi_i2c_lock(hw);
    if (!ok)
        return "I2C ready poll timed out during ADC setup";
    xfi_wr(hw, GPIO, adc_gpio(xfi_rd(hw, GPIO) & 0xffff, input));
    return NULL;
}

/* Linux adc_input_select_SBx without the gain writes: mux + GPIO only */
const char *xfi_adc_select(struct XfiHw *hw, UBYTE input)
{
    BOOL ok;

    if (input >= XFI_ADC_INPUTS)
        return "bad ADC input";
    if (hw->model != XFI_MODEL_SB046X)
        return "ADC input select not supported on this model";
    if (xfi_i2c_unlock(hw) < 0)
        return "I2C unlock failed";
    if (!xfi_i2c_wait(hw))
    {
        xfi_i2c_lock(hw);
        return "I2C never ready";
    }
    xfi_pci_wr(hw, XPCI_I2C_STATUS, 0x05);
    ok = xfi_i2c_write(hw, XFI_I2C_ADC, 0x2a, adc_mux[input]) &&
         xfi_i2c_wait(hw);
    xfi_i2c_lock(hw);
    if (!ok)
        return "I2C ready poll timed out";
    xfi_wr(hw, GPIO, adc_gpio(xfi_rd(hw, GPIO) & 0xffff, input));
    return NULL;
}

const char *xfi_adc_set_gain(struct XfiHw *hw, UBYTE gain_l, UBYTE gain_r)
{
    BOOL ok;

    if (hw->model != XFI_MODEL_SB046X)
        return "ADC gain not supported on this model";
    if (xfi_i2c_unlock(hw) < 0)
        return "I2C unlock failed";
    if (!xfi_i2c_wait(hw))
    {
        xfi_i2c_lock(hw);
        return "I2C never ready";
    }
    xfi_pci_wr(hw, XPCI_I2C_STATUS, 0x05);
    ok = xfi_i2c_write(hw, XFI_I2C_ADC, 0x1c, gain_l) &&
         xfi_i2c_write(hw, XFI_I2C_ADC, 0x1e, gain_r) &&
         xfi_i2c_wait(hw);          /* last write completed */
    xfi_i2c_lock(hw);
    return ok ? NULL : "I2C ready poll timed out";
}

const char *xfi_adc_init_linein(struct XfiHw *hw)
{
    return xfi_adc_init(hw, XFI_ADC_LINE, XFI_ADC_GAIN_0DB, XFI_ADC_GAIN_0DB);
}

/* ------------------------------------------------------------------------ */
/* SRC, mixer, input mappers                                                */
/* ------------------------------------------------------------------------ */

ULONG xfi_srcctl(const struct XfiSrcCfg *c)
{
    return ((c->state & 7) << SRCCTL_STATE_SHIFT) |
           (c->bm ? SRCCTL_BM : 0) |
           ((c->rsr & 3) << SRCCTL_RSR_SHIFT) |
           ((c->sf & 7) << SRCCTL_SF_SHIFT) |
           (c->wr ? SRCCTL_WR : 0) |
           (c->pm ? SRCCTL_PM : 0) |
           ((c->rom & 3) << SRCCTL_ROM_SHIFT) |
           (c->vo ? SRCCTL_VO : 0) |
           ((c->ilsz & 15) << SRCCTL_ILSZ_SHIFT);
}

/* Linux src_commit_write with every field dirty */
void xfi_src_write(struct XfiHw *hw, ULONG idx, const struct XfiSrcCfg *c)
{
    ULONG base = idx * SRC_STRIDE;
    ULONG pm = PARAM_PITCH_SLOT(idx);
    ULONG i;

    for (i = 0; i < 8; i++)
        xfi_wr(hw, SRCUPZ + base + i * 4, 0);
    for (i = 0; i < 4; i++)
        xfi_wr(hw, SRCDN0Z + base + i * 4, 0);
    for (i = 0; i < 8; i++)
        xfi_wr(hw, SRCDN1Z + base + i * 4, 0);

    xfi_wr(hw, PRING_LO_HI + 4 * pm, c->pitch);
    xfi_wr(hw, PMOPLO + 8 * pm, 0x3);
    xfi_wr(hw, PMOPHI + 8 * pm, 0x0);

    xfi_wr(hw, SRCSA + base, c->sa & SRCCA_MASK);
    xfi_wr(hw, SRCLA + base, c->la & SRCCA_MASK);
    xfi_wr(hw, SRCCA + base, c->ca & SRCCA_MASK);
    xfi_wr(hw, SRCCF + base, 0);
    xfi_wr(hw, SRCCCR + base, c->cisz & 0x7ff);
    xfi_wr(hw, SRCCTL + base, xfi_srcctl(c));
}

void xfi_src_stop(struct XfiHw *hw, ULONG idx)
{
    xfi_modify(hw, SRCCTL + idx * SRC_STRIDE,
               (7UL << SRCCTL_STATE_SHIFT) | SRCCTL_BM | SRCCTL_IE, 0);
}

ULONG xfi_src_ca(struct XfiHw *hw, ULONG idx)
{
    return xfi_rd(hw, SRCCA + idx * SRC_STRIDE) & SRCCA_MASK;
}

void xfi_src_enable(struct XfiHw *hw, ULONG idx, BOOL on)
{
    ULONG reg = SRCENB + (idx / 32) * 0x100;
    ULONG bit = 1UL << (idx % 32);

    xfi_modify(hw, reg, on ? 0 : bit, on ? bit : 0);
}

BOOL xfi_src_enable_sync(struct XfiHw *hw, ULONG idx)
{
    ULONG i;

    for (i = 0; i < hw->poll_limit; i++)
        if (!(xfi_rd(hw, SRCENBSTAT) & 1))
            break;
    hw->last_poll = i;
    if (i >= hw->poll_limit)
        return FALSE;           /* nothing enabled */
    xfi_wr(hw, SRCENBS, 0xffffffffUL);
    xfi_src_enable(hw, idx, TRUE);
    return TRUE;
}

BOOL xfi_src_enable_mask_sync(struct XfiHw *hw, ULONG bank, ULONG mask)
{
    ULONG i;

    for (i = 0; i < hw->poll_limit; i++)
        if (!(xfi_rd(hw, SRCENBSTAT) & 1))
            break;
    hw->last_poll = i;
    if (i >= hw->poll_limit)
        return FALSE;
    xfi_wr(hw, SRCENBS, 0xffffffffUL);
    xfi_modify(hw, SRCENB + bank * 0x100, 0, mask);   /* one commit */
    return TRUE;
}

void xfi_src_disable_all(struct XfiHw *hw)
{
    ULONG i;

    for (i = 0; i < 8; i++)
        xfi_wr(hw, SRCENB + i * 0x100, 0);
}

void xfi_amixer_set(struct XfiHw *hw, ULONG out_slot, ULONG in_slot, ULONG y)
{
    ULONG lo = AMIXER_Y_IMMEDIATE |
               ((in_slot & 0x3fff) << AMOPLO_X_SHIFT) |
               ((y & 0x3fff) << AMOPLO_Y_SHIFT);

    xfi_wr(hw, AMOPLO + out_slot * 8, lo);
    xfi_wr(hw, AMOPHI + out_slot * 8, 0);
}

void xfi_srcimap_write(struct XfiHw *hw, ULONG addr, ULONG slot, ULONG next, ULONG user)
{
    xfi_wr(hw, SRCIMAP + addr * SRC_STRIDE,
           (slot & SRCAIM_ARC_MASK) |
           ((next & 0xff) << SRCAIM_NXT_SHIFT) |
           ((user & 0xff) << SRCAIM_SRC_SHIFT));
}

void xfi_daoimap_clear(struct XfiHw *hw)
{
    ULONG i;

    for (i = 0; i < DAOIMAP_ENTRIES; i++)
        xfi_wr(hw, DAOIMAP + i * 4, 0);
}

void xfi_daoimap_write(struct XfiHw *hw, ULONG addr, ULONG slot, ULONG next)
{
    xfi_wr(hw, DAOIMAP + addr * 4,
           (slot & AIM_ARC_MASK) | ((next & 0x7f) << AIM_NXT_SHIFT));
}

void xfi_quiesce(struct XfiHw *hw)
{
    ULONG i;

    xfi_output_mute(hw, TRUE);
    xfi_set_gie(hw, 0);
    xfi_wr(hw, TIMR, 0);
    for (i = 0; i < 8; i++)
        xfi_src_stop(hw, i);
    xfi_src_disable_all(hw);
    xfi_delay(hw, 5);
    xfi_wr(hw, TRNCTL, 0);
    xfi_gip_clear(hw);
}
