/*
 * 6-DoF and 9-DoF complementary sensor fusion generating iOS 27.2 (24B119)
 * Apple SPU vendor-defined HID reports for CoreMotion:
 *   - Type 3 (60 bytes, {0xff0c, 5}): 6-axis device motion (CLSensorFusionService6AxisSPU)
 *   - Type 4 (60 bytes, {0xff0c, 7}): gyro-only device motion
 *   - Type 2 (108 bytes, {0xff0c, 8} / {0xff0c, 4}): 9-axis device motion & CLCompass7
 *
 * Coordinate convention (Apple CoreMotion device frame):
 *   +X right, +Y up along screen, +Z out of screen.
 *   Accel input is in g (gravity vector in device frame: flat face-up = (0, 0, -1),
 *   upright = (0, -1, 0)). Gyro input is right-handed rad/s. Mag input is microtesla.
 *   Quaternion q = (qx, qy, qz, qw) rotates device frame -> world frame (+Z up; for
 *   9-axis, +X magnetic north).
 */
#ifndef DARWIN_SPU_FUSION_H
#define DARWIN_SPU_FUSION_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SPU_REPORT_TYPE_9AXIS         2
#define SPU_REPORT_TYPE_6AXIS         3
#define SPU_REPORT_TYPE_GYRO          4
#define SPU_REPORT_STATUS_INITIALIZED 0x0100u
#define SPU_REPORT_STATUS_YAW_CORR    0x0008u

struct spu_report_6axis {
	uint8_t bytes[60];
};

struct spu_report_9axis {
	uint8_t bytes[108];
};

struct spu_fusion {
	float qx, qy, qz, qw;           /* software 6-axis unit quaternion (device -> world) */
	float bias_x, bias_y, bias_z;   /* estimated gyro bias (rad/s) */
	float gravity_x, gravity_y, gravity_z; /* latest measured accel in Apple g */
	float mag_x, mag_y, mag_z;      /* latest raw magnetometer in uT */
	float mag_bias_x, mag_bias_y, mag_bias_z; /* SLPI mag_cal hard-iron bias in uT */
	float yaw_mag;                  /* smoothed world-Z rotation aligning 6-axis to mag north (rad) */
	float hw_q6[4];                 /* SLPI game_rv 6-axis quaternion (device -> world) */
	float hw_q9[4];                 /* SLPI rotv 9-axis quaternion converted to Apple (+X=North, +Z=Up) */
	float hw_rotv_err_rad;          /* SLPI rotv estimated heading accuracy (rad; 0 if unavailable) */
	float smooth_heading;           /* stabilized magnetic heading in degrees [0, 360) */
	int8_t mag_accuracy;            /* Apple SPU fMagneticFieldCalibrationLevel: 0..6 (0=uncal, 1-2=low, 3-4=med, 5-6=high) */
	int8_t mag_cal_accuracy;        /* Apple SPU calibration level from SLPI mag_cal (0..6) */
	int8_t hw_rotv_accuracy;        /* Apple SPU calibration level from SLPI rotv (0..6) */
	uint64_t last_gyro_ns;
	uint64_t sequence;
	bool have_gravity;
	bool have_mag;
	bool have_mag_bias;
	bool have_yaw;
	bool have_hw_q6;
	bool have_hw_q9;
	bool have_smooth_heading;
	bool seeded;
};

static inline float
spu_clampf(float value, float low, float high)
{
	return value < low ? low : value > high ? high : value;
}

static inline void
spu_normalize_quat(float *qx, float *qy, float *qz, float *qw)
{
	float norm = sqrtf((*qx) * (*qx) + (*qy) * (*qy) + (*qz) * (*qz) + (*qw) * (*qw));

	if (!(norm > 1.0e-6f) || !isfinite(norm)) {
		*qx = 0.0f;
		*qy = 0.0f;
		*qz = 0.0f;
		*qw = 1.0f;
		return;
	}
	float inv = 1.0f / norm;
	*qx *= inv;
	*qy *= inv;
	*qz *= inv;
	*qw *= inv;
}

static inline void
spu_gravity_from_quat(float qx, float qy, float qz, float qw, float gravity[3])
{
	gravity[0] = 2.0f * (qy * qw - qx * qz);
	gravity[1] = -2.0f * (qx * qw + qy * qz);
	gravity[2] = 2.0f * (qx * qx + qy * qy) - 1.0f;
}

static inline void
spu_rotate_vec(float qx, float qy, float qz, float qw, const float v[3], float out[3])
{
	float tx = 2.0f * (qy * v[2] - qz * v[1]);
	float ty = 2.0f * (qz * v[0] - qx * v[2]);
	float tz = 2.0f * (qx * v[1] - qy * v[0]);

	out[0] = v[0] + qw * tx + (qy * tz - qz * ty);
	out[1] = v[1] + qw * ty + (qz * tx - qx * tz);
	out[2] = v[2] + qw * tz + (qx * ty - qy * tx);
}

static inline void
spu_fusion_reset(struct spu_fusion *state)
{
	memset(state, 0, sizeof(*state));
	state->qw = 1.0f;
	state->hw_q6[3] = 1.0f;
	state->hw_q9[3] = 1.0f;
	state->mag_accuracy = 0;
	state->mag_cal_accuracy = 0;
	state->hw_rotv_accuracy = 0;
}

/*
 * Map Qualcomm SSC accuracy (0=unreliable, 1=low, 2=medium, 3=high) to Apple SPU
 * fMagneticFieldCalibrationLevel (0..6): CoreMotion (0x1a8b33a20) maps 0 -> -1
 * (uncalibrated), 1..2 -> 0 (low), 3..4 -> 1 (medium), 5..6 -> 2 (high).
 */
static inline int8_t
spu_map_ssc_accuracy(int32_t ssc_accuracy)
{
	if (ssc_accuracy <= 0) {
		return 0;
	}
	if (ssc_accuracy == 1) {
		return 2;
	}
	if (ssc_accuracy == 2) {
		return 4;
	}
	return 6;
}

/* Feed SLPI mag_cal dynamic hard-iron bias (uT) and calibration accuracy (0..3). */
static inline bool
spu_fusion_feed_mag_bias(struct spu_fusion *state, float bx, float by, float bz, int32_t ssc_accuracy)
{
	if (!isfinite(bx) || !isfinite(by) || !isfinite(bz)) {
		return false;
	}
	state->mag_bias_x = bx;
	state->mag_bias_y = by;
	state->mag_bias_z = bz;
	state->have_mag_bias = true;
	state->mag_cal_accuracy = spu_map_ssc_accuracy(ssc_accuracy);
	return true;
}

/* Feed SLPI game_rv 6-axis unit quaternion (device -> Z-up world). */
static inline bool
spu_fusion_feed_game_rv(struct spu_fusion *state, float rx, float ry, float rz, float rw)
{
	float norm2 = rx * rx + ry * ry + rz * rz + rw * rw;

	if (!isfinite(norm2) || norm2 < 0.25f || norm2 > 4.0f) {
		return false;
	}
	spu_normalize_quat(&rx, &ry, &rz, &rw);
	state->hw_q6[0] = rx;
	state->hw_q6[1] = ry;
	state->hw_q6[2] = rz;
	state->hw_q6[3] = rw;
	state->have_hw_q6 = true;
	return true;
}

/*
 * Feed SLPI rotv 9-axis unit quaternion (device -> ENU: +X=East, +Y=North, +Z=Up)
 * and convert it into Apple's XMagneticNorthZVertical (+X=North, +Y=West, +Z=Up)
 * via left-multiplication by q_z(-90 deg).
 */
static inline bool
spu_fusion_feed_rotv(struct spu_fusion *state, float rx, float ry, float rz, float rw,
    float err_rad, int32_t ssc_accuracy)
{
	float norm2 = rx * rx + ry * ry + rz * rz + rw * rw;

	if (!isfinite(norm2) || norm2 < 0.25f || norm2 > 4.0f) {
		return false;
	}
	spu_normalize_quat(&rx, &ry, &rz, &rw);
	const float s = 0.7071067811865475f;
	float qx = s * (rx + ry);
	float qy = s * (ry - rx);
	float qz = s * (rz - rw);
	float qw = s * (rw + rz);
	spu_normalize_quat(&qx, &qy, &qz, &qw);
	state->hw_q9[0] = qx;
	state->hw_q9[1] = qy;
	state->hw_q9[2] = qz;
	state->hw_q9[3] = qw;
	state->hw_rotv_err_rad = (isfinite(err_rad) && err_rad > 0.0f) ? err_rad : 0.0f;
	state->hw_rotv_accuracy = spu_map_ssc_accuracy(ssc_accuracy);
	if (!state->have_hw_q9) {
		state->have_smooth_heading = false;
	}
	state->have_hw_q9 = true;
	return true;
}

/*
 * Compute continuous magnetic heading [0, 360) from Apple 9-axis quaternion
 * (+X=North, +Y=West, +Z=Up). Uses forward = Z_up x right_w = (-right_w.y, right_w.x),
 * which is strictly invariant across all pitch angles (-180..+180 deg) with no
 * past-vertical cancellation, falling back smoothly to top_w/back_w only under
 * extreme sideways landscape roll (|roll| > 78 deg).
 */
static inline float
spu_fusion_heading_from_quat(float qx, float qy, float qz, float qw)
{
	float right_dev[3] = { 1.0f, 0.0f, 0.0f };
	float right_w[3];

	spu_rotate_vec(qx, qy, qz, qw, right_dev, right_w);
	float hx = -right_w[1];
	float hy = right_w[0];
	float r2 = hx * hx + hy * hy;

	if (r2 < 0.04f) {
		float top_dev[3] = { 0.0f, 1.0f, 0.0f };
		float back_dev[3] = { 0.0f, 0.0f, -1.0f };
		float top_w[3], back_w[3];

		spu_rotate_vec(qx, qy, qz, qw, top_dev, top_w);
		spu_rotate_vec(qx, qy, qz, qw, back_dev, back_w);
		float t2 = top_w[0] * top_w[0] + top_w[1] * top_w[1];
		float b2 = back_w[0] * back_w[0] + back_w[1] * back_w[1];
		float fx = t2 >= b2 ? top_w[0] : back_w[0];
		float fy = t2 >= b2 ? top_w[1] : back_w[1];
		if (r2 > 1.0e-4f) {
			if (hx * fx + hy * fy < 0.0f) {
				fx = -fx;
				fy = -fy;
			}
			float w = r2 * 25.0f;
			hx = w * hx + (1.0f - w) * fx;
			hy = w * hy + (1.0f - w) * fy;
		} else {
			hx = fx;
			hy = fy;
		}
	}
	float deg = atan2f(-hy, hx) * (180.0f / (float)M_PI);
	if (deg < 0.0f) {
		deg += 360.0f;
	}
	if (deg >= 360.0f) {
		deg -= 360.0f;
	}
	return deg;
}

/*
 * Stabilize heading: suppress micro-jitter while stationary, track real rotation at full
 * gyro speed, and slew-limit sudden SLPI magnetometer recalibration steps so Compass never
 * jumps tens of degrees in a single frame.
 */
static inline float
spu_fusion_stabilize_heading(struct spu_fusion *state, float raw_deg, const float rate[3])
{
	if (!state->have_smooth_heading) {
		state->smooth_heading = raw_deg;
		state->have_smooth_heading = true;
		return raw_deg;
	}
	float diff = raw_deg - state->smooth_heading;
	while (diff > 180.0f) diff -= 360.0f;
	while (diff < -180.0f) diff += 360.0f;

	float gyro_dps = sqrtf(rate[0] * rate[0] + rate[1] * rate[1] + rate[2] * rate[2]) * (180.0f / (float)M_PI);
	if (gyro_dps < 2.0f) {
		/* Stationary (< 2 deg/s): deadband micro-jitter, gently converge true magnetic shift. */
		if (fabsf(diff) >= 0.5f) {
			state->smooth_heading += spu_clampf(0.05f * diff, -0.5f, 0.5f);
		}
	} else {
		/* Rotating: allow physical gyro turn rate plus gentle headroom to absorb SLPI mag_cal steps smoothly. */
		float max_step = gyro_dps * 0.02f * 1.4f + 1.2f;
		state->smooth_heading += spu_clampf(0.70f * diff, -max_step, max_step);
	}
	while (state->smooth_heading < 0.0f) state->smooth_heading += 360.0f;
	while (state->smooth_heading >= 360.0f) state->smooth_heading -= 360.0f;
	return state->smooth_heading;
}

/* Feed one accelerometer sample in Apple g (flat face-up ~ (0, 0, -1), upright ~ (0, -1, 0)). */
static inline bool
spu_fusion_feed_accel(struct spu_fusion *state, float ax, float ay, float az)
{
	float norm2 = ax * ax + ay * ay + az * az;

	if (!isfinite(norm2) || norm2 < 0.25f || norm2 > 4.0f) {
		return false;
	}
	state->gravity_x = ax;
	state->gravity_y = ay;
	state->gravity_z = az;
	state->have_gravity = true;
	if (!state->seeded) {
		float inv = 1.0f / sqrtf(norm2);
		float ux = ax * inv, uy = ay * inv, uz = az * inv;
		float w = 1.0f - uz;

		if (w < 1.0e-4f) {
			state->qx = 1.0f;
			state->qy = 0.0f;
			state->qz = 0.0f;
			state->qw = 0.0f;
		} else {
			state->qx = -uy;
			state->qy = ux;
			state->qz = 0.0f;
			state->qw = w;
		}
		spu_normalize_quat(&state->qx, &state->qy, &state->qz, &state->qw);
		state->seeded = true;
	}
	return true;
}

/* Feed one magnetometer sample in microtesla (Apple frame) and hub accuracy (0..3). */
static inline bool
spu_fusion_feed_mag(struct spu_fusion *state, float mx, float my, float mz, int32_t ssc_accuracy)
{
	float norm2 = mx * mx + my * my + mz * mz;

	if (!isfinite(norm2) || norm2 < 1.0f || norm2 > 1.0e6f) {
		return false;
	}
	state->mag_x = mx;
	state->mag_y = my;
	state->mag_z = mz;
	state->have_mag = true;
	if (ssc_accuracy > 0) {
		state->mag_accuracy = spu_map_ssc_accuracy(ssc_accuracy);
	} else {
		/* Valid Earth-magnitude field (15..100 uT) reports low calibration (1) instead of uncalibrated (0). */
		state->mag_accuracy = (norm2 >= 225.0f && norm2 <= 10000.0f) ? 1 : 0;
	}
	return true;
}

/* Integrate one gyroscope sample (rad/s) at timestamp_ns and update attitude/bias. */
static inline bool
spu_fusion_step_gyro(struct spu_fusion *state, float gx, float gy, float gz, uint64_t timestamp_ns,
    float out_rate[3], float out_user_accel[3])
{
	float rate[3] = { gx, gy, gz };
	float omega[3];
	float gravity_predicted[3];
	float dt = 0.0f;

	if (!state->seeded) {
		return false;
	}
	if (state->last_gyro_ns != 0 && timestamp_ns > state->last_gyro_ns) {
		dt = (float)((double)(timestamp_ns - state->last_gyro_ns) * 1.0e-9);
		dt = spu_clampf(dt, 0.001f, 0.25f);
	}
	state->last_gyro_ns = timestamp_ns;

	spu_gravity_from_quat(state->qx, state->qy, state->qz, state->qw, gravity_predicted);
	omega[0] = rate[0] - state->bias_x;
	omega[1] = rate[1] - state->bias_y;
	omega[2] = rate[2] - state->bias_z;
	if (state->have_gravity && dt > 0.0f) {
		float gm[3] = { state->gravity_x, state->gravity_y, state->gravity_z };
		float mnorm = sqrtf(gm[0] * gm[0] + gm[1] * gm[1] + gm[2] * gm[2]);

		if (mnorm > 0.0f && fabsf(mnorm - 1.0f) < 0.15f) {
			float inv = 1.0f / mnorm;
			float err[3];

			gm[0] *= inv;
			gm[1] *= inv;
			gm[2] *= inv;
			err[0] = gm[1] * gravity_predicted[2] - gm[2] * gravity_predicted[1];
			err[1] = gm[2] * gravity_predicted[0] - gm[0] * gravity_predicted[2];
			err[2] = gm[0] * gravity_predicted[1] - gm[1] * gravity_predicted[0];
			state->bias_x = spu_clampf(state->bias_x - 0.02f * err[0] * dt, -0.1f, 0.1f);
			state->bias_y = spu_clampf(state->bias_y - 0.02f * err[1] * dt, -0.1f, 0.1f);
			state->bias_z = spu_clampf(state->bias_z - 0.02f * err[2] * dt, -0.1f, 0.1f);
			omega[0] = rate[0] - state->bias_x + err[0];
			omega[1] = rate[1] - state->bias_y + err[1];
			omega[2] = rate[2] - state->bias_z + err[2];
		}
	}
	if (dt > 0.0f) {
		float half_dt = 0.5f * dt;
		float qx = state->qx + half_dt * (state->qw * omega[0] + state->qy * omega[2] - state->qz * omega[1]);
		float qy = state->qy + half_dt * (state->qw * omega[1] + state->qz * omega[0] - state->qx * omega[2]);
		float qz = state->qz + half_dt * (state->qw * omega[2] + state->qx * omega[1] - state->qy * omega[0]);
		float qw = state->qw - half_dt * (state->qx * omega[0] + state->qy * omega[1] + state->qz * omega[2]);

		state->qx = qx;
		state->qy = qy;
		state->qz = qz;
		state->qw = qw;
		spu_normalize_quat(&state->qx, &state->qy, &state->qz, &state->qw);
	}
	spu_gravity_from_quat(state->qx, state->qy, state->qz, state->qw, gravity_predicted);
	state->sequence++;

	out_rate[0] = rate[0] - state->bias_x;
	out_rate[1] = rate[1] - state->bias_y;
	out_rate[2] = rate[2] - state->bias_z;
	if (state->have_gravity) {
		out_user_accel[0] = state->gravity_x - gravity_predicted[0];
		out_user_accel[1] = state->gravity_y - gravity_predicted[1];
		out_user_accel[2] = state->gravity_z - gravity_predicted[2];
	} else {
		out_user_accel[0] = out_user_accel[1] = out_user_accel[2] = 0.0f;
	}
	return true;
}

static inline void
spu_fusion_pack_6axis(const struct spu_fusion *state, uint8_t report_type, const float rate[3],
    const float user_accel[3], struct spu_report_6axis *out)
{
	struct __attribute__((packed)) {
		uint8_t type;
		uint16_t status;
		uint8_t reserved;
		uint64_t client_id;
		float qx, qy, qz, qw;
		float rate[3];
		float user_accel[3];
		float heading;
		float heading_extra;
	} pkt;
	float qx = state->have_hw_q6 ? state->hw_q6[0] : state->qx;
	float qy = state->have_hw_q6 ? state->hw_q6[1] : state->qy;
	float qz = state->have_hw_q6 ? state->hw_q6[2] : state->qz;
	float qw = state->have_hw_q6 ? state->hw_q6[3] : state->qw;
	float uacc[3] = { user_accel[0], user_accel[1], user_accel[2] };

	if (state->have_hw_q6 && state->have_gravity) {
		float gpred[3];
		spu_gravity_from_quat(qx, qy, qz, qw, gpred);
		uacc[0] = state->gravity_x - gpred[0];
		uacc[1] = state->gravity_y - gpred[1];
		uacc[2] = state->gravity_z - gpred[2];
	}

	_Static_assert(sizeof(pkt) == sizeof(out->bytes), "iOS 27.2 type-3/4 SPU report must be 60 bytes");
	memset(&pkt, 0, sizeof(pkt));
	pkt.type = report_type;
	pkt.status = SPU_REPORT_STATUS_INITIALIZED;
	pkt.client_id = state->sequence;
	pkt.qx = qx;
	pkt.qy = qy;
	pkt.qz = qz;
	pkt.qw = qw;
	pkt.rate[0] = rate[0];
	pkt.rate[1] = rate[1];
	pkt.rate[2] = rate[2];
	pkt.user_accel[0] = uacc[0];
	pkt.user_accel[1] = uacc[1];
	pkt.user_accel[2] = uacc[2];
	pkt.heading = -1.0f;
	pkt.heading_extra = 0.0f;
	memcpy(out->bytes, &pkt, sizeof(pkt));
}

static inline bool
spu_fusion_pack_9axis(struct spu_fusion *state, const float rate[3], const float user_accel[3],
    struct spu_report_9axis *out)
{
	float q9x, q9y, q9z, q9w;
	float uacc[3] = { user_accel[0], user_accel[1], user_accel[2] };
	float heading_deg = -1.0f;
	float heading_acc = -1.0f;
	int8_t mag_acc = state->mag_accuracy;
	bool valid_heading = false;

	if (state->have_hw_q9) {
		/* Preferred path: Qualcomm SLPI hardware DSP 9-axis Kalman fusion (rotv). */
		q9x = state->hw_q9[0];
		q9y = state->hw_q9[1];
		q9z = state->hw_q9[2];
		q9w = state->hw_q9[3];
		if (state->have_gravity) {
			float gpred[3];
			spu_gravity_from_quat(q9x, q9y, q9z, q9w, gpred);
			uacc[0] = state->gravity_x - gpred[0];
			uacc[1] = state->gravity_y - gpred[1];
			uacc[2] = state->gravity_z - gpred[2];
		}
		float raw_deg = spu_fusion_heading_from_quat(q9x, q9y, q9z, q9w);
		heading_deg = spu_fusion_stabilize_heading(state, raw_deg, rate);
		valid_heading = true;
		if (state->hw_rotv_err_rad > 0.0f) {
			heading_acc = spu_clampf(state->hw_rotv_err_rad * (180.0f / (float)M_PI), 5.0f, 180.0f);
		} else {
			heading_acc = state->hw_rotv_accuracy >= 5 ? 5.0f :
			    state->hw_rotv_accuracy >= 3 ? 10.0f : 20.0f;
		}
		if (state->hw_rotv_accuracy > 0) {
			mag_acc = state->hw_rotv_accuracy;
		} else if (state->have_mag_bias && state->mag_cal_accuracy > 0) {
			mag_acc = state->mag_cal_accuracy;
		} else if (mag_acc <= 0) {
			mag_acc = 1;
		}
	} else {
		/* Fallback software 9-axis fusion when SLPI rotv is unavailable. */
		if (!state->seeded || !state->have_mag) {
			return false;
		}
		float m_dev[3] = {
			state->mag_x - (state->have_mag_bias ? state->mag_bias_x : 0.0f),
			state->mag_y - (state->have_mag_bias ? state->mag_bias_y : 0.0f),
			state->mag_z - (state->have_mag_bias ? state->mag_bias_z : 0.0f),
		};
		float m_w[3];
		spu_rotate_vec(state->qx, state->qy, state->qz, state->qw, m_dev, m_w);
		float horiz = sqrtf(m_w[0] * m_w[0] + m_w[1] * m_w[1]);
		if (horiz > 1.0f) {
			float target_yaw = -atan2f(m_w[1], m_w[0]);
			if (!state->have_yaw) {
				state->yaw_mag = target_yaw;
				state->have_yaw = true;
			} else {
				/* Slow complementary correction (~1 s time constant at 50 Hz) to reject raw mag noise. */
				float diff = target_yaw - state->yaw_mag;
				while (diff > (float)M_PI) diff -= 2.0f * (float)M_PI;
				while (diff < -(float)M_PI) diff += 2.0f * (float)M_PI;
				state->yaw_mag += 0.02f * diff;
				while (state->yaw_mag > (float)M_PI) state->yaw_mag -= 2.0f * (float)M_PI;
				while (state->yaw_mag < -(float)M_PI) state->yaw_mag += 2.0f * (float)M_PI;
			}
		}
		/* Left-multiply q_z(yaw_mag) * q_6 to align world +X to magnetic north without altering gravity. */
		float half = 0.5f * state->yaw_mag;
		float cz = cosf(half), sz = sinf(half);
		q9x = cz * state->qx - sz * state->qy;
		q9y = cz * state->qy + sz * state->qx;
		q9z = cz * state->qz + sz * state->qw;
		q9w = cz * state->qw - sz * state->qz;
		spu_normalize_quat(&q9x, &q9y, &q9z, &q9w);
		if (state->have_yaw) {
			float raw_deg = spu_fusion_heading_from_quat(q9x, q9y, q9z, q9w);
			heading_deg = spu_fusion_stabilize_heading(state, raw_deg, rate);
			heading_acc = 10.0f;
			valid_heading = true;
		}
		if (state->have_mag_bias && state->mag_cal_accuracy > 0) {
			mag_acc = state->mag_cal_accuracy;
		}
	}

	struct __attribute__((packed)) {
		uint8_t type;             /* +0x00 */
		int8_t mag_accuracy;      /* +0x01: CMMagneticFieldCalibrationAccuracy (-1..2) */
		uint16_t status;          /* +0x02: bit 8 = initialized, bit 3 = yawCorrection */
		uint64_t client_id;       /* +0x04 */
		float temperature;        /* +0x0c */
		float raw_mag[3];         /* +0x10: uncalibrated magnetic field (uT) */
		float qx, qy, qz, qw;     /* +0x1c: 9-axis quaternion (device -> world) */
		float rate[3];            /* +0x2c: rotation rate (rad/s) */
		float user_accel[3];      /* +0x38: user acceleration (g) */
		float heading;            /* +0x44: magnetic heading in degrees [0, 360) */
		float heading_accuracy;   /* +0x48: heading accuracy in degrees (-1 = invalid) */
		float mag_bias[3];        /* +0x4c: hard-iron bias subtracted from raw_mag */
		float mag_bias_var[3];    /* +0x58: magnetic bias estimate variance */
		float aux[2];             /* +0x64: trailing sensor fields (-1.0f, 0.0f) */
	} pkt;

	_Static_assert(sizeof(pkt) == sizeof(out->bytes), "iOS 27.2 type-2 SPU report must be 108 bytes");
	memset(&pkt, 0, sizeof(pkt));
	pkt.type = SPU_REPORT_TYPE_9AXIS;
	pkt.mag_accuracy = mag_acc;
	pkt.status = SPU_REPORT_STATUS_INITIALIZED | (valid_heading ? SPU_REPORT_STATUS_YAW_CORR : 0u);
	pkt.client_id = state->sequence;
	pkt.temperature = 25.0f;
	pkt.raw_mag[0] = state->mag_x;
	pkt.raw_mag[1] = state->mag_y;
	pkt.raw_mag[2] = state->mag_z;
	pkt.qx = q9x;
	pkt.qy = q9y;
	pkt.qz = q9z;
	pkt.qw = q9w;
	pkt.rate[0] = rate[0];
	pkt.rate[1] = rate[1];
	pkt.rate[2] = rate[2];
	pkt.user_accel[0] = uacc[0];
	pkt.user_accel[1] = uacc[1];
	pkt.user_accel[2] = uacc[2];
	pkt.heading = heading_deg;
	pkt.heading_accuracy = heading_acc;
	if (state->have_mag_bias) {
		pkt.mag_bias[0] = state->mag_bias_x;
		pkt.mag_bias[1] = state->mag_bias_y;
		pkt.mag_bias[2] = state->mag_bias_z;
	}
	pkt.aux[0] = -1.0f;
	pkt.aux[1] = 0.0f;
	memcpy(out->bytes, &pkt, sizeof(pkt));
	return true;
}

#endif /* DARWIN_SPU_FUSION_H */
