/*
 * Early Exynos7580 ZT7538 bring-up probe.  The working native Linux
 * port uses I2C2 at 0x13850000, GPC3-0/1, GPA1-1 and S2MPU03 LDO33.
 * Opt-in touch logging enables only the proven S2MPU03 LDO33 supply and
 * observes ZT7538 contacts before userland. It never programs touch NVM.
 */
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void thread_terminate_self(void);
extern void sweet_hid_touch(int finger, int down, int x, int y);
void a5xelte_touch_probe(void);
static bool a5touch_controller_init(void);
static bool a5touch_report_packet(const uint8_t packet[34], unsigned *lines);
static void a5touch_release_contacts(void);

static vm_offset_t a5_touch_bus;
static vm_offset_t a5_touch_alive;
static vm_offset_t a5_touch_hsi;
static int a5_touch_sleep;
extern volatile int d2s_display_off;
static bool a5_touch_active[5];
static uint16_t a5_touch_x[5], a5_touch_y[5];

static uint16_t
a5touch_le16(const uint8_t *bytes)
{
	return (uint16_t)((unsigned)bytes[0] | ((unsigned)bytes[1] << 8));
}

static uint32_t
a5touch_read(vm_offset_t base, uint32_t offset)
{
	uint32_t value = *(volatile uint32_t *)(base + offset);
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

static void
a5touch_write(vm_offset_t base, uint32_t offset, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

/* Exynos7580 MIF HSI2C3 AUTO mode, matching Linux's 400 kHz timing. */
static void
a5pmic_bus_init(vm_offset_t hsi)
{
	a5touch_write(hsi, 0x00, 0x80000009u);
	a5touch_write(hsi, 0x00, 0x00000009u);
	a5touch_write(hsi, 0x48, 0); /* Linux disables the hardware timeout. */
	a5touch_write(hsi, 0x60, 0x78787800u);
	a5touch_write(hsi, 0x64, 0x3c007878u);
	a5touch_write(hsi, 0x68, 0x000000f0u);
	a5touch_write(hsi, 0x6c, 0x3cu);
	a5touch_write(hsi, 0x08, 0xfu);
	a5touch_write(hsi, 0x40, 0x80000000u);
	a5touch_write(hsi, 0x20, 0); /* Poll without an unregistered XNU IRQ. */
}

static bool
a5pmic_message(vm_offset_t hsi, bool receive, uint8_t *bytes,
    unsigned count, bool stop)
{
	uint32_t ctl;
	uint32_t cfg;
	uint32_t last_irq = 0;
	bool transfer_done = false;
	unsigned done = 0;
	if (!count || count > 4) {
		return false;
	}
	/* Exynos7580 is EXYNOS7: TRANS_STATUS[3:0] is an FSM state,
	 * not the Exynos5 completion/error bitmap. Linux uses INT_STATUS. */
	a5touch_write(hsi, 0x24, a5touch_read(hsi, 0x24));
	a5touch_write(hsi, 0x04, 3u | (count << (receive ? 4 : 16)));
	ctl = 9u | (receive ? 0x40u : 0x80u);
	a5touch_write(hsi, 0x70, 0x66u << 10);
	a5touch_write(hsi, 0x00, ctl);
	cfg = count | (receive ? 0x10000u : 0) | (stop ? 0x20000u : 0);
	/* GIC SPI for this controller is masked in the A5XELTE platform;
	 * enable the controller's status bits and service them by polling. */
	a5touch_write(hsi, 0x20, 0xf80u | (receive ? 0x42u : 1u));
	a5touch_write(hsi, 0x44, cfg | 0x80000000u);
	for (unsigned us = 0; us < 100000; us++) {
		uint32_t fifo = a5touch_read(hsi, 0x30);
		uint32_t irq = a5touch_read(hsi, 0x24);
		if (irq) {
			last_irq |= irq;
			a5touch_write(hsi, 0x24, irq);
		}
		if (irq & 0xf00u) {
			printf("A5XELTE TOUCH: PMIC HSI2C error rx=%d done=%u/%u irq=%#x state=%#x fifo=%#x\n",
			    receive, done, count, last_irq, a5touch_read(hsi, 0x50), fifo);
			goto fail;
		}
		if (irq & 0x80u) {
			transfer_done = true;
		}
		if (receive) {
			while (done < count && ((a5touch_read(hsi, 0x30) >> 16) & 0x7fu)) {
				bytes[done++] = (uint8_t)a5touch_read(hsi, 0x38);
			}
		} else {
			while (done < count && !(a5touch_read(hsi, 0x30) & (1u << 7))) {
				a5touch_write(hsi, 0x34, bytes[done++]);
			}
			if (done == count) {
				a5touch_write(hsi, 0x20, 0xf80u);
			}
		}
		if (done == count && transfer_done) {
			a5touch_write(hsi, 0x20, 0);
			if (stop) {
				for (unsigned n = 0; n < 100000; n++) {
					if (!(a5touch_read(hsi, 0x50) & (1u << 17))) {
						return true;
					}
					delay(1);
				}
				printf("A5XELTE TOUCH: PMIC STOP busy irq=%#x state=%#x\n",
				    last_irq, a5touch_read(hsi, 0x50));
				goto fail;
			}
			return true;
		}
		delay(1);
	}
	printf("A5XELTE TOUCH: PMIC HSI2C timeout rx=%d done=%u/%u irq=%#x state=%#x fifo=%#x\n",
	    receive, done, count, last_irq | a5touch_read(hsi, 0x24),
	    a5touch_read(hsi, 0x50), a5touch_read(hsi, 0x30));
fail:
	a5touch_write(hsi, 0x20, 0);
	a5pmic_bus_init(hsi);
	return false;
}

static bool
a5pmic_read(vm_offset_t hsi, uint8_t reg, uint8_t *value)
{
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		uint8_t address = reg;
		if (a5pmic_message(hsi, false, &address, 1, false) &&
		    a5pmic_message(hsi, true, value, 1, true)) {
			return true;
		}
		delay(1000);
	}
	return false;
}

static bool
a5pmic_write(vm_offset_t hsi, uint8_t reg, uint8_t value)
{
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		uint8_t data[2] = {reg, value};
		if (a5pmic_message(hsi, false, data, 2, true)) {
			return true;
		}
		delay(1000);
	}
	return false;
}

static bool
a5touch_power_on(vm_offset_t mifpins)
{
	vm_offset_t hsi = ml_io_map(0x104c0000, 0x2000);
	uint32_t old_con;
	uint32_t old_pud;
	uint8_t id = 0xff;
	uint8_t ldo = 0xff;
	uint8_t check = 0xff;
	if (!hsi) {
		printf("A5XELTE TOUCH: PMIC HSI2C mapping failed\n");
		return false;
	}
	old_con = a5touch_read(mifpins, 0);
	old_pud = a5touch_read(mifpins, 8);
	a5touch_write(mifpins, 8, (old_pud & ~0xfu) | 0xfu);
	a5touch_write(mifpins, 0, (old_con & ~0xffu) | 0x22u);
	delay(100);
	a5pmic_bus_init(hsi);
	if (!a5pmic_read(hsi, 0x00, &id) ||
	    !a5pmic_read(hsi, 0x4e, &ldo)) {
		printf("A5XELTE TOUCH: PMIC identity/control read failed\n");
		goto fail;
	}
	printf("A5XELTE TOUCH: S2MPU03 ID=%#x LDO33=%#x\n", id, ldo);
	/* Working Linux device read ID 0x02 and LDO33 0x3c before enable. */
	if (id != 0x02 || (ldo & 0x3fu) != 0x3cu) {
		printf("A5XELTE TOUCH: unexpected PMIC or LDO33 voltage, leave off\n");
		goto fail;
	}
	if (!(ldo & 0xc0u)) {
		if (!a5pmic_write(hsi, 0x4e, ldo | 0xc0u)) {
			printf("A5XELTE TOUCH: LDO33 enable failed\n");
			goto fail;
		}
	}
	if (!a5pmic_read(hsi, 0x4e, &check) || check != (ldo | 0xc0u)) {
		printf("A5XELTE TOUCH: LDO33 readback failed value=%#x\n", check);
		goto fail;
	}
	printf("A5XELTE TOUCH: LDO33 enabled at 3.3 V, readback=%#x\n", check);
	a5_touch_hsi = hsi;
	delay(15000);
	return true;
fail:
	a5touch_write(mifpins, 0, old_con);
	a5touch_write(mifpins, 8, old_pud);
	return false;
}

/* S3C2440 I2C2: one bounded message, with STOP between Zinitix phases. */
static bool
a5touch_wait_irq(vm_offset_t i2c)
{
	for (unsigned n = 0; n < 20000; n++) {
		if (a5touch_read(i2c, 0) & 0x10u) {
			return true;
		}
		delay(1);
	}
	return false;
}

static void
a5touch_clear_irq(vm_offset_t i2c)
{
	a5touch_write(i2c, 0, a5touch_read(i2c, 0) & ~0x10u);
}

static void
a5touch_stop(vm_offset_t i2c)
{
	a5touch_write(i2c, 4, a5touch_read(i2c, 4) & ~0x20u);
	a5touch_clear_irq(i2c);
	for (unsigned n = 0; n < 5000; n++) {
		if (!(a5touch_read(i2c, 4) & 0x20u)) {
			break;
		}
		delay(1);
	}
}

static bool
a5touch_message(vm_offset_t i2c, bool receive, uint8_t *bytes, unsigned count)
{
	const uint32_t mode = receive ? 0x90u : 0xd0u;
	bool ok = false;
	if (!count || count > 34) {
		return false;
	}
	for (unsigned n = 0; n < 5000; n++) {
		if (!(a5touch_read(i2c, 4) & 0x20u)) {
			break;
		}
		if (n == 4999) {
			printf("A5XELTE TOUCH: I2C2 busy before message\n");
			return false;
		}
		delay(1);
	}
	/* Conservative divider; the working Linux controller also sets ACK/IRQ. */
	a5touch_write(i2c, 0, 0xe3u);
	a5touch_write(i2c, 0x10, 7u); /* S3C2440 SDA delay/filter */
	a5touch_write(i2c, 4, mode);
	a5touch_write(i2c, 0xc, 0x40u | (receive ? 1u : 0u));
	delay(1);
	a5touch_write(i2c, 4, mode | 0x20u);
	if (!a5touch_wait_irq(i2c)) {
		printf("A5XELTE TOUCH: I2C2 address timeout stat=%#x con=%#x\n",
		    a5touch_read(i2c, 4), a5touch_read(i2c, 0));
		goto out;
	}
	if (a5touch_read(i2c, 4) & 1u) {
		printf("A5XELTE TOUCH: I2C2 address NACK stat=%#x\n",
		    a5touch_read(i2c, 4));
		goto out;
	}
	for (unsigned n = 0; n < count; n++) {
		if (receive) {
			if (n + 1 == count) {
				a5touch_write(i2c, 0, a5touch_read(i2c, 0) & ~0x80u);
			}
		} else {
			a5touch_write(i2c, 0xc, bytes[n]);
			delay(1);
		}
		a5touch_clear_irq(i2c);
		if (!a5touch_wait_irq(i2c)) {
			printf("A5XELTE TOUCH: I2C2 data timeout byte=%u stat=%#x\n",
			    n, a5touch_read(i2c, 4));
			goto out;
		}
		if (receive) {
			bytes[n] = (uint8_t)a5touch_read(i2c, 0xc);
		} else if (a5touch_read(i2c, 4) & 1u) {
			printf("A5XELTE TOUCH: I2C2 data NACK byte=%u stat=%#x\n",
			    n, a5touch_read(i2c, 4));
			goto out;
		}
	}
	ok = true;
out:
	a5touch_stop(i2c);
	return ok;
}

static void
a5touch_chip_code_trial(vm_offset_t nfc)
{
	vm_offset_t i2c = ml_io_map(0x13850000, 0x1000);
	uint32_t old_con;
	uint32_t old_pud;
	uint8_t reg[2] = {0x00, 0xcc};
	uint8_t code[2] = {0, 0};
	bool sent;
	bool got;
	if (!i2c) {
		printf("A5XELTE TOUCH: I2C2 mapping failed\n");
		return;
	}
	old_con = a5touch_read(nfc, 0);
	old_pud = a5touch_read(nfc, 8);
	/* GPC3-0/1: Linux touch_bus function 2 and PUD 3; preserve other pins. */
	a5touch_write(nfc, 8, (old_pud & ~0xfu) | 0xfu);
	a5touch_write(nfc, 0, (old_con & ~0xffu) | 0x22u);
	delay(100);
	sent = a5touch_message(i2c, false, reg, sizeof(reg));
	if (sent) {
		delay(75); /* ZT7538 requires a STOP and 50 us before receive. */
	}
	got = sent && a5touch_message(i2c, true, code, sizeof(code));
	printf("A5XELTE TOUCH: I2C2 chip-code sent=%d received=%d value=%#x stat=%#x con=%#x\n",
	    sent, got, (unsigned)code[0] | ((unsigned)code[1] << 8),
	    a5touch_read(i2c, 4), a5touch_read(i2c, 0));
	a5touch_write(nfc, 0, old_con);
	a5touch_write(nfc, 8, old_pud);
}

static bool
a5touch_send(uint8_t *data, unsigned length)
{
	for (unsigned attempt = 0; attempt < 8; attempt++) {
		if (a5touch_message(a5_touch_bus, false, data, length)) {
			return true;
		}
		delay(1100);
	}
	return false;
}

static bool
a5touch_cmd(uint16_t reg)
{
	uint8_t data[2] = {(uint8_t)reg, (uint8_t)(reg >> 8)};
	bool ok = a5touch_send(data, 2);
	delay(20);
	return ok;
}

static bool
a5touch_write_reg(uint16_t reg, uint16_t value)
{
	uint8_t data[4] = {(uint8_t)reg, (uint8_t)(reg >> 8),
	    (uint8_t)value, (uint8_t)(value >> 8)};
	bool ok = a5touch_send(data, 4);
	delay(20);
	return ok;
}

static bool
a5touch_read_reg(uint16_t reg, uint8_t *data, unsigned length)
{
	uint8_t address[2] = {(uint8_t)reg, (uint8_t)(reg >> 8)};
	if (!a5touch_send(address, 2)) {
		return false;
	}
	delay(75); /* The ZT7538 requires STOP then at least 50 us. */
	if (!a5touch_message(a5_touch_bus, true, data, length)) {
		return false;
	}
	delay(20);
	return true;
}

static bool
a5touch_read_u16(uint16_t reg, uint16_t *value)
{
	uint8_t data[2] = {0, 0};
	if (!a5touch_read_reg(reg, data, sizeof(data))) {
		return false;
	}
	*value = a5touch_le16(data);
	return true;
}

static void
a5touch_sleep_5ms(void)
{
	uint64_t deadline;
	clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&a5_touch_sleep, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
a5touch_recover(void)
{
	uint8_t ldo = 0;
	uint8_t check = 0;
	a5touch_release_contacts();
	if (!a5_touch_hsi || !a5pmic_read(a5_touch_hsi, 0x4e, &ldo) ||
	    (ldo & 0x3fu) != 0x3cu ||
	    !a5pmic_write(a5_touch_hsi, 0x4e, ldo & ~0xc0u)) {
		printf("A5XELTE TOUCH: LDO33 recovery power-off failed\n");
		return false;
	}
	delay(50000);
	if (!a5pmic_write(a5_touch_hsi, 0x4e, ldo | 0xc0u) ||
	    !a5pmic_read(a5_touch_hsi, 0x4e, &check) || check != (ldo | 0xc0u)) {
		printf("A5XELTE TOUCH: LDO33 recovery power-on failed value=%#x\n", check);
		return false;
	}
	delay(50000);
	return a5touch_controller_init();
}

static void
a5touch_log_thread(void *arg, wait_result_t result)
{
	unsigned lines = 0;
	unsigned errors = 0;
	unsigned idle_ticks = 0;
	unsigned recoveries = 0;
	(void)arg;
	(void)result;
	printf("A5XELTE TOUCH: contact HID worker started (GPA1-1)\n");
	for (;;) {
		/* ZT7538 holds INTN low until CLEAR_INT_STATUS. */
		if (!(a5touch_read(a5_touch_alive, 0x24) & 2u)) {
			uint8_t packet[34] = {0};
			bool read_ok = a5touch_read_reg(0x0080, packet, sizeof(packet));
			bool ack_ok = a5touch_cmd(0x0003);
			idle_ticks = 0;
			if (!read_ok || !ack_ok ||
			    (read_ok && ack_ok && !a5touch_report_packet(packet, &lines))) {
				if (++errors <= 8) {
					printf("A5XELTE TOUCH: packet/ACK failed read=%d ack=%d errors=%u\n",
					    read_ok, ack_ok, errors);
				}
			} else {
				errors = 0;
			}
		} else if (idle_ticks < 600) {
			idle_ticks++;
		}
		if (errors >= 8 || idle_ticks >= 600) {
			printf("A5XELTE TOUCH: recovery reason=%s attempt=%u\n",
			    errors >= 8 ? "transfer" : "health IRQ", recoveries + 1);
			if (!a5touch_recover() && ++recoveries >= 3) {
				printf("A5XELTE TOUCH: worker stopped after recovery failures\n");
				break;
			}
			errors = 0;
			idle_ticks = 0;
		}
		a5touch_sleep_5ms();
	}
	a5touch_release_contacts();
	thread_terminate_self();
}

static void
a5touch_release_contacts(void)
{
	for (unsigned slot = 0; slot < 5; slot++) {
		if (a5_touch_active[slot]) {
			sweet_hid_touch(slot, 0, a5_touch_x[slot], a5_touch_y[slot]);
			a5_touch_active[slot] = false;
		}
	}
}

/* Native Linux mode-0 packet policy, followed by the existing iOS HID
 * digitizer service.  A heartbeat leaves all slots unchanged. */
static bool
a5touch_report_packet(const uint8_t packet[34], unsigned *lines)
{
	uint16_t status = a5touch_le16(packet);
	unsigned count = packet[2];
	if (status == 0) {
		return true;
	}
	if (status == 0xffffu || status == 1u || (status & (1u << 13)) || count > 5) {
		printf("A5XELTE TOUCH: corrupt packet status=%#x count=%u\n", status, count);
		return false;
	}
	for (unsigned slot = 0; slot < 5; slot++) {
		unsigned at = 4 + 6 * slot;
		uint16_t x = a5touch_le16(packet + at);
		uint16_t y = a5touch_le16(packet + at + 2);
		unsigned sub = packet[at + 5];
		bool active = (status & (1u << 11)) && !(status & 0x30u) &&
		    (sub & 1u) && !(sub & 8u) && x <= 1080 && y <= 1920;
		if (active) {
			if (*lines < 256 && (!a5_touch_active[slot] ||
			    a5_touch_x[slot] != x || a5_touch_y[slot] != y)) {
				printf("A5XELTE TOUCH: contact slot=%u x=%u y=%u width=%u flags=%#x status=%#x\n",
				    slot, x, y, packet[at + 4], sub, status);
				(*lines)++;
			}
			a5_touch_x[slot] = x;
			a5_touch_y[slot] = y;
			a5_touch_active[slot] = true;
			sweet_hid_touch(slot, 1, x, y);
		} else if (a5_touch_active[slot]) {
			sweet_hid_touch(slot, 0, a5_touch_x[slot], a5_touch_y[slot]);
			a5_touch_active[slot] = false;
		}
	}
	return true;
}

static bool
a5touch_controller_init(void)
{
	uint16_t chip = 0;
	uint16_t crc = 0;
	uint16_t x = 0;
	uint16_t y = 0;
	/* Native ZT7538 power-on sequence; abort on each failed transfer. */
	if (!a5touch_write_reg(0xc000, 1) ||
	    !a5touch_read_u16(0xcc00, &chip) || chip != 0xe538) {
		printf("A5XELTE TOUCH: chip-code failed value=%#x\n", chip);
		goto fail;
	}
	printf("A5XELTE TOUCH: ZT7538 chip-code=%#x\n", chip);
	if (!a5touch_cmd(0xc004) || !a5touch_write_reg(0xc002, 1)) {
		printf("A5XELTE TOUCH: firmware init sequence failed\n");
		goto fail;
	}
	delay(2000);
	if (!a5touch_write_reg(0xc001, 1)) {
		printf("A5XELTE TOUCH: program start failed\n");
		goto fail;
	}
	delay(150000);
	if (!a5touch_read_u16(0x012c, &crc) || crc != 0x55aau ||
	    !a5touch_read_u16(0x00c0, &x) || !a5touch_read_u16(0x00c1, &y)) {
		printf("A5XELTE TOUCH: firmware CRC/geometry failed crc=%#x x=%u y=%u\n",
		    crc, x, y);
		goto fail;
	}
	printf("A5XELTE TOUCH: firmware CRC=%#x geometry=%ux%u\n", crc, x, y);
	if (!a5touch_cmd(0x0000) || !a5touch_write_reg(0x00f0, 0) ||
	    !a5touch_write_reg(0x0010, 0) ||
	    !a5touch_write_reg(0x00f0, 0x003f)) {
		printf("A5XELTE TOUCH: mode 0 setup failed\n");
		goto fail;
	}
	for (unsigned n = 0; n < 10; n++) {
		if (!a5touch_cmd(0x0003)) {
			printf("A5XELTE TOUCH: interrupt queue ACK failed\n");
			goto fail;
		}
	}
	if (!a5touch_write_reg(0x00f1, 100)) {
		printf("A5XELTE TOUCH: heartbeat setup failed\n");
		goto fail;
	}
	printf("A5XELTE TOUCH: mode 0 ready, INTN=%u\n",
	    (unsigned)!!(a5touch_read(a5_touch_alive, 0x24) & 2u));
	return true;
fail:
	return false;
}

static void
a5touch_start_early(vm_offset_t nfc, vm_offset_t alive)
{
	uint32_t con;
	uint32_t pud;
	thread_t thread;
	a5_touch_bus = ml_io_map(0x13850000, 0x1000);
	a5_touch_alive = alive;
	if (!a5_touch_bus) {
		printf("A5XELTE TOUCH: I2C2 mapping failed\n");
		return;
	}
	con = a5touch_read(nfc, 0);
	pud = a5touch_read(nfc, 8);
	a5touch_write(nfc, 8, (pud & ~0xfu) | 0xfu);
	a5touch_write(nfc, 0, (con & ~0xffu) | 0x22u);
	delay(100);
	if (!a5touch_controller_init()) {
		a5touch_write(nfc, 0, con);
		a5touch_write(nfc, 8, pud);
		return;
	}
	if (kernel_thread_start(a5touch_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("A5XELTE TOUCH: contact thread start failed\n");
	}
}

#if defined(DREAMLTE)
/*
 * Galaxy S8 I2C devices, polled (no XNU interrupt routing for them).
 * The loader (shim/dreamlte) ungates both USI blocks with their clock on
 * OSCCLK, sets USI v1 I2C mode and the pins, and powers the touch rails.
 *
 * Touch: Samsung S6SY761 at 0x48 on hsi2c_23 (USI09, 0x108e0000), its
 * interrupt gpa1-0 active low (boot 26: boot status 0x20, device id
 * 0xac3761). Event protocol from mainline s6sy761.c; raw 0..4095 axes go
 * to SweetHIDTouch's 1080x1920 grid.
 *
 * Battery: MAX77865 on hsi2c_32 (USI13 second HSI2C, 0x10970000), fuel
 * gauge 0x36 and charger 0x69 (Samsung max77865_fuelgauge.c/_charger.c).
 */
#if defined(D2S)
/* Note 10+: S6SY771 on hsi2c_10, interrupt gpa1-0 (GPA1 DAT at 0x024). */
#define S8TS_HSI2C_PA           D2S_TOUCH_HSI2C_PHYS
#define S8BAT_HSI2C_PA          0x10970000u
#define S8TS_ALIVE_PA           D2S_ALIVE_PHYS
#define S8TS_GPA1_DAT           0x24u
#else
#define S8TS_HSI2C_PA           0x108e0000u
#define S8BAT_HSI2C_PA          0x10970000u
#define S8TS_ALIVE_PA           0x164b0000u
#define S8TS_GPA1_DAT           0x44u
#endif
#define S8TS_ADDR               0x48u
#define S8BAT_FG                0x36u
#define S8BAT_CHG               0x69u
#define S8TS_FINGERS            10
#define S8_I2C_CLKIN            26000000u
#define S8_I2C_SCL_HZ           400000u

#if defined(D2S)
/*
 * S6SY771 (Samsung sec_ts y771_d): same commands as the S6SY761, but 16-byte
 * events (struct sec_ts_event_coordinate). Bytes 0-3 hold eid/tid/state and
 * the 12-bit x/y exactly as on the S6SY761; byte 7 bits 0-4 = left_event.
 */
#define S8TS_EVENT_SIZE         16
#define S8TS_LEFT_MASK          0x1fu
static uint32_t s8ts_scale = 1;          /* boot-arg d2sfb_scale, as AppleCLCD */
#else
#define S8TS_EVENT_SIZE         8
#define S8TS_LEFT_MASK          0x3fu
#endif
static vm_offset_t s8ts_i2c, s8ts_alive;
#if !defined(D2S)
static vm_offset_t s8bat_i2c;
#endif
static int s8ts_sleep;
static int s8ts_native;         /* sweetfb_native: iOS sees the whole panel */
static bool s8ts_down[S8TS_FINGERS];
static uint16_t s8ts_x[S8TS_FINGERS], s8ts_y[S8TS_FINGERS];

#if defined(D2S)
/*
 * Exynos 9820 HSI2C, as Samsung's 9820 i2c-exynos5.c. The SCL-high and
 * start-hold timing fields are bit masks there, not the cycle counts of the
 * 8895/mainline driver below; stock Android logs FS1 0x01f0ff00,
 * FS2 0x030003e0, FS3 0x00210000 for this bus at 200 MHz. The loader runs
 * the USI clock from OSCCLK, so at 26 MHz: div 4, SCL-high 0xf0,
 * start-hold 0xf8. hsi2c_10 has samsung,stop-after-trans (STOP after every
 * message) and samsung,scl-clk-stretching (wait for master state INIT).
 */
static void
s8i2c_reset(vm_offset_t bus)
{
	unsigned div = (S8_I2C_CLKIN / (S8_I2C_SCL_HZ * 15)) & 0xff;
	unsigned n = (9 * (S8_I2C_CLKIN / 1000000)) / ((div + 1) * 10);
	a5touch_write(bus, 0x00, a5touch_read(bus, 0x00) | (1u << 31));
	a5touch_write(bus, 0x00, a5touch_read(bus, 0x00) & ~(1u << 31));
	a5touch_write(bus, 0x60, 0x0100ff00u | ((0xffffffffu >> (n - 1) << (n - 1)) & 0xff) << 16);
	a5touch_write(bus, 0x64, 0x03000300u | ((0xffffffffu >> n << n) & 0xff));
	a5touch_write(bus, 0x68, div << 16);
	a5touch_write(bus, 0x00, 1u << 3);
	a5touch_write(bus, 0x08, 0xffffff);
	a5touch_write(bus, 0x40, a5touch_read(bus, 0x40) | (1u << 31));
}

static unsigned s8i2c_fails;

static bool
s8i2c_fail(vm_offset_t bus, unsigned why)
{
	if (++s8i2c_fails <= 8) {
		printf("S8 TOUCH: i2c fail %#x int %#x trans %#x fifo %#x\n", why,
		    a5touch_read(bus, 0x24), a5touch_read(bus, 0x50), a5touch_read(bus, 0x30));
	}
	return false;
}

/* One message, polled, as exynos5_i2c_xfer_msg with stop-after-trans. */
static bool
s8i2c_msg(vm_offset_t bus, unsigned addr, bool rd, uint8_t *buf, unsigned len)
{
	uint32_t ctl = a5touch_read(bus, 0x00) & ~0xc0u;
	uint32_t ac = a5touch_read(bus, 0x44) & ~(0xffffu | (1u << 16) | (1u << 31));
	unsigned trig = len < 8 ? len : 8;
	unsigned i = 0, us;
	a5touch_write(bus, 0x48, a5touch_read(bus, 0x48) & ~(1u << 31));
	a5touch_write(bus, 0x04, 3 | trig << 4 | trig << 16);
	ctl |= rd ? 0x40u : 0x80u;
	ac |= (rd ? (1u << 16) : 0) | (1u << 17) | len;
	a5touch_write(bus, 0x24, a5touch_read(bus, 0x24));
	a5touch_write(bus, 0x70, 7u << 24 | (addr & 0x7f) << 10);
	a5touch_write(bus, 0x00, ctl);
	a5touch_write(bus, 0x20, 0xf80u);
	a5touch_write(bus, 0x44, ac);
	a5touch_write(bus, 0x44, a5touch_read(bus, 0x44) | (1u << 31));
	for (us = 0; us < 50000; us++) {
		uint32_t s = a5touch_read(bus, 0x24);
		if (s & 0xf00u) {
			return s8i2c_fail(bus, 1);
		}
		if (rd) {
			while (i < len && !(a5touch_read(bus, 0x30) & (1u << 24))) {
				buf[i++] = (uint8_t)a5touch_read(bus, 0x38);
			}
			if (i == len) {
				break;
			}
		} else {
			while (i < len && (a5touch_read(bus, 0x30) & 0x7fu) < 64) {
				a5touch_write(bus, 0x34, buf[i++]);
			}
			if (i == len && (s & 0x80u) && (a5touch_read(bus, 0x30) & (1u << 8))) {
				a5touch_write(bus, 0x24, s);
				break;
			}
		}
		delay(1);
	}
	if (us == 50000) {
		return s8i2c_fail(bus, rd ? 0x100 | i : 3);
	}
	for (us = 0; (a5touch_read(bus, 0x50) & 0xfu) != 1; us++) {
		if (us == 100000) {
			return s8i2c_fail(bus, 4);
		}
		delay(1);
	}
	return true;
}

static bool
s8i2c_xfer(vm_offset_t bus, unsigned addr, const uint8_t *w, unsigned wlen,
    uint8_t *r, unsigned rlen)
{
	if ((wlen && !s8i2c_msg(bus, addr, false, __DECONST(uint8_t *, w), wlen)) ||
	    (rlen && !s8i2c_msg(bus, addr, true, r, rlen))) {
		s8i2c_reset(bus);
		return false;
	}
	return true;
}
#else
/* i2c-exynos5.c: reset, Exynos8895 fast-mode timing, master auto mode. */
static void
s8i2c_reset(vm_offset_t bus)
{
	a5touch_write(bus, 0x00, a5touch_read(bus, 0x00) | (1u << 31));
	a5touch_write(bus, 0x00, a5touch_read(bus, 0x00) & ~(1u << 31));
	unsigned ftl = (a5touch_read(bus, 0x40) >> 16) & 7;
	unsigned temp = S8_I2C_CLKIN / S8_I2C_SCL_HZ - (ftl + 3) * 2;
	unsigned div = temp / 512;
	unsigned cyc = (temp + ((ftl + 3) % (div + 1)) * 2) / (div + 1) - 2;
	unsigned l = cyc * 64 / 100, h = cyc - l;
	a5touch_write(bus, 0x60, l << 24 | l << 16 | l << 8);
	a5touch_write(bus, 0x64, (l / 2) << 24 | l << 8 | h);
	a5touch_write(bus, 0x68, div << 16 | cyc);
	a5touch_write(bus, 0x6c, l / 2);
	a5touch_write(bus, 0x48, a5touch_read(bus, 0x48) & ~(1u << 31));
	a5touch_write(bus, 0x00, 0x9);
	a5touch_write(bus, 0x08, 0xf);
	a5touch_write(bus, 0x40, a5touch_read(bus, 0x40) | (1u << 31));
}

/* INT_STATUS: bit 7 TRANS_DONE, bits 8-11 abort/no-ack/no-dev/timeout. */
static bool
s8i2c_wait_done(vm_offset_t bus)
{
	for (unsigned us = 0; us < 20000; us++) {
		uint32_t s = a5touch_read(bus, 0x24);
		if (s & 0xf80u) {
			a5touch_write(bus, 0x24, s);
			return !(s & 0xf00u);
		}
		delay(1);
	}
	return false;
}

/* Write wlen bytes, then read rlen bytes (repeated start); STOP at the end. */
static bool
s8i2c_xfer(vm_offset_t bus, unsigned addr, const uint8_t *w, unsigned wlen,
    uint8_t *r, unsigned rlen)
{
	a5touch_write(bus, 0x24, a5touch_read(bus, 0x24));
	a5touch_write(bus, 0x70, addr << 10);
	a5touch_write(bus, 0x20, 0xf80u);
	if (wlen) {
		a5touch_write(bus, 0x04, 3);
		a5touch_write(bus, 0x00, 0x9 | 0x80);
		a5touch_write(bus, 0x44, (rlen ? 0 : (1u << 17)) | wlen | (1u << 31));
		for (unsigned i = 0; i < wlen; i++) {
			for (unsigned n = 0; n < 1000 && (a5touch_read(bus, 0x30) & (1u << 7)); n++) {
				delay(1);
			}
			a5touch_write(bus, 0x34, w[i]);
		}
		if (!s8i2c_wait_done(bus)) {
			goto fail;
		}
	}
	if (rlen) {
		a5touch_write(bus, 0x04, 3);
		a5touch_write(bus, 0x00, 0x9 | 0x40);
		a5touch_write(bus, 0x44, (1u << 16) | (1u << 17) | rlen | (1u << 31));
		for (unsigned i = 0; i < rlen; i++) {
			unsigned n = 0;
			while ((a5touch_read(bus, 0x30) & (1u << 24)) && n++ < 20000) {
				delay(1);
			}
			if (a5touch_read(bus, 0x30) & (1u << 24)) {
				goto fail;
			}
			r[i] = (uint8_t)a5touch_read(bus, 0x38);
		}
		if (!s8i2c_wait_done(bus)) {
			goto fail;
		}
	}
	a5touch_write(bus, 0x00, 0x9);
	return true;
fail:
	s8i2c_reset(bus);
	return false;
}
#endif /* D2S */

static bool
s8ts_cmd_read(uint8_t cmd, uint8_t *r, unsigned rlen)
{
	return s8i2c_xfer(s8ts_i2c, S8TS_ADDR, &cmd, 1, r, rlen);
}

static void
s8ts_report(const uint8_t *ev)
{
	if ((ev[0] & 3) != 0 || !(ev[0] & 0x3c)) {
		return;         /* status/info event, or no touch id */
	}
	unsigned tid = ((ev[0] & 0x3cu) >> 2) - 1;
	unsigned state = (ev[0] & 0xc0u) >> 6;
	if (tid >= S8TS_FINGERS) {
		return;
	}
	unsigned x = ((unsigned)ev[1] << 4) | (ev[3] >> 4);
	unsigned y = ((unsigned)ev[2] << 4) | (ev[3] & 0xf);
#if defined(D2S)
	/*
	 * Raw 0..4095 covers the 1440x3040 panel. SweetHID takes 1080x1920 for
	 * the whole iOS display; AppleCLCD maps that display onto the panel per
	 * d2sfb_scale: 1 stretched over it, 2 1404 wide with 18 px bars, 0 1:1
	 * centred.
	 */
	if (s8ts_native || s8ts_scale == 1) {
		x = x * 1080 / 4096;
		y = y * 1920 / 4096;
	} else {
		int lw = s8ts_scale == 2 ? 1404 : 1125, lh = s8ts_scale == 2 ? 3040 : 2436;
		int px = (int)(x * 1440 / 4096) - (1440 - lw) / 2;
		int py = (int)(y * 3040 / 4096) - (3040 - lh) / 2;
		px = px < 0 ? 0 : (px > lw - 1 ? lw - 1 : px);
		py = py < 0 ? 0 : (py > lh - 1 ? lh - 1 : py);
		x = (unsigned)px * 1080 / (unsigned)lw;
		y = (unsigned)py * 1920 / (unsigned)lh;
	}
#else
	if (s8ts_native) {
		x = x * 1080 / 4096;
		y = y * 1920 / 4096;
	} else {
		/* 1125x2436 is shown centered on the 1440x2960 panel. */
		int px = (int)(x * 1440 / 4096) - (1440 - 1125) / 2;
		int py = (int)(y * 2960 / 4096) - (2960 - 2436) / 2;
		px = px < 0 ? 0 : (px > 1124 ? 1124 : px);
		py = py < 0 ? 0 : (py > 2435 ? 2435 : py);
		x = (unsigned)px * 1080 / 1125;
		y = (unsigned)py * 1920 / 2436;
	}
#endif
	if (state == 1 || state == 2) {             /* press, move */
		if (!s8ts_down[tid]) {
			printf("S8 TOUCH: down id=%u x=%u y=%u\n", tid, x, y);
		}
		s8ts_down[tid] = true;
		s8ts_x[tid] = (uint16_t)x;
		s8ts_y[tid] = (uint16_t)y;
		if (tid < 5) {
			sweet_hid_touch((int)tid, 1, (int)x, (int)y);
		}
	} else if (state == 3 && s8ts_down[tid]) { /* release */
		s8ts_down[tid] = false;
		if (tid < 5) {
			sweet_hid_touch((int)tid, 0, s8ts_x[tid], s8ts_y[tid]);
		}
	}
}

static void
s8ts_wait(unsigned ms)
{
	if (d2s_display_off && ms < 250) {
		ms = 250;
	}
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&s8ts_sleep, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
s8ts_thread(void *arg, wait_result_t result)
{
	uint8_t buf[S8TS_EVENT_SIZE * 32];
	unsigned errors = 0;
	(void)arg;
	(void)result;
	printf("S8 TOUCH: worker started\n");
	for (;;) {
		/* INT is level low while events are queued. */
		if (a5touch_read(s8ts_alive, S8TS_GPA1_DAT) & 1u) {
			s8ts_wait(8);
			continue;
		}
		if (!s8ts_cmd_read(0x60, buf, S8TS_EVENT_SIZE)) {  /* READ_ONE_EVENT */
			if (++errors <= 8 || !(errors & 255)) {
				printf("S8 TOUCH: event read failed (%u)\n", errors);
			}
			s8ts_wait(20);
			continue;
		}
		unsigned left = buf[7] & S8TS_LEFT_MASK;
		if (buf[0] && left && left < 32 &&
		    !s8ts_cmd_read(0x61, buf + S8TS_EVENT_SIZE, left * S8TS_EVENT_SIZE)) {   /* READ_ALL_EVENT */
			left = 0;
		}
		if (!buf[0]) {
			s8ts_wait(4);       /* INT low with an empty queue */
			continue;
		}
		for (unsigned i = 0; i <= left; i++) {
			if (buf[i * S8TS_EVENT_SIZE]) {
				s8ts_report(buf + i * S8TS_EVENT_SIZE);
			}
		}
		errors = 0;
	}
}

int dreamlte_battery_read(unsigned *percent, unsigned *mv, int *ma,
    int *external, int *charging, int *full);

#if defined(D2S)
/*
 * Galaxy Note 10+ (d2s, Exynos 9825): read-only MAX77705 fuel gauge & charger
 * via GPIO bit-bang I2C on hsi2c_45's pins (pinctrl@15C30000: SCL gpm12-0
 * +0x180, SDA gpm13-0 +0x1A0). Safe open-drain state machine adapted from
 * ios-b1lte B2LBattery.h (BSD-2-Clause) and Jesvi-iOS redwood_max77705.c:
 * never sends a data byte, verifies released lines high before every edge,
 * and stops permanently if the bus is held low.
 */
#define D2S_CMGP_PA             0x15c30000u
#define D2S_BATT_SCL            0x180u
#define D2S_BATT_SDA            0x1a0u

static vm_offset_t d2s_cmgp;
static bool d2s_batt_dead;
static bool d2s_batt_stuck;

static uint32_t
d2s_bb_rd(uint32_t off)
{
	return a5touch_read(d2s_cmgp, off);
}

static void
d2s_bb_wr(uint32_t off, uint32_t v)
{
	a5touch_write(d2s_cmgp, off, v);
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
d2s_bb_mode(uint32_t off, uint32_t low)
{
	d2s_bb_wr(off, (d2s_bb_rd(off) & ~0xfu) | low);
	delay(5);
}

static bool
d2s_bb_high(uint32_t off)
{
	return (d2s_bb_rd(off + 4) & 1u) != 0;
}

static void
d2s_bb_scl_rel(void)
{
	d2s_bb_mode(D2S_BATT_SCL, 0);
	for (unsigned i = 0; i < 1000 && !d2s_bb_high(D2S_BATT_SCL); ++i) {
		delay(1);
	}
	if (!d2s_bb_high(D2S_BATT_SCL)) {
		d2s_batt_stuck = true;
	}
}

static bool
d2s_bb_start(void)
{
	d2s_bb_mode(D2S_BATT_SDA, 0);
	d2s_bb_scl_rel();
	if (!d2s_bb_high(D2S_BATT_SDA)) {
		d2s_batt_stuck = true;
	}
	if (d2s_batt_stuck) {
		return false;
	}
	d2s_bb_wr(D2S_BATT_SDA, (d2s_bb_rd(D2S_BATT_SDA) & ~0xfu) | 1u);
	bool seen = d2s_bb_high(D2S_BATT_SCL);
	delay(5);
	if (!seen || !d2s_bb_high(D2S_BATT_SCL)) {
		d2s_batt_stuck = true;
		return false;
	}
	d2s_bb_mode(D2S_BATT_SCL, 1);
	return true;
}

static bool
d2s_bb_put(uint8_t v)
{
	for (int i = 7; i >= 0; --i) {
		bool one = ((v >> i) & 1) != 0;
		d2s_bb_mode(D2S_BATT_SDA, one ? 0 : 1);
		d2s_bb_scl_rel();
		if (one && !d2s_bb_high(D2S_BATT_SDA)) {
			d2s_batt_stuck = true;
		}
		if (d2s_batt_stuck) {
			return false;
		}
		d2s_bb_mode(D2S_BATT_SCL, 1);
	}
	d2s_bb_mode(D2S_BATT_SDA, 0);
	d2s_bb_scl_rel();
	if (d2s_batt_stuck) {
		return false;
	}
	bool ack = !d2s_bb_high(D2S_BATT_SDA);
	d2s_bb_mode(D2S_BATT_SCL, 1);
	return ack;
}

static uint8_t
d2s_bb_get(bool more)
{
	uint8_t v = 0;
	d2s_bb_mode(D2S_BATT_SDA, 0);
	for (unsigned i = 0; i < 8; ++i) {
		d2s_bb_scl_rel();
		if (d2s_batt_stuck) {
			return 0;
		}
		v = (uint8_t)((v << 1) | (d2s_bb_high(D2S_BATT_SDA) ? 1u : 0u));
		d2s_bb_mode(D2S_BATT_SCL, 1);
	}
	d2s_bb_mode(D2S_BATT_SDA, more ? 1 : 0);
	d2s_bb_scl_rel();
	if (d2s_batt_stuck) {
		return 0;
	}
	d2s_bb_mode(D2S_BATT_SCL, 1);
	return v;
}

static bool
d2s_bb_read(uint8_t addr, uint8_t reg, unsigned len, uint16_t *out)
{
	bool ok = d2s_bb_start() && d2s_bb_put((uint8_t)(addr << 1)) &&
	    d2s_bb_put(reg) && d2s_bb_start() &&
	    d2s_bb_put((uint8_t)((addr << 1) | 1));
	uint16_t v = 0;
	for (unsigned i = 0; ok && i < len; ++i) {
		v |= (uint16_t)((uint16_t)d2s_bb_get(i + 1 < len) << (8 * i));
		ok = !d2s_batt_stuck;
	}
	if (!d2s_batt_stuck) {
		d2s_bb_mode(D2S_BATT_SDA, 1);
		d2s_bb_scl_rel();
		d2s_bb_mode(D2S_BATT_SDA, 0);
		if (!d2s_bb_high(D2S_BATT_SDA)) {
			d2s_batt_stuck = true;
		}
	}
	if (d2s_batt_stuck) {
		d2s_bb_mode(D2S_BATT_SDA, 0);
		d2s_bb_mode(D2S_BATT_SCL, 0);
		return false;
	}
	if (!ok) {
		return false;
	}
	*out = v;
	return true;
}

int
dreamlte_battery_read(unsigned *percent, unsigned *mv, int *ma,
    int *external, int *charging, int *full)
{
	uint16_t status = 0, soc = 0, vcell = 0, avg = 0, ok16 = 0, dtls16 = 0;
	if (d2s_batt_dead) {
		return -1;
	}
	if (!d2s_cmgp) {
		d2s_cmgp = ml_io_map(D2S_CMGP_PA, 0x1000);
		if (!d2s_cmgp) {
			d2s_batt_dead = true;
			return -1;
		}
	}
	uint32_t scl_con = d2s_bb_rd(D2S_BATT_SCL);
	uint32_t scl_dat = d2s_bb_rd(D2S_BATT_SCL + 4);
	uint32_t sda_con = d2s_bb_rd(D2S_BATT_SDA);
	uint32_t sda_dat = d2s_bb_rd(D2S_BATT_SDA + 4);
	d2s_batt_stuck = false;
	d2s_bb_mode(D2S_BATT_SDA, 0);
	d2s_bb_mode(D2S_BATT_SCL, 0);
	if (!d2s_bb_high(D2S_BATT_SCL) || !d2s_bb_high(D2S_BATT_SDA)) {
		d2s_batt_dead = true;
		printf("D2S BATTERY: bus held low, disabled\n");
		return -1;
	}
	d2s_bb_wr(D2S_BATT_SCL + 4, scl_dat & ~1u);
	d2s_bb_wr(D2S_BATT_SDA + 4, sda_dat & ~1u);

	bool ok = d2s_bb_read(S8BAT_FG, 0x00, 2, &status) &&
	    d2s_bb_read(S8BAT_FG, 0x06, 2, &soc) &&
	    d2s_bb_read(S8BAT_FG, 0x09, 2, &vcell) &&
	    d2s_bb_read(S8BAT_FG, 0x0b, 2, &avg) &&
	    d2s_bb_read(S8BAT_CHG, 0xb2, 1, &ok16) &&
	    d2s_bb_read(S8BAT_CHG, 0xb4, 1, &dtls16);

	if (d2s_batt_stuck) {
		d2s_batt_dead = true;
		printf("D2S BATTERY: bus stuck during read, disabled\n");
		return -1;
	}
	if ((scl_con & 0xfu) == 1u) {
		d2s_bb_wr(D2S_BATT_SCL + 4, scl_dat);
	}
	if ((sda_con & 0xfu) == 1u) {
		d2s_bb_wr(D2S_BATT_SDA + 4, sda_dat);
	}
	d2s_bb_wr(D2S_BATT_SCL, scl_con);
	d2s_bb_wr(D2S_BATT_SDA, sda_con);
	if (!ok || (status & 8u)) {
		return -1;
	}
	unsigned pct = (unsigned)soc >> 8;
	unsigned v = (unsigned)vcell * 5u / 64u;
	if (v < 2500 || v > 4600 || pct > 110) {
		return -1;
	}
	*percent = pct > 100 ? 100 : pct;
	*mv = v;
	*ma = (int)((int16_t)avg) * 3125 / 10000;
	*external = (ok16 & 0x60u) != 0;
	unsigned state = dtls16 & 0x0fu;
	*charging = *external && state <= 2;
	*full = *external && (state == 3 || state == 4);
	return 0;
}
#else
static bool
s8bat_read16(unsigned addr, uint8_t reg, uint16_t *value)
{
	uint8_t b[2];
	if (!s8i2c_xfer(s8bat_i2c, addr, &reg, 1, b, 2)) {
		return false;
	}
	*value = (uint16_t)(b[0] | (b[1] << 8));
	return true;
}

/*
 * SweetBattery (patch 0124) calls this every 30 s. 0 = valid sample.
 * MAX77865 fuel gauge: SOCREP 0x06 in 1/256 %, VCELL 0x09 in 78.125 uV,
 * CURRENT 0x0a signed 156.25 uA (0.01 ohm sense, positive = charging).
 * Charger: INT_OK 0xb2 bit 6 CHGIN_OK; DETAILS_01 0xb4 [3:0] 0-2 charging,
 * 3-4 done.
 */
int
dreamlte_battery_read(unsigned *percent, unsigned *mv, int *ma,
    int *external, int *charging, int *full)
{
	uint16_t soc, vcell, cur;
	uint8_t reg, ok = 0, dtls = 0;
	if (!s8bat_i2c) {
		s8bat_i2c = ml_io_map(S8BAT_HSI2C_PA, 0x1000);
		if (!s8bat_i2c) {
			return -1;
		}
		s8i2c_reset(s8bat_i2c);
	}
	if (!s8bat_read16(S8BAT_FG, 0x06, &soc) || !s8bat_read16(S8BAT_FG, 0x09, &vcell) ||
	    !s8bat_read16(S8BAT_FG, 0x0a, &cur)) {
		return -1;
	}
	reg = 0xb2;
	(void)s8i2c_xfer(s8bat_i2c, S8BAT_CHG, &reg, 1, &ok, 1);
	reg = 0xb4;
	(void)s8i2c_xfer(s8bat_i2c, S8BAT_CHG, &reg, 1, &dtls, 1);
	unsigned pct = (unsigned)(soc >> 8) + ((soc & 0xffu) >= 128 ? 1 : 0);
	*percent = pct > 100 ? 100 : pct;
	*mv = (unsigned)((uint32_t)vcell * 78125u / 1000000u);
	*ma = (int)((int16_t)cur) * 15625 / 100000;
	*external = (ok & 0x40u) != 0;
	dtls &= 0x0f;
	*charging = *external && dtls <= 2;
	*full = *external && (dtls == 3 || dtls == 4);
	return (*mv >= 2800 && *mv <= 4600) ? 0 : -1;
}
#endif

static void
dreamlte_touch_start(void)
{
	uint8_t b[11] = {0};
	thread_t thread;
	int enabled = 1;
	(void)PE_parse_boot_argn("s8touch", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("sweetfb_native", &s8ts_native, sizeof(s8ts_native));
	if (!enabled) {
		printf("S8 TOUCH: disabled\n");
		return;
	}
	s8ts_i2c = ml_io_map(S8TS_HSI2C_PA, 0x1000);
	s8ts_alive = ml_io_map(S8TS_ALIVE_PA, 0x1000);
	if (!s8ts_i2c || !s8ts_alive) {
		printf("S8 TOUCH: MMIO mapping failed\n");
		return;
	}
	s8i2c_reset(s8ts_i2c);
#if defined(D2S)
	(void)PE_parse_boot_argn("d2sfb_scale", &s8ts_scale, sizeof(s8ts_scale));
	/* sec_ts: 0x20 = application mode, 0x10 = boot loader. Report, do not
	 * stop: the loader probe logs the same read before XNU. */
	if (!s8ts_cmd_read(0x55, b, 1)) {                      /* BOOT_STATUS */
#else
	if (!s8ts_cmd_read(0x55, b, 1) || b[0] != 0x20) {     /* BOOT_STATUS */
#endif
		printf("S8 TOUCH: no S6SY761 in application mode (status %#x)\n", b[0]);
		return;
	}
#if defined(D2S)
	printf("S8 TOUCH: S6SY771 boot status %#x (0x20 = app mode)\n", b[0]);
	if (s8ts_cmd_read(0x52, b, 5)) {                       /* READ_ID */
		printf("S8 TOUCH: S6SY771 id %02x %02x %02x %02x %02x\n", b[0], b[1], b[2], b[3], b[4]);
	}
#else
	if (s8ts_cmd_read(0x52, b, 3)) {                       /* DEVICE_ID */
		printf("S8 TOUCH: S6SY761 id %02x%02x%02x\n", b[0], b[1], b[2]);
	}
#endif
	uint8_t func[3] = {0x30, 0x01, 0x00};                  /* TOUCH_FUNCTION = touch */
	uint8_t sense = 0x10;                                   /* SENSE_ON */
	if (!s8i2c_xfer(s8ts_i2c, S8TS_ADDR, func, 3, NULL, 0) ||
	    !s8i2c_xfer(s8ts_i2c, S8TS_ADDR, &sense, 1, NULL, 0)) {
		printf("S8 TOUCH: enable sequence failed\n");
		return;
	}
	if (kernel_thread_start(s8ts_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("S8 TOUCH: thread start failed\n");
	}
}
#endif /* DREAMLTE */

#if defined(D2S)
/*
 * Galaxy Note 10+ (d2s) S Pen digitizer: Wacom W9020 (0x56 on hsi2c@10910000,
 * pins gpp5-6 SCL / gpp5-7 SDA on pinctrl@10830000; power s2dos05@60 LDO3 on
 * gpg3-5 SCL / gpg3-6 SDA; IRQ gpa0-0 active-low, PDCT gpa3-7 on ALIVE 0x15850000).
 * Uses clean open-drain GPIO bit-bang I2C on PINCTRL_PERIC1 (same as D2S audio
 * amps and battery) so it never collides with USI clock/reset state.
 */
#define D2S_CMU_TOP_PA          0x1a240000u
#define D2S_CMU_PERIC1_PA       0x10800000u
#define D2S_PIN_PERIC1_PA       0x10830000u
#define D2S_GPP5_OFF            0x020u  /* Wacom: pin 6 SCL, pin 7 SDA */
#define D2S_GPG3_OFF            0x0c0u  /* s2dos05: pin 5 SCL, pin 6 SDA */
#define D2S_GPA0_DAT            0x004u  /* ALIVE: bit 0 = Wacom INT (active low) */
#define D2S_GPA3_DAT            0x064u  /* ALIVE: bit 7 = Wacom PDCT (1=in, 0=out) */
#define D2S_WACOM_ADDR          0x56u
#define D2S_S2DOS05_ADDR        0x60u
#define D2S_WACOM_MAX_X         15504u  /* 0x3c90 */
#define D2S_WACOM_MAX_Y         7344u   /* 0x1cb0 */
#define D2S_SPEN_SLOT           4       /* dedicated SweetHID contact slot */

struct d2s_gpi2c {
	vm_offset_t base;
	uint32_t bank;
	uint8_t scl;
	uint8_t sda;
	bool stuck;
};

static inline uint32_t sp_rd(vm_offset_t b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void sp_wr(vm_offset_t b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }

static void
sp_pin_mode(struct d2s_gpi2c *g, uint8_t pin, uint32_t out_low)
{
	uint32_t shift = (uint32_t)pin * 4u;
	uint32_t con = sp_rd(g->base, g->bank);
	con = (con & ~(0xfu << shift)) | (out_low ? (1u << shift) : 0u);
	sp_wr(g->base, g->bank, con);
	delay(2);
}

static bool
sp_pin_high(struct d2s_gpi2c *g, uint8_t pin)
{
	return (sp_rd(g->base, g->bank + 4u) & (1u << pin)) != 0;
}

static void
sp_scl_rel(struct d2s_gpi2c *g)
{
	sp_pin_mode(g, g->scl, 0);
	for (unsigned i = 0; i < 400 && !sp_pin_high(g, g->scl); i++) {
		delay(1);
	}
	if (!sp_pin_high(g, g->scl)) {
		g->stuck = true;
	}
}

static bool
sp_start(struct d2s_gpi2c *g)
{
	sp_pin_mode(g, g->sda, 0);
	sp_scl_rel(g);
	if (!sp_pin_high(g, g->sda)) {
		g->stuck = true;
	}
	if (g->stuck) {
		return false;
	}
	sp_pin_mode(g, g->sda, 1);
	delay(2);
	sp_pin_mode(g, g->scl, 1);
	return true;
}

static void
sp_stop(struct d2s_gpi2c *g)
{
	sp_pin_mode(g, g->sda, 1);
	sp_scl_rel(g);
	sp_pin_mode(g, g->sda, 0);
	delay(2);
}

static bool
sp_put(struct d2s_gpi2c *g, uint8_t v)
{
	for (int i = 7; i >= 0; i--) {
		sp_pin_mode(g, g->sda, ((v >> i) & 1u) ? 0u : 1u);
		sp_scl_rel(g);
		if (g->stuck) {
			return false;
		}
		sp_pin_mode(g, g->scl, 1);
	}
	sp_pin_mode(g, g->sda, 0);
	sp_scl_rel(g);
	if (g->stuck) {
		return false;
	}
	bool ack = !sp_pin_high(g, g->sda);
	sp_pin_mode(g, g->scl, 1);
	return ack;
}

static uint8_t
sp_get(struct d2s_gpi2c *g, bool ack_more)
{
	uint8_t v = 0;
	sp_pin_mode(g, g->sda, 0);
	for (unsigned i = 0; i < 8; i++) {
		sp_scl_rel(g);
		if (g->stuck) {
			return 0;
		}
		v = (uint8_t)((v << 1) | (sp_pin_high(g, g->sda) ? 1u : 0u));
		sp_pin_mode(g, g->scl, 1);
	}
	sp_pin_mode(g, g->sda, ack_more ? 1u : 0u);
	sp_scl_rel(g);
	if (g->stuck) {
		return 0;
	}
	sp_pin_mode(g, g->scl, 1);
	return v;
}

static bool
sp_i2c_xfer(struct d2s_gpi2c *g, uint8_t addr, const uint8_t *w, unsigned wlen,
    uint8_t *r, unsigned rlen)
{
	g->stuck = false;
	uint32_t dat = sp_rd(g->base, g->bank + 4u);
	dat &= ~((1u << g->scl) | (1u << g->sda));
	sp_wr(g->base, g->bank + 4u, dat);
	bool ok = true;
	if (wlen > 0) {
		ok = sp_start(g) && sp_put(g, (uint8_t)(addr << 1));
		for (unsigned i = 0; ok && i < wlen; i++) {
			ok = sp_put(g, w[i]);
		}
		if (!rlen || !ok) {
			sp_stop(g);
		}
	}
	if (ok && rlen > 0) {
		ok = sp_start(g) && sp_put(g, (uint8_t)((addr << 1) | 1u));
		for (unsigned i = 0; ok && i < rlen; i++) {
			r[i] = sp_get(g, i + 1 < rlen);
			if (g->stuck) {
				ok = false;
			}
		}
		sp_stop(g);
	}
	return ok && !g->stuck;
}

static void
sp_gate_open(vm_offset_t cmu, uint32_t off)
{
	uint32_t v = sp_rd(cmu, off);
	if ((v & (1u << 21)) == 0) {
		sp_wr(cmu, off, (v & ~(1u << 28)) | (1u << 20) | (1u << 21));
	}
}

static void
sp_qch_open(vm_offset_t cmu, uint32_t off)
{
	uint32_t v = sp_rd(cmu, off);
	if ((v & 2u) == 0) {
		sp_wr(cmu, off, v | 2u);
	}
}

static int d2s_spen_sleep;
static void
d2s_spen_wait(unsigned ms)
{
	if (d2s_display_off && ms < 250) {
		ms = 250;
	}
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&d2s_spen_sleep, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
d2s_spen_thread(void *arg __unused, wait_result_t wr __unused)
{
	vm_offset_t cmu_top = ml_io_map(D2S_CMU_TOP_PA, 0x3000);
	vm_offset_t cmu_p1 = ml_io_map(D2S_CMU_PERIC1_PA, 0x4000);
	vm_offset_t pin_p1 = ml_io_map(D2S_PIN_PERIC1_PA, 0x1000);
	vm_offset_t alive = s8ts_alive ? s8ts_alive : ml_io_map(S8TS_ALIVE_PA, 0x1000);
	if (!cmu_top || !cmu_p1 || !pin_p1 || !alive) {
		printf("D2S SPEN: MMIO map failed\n");
		return;
	}
	sp_gate_open(cmu_top, 0x20c4u); /* PERIC1_BUS */
	sp_gate_open(cmu_top, 0x20c8u); /* PERIC1_IP */
	sp_gate_open(cmu_p1, 0x2030u);  /* GPIO_PERIC1_PCLK */
	sp_qch_open(cmu_p1, 0x3010u);   /* GPIO_PERIC1_QCH */

	/* 1. Ensure s2dos05-ldo3 (vdd4, 3.2V) is ON so Wacom W9020 is powered. */
	struct d2s_gpi2c pmic_bus = { pin_p1, D2S_GPG3_OFF, 5, 6, false };
	uint32_t gpg3_saved = sp_rd(pin_p1, D2S_GPG3_OFF);
	uint8_t reg_en = 0x03, en_val = 0, dev_id = 0, reg_id = 0x00;
	if (sp_i2c_xfer(&pmic_bus, D2S_S2DOS05_ADDR, &reg_id, 1, &dev_id, 1) &&
	    sp_i2c_xfer(&pmic_bus, D2S_S2DOS05_ADDR, &reg_en, 1, &en_val, 1)) {
		uint8_t cfg3[2] = { 0x06, 0x14 }; /* LDO3 = 2.7V + 20*25mV = 3.2V */
		uint8_t set_en[2] = { 0x03, (uint8_t)(en_val | 0x04u) }; /* LDO3 bit 2 */
		(void)sp_i2c_xfer(&pmic_bus, D2S_S2DOS05_ADDR, cfg3, 2, NULL, 0);
		(void)sp_i2c_xfer(&pmic_bus, D2S_S2DOS05_ADDR, set_en, 2, NULL, 0);
		printf("D2S SPEN: s2dos05 id=%#x en=%#x -> %#x (LDO3 3.2V ON)\n",
		    dev_id, en_val, set_en[1]);
	} else {
		printf("D2S SPEN: s2dos05@60 probe failed (stuck=%d), continuing\n", pmic_bus.stuck);
	}
	sp_wr(pin_p1, D2S_GPG3_OFF, gpg3_saved);
	d2s_spen_wait(180);

	/* 2. Wake Wacom W9020 on gpp5-6/7 (0x56). */
	struct d2s_gpi2c wac_bus = { pin_p1, D2S_GPP5_OFF, 6, 7, false };
	/* Configure gpa0-0 (INT) and gpa3-7 (PDCT) as input if needed. */
	uint32_t pdct = (sp_rd(alive, D2S_GPA3_DAT) >> 7) & 1u;
	uint8_t cmd_exit = 0x2du, cmd_start = 0x31u;
	bool wac_ok = false;
	for (int t = 0; t < 5 && !wac_ok; t++) {
		(void)sp_i2c_xfer(&wac_bus, D2S_WACOM_ADDR, &cmd_exit, 1, NULL, 0);
		d2s_spen_wait(20);
		wac_ok = sp_i2c_xfer(&wac_bus, D2S_WACOM_ADDR, &cmd_start, 1, NULL, 0);
		if (!wac_ok) {
			d2s_spen_wait(50);
		}
	}
	printf("D2S SPEN: wacom@56 start=%d stuck=%d pdct=%u (1=in,0=out)\n",
	    wac_ok, wac_bus.stuck, pdct);
	if (!wac_ok) {
		return;
	}

	bool down = false;
	uint16_t last_x = 0, last_y = 0;
	unsigned pkt_logged = 0, errs = 0;
	for (;;) {
		if (sp_rd(alive, D2S_GPA0_DAT) & 1u) {
			d2s_spen_wait(4);
			continue;
		}
		uint8_t buf[17] = {0};
		if (!sp_i2c_xfer(&wac_bus, D2S_WACOM_ADDR, NULL, 0, buf, 17)) {
			if (++errs <= 8) {
				printf("D2S SPEN: read err %u stuck=%d\n", errs, wac_bus.stuck);
			}
			d2s_spen_wait(10);
			continue;
		}
		uint8_t pack_id = buf[0] & 0x0fu;
		if (pack_id != 1u) {
			if (pkt_logged < 6) {
				printf("D2S SPEN: pkt id=%u b0=%#x b1=%#x b2=%#x\n",
				    pack_id, buf[0], buf[1], buf[2]);
				pkt_logged++;
			}
			continue;
		}
		bool rdy = (buf[0] & 0x80u) != 0;
		bool touch = (buf[0] & 0x10u) != 0;
		uint32_t rx = ((uint32_t)buf[1] << 8) | buf[2];
		uint32_t ry = ((uint32_t)buf[3] << 8) | buf[4];
		uint32_t press = ((uint32_t)(buf[5] & 0x0fu) << 8) | buf[6];
		if (rx > D2S_WACOM_MAX_X) rx = D2S_WACOM_MAX_X;
		if (ry > D2S_WACOM_MAX_Y) ry = D2S_WACOM_MAX_Y;
		/* DTB wacom,invert = <1 0 1>: x_invert=1, y_invert=0, xy_switch=1 */
		uint32_t sy = D2S_WACOM_MAX_X - rx;
		uint32_t sx = ry;
		uint32_t hx, hy;
		if (s8ts_native || s8ts_scale == 1) {
			hx = sx * 1080u / (D2S_WACOM_MAX_Y + 1u);
			hy = sy * 1920u / (D2S_WACOM_MAX_X + 1u);
		} else {
			int lw = s8ts_scale == 2 ? 1404 : 1125;
			int lh = s8ts_scale == 2 ? 3040 : 2436;
			int px = (int)(sx * 1440u / (D2S_WACOM_MAX_Y + 1u)) - (1440 - lw) / 2;
			int py = (int)(sy * 3040u / (D2S_WACOM_MAX_X + 1u)) - (3040 - lh) / 2;
			px = px < 0 ? 0 : (px > lw - 1 ? lw - 1 : px);
			py = py < 0 ? 0 : (py > lh - 1 ? lh - 1 : py);
			hx = (uint32_t)px * 1080u / (uint32_t)lw;
			hy = (uint32_t)py * 1920u / (uint32_t)lh;
		}
		if (hx > 1079u) hx = 1079u;
		if (hy > 1919u) hy = 1919u;
		if (rdy && (touch || press > 0)) {
			if (!down) {
				printf("D2S SPEN: down x=%u y=%u press=%u\n", hx, hy, press);
			}
			down = true;
			last_x = (uint16_t)hx;
			last_y = (uint16_t)hy;
			sweet_hid_touch(D2S_SPEN_SLOT, 1, (int)hx, (int)hy);
		} else if (down) {
			down = false;
			printf("D2S SPEN: up x=%u y=%u\n", last_x, last_y);
			sweet_hid_touch(D2S_SPEN_SLOT, 0, last_x, last_y);
		}
	}
}

static void
d2s_spen_start(void)
{
	int en = 1;
	(void)PE_parse_boot_argn("d2s_spen", &en, sizeof(en));
	if (!en) {
		printf("D2S SPEN: disabled by boot-arg\n");
		return;
	}
	thread_t th;
	if (kernel_thread_start(d2s_spen_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
#endif /* D2S */

extern void d2s_gpu_start(void);
extern void d2s_files_start(void);

void
a5xelte_touch_probe(void)
{
#if defined(DREAMLTE)
	dreamlte_touch_start();   /* the A5 path below stays off */
#endif
#if defined(D2S)
	d2s_spen_start();         /* Wacom W9020 S Pen digitizer (gpp5-6/7 @ 0x56) */
	d2s_gpu_start();          /* Mali-G76 core + boot self-test (d2s_gpu.c) */
	d2s_files_start();        /* boot-image files into the iOS root (d2s_files.c) */
#endif
	int enabled = A5_TOUCH_DEFAULT; /* A5 touch: off on the S8 */
	int log_contacts = 0;
	int bus_trial = 0;
	vm_offset_t alive;
	vm_offset_t nfc;
	vm_offset_t mifpins;
	vm_offset_t peri;
	vm_offset_t mif;
	uint32_t pclk;
	uint32_t mifclk;
	(void)PE_parse_boot_argn("a5touchprobe", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("a5touchlog", &log_contacts, sizeof(log_contacts));
	if (!enabled) {
		return;
	}
	alive = ml_io_map(0x139b0000, 0x1000);
	nfc = ml_io_map(0x138c0000, 0x1000);
	mifpins = ml_io_map(0x104e0000, 0x1000);
	peri = ml_io_map(0x139f0000, 0x1000);
	mif = ml_io_map(0x10430000, 0x1000);
	if (!alive || !nfc || !mifpins || !peri || !mif) {
		printf("A5XELTE TOUCH: probe MMIO mapping failed\n");
		return;
	}
	pclk = a5touch_read(peri, 0x904);
	mifclk = a5touch_read(mif, 0x900);
	printf("A5XELTE TOUCH: INT GPA1 con=%#x dat=%#x; GPC3 con=%#x dat=%#x pud=%#x\n",
	    a5touch_read(alive, 0x20), a5touch_read(alive, 0x24),
	    a5touch_read(nfc, 0), a5touch_read(nfc, 4), a5touch_read(nfc, 8));
	printf("A5XELTE TOUCH: I2C2 gate=%d MIF HSI2C3 gate=%d GPM0 con=%#x dat=%#x pud=%#x\n",
	    !!(pclk & (1u << 9)), !!(mifclk & (1u << 27)),
	    a5touch_read(mifpins, 0), a5touch_read(mifpins, 4),
	    a5touch_read(mifpins, 8));
	if (pclk & (1u << 9)) {
		vm_offset_t i2c = ml_io_map(0x13850000, 0x1000);
		if (i2c) {
			printf("A5XELTE TOUCH: I2C2 con=%#x stat=%#x add=%#x lc=%#x (read only)\n",
			    a5touch_read(i2c, 0), a5touch_read(i2c, 4),
			    a5touch_read(i2c, 8), a5touch_read(i2c, 0x10));
		}
		(void)PE_parse_boot_argn("a5touchbus", &bus_trial, sizeof(bus_trial));
		if (log_contacts && (mifclk & (1u << 27))) {
			if (a5touch_power_on(mifpins)) {
				a5touch_start_early(nfc, alive);
			}
		} else if (bus_trial) {
			a5touch_chip_code_trial(nfc);
		}
	}
}
#endif
