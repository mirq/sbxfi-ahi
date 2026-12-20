# Sound Blaster X-Fi (EMU20K1) tools for AmigaOS 68k + openpci.library
# Toolchain: bebbo-style m68k-amigaos-gcc (libnix)

PREFIX  ?= /opt/amiga
CC      := $(PREFIX)/bin/m68k-amigaos-gcc
STRIP   := $(PREFIX)/bin/m68k-amigaos-strip

INCS    := -Iinclude -Isrc
CPU     := -m68020-60 -mtune=68060
WARN    := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-sign
COPT    := -Os -fomit-frame-pointer -fno-common
TCFLAGS := $(CPU) $(COPT) $(WARN) $(INCS) -noixemul
VASM    := $(PREFIX)/bin/vasmm68k_mot
AHIINC  ?= /home/mirek/sb0570-amiga-openpci/ahidev_4.18/AHI/Developer/include/C
# driver: no startup code, no libc
DCFLAGS := $(CPU) $(COPT) $(WARN) $(INCS) -I$(AHIINC) -noixemul -nostdlib \
           -ffreestanding -fno-builtin

B := build
VERSION ?= 0.3

TOOLS := $(B)/xfprobe $(B)/xfahitest

DRIVER := $(B)/sbxfi.audio
MODES  := $(B)/SBXFI

all: $(TOOLS) $(DRIVER) $(MODES)

$(B):
	mkdir -p $(B)

HWHDR := src/xfi_hw.h src/xfi_regs.h include/libraries/openpci.h include/inline/openpci.h include/inline/prometheus_dma.h

$(B)/hw.tool.o: src/xfi_hw.c $(HWHDR) | $(B)
	$(CC) $(TCFLAGS) -c $< -o $@

$(B)/%.tool.o: tools/%.c $(HWHDR) | $(B)
	$(CC) $(TCFLAGS) -c $< -o $@

$(B)/xfprobe: $(B)/xfprobe.tool.o $(B)/hw.tool.o
	$(CC) $(TCFLAGS) $^ -o $@.dbg
	$(STRIP) -o $@ $@.dbg

$(B)/xfahitest.tool.o: tools/xfahitest.c | $(B)
	$(CC) $(TCFLAGS) -I$(AHIINC) -c $< -o $@

$(B)/xfahitest: $(B)/xfahitest.tool.o
	$(CC) $(TCFLAGS) $^ -o $@.dbg -lm
	$(STRIP) -o $@ $@.dbg

# ---- AHI driver ----
DOBJS := $(B)/drv_lib.o $(B)/drv_audio.o $(B)/hw.drv.o

$(B)/drv_lib.o: driver/lib.c driver/driver.h $(HWHDR) | $(B)
	$(CC) $(DCFLAGS) -fno-toplevel-reorder -c $< -o $@

$(B)/drv_audio.o: driver/audio.c driver/driver.h $(HWHDR) | $(B)
	$(CC) $(DCFLAGS) -c $< -o $@

$(B)/hw.drv.o: src/xfi_hw.c $(HWHDR) | $(B)
	$(CC) $(DCFLAGS) -c $< -o $@

$(DRIVER): $(DOBJS)
	$(CC) $(DCFLAGS) $(DOBJS) -o $@.dbg -lgcc
	$(STRIP) --strip-debug --strip-unneeded -o $@ $@.dbg

$(MODES): driver/modefile.s | $(B)
	$(VASM) -quiet -Fbin -o $@ $<

# release archive for testers: drawer xfprobe/ with the tool and readme
lha: all
	rm -rf $(B)/lha && mkdir -p $(B)/lha/xfprobe
	cp $(B)/xfprobe $(B)/lha/xfprobe/
	cp dist/xfprobe.readme $(B)/lha/xfprobe/ReadMe.txt
	cp LICENSE $(B)/lha/xfprobe/
	rm -f $(B)/xfprobe-$(VERSION).lha
	cd $(B)/lha && lha -ao5q ../xfprobe-$(VERSION).lha xfprobe

clean:
	rm -rf $(B)

.PHONY: all clean lha
