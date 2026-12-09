/* SPDX-License-Identifier: BSD-2-Clause
 * Galaxy Note 10+ (d2s / Exynos 9825) Wi-Fi Phase 1 hardware probe:
 * PCIe0 (0x13ED0000) bring-up + Broadcom BCM4375 enumeration + OTP/CIS read.
 * Ported from ios-b1lte B2LWifi.cpp (identical Exynos 9820/9825 PCIe0 & GPIOs
 * verified against d2s_merged.dtb). Kill-switch: d2s_wifi=0.
 */
#ifndef D2S_WIFI_PROBE_H
#define D2S_WIFI_PROBE_H

#define D2S_WIFI_PERI0_PHYS       0x10430000ULL
#define D2S_WIFI_ALIVE_PHYS       0x15850000ULL
#define D2S_WIFI_GPG0_OFF         0x080u   /* cfg_wlanen: gpg0-5 */
#define D2S_WIFI_GPA0_OFF         0x000u   /* wlan_host_wake: gpa0-7 */
#define D2S_WIFI_EN_PIN           5u
#define D2S_WIFI_WAKE_PIN         7u
#define D2S_WIFI_REG_CON          0x00u
#define D2S_WIFI_REG_DAT          0x04u
#define D2S_WIFI_REG_PUD          0x08u
#define D2S_WIFI_REG_DRV          0x0cu

#define D2S_WIFI_CMU_FSYS1_PHYS   0x13c00000ULL
#define D2S_WIFI_FSYS1_PIN_PHYS   0x13c40000ULL
#define D2S_WIFI_GPF2_OFF         0x020u   /* clkreq: gpf2-0, perst: gpf2-2 */
#define D2S_WIFI_PMU_PHYS         0x15860000ULL
#define D2S_WIFI_PMU_PCIE_PHY     0x71cu
#define D2S_WIFI_ELBI_PHYS        0x13ed0000ULL
#define D2S_WIFI_PHY_PHYS         0x13ef0000ULL
#define D2S_WIFI_PCS_PHYS         0x13ee0000ULL
#define D2S_WIFI_DBI_PHYS         0x13f00000ULL
#define D2S_WIFI_SYSREG_PAGE      0x13c11000ULL
#define D2S_WIFI_SYSREG_PCIE_OFF  0x44u
#define D2S_WIFI_CFG0_PHYS        0x14ffe000ULL
#define D2S_WIFI_CFG0_SIZE        0x1000u
#define D2S_WIFI_ATU_BUS1         (1u << 24)
#define D2S_WIFI_MEM_BASE         0x14000000u
#define D2S_WIFI_MEM_LIMIT        0x14feffffu
#define D2S_WIFI_EP_ID            0x447514e4u
#define D2S_WIFI_BAR0_WIN         0x80u
#define D2S_WIFI_BP_CHIPC         0x18000000u
#define D2S_WIFI_OTP_CTRL1        0x18010324u
#define D2S_WIFI_PMU_MINRES       0x18012618u
#define D2S_WIFI_CIS_START        0x18011120u
#define D2S_WIFI_CIS_WORDS        22u

static const uint8_t d2s_wifi_cmn_cfg[48] = {
	0x01, 0xE1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0C,
	0x61, 0x45, 0x65, 0x24, 0x33, 0x18, 0xE3, 0xFC,
	0xD8, 0x05, 0xE6, 0x80, 0x00, 0x00, 0x00, 0x00,
	0x60, 0x11, 0x00, 0xA0, 0x05, 0x04, 0x18, 0x88,
	0xC0, 0xFF, 0x9B, 0x52, 0x22, 0x30, 0x4F, 0xDC,
	0x40, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x80,
};
static const uint8_t d2s_wifi_trsv_cfg[80] = {
	0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xC0, 0xFF,
	0xFF, 0x3F, 0x8C, 0xC8, 0x02, 0x01, 0x88, 0x80,
	0x06, 0x90, 0x6C, 0x66, 0x09, 0x61, 0x42, 0x44,
	0xC6, 0x50, 0x0A, 0x33, 0x58, 0xE7, 0x20, 0x22,
	0x80, 0x38, 0x05, 0x85, 0x00, 0x00, 0x00, 0x7E,
	0x00, 0x00, 0x55, 0x15, 0xAC, 0xAA, 0x3E, 0x00,
	0x00, 0x00, 0x20, 0x3F, 0x00, 0x03, 0x01, 0x00,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
	0x05, 0x85, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static inline uint32_t d2s_wrd(volatile uint8_t *base, unsigned off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}
static inline void d2s_wwr(volatile uint8_t *base, unsigned off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb oshst" ::: "memory");
}
static volatile uint8_t *d2s_wmap(uint64_t phys, unsigned size, IOMemoryDescriptor **d, IOMemoryMap **m)
{
	*d = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
	*m = *d ? (*d)->map(kIOMapInhibitCache) : nullptr;
	return *m ? (volatile uint8_t *)(*m)->getVirtualAddress() : nullptr;
}
static void d2s_wunmap(IOMemoryDescriptor *d, IOMemoryMap *m)
{
	if (m) m->release();
	if (d) d->release();
}
static uint32_t d2s_wbp_rd(volatile uint8_t *cfg, volatile uint8_t *bar0, uint32_t addr)
{
	*(volatile uint32_t *)(cfg + D2S_WIFI_BAR0_WIN) = addr & ~0xfffu;
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t v = *(volatile uint32_t *)(bar0 + (addr & 0xfffu));
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}
static void d2s_wbp_wr(volatile uint8_t *cfg, volatile uint8_t *bar0, uint32_t addr, uint32_t v)
{
	*(volatile uint32_t *)(cfg + D2S_WIFI_BAR0_WIN) = addr & ~0xfffu;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(bar0 + (addr & 0xfffu)) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void d2s_wifi_probe_thread(void *, wait_result_t)
{
	IOSleep(1500);
	IOMemoryDescriptor *dPeri = nullptr, *dAlive = nullptr, *dCmu = nullptr, *dPin = nullptr, *dPmu = nullptr;
	IOMemoryDescriptor *dE = nullptr, *dP = nullptr, *dC = nullptr, *dD = nullptr, *dS = nullptr;
	IOMemoryDescriptor *dCfg = nullptr, *dBar0 = nullptr;
	IOMemoryMap *mPeri = nullptr, *mAlive = nullptr, *mCmu = nullptr, *mPin = nullptr, *mPmu = nullptr;
	IOMemoryMap *mE = nullptr, *mP = nullptr, *mC = nullptr, *mD = nullptr, *mS = nullptr;
	IOMemoryMap *mCfg = nullptr, *mBar0 = nullptr;

	volatile uint8_t *peri = d2s_wmap(D2S_WIFI_PERI0_PHYS, 4096, &dPeri, &mPeri);
	volatile uint8_t *alive = d2s_wmap(D2S_WIFI_ALIVE_PHYS, 4096, &dAlive, &mAlive);
	volatile uint8_t *cmu = d2s_wmap(D2S_WIFI_CMU_FSYS1_PHYS, 0x4000, &dCmu, &mCmu);
	volatile uint8_t *pin = d2s_wmap(D2S_WIFI_FSYS1_PIN_PHYS, 4096, &dPin, &mPin);
	volatile uint8_t *pmu = d2s_wmap(D2S_WIFI_PMU_PHYS, 4096, &dPmu, &mPmu);
	volatile uint8_t *elbi = d2s_wmap(D2S_WIFI_ELBI_PHYS, 4096, &dE, &mE);
	volatile uint8_t *phy = d2s_wmap(D2S_WIFI_PHY_PHYS, 4096, &dP, &mP);
	volatile uint8_t *pcs = d2s_wmap(D2S_WIFI_PCS_PHYS, 4096, &dC, &mC);
	volatile uint8_t *dbi = d2s_wmap(D2S_WIFI_DBI_PHYS, 4096, &dD, &mD);
	volatile uint8_t *sys = d2s_wmap(D2S_WIFI_SYSREG_PAGE, 4096, &dS, &mS);

	if (!peri || !alive || !cmu || !pin || !pmu || !elbi || !phy || !pcs || !dbi || !sys) {
		IOLog("D2S WIFI: MMIO map failed\n");
		goto out;
	}
	{
		/* 1. Ensure CMU_FSYS1 PCIe QCH clocks are forced on (bit 0 = 0, bit 1 = 1) */
		const unsigned qch[5] = { 0x3034u, 0x3038u, 0x303cu, 0x3040u, 0x3044u };
		for (unsigned i = 0; i < 5; i++) {
			uint32_t v = d2s_wrd(cmu, qch[i]);
			if ((v & 3u) != 2u) d2s_wwr(cmu, qch[i], (v & ~3u) | 2u);
		}
		IOLog("D2S WIFI: cmu qch=<%#x %#x %#x %#x %#x>\n",
		    d2s_wrd(cmu, 0x3034u), d2s_wrd(cmu, 0x3038u), d2s_wrd(cmu, 0x303cu),
		    d2s_wrd(cmu, 0x3040u), d2s_wrd(cmu, 0x3044u));

		/* 2. Configure PCIe0 pins (gpf2-0 clkreq f2, gpf2-2 perst out low) */
		const unsigned pb = D2S_WIFI_GPF2_OFF;
		uint32_t pcon = d2s_wrd(pin, pb + D2S_WIFI_REG_CON);
		uint32_t pdat = d2s_wrd(pin, pb + D2S_WIFI_REG_DAT);
		uint32_t ppud = d2s_wrd(pin, pb + D2S_WIFI_REG_PUD);
		uint32_t pdrv = d2s_wrd(pin, pb + D2S_WIFI_REG_DRV);
		d2s_wwr(pin, pb + D2S_WIFI_REG_DAT, pdat & ~(1u << 2));
		d2s_wwr(pin, pb + D2S_WIFI_REG_PUD, (ppud & ~0xfu) | 3u);
		d2s_wwr(pin, pb + D2S_WIFI_REG_DRV, (pdrv & ~0xf0fu) | 0x303u);
		d2s_wwr(pin, pb + D2S_WIFI_REG_CON, (pcon & ~0xf0fu) | 0x102u);
		IODelay(100);

		/* 3. Release PMU PCIe0 PHY isolation */
		uint32_t pmu0 = d2s_wrd(pmu, D2S_WIFI_PMU_PCIE_PHY);
		if (!(pmu0 & 1u)) {
			d2s_wwr(pmu, D2S_WIFI_PMU_PCIE_PHY, pmu0 | 1u);
			IODelay(100);
		}
		IOLog("D2S WIFI: pmu_phy %#x->%#x elbi_linkup=%#x\n",
		    pmu0, d2s_wrd(pmu, D2S_WIFI_PMU_PCIE_PHY), d2s_wrd(elbi, 0x74u));

		/* 4. Assert WL_EN (gpg0-5 output high) */
		const unsigned gb = D2S_WIFI_GPG0_OFF;
		uint32_t con = d2s_wrd(peri, gb + D2S_WIFI_REG_CON);
		uint32_t dat = d2s_wrd(peri, gb + D2S_WIFI_REG_DAT);
		uint32_t pud = d2s_wrd(peri, gb + D2S_WIFI_REG_PUD);
		uint32_t drv = d2s_wrd(peri, gb + D2S_WIFI_REG_DRV);
		d2s_wwr(peri, gb + D2S_WIFI_REG_PUD, pud & ~(0xfu << (D2S_WIFI_EN_PIN * 4)));
		d2s_wwr(peri, gb + D2S_WIFI_REG_DRV, (drv & ~(0xfu << (D2S_WIFI_EN_PIN * 4))) | (3u << (D2S_WIFI_EN_PIN * 4)));
		d2s_wwr(peri, gb + D2S_WIFI_REG_DAT, dat | (1u << D2S_WIFI_EN_PIN));
		d2s_wwr(peri, gb + D2S_WIFI_REG_CON, (con & ~(0xfu << (D2S_WIFI_EN_PIN * 4))) | (1u << (D2S_WIFI_EN_PIN * 4)));
		IOSleep(200);

		/* 5. Exynos 9820/9825 PCIe0 PHY + RC link bring-up */
		const unsigned sb = D2S_WIFI_SYSREG_PCIE_OFF;
		uint32_t v;
		d2s_wwr(pcs, 0x100, d2s_wrd(pcs, 0x100) & ~(1u << 6));
		d2s_wwr(pcs, 0x104, d2s_wrd(pcs, 0x104) & ~(1u << 7));
		d2s_wwr(phy, 0x20 * 4, 0xc0);
		d2s_wwr(phy, 0x57 * 4, 0x7e);
		d2s_wwr(elbi, 0x2f0u, 0);
		d2s_wwr(pcs, 0xec, d2s_wrd(pcs, 0xec) | (1u << 3));

		d2s_wwr(elbi, 0x1d0u, 0); IODelay(20);
		d2s_wwr(elbi, 0x1d0u, 1);
		d2s_wwr(pin, pb + D2S_WIFI_REG_DAT, d2s_wrd(pin, pb + D2S_WIFI_REG_DAT) | (1u << 2));
		IOSleep(20);

		d2s_wwr(elbi, 0x0f4u, d2s_wrd(elbi, 0x0f4u) | 0x11u);
		d2s_wwr(elbi, 0x1b8u, 2u);
		d2s_wwr(elbi, 0x2c8u, d2s_wrd(elbi, 0x2c8u) & ~0xfffu);

		d2s_wwr(sys, sb, d2s_wrd(sys, sb) | 2u);
		v = d2s_wrd(sys, sb + 0xc);
		v = (((v & ~(0xfu << 4)) & ~(0xfu << 2)) | (0x3u << 2)) & ~(1u << 1);
		d2s_wwr(sys, sb + 0xc, v);
		d2s_wwr(sys, sb + 0xc, d2s_wrd(sys, sb + 0xc) | (1u << 12));

		d2s_wwr(elbi, 0x288u, 1); IODelay(10);
		d2s_wwr(elbi, 0x288u, 0); IODelay(10);
		d2s_wwr(elbi, 0x288u, 1); IODelay(10);
		for (unsigned i = 0; i < sizeof(d2s_wifi_cmn_cfg); i++) d2s_wwr(phy, i * 4, d2s_wifi_cmn_cfg[i]);
		for (unsigned i = 0; i < sizeof(d2s_wifi_trsv_cfg); i++) d2s_wwr(phy, (0x30 + i) * 4, d2s_wifi_trsv_cfg[i]);
		d2s_wwr(pcs, 0xf8, 0x70);
		d2s_wwr(pcs, 0x100, 0x87);
		d2s_wwr(pcs, 0x104, 0x50);
		d2s_wwr(pcs, 0xc, (d2s_wrd(pcs, 0xc) & ~2u) | 0x10u);

		d2s_wwr(elbi, 0x290u, 1); IODelay(10);
		d2s_wwr(elbi, 0x290u, 0); IODelay(10);
		d2s_wwr(elbi, 0x290u, 1); IODelay(10);
		d2s_wwr(elbi, 0x28cu, 1); IODelay(10);
		d2s_wwr(elbi, 0x28cu, 0); IODelay(10);
		d2s_wwr(elbi, 0x28cu, 1); IODelay(100);

		d2s_wwr(pcs, 0xd0, d2s_wrd(pcs, 0xd0) | (3u << 6)); IODelay(20);
		v = (d2s_wrd(pcs, 0xd0) & ~(3u << 6)) | (2u << 6);
		d2s_wwr(pcs, 0xd0, v);
		d2s_wwr(pcs, 0xd0, v & ~(3u << 6));

		d2s_wwr(dbi, 0x710, (d2s_wrd(dbi, 0x710) & ~(0x3fu << 16)) | (1u << 16));
		d2s_wwr(dbi, 0x80c, (d2s_wrd(dbi, 0x80c) & ~(0x1fu << 8)) | (1u << 8));
		d2s_wwr(dbi, 0x10, 0x4);
		d2s_wwr(dbi, 0x14, 0x0);
		d2s_wwr(dbi, 0x8bc, d2s_wrd(dbi, 0x8bc) | 1u);
		d2s_wwr(dbi, 0x3c, (d2s_wrd(dbi, 0x3c) & 0xffff00ffu) | 0x100u);
		d2s_wwr(dbi, 0x8bc, d2s_wrd(dbi, 0x8bc) & ~1u);
		d2s_wwr(dbi, 0x18, (d2s_wrd(dbi, 0x18) & 0xff000000u) | 0x00ff0100u);
		d2s_wwr(dbi, 0x04, (d2s_wrd(dbi, 0x04) & 0xffff0000u) | 0x107u);
		d2s_wwr(dbi, 0x10, 0);
		d2s_wwr(dbi, 0x8bc, d2s_wrd(dbi, 0x8bc) | 1u);
		d2s_wwr(dbi, 0x08, (d2s_wrd(dbi, 0x08) & 0x0000ffffu) | (0x0604u << 16));
		d2s_wwr(dbi, 0x8bc, d2s_wrd(dbi, 0x8bc) & ~1u);
		d2s_wwr(dbi, 0x80c, d2s_wrd(dbi, 0x80c) | (1u << 17));

		d2s_wwr(dbi, 0x8bc, 1u);
		v = d2s_wrd(dbi, 0x7c);
		v = (v & ~((7u << 15) | (0x3fu << 4) | 0xfu)) | (6u << 15) | (1u << 4) | 2u;
		d2s_wwr(dbi, 0x7c, v);
		d2s_wwr(dbi, 0xb40, 0x1a);
		d2s_wwr(dbi, 0xb44, 0xea);
		d2s_wwr(dbi, 0x44, 0);
		d2s_wwr(dbi, 0x80, d2s_wrd(dbi, 0x80) | (1u << 5));
		d2s_wwr(dbi, 0xa0, (d2s_wrd(dbi, 0xa0) & ~0xfu) | 1u);
		d2s_wwr(pcs, 0xec, d2s_wrd(pcs, 0xec) & ~(1u << 3));

		d2s_wwr(elbi, 0x2cu, 1u);
		unsigned n = 0;
		for (; n < 2000; n++) {
			v = d2s_wrd(elbi, 0x74u) & 0x1fu;
			if (v >= 0x0d && v <= 0x14) break;
			IODelay(10);
		}
		uint32_t linkup = d2s_wrd(elbi, 0x74u);
		if (n >= 2000) {
			d2s_wwr(pin, pb + D2S_WIFI_REG_DAT, d2s_wrd(pin, pb + D2S_WIFI_REG_DAT) & ~(1u << 2));
			d2s_wwr(elbi, 0x2cu, 0);
			IOLog("D2S WIFI: LINK DOWN linkup=%#x dbgH=%#x\n", linkup, d2s_wrd(elbi, 0x70u));
			goto out;
		}
		d2s_wwr(elbi, 0x2f0u, 0);
		uint32_t lnk = d2s_wrd(dbi, 0x80) >> 16;
		IOLog("D2S WIFI: LINK UP polls=%u linkup=%#x speed=%u width=%u\n",
		    n, linkup, lnk & 0xfu, (lnk >> 4) & 0x3fu);

		/* 6. Program CFG0 ATU and read BCM4375 PCIe config + BARs */
		d2s_wwr(dbi, 0x900, 1u);
		d2s_wwr(dbi, 0x90c, (uint32_t)D2S_WIFI_CFG0_PHYS);
		d2s_wwr(dbi, 0x910, 0);
		d2s_wwr(dbi, 0x914, (uint32_t)D2S_WIFI_CFG0_PHYS + D2S_WIFI_CFG0_SIZE - 1);
		d2s_wwr(dbi, 0x918, D2S_WIFI_ATU_BUS1);
		d2s_wwr(dbi, 0x91c, 0);
		d2s_wwr(dbi, 0x904, 4u);
		d2s_wwr(dbi, 0x908, 1u << 31);
		IODelay(10);

		volatile uint8_t *cfg = d2s_wmap(D2S_WIFI_CFG0_PHYS, D2S_WIFI_CFG0_SIZE, &dCfg, &mCfg);
		if (!cfg) { IOLog("D2S WIFI: cfg0 map failed\n"); goto out; }
		uint32_t id = d2s_wrd(cfg, 0x00), cmd = d2s_wrd(cfg, 0x04), cls = d2s_wrd(cfg, 0x08), sub = d2s_wrd(cfg, 0x2c);
		IOLog("D2S WIFI: EP id=%#x cmd=%#x class=%#x sub=%#x\n", id, cmd, cls, sub);
		if (id != D2S_WIFI_EP_ID) goto out;

		uint32_t size[6];
		for (unsigned i = 0; i < 6; i++) {
			unsigned o = 0x10 + i * 4;
			uint32_t old = d2s_wrd(cfg, o);
			d2s_wwr(cfg, o, 0xffffffffu);
			size[i] = d2s_wrd(cfg, o);
			d2s_wwr(cfg, o, old);
		}
		uint64_t next = D2S_WIFI_MEM_BASE, base[6] = { 0 };
		uint32_t sz[6] = { 0 };
		for (unsigned i = 0; i < 6; i++) {
			if (!size[i] || (size[i] & 1u)) continue;
			bool is64 = ((size[i] >> 1) & 3u) == 2u;
			sz[i] = ~(size[i] & ~0xfu) + 1;
			next = (next + sz[i] - 1) & ~(uint64_t)(sz[i] - 1);
			if (next + sz[i] - 1 > D2S_WIFI_MEM_LIMIT) goto out;
			base[i] = next;
			d2s_wwr(cfg, 0x10 + i * 4, (uint32_t)next);
			next += sz[i];
			if (is64) { d2s_wwr(cfg, 0x10 + (i + 1) * 4, 0); i++; }
		}
		d2s_wwr(dbi, 0x20, (D2S_WIFI_MEM_LIMIT & 0xfff00000u) | (D2S_WIFI_MEM_BASE >> 16));
		d2s_wwr(dbi, 0x24, 0x0000fff0u);
		d2s_wwr(dbi, 0x28, 0);
		d2s_wwr(dbi, 0x2c, 0);
		d2s_wwr(dbi, 0x900, 0);
		d2s_wwr(dbi, 0x904, 0);
		d2s_wwr(dbi, 0x90c, D2S_WIFI_MEM_BASE);
		d2s_wwr(dbi, 0x910, 0);
		d2s_wwr(dbi, 0x914, D2S_WIFI_MEM_LIMIT);
		d2s_wwr(dbi, 0x918, D2S_WIFI_MEM_BASE);
		d2s_wwr(dbi, 0x91c, 0);
		d2s_wwr(dbi, 0x908, 1u << 31);
		d2s_wwr(cfg, 0x04, (cmd & 0xffff0000u) | 6u);
		IODelay(10);
		IOLog("D2S WIFI: BAR0=%#llx/%#x BAR2=%#llx/%#x\n", base[0], sz[0], base[2], sz[2]);

		if (base[0] && sz[0] >= 0x1000) {
			volatile uint8_t *bar0 = d2s_wmap(base[0], 4096, &dBar0, &mBar0);
			if (bar0) {
				uint32_t chipid = d2s_wbp_rd(cfg, bar0, D2S_WIFI_BP_CHIPC);
				uint32_t erom = d2s_wbp_rd(cfg, bar0, D2S_WIFI_BP_CHIPC + 0xfc);
				IOLog("D2S WIFI: CHIP chip=%#x rev=%u pkg=%u erom=%#x\n",
				    chipid & 0xffffu, (chipid >> 16) & 0xfu, (chipid >> 20) & 0xfu, erom);
				uint32_t saveCtl = d2s_wbp_rd(cfg, bar0, D2S_WIFI_OTP_CTRL1);
				uint32_t saveRes = d2s_wbp_rd(cfg, bar0, D2S_WIFI_PMU_MINRES);
				d2s_wbp_wr(cfg, bar0, D2S_WIFI_OTP_CTRL1, 0x00fa0000u);
				d2s_wbp_wr(cfg, bar0, D2S_WIFI_PMU_MINRES, 0x0e4fffffu);
				uint32_t cis[D2S_WIFI_CIS_WORDS];
				for (unsigned i = 0; i < D2S_WIFI_CIS_WORDS; i++)
					cis[i] = d2s_wbp_rd(cfg, bar0, D2S_WIFI_CIS_START + i * 4);
				d2s_wbp_wr(cfg, bar0, D2S_WIFI_OTP_CTRL1, saveCtl);
				d2s_wbp_wr(cfg, bar0, D2S_WIFI_PMU_MINRES, saveRes);
				for (unsigned i = 0; i < D2S_WIFI_CIS_WORDS; i += 11) {
					IOLog("D2S WIFI: CIS[%02u] %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
					    i, cis[i], cis[i+1], cis[i+2], cis[i+3], cis[i+4], cis[i+5],
					    cis[i+6], cis[i+7], cis[i+8], cis[i+9], cis[i+10]);
				}
			}
		}
	}
out:
	d2s_wunmap(dBar0, mBar0); d2s_wunmap(dCfg, mCfg);
	d2s_wunmap(dS, mS); d2s_wunmap(dD, mD); d2s_wunmap(dC, mC); d2s_wunmap(dP, mP); d2s_wunmap(dE, mE);
	d2s_wunmap(dPmu, mPmu); d2s_wunmap(dPin, mPin); d2s_wunmap(dCmu, mCmu);
	d2s_wunmap(dAlive, mAlive); d2s_wunmap(dPeri, mPeri);
}

static void d2s_wifi_probe_start(void)
{
	int on = 1;
	PE_parse_boot_argn("d2s_wifi", &on, sizeof(on));
	if (!on) return;
	thread_t th;
	if (kernel_thread_start(d2s_wifi_probe_thread, nullptr, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
#endif /* D2S_WIFI_PROBE_H */
