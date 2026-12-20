# Tester logs

| File | Setup | Result |
|---|---|---|
| `xfprobe-0.1_sb0460_prometheus_040.log` | SB0460, Prometheus (PLX 8111), Radeon 68f9, 68040, OS 3.2 (exec 47.13), openpci 2.1 | Stages 0-6 OK. 7a fetch works at 192042 B/s; it failed only on one bad CA read (0). |

| `xfprobe-0.2_sb0460_prometheus_040.log` | same machine | Stages 0-6 OK, 7a OK (0/233 bad reads). 7b: capture SRC 2 never ran (CA stuck at SA, nothing written). |

## Findings from 0.2

- **GIP FI (bit 9):** plain read/write. Write 1 sets it, write 0 clears it. A forced interrupt is delivered exactly once.
- **GIP PLL (bit 10):** stays set after 0.1 set it. Writing 0 or 1 does not clear it; probably only a reset does. It is harmless while masked in GIE.
- **Capture:** one MEMWR SRC fed straight from the play SRC slots through a 3-entry ring does not run. 0.3 tries the Linux wiring (via AMIXER, 2-entry ring) and the OSS wiring (two SRCs).

## Findings from 0.1

- **Registers / PLL / auto-init / transport:** all work as in Linux. `PTPALX` reads back.
- **DMA:** openpci `MEM_PCI` and Prometheus DMA buffer give the same arena (CPU `$6f800000` = PCI `$0f800000`).
- **GIP:** writing 1 to FI (bit 9) or PLL (bit 10) **sets** them. Never acknowledge with `~0`.
- **Interval timer:** works. Re-armed from the handler it gives about 99 IRQs/s at 480 ticks. The IRQ line is shared: about 29 foreign interrupts/s.
- **WC:** counts 48 kHz x 4096, not 48 kHz.
- **I2C DAC/ADC init:** no timeouts.
- **Playback SRC:** loops correctly over its page through the page table. CA can read a bogus value now and then; Linux knows this as "bad ca".
