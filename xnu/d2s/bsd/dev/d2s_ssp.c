/*
 * Galaxy Note 10+ (d2s, Exynos 9825) BCM4775B1 ("ssp,BCM4773") sensor hub
 * over SPI17 (0x10970000, USI16 @ 0x10821048).
 * Ported from Jesvi-iOS redwood_ssp.c with Note 10+ DT & Exynos 9825 SFRs.
 * SPDX-License-Identifier: APSL-2.0
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "d2s_bcm_shub.h"
#include "d2s_exynos_spi.h"
#include "d2s_sensors.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void d2s_orientation_set(int val);
extern uint8_t *b2l_ssp_fw;
extern size_t b2l_ssp_fw_len;
extern volatile int b2l_ssp_fw_state;
extern void b2l_ssp_fw_release(void);

#define say d2s_dsay

/* ---- Exynos 9825 / Note 10+ physical addresses (cmucal-sfr.c + d2s DT) ---- */

#define CMU_TOP_PA              0x1A240000UL
#define  TOP_PERIC1_IP_MUX      0x10C4u
#define  TOP_PERIC1_IP_DIV      0x18B0u
#define  TOP_PERIC1_BUS_GATE    0x20C4u
#define  TOP_PERIC1_IP_GATE     0x20C8u

#define CMU_PERIC1_PA           0x10800000UL
#define  USI16_USER_MUX         0x02A0u  /* bit 4: 1=CLKCMU_PERIC1_IP, 0=OSCCLK(26MHz) */
#define  USI16_DIV              0x1830u
#define  PERIC1_GPIO_PCLK       0x2030u
#define  USI16_GATE_RST         0x2080u
#define  PERIC1_SYSREG_PCLK     0x2094u
#define  USI16_GATE_IPCLK       0x2108u
#define  USI16_GATE_PCLK        0x210Cu
#define  USI16_QCH              0x3070u

#define SPI17_PA                0x10970000UL
#define USI16_MODE_PA           0x10821048UL

#define PIN_ALIVE_PA            0x15850000UL
#define PIN_PERI0_PA            0x10430000UL
#define PIN_PERIC1_PA           0x10830000UL

#define BANK_GPA1               0x020u   /* ALIVE */
#define  PIN_HOST_REQ           7u       /* gpa1-7: input, pull-down */
#define BANK_GPA4               0x080u   /* ALIVE */
#define  PIN_SHUB_INT           0u       /* gpa4-0: unused */
#define BANK_GPG0               0x080u   /* PERI0 */
#define  PIN_NSTDBY             2u       /* gpg0-2: ssp-gps-pwr-en, output */
#define BANK_GPG2               0x0C0u   /* PERI0 */
#define  PIN_AP_SLEEP           4u       /* gpg2-4: ssp-batch-wake-irq, output */
#define BANK_GPG4               0x0E0u   /* PERI0 */
#define  PIN_MCU_REQ            1u       /* gpg4-1: output */
#define  PIN_MCU_RESP           2u       /* gpg4-2: input */
#define BANK_GPH0               0x0E0u   /* PERIC1: gph0-0..3 = SPI17 (6/7 = audio) */

#define PIN_CON                 0x00u
#define PIN_DAT                 0x04u
#define PIN_PUD                 0x08u
#define PIN_DRV                 0x0Cu

#define GPIO_FUNC_INPUT         0u
#define GPIO_FUNC_OUTPUT        1u
#define GPIO_PULL_NONE          0u
#define GPIO_PULL_DOWN          1u

#define GATE_MANUAL             (1u << 20)
#define GATE_ON                 (1u << 21)

/* Note 10+ DT constants (d2s_merged.dts BCM4773@0) */
#define ACC_POSITION            6
#define MAG_POSITION            7
#define AP_TYPE                 2
#define GLASS_TYPE              0
static const uint8_t mag_pdc[27] = {
	0x2a, 0x54, 0xe0, 0x1c, 0x6b, 0x8a, 0x00, 0x6a, 0xd4,
	0x36, 0xbe, 0x5f, 0x02, 0x66, 0x03, 0x59, 0xfe, 0xf7,
	0x61, 0xdc, 0xb7, 0xff, 0x08, 0xd0, 0x0f, 0x51, 0x9e,
};

#define SSP_AP_INFORMATION      0xB6
#define SSP_GLASS_TYPE          0xEC
#define SSP_MAG_STATIC_MATRIX   0xFD
#define PATCH_ENTRY             0x00800161u

#define HELLO_POLLS             100
#define NSTDBY_LOW_MS           20
#define AFTER_POWER_MS          50
#define AUTOBAUD_BYTES          36
#define AUTOBAUD_MS             100
#define SYNC_TRIES              6
#define SYNC_EVERY_MS           100
#define AUTOBAUD_TRIES          5
#define VERSION_MS              250
#define VERSION_TRIES           5
#define RELIABLE_MS             500
#define RELIABLE_TRIES          10
#define START_MS                40
#define SSP_MS                  400
#define INIT_DONE_MS            1000
#define ACK_EVERY               100

static struct d2s_exynos_spi bus = {
	.name = "d2s-shub-spi",
	.regs_pa = SPI17_PA,
	.usi_mode_pa = USI16_MODE_PA,
	.cmu_pa = CMU_PERIC1_PA,
	.cmu_size = 0x4000,
	.gates = { USI16_GATE_RST, USI16_GATE_IPCLK, USI16_GATE_PCLK },
	.ngates = 3,
	.qch = USI16_QCH,
	.div = USI16_DIV,
	.mux = USI16_USER_MUX,
	.div_ratio = 15,
	.use_oscclk = 0,
	.ipclk_mhz = 200,
	.fifo_bytes = 64,
	.mode = 3,
};

static vm_offset_t cmu_top, cmu_peric1;
static volatile uint8_t *pin_alive, *pin_peri0, *pin_peric1;
static volatile uint8_t *gpa1, *gpa4, *gpg0, *gpg2, *gpg4, *gph0;

static uint32_t steps, keep = 1, log_frames, div_ratio = 15, use_osc = 0, ap_rev = 1;
static uint32_t want_sensors = 0x2b3, period_ms = 50, req_rpc = SHUB_RPC_SENSOR_REQ, req_len = 1;
static uint32_t light_ms = 250;
static volatile bool powered;
static const char *state = "off";

static LCK_GRP_DECLARE(shub_lck_grp, "d2s_ssp");
static LCK_MTX_DECLARE(shub_lock, &shub_lck_grp);
static LCK_SPIN_DECLARE(pin_lock, &shub_lck_grp);

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb oshst" ::: "memory");
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
deadline_ms(uint32_t ms)
{
	uint64_t interval;

	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &interval);
	return mach_absolute_time() + interval;
}

static uint64_t
now_ns(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* ---- Locked per-pin GPIO helpers (shared banks stay intact) ---- */

static uint32_t
gpio_get(volatile uint8_t *bank, unsigned pin)
{
	return (*(volatile uint32_t *)(bank + PIN_DAT) >> pin) & 1u;
}

static void
gpio_rmw(volatile uint8_t *bank, uint32_t reg, uint32_t mask, uint32_t val)
{
	lck_spin_lock(&pin_lock);
	uint32_t cur = *(volatile uint32_t *)(bank + reg);
	*(volatile uint32_t *)(bank + reg) = (cur & ~mask) | (val & mask);
	__asm__ volatile("dsb oshst" ::: "memory");
	lck_spin_unlock(&pin_lock);
}

static void
gpio_func(volatile uint8_t *bank, unsigned pin, uint32_t fn)
{
	uint32_t sh = pin * 4u;
	gpio_rmw(bank, PIN_CON, 0xfu << sh, fn << sh);
}

static void
gpio_pull(volatile uint8_t *bank, unsigned pin, uint32_t pud)
{
	uint32_t sh = pin * 4u;
	gpio_rmw(bank, PIN_PUD, 0xfu << sh, pud << sh);
}

static void
gpio_drv(volatile uint8_t *bank, unsigned pin, uint32_t drv)
{
	uint32_t sh = pin * 4u;
	gpio_rmw(bank, PIN_DRV, 0xfu << sh, drv << sh);
}

static void
gpio_set(volatile uint8_t *bank, unsigned pin, bool high)
{
	lck_spin_lock(&pin_lock);
	uint32_t dat = *(volatile uint32_t *)(bank + PIN_DAT);
	uint32_t con = *(volatile uint32_t *)(bank + PIN_CON);
	uint32_t sh = pin * 4u;
	if (high) {
		dat |= (1u << pin);
	} else {
		dat &= ~(1u << pin);
	}
	*(volatile uint32_t *)(bank + PIN_DAT) = dat;
	*(volatile uint32_t *)(bank + PIN_CON) = (con & ~(0xfu << sh)) | (GPIO_FUNC_OUTPUT << sh);
	__asm__ volatile("dsb oshst" ::: "memory");
	lck_spin_unlock(&pin_lock);
}

static uint32_t
pin_con(volatile uint8_t *bank, unsigned pin)
{
	return (*(volatile uint32_t *)(bank + PIN_CON) >> (4u * pin)) & 0xfu;
}

static bool host_req(void) { return gpio_get(gpa1, PIN_HOST_REQ) != 0; }
static bool mcu_resp(void) { return gpio_get(gpg4, PIN_MCU_RESP) != 0; }
static void mcu_req(bool high) { gpio_set(gpg4, PIN_MCU_REQ, high); }

static void
look_pins(const char *when)
{
	say("shub[%s]: gph0(0..3) CON=%08x PUD=%08x | MCU_REQ gpg4-1 fn%x=%u MCU_RESP gpg4-2 fn%x=%u\n",
	    when, *(volatile uint32_t *)(gph0 + PIN_CON), *(volatile uint32_t *)(gph0 + PIN_PUD),
	    pin_con(gpg4, PIN_MCU_REQ), gpio_get(gpg4, PIN_MCU_REQ),
	    pin_con(gpg4, PIN_MCU_RESP), gpio_get(gpg4, PIN_MCU_RESP));
	say("shub[%s]: HOST_REQ gpa1-7 fn%x=%u AP_SLEEP gpg2-4 fn%x=%u NSTDBY gpg0-2 fn%x=%u SHUB_INT gpa4-0 fn%x=%u\n",
	    when, pin_con(gpa1, PIN_HOST_REQ), gpio_get(gpa1, PIN_HOST_REQ),
	    pin_con(gpg2, PIN_AP_SLEEP), gpio_get(gpg2, PIN_AP_SLEEP),
	    pin_con(gpg0, PIN_NSTDBY), gpio_get(gpg0, PIN_NSTDBY),
	    pin_con(gpa4, PIN_SHUB_INT), gpio_get(gpa4, PIN_SHUB_INT));
}

static void
pins_spi(void)
{
	for (unsigned p = 0; p < 4; p++) {
		gpio_pull(gph0, p, GPIO_PULL_NONE);
		gpio_drv(gph0, p, 3);
		gpio_func(gph0, p, 2);
	}
}

/* ---- Step 1: read-only inspect ---- */

static bool
gate_open(uint32_t g)
{
	return !(g & GATE_MANUAL) || (g & GATE_ON);
}

static bool
look(void)
{
	uint32_t g_bus = rd(cmu_top, TOP_PERIC1_BUS_GATE);
	uint32_t g_ip = rd(cmu_top, TOP_PERIC1_IP_GATE);

	say("shub: 1: CMU_TOP PERIC1_BUS=%08x PERIC1_IP mux=%08x div=%08x gate=%08x\n",
	    g_bus, rd(cmu_top, TOP_PERIC1_IP_MUX), rd(cmu_top, TOP_PERIC1_IP_DIV), g_ip);
	if (!gate_open(g_bus) || !gate_open(g_ip)) {
		say("shub: 1: CMU_TOP PERIC1 gate closed, stopping\n");
		return false;
	}
	/* Open PERIC1 GPIO/SYSREG pclk if manual-gated */
	if (!gate_open(rd(cmu_peric1, PERIC1_GPIO_PCLK))) {
		wr(cmu_peric1, PERIC1_GPIO_PCLK, rd(cmu_peric1, PERIC1_GPIO_PCLK) | GATE_MANUAL | GATE_ON);
	}
	if (!gate_open(rd(cmu_peric1, PERIC1_SYSREG_PCLK))) {
		wr(cmu_peric1, PERIC1_SYSREG_PCLK, rd(cmu_peric1, PERIC1_SYSREG_PCLK) | GATE_MANUAL | GATE_ON);
	}
	bus.use_oscclk = use_osc ? 1 : 0;
	bus.div_ratio = div_ratio;
	bus.ipclk_mhz = ((rd(cmu_peric1, USI16_USER_MUX) >> 4) & 1) ? 200 : 26;
	if (!d2s_exynos_spi_map(&bus, say)) {
		return false;
	}
	look_pins("1");
	return true;
}

/* ---- Step 2: power & SPI ---- */

static void
power_off(const char *why)
{
	if (!powered) {
		return;
	}
	gpio_set(gpg0, PIN_NSTDBY, false);
	mcu_req(false);
	powered = false;
	state = "off";
	say("shub: NSTDBY low: %s\n", why);
}

static bool
power_on(void)
{
	bus.use_oscclk = use_osc ? 1 : 0;
	bus.div_ratio = div_ratio;
	d2s_exynos_spi_power(&bus);
	pins_spi();
	d2s_exynos_spi_reset(&bus);
	say("shub: 2: SPI17 mux=%08x div=%08x (%u MHz IP, SCLK=%u kHz) USI_MODE=%x\n",
	    rd(cmu_peric1, USI16_USER_MUX), rd(cmu_peric1, USI16_DIV),
	    bus.ipclk_mhz / ((rd(cmu_peric1, USI16_DIV) & 0xfu) + 1),
	    bus.ipclk_mhz * 1000u / 4u / ((rd(cmu_peric1, USI16_DIV) & 0xfu) + 1),
	    *(volatile uint32_t *)bus.usi);

	gpio_pull(gpg4, PIN_MCU_RESP, GPIO_PULL_NONE);
	gpio_func(gpg4, PIN_MCU_RESP, GPIO_FUNC_INPUT);
	gpio_drv(gpg4, PIN_MCU_REQ, 3);
	gpio_pull(gpg4, PIN_MCU_REQ, GPIO_PULL_NONE);
	mcu_req(false);

	gpio_pull(gpa1, PIN_HOST_REQ, GPIO_PULL_DOWN);
	gpio_func(gpa1, PIN_HOST_REQ, GPIO_FUNC_INPUT);

	gpio_pull(gpg2, PIN_AP_SLEEP, GPIO_PULL_NONE);
	gpio_set(gpg2, PIN_AP_SLEEP, true);

	gpio_pull(gpg0, PIN_NSTDBY, GPIO_PULL_DOWN);
	gpio_drv(gpg0, PIN_NSTDBY, 3);
	gpio_set(gpg0, PIN_NSTDBY, false);
	powered = true;
	state = "powered";
	sleep_ms(NSTDBY_LOW_MS);
	gpio_set(gpg0, PIN_NSTDBY, true);
	sleep_ms(AFTER_POWER_MS);
	look_pins("2");
	return true;
}

/* ---- SSI + Transport ---- */

static uint8_t txf[SHUB_SSI_FRAME + 8], rxf[SHUB_SSI_FRAME + 8];
static struct shub_tl_rx tlrx;
static uint8_t last_status;
static uint32_t frames_logged, hello_fails, spi_errors, fc_retries;
static uint64_t bytes_in, bytes_out;
static uint32_t no_hello = 1;

static void handle_packet(const uint8_t *raw, size_t len);
static bool pay_ack(void);

static void
log_frame(const char *dir, const uint8_t *p, size_t n)
{
	char line[3 * 24 + 1];
	size_t k = 0;

	if (frames_logged >= 40 && log_frames == 0) {
		return;
	}
	frames_logged++;
	for (size_t i = 0; i < n && i < 24; i++) {
		k += (size_t)snprintf(line + k, sizeof(line) - k, "%02x ", p[i]);
	}
	line[k] = 0;
	say("shub: spi %s %zu: %s%s\n", dir, n, line, n > 24 ? "..." : "");
}

static bool
xfer(uint32_t len)
{
	uint32_t e;

	d2s_exynos_spi_select(&bus, true);
	e = d2s_exynos_spi_transfer(&bus, txf, rxf, len);
	d2s_exynos_spi_select(&bus, false);
	if (e != 0) {
		spi_errors++;
		return false;
	}
	return true;
}

static void
feed(const uint8_t *p, size_t n)
{
	bytes_in += n;
	for (size_t i = 0; i < n; i++) {
		if (shub_tl_byte(&tlrx, p[i]) == SHUB_TL_PACKET) {
			handle_packet(tlrx.buf, tlrx.len);
		}
	}
}

static bool
hello(void)
{
	mcu_req(true);
	if (no_hello) {
		delay(1000);
		return true;
	}
	for (int count = 0; !mcu_resp(); count++) {
		if (count > HELLO_POLLS) {
			mcu_req(false);
			hello_fails++;
			return false;
		}
		sleep_ms(1);
		if (count % 20 == 19) {
			mcu_req(false);
			delay(1000);
			mcu_req(true);
			delay(1000);
		}
	}
	return true;
}

static bool
ssi_rx(void)
{
	uint16_t len, len2;

	memset(txf, 0, 3);
	txf[0] = SHUB_SSI_RX;
	if (!xfer(3)) {
		return false;
	}
	last_status = rxf[0];
	len = shub_le16(rxf + 1);
	if (len == 0) {
		len = 254;
	}
	if (len > SHUB_SSI_FRAME - 3) {
		len = SHUB_SSI_FRAME - 3;
	}
	memset(txf, 0, (size_t)len + 3);
	txf[0] = SHUB_SSI_RX;
	if (!xfer((uint32_t)len + 3)) {
		return false;
	}
	last_status = rxf[0];
	len2 = shub_le16(rxf + 1);
	if (len2 < len) {
		len = len2;
	}
	log_frame("rx", rxf, (size_t)len + 3);
	feed(rxf + 3, len);
	return true;
}

static bool
ssi_tx(const uint8_t *p, size_t m)
{
	uint8_t pending[SHUB_SSI_PAYLOAD];
	size_t left = m;

	if (m > sizeof(pending)) {
		return false;
	}
	memcpy(pending, p, m);
	if (shub_ssi_room(last_status) != 0 && m > shub_ssi_room(last_status)) {
		delay(1000);
	}
	for (int tries = 0; tries < 3 && left > 0; tries++) {
		uint16_t nread, taken;

		txf[0] = SHUB_SSI_TX;
		txf[1] = (uint8_t)left;
		txf[2] = (uint8_t)(left >> 8);
		memcpy(txf + 3, pending, left);
		txf[3 + left] = 0;
		txf[4 + left] = 0;
		if (!xfer((uint32_t)left + 5)) {
			return false;
		}
		last_status = rxf[0];
		nread = shub_le16(rxf + 1);
		taken = shub_le16(rxf + 3 + left);
		log_frame("tx", txf, (size_t)left + 5);
		if (nread > 0 && nread <= left) {
			log_frame("rx+", rxf, (size_t)nread + 3);
			feed(rxf + 3, nread);
		}
		if (taken >= left) {
			bytes_out += left;
			return true;
		}
		bytes_out += taken;
		fc_retries++;
		memmove(pending, pending + taken, left - taken);
		left -= taken;
		delay(1000);
	}
	return left == 0;
}

static bool
exchange(const uint8_t *p, size_t n)
{
	bool ok = true;
	int frames = 0;

	if (n == 0 && !host_req()) {
		return true;
	}
	if (!hello()) {
		return false;
	}
	while (ok && host_req() && frames++ < 64) {
		ok = ssi_rx() && pay_ack();
	}
	for (size_t at = 0; ok && at < n;) {
		size_t chunk = n - at > SHUB_SSI_PAYLOAD - 8 ? SHUB_SSI_PAYLOAD - 8 : n - at;

		ok = ssi_tx(p + at, chunk) && pay_ack();
		at += chunk;
		while (ok && host_req() && frames++ < 64) {
			ok = ssi_rx() && pay_ack();
		}
	}
	mcu_req(false);
	return ok;
}

static uint32_t idle_us = 500;

static void
pump(uint32_t ms, bool (*done)(void))
{
	uint64_t deadline = deadline_ms(ms);

	do {
		if (done != NULL && done()) {
			return;
		}
		if (host_req()) {
			(void)exchange(NULL, 0);
		} else if (idle_us >= 1000) {
			delay_for_interval(idle_us, NSEC_PER_USEC);
		} else {
			delay(idle_us);
		}
	} while (mach_absolute_time() < deadline);
}

static struct {
	uint8_t tx_seq, tx_rel;
	uint8_t rx_seq, rx_rel;
	bool rx_rel_any;
	uint32_t unacked;
	uint8_t rel_acked;
	bool rel_ack_seen, rel_nacked;
	bool synced;
	uint32_t packets, bad, internal, dup, out_of_order, rpcs, unknown_rpcs;
} tl;

static struct {
	bool seen;
	uint32_t asic, rom, patch;
} hubver;

static uint8_t sbuf[2 * SHUB_TL_MAX + 64];

static bool
send_packet(uint16_t flags, const uint8_t *payload, uint16_t size, bool reliable)
{
	struct shub_pkt p = { .seq = tl.tx_seq, .flags = flags, .payload = payload, .size = size };
	size_t n;

	if (!(flags & SHUB_F_INTERNAL)) {
		if (tl.unacked > 0) {
			p.flags |= SHUB_F_ACK;
			p.detail[0] = tl.rx_seq;
			tl.unacked = 0;
		}
		if (reliable) {
			p.flags |= SHUB_F_RELIABLE;
			p.detail[1] = tl.tx_rel;
		}
	}
	n = shub_tl_build(sbuf, sizeof(sbuf), &p);
	if (n == 0) {
		return false;
	}
	tl.tx_seq++;
	return exchange(sbuf, n);
}

static bool
pay_ack(void)
{
	if (tl.unacked < ACK_EVERY) {
		return true;
	}
	return send_packet(0, NULL, 0, false);
}

static void
send_ack(uint16_t flag, uint8_t rel)
{
	struct shub_pkt p = { .seq = tl.tx_seq, .flags = SHUB_F_ACK | flag, .payload = NULL, .size = 0 };
	size_t n;

	p.detail[0] = tl.rx_seq;
	tl.unacked = 0;
	if (flag == SHUB_F_RELIABLE_ACK) {
		p.detail[2] = rel;
	} else if (flag == SHUB_F_RELIABLE_NACK) {
		p.detail[3] = rel;
	}
	n = shub_tl_build(sbuf, sizeof(sbuf), &p);
	if (n != 0) {
		tl.tx_seq++;
		(void)ssi_tx(sbuf, n);
	}
}

static struct shub_ssp_rx ssprx;
static void ssp_stream(void);
static void deliver_rpcs(const uint8_t *p, size_t n);

static void
handle_packet(const uint8_t *raw, size_t len)
{
	struct shub_pkt p;
	int r = shub_tl_parse(raw, len, &p);

	if (r != SHUB_TL_OK) {
		tl.bad++;
		return;
	}
	tl.packets++;
	if (p.flags & SHUB_F_RELIABLE_ACK) {
		tl.rel_acked = p.detail[2];
		tl.rel_ack_seen = true;
	}
	if (p.flags & SHUB_F_RELIABLE_NACK) {
		tl.rel_nacked = true;
	}
	if (p.flags & SHUB_F_INTERNAL) {
		tl.internal++;
		if (p.size >= 2 && p.payload[0] == SHUB_TLI_SEQ_RESPONSE) {
			tl.tx_seq = p.size >= 6 ? p.payload[5] : 0;
			tl.tx_rel = p.size >= 7 ? p.payload[6] : 0;
			tl.rx_rel = p.size >= 5 ? p.payload[4] : 0;
			tl.rx_rel_any = false;
			tl.synced = true;
		}
		return;
	}
	if (!(p.flags & SHUB_F_IGNORE_SEQID)) {
		tl.rx_seq = p.seq;
	}
	if (p.flags & SHUB_F_RELIABLE) {
		uint8_t rel = p.detail[1];
		if (tl.rx_rel_any && rel == tl.rx_rel) {
			tl.dup++;
			send_ack(SHUB_F_RELIABLE_ACK, rel);
			return;
		}
		if (tl.rx_rel_any && rel != (uint8_t)(tl.rx_rel + 1)) {
			tl.out_of_order++;
			send_ack(SHUB_F_RELIABLE_NACK, tl.rx_rel);
			return;
		}
		tl.rx_rel = rel;
		tl.rx_rel_any = true;
		send_ack(SHUB_F_RELIABLE_ACK, rel);
	} else if (p.size > 0 && ++tl.unacked >= ACK_EVERY) {
		send_ack(0, 0);
	}
	if (p.size > 0) {
		deliver_rpcs(p.payload, p.size);
	}
}

static bool synced(void) { return tl.synced; }

static bool
autobaud_and_sync(const char *who)
{
	uint8_t burst[AUTOBAUD_BYTES];

	memset(burst, 0x80, sizeof(burst));
	tl.synced = false;
	for (int a = 0; a < AUTOBAUD_TRIES; a++) {
		if (!exchange(burst, sizeof(burst))) {
			say("shub: %s: autobaud tx failed\n", who);
		}
		pump(AUTOBAUD_MS, NULL);
		for (int s = 1; s <= SYNC_TRIES; s++) {
			uint8_t req[2] = { SHUB_TLI_SEQ_REQUEST, (uint8_t)s };
			(void)send_packet(SHUB_F_INTERNAL | SHUB_F_IGNORE_SEQID, req, 2, false);
			pump(SYNC_EVERY_MS, synced);
			if (tl.synced) {
				return true;
			}
		}
		say("shub: %s: sync try %d/%d failed (in=%llu pkts=%u st=%02x host_req=%u)\n",
		    who, a + 1, AUTOBAUD_TRIES, bytes_in, tl.packets, last_status, host_req());
	}
	return false;
}

static bool
send_reliable(const uint8_t *payload, uint16_t size)
{
	uint8_t rel = tl.tx_rel;

	for (int t = 0; t < RELIABLE_TRIES; t++) {
		uint64_t deadline = deadline_ms(RELIABLE_MS);
		tl.rel_ack_seen = false;
		tl.rel_nacked = false;
		tl.tx_rel = rel;
		if (!send_packet(0, payload, size, true)) {
			continue;
		}
		while (mach_absolute_time() < deadline) {
			if (tl.rel_ack_seen && tl.rel_acked == rel) {
				tl.tx_rel = (uint8_t)(rel + 1);
				return true;
			}
			if (tl.rel_nacked) {
				break;
			}
			if (host_req()) {
				(void)exchange(NULL, 0);
			} else {
				delay(200);
			}
		}
	}
	tl.tx_rel = (uint8_t)(rel + 1);
	return false;
}

static void
text_rpc(const char *what, const uint8_t *d, uint16_t n)
{
	char text[160];
	size_t k = 0;

	for (uint16_t i = 0; i < n && k + 1 < sizeof(text); i++) {
		text[k++] = (d[i] >= 0x20 && d[i] < 0x7f) ? (char)d[i] : '.';
	}
	text[k] = 0;
	say("shub: hub %s: %s\n", what, text);
}

static void
deliver_rpcs(const uint8_t *p, size_t n)
{
	size_t at = 0;
	uint16_t id, len;
	const uint8_t *d;
	int r;

	while ((r = shub_rpc_next(p, n, &at, &id, &d, &len)) == 1) {
		tl.rpcs++;
		switch (id) {
		case SHUB_RPC_VERSION:
			if (len >= 12) {
				hubver.asic = shub_le32(d);
				hubver.rom = shub_le32(d + 4);
				hubver.patch = shub_le32(d + 8);
				hubver.seen = true;
			}
			break;
		case SHUB_RPC_SENSOR_RSP:
			if (len >= 2 && shub_le16(d) <= len - 2) {
				shub_ssp_rx_add(&ssprx, d + 2, shub_le16(d));
				ssp_stream();
			}
			break;
		case SHUB_RPC_LOG:
		case SHUB_RPC_LOG2:
			if (len >= 2) {
				text_rpc("log", d + 2, (uint16_t)(len - 2));
			}
			break;
		case SHUB_RPC_EXCEPTION:
		case SHUB_RPC_EXCEPTION_TEXT:
			text_rpc("EXCEPTION", d, len);
			break;
		default:
			if (tl.unknown_rpcs++ < 8) {
				say("shub: RPC %x len=%u\n", id, len);
			}
			break;
		}
	}
	if (r < 0 && tl.bad++ < 8) {
		say("shub: RPC truncated (%zuB)\n", n);
	}
}

static bool version_seen(void) { return hubver.seen; }

static bool
ask_version(const char *who)
{
	static const uint8_t req[2] = { SHUB_RPC_VERSION_REQ, 0 };

	hubver.seen = false;
	for (int t = 0; t < VERSION_TRIES; t++) {
		if (!send_reliable(req, sizeof(req))) {
			say("shub: %s: version req not acked (%d)\n", who, t + 1);
		}
		pump(VERSION_MS, version_seen);
		if (hubver.seen) {
			say("shub: %s: ASIC %08x ROM %08x patch %08x\n",
			    who, hubver.asic, hubver.rom, hubver.patch);
			return true;
		}
	}
	say("shub: %s: no version\n", who);
	return false;
}

static bool
load_patch(void)
{
	struct shub_patch_info info;
	size_t at = 0;
	uint32_t addr, sent = 0;
	const uint8_t *data;
	uint16_t n;
	uint8_t pay[SHUB_TL_MAX];
	uint64_t t0 = now_ns();

	for (int w = 0; w < 600 && b2l_ssp_fw_state == 0; w++) {
		sleep_ms(100);
	}
	if (b2l_ssp_fw_state != 1 || b2l_ssp_fw == NULL || b2l_ssp_fw_len == 0) {
		say("shub: 4: /d2s-ssp/bcm_sensorhub_a1.bin not ready (state=%d len=%zu)\n",
		    b2l_ssp_fw_state, b2l_ssp_fw_len);
		return false;
	}
	if (!shub_patch_check(b2l_ssp_fw, b2l_ssp_fw_len, &info)) {
		say("shub: 4: patch check failed (%zu bytes)\n", b2l_ssp_fw_len);
		return false;
	}
	say("shub: 4: loading %u writes (%u bytes, %08x-%08x)\n",
	    info.records, info.bytes, info.lo, info.hi);
	state = "loading";
	while (shub_patch_next(b2l_ssp_fw, b2l_ssp_fw_len, &at, &addr, &data, &n) == 1) {
		uint8_t body[6 + SHUB_PATCH_MAX_RECORD];
		size_t k;

		shub_put32(body, addr);
		body[4] = (uint8_t)n;
		body[5] = (uint8_t)(n >> 8);
		memcpy(body + 6, data, n);
		k = shub_rpc_put(pay, SHUB_RPC_WRITE_MEM, body, (uint16_t)(6 + n));
		if (!send_reliable(pay, (uint16_t)k)) {
			say("shub: 4: write %u/%u failed\n", sent + 1, info.records);
			return false;
		}
		sent++;
	}
	b2l_ssp_fw_release();
	say("shub: 4: %u writes in %llu ms; starting %08x\n",
	    sent, (now_ns() - t0) / NSEC_PER_MSEC, PATCH_ENTRY);
	{
		uint8_t entry[4];
		shub_put32(entry, PATCH_ENTRY);
		at = shub_rpc_put(pay, SHUB_RPC_START_APP, entry, 4);
		(void)send_packet(0, pay, (uint16_t)at, false);
	}
	sleep_ms(START_MS);
	memset(&tl, 0, sizeof(tl));
	memset(&tlrx, 0, sizeof(tlrx));
	if (!autobaud_and_sync("4(app)")) {
		return false;
	}
	return ask_version("4(app)");
}

/* ---- SSP + Orientation ---- */

static struct {
	uint32_t init_done, frames, frame_errors;
	bool answered;
	uint16_t answer_opts;
	uint8_t answer[512];
	uint16_t answer_len;
	uint64_t found;
	uint32_t fw_rev;
	uint8_t accel_range;
	uint64_t enabled;
} ssp;

static struct {
	uint8_t data[64];
	uint8_t size;
	uint64_t count, hub_time, at_ns;
} last[SSP_SENSORS];

static int last_auto_orient = 1;

static void
update_orientation_from_accel(int16_t rx, int16_t ry, int16_t rz, int32_t scale)
{
	static int32_t fx, fy, fz;
	static int candidate;
	static uint64_t since_us;
	static bool primed;

	/* Convert to iOS axes in millig (iOS = -Android) */
	int32_t s = scale > 0 ? scale : 8;
	int32_t x = -(int32_t)rx * s * 1000 / 32768;
	int32_t y = -(int32_t)ry * s * 1000 / 32768;
	int32_t z = -(int32_t)rz * s * 1000 / 32768;
	uint64_t us = now_ns() / 1000u;

	if (!primed) {
		fx = x; fy = y; fz = z;
		primed = true;
	}
	fx += (x - fx) / 5;
	fy += (y - fy) / 5;
	fz += (z - fz) / 5;

	int32_t ax = fx < 0 ? -fx : fx;
	int32_t ay = fy < 0 ? -fy : fy;
	int32_t az = fz < 0 ? -fz : fz;
	int o = 0;

	if (ay >= ax && ay >= az && ay > 750) {
		o = (fy < 0) ? 1 : 2;
	} else if (ax >= ay && ax >= az && ax > 750) {
		o = (fx < 0) ? 3 : 4;
	} else if (az > 750) {
		o = (fz < 0) ? 5 : 6;
	}
	if (o == 0) {
		return;
	}
	if (o != candidate) {
		candidate = o;
		since_us = us;
		return;
	}
	if (o != last_auto_orient && (us - since_us) >= 300000u) {
		last_auto_orient = o;
		d2s_orientation_set(o);
	}
}

static bool
convert_sample(const struct shub_sample *s, struct d2s_sensor_sample *o)
{
	const uint8_t *d = s->data;

	memset(o, 0, sizeof(*o));
	o->time = mach_absolute_time();
	o->hub_ns = s->time;
	switch (s->sensor) {
	case SSP_ACCEL:
		o->type = D2S_SENSOR_ACCEL;
		o->v[0] = (int16_t)shub_le16(d);
		o->v[1] = (int16_t)shub_le16(d + 2);
		o->v[2] = (int16_t)shub_le16(d + 4);
		o->scale = ssp.accel_range ? ssp.accel_range : 8;
		return true;
	case SSP_GYRO:
		o->type = D2S_SENSOR_GYRO;
		o->v[0] = (int32_t)shub_le32(d);
		o->v[1] = (int32_t)shub_le32(d + 4);
		o->v[2] = (int32_t)shub_le32(d + 8);
		return true;
	case SSP_MAG:
		o->type = D2S_SENSOR_MAG;
		o->v[0] = (int16_t)shub_le16(d);
		o->v[1] = (int16_t)shub_le16(d + 2);
		o->v[2] = (int16_t)shub_le16(d + 4);
		o->v[3] = d[6];
		return true;
	case SSP_PRESSURE:
		o->type = D2S_SENSOR_PRESSURE;
		o->v[0] = (int32_t)shub_le32(d);
		o->v[1] = (int16_t)shub_le16(d + 4);
		return true;
	case SSP_LIGHT:
		o->type = D2S_SENSOR_LIGHT;
		o->v[0] = (int32_t)shub_le32(d);
		o->v[1] = (int32_t)shub_le32(d + 4);
		o->v[2] = D2S_LIGHT_FRONT;
		o->v[3] = shub_le16(d + 14);
		return true;
	case SSP_PROXIMITY:
		o->type = D2S_SENSOR_PROXIMITY;
		o->v[0] = d[0];
		o->v[1] = shub_le16(d + 1);
		return true;
	default:
		return false;
	}
}

static void
on_sample(void *ctx, const struct shub_sample *s)
{
	struct d2s_sensor_sample o;
	(void)ctx;

	lck_mtx_lock(&shub_lock);
	memcpy(last[s->sensor].data, s->data, s->size);
	last[s->sensor].size = s->size;
	last[s->sensor].count++;
	last[s->sensor].hub_time = s->time;
	last[s->sensor].at_ns = now_ns();
	lck_mtx_unlock(&shub_lock);

	if (s->sensor == SSP_ACCEL) {
		update_orientation_from_accel((int16_t)shub_le16(s->data),
		    (int16_t)shub_le16(s->data + 2), (int16_t)shub_le16(s->data + 4),
		    ssp.accel_range ? ssp.accel_range : 8);
	}
	if (convert_sample(s, &o)) {
		d2s_sensors_post(&o);
	}
}

static void
on_text(void *ctx, const uint8_t *p, size_t n)
{
	(void)ctx;
	(void)p;
	(void)n;
}

static void
ssp_stream(void)
{
	uint16_t opts;
	const uint8_t *d;
	size_t n, used;
	int k;

	while ((k = shub_ssp_rx_peek(&ssprx, &opts, &d, &n, &used)) != SSP_RX_NONE) {
		if (k == SSP_RX_DATA) {
			struct shub_frame_counts c = { 0 };
			int r = shub_ssp_frame(d, n, &c, NULL, on_sample, on_text);
			ssp.frames++;
			ssp.init_done += c.init_done;
			if (r != SSP_FRAME_OK && ssp.frame_errors++ < 8) {
				char hex[3 * 48 + 1];
				size_t hk = 0;
				for (size_t i = 0; i < n && i < 48; i++) {
					hk += (size_t)snprintf(hex + hk, sizeof(hex) - hk, "%02x ", d[i]);
				}
				hex[hk] = 0;
				say("shub: frame %zuB stopped@%zu (err=%d): %s\n", n, c.stopped_at, r, hex);
			}
		} else {
			ssp.answered = true;
			ssp.answer_opts = opts;
			ssp.answer_len = (uint16_t)(n < sizeof(ssp.answer) ? n : sizeof(ssp.answer));
			memcpy(ssp.answer, d, ssp.answer_len);
			ssprx.want_read = 0;
		}
		shub_ssp_rx_consume(&ssprx, used);
	}
}

static bool ssp_answered(void) { return ssp.answered; }

static bool
ssp_send(const uint8_t *p, uint16_t n)
{
	uint8_t pay[16 + 2 + 64];
	uint8_t body[2 + 64];
	size_t k;

	if (n > 64) {
		return false;
	}
	if (req_len) {
		body[0] = (uint8_t)n;
		body[1] = (uint8_t)(n >> 8);
		memcpy(body + 2, p, n);
		k = shub_rpc_put(pay, (uint16_t)req_rpc, body, (uint16_t)(n + 2));
	} else {
		k = shub_rpc_put(pay, (uint16_t)req_rpc, p, n);
	}
	return send_packet(0, pay, (uint16_t)k, false);
}

static bool
ssp_cmd(uint8_t cmd, uint16_t type, uint32_t arg, uint8_t *buf, uint16_t len)
{
	uint8_t h[9];

	shub_ssp_header(h, cmd, len, type, arg);
	ssp.answered = false;
	ssprx.want_read = type == SSP_AP2HUB_READ ? len : 0;
	if (!ssp_send(h, sizeof(h))) {
		return false;
	}
	if (len == 0) {
		return true;
	}
	pump(SSP_MS, ssp_answered);
	if (!ssp.answered || ssp.answer_opts != type) {
		say("shub: SSP %02x failed (ans=%d opts=%x)\n", cmd, ssp.answered, ssp.answer_opts);
		ssprx.want_read = 0;
		return false;
	}
	if (type == SSP_AP2HUB_READ) {
		memcpy(buf, ssp.answer, len < ssp.answer_len ? len : ssp.answer_len);
		return true;
	}
	return ssp_send(buf, len);
}

static bool init_seen(void) { return ssp.init_done > 0; }

static void
send_time(void)
{
	uint8_t m[9 + 8];
	uint64_t ns = now_ns();

	shub_ssp_header(m, SSP_CURRENT_TIMESTAMP, 8, SSP_AP2HUB_WRITE, 0);
	for (int i = 0; i < 8; i++) {
		m[9 + i] = (uint8_t)(ns >> (8 * i));
	}
	(void)ssp_send(m, sizeof(m));
}

static bool
ssp_init(void)
{
	uint8_t b[32] = { 0 };

	pump(INIT_DONE_MS, init_seen);
	for (int t = 0; t < 3; t++) {
		if (ssp_cmd(SSP_WHOAMI, SSP_AP2HUB_READ, 0, b, 1) && b[0] == SSP_WHOAMI_ANSWER) {
			break;
		}
		sleep_ms(5);
	}
	if (b[0] != SSP_WHOAMI_ANSWER) {
		say("shub: 5: WHOAMI %02x (expected 55)\n", b[0]);
		return false;
	}
	b[0] = AP_TYPE;
	b[1] = (uint8_t)ap_rev;
	(void)ssp_cmd(SSP_AP_INFORMATION, SSP_AP2HUB_WRITE, 0, b, 2);
	b[0] = ACC_POSITION;
	b[1] = ACC_POSITION;
	b[2] = MAG_POSITION;
	(void)ssp_cmd(SSP_SENSOR_FORMATION, SSP_AP2HUB_WRITE, 0, b, 3);
	b[0] = GLASS_TYPE;
	(void)ssp_cmd(SSP_GLASS_TYPE, SSP_AP2HUB_WRITE, 0, b, 1);

	memset(b, 0, sizeof(b));
	if (ssp_cmd(SSP_SENSOR_SCANNING, SSP_AP2HUB_READ, 0, b, 8)) {
		ssp.found = (uint64_t)shub_le32(b) | ((uint64_t)shub_le32(b + 4) << 32);
	}
	if (ssp.found & (1ull << SSP_MAG)) {
		memcpy(b, mag_pdc, sizeof(mag_pdc));
		(void)ssp_cmd(SSP_MAG_STATIC_MATRIX, SSP_AP2HUB_WRITE, 0, b, sizeof(mag_pdc));
	}
	if (ssp_cmd(SSP_FIRMWARE_REV, SSP_AP2HUB_READ, 0, b, 4)) {
		ssp.fw_rev = shub_le32(b);
	}
	if (ssp_cmd(SSP_GET_ACCEL_RANGE, SSP_AP2HUB_READ, 0, b, 1)) {
		ssp.accel_range = b[0];
	}
	say("shub: 5: found=%016llx fw_rev=%u accel_range=%uG\n",
	    ssp.found, ssp.fw_rev, ssp.accel_range);
	send_time();
	return ssp.found != 0;
}

static bool
sensor_on(uint8_t id, uint32_t ms)
{
	uint8_t b[10];

	b[0] = id;
	shub_put32(b + 1, ms);
	shub_put32(b + 5, 0);
	b[9] = 0;
	if (!ssp_cmd(SSP_SENSOR_ADD, SSP_AP2HUB_WRITE, 0, b, sizeof(b))) {
		return false;
	}
	ssp.enabled |= 1ull << id;
	return true;
}

static void
report(void)
{
	lck_mtx_lock(&shub_lock);
	const uint8_t *ad = last[SSP_ACCEL].data;
	say("shub: state=%s ASIC=%08x/%08x app=%08x found=%016llx en=%016llx frames=%u errs=%u accel=(%d,%d,%d) cnt=%llu\n",
	    state, hubver.asic, hubver.rom, hubver.patch, ssp.found, ssp.enabled,
	    ssp.frames, ssp.frame_errors,
	    (int16_t)shub_le16(ad), (int16_t)shub_le16(ad + 2), (int16_t)shub_le16(ad + 4),
	    last[SSP_ACCEL].count);
	lck_mtx_unlock(&shub_lock);
}

static void
run(void)
{
	static const uint8_t ids[] = { SSP_ACCEL, SSP_GYRO, SSP_MAG, SSP_PRESSURE };
	uint32_t frames_at_time = 0;
	uint64_t report_at = now_ns();

	for (unsigned i = 0; i < sizeof(ids); i++) {
		uint8_t id = ids[i];
		if (!(want_sensors & (1u << id)) || !(ssp.found & (1ull << id))) {
			continue;
		}
		uint32_t ms = (id == SSP_PRESSURE) ? 1000u : period_ms;
		say("shub: 6: sensor %u @ %u ms -> %d\n", id, ms, sensor_on(id, ms));
	}
	if ((want_sensors & (1u << SSP_LIGHT)) && (ssp.found & (1ull << SSP_LIGHT))) {
		say("shub: 6: light @ %u ms -> %d\n", light_ms, sensor_on(SSP_LIGHT, light_ms));
	}
	state = "running";
	idle_us = 4000;
	while (powered) {
		pump(100, NULL);
		if (ssp.frames - frames_at_time >= 3000) {
			frames_at_time = ssp.frames;
			send_time();
		}
		if (now_ns() - report_at >= 30ULL * NSEC_PER_SEC) {
			report_at = now_ns();
			report();
		}
	}
}

static bool
from_step2(void)
{
	if (!power_on()) {
		return false;
	}
	if (!hello()) {
		say("shub: 2: MCU_RESP missed (HOST_REQ=%u)\n", host_req());
	} else {
		mcu_req(false);
	}
	(void)exchange(NULL, 0);
	say("shub: 2: rx=%llu status=%02x HOST_REQ=%u\n", bytes_in, last_status, host_req());
	if (steps < 3) {
		return true;
	}
	state = "ROM";
	memset(&tl, 0, sizeof(tl));
	memset(&tlrx, 0, sizeof(tlrx));
	if (!autobaud_and_sync("3(ROM)") || !ask_version("3(ROM)")) {
		return false;
	}
	if (steps < 4 || !load_patch()) {
		return steps < 4;
	}
	state = "application";
	if (steps < 5 || !ssp_init()) {
		return steps < 5;
	}
	state = "SSP";
	if (steps >= 6) {
		run();
	}
	return true;
}

static void
shub_thread(void *param, __unused wait_result_t wr)
{
	bool ok;

	steps = (uint32_t)(uintptr_t)param;
	say("shub: Note 10+ BCM4775B1 start (%u steps, osc=%u div=%u ms=%u)\n",
	    steps, use_osc, div_ratio, period_ms);
	cmu_top = ml_io_map(CMU_TOP_PA, 0x4000);
	cmu_peric1 = ml_io_map(CMU_PERIC1_PA, 0x4000);
	pin_alive = (volatile uint8_t *)ml_io_map(PIN_ALIVE_PA, 0x1000);
	pin_peri0 = (volatile uint8_t *)ml_io_map(PIN_PERI0_PA, 0x1000);
	pin_peric1 = (volatile uint8_t *)ml_io_map(PIN_PERIC1_PA, 0x1000);
	if (!cmu_top || !cmu_peric1 || !pin_alive || !pin_peri0 || !pin_peric1) {
		say("shub: MMIO map failed\n");
		return;
	}
	gpa1 = pin_alive + BANK_GPA1;
	gpa4 = pin_alive + BANK_GPA4;
	gpg0 = pin_peri0 + BANK_GPG0;
	gpg2 = pin_peri0 + BANK_GPG2;
	gpg4 = pin_peri0 + BANK_GPG4;
	gph0 = pin_peric1 + BANK_GPH0;

	if (!look() || steps < 2) {
		return;
	}
	ok = from_step2();
	if (!ok) {
		d2s_exynos_spi_report(&bus, say);
	}
	if (keep == 0 || (!ok && keep < 2)) {
		power_off(ok ? "done (keep=0)" : "step failed");
	}
	report();
}

static int
d2s_ssp_stat_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[384];
	lck_mtx_lock(&shub_lock);
	const uint8_t *ad = last[SSP_ACCEL].data;
	const uint8_t *gd = last[SSP_GYRO].data;
	const uint8_t *md = last[SSP_MAG].data;
	int16_t ax = (int16_t)shub_le16(ad), ay = (int16_t)shub_le16(ad + 2), az = (int16_t)shub_le16(ad + 4);
	int32_t gx = (int32_t)shub_le32(gd), gy = (int32_t)shub_le32(gd + 4), gz = (int32_t)shub_le32(gd + 8);
	int16_t mx = (int16_t)shub_le16(md), my = (int16_t)shub_le16(md + 2), mz = (int16_t)shub_le16(md + 4);
	snprintf(buf, sizeof(buf),
	    "state=%s powered=%d asic=%08x rom=%08x patch=%08x fw_rev=%u range=%uG "
	    "found=%016llx en=%016llx frames=%u ferr=%u spi_err=%u fc=%u hfail=%u rx=%llu tx=%llu ori=%d "
	    "acc=(%d,%d,%d)#%llu gyro=(%d,%d,%d)#%llu mag=(%d,%d,%d)#%llu",
	    state, powered, hubver.asic, hubver.rom, hubver.patch, ssp.fw_rev, ssp.accel_range,
	    ssp.found, ssp.enabled, ssp.frames, ssp.frame_errors, spi_errors, fc_retries, hello_fails,
	    bytes_in, bytes_out, last_auto_orient,
	    ax, ay, az, last[SSP_ACCEL].count,
	    gx, gy, gz, last[SSP_GYRO].count,
	    mx, my, mz, last[SSP_MAG].count);
	lck_mtx_unlock(&shub_lock);
	return sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

SYSCTL_PROC(_kern, OID_AUTO, d2s_ssp_stat,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, d2s_ssp_stat_sysctl, "A",
    "Note 10+ BCM4775B1 SSP sensor hub status");

static int
d2s_ssp_log_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[2048];
	(void)d2s_dsay_copy(buf, sizeof(buf));
	return sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

SYSCTL_PROC(_kern, OID_AUTO, d2s_ssp_log,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, d2s_ssp_log_sysctl, "A",
    "Note 10+ BCM4775B1 SSP kernel diagnostic log");

void
d2s_ssp_quiesce(void)
{
	if (powered && gpg0 && gpg4) {
		power_off("quiesce");
	}
}

void
d2s_ssp_init(void)
{
	uint32_t n = 0, h = 0;
	thread_t th;

	if (!PE_parse_boot_argn("d2s_shub", &n, sizeof(n)) || n == 0) {
		return;
	}
	(void)PE_parse_boot_argn("d2s_shub_osc", &use_osc, sizeof(use_osc));
	(void)PE_parse_boot_argn("d2s_shub_div", &div_ratio, sizeof(div_ratio));
	(void)PE_parse_boot_argn("d2s_shub_keep", &keep, sizeof(keep));
	(void)PE_parse_boot_argn("d2s_shub_log", &log_frames, sizeof(log_frames));
	(void)PE_parse_boot_argn("d2s_shub_ms", &period_ms, sizeof(period_ms));
	(void)PE_parse_boot_argn("d2s_shub_sensors", &want_sensors, sizeof(want_sensors));
	if (PE_parse_boot_argn("d2s_shub_hello", &h, sizeof(h))) {
		no_hello = h == 0 ? 1 : 0;
	}
	d2s_sensors_device();
	if (kernel_thread_start(shub_thread, (void *)(uintptr_t)n, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

#endif /* D2S */
