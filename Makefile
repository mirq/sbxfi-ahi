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

B := build
VERSION ?= 0.2

TOOLS := $(B)/xfprobe

all: $(TOOLS)

$(B):
	mkdir -p $(B)

HWHDR := src/xfi_hw.h src/xfi_regs.h include/inline/openpci.h include/inline/prometheus_dma.h

$(B)/hw.tool.o: src/xfi_hw.c $(HWHDR) | $(B)
	$(CC) $(TCFLAGS) -c $< -o $@

$(B)/%.tool.o: tools/%.c $(HWHDR) | $(B)
	$(CC) $(TCFLAGS) -c $< -o $@

$(B)/xfprobe: $(B)/xfprobe.tool.o $(B)/hw.tool.o
	$(CC) $(TCFLAGS) $^ -o $@.dbg
	$(STRIP) -o $@ $@.dbg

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
