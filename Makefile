include starlet.mk

# enabled usbgecko support
CFLAGS += -DCAN_HAZ_USBGECKO
# enables usbgecko input
#CFLAGS += -DCAN_HAZ_GECKO_IN
# disables debug spew over usbgecko
#CFLAGS += -DNDEBUG
# enables LFCR linefeeds for usbgecko output, useful for some terminal apps
CFLAGS += -DGECKO_LFCR
# uses the 'safe' version of the usbgecko receive and send functions
#CFLAGS += -DGECKO_SAFE
ifeq ($(FOR_NPLL),1)
CFLAGS += -DFOR_NPLL -DNDEBUG
endif

ASFLAGS += -D_LANGUAGE_ASSEMBLY
CFLAGS += -DCAN_HAZ_IRQ
CFLAGS += -DCAN_HAZ_IPC
LDSCRIPT = mini.ld
LIBS = -lgcc

# elfloader builds into a folder of its own under ours
ELFLOADER_BUILDDIR = $(abspath $(BUILDDIR))/elfloader
ELFLOADER = $(ELFLOADER_BUILDDIR)/elfloader.bin
MAKEBIN = $(CURDIR)/makebin.py
CFLAGS += -I $(BUILDDIR)

# FatFs, ChaN's FAT file system module (elm-chan.org/fsw/ff), with MINI's settings in ffconf.h
CFLAGS += -I fatfs

TARGET = $(BUILDDIR)/armboot-sym.elf
TARGET_STRIPPED = $(BUILDDIR)/armboot.elf
TARGET_BIN = armboot.bin
OBJS = start.o main.o ipc.o vsprintf.o string.o gecko.o memory.o memory_asm.o \
	utils_asm.o utils.o fatfs/ff.o fatfs/ffsystem.o diskio.o sdhc.o \
	powerpc_elf.o powerpc.o panic.o irq.o irq_asm.o exception.o \
	exception_asm.o suspend.o recovery.o seeprom.o crypto.o nand.o boot2.o ldhack.o sdmmc.o

include common.mk

all: $(TARGET_BIN)

$(BUILDDIR)/main.o: main.c $(BUILDDIR)/git_version.h

$(TARGET_STRIPPED): $(TARGET)
	@echo  "STRIP	$@"
	@$(STRIP) $< -o $@

$(TARGET_BIN): $(TARGET_STRIPPED) $(ELFLOADER)
	@echo  "MAKEBIN	$@"
	@$(MAKEBIN) $(ELFLOADER) $< $@

upload: $(TARGET_BIN)
	@$(WIIDEV)/bin/bootmii -a $<

$(BUILDDIR)/git_version.h: describesimple.sh
	@echo "  GITVER    $@"
	@mkdir -p $(@D)
	@echo 'const char git_version[] = "'`./describesimple.sh`'";' > $@

clean: myclean

$(ELFLOADER):
	@$(MAKE) -C elfloader BUILDDIR=$(ELFLOADER_BUILDDIR)

# elfloader's folder goes first, so common.mk's clean can remove ours
myclean:
	@$(MAKE) -C elfloader clean BUILDDIR=$(ELFLOADER_BUILDDIR)
	-rm -f $(TARGET) $(TARGET_STRIPPED) $(TARGET_BIN) $(BUILDDIR)/git_version.h

