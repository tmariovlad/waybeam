#ifndef PIPELINE_COMMON_H
#define PIPELINE_COMMON_H

#include "sensor_select.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/** Per-frame-type bit thresholds of the super-frame cap (SetSuperFrameCfg). */
typedef struct {
	uint32_t i_bits, p_bits, b_bits;
} PipelineSuperFrameThr;

/** P and B frames are capped at `kbits`; I frames are never capped.  A key
 * frame that cannot be coded below its threshold is aborted and coded again
 * at the same size, forever: the channel stops for good (measured on this
 * SoC, github.com/gilankpam/mabur, 2026-09-03-handover-venc-overshoot.md). */
PipelineSuperFrameThr pipeline_common_superframe_thr(uint32_t kbits);

/** Convert GOP duration in seconds to frame count. */
uint32_t pipeline_common_gop_frames(double gop_seconds, uint32_t fps);

/** Build sensor selection config from requested video parameters. */
SensorSelectConfig pipeline_common_build_sensor_select_config(int forced_pad,
	int forced_mode, uint32_t target_width, uint32_t target_height,
	uint32_t target_fps);
/** Log the selected sensor mode and actual frame rate. */
void pipeline_common_report_selected_fps(const char *prefix,
	uint32_t requested_fps, const SensorSelectResult *sensor);
/** Clamp requested image dimensions to maximum supported size. */
void pipeline_common_clamp_image_size(const char *prefix, uint32_t max_width,
	uint32_t max_height, uint32_t *image_width, uint32_t *image_height);

/** Precrop rectangle for aspect ratio correction. */
typedef struct {
	uint16_t x, y, w, h;
} PipelinePrecropRect;

/** Resolve the effective AE max-shutter cap (microseconds) with the canonical
 * precedence: env WAYBEAM_MAX_SHUTTER_US > cfg_max_shutter_us > 1000000/fps.
 * Returns 0 only when all three are 0 (no fps, no cfg, no env) — callers treat
 * 0 as "auto / leave the bin default".  Single source of truth so the one-shot
 * pipeline cap AND the cus3a supervisory thread agree (HB-45: the env used to
 * be honored only at init, then cus3a clobbered it back to the frame period). */
uint32_t pipeline_common_resolve_max_shutter_us(uint32_t cfg_max_shutter_us,
	uint32_t fps);

/** Resolve the full AE shutter WINDOW (min,max) in microseconds from the
 * exposure-control config, single source of truth for the one-shot cap and the
 * cus3a supervisory tick.  Precedence / semantics:
 *   - fix_us > 0      → pinned shutter: out_min = out_max = fix_us (AE has no
 *                       room to move the shutter; gain still floats).
 *   - else            → out_max = resolve_max_shutter_us(max_us, fps)
 *                       (env > max_us > frame period);
 *                       out_min = min_us (0 = leave ISP bin default).
 * out_min is clamped to ≤ out_max when both are non-zero.  Pointers may be NULL.
 * env WAYBEAM_MAX_SHUTTER_US still overrides the max (via resolve_max_shutter). */
void pipeline_common_resolve_shutter_window(uint32_t fix_us, uint32_t min_us,
	uint32_t max_us, uint32_t fps, uint32_t *out_min, uint32_t *out_max);

/** Exposure-control parameters for the one-shot AE limit apply.
 * All fields 0 = "off / use bin default" (back-compat with the old
 * max-shutter-only behaviour). Lets the one-shot path honour the same
 * exposure controls as the cus3a tick, so they work even when the cus3a
 * supervisory thread is NOT running (aeEngine="sdk", the default). */
typedef struct {
	uint32_t max_shutter_us;   /* AE max shutter cap (env override applies) */
	uint32_t fix_shutter_us;   /* >0 = pin shutter (min==max==fix) */
	uint32_t min_shutter_us;   /* AE min shutter floor (0 = bin default) */
	uint32_t gain_min;         /* AE min sensor gain (0 = bin default) */
} PipelineExposureParams;

/** Cap AE exposure limits for target FPS. fps = 0 is a no-op.
 * Applies shutter window (fix/min/max via resolve_shutter_window) + gain floor
 * in one MI_ISP_AE_SetExposureLimit write.  Precedence for max:
 * env WAYBEAM_MAX_SHUTTER_US > params->max_shutter_us > 1000000/fps.
 * params may be NULL → max-shutter-only (0) legacy behaviour. */
int pipeline_common_cap_exposure_for_fps(uint32_t fps,
	const PipelineExposureParams *params);

/** Compute frame-lost overshoot threshold in bits/s from target bitrate.
 * Formula: bits + max(20%% margin, 512 kbit/s).  Low bitrates need the
 * absolute floor so I-frames in VBR/AVBR don't trip frame drops.
 * Clamps kbps to 200000 to keep kbps*1024 inside uint32_t. */
uint32_t pipeline_common_frame_lost_threshold(uint32_t kbps);

/** Compute crop rectangle for the VIF/SCL stage.
 * keep_aspect = true  → center-crop the sensor to the aspect ratio of
 *                       image_w x image_h with 2-pixel alignment.
 * keep_aspect = false → return the full sensor area; image_w/image_h are
 *                       ignored and the downstream scaler will stretch. */
PipelinePrecropRect pipeline_common_compute_precrop(uint32_t sensor_w,
	uint32_t sensor_h, uint32_t image_w, uint32_t image_h,
	bool keep_aspect);

/** Resolve which ISP bin path to load.  Resolution order:
 *   1. configured_path is non-empty AND access(R_OK) succeeds → use it
 *   2. else /etc/sensors/<lowercase prefix of sensor_name>.bin if readable
 *      (prefix = sensor_name truncated at first non-alnum, e.g.
 *      "IMX335_MIPI" → "imx335")
 *   3. else write "" (caller skips the load)
 *
 * Logs the chosen path and the reason on stdout (one line, "> ISP bin: ...").
 *
 * out_path must hold at least 256 bytes.  sensor_name may be NULL or
 * empty — the fallback is then skipped.
 *
 * Returns 1 if a path was chosen (out_path filled), 0 if no path
 * could be resolved (out_path = ""). */
int pipeline_common_resolve_isp_bin(const char *configured_path,
	const char *sensor_name, char *out_path, size_t out_sz);

/** Scale QP proportionally for a given band level.
 * level 1 = outermost (weakest), level steps = innermost (full qp).
 * Higher-index ROI regions override lower ones in overlap zones. */
static inline int pipeline_common_scale_roi_qp(int qp, int level, int steps)
{
	int mag;

	if (steps < 1 || level < 1 || level > steps)
		return 0;
	mag = abs(qp);
	mag = (mag * level + steps / 2) / steps;
	return qp < 0 ? -mag : mag;
}

/** Maximum number of ROI band regions. */
#define PIPELINE_ROI_MAX_STEPS 4

#endif /* PIPELINE_COMMON_H */
