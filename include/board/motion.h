/*
 * The phone's sensors -- accelerometer, gyroscope, magnetometer, ambient light, proximity, and the hub's step counter
 * and pick-up gesture -- as the kernel has them
 * from Qualcomm's sensor hub (SSC) on the audio DSP (board/ssc.c, boot-arg sensors=1 with adsp=1).
 *
 * The values are the hub's, in Android's frame of the device (x to the right of the screen held upright, y up along
 * it, z out of the screen) and Android's units: the acceleration in m/s^2 (gravity included: flat on its back the
 * phone reads about +9.8 on z), the rotation in rad/s (positive anticlockwise about the axis, seen from its tip), the
 * magnetic field in microtesla. `accuracy` is the hub's (0 unreliable, 1 low, 2 medium, 3 high). The light sensor's
 * v[0] is the illuminance in lux (v[1], v[2] what else the chip gives); the proximity sensor's v[0] is 1 near, 0 far,
 * and v[1] its raw reading (both whole numbers, not float bits). The step counter's v[0] is its steps since it was
 * started (float bits); the pick-up gesture's sample is one gesture (v[0]: the event's message number), its count how
 * many there have been.
 *
 * Which of them stream is up to their users: sysctl kern.darwin.sensors_wanted, a bit per sensor (DARWIN_MOTION_*);
 * the accelerometer (the device's orientation), the light sensor (the display's brightness), the step counter and the
 * pick-up gesture (both counted all the time, as an iPhone's sensor processor counts them) at the start.
 *
 * The kernel computes nothing in floating point (it is built without it): each value is the hub's float as its
 * IEEE 754 bits, which a program reads back as a float (memcpy).
 *
 * sysctl kern.darwin.motion: the latest sample of each, as struct darwin_motion.
 */
#ifndef _SYS_DARWIN_MOTION_H_
#define _SYS_DARWIN_MOTION_H_

#include <stdbool.h>
#include <stdint.h>

#define DARWIN_MOTION_VERSION   3

#define DARWIN_MOTION_ACCEL     0
#define DARWIN_MOTION_GYRO      1
#define DARWIN_MOTION_MAG       2
#define DARWIN_MOTION_LIGHT     3
#define DARWIN_MOTION_PROXIMITY 4
#define DARWIN_MOTION_STEPS     5
#define DARWIN_MOTION_PICKUP    6
#define DARWIN_MOTION_SENSORS   7

struct darwin_motion_sample {
	uint64_t time;                  /* mach_absolute_time() when the kernel had it */
	uint64_t hub_time;              /* the hub's own stamp (its timer: 19.2 MHz) */
	uint32_t v[3];                  /* x, y, z: float bits */
	int32_t accuracy;
	uint32_t count;                 /* samples of this sensor so far */
};

struct darwin_motion {
	uint32_t version;               /* DARWIN_MOTION_VERSION */
	uint32_t streaming;             /* bit n: sensor n (DARWIN_MOTION_*) is streaming */
	uint32_t found;                 /* bit n: the hub has sensor n */
	uint32_t rate[DARWIN_MOTION_SENSORS];     /* the rate each runs at, as the hub said (Hz): float bits */
	struct darwin_motion_sample sample[DARWIN_MOTION_SENSORS];
};

/*
 * sysctl kern.darwin.motion_ring: the last DARWIN_MOTION_RING samples of each sensor, every one (the latest alone loses
 * those that come between two reads: a fusion of the gyroscope's and the accelerometer's wants them all, each at its
 * own time). Sample number c of sensor s is in sample[s][c % DARWIN_MOTION_RING] while count[s] - c < DARWIN_MOTION_RING.
 */
#define DARWIN_MOTION_RING      32
struct darwin_motion_ring {
	uint32_t version;               /* DARWIN_MOTION_VERSION */
	uint32_t count[DARWIN_MOTION_SENSORS];
	struct {
		uint64_t time;          /* mach_absolute_time() when the kernel had it */
		uint32_t v[3];
		int32_t accuracy;
	} sample[DARWIN_MOTION_SENSORS][DARWIN_MOTION_RING];
};

/* Virtual SPU service registry binding and serialized FastPath event (kern.darwin.spu_bind / spu_event). */
struct darwin_spu_bind {
	uint64_t registry_id;
	uint32_t usage_page;
	uint32_t usage;
};

struct darwin_spu_event {
	uint64_t registry_id;
	uint32_t length;
	uint8_t  data[256];
};

/*
 * Hardware sensor-hub fusion & calibration (sysctl kern.darwin.motion_fusion):
 *   - rotv:    9-axis ENU rotation vector quaternion (x, y, z, w) + optional heading accuracy (rad)
 *   - game_rv: 6-axis game rotation vector quaternion (x, y, z, w)
 *   - mag_cal: live hard-iron magnetometer bias (uT) and calibration accuracy (0..3)
 * All floats are raw IEEE 754 bit patterns (kernel does no floating point).
 */
#define DARWIN_MOTION_FUSION_VERSION 1
#define DARWIN_FUSION_ROTV           (1u << 0)
#define DARWIN_FUSION_GAME_RV        (1u << 1)
#define DARWIN_FUSION_MAG_CAL        (1u << 2)

struct darwin_motion_fusion {
	uint32_t version;
	uint32_t found;
	uint32_t streaming;
	uint32_t reserved;
	uint64_t rotv_time;
	uint32_t rotv_q[4];
	uint32_t rotv_err;
	int32_t  rotv_accuracy;
	uint32_t rotv_count;
	uint32_t pad0;
	uint64_t game_rv_time;
	uint32_t game_rv_q[4];
	int32_t  game_rv_accuracy;
	uint32_t game_rv_count;
	uint64_t mag_cal_time;
	uint32_t mag_bias[3];
	int32_t  mag_cal_accuracy;
	uint32_t mag_cal_count;
	uint32_t pad1;
};
_Static_assert(sizeof(struct darwin_motion_fusion) == 120, "darwin_motion_fusion size must be 120 bytes");

#ifdef KERNEL
int darwin_spu_set_virtual_id(uint64_t registry_id, uint32_t usage_page, uint32_t usage);
int darwin_spu_post_event(uint64_t registry_id, const void *data, uint32_t length);
struct darwin_qrtr_ops;
struct darwin_fastrpc_ops {
	bool (*open)(void);
	int (*send)(const void *message, uint32_t length);
};
/* The DSP is up and linked: with boot-arg sensors=1, the sensors are asked for over its router. */
void darwin_ssc_dsp_up(const struct darwin_qrtr_ops *transport);
/* Before the DSP goes: the streams stopped and the port given back. */
void darwin_ssc_dsp_down(void);
/* The sensors' domain on the DSP served its files over FastRPC (board/fastrpc.c, boot-arg sensors=1). */
void darwin_fastrpc_up(const struct darwin_fastrpc_ops *transport);
void darwin_fastrpc_dsp_up(void);
void darwin_fastrpc_dsp_down(void);
void darwin_fastrpc_input(const uint8_t *data, uint32_t length);        /* a message on its channel (the link's thread) */
/* Its channel, "fastrpcglink-apps-dsp" (board/adsp.c). */
bool darwin_adsp_fastrpc_open(void);
int darwin_adsp_fastrpc_send(const void *message, uint32_t length);
/* The sensor DSP (SLPI, board/slpi.c), where sensors live off the audio DSP. */
void darwin_slpi_init(void);
void darwin_slpi_dsp_up(void);
void darwin_slpi_stop(void);
void darwin_slpi_quiesce(void);
#endif

#endif /* _SYS_DARWIN_MOTION_H_ */
