/*
 * Creative EMU20K1 (Sound Blaster X-Fi, CA20K1) register map - the subset
 * used by the Amiga openpci tools and driver.
 *
 * Addresses and bit fields come from the Linux ALSA driver sound/pci/ctxfi
 * (ct20k1reg.h, cthw20k1.c; Copyright (C) 2008 Creative Technology Ltd,
 * GPL-2.0-only) and were cross-checked against the 4Front OSS oss_sbxfi
 * driver.  This file is distributed under GPL-2.0.
 */
#ifndef XFI_REGS_H
#define XFI_REGS_H

#define XFI_VENDOR          0x1102
#define XFI_DEVICE_20K1     0x0005

/* Subsystem IDs (Creative = 0x1102) */
#define XFI_SSID_SB046X     0x0021      /* SB0460 XtremeMusic and relatives */
#define XFI_SSID_SB055X_A   0x0022
#define XFI_SSID_SB055X_B   0x002f
#define XFI_SSID_SB073X_A   0x0029
#define XFI_SSID_SB073X_B   0x0031
#define XFI_SSID_UAA_MASK   0xf000
#define XFI_SSID_UAA        0x6000

/* I/O BAR0: two index/data pairs */
#define XFI_IO_ADDR         0x00        /* 20K1 register index */
#define XFI_IO_DATA         0x04
#define XFI_IO_PCI_ADDR     0x10        /* "PCI" side block (I2C, lock) */
#define XFI_IO_PCI_DATA     0x14

/* "PCI" side block registers (through XFI_IO_PCI_ADDR/DATA) */
#define XPCI_I2C_LOCK       0xcc        /* reads back 0xaa when unlocked */
#define XPCI_I2C_DEV        0xe0
#define XPCI_I2C_DATA       0xe4        /* (data << 8) | reg */
#define XPCI_I2C_STATUS     0xec        /* bit 23 = ready */
#define  XPCI_I2C_READY     0x00800000UL

#define XFI_I2C_DAC         0x00180080UL
#define XFI_I2C_ADC         0x001a0080UL

/* ---- Global ---- */
#define WC                  0x1C6000    /* wall clock */
#define TIMR                0x1C6004
#define  TIMR_IE            (1UL << 15)
#define  TIMR_IP            (1UL << 14)
#define  TIMR_TICKS_MAX     0x1fffUL
#define GIP                 0x1C6010
#define GIE                 0x1C6014
#define DIE                 0x1C6018
#define DIC                 0x1C601C
#define GPIO                0x1C6020
#define GPIOCTL             0x1C6024
#define GPIP                0x1C6028
#define GPIE                0x1C602C
#define PLLCTL              0x1C6060
#define GCTL                0x1C6070
#define ID0                 0x1C6080
#define ID1                 0x1C6084
#define ID2                 0x1C6088
#define ID3                 0x1C608C

/* GIP / GIE bits */
#define PLL_INT             (1UL << 10)
#define FI_INT              (1UL << 9)  /* forced interrupt */
#define IT_INT              (1UL << 8)  /* interval timer */
#define PCI_INT             (1UL << 7)
#define URT_INT             (1UL << 6)
#define GPI_INT             (1UL << 5)
#define MIX_INT             (1UL << 4)
#define DAI_INT             (1UL << 3)
#define TP_INT              (1UL << 2)
#define DSP_INT             (1UL << 1)
#define SRC_INT             (1UL << 0)

/* GCTL bits */
#define GCTL_EAC            0x00000001UL
#define GCTL_EAI            0x00000002UL
#define GCTL_DBP            0x00000020UL
#define GCTL_TBP            0x00000080UL
#define GCTL_FBP            0x00000200UL
#define GCTL_ET             0x00000800UL
#define GCTL_AID            0x00100000UL

#define PLLCTL_48K          0x1480a001UL
#define PLLCTL_44K          0x1480a731UL

#define GPIO_DAC_RESET      0x0002UL    /* GPIO1, DAC reset (active low) */
#define GPIO_OUT_UNMUTE     0x0040UL    /* GPIO6, analog outputs on */
#define GPIO_MIC_SEL        0x0080UL    /* GPIO7 */
#define GPIO_ANALOG_IN      0x0100UL    /* GPIO8 */

/* ---- Transport (device page table) ---- */
#define PTPAHX              0x13B000
#define PTPALX              0x13B004
#define TRNCTL              0x13B404
#define TRNIS               0x13B408
#define TRNCTL_32BIT_4K     0x13UL

/* ---- Mixer ops ---- */
#define AMOPLO              0x140000    /* + 8 * output slot */
#define AMOPHI              0x140004
#define PMOPLO              0x148000    /* + 8 * param slot */
#define PMOPHI              0x148004
#define PRING_LO_HI         0x198000    /* + 4 * param slot */

#define AMOPLO_M            0x00000003UL
#define AMOPLO_X_SHIFT      4           /* 14 bits */
#define AMOPLO_Y_SHIFT      18          /* 14 bits */
#define AMOPHI_SADR         0x000000ffUL
#define AMOPHI_SE           0x80000000UL
#define AMIXER_Y_IMMEDIATE  1UL
#define AMIXER_UNITY        0x1c00UL    /* INIT_VOL in Linux */

/* ---- SRC (one 0x100 block per channel) ---- */
#define SRC_STRIDE          0x100
#define SRCCTL              0x1B0000
#define SRCCCR              0x1B0004
#define SRCIMAP             0x1B0008    /* input mapper entry n, + 0x100 * n */
#define SRCCA               0x1B0010
#define SRCCF               0x1B0014
#define SRCSA               0x1B0018
#define SRCLA               0x1B001C
#define SRCDN0Z             0x1B0030    /* 4 */
#define SRCDN1Z             0x1B0040    /* 8 */
#define SRCUPZ              0x1B0060    /* 8 */
#define SRCMCTL             0x1B012C
#define SRCIP0              0x1B102C
#define SRCENBSTAT          0x1B202C
#define SRCENBS             0x1B232C    /* Linux value (OSS header: 0x1B352C) */
#define SRCENB              0x1B282C    /* 8 blocks of 32 SRCs, + 0x100 * block */

#define SRCCTL_STATE_SHIFT  0           /* 3 bits */
#define SRCCTL_BM           (1UL << 3)
#define SRCCTL_RSR_SHIFT    4
#define SRCCTL_SF_SHIFT     6
#define SRCCTL_WR           (1UL << 9)
#define SRCCTL_PM           (1UL << 10)
#define SRCCTL_ROM_SHIFT    11
#define SRCCTL_VO           (1UL << 13)
#define SRCCTL_ST           (1UL << 14)
#define SRCCTL_IE           (1UL << 15)
#define SRCCTL_ILSZ_SHIFT   16
#define SRCCTL_BP           (1UL << 20)

#define SRC_STATE_OFF       0x0UL
#define SRC_STATE_INIT      0x4UL
#define SRC_STATE_RUN       0x5UL

#define SRC_SF_U8           0x0UL
#define SRC_SF_S16          0x1UL
#define SRC_SF_S24          0x2UL
#define SRC_SF_S32          0x3UL
#define SRC_SF_F32          0x4UL

#define SRCCA_MASK          0x03ffffffUL

#define SRCAIM_ARC_MASK     0x00000fffUL    /* input slot */
#define SRCAIM_NXT_SHIFT    16              /* 8 bits: next entry */
#define SRCAIM_SRC_SHIFT    24              /* 8 bits: user SRC */

/* Audio ring slot of a resource: (index << 4) + offset */
#define SLOT_SRC(i)         (((ULONG)(i) << 4) + 0x1)
#define SLOT_AMIXER(i)      (((ULONG)(i) << 4) + 0x4)
#define BLANK_SLOT          4094        /* Linux ctamixer.c: no input */
#define SLOT_SUM(i)         (((ULONG)(i) << 4) + 0xc)
#define PARAM_PITCH_SLOT(i) ((((ULONG)(i) << 4) + 6 + 4096 - 0x60) % 4096)

/* ---- DAIO ---- */
#define DAOIMAP             0x1C5000    /* + 4 * entry */
#define DAOIMAP_ENTRIES     74          /* 0x1C5000..0x1C5124 */
#define AIM_ARC_MASK        0x00000fffUL
#define AIM_NXT_SHIFT       16          /* 7 bits */
#define I2SCTL              0x1C5420
#define SRTICTL             0x1C54F0    /* I2S input sample rate tracker */
#define SRTCTL_SRCR_SHIFT   0           /* right SRC index */
#define SRTCTL_SRCL_SHIFT   8           /* left SRC index */
#define SRTCTL_EC           0x40000000UL
#define SRTCTL_ET           0x80000000UL
#define DAI_LINEIM_SLOT_L   0x1B5       /* Linux idx_20k1[LINEIM] ring slots */
#define DAI_LINEIM_SLOT_R   0x1BD
#define SPOCTL              0x1C5480
#define SPICTL              0x1C5484

#define I2SCTL_INIT_48K     0x94040405UL    /* all I2S out + I2S-D in, 48 kHz */

/* DAO input-mapper addresses of line out 1 (front) */
#define DAO_LINEO1_L        0x00
#define DAO_LINEO1_R        0x01

#endif /* XFI_REGS_H */
