/*
 * Exynos 9825 SPI master over a USI v2 block, polled with manual chip select.
 * SPDX-License-Identifier: APSL-2.0
 */
#ifndef _D2S_EXYNOS_SPI_H_
#define _D2S_EXYNOS_SPI_H_

#include <stdbool.h>
#include <stdint.h>
#include <mach/vm_types.h>

struct d2s_exynos_spi {
	const char *name;
	uint64_t regs_pa;
	uint64_t usi_mode_pa;
	uint64_t cmu_pa;
	uint32_t cmu_size;
	uint32_t gates[4], ngates;
	uint32_t qch;
	uint32_t div, mux;
	uint32_t div_ratio;
	uint32_t use_oscclk;            /* 1: clear mux bit 4 to 26 MHz OSCCLK */
	uint32_t ipclk_mhz;
	uint32_t fifo_bytes;
	uint32_t mode;                  /* bit 0 CPHA, bit 1 CPOL */
	uint32_t fb_delay;
	vm_offset_t regs, usi, cmu;
	uint64_t transfers, errors;
	uint32_t last_status;
};

bool d2s_exynos_spi_map(struct d2s_exynos_spi *bus, int (*say)(const char *, ...));
void d2s_exynos_spi_power(struct d2s_exynos_spi *bus);
void d2s_exynos_spi_reset(struct d2s_exynos_spi *bus);
void d2s_exynos_spi_select(struct d2s_exynos_spi *bus, bool on);
uint32_t d2s_exynos_spi_transfer(struct d2s_exynos_spi *bus, const uint8_t *tx, uint8_t *rx, uint32_t len);
void d2s_exynos_spi_report(struct d2s_exynos_spi *bus, int (*say)(const char *, ...));

#endif /* _D2S_EXYNOS_SPI_H_ */
