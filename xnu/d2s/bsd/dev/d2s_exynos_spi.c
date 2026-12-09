/*
 * Exynos 9825 polled SPI master on a USI v2 controller.
 * SPDX-License-Identifier: APSL-2.0
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <sys/systm.h>
#include "d2s_exynos_spi.h"
#include "d2s_sensors.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define CH_CFG          0x00
#define  CH_TXCH_ON     (1u << 0)
#define  CH_RXCH_ON     (1u << 1)
#define  CH_CPHA        (1u << 2)
#define  CH_CPOL        (1u << 3)
#define  CH_SLAVE       (1u << 4)
#define  CH_SW_RST      (1u << 5)
#define MODE_CFG        0x08
#define  MODE_SELF_LB   (1u << 3)
#define  MODE_TRAILCNT  (0x3ffu << 19)
#define SLAVE_SEL       0x0C
#define  SLAVE_SIG_INACT (1u << 0)
#define INT_EN          0x10
#define STATUS          0x14
#define TX_DATA         0x18
#define RX_DATA         0x1C
#define PACKET_CNT      0x20
#define PENDING_CLR     0x24
#define  PND_ALL        0x1e
#define SWAP_CFG        0x28
#define FB_CLK          0x2C
#define USI_CON         0xC4
#define USI_OPTION      0xC8

#define CMU_GATE_MANUAL (1u << 20)
#define CMU_GATE_ON     (1u << 21)
#define CMU_MUX_SEL     (1u << 4)
#define CMU_MUX_BUSY    (1u << 7)
#define CMU_DIV_BUSY    (1u << 16)
#define USI_MODE_SPI    0x2u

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

static uint64_t
deadline_us(uint64_t us)
{
	uint64_t interval;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &interval);
	return mach_absolute_time() + interval;
}

static vm_offset_t
map_word(uint64_t pa)
{
	vm_offset_t page = ml_io_map((vm_offset_t)(pa & ~0xfffULL), 0x1000);

	return page ? page + (vm_offset_t)(pa & 0xfff) : 0;
}

static uint32_t
level_mask(struct d2s_exynos_spi *bus)
{
	return (bus->fifo_bytes << 1) - 1;
}

static uint32_t
tx_level(struct d2s_exynos_spi *bus, uint32_t status)
{
	return (status >> 6) & level_mask(bus);
}

static uint32_t
rx_level(struct d2s_exynos_spi *bus, uint32_t status)
{
	return (status >> 15) & level_mask(bus);
}

bool
d2s_exynos_spi_map(struct d2s_exynos_spi *bus, int (*say)(const char *, ...))
{
	if (bus->fifo_bytes == 0 || bus->fifo_bytes > 256) {
		say("%s: no FIFO size\n", bus->name);
		return false;
	}
	bus->regs = ml_io_map((vm_offset_t)bus->regs_pa, 0x1000);
	bus->usi = map_word(bus->usi_mode_pa);
	bus->cmu = bus->cmu_pa ? ml_io_map((vm_offset_t)bus->cmu_pa, bus->cmu_size) : 0;
	if (!bus->regs || !bus->usi || (bus->cmu_pa && !bus->cmu)) {
		say("%s: MMIO map failed\n", bus->name);
		return false;
	}
	if (bus->cmu) {
		uint32_t div = bus->div ? rd(bus->cmu, bus->div) : 0;
		uint32_t mux = bus->mux ? rd(bus->cmu, bus->mux) : 0;

		say("%s: USI mode=%x mux=%x div=%x (%u MHz / %u = %u MHz, SCLK=1/4) gates=%x,%x,%x qch=%x\n",
		    bus->name, *(volatile uint32_t *)bus->usi, mux, div,
		    bus->ipclk_mhz, (div & 0xf) + 1, bus->ipclk_mhz / ((div & 0xf) + 1),
		    bus->ngates > 0 ? rd(bus->cmu, bus->gates[0]) : 0,
		    bus->ngates > 1 ? rd(bus->cmu, bus->gates[1]) : 0,
		    bus->ngates > 2 ? rd(bus->cmu, bus->gates[2]) : 0,
		    bus->qch ? rd(bus->cmu, bus->qch) : 0);
	}
	return true;
}

void
d2s_exynos_spi_power(struct d2s_exynos_spi *bus)
{
	for (uint32_t i = 0; bus->cmu && i < bus->ngates; i++) {
		wr(bus->cmu, bus->gates[i], rd(bus->cmu, bus->gates[i]) | CMU_GATE_MANUAL | CMU_GATE_ON);
	}
	if (bus->cmu && bus->qch) {
		wr(bus->cmu, bus->qch, (rd(bus->cmu, bus->qch) & ~1u) | 2u);
	}
	if (bus->cmu && bus->mux && bus->use_oscclk) {
		uint32_t m = rd(bus->cmu, bus->mux);
		if (m & CMU_MUX_SEL) {
			uint64_t dl = deadline_us(1000);
			wr(bus->cmu, bus->mux, m & ~CMU_MUX_SEL);
			while ((rd(bus->cmu, bus->mux) & CMU_MUX_BUSY) && mach_absolute_time() < dl) {
			}
		}
		bus->ipclk_mhz = 26;
	}
	if (bus->cmu && bus->div && bus->div_ratio <= 0xf) {
		uint64_t deadline = deadline_us(1000);

		wr(bus->cmu, bus->div, (rd(bus->cmu, bus->div) & ~0xfu) | bus->div_ratio);
		while ((rd(bus->cmu, bus->div) & CMU_DIV_BUSY) && mach_absolute_time() < deadline) {
		}
	}
	*(volatile uint32_t *)bus->usi = USI_MODE_SPI;
	__asm__ volatile("dsb oshst" ::: "memory");
}

static void
flush(struct d2s_exynos_spi *bus)
{
	vm_offset_t r = bus->regs;
	uint32_t ch = rd(r, CH_CFG) & ~(CH_TXCH_ON | CH_RXCH_ON);
	uint64_t deadline = deadline_us(1000);

	wr(r, PACKET_CNT, 0);
	wr(r, CH_CFG, ch);
	wr(r, CH_CFG, ch | CH_SW_RST);
	while (tx_level(bus, rd(r, STATUS)) && mach_absolute_time() < deadline) {
	}
	while (rx_level(bus, rd(r, STATUS)) && mach_absolute_time() < deadline) {
		(void)rd(r, RX_DATA);
	}
	wr(r, CH_CFG, ch);
	wr(r, PENDING_CLR, PND_ALL);
	wr(r, PENDING_CLR, 0);
}

void
d2s_exynos_spi_reset(struct d2s_exynos_spi *bus)
{
	vm_offset_t r = bus->regs;
	uint32_t ch = 0;

	wr(r, USI_CON, 0);

	wr(r, SLAVE_SEL, SLAVE_SIG_INACT);
	wr(r, INT_EN, 0);
	wr(r, MODE_CFG, 0);
	wr(r, PACKET_CNT, 0);
	wr(r, PENDING_CLR, PND_ALL);
	wr(r, PENDING_CLR, 0);
	wr(r, SWAP_CFG, 0);
	if (bus->mode & 2) {
		ch |= CH_CPOL;
	}
	if (bus->mode & 1) {
		ch |= CH_CPHA;
	}
	wr(r, CH_CFG, ch);
	wr(r, MODE_CFG, MODE_TRAILCNT);
	wr(r, FB_CLK, bus->fb_delay & 3);
	flush(bus);

	/* 4-byte internal loopback test to verify hardware clock independent of external chip */
	{
		static const uint8_t ltx[4] = { 0xA5, 0x5A, 0x12, 0x34 };
		uint8_t lrx[4] = { 0, 0, 0, 0 };
		wr(r, MODE_CFG, MODE_TRAILCNT | MODE_SELF_LB);
		uint32_t le = d2s_exynos_spi_transfer(bus, ltx, lrx, 4);
		d2s_dsay("d2s-shub-spi: loopback: err=%u rx=%02x %02x %02x %02x\n",
		    le, lrx[0], lrx[1], lrx[2], lrx[3]);
		wr(r, MODE_CFG, MODE_TRAILCNT);
		flush(bus);
		bus->transfers = 0;
		bus->errors = 0;
	}
	d2s_exynos_spi_report(bus, d2s_dsay);
}

void
d2s_exynos_spi_select(struct d2s_exynos_spi *bus, bool on)
{
	wr(bus->regs, SLAVE_SEL, on ? 0 : SLAVE_SIG_INACT);
}

uint32_t
d2s_exynos_spi_transfer(struct d2s_exynos_spi *bus, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	vm_offset_t r = bus->regs;
	uint32_t done = 0;

	bus->transfers++;
	while (done < len) {
		uint32_t n = len - done, status = 0, got = 0;
		uint64_t deadline;

		if (n > bus->fifo_bytes / 2) {
			n = bus->fifo_bytes / 2;
		}
		flush(bus);
		wr(r, PACKET_CNT, n & 0xffffu);
		wr(r, PACKET_CNT, (n & 0xffffu) | (1u << 16));
		for (uint32_t i = 0; i < n; i++) {
			wr(r, TX_DATA, tx ? tx[done + i] : 0);
		}
		wr(r, CH_CFG, rd(r, CH_CFG) | CH_TXCH_ON | CH_RXCH_ON);
		for (deadline = deadline_us(10000);;) {
			status = rd(r, STATUS);
			while (got < n && rx_level(bus, status)) {
				uint8_t b = (uint8_t)rd(r, RX_DATA);
				if (rx) {
					rx[done + got] = b;
				}
				got++;
				status = rd(r, STATUS);
			}
			if (got == n || mach_absolute_time() > deadline) {
				break;
			}
		}
		wr(r, CH_CFG, rd(r, CH_CFG) & ~(CH_TXCH_ON | CH_RXCH_ON));
		wr(r, PACKET_CNT, 0);
		if (got != n) {
			bus->errors++;
			bus->last_status = status ? status : 1;
			if (bus->errors <= 5) {
				d2s_dsay("%s: transfer %uB stopped at %u/%u: CH=%08x ST=%08x USI=%08x\n",
				    bus->name, len, done + got, n, rd(r, CH_CFG), status, rd(r, USI_CON));
			}
			flush(bus);
			return bus->last_status;
		}
		done += n;
	}
	return 0;
}

void
d2s_exynos_spi_report(struct d2s_exynos_spi *bus, int (*say)(const char *, ...))
{
	vm_offset_t r = bus->regs;

	if (!r) {
		return;
	}
	say("%s: CH=%08x MODE=%08x CS=%08x ST=%08x USI_CON=%08x USI_OPT=%08x xfers=%llu errs=%llu\n",
	    bus->name, rd(r, CH_CFG), rd(r, MODE_CFG), rd(r, SLAVE_SEL), rd(r, STATUS),
	    rd(r, USI_CON), rd(r, USI_OPTION), bus->transfers, bus->errors);
}

#endif /* D2S */
