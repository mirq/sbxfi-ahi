# sbxfi-ahi — Sound Blaster X-Fi (EMU20K1) for AmigaOS 68k via openpci.library

Work in progress toward an AHI driver for Creative Sound Blaster X-Fi cards
based on the EMU20K1 (CA20K1) chip, starting with the **SB0460 X-Fi
XtremeMusic** (PCI `1102:0005`, subsystem `1102:0021`), on AmigaOS 3.x with a
PCI bridge driven by `openpci.library` (Prometheus, Mediator, ...).

Sister project of [ca0106-ahi](https://github.com/mirq/ca0106-ahi) (Audigy SE),
whose openpci, DMA memory and interrupt glue it reuses.

## Status

| Part | State |
| --- | --- |
| `xfprobe` hardware probe | **ready for testing** (no card available to the developer) |
| AHI driver | not started — waits for probe results |

## xfprobe

A one-shot test that checks, in gated stages, everything the driver will
depend on and writes a log that is flushed to disk after every stage and
before every risky step:

| Stage | What |
| --- | --- |
| 0 | environment: CPU, memory, libraries |
| 1 | PCI: find the card, BARs, full config space dump |
| 2 | registers through the I/O BAR, safety stop of anything left running |
| 3 | PCI DMA memory (OpenPCI 2.x / prometheus.library / openpci 3+), per-page bus address check |
| 4 | chip init (Linux order): PLL, auto-init, audio ring, GPIO, device page table, DAIO; wall clock rate |
| 5 | interrupts: one forced interrupt, interval timer rate |
| 6 | codecs: I2C unlock, DAC reset/init, ADC line-in init (outputs muted) |
| 7 | bus master: play SRC fetches through the page table; capture SRC write and page table entry pair order |
| 8 | internal digital loopback: S16 direct, S16 through the mixer, S32 playback; tone analysis and bit-exact compare |
| 9 | (`TONE`) audible ~1 kHz left / ~2 kHz right on line out 1 |

Tester instructions: [`dist/xfprobe.readme`](dist/xfprobe.readme).

### DMA safety

The X-Fi reaches host memory only through its own page table. The probe
keeps PCI bus mastering off until the table is in place, points every unused
entry at a scratch page, duplicates the active entries in even/odd pairs
(behind the Prometheus bridge the CA0106 saw 64-bit fetches with swapped
dwords), and after every DMA step verifies that the page table, the scratch
page, the play page and unused capture pages are untouched and that the PCI
status shows no aborts. Any violation stops all DMA and turns bus mastering
off; if that cannot be confirmed, the DMA memory is deliberately not freed.

## Building

Requires the bebbo-style `m68k-amigaos-gcc` with libnix.

```
make                    # build/xfprobe
make PREFIX=/path/to/toolchain
make lha                # build/xfprobe-<version>.lha for testers
```

## Sources and credits

GPL-2.0. Register map and chip programming come from the Linux ALSA
`snd-ctxfi` driver (`sound/pci/ctxfi`, Copyright (C) 2008 Creative
Technology Ltd), cross-checked against the 4Front OSS `oss_sbxfi` driver.
The openpci interface header `include/libraries/openpci.h` belongs to its
authors.
