/*
 * Galaxy Note 10+ (d2s, Exynos 9825): /dev/d2s-sensors sample queue and
 * BCM4775B1 (ssp,BCM4773) hub API.
 * SPDX-License-Identifier: APSL-2.0
 */
#ifndef _D2S_SENSORS_H_
#define _D2S_SENSORS_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define D2S_SENSORS_PROXIMITY _IOW('R', 1, uint32_t)

#define D2S_SENSORS_NAME      "d2s-sensors"
#define D2S_SENSORS_DEVICE    "/dev/d2s-sensors"

#define D2S_SENSOR_ACCEL      1
#define D2S_SENSOR_GYRO       2
#define D2S_SENSOR_MAG        3
#define D2S_SENSOR_PRESSURE   4
#define D2S_SENSOR_LIGHT      5
#define D2S_SENSOR_PROXIMITY  6

#define D2S_LIGHT_FRONT       0

struct d2s_sensor_sample {
	uint64_t time;
	uint64_t hub_ns;
	uint32_t type;
	int32_t scale;
	int32_t v[4];
};

#ifdef KERNEL
void d2s_sensors_device(void);
void d2s_sensors_post(const struct d2s_sensor_sample *s);
int d2s_sensors_readers(void);
uint32_t d2s_sensors_proximity_mode(void);

void d2s_ssp_init(void);
void d2s_ssp_quiesce(void);
int d2s_dsay(const char *format, ...) __printflike(1, 2);
size_t d2s_dsay_copy(char *out, size_t cap);
#endif

#endif /* _D2S_SENSORS_H_ */
