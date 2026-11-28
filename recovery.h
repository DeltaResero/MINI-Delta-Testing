/*
	mini - a Free Software replacement for the Nintendo/BroadOn IOS.
	MEM1 map: which idle clock a console can use, and what to repair after suspend

Copyright (C) 2026 		Techflash

# This code is licensed to you under the terms of the GNU GPL, version 2;
# see file COPYING or http://www.gnu.org/licenses/old-licenses/gpl-2.0.txt
*/

#ifndef __RECOVERY_H__
#define __RECOVERY_H__

/* this header is also built into the PowerPC side, so it uses no other headers */

#define PM_RECOVERY_MAGIC	0x524d4150	/* 'RMAP' */

#define PM_RECOVERY_NONE	0	/* healthy, nothing to repair */
#define PM_RECOVERY_WORDS	1	/* addr[] are words, saved and restored */
#define PM_RECOVERY_FULL	2	/* addr[] are PM_REGION_BYTES regions, saved and restored */
#define PM_RECOVERY_ECC		3	/* addr[] are 32-byte lines, one bit per line is correctable */

#define PM_REGION_BYTES		1024
#define PM_LINE_BYTES		32

/* limits of MINI's SRAM work buffer */
#define PM_MAX_WORDS		2048
#define PM_MAX_REGIONS		16
#define PM_MAX_LINES		2048

#define PM_MEM1_BYTES		0x01800000

/* idle clock: FX divider in Bollywood units (MINI doubles it for Hollywood) */
#define PM_IDLE_DIV_162MHZ	0x0c
#define PM_IDLE_DIV_121MHZ	0x10
#define PM_IDLE_DIV_101MHZ	0x14
#define PM_IDLE_DIV_81MHZ	0x18
#define PM_IDLE_DIV_54MHZ	0x24

/*
 * 32-byte aligned, in MEM1 or MEM2.  The same layout is what is stored in
 * /npll/mem1crpt.inf, big endian, 16 + 4 * count bytes.
 */
struct pm_recovery_map {
	unsigned int magic;
	unsigned int method;
	unsigned int count;
	unsigned int fxdiv;		/* PM_IDLE_DIV_* to downclock to */
	unsigned int addr[];		/* physical MEM1 addresses */
};

#ifdef __arm__
/* the map kept for SUSPEND_OPT_DOWNCLOCK: 0 unloads.  Returns 0 if it was bad */
int recovery_load(unsigned int map_phys);
/* returns non-zero if one is loaded */
int recovery_loaded(unsigned int *method, unsigned int *count, unsigned int *fxdiv);
/* for a single suspend at an explicit clock (training): replaces any loaded map */
int recovery_load_once(unsigned int map_phys);

/* whether the next save/restore pair does anything */
void recovery_arm(int on);
void recovery_save(void);
void recovery_restore(unsigned int *fixed, unsigned int *uncorrectable);
int recovery_fxdiv_valid(unsigned int div);
#endif

#endif
