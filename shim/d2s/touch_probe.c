/* SPDX-License-Identifier: GPL-2.0-only
 * Galaxy Note 10+ (SM-N975F, d2s, Exynos 9825) touchscreen probe (MMU off).
 *
 * Controller: Samsung S6SY771 ("sec,sec_ts", reg <0x48>) on hsi2c_10 (0x104b0000)
 * Pins: gpp1-4 (SCL), gpp1-5 (SDA) on pinctrl_5@10430000 (function 2)
 * Interrupt: gpa1-0 on pinctrl_alive@15850000
 *
 * hsi2c_10 is the USI port of USI03 in PERIC0 (DT clocks 0x1fd/0x1ed =
 * DOUT_CLK_PERIC0_USI03_USI / GATE_USI03_USI). S-Boot leaves its clocks
 * gated: the controller ignored writes and read 0 (boot log). Register
 * addresses are from Samsung's exynos9820 cmucal-sfr.c, the USI v2 mode from
 * usi_v2.c (usi_3 = usi@1042101c, "i2c" = 1 << 2), USI_CON from i2c-exynos5.c.
 * As on the S8, the USI clock is taken from OSCCLK (26 MHz) so the HSI2C
 * timing below and in the kernel (S8_I2C_CLKIN) holds.
 */
#include <stdint.h>
#define NULL ((void *)0)
#include "touch_probe.h"
#include "s2mps19.h"

#define PINCTRL_PERIC0		0x10430000UL
#define GPP1_CON		(PINCTRL_PERIC0 + 0x020)
#define GPP1_DAT		(PINCTRL_PERIC0 + 0x024)
#define GPP1_PUD		(PINCTRL_PERIC0 + 0x028)

#define PINCTRL_ALIVE		0x15850000UL
#define GPA1_CON		(PINCTRL_ALIVE + 0x020)
#define GPA1_DAT		(PINCTRL_ALIVE + 0x024)
#define GPA1_PUD		(PINCTRL_ALIVE + 0x028)

/* Exynos 9820 banks: CON 4 bits, DAT 1 bit, PUD 4 bits per pin
 * (pinctrl-exynos-arm64.c exynos9810_bank_type_off/alive);
 * PUD 0 = none, 1 = pull-down, 3 = pull-up (dt-bindings samsung.h). */
#define NIB(pin)		(0xfu << ((pin) * 4))
#define PUD_DOWN(pin)		(1u << ((pin) * 4))

#define HSI2C_BASE		0x104b0000UL
#define USI_CON			(HSI2C_BASE + 0x0c4)	/* bit 0 = USI reset, active high */
#define USI_OPTION		(HSI2C_BASE + 0x0c8)

#define CMU_PERIC0		0x10400000UL
#define USI03_USER_MUX		(CMU_PERIC0 + 0x01e0)	/* PLL_CON0: MUX_SEL bit 4, 0 = OSCCLK */
#define USI03_DIV		(CMU_PERIC0 + 0x1810)	/* DIVRATIO bits 0-3 */
#define GPIO_PERIC0_PCLK	(CMU_PERIC0 + 0x2018)
#define RSTNSYNC_USI03		(CMU_PERIC0 + 0x2038)
#define SYSREG_PERIC0_PCLK	(CMU_PERIC0 + 0x2058)
#define USI03_IPCLK		(CMU_PERIC0 + 0x209c)
#define USI03_PCLK		(CMU_PERIC0 + 0x20a0)
#define GATE_ON			((1u << 21) | (1u << 20))	/* CG_VAL | MANUAL */
#define SYSREG_USI03		0x1042101cUL		/* usi_3 SW_CONF */
#define USI_V2_I2C		(1u << 2)

#define CTL			0x00
#define FIFO_CTL		0x04
#define TRAILIG_CTL		0x08
#define INT_ENABLE		0x20
#define INT_STATUS		0x24
#define FIFO_STATUS		0x30
#define TX_DATA			0x34
#define RX_DATA			0x38
#define CONF			0x40
#define AUTO_CONF		0x44
#define TIMEOUT			0x48
#define TRANS_STATUS		0x50
#define TIMING_FS1		0x60
#define TIMING_FS2		0x64
#define TIMING_FS3		0x68
#define TIMING_SLA		0x6c
#define ADDR			0x70

#define CTL_I2C_MASTER		((1u << 0) | (1u << 3))
#define CTL_RXCHON		(1u << 6)
#define CTL_TXCHON		(1u << 7)
#define CTL_SW_RST		(1u << 31)
#define CONF_AUTO_MODE		(1u << 31)
#define AUTO_READ		(1u << 16)
#define AUTO_STOP		(1u << 17)
#define AUTO_RUN		(1u << 31)
#define INT_DONE		(1u << 7)
#define INT_ERRS		(0xfu << 8)
#define RX_EMPTY		(1u << 24)
#define TX_FULL			(1u << 7)

#define TS_ADDR			0x48
#define TIMER_HZ		26000000UL
#define CLKIN			26000000u
#define SCL_HZ			400000u

static void (*kv)(const char *, uint64_t);
static void (*out)(const char *);

static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint32_t hr(unsigned o) { return rd(HSI2C_BASE + o); }
static inline void hw(unsigned o, uint32_t v) { wr(HSI2C_BASE + o, v); }

static uint64_t ticks(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static void delay_ms(unsigned ms)
{
	uint64_t end = ticks() + TIMER_HZ / 1000 * ms;
	while (ticks() < end)
		;
}

/*
 * Exynos 9820 HSI2C timing (Samsung i2c-exynos5.c exynos5_i2c_set_timing,
 * fast mode). Unlike the mainline/8895 driver the SCL-high and start-hold
 * fields are bit masks ("make to 0 from LSB"), not cycle counts. Stock
 * Android logs for this bus at 200 MHz: FS1 0x01f0ff00, FS2 0x030003e0,
 * FS3 0x00210000, which this formula reproduces; the other fields are kept
 * from those values. At 26 MHz: div 4, SCL-high 0xf0, start-hold 0xf8.
 */
static void set_timing(void)
{
	unsigned div = (CLKIN / (SCL_HZ * 15)) & 0xff;
	unsigned n = (9 * (CLKIN / 1000000)) / ((div + 1) * 10);
	unsigned tscl_h = (0xffffffffu >> n << n) & 0xff;
	unsigned tstart_hd = (0xffffffffu >> (n - 1) << (n - 1)) & 0xff;
	hw(TIMING_FS1, 0x0100ff00u | tstart_hd << 16);
	hw(TIMING_FS2, 0x03000300u | tscl_h);
	hw(TIMING_FS3, div << 16);
}

/* exynos5_i2c_reset + exynos5_i2c_init */
static void hsi2c_reset(void)
{
	hw(CTL, hr(CTL) | CTL_SW_RST);
	hw(CTL, hr(CTL) & ~CTL_SW_RST);
	set_timing();
	hw(CTL, 1u << 3);			/* HSI2C_MASTER, as Samsung */
	hw(TRAILIG_CTL, 0xffffff);
	hw(CONF, hr(CONF) | CONF_AUTO_MODE);
}

static uint32_t mast_st(void) { return hr(TRANS_STATUS) & 0xf; }

/* Detail for a failed transfer: INT, TRANS, FIFO status and SCL/SDA. */
static uint32_t fail_info(uint32_t why)
{
	kv(" FAIL why", why);
	kv("int", hr(INT_STATUS));
	kv("trans", hr(TRANS_STATUS));
	kv("fifo", hr(FIFO_STATUS));
	kv("auto", hr(AUTO_CONF));
	kv("lines", (rd(GPP1_DAT) >> 4) & 3);
	out("\n");
	return why;
}

/*
 * One message as Samsung's exynos5_i2c_xfer_msg in polling mode, with
 * samsung,stop-after-trans (STOP after every message) and
 * samsung,scl-clk-stretching (wait for master state INIT afterwards).
 */
static uint32_t msg(int read, uint8_t *buf, unsigned len)
{
	uint32_t ctl = hr(CTL) & ~(CTL_RXCHON | CTL_TXCHON);
	uint32_t ac = hr(AUTO_CONF) & ~(0xffffu | AUTO_READ | AUTO_RUN);
	hw(TIMEOUT, hr(TIMEOUT) & ~(1u << 31));
	hw(FIFO_CTL, 3 | len << 4 | len << 16);
	if (read) {
		ctl |= CTL_RXCHON;
		ac |= AUTO_READ;
	} else {
		ctl |= CTL_TXCHON;
	}
	ac |= AUTO_STOP | len;
	hw(INT_STATUS, hr(INT_STATUS));
	hw(ADDR, 7u << 24 | (TS_ADDR & 0x7f) << 10);
	hw(CTL, ctl);
	hw(INT_ENABLE, INT_DONE | INT_ERRS);
	hw(AUTO_CONF, ac);
	hw(AUTO_CONF, hr(AUTO_CONF) | AUTO_RUN);

	uint64_t end = ticks() + TIMER_HZ / 20;
	unsigned i = 0;
	if (read) {
		while (i < len && ticks() < end) {
			if (hr(INT_STATUS) & INT_ERRS)
				return fail_info(1);
			if (!(hr(FIFO_STATUS) & RX_EMPTY))
				buf[i++] = (uint8_t)hr(RX_DATA);
		}
		if (i < len)
			return fail_info(0x100 | i);
	} else {
		for (;;) {
			if (i < len && (hr(FIFO_STATUS) & 0x7f) < 64)
				hw(TX_DATA, buf[i++]);
			uint32_t s = hr(INT_STATUS);
			if (s & INT_ERRS)
				return fail_info(2);
			if (i == len && (s & INT_DONE) && (hr(FIFO_STATUS) & (1u << 8))) {
				hw(INT_STATUS, s);
				break;
			}
			if (ticks() > end)
				return fail_info(3);
		}
	}
	/* bus released: master back in INIT (scl-clk-stretching check) */
	end = ticks() + TIMER_HZ / 10;
	while (mast_st() != 1)
		if (ticks() > end)
			return fail_info(4);
	return 0;
}

static uint32_t xfer(const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
	uint32_t st = 0;
	if (wlen && (st = msg(0, (uint8_t *)w, wlen)))
		goto bad;
	if (rlen && (st = msg(1, r, rlen)))
		goto bad;
	return 0;
bad:
	hsi2c_reset();
	return st;
}

static void dump(const char *what, const uint8_t *b, unsigned n, uint32_t st)
{
	out(what);
	kv(" st", st);
	if (!st) {
		uint64_t v = 0;
		for (unsigned i = 0; i < n && i < 8; i++)
			v = v << 8 | b[i];
		kv(" data", v);
	}
	out("\n");
}

/*
 * Read-only power check, no PMIC access. SCL/SDA (gpp1-4/5) and the
 * interrupt (gpa1-0) are pulled up on the touch side; with the touch rails
 * off nothing drives them. Make the three pins inputs with the SoC's weak
 * pull-down: a powered touch side still reads 1, an unpowered one reads 0.
 * The interrupt pin is restored afterwards; the I2C pins are set up below.
 */
static void pin_check(void)
{
	uint32_t pcon = rd(GPP1_CON), ppud = rd(GPP1_PUD);
	uint32_t acon = rd(GPA1_CON), apud = rd(GPA1_PUD);
	out("PIN CHECK (read only, no PMIC)\n");
	kv("gpp1 con", pcon);
	kv("dat", rd(GPP1_DAT));
	kv("pud", ppud);
	kv("gpa1 con", acon);
	kv("dat", rd(GPA1_DAT));
	kv("pud", apud);
	out("\n");
	/* 1. as left by S-Boot */
	uint32_t d = rd(GPP1_DAT), a = rd(GPA1_DAT);
	kv("as-is scl", (d >> 4) & 1);
	kv("sda", (d >> 5) & 1);
	kv("irq", a & 1);
	out("\n");
	/* 2. inputs, no pull */
	wr(GPP1_CON, pcon & ~(NIB(4) | NIB(5)));
	wr(GPP1_PUD, ppud & ~(NIB(4) | NIB(5)));
	wr(GPA1_CON, acon & ~NIB(0));
	wr(GPA1_PUD, apud & ~NIB(0));
	delay_ms(5);
	d = rd(GPP1_DAT);
	a = rd(GPA1_DAT);
	kv("float scl", (d >> 4) & 1);
	kv("sda", (d >> 5) & 1);
	kv("irq", a & 1);
	out("\n");
	/* 3. inputs, weak pull-down: only a powered pull-up keeps them at 1 */
	wr(GPP1_PUD, (ppud & ~(NIB(4) | NIB(5))) | PUD_DOWN(4) | PUD_DOWN(5));
	wr(GPA1_PUD, (apud & ~NIB(0)) | PUD_DOWN(0));
	delay_ms(5);
	unsigned scl = 0, sda = 0, irq = 0;
	for (unsigned i = 0; i < 8; i++) {
		d = rd(GPP1_DAT);
		a = rd(GPA1_DAT);
		scl += (d >> 4) & 1;
		sda += (d >> 5) & 1;
		irq += a & 1;
		delay_ms(1);
	}
	kv("pulldown scl", scl);
	kv("sda", sda);
	kv("irq", irq);
	out(" (of 8)\n");
	if (scl == 8 && sda == 8)
		out("PIN CHECK: I2C lines held high -> touch I/O rail looks ON\n");
	else if (scl == 0 && sda == 0)
		out("PIN CHECK: I2C lines low -> touch I/O rail looks OFF\n");
	else
		out("PIN CHECK: mixed levels -> inconclusive\n");
	/* restore the interrupt pin; I2C pins are configured by the caller */
	wr(GPA1_PUD, apud);
	wr(GPA1_CON, acon);
	wr(GPP1_PUD, ppud);
}

void touch_probe(void (*kv_fn)(const char *, uint64_t), void (*out_fn)(const char *))
{
	uint8_t c, b[11];
	uint32_t st;

	kv = kv_fn;
	out = out_fn;
	out("\n--- D2S TOUCH PROBE (S6SY771 on hsi2c_10 @ 0x104b0000) ---\n");
	pin_check();
	/* The check above found the rails off on every boot so far: power them
	 * the way sec_ts_power() does, then check the pins again. */
	if (!s2mps19_touch_rails_on(kv, out))
		pin_check();

	/* 0. Clocks: ungate USI03 (bus + IP clock, reset sync), GPIO and
	 * SYSREG of PERIC0; USI03 from OSCCLK, divider 1; USI mode I2C. */
	kv("pclk", rd(USI03_PCLK));
	kv("ipclk", rd(USI03_IPCLK));
	kv("mux", rd(USI03_USER_MUX));
	kv("div", rd(USI03_DIV));
	kv("sw_conf", rd(SYSREG_USI03));
	out("\n");
	wr(GPIO_PERIC0_PCLK, rd(GPIO_PERIC0_PCLK) | GATE_ON);
	wr(SYSREG_PERIC0_PCLK, rd(SYSREG_PERIC0_PCLK) | GATE_ON);
	wr(RSTNSYNC_USI03, rd(RSTNSYNC_USI03) | GATE_ON);
	wr(USI03_PCLK, rd(USI03_PCLK) | GATE_ON);
	wr(USI03_IPCLK, rd(USI03_IPCLK) | GATE_ON);
	wr(USI03_USER_MUX, rd(USI03_USER_MUX) & ~(1u << 4));
	wr(USI03_DIV, rd(USI03_DIV) & ~0xfu);
	delay_ms(1);
	wr(SYSREG_USI03, USI_V2_I2C);
	kv("pclk", rd(USI03_PCLK));
	kv("mux", rd(USI03_USER_MUX));
	kv("div", rd(USI03_DIV));
	kv("sw_conf", rd(SYSREG_USI03));
	out("\n");

	/* 1. Setup gpp1 pins: pin 4 (SCL) and pin 5 (SDA) -> Function 2 (hsi2c10_bus), no pull */
	uint32_t gpp1_con = rd(GPP1_CON);
	gpp1_con &= ~(0xffu << 16);
	gpp1_con |= (0x22u << 16);
	wr(GPP1_CON, gpp1_con);
	wr(GPP1_PUD, rd(GPP1_PUD) & ~(NIB(4) | NIB(5)));	/* no pull (4-bit fields) */
	kv("gpp1_con", rd(GPP1_CON));

	/* 2. Release the USI reset (i2c-exynos5.c exynos_usi_init) */
	kv("usi_con", rd(USI_CON));
	wr(USI_CON, 0);
	kv("usi_con", rd(USI_CON));

	/* 3. Check GPA1-0 IRQ line level */
	kv("gpa1_dat", rd(GPA1_DAT) & 1u);

	/* 4. Reset HSI2C controller */
	hsi2c_reset();
	kv("hsi2c_ctl", hr(CTL));
	kv("conf", hr(CONF));
	kv("fs1", hr(TIMING_FS1));
	kv("fs2", hr(TIMING_FS2));
	kv("fs3", hr(TIMING_FS3));
	kv("trans", hr(TRANS_STATUS));
	out("\n");

	/* 5. Probe Touch IC */
	delay_ms(10);
	c = 0x55;	/* BOOT_STATUS */
	st = xfer(&c, 1, b, 1);
	dump("boot_status", b, 1, st);

	c = 0x52;	/* READ_ID: Android reports 53 45 37 71 00 */
	st = xfer(&c, 1, b, 5);
	dump("device_id", b, 5, st);

	c = 0xaf;	/* READ_TS_STATUS: Android reports 00 02 01 00 */
	st = xfer(&c, 1, b, 4);
	dump("ts_status", b, 4, st);

	/* Send TOUCH_FUNCTION and SENSE_ON */
	uint8_t func[3] = {0x30, 0x01, 0x00};
	st = xfer(func, 3, NULL, 0);
	kv("func_st", st);

	uint8_t sense = 0x10;
	st = xfer(&sense, 1, NULL, 0);
	kv("sense_st", st);

	out("--- TOUCH PROBE DONE ---\n\n");
}

/*
 * Read-only MAX77705 fuel gauge & charger probe via GPIO bit-bang I2C on
 * hsi2c_45's own pins (pinctrl@15C30000: SCL gpm12-0 +0x180, SDA gpm13-0 +0x1A0).
 * Safe open-drain sequence adapted from ios-b1lte B2LBattery.h (BSD-2-Clause):
 * only START + addr+W + reg + repeated START + addr+R + read + STOP; never
 * sends a data byte, checks released lines high before every edge, aborts and
 * releases both lines immediately if the bus is held.
 */
#define PINCTRL_CMGP		0x15C30000UL
#define BATT_SCL_OFF		0x180u
#define BATT_SDA_OFF		0x1A0u
#define MAX77705_FG_ADDR	0x36u
#define MAX77705_CHG_ADDR	0x69u
#define MAX77705_TOP_ADDR	0x66u

static int bb_stuck;

static void delay_us(unsigned us)
{
	uint64_t end = ticks() + ((TIMER_HZ + 999999UL) / 1000000UL) * us;
	while (ticks() < end)
		;
}

static void bb_mode(unsigned off, unsigned low)
{
	uint32_t con = rd(PINCTRL_CMGP + off);
	wr(PINCTRL_CMGP + off, (con & ~0xfu) | low);
	__asm__ volatile("dsb sy" ::: "memory");
	delay_us(5);
}

static int bb_high(unsigned off)
{
	return (rd(PINCTRL_CMGP + off + 4) & 1u) != 0;
}

static void bb_scl_rel(void)
{
	bb_mode(BATT_SCL_OFF, 0);
	for (unsigned i = 0; i < 1000 && !bb_high(BATT_SCL_OFF); ++i)
		delay_us(1);
	if (!bb_high(BATT_SCL_OFF))
		bb_stuck = 1;
}

static int bb_start(void)
{
	bb_mode(BATT_SDA_OFF, 0);
	bb_scl_rel();
	if (!bb_high(BATT_SDA_OFF))
		bb_stuck = 1;
	if (bb_stuck)
		return 0;
	uint32_t con = rd(PINCTRL_CMGP + BATT_SDA_OFF);
	wr(PINCTRL_CMGP + BATT_SDA_OFF, (con & ~0xfu) | 1u);
	__asm__ volatile("dsb sy" ::: "memory");
	int seen = bb_high(BATT_SCL_OFF);
	delay_us(5);
	if (!seen || !bb_high(BATT_SCL_OFF)) {
		bb_stuck = 1;
		return 0;
	}
	bb_mode(BATT_SCL_OFF, 1);
	return 1;
}

static int bb_put(uint8_t v)
{
	for (int i = 7; i >= 0; --i) {
		int one = (v >> i) & 1;
		bb_mode(BATT_SDA_OFF, one ? 0 : 1);
		bb_scl_rel();
		if (one && !bb_high(BATT_SDA_OFF))
			bb_stuck = 1;
		if (bb_stuck)
			return 0;
		bb_mode(BATT_SCL_OFF, 1);
	}
	bb_mode(BATT_SDA_OFF, 0);
	bb_scl_rel();
	if (bb_stuck)
		return 0;
	int ack = !bb_high(BATT_SDA_OFF);
	bb_mode(BATT_SCL_OFF, 1);
	return ack;
}

static uint8_t bb_get(int more)
{
	uint8_t v = 0;
	bb_mode(BATT_SDA_OFF, 0);
	for (unsigned i = 0; i < 8; ++i) {
		bb_scl_rel();
		if (bb_stuck)
			return 0;
		v = (uint8_t)((v << 1) | bb_high(BATT_SDA_OFF));
		bb_mode(BATT_SCL_OFF, 1);
	}
	bb_mode(BATT_SDA_OFF, more ? 1 : 0);
	bb_scl_rel();
	if (bb_stuck)
		return 0;
	bb_mode(BATT_SCL_OFF, 1);
	return v;
}

static int bb_read_reg(uint8_t addr, uint8_t reg, unsigned len, uint16_t *out_val)
{
	int ok = bb_start() && bb_put((uint8_t)(addr << 1)) && bb_put(reg) &&
	    bb_start() && bb_put((uint8_t)((addr << 1) | 1));
	uint16_t v = 0;
	for (unsigned i = 0; ok && i < len; ++i) {
		v |= (uint16_t)((uint16_t)bb_get(i + 1 < len) << (8 * i));
		ok = !bb_stuck;
	}
	if (!bb_stuck) {
		bb_mode(BATT_SDA_OFF, 1);
		bb_scl_rel();
		bb_mode(BATT_SDA_OFF, 0);
		if (!bb_high(BATT_SDA_OFF))
			bb_stuck = 1;
	}
	if (bb_stuck) {
		bb_mode(BATT_SDA_OFF, 0);
		bb_mode(BATT_SCL_OFF, 0);
		return -2;
	}
	if (!ok)
		return -1;
	*out_val = v;
	return 0;
}

void battery_probe(void (*kv_fn)(const char *, uint64_t), void (*out_fn)(const char *))
{
	kv = kv_fn;
	out = out_fn;
	out("\n--- D2S BATTERY BIT-BANG I2C PROBE (MAX77705 gpm12/13) ---\n");

	uint32_t scl_con = rd(PINCTRL_CMGP + BATT_SCL_OFF);
	uint32_t scl_dat = rd(PINCTRL_CMGP + BATT_SCL_OFF + 4);
	uint32_t sda_con = rd(PINCTRL_CMGP + BATT_SDA_OFF);
	uint32_t sda_dat = rd(PINCTRL_CMGP + BATT_SDA_OFF + 4);
	kv("gpm12_con", scl_con);
	kv("gpm13_con", sda_con);
	out("\n");

	bb_stuck = 0;
	bb_mode(BATT_SDA_OFF, 0);
	bb_mode(BATT_SCL_OFF, 0);
	if (!bb_high(BATT_SCL_OFF) || !bb_high(BATT_SDA_OFF)) {
		out("BATTERY PROBE: bus held low, aborting safely\n");
		return;
	}
	wr(PINCTRL_CMGP + BATT_SCL_OFF + 4, scl_dat & ~1u);
	wr(PINCTRL_CMGP + BATT_SDA_OFF + 4, sda_dat & ~1u);
	__asm__ volatile("dsb sy" ::: "memory");

	uint16_t id = 0, soc = 0, vcell = 0, avg = 0, int_ok = 0, dtls1 = 0;
	int st;

	st = bb_read_reg(MAX77705_TOP_ADDR, 0x00, 1, &id);
	kv("pmic_id", st == 0 ? id : (uint64_t)(0xdead0000u | (unsigned)(-st)));

	st = bb_read_reg(MAX77705_FG_ADDR, 0x06, 2, &soc);
	if (st == 0) {
		unsigned pct = (unsigned)soc * 100u / 256u / 100u;
		kv("BAT_PERCENT", pct > 100 ? 100 : pct);
		kv("raw_soc", soc);
	} else {
		kv("soc_err", (uint64_t)(-st));
	}

	st = bb_read_reg(MAX77705_FG_ADDR, 0x09, 2, &vcell);
	if (st == 0)
		kv("BAT_mV", (unsigned)vcell * 5u / 64u);

	st = bb_read_reg(MAX77705_FG_ADDR, 0x0b, 2, &avg);
	if (st == 0)
		kv("BAT_avg_raw", avg);
	out("\n");

	st = bb_read_reg(MAX77705_CHG_ADDR, 0xb2, 1, &int_ok);
	if (st == 0) {
		kv("chg_int_ok", int_ok);
		kv("USB_CABLE", (int_ok & 0x60u) != 0);
	}
	st = bb_read_reg(MAX77705_CHG_ADDR, 0xb4, 1, &dtls1);
	if (st == 0)
		kv("chg_state", dtls1 & 0x0fu);
	out("\n");

	/* Restore exact original pin mux/latch if bus was not stuck */
	if (!bb_stuck) {
		if ((scl_con & 0xfu) == 1u)
			wr(PINCTRL_CMGP + BATT_SCL_OFF + 4, scl_dat);
		if ((sda_con & 0xfu) == 1u)
			wr(PINCTRL_CMGP + BATT_SDA_OFF + 4, sda_dat);
		wr(PINCTRL_CMGP + BATT_SCL_OFF, scl_con);
		wr(PINCTRL_CMGP + BATT_SDA_OFF, sda_con);
		__asm__ volatile("dsb sy" ::: "memory");
	}
	out("--- BATTERY PROBE DONE ---\n\n");
}
