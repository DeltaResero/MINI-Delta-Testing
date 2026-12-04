/*
	mini - a Free Software replacement for the Nintendo/BroadOn IOS.
	suspend (yellow LED / idle) support

Copyright (C) 2026 		Techflash

# This code is licensed to you under the terms of the GNU GPL, version 2;
# see file COPYING or http://www.gnu.org/licenses/old-licenses/gpl-2.0.txt
*/

#include <string.h>
#include "types.h"
#include "utils.h"
#include "hollywood.h"
#include "gpio.h"
#include "gecko.h"
#include "powerpc.h"
#include "suspend.h"
#include "irq.h"
#include "memory.h"
#include "recovery.h"

#ifndef BIT
#define BIT(n) (1u << (n))
#endif

#define IDLE_RESETS		0x018F3FCF

/* HW_IFPOWER (ACRCLKGATE) while idle; differs from what STM does in bit1, which kills MEM1 */
#define IDLE_IFPOWER		(0x003ec5ed | BIT(1))

/* HW_IOPWRCTRL bits; differs from what STM does in bit2/3, which kills MEM1 */
#define IDLE_IOPWR_CLR		(0x1 | 0x2 | 0x400 | 0x800)
#define IOPWR_ALL		0x0fffffff

/* model of the current system clock, used for delays and the timer alarm */
u32 curSysClk = 243 * MHZ;
/*
 * SYSPLL reference/feedback/clk_0 divider, and the feedback fraction in PLLSYSEXT, these only
 * take effect through a SYSPLL reset
 */
static u32 curPLLSYS = 0;
static u32 curPLLSYSEXT = 0;

#define BLINK_MS		250

#define POWER_DEBOUNCE_US	20000

static u32 suspend_count;

static void led(int on)
{
	if (on)
		set32(HW_GPIO1OUT, GP_SLOTLED);
	else
		clear32(HW_GPIO1OUT, GP_SLOTLED);
}

#ifndef NDEBUG
//#define DBG(...)	gecko_printf(__VA_ARGS__)
#define DBG(...)	(void)0
#else
#define DBG(...)	do { } while (0)
#endif

#define SYS_CLK_SRC_DSKPLL 0
#define SYS_CLK_SRC_FXCLK  1

#define DSKPLL_SRC_NONE      -1
#define DSKPLL_SRC_SYSPLL    0
#define DSKPLL_SRC_SYSPLLEXT 1

/* from Rairii's WiiOverclock repo */
#define EXT_CLK 27000000ull
#define CALC_CLK_HW(ref, fb, div) ((u32)(EXT_CLK * ((((fb) + 1) * 2) / ((ref) + 1))  / (div)))
#define CALC_CLK_BW(ref, fb, div) ((u32)(EXT_CLK * ((fb)) / ((ref)+1) / ((div)/2) / 0x10000))


/* this is not fully accurate but it is cheap */
static void recalc_clocks(void)
{
	u32 clocks, resets, pllsys, pllsysext, major, syspllRef, syspllFb, syspllDiv, syspllExtDiv, dskpllDiv, div;
	int bollywood, sysClkSrc, dskpllSrc;

	resets = read32(HW_RESETS);
	clocks = read32(HW_CLOCKS);
	pllsys = read32(HW_PLLSYS); /* defaults to 243MHz, drives main clock */
	pllsysext = read32(HW_PLLSYSEXT); /* defaults to 162MHz, drives FXCLK */
	major = (read32(HW_VERSION) >> 4) & 0xf;
	bollywood = major >= 2;

	/* determine sources */
	sysClkSrc = ((clocks & HW_CLOCKS_FX) == HW_CLOCKS_FX) ? SYS_CLK_SRC_FXCLK : SYS_CLK_SRC_DSKPLL;
	dskpllSrc = ((clocks & HW_CLOCKS_SPEED) == HW_CLOCKS_SPEED) ? DSKPLL_SRC_SYSPLLEXT : DSKPLL_SRC_SYSPLL;

	/* extract register values */
	syspllRef = (curPLLSYS >> 0) & 0x3f;
	syspllFb = (curPLLSYS >> 6) & 0xfff;
	syspllDiv = (curPLLSYS >> 18) & 0x1ff;
	/*
	 * unlike the reference/feedback/clk_0 divider, the FX divider takes effect live once FX is
	 * selected
	 */
	syspllExtDiv = pllsysext & 0x1ff;

	/* determine dskpll info based on source */
	dskpllDiv = (dskpllSrc == DSKPLL_SRC_SYSPLL) ? syspllDiv : syspllExtDiv;

	/* determine active sysclk info based on source */

	/* if SYSPLL is in reset or bypassed, both clock outputs (clk_0/clk_1) become the external clock directly */
	if (!(resets & HW_RESETS_RSTB_SYSPLL) || (pllsys & (1u << 28))) {
		dskpllSrc = DSKPLL_SRC_NONE;
		curSysClk = EXT_CLK;
		div = 0;
		goto out;
	}
	else
		div = (sysClkSrc == SYS_CLK_SRC_FXCLK) ? syspllExtDiv : dskpllDiv;

	/*
	 * Bollywood's feedback is fixed point; the integer part is PLLSYS CLKF, the fraction is
	 * PLLSYSEXT[22:9]
	 */
	curSysClk = bollywood ? CALC_CLK_BW(syspllRef, (syspllFb << 16) | (((curPLLSYSEXT >> 9) & 0x3fff) << 1), div)
			      : CALC_CLK_HW(syspllRef, syspllFb, div);

out:
	DBG("new sysclk is %uMHz (sysClkSrc=%d, dskpllSrc=%d, div=%u)\n", curSysClk / MHZ, sysClkSrc, dskpllSrc, div);
}

#ifndef NDEBUG
/*
 * Debug check that memory really did come through untouched: checksum MEM1
 * and the part of MEM2 below MINI's own area in 1 MB blocks, before and after
 */
#define MEM1_BLOCKS	24
#define MEM2_BASE	0x10000000
#define MEM2_MAXBLOCKS	64
#define SUM_BLOCKS	(MEM1_BLOCKS + MEM2_MAXBLOCKS)
extern char __mem2_area_start[];
static u32 sums[SUM_BLOCKS];

static u32 mem2_blocks(void)
{
	u32 n = ((u32)__mem2_area_start - MEM2_BASE) >> 20;

	return n > MEM2_MAXBLOCKS ? MEM2_MAXBLOCKS : n;
}

static u32 *block_addr(u32 b)
{
	u32 a = b < MEM1_BLOCKS ? b << 20 : MEM2_BASE + ((b - MEM1_BLOCKS) << 20);

	__asm__("" : "+r"(a));		/* physical 0 as a pointer the compiler can't see through */
	return (u32 *)a;
}

static void mem_sums(u32 *out)
{
	u32 b, i, n = MEM1_BLOCKS + mem2_blocks();

	for (b = 0; b < n; b++) {
		const vu32 *p = block_addr(b);
		u32 h = 0;

		dc_invalidaterange((void *)p, 0x100000);
		for (i = 0; i < 0x100000 / 4; i++)
			h = ((h << 5) | (h >> 27)) ^ p[i];
		out[b] = h;
	}
}

static void mem_report(void)
{
	u32 now[SUM_BLOCKS], b, n = MEM1_BLOCKS + mem2_blocks(), bad1 = 0, bad2 = 0;

	mem_sums(now);
	for (b = 0; b < n; b++) {
		if (now[b] == sums[b])
			continue;
		if (b < MEM1_BLOCKS)
			bad1 |= 1u << b;
		else
			bad2++;
	}
	if (bad1 || bad2)
		DBG("suspend: memory CHANGED: MEM1 blocks %06x, %u MEM2 blocks of %u\n", bad1, bad2, mem2_blocks());
	else
		DBG("suspend: MEM1 and MEM2 (%u MB) intact\n", mem2_blocks());
}
#endif

/*
 * Idle clock: put FXCLK (clk_1) at 81MHz and run the system off it
 *
 * TODO: the math suggests you can go lower, but 81MHz is what STM does
 */
static u32 saved_extdiv;
/* FX divider (PLLSYSEXT[8:0]) while idle; for Bollywood, multiply by 2 for Hollywood */
static u32 idle_fxdiv = PM_IDLE_DIV_81MHZ;
/* whether to change the FX divider at all; without a MEM1 map that is unsafe */
static int change_fxdiv;
u32 suspend_fixed, suspend_uncorrectable;

static u16 stock_refresh;

/* pause refresh to prevent massive blocks of corruption if we lose the race */
static void refresh_pause(void)
{
	write16(MEM_REFRESH, 0);
	/* let a refresh already under way finish */
	udelay(2);
}

static void refresh_unpause(void)
{
	udelay(2);
	write16(MEM_REFRESH, stock_refresh);
}

static void do_suspend(void)
{
	int bollywood = ((read32(HW_VERSION) >> 4) & 0xf) >= 2;

	DBG("do_suspend entry: ");
	recalc_clocks();

	/* change the divider while FX isn't the live clock */
	saved_extdiv = read32(HW_PLLSYSEXT) & 0x1ff;
	if (change_fxdiv) {
		mask32(HW_PLLSYSEXT, 0x1ff, bollywood ? idle_fxdiv : idle_fxdiv * 2);
		udelay(20000);
	}

	stock_refresh = read16(MEM_REFRESH);
	refresh_pause();
	set32(HW_CLOCKS, HW_CLOCKS_FX);
	refresh_unpause();
	/* DSKPLL follows the FX clock */
	clear32(HW_RESETS, HW_RESETS_RSTB_DSKPLL);
	udelay(10);
	set32(HW_PLLDSK, 1 << 6);
	set32(HW_RESETS, HW_RESETS_RSTB_DSKPLL);
	udelay(20);
	udelay(500);

	set32(HW_BOOT0, 1 << 13);
	clear32(HW_IOPWRCTRL, IDLE_IOPWR_CLR);

	write32(HW_IFPOWER, IDLE_IFPOWER);
}

static void do_resume(void)
{
	DBG("do_resume entry: ");
	recalc_clocks();

	/* restore the divider while FX is live */
	set32(HW_CLOCKS, HW_CLOCKS_FX);
	udelay(2);
	if (change_fxdiv) {
		refresh_pause();
		mask32(HW_PLLSYSEXT, 0x1ff, saved_extdiv);
		refresh_unpause();
		udelay(20000);
	}
	clear32(HW_RESETS, HW_RESETS_RSTB_DSKPLL);
	udelay(10);
	clear32(HW_PLLDSK, 0x40);
	set32(HW_RESETS, HW_RESETS_RSTB_DSKPLL);
	udelay(2);

	clear32(HW_BOOT0, 0x4000 | 0x2000);

	/* FIXME: udelay is wrong here, using longer delay to compensate */
	udelay(1500);
	refresh_pause();
	clear32(HW_CLOCKS, HW_CLOCKS_FX);
	refresh_unpause();

	/*
	 * The clock change leaves the MEM1 controller out of step, pulsing reset
	 * brings it back, the contents survive
	 * TODO: this is really sketchy
	 */
	refresh_pause();
	clear32(HW_RESETS, HW_RESETS_RSTB_MEMRSTB2);
	udelay(100);
	set32(HW_RESETS, HW_RESETS_RSTB_MEMRSTB2);
	udelay(10);
	refresh_unpause();

	DBG("switch_clocks exit: ");
	recalc_clocks();
}

static void power_arm(void)
{
	u32 in = read32(HW_GPIO1IN) & GP_POWER;

	clear32(HW_GPIO1OWNER, GP_POWER);
	clear32(HW_GPIO1DIR, GP_POWER);
	mask32(HW_GPIO1INTLVL, GP_POWER, ~in & GP_POWER);
	write32(HW_GPIO1INTFLAG, GP_POWER);
	set32(HW_GPIO1INTENABLE, GP_POWER);
	udelay(POWER_DEBOUNCE_US);
	DBG("suspend: power armed, in=%u lvl=%u flag=%u\n", in ? 1 : 0,
	    (read32(HW_GPIO1INTLVL) & GP_POWER) ? 1 : 0, (read32(HW_GPIO1INTFLAG) & GP_POWER) ? 1 : 0);
	write32(HW_GPIO1INTFLAG, GP_POWER);
}

/* Timeouts longer than one pass of the 32-bit timer (~37 minutes) are done in
 * pieces of up to 1000 seconds */
static int alarm_next(u32 *secs, u32 *ms)
{
	u32 ticks, chunk;

	if (*secs) {
		chunk = *secs > 1000 ? 1000 : *secs;

		*secs -= chunk;
		ticks = chunk * TIMER_HZ;
	}
	else if (*ms) {
		ticks = *ms * TIMER_TICKS_PER_MS;
		*ms = 0;
	}
	else
		return 0;

	/* move the alarm first: the flag is level, and clearing it while the old
	 * alarm still matches (like MINI's own periodic one) does nothing */
	write32(HW_ALARM, read32(HW_TIMER) + (ticks < 2 ? 2 : ticks));
	write32(HW_ARMIRQFLAG, IRQF_TIMER);
	return 1;
}

static u32 wait_for_wake(const struct suspend_params *p)
{
	u32 secs = p->timeout.seconds, ms = p->timeout.milliseconds;
	u32 blink = 0, last = read32(HW_TIMER), now;
	int ledon = !!(p->options & (SUSPEND_OPT_LED_ON | SUSPEND_OPT_LED_BLINK));

	if (p->wake_events & SUSPEND_WAKE_POWER)
		power_arm();
	if (p->wake_events & SUSPEND_WAKE_TIMEOUT) {
		/* interrupts are off, but the flag only shows up if it's unmasked */
		set32(HW_ARMIRQMASK, IRQF_TIMER);
		if (!alarm_next(&secs, &ms))
			return SUSPEND_WOKE_TIMEOUT;
	}

	led(ledon);
	for (;;) {
		if ((p->wake_events & SUSPEND_WAKE_POWER) &&
		    (read32(HW_GPIO1INTFLAG) & GP_POWER))
			return SUSPEND_WOKE_POWER;
		if ((p->wake_events & SUSPEND_WAKE_TIMEOUT) &&
		    (read32(HW_ARMIRQFLAG) & IRQF_TIMER)) {
			write32(HW_ARMIRQFLAG, IRQF_TIMER);
			if (!alarm_next(&secs, &ms))
				return SUSPEND_WOKE_TIMEOUT;
		}
		if (p->options & SUSPEND_OPT_LED_BLINK) {
			now = read32(HW_TIMER);
			if (now - last >= BLINK_MS * TIMER_TICKS_PER_MS) {
				last = now;
				blink ^= 1;
				led(blink);
			}
		}
		udelay(500);
	}
}

u32 suspend_enter(const struct suspend_params *p)
{
	u32 saved_resets = read32(HW_RESETS);
	u32 saved_owner = read32(HW_GPIO1OWNER);
	u32 saved_dir = read32(HW_GPIO1DIR);
	u32 saved_out = read32(HW_GPIO1OUT);
	u32 saved_enable = read32(HW_GPIO1ENABLE);
	u32 saved_gpiolvl = read32(HW_GPIO1INTLVL);
	u32 saved_gpioen = read32(HW_GPIO1INTENABLE);
	u32 saved_ifpower = read32(HW_IFPOWER);
	u32 saved_irqmask = read32(HW_ARMIRQMASK);
	u32 saved_fiq = read32(HW_ARMFIQMASK);
	u32 saved_ipcctrl;
	u32 cookie, reason;
	int downclock;

	if (!p->wake_events || (p->wake_events & ~SUSPEND_WAKE_KNOWN)) {
		DBG("suspend: bad wake events %08x\n", p->wake_events);
		return SUSPEND_WOKE_INVALID;
	}

	/*
	 * Only slow the clocks down if training has said which one is safe here, or
	 * the training itself is asking
	 */
	if (p->idle_fxdiv) {
		if (!recovery_fxdiv_valid(p->idle_fxdiv) || !recovery_load_once(p->recovery_map)) {
			DBG("suspend: bad idle divider or recovery map\n");
			return SUSPEND_WOKE_INVALID;
		}
		idle_fxdiv = p->idle_fxdiv;
		downclock = 1;
	}
	else if (p->options & SUSPEND_OPT_DOWNCLOCK) {
		if (!recovery_loaded(NULL, NULL, &idle_fxdiv)) {
			DBG("suspend: downclock asked for without a MEM1 map\n");
			return SUSPEND_WOKE_INVALID;
		}
		downclock = 1;
	}
	else
		downclock = 0;

	recovery_arm(downclock);
	suspend_fixed = 0;
	suspend_uncorrectable = 0;

	cookie = irq_kill();

	/* the PPC may have only just finished talking to the USB Gecko */
	udelay(5000);
	DBG("suspend: enter %u (events %08x, timeout %us %ums, opts %04x)\n",
	    suspend_count + 1, p->wake_events, p->timeout.seconds,
	    p->timeout.milliseconds, p->options);

	/* optionally make sure the next boot doesn't see the no-reset magic for debugging */
	if (p->options & SUSPEND_OPT_CLR_NORESET) {
		write32(0xfffff0, 0);
		dc_flushrange((void *)0xfffff0, 4);
	}

	/* take the slot LED and DC/DC regulator away from Broadway */
	clear32(HW_GPIO1OWNER, GP_SLOTLED | GP_DCDC);
	set32(HW_GPIO1DIR, GP_SLOTLED);
	set32(HW_GPIO1ENABLE, GP_SLOTLED);
	/* show the idle state already, so a solid LED doesn't blip off on the way in */
	led(!!(p->options & (SUSPEND_OPT_LED_ON | SUSPEND_OPT_LED_BLINK)));

	/* resetting Broadway raises the PI reset IRQ (??), whose handler would
	 * reset the whole system: keep it masked while Broadway is held */
	irq_disable(IRQ_PIRST);

#ifndef NDEBUG
	mem_sums(sums);
#endif

	/* Broadway must have flushed its caches before asking for this */
	powerpc_hang();
	set32(HW_AIPPROT, AIPPROT_ENAHBIOPI); /* just in case */

	/* MEM1 is final now, and still at full speed */
	recovery_save();

	set32(HW_BOOT0, 1 << 14);
	udelay(50);
	write32(HW_RESETS, IDLE_RESETS);
	udelay(50);
	DBG("suspend_enter pre-do_suspend: ");
	/* reset state */
	curPLLSYSEXT = read32(HW_PLLSYSEXT);
	curPLLSYS = read32(HW_PLLSYS);
	/* recalculate */
	recalc_clocks();
	/* always switch to FXCLK; only touch its divider if a MEM1 map makes that safe */
	change_fxdiv = downclock;
	do_suspend();
	if (!(p->options & SUSPEND_OPT_KEEP_FAN))
		clear32(HW_GPIO1OUT, GP_FAN);
	clear32(HW_GPIO1OUT, GP_DCDC);
	udelay(1000);
	DBG("suspend: idle\n");

	DBG("suspend_enter final idle: ");
	recalc_clocks();

	reason = wait_for_wake(p);

	/* wake back up */
	set32(HW_GPIO1OUT, GP_DCDC);
	udelay(250000);
	write32(HW_IFPOWER, saved_ifpower);
	udelay(2000);
	write32(HW_IOPWRCTRL, IOPWR_ALL);
	udelay(2000);
	do_resume();
	DBG("suspend_enter post-do_resume: ");
	recalc_clocks();
	udelay(2000);
	/* STM_Wakeup finishes with a hot reset; we release the blocks from
	 * reset ourselves, but keep Broadway held */
	write32(HW_RESETS, (saved_resets & ~(HW_RESETS_RSTB_CPU | HW_RESETS_SRSTB_CPU)) | (read32(HW_RESETS) & (HW_RESETS_RSTB_CPU | HW_RESETS_SRSTB_CPU)));
	udelay(2000);
	set32(HW_GPIO1OUT, GP_FAN);

	/* repair MEM1 before anything else gets to see it */
	recovery_restore(&suspend_fixed, &suspend_uncorrectable);

	/* the interrupt controller may have lost its state while powered down */
	write32(HW_ARMIRQMASK, saved_irqmask & ~IRQF_PIRST);
	write32(HW_ARMFIQMASK, saved_fiq);
	irq_set_alarm(20, 1);
	write32(HW_GPIO1INTENABLE, saved_gpioen);
	write32(HW_GPIO1INTLVL, saved_gpiolvl);
	write32(HW_GPIO1INTFLAG, GP_POWER);
	/* IPC interrupt on X1, lost along with the rest */
	saved_ipcctrl = read32(HW_IPC_ARMCTRL);
	write32(HW_IPC_ARMCTRL, 0x10);
	suspend_count++;

	(void)saved_ipcctrl;
	DBG("suspend: woke (%s), ipc ctrl was %08x\n",
	    reason == SUSPEND_WOKE_POWER ? "power button" : "timeout", saved_ipcctrl);
#ifndef NDEBUG
	mem_report();
#endif

	if (p->resume_entry)
		powerpc_upload_stub(p->resume_entry);

	write32(HW_GPIO1OUT, saved_out);
	write32(HW_GPIO1DIR, saved_dir);
	write32(HW_GPIO1ENABLE, saved_enable);
	write32(HW_GPIO1OWNER, saved_owner);

	if (p->resume_entry) {
		powerpc_reset_nodelay();
		/* FIXME */
		write32(HW_ARMIRQFLAG, IRQF_PIRST);
		irq_enable(IRQ_PIRST);
	}
	irq_restore(cookie);
	return reason;
}
