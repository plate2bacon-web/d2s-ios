/*
 * Exynos7580 ALIVE GPIO keys for the SM-A510F.
 *
 * The working Linux device tree locates Power/Volume Up/Volume Down/Home at
 * GPA2 pins 7/0/1/5, all active low.  Poll only GPA2DAT; boot firmware owns
 * the pin mux and pull-ups.  No ALIVE or interrupt-controller writes occur.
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
extern void sweet_hid_key(int key, int down);

#if defined(D2S)
#define A5_ALIVE_PA D2S_ALIVE_PHYS         /* Exynos 9825 pinctrl ALIVE */
#elif defined(DREAMLTE)
#define A5_ALIVE_PA 0x164b0000u            /* Exynos 8895 pinctrl ALIVE */
#else
#define A5_ALIVE_PA 0x139b0000u
#endif
#define A5_GPA2_CON 0x40u
#define A5_GPA2_DAT 0x44u
#define A5_GPA2_PUD 0x48u

static vm_offset_t a5_alive;
static int a5_keys_sleep;
static bool a5_keys_started;

static uint32_t
a5_keys_read(uint32_t offset)
{
	uint32_t value = *(volatile uint32_t *)(a5_alive + offset);
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

#if defined(DREAMLTE)
/*
 * Galaxy S8 (mainline exynos8895-dreamlte.dts gpio-keys, all active low):
 * Power GPA2-4, Volume Up GPA0-3, Volume Down GPA0-4, Bixby GPA0-6 (used
 * as Home). Bank offsets per mainline pinctrl-exynos-arm64.c
 * (exynos8895_pin_banks0): GPA0 0x020, GPA2 0x060; DAT at +4. Boot 22/23
 * read 0x044 (GPA1 DAT) and saw nothing. Sample = GPA0 | GPA2 << 8.
 */
typedef uint16_t keys_t;
#if defined(D2S)
/* Exynos 9825 ALIVE: GPA0 DAT at 0x004, GPA2 DAT at 0x044. */
#define KEYS_SAMPLE() ((keys_t)((a5_keys_read(0x04) & 0xff) | (a5_keys_read(0x44) & 0xff) << 8))
#else
#define KEYS_SAMPLE() ((keys_t)((a5_keys_read(0x24) & 0xff) | (a5_keys_read(0x64) & 0xff) << 8))
#endif
#define KEYS_PINS { 12, 3, 4, 6 }
#else
typedef uint8_t keys_t;
#define KEYS_SAMPLE() ((keys_t)a5_keys_read(A5_GPA2_DAT))
#define KEYS_PINS { 7, 0, 1, 5 }
#endif

static void
a5_keys_wait(void)
{
	uint64_t deadline;
	clock_interval_to_deadline(10, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&a5_keys_sleep, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
a5_keys_thread(void *arg, wait_result_t result)
{
	static const uint8_t pins[4] = KEYS_PINS;
	keys_t stable = KEYS_SAMPLE();
	keys_t previous = stable;
	unsigned repeated = 0;
	(void)arg;
	(void)result;
	for (;;) {
		keys_t sample = KEYS_SAMPLE();
		if (sample == previous) {
			if (repeated < 2) {
				repeated++;
			}
		} else {
			previous = sample;
			repeated = 0;
		}
		if (repeated == 2 && stable != sample) {
			for (unsigned key = 0; key < 4; key++) {
				keys_t bit = (keys_t)(1u << pins[key]);
				if ((stable ^ sample) & bit) {
					int down = !(sample & bit);
					printf("A5XELTE KEYS: key=%u down=%d gpio=%#x\n",
					    key, down, sample);
					sweet_hid_key((int)key, down);
				}
			}
			stable = sample;
		}
		a5_keys_wait();
	}
}

void
a5xelte_keys_init(void)
{
	thread_t thread;
	int enabled = A5_KEYS_DEFAULT;
	if (a5_keys_started) {
		return;
	}
	a5_keys_started = true;
	(void)PE_parse_boot_argn("a5keys", &enabled, sizeof(enabled));
	if (!enabled) {
		printf("A5XELTE KEYS: disabled\n");
		return;
	}
	a5_alive = ml_io_map(A5_ALIVE_PA, 0x1000);
	if (!a5_alive) {
		printf("A5XELTE KEYS: ALIVE mapping failed\n");
		return;
	}
	printf("A5XELTE KEYS: GPA2 con=%#x dat=%#x pud=%#x (read only)\n",
	    a5_keys_read(A5_GPA2_CON), a5_keys_read(A5_GPA2_DAT),
	    a5_keys_read(A5_GPA2_PUD));
	kern_return_t kr = kernel_thread_start(a5_keys_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("A5XELTE KEYS: thread start failed %d\n", kr);
	}
}
#endif
