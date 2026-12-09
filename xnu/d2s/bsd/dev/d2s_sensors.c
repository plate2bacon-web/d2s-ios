/*
 * /dev/d2s-sensors: 256-sample queue for Note 10+ BCM4775B1 SSP samples.
 * SPDX-License-Identifier: APSL-2.0
 */
#include <pexpert/arm64/board_config.h>

#if defined(D2S)

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <stdarg.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include "d2s_sensors.h"

#define D2S_SENSOR_QUEUE 256

static LCK_GRP_DECLARE(d2s_sensors_lck_grp, "d2s-sensors");
static LCK_MTX_DECLARE(d2s_sensors_lock, &d2s_sensors_lck_grp);

static struct d2s_sensor_sample d2s_sq[D2S_SENSOR_QUEUE];
static uint32_t d2s_sq_head, d2s_sq_tail;
static bool d2s_sq_waiting, d2s_sq_made;
static int d2s_sq_readers;
static uint32_t d2s_sq_prox_mode;

uint32_t
d2s_sensors_proximity_mode(void)
{
	return __atomic_load_n(&d2s_sq_prox_mode, __ATOMIC_RELAXED);
}

static int
d2s_sensors_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, int flags, __unused proc_t p)
{
	if (cmd != D2S_SENSORS_PROXIMITY) {
		return ENOTTY;
	}
	if (!(flags & FWRITE)) {
		return EBADF;
	}
	__atomic_store_n(&d2s_sq_prox_mode, *(uint32_t *)data, __ATOMIC_RELAXED);
	return 0;
}

void
d2s_sensors_post(const struct d2s_sensor_sample *s)
{
	lck_mtx_lock(&d2s_sensors_lock);
	if (d2s_sq_readers > 0) {
		if (d2s_sq_head - d2s_sq_tail >= D2S_SENSOR_QUEUE) {
			d2s_sq_tail++;
		}
		d2s_sq[d2s_sq_head++ % D2S_SENSOR_QUEUE] = *s;
		if (d2s_sq_waiting) {
			d2s_sq_waiting = false;
			wakeup(&d2s_sq_head);
		}
	}
	lck_mtx_unlock(&d2s_sensors_lock);
}

int
d2s_sensors_readers(void)
{
	return d2s_sq_readers;
}

static int
d2s_sensors_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	lck_mtx_lock(&d2s_sensors_lock);
	d2s_sq_readers++;
	d2s_sq_tail = d2s_sq_head;
	lck_mtx_unlock(&d2s_sensors_lock);
	return 0;
}

static int
d2s_sensors_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	lck_mtx_lock(&d2s_sensors_lock);
	if (d2s_sq_readers > 0) {
		d2s_sq_readers--;
	}
	if (!d2s_sq_readers) {
		__atomic_store_n(&d2s_sq_prox_mode, 0, __ATOMIC_RELAXED);
	}
	lck_mtx_unlock(&d2s_sensors_lock);
	return 0;
}

static int
d2s_sensors_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error = 0;

	lck_mtx_lock(&d2s_sensors_lock);
	while (d2s_sq_head == d2s_sq_tail) {
		d2s_sq_waiting = true;
		error = msleep(&d2s_sq_head, &d2s_sensors_lock, PZERO | PCATCH, D2S_SENSORS_NAME, NULL);
		if (error != 0) {
			lck_mtx_unlock(&d2s_sensors_lock);
			return error;
		}
	}
	while (d2s_sq_head != d2s_sq_tail && uio_resid(uio) >= (user_ssize_t)sizeof(struct d2s_sensor_sample)) {
		struct d2s_sensor_sample o = d2s_sq[d2s_sq_tail++ % D2S_SENSOR_QUEUE];

		lck_mtx_unlock(&d2s_sensors_lock);
		error = uiomove((caddr_t)&o, sizeof(o), uio);
		lck_mtx_lock(&d2s_sensors_lock);
		if (error != 0) {
			break;
		}
	}
	lck_mtx_unlock(&d2s_sensors_lock);
	return error;
}

static const struct cdevsw d2s_sensors_cdevsw = {
	.d_open = d2s_sensors_open,
	.d_close = d2s_sensors_close,
	.d_read = d2s_sensors_read,
	.d_write = eno_rdwrt,
	.d_ioctl = d2s_sensors_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

void
d2s_sensors_device(void)
{
	int major;

	lck_mtx_lock(&d2s_sensors_lock);
	if (d2s_sq_made) {
		lck_mtx_unlock(&d2s_sensors_lock);
		return;
	}
	d2s_sq_made = true;
	lck_mtx_unlock(&d2s_sensors_lock);
	major = cdevsw_add(-1, &d2s_sensors_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666,
	    D2S_SENSORS_NAME) == NULL) {
		printf("D2S SENSORS: /dev/%s could not be made\n", D2S_SENSORS_NAME);
		return;
	}
	printf("D2S SENSORS: /dev/%s ready\n", D2S_SENSORS_NAME);
}

static char d2s_logbuf[2048];
static size_t d2s_loglen;

size_t
d2s_dsay_copy(char *out, size_t cap)
{
	if (!out || cap == 0) {
		return 0;
	}
	lck_mtx_lock(&d2s_sensors_lock);
	size_t n = d2s_loglen < (cap - 1) ? d2s_loglen : (cap - 1);
	if (n > 0) {
		memcpy(out, d2s_logbuf, n);
	}
	out[n] = '\0';
	lck_mtx_unlock(&d2s_sensors_lock);
	return n;
}

int
d2s_dsay(const char *format, ...)
{
	char line[300];
	va_list ap;

	va_start(ap, format);
	int len = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (len > 0) {
		size_t n = (size_t)len < sizeof(line) - 1 ? (size_t)len : sizeof(line) - 1;
		lck_mtx_lock(&d2s_sensors_lock);
		if (d2s_loglen + n < sizeof(d2s_logbuf)) {
			memcpy(d2s_logbuf + d2s_loglen, line, n);
			d2s_loglen += n;
			d2s_logbuf[d2s_loglen] = '\0';
		} else if (n < sizeof(d2s_logbuf) - 1) {
			/* Keep newest tail on overflow */
			size_t drop = (d2s_loglen + n) - (sizeof(d2s_logbuf) - 1);
			memmove(d2s_logbuf, d2s_logbuf + drop, d2s_loglen - drop);
			d2s_loglen -= drop;
			memcpy(d2s_logbuf + d2s_loglen, line, n);
			d2s_loglen += n;
			d2s_logbuf[d2s_loglen] = '\0';
		}
		lck_mtx_unlock(&d2s_sensors_lock);
	}
	printf("%s", line);
	return 0;
}

#endif /* D2S */
