/*
	mini - a Free Software replacement for the Nintendo/BroadOn IOS.

Copyright (C) 2008, 2009	Haxx Enterprises <bushing@gmail.com>
Copyright (C) 2008, 2009	Sven Peter <svenpeter@gmail.com>
Copyright (C) 2008, 2009	Hector Martin "marcan" <marcan@marcansoft.com>
Copyright (C) 2009			Andre Heider "dhewg" <dhewg@wiibrew.org>
Copyright (C) 2009		John Kelley <wiidev@kelley.ca>

# This code is licensed to you under the terms of the GNU GPL, version 2;
# see file COPYING or http://www.gnu.org/licenses/old-licenses/gpl-2.0.txt
*/

#include <string.h>
#include "types.h"
#include "utils.h"
#include "start.h"
#include "hollywood.h"
#include "sdhc.h"
#include "memory.h"
#include "gecko.h"
#include "ff.h"
#include "panic.h"
#include "powerpc_elf.h"
#include "powerpc.h"
#include "irq.h"
#include "ipc.h"
#include "exception.h"
#include "crypto.h"
#include "nand.h"
#include "boot2.h"
#include "git_version.h"

// (1st choice, Wii-Linux NPLL)
#define NPLL_ELF_FILE        "/npll.elf"
// (2nd choice, neagix's PPC-side boot menu)
#define GUMBOOT_ELF_FILE     "/gumboot/gumboot.elf"
// (3rd choice, BootMii GUI (neagix's default path))
#define BOOTMII_GUI_ELF_FILE "/bootmii/gui.elf"
// (4th choice, BootMii GUI (official BootMii path))
#define PPCBOOT_ELF_FILE     "/bootmii/ppcboot.elf"

// 'MBTM' - Memory BooT Magic
#define MEMBOOT_MAGIC 0x4D42544D

// 'NRST' - No ReSeT (of Broadway)
#define NO_RESET_MAGIC 0x4E525354

// pointer to magic
#define BOOT_MAGIC_PTR  (*(u32 *)0xFFFFF0)

// size, set by Broadway on load
#define MEMBOOT_SIZE_PTR   (*(u32 *)0xFFFFF4)

// reserved params
#define MEMBOOT_RSRVD1_PTR (*(u32 *)0xFFFFF8)
#define MEMBOOT_RSRVD2_PTR (*(u32 *)0xFFFFFC)

// set to READY_MAGIC once MINI is done logging and about to enter the IPC mainloop,
// so that NPLL knows when it's safe to start logging itself without interleaving
#define READY_MAGIC_PTR    MEMBOOT_RSRVD1_PTR
// 'MRDY' - Mini ReaDY
#define READY_MAGIC 0x4D524459

// static pointer to where the ELF should live, *could* make this configurable,
// but the RAM size is so small anyways that it's not like there's really much of a
// choice on where it could go in the first place...
#define MEMBOOT_ELF_ADDR   ((u8 *)0x1000000)


FATFS fatfs;

u32 _main(void *base)
{
	FRESULT fres;
	int res;
	u32 vector;
#ifdef FOR_NPLL
	/* set only when the payload is NPLL, so other payloads get stock behavior */
	int npll_payload = 0;
#endif
	(void)base;

#ifdef FOR_NPLL
	/* clear any stale ready flag, Broadway can't be running yet or is being reloaded */
	READY_MAGIC_PTR = 0;
	dc_flushrange((void *)&READY_MAGIC_PTR, 4);
#endif

	gecko_init();
	gecko_printf("mini %s loading\n", git_version);

	gecko_printf("Initializing exceptions...\n");
	exception_initialize();
	gecko_printf("Configuring caches and MMU...\n");
	mem_initialize();
	gecko_printf("Ensuring hardware is really unlocked...\n");
	write32(HW_AHBPROT, 0xffffffff);
	set32(HW_MEMMIRR, 0x8); /* SRNPROT */
	mem_protect(0, NULL, NULL);

	gecko_printf("IOSflags: %08x %08x %08x\n",
		read32(0xffffff00), read32(0xffffff04), read32(0xffffff08));
	gecko_printf("          %08x %08x %08x\n",
		read32(0xffffff0c), read32(0xffffff10), read32(0xffffff14));

#ifdef CAN_HAZ_IRQ
	irq_initialize();
//	irq_enable(IRQ_GPIO1B);
	irq_enable(IRQ_GPIO1);
	irq_enable(IRQ_RSW);
	irq_enable(IRQ_TIMER);
	// FIXME: triggers when we don't want it
	//irq_enable(IRQ_PIRST);
	irq_set_alarm(20, 1);
	gecko_printf("Interrupts initialized\n");
#endif

	crypto_initialize();
	gecko_printf("crypto support initialized\n");

	nand_initialize();
	gecko_printf("NAND initialized.\n");

	boot2_init();

	gecko_printf("Initializing IPC...\n");
	ipc_initialize();

	if (read32(0x0d800190) & 2) {
		gecko_printf("GameCube compatibility mode detected...\n");
		vector = boot2_run(1, 0x101);
		goto shutdown;
	}

#ifdef FOR_NPLL
	if (BOOT_MAGIC_PTR == NO_RESET_MAGIC) {
#else
	else if (BOOT_MAGIC_PTR == MEMBOOT_MAGIC) {
		gecko_printf("Detected memboot magic, skipping SD init\n");
		goto memboot;
	}
	else if (BOOT_MAGIC_PTR == NO_RESET_MAGIC) {
#endif
		gecko_printf("Detected no-reset magic, not resetting Broadway\n");
#ifdef FOR_NPLL
		/* only NPLL requests this when reloading MINI */
		npll_payload = 1;
#endif
		goto success;
	}

	gecko_printf("Initializing SDHC...\n");
	sdhc_init();

	gecko_printf("Mounting SD...\n");
	fres = f_mount(&fatfs, "SD", 0);

	if(fres != FR_OK) {
		gecko_printf("Error %d while trying to mount SD\n", fres);
		panic2(0, PANIC_MOUNT);
	}

	gecko_printf("Trying to boot: " NPLL_ELF_FILE "\n");
#ifdef FOR_NPLL
	powerpc_fast_start = 1;
#endif
	res = powerpc_boot_file(NPLL_ELF_FILE);
#ifdef FOR_NPLL
	/* don't leak into anything the payload asks us to boot later */
	powerpc_fast_start = 0;
	if (!res)
		npll_payload = 1;
#endif
	if (!res)
		goto success;

	gecko_printf("Failed to boot PPC " NPLL_ELF_FILE ": %d\n", res);
	gecko_printf("Trying to boot: " GUMBOOT_ELF_FILE "\n");
	res = powerpc_boot_file(GUMBOOT_ELF_FILE);
	if (!res)
		goto success;

	gecko_printf("Failed to boot PPC " GUMBOOT_ELF_FILE ": %d\n", res);
	gecko_printf("Trying to boot: " BOOTMII_GUI_ELF_FILE "\n");
	res = powerpc_boot_file(BOOTMII_GUI_ELF_FILE);
	if (!res)
		goto success;

	gecko_printf("Failed to boot PPC " BOOTMII_GUI_ELF_FILE ": %d\n", res);
	gecko_printf("Trying to boot: " PPCBOOT_ELF_FILE "\n");
	res = powerpc_boot_file(PPCBOOT_ELF_FILE);
	if (!res)
		goto success;

	gecko_printf("Failed to boot PPC " PPCBOOT_ELF_FILE ": %d\n", res);

#ifndef FOR_NPLL
memboot:
#endif
	// try to memboot, even we don't have the magic, just in case
	// (it almost certainly won't work, but never know...)
	gecko_printf("Trying to memboot: %p (%d bytes)\n", MEMBOOT_ELF_ADDR, MEMBOOT_SIZE_PTR);
	res = powerpc_boot_mem(MEMBOOT_ELF_ADDR, MEMBOOT_SIZE_PTR);
	if (!res)
		goto success;

	// last resort
	gecko_printf("All boot options failed... booting System Menu\n");
	vector = boot2_run(1, 2);
	goto shutdown;

success:
	gecko_printf("Boot success - going into IPC mainloop...\n");
#ifdef FOR_NPLL
	if (npll_payload) {
		/* we don't care about MINI's SD driver, and it stalls our reload request on the slowqueue, so kill it now */
		sdhc_exit();
		ipc_drop_slow(IPC_DEV_SDHC);

		/* last bit of logging is done, tell NPLL it can use the Gecko too */
		READY_MAGIC_PTR = READY_MAGIC;
		dc_flushrange((void *)&READY_MAGIC_PTR, 4);
	}
#endif
	vector = ipc_process_slow();
	gecko_printf("IPC mainloop done!\n");
	gecko_printf("Shutting down IPC...\n");
	ipc_shutdown();

shutdown:
#ifdef CAN_HAZ_IRQ
	gecko_printf("Shutting down interrupts...\n");
	irq_shutdown();
#endif
	gecko_printf("Shutting down caches and MMU...\n");
	mem_shutdown();

	gecko_printf("Vectoring to 0x%08x...\n", vector);
	return vector;
}

