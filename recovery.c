/*
	mini - a Free Software replacement for the Nintendo/BroadOn IOS.
	save and repair known-bad parts of MEM1 around suspend

Copyright (C) 2026 		Techflash

# This code is licensed to you under the terms of the GNU GPL, version 2;
# see file COPYING or http://www.gnu.org/licenses/old-licenses/gpl-2.0.txt
*/

#include "types.h"
#include "utils.h"
#include "memory.h"
#include "recovery.h"

#define SRAMWORK __attribute__((section(".bss.sramwork")))

#define REGION_WORDS	(PM_REGION_BYTES / 4)
#define LINE_WORDS	(PM_LINE_BYTES / 4)

/* everything needed during the suspend is held in SRAM */
static u32 addrs[PM_MAX_WORDS > PM_MAX_LINES ? PM_MAX_WORDS : PM_MAX_LINES] SRAMWORK;
static u32 data[PM_MAX_REGIONS * REGION_WORDS] SRAMWORK;
static u32 method;
static u32 count;
static u32 fxdiv;
static int loaded;	/* a map for SUSPEND_OPT_DOWNCLOCK */
static int armed;	/* save/restore around the current suspend */

/* one line as seen in memory right now */
static void read_line(u32 addr, u32 *w)
{
	u32 i;

	dc_invalidaterange((void *)addr, PM_LINE_BYTES);
	for (i = 0; i < LINE_WORDS; i++)
		w[i] = read32(addr + i * 4);
}

/*
 * Single error correcting, double error detecting code over a 256-bit line:
 * XOR of the 1-based positions of all set bits (9 bits), plus overall parity
 */
static u32 line_code(const u32 *w)
{
	u32 i, v, pos, syndrome = 0, parity = 0;

	for (i = 0; i < LINE_WORDS; i++) {
		for (v = w[i]; v; v &= v - 1) {
			pos = __builtin_ctz(v);
			syndrome ^= i * 32 + pos + 1;
			parity ^= 1;
		}
	}
	return syndrome | (parity << 16);
}

int recovery_fxdiv_valid(u32 div)
{
	return div == PM_IDLE_DIV_162MHZ || div == PM_IDLE_DIV_121MHZ || div == PM_IDLE_DIV_101MHZ ||
	       div == PM_IDLE_DIV_81MHZ || div == PM_IDLE_DIV_54MHZ;
}

/* copy a map into SRAM; leaves nothing behind if it's bad */
static int read_map(u32 map_phys)
{
	const struct pm_recovery_map *map = (const struct pm_recovery_map *)map_phys;
	u32 i, max, align, n, m;

	method = PM_RECOVERY_NONE;
	count = 0;
	fxdiv = 0;

	/* MEM1 or MEM2 */
	if (map_phys & 31 || !map_phys || (map_phys >= PM_MEM1_BYTES && map_phys < 0x10000000) ||
	    map_phys >= 0x14000000)
		return 0;

	dc_invalidaterange((void *)map, 32);
	if (map->magic != PM_RECOVERY_MAGIC)
		return 0;
	m = map->method;
	n = map->count;

	switch (m) {
	case PM_RECOVERY_NONE:
		max = 0;
		align = 4;
		break;
	case PM_RECOVERY_WORDS:
		max = PM_MAX_WORDS;
		align = 4;
		break;
	case PM_RECOVERY_FULL:
		max = PM_MAX_REGIONS;
		align = PM_REGION_BYTES;
		break;
	case PM_RECOVERY_ECC:
		max = PM_MAX_LINES;
		align = PM_LINE_BYTES;
		break;
	default:
		return 0;
	}
	if (n > max)
		return 0;

	/* a zero-length invalidate would loop forever */
	if (n)
		dc_invalidaterange((void *)map->addr, ALIGN_FORWARD(n * 4, 32));

	for (i = 0; i < n; i++) {
		u32 a = map->addr[i];

		if (a & (align - 1) || a >= PM_MEM1_BYTES)
			return 0;
		addrs[i] = a;
	}

	method = m;
	count = n;
	fxdiv = map->fxdiv;
	return 1;
}

int recovery_load(u32 map_phys)
{
	loaded = 0;
	if (!map_phys) {
		method = PM_RECOVERY_NONE;
		count = 0;
		return 1;
	}

	if (!read_map(map_phys) || !recovery_fxdiv_valid(fxdiv)) {
		method = PM_RECOVERY_NONE;
		count = 0;
		return 0;
	}

	loaded = 1;
	return 1;
}

int recovery_loaded(u32 *m, u32 *n, u32 *div)
{
	if (m)
		*m = loaded ? method : 0;
	if (n)
		*n = loaded ? count : 0;
	if (div)
		*div = loaded ? fxdiv : 0;

	return loaded;
}

int recovery_load_once(u32 map_phys)
{
	loaded = 0;
	if (!map_phys) {
		method = PM_RECOVERY_NONE;
		count = 0;
		return 1;
	}

	return read_map(map_phys);
}

void recovery_arm(int on)
{
	armed = on;
}

/* Broadway must be halted with its caches flushed, and memory at full speed */
void recovery_save(void)
{
	u32 w[LINE_WORDS];
	u32 i, j;

	for (i = 0; armed && i < count; i++) {
		switch (method) {
		case PM_RECOVERY_WORDS:
			dc_invalidaterange((void *)(addrs[i] & ~31), 32);
			data[i] = read32(addrs[i]);
			break;
		case PM_RECOVERY_FULL:
			dc_invalidaterange((void *)addrs[i], PM_REGION_BYTES);
			for (j = 0; j < REGION_WORDS; j++)
				data[i * REGION_WORDS + j] = read32(addrs[i] + j * 4);
			break;
		case PM_RECOVERY_ECC:
			read_line(addrs[i], w);
			data[i] = line_code(w);
			break;
		}
	}
}

/*
 * Memory must be back at full speed.  Fixed counts the words (ECC: bits) that
 * had changed, uncorrectable the ECC lines with more damage than the code can fix.
 */
void recovery_restore(u32 *fixed, u32 *uncorrectable)
{
	u32 w[LINE_WORDS];
	u32 i, j, a, code, syndrome, parity;

	*fixed = 0;
	*uncorrectable = 0;

	for (i = 0; armed && i < count; i++) {
		a = addrs[i];
		switch (method) {
		case PM_RECOVERY_WORDS:
			/* never write back a line cached from before the suspend */
			dc_invalidaterange((void *)(a & ~31), 32);
			if (read32(a) != data[i]) {
				(*fixed)++;
				write32(a, data[i]);
				dc_flushrange((void *)(a & ~31), 32);
			}
			break;
		case PM_RECOVERY_FULL:
			dc_invalidaterange((void *)a, PM_REGION_BYTES);
			for (j = 0; j < REGION_WORDS; j++) {
				if (read32(a + j * 4) != data[i * REGION_WORDS + j]) {
					(*fixed)++;
					write32(a + j * 4, data[i * REGION_WORDS + j]);
				}
			}
			dc_flushrange((void *)a, PM_REGION_BYTES);
			break;
		case PM_RECOVERY_ECC:
			read_line(a, w);
			code = line_code(w);
			syndrome = (code ^ data[i]) & 0xffff;
			parity = (code ^ data[i]) >> 16;
			if (!syndrome && !parity)
				break;
			if (!parity || !syndrome || syndrome > PM_LINE_BYTES * 8) {
				(*uncorrectable)++;
				break;
			}
			j = (syndrome - 1) / 32;
			write32(a + j * 4, w[j] ^ (1u << ((syndrome - 1) % 32)));
			dc_flushrange((void *)a, PM_LINE_BYTES);
			(*fixed)++;
			break;
		}
	}
}
