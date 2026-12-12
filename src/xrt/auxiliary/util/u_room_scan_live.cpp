// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#include "util/u_room_scan_live.h"
#include "xrt/xrt_config_have.h"
#include "xrt/xrt_config_os.h"
#include "util/u_logging.h"
#include "util/u_time.h"
#include "math/m_api.h"
#include "math/m_vec3.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <map>
#include <unordered_map>
#include <tuple>
#include <vector>

#ifdef XRT_HAVE_OPENCV
#include <condition_variable>
#include <thread>
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>
#endif

static std::mutex g_active_mutex;
static struct u_room_scan_live *g_active_live = nullptr;

void
u_room_scan_live_set_active(struct u_room_scan_live *live)
{
	std::lock_guard<std::mutex> lock(g_active_mutex);
	g_active_live = live;
}

bool
u_room_scan_live_available(void)
{
	std::lock_guard<std::mutex> lock(g_active_mutex);
	return g_active_live != nullptr;
}

bool
u_room_scan_live_snapshot_active(struct u_room_scan_live_mesh *out)
{
	if (out == nullptr) {
		return false;
	}
	std::lock_guard<std::mutex> lock(g_active_mutex);
	if (g_active_live == nullptr || !u_room_scan_live_is_enabled(g_active_live)) {
		std::memset(out, 0, sizeof(*out));
		return false;
	}
	u_room_scan_live_snapshot(g_active_live, out);
	return true;
}

bool
u_room_scan_live_control_active(enum u_room_scan_control_action action,
                                struct u_room_scan_live_status *out_status,
                                struct u_play_area_polygon *out_candidate)
{
	if (out_status != nullptr) {
		std::memset(out_status, 0, sizeof(*out_status));
	}
	std::lock_guard<std::mutex> lock(g_active_mutex);
	if (g_active_live == nullptr) {
		return false;
	}
	bool ok = true;
	if (action == U_ROOM_SCAN_START) {
		u_room_scan_live_set_enabled(g_active_live, true);
	} else if (action == U_ROOM_SCAN_STOP) {
		u_room_scan_live_set_enabled(g_active_live, false);
	}
	struct u_room_scan_live_mesh mesh = {};
	u_room_scan_live_snapshot(g_active_live, &mesh);
	if (out_status != nullptr) {
		out_status->active = u_room_scan_live_is_enabled(g_active_live);
		out_status->keyframes_fused = mesh.keyframes_fused;
		out_status->triangle_count = mesh.triangle_count;
		out_status->has_floor_y = mesh.has_floor_y;
		out_status->floor_y = mesh.floor_y;
		out_status->candidate_ready = mesh.candidate_ready;
	}
	if (action == U_ROOM_SCAN_STAGE_CANDIDATE) {
		if (!u_room_scan_live_is_enabled(g_active_live) || !mesh.candidate_ready || out_candidate == nullptr) {
			ok = false;
		} else {
			*out_candidate = mesh.candidate_polygon;
		}
	}
	return ok;
}

#ifndef XRT_HAVE_OPENCV

struct u_room_scan_live *
u_room_scan_live_create(const struct u_passthrough_calibration *cal,
                        uint32_t width,
                        uint32_t height,
                        bool start_enabled)
{
	(void)cal;
	(void)width;
	(void)height;
	(void)start_enabled;
	return nullptr;
}

void
u_room_scan_live_destroy(struct u_room_scan_live **ptr)
{
	if (ptr != nullptr) {
		*ptr = nullptr;
	}
}

void
u_room_scan_live_set_enabled(struct u_room_scan_live *live, bool enabled)
{
	(void)live;
	(void)enabled;
}

bool
u_room_scan_live_is_enabled(struct u_room_scan_live *live)
{
	(void)live;
	return false;
}

bool
u_room_scan_live_enqueue(struct u_room_scan_live *live,
                         struct xrt_frame *left,
                         struct xrt_frame *right,
                         const struct xrt_space_relation *head_relation)
{
	(void)live;
	(void)left;
	(void)right;
	(void)head_relation;
	return false;
}

void
u_room_scan_live_snapshot(struct u_room_scan_live *live, struct u_room_scan_live_mesh *out)
{
	(void)live;
	if (out != nullptr) {
		std::memset(out, 0, sizeof(*out));
	}
}

#else // XRT_HAVE_OPENCV

namespace {

constexpr int kGridX = 84; // 84 * 0.15m = 12.6m
constexpr int kGridY = 28; // 28 * 0.15m = 4.2m
constexpr int kGridZ = kGridX;
constexpr float kVoxelM = 0.15f;
constexpr double kSurfaceCellM = 0.12;
constexpr double kDepthMaxM = 6.0;
constexpr int kSurfaceStride = 6;
constexpr float kSafetyMarginM = 0.30f;
constexpr int64_t kMinIntervalNs = 180 * U_TIME_1MS_IN_NS;
constexpr int64_t kMaxPairSkewNs = 5 * U_TIME_1MS_IN_NS;
constexpr float kMinTransM = 0.10f;
constexpr float kMinRotRad = 0.12f; // ~7 deg
constexpr float kMaxAngularSpeed = 1.4f;

inline cv::Matx33d
quat_to_mat(const struct xrt_quat &q)
{
	const double x = q.x, y = q.y, z = q.z, w = q.w;
	return cv::Matx33d(1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - z * w), 2.0 * (x * z + y * w),
	                   2.0 * (x * y + z * w), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - x * w),
	                   2.0 * (x * z - y * w), 2.0 * (y * z + x * w), 1.0 - 2.0 * (x * x + y * y));
}

inline float
quat_angle(const struct xrt_quat &a, const struct xrt_quat &b)
{
	float dot = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
	if (dot > 1.0f) {
		dot = 1.0f;
	}
	return 2.0f * std::acos(dot);
}

void
decode_bc4_to_mat(const uint8_t *src, size_t size, int w, int h, cv::Mat &dst)
{
	dst.create(h, w, CV_8UC1);
	const int bx = w / 4;
	const int by = h / 4;
	if (size < static_cast<size_t>(bx) * static_cast<size_t>(by) * 8) {
		dst.setTo(0);
		return;
	}
	for (int gy = 0; gy < by; ++gy) {
		for (int gx = 0; gx < bx; ++gx) {
			const uint8_t *blk = src + (static_cast<size_t>(gy) * bx + gx) * 8;
			const int r0 = blk[0];
			const int r1 = blk[1];
			uint8_t pal[8];
			pal[0] = static_cast<uint8_t>(r0);
			pal[1] = static_cast<uint8_t>(r1);
			if (r0 > r1) {
				for (int i = 1; i <= 6; ++i) {
					pal[i + 1] = static_cast<uint8_t>(((7 - i) * r0 + i * r1 + 3) / 7);
				}
			} else {
				for (int i = 1; i <= 4; ++i) {
					pal[i + 1] = static_cast<uint8_t>(((5 - i) * r0 + i * r1 + 2) / 5);
				}
				pal[6] = 0;
				pal[7] = 255;
			}
			uint64_t bits = 0;
			for (int b = 0; b < 6; ++b) {
				bits |= static_cast<uint64_t>(blk[2 + b]) << (8 * b);
			}
			for (int py = 0; py < 4; ++py) {
				uint8_t *row = dst.ptr<uint8_t>(gy * 4 + py) + gx * 4;
				for (int px = 0; px < 4; ++px) {
					row[px] = pal[bits & 7u];
					bits >>= 3;
				}
			}
		}
	}
}

void
frame_to_gray(const struct xrt_frame *f, cv::Mat &dst)
{
	if (f->format == XRT_FORMAT_BC4) {
		decode_bc4_to_mat(f->data, f->size, static_cast<int>(f->width), static_cast<int>(f->height), dst);
	} else {
		cv::Mat view(static_cast<int>(f->height), static_cast<int>(f->width), CV_8UC1, f->data, f->stride);
		view.copyTo(dst);
	}
}

bool
contour_fits_component(const std::vector<cv::Point> &contour, const cv::Mat &comp)
{
	cv::Mat filled = cv::Mat::zeros(comp.size(), CV_8UC1);
	std::vector<std::vector<cv::Point>> polys{contour};
	cv::fillPoly(filled, polys, cv::Scalar(1));
	for (int r = 0; r < comp.rows; ++r) {
		const uint8_t *fr = filled.ptr<uint8_t>(r);
		const uint8_t *cr = comp.ptr<uint8_t>(r);
		for (int c = 0; c < comp.cols; ++c) {
			if (fr[c] != 0 && cr[c] == 0) {
				return false;
			}
		}
	}
	// Check every polygon edge against unsafe cells via exact slab intersection.
	const size_t n = contour.size();
	for (size_t i = 0; i < n; ++i) {
		const cv::Point a = contour[i];
		const cv::Point b = contour[(i + 1) % n];
		const int c0 = std::max(0, std::min(a.x, b.x));
		const int c1 = std::min(comp.cols - 1, std::max(a.x, b.x));
		const int r0 = std::max(0, std::min(a.y, b.y));
		const int r1 = std::min(comp.rows - 1, std::max(a.y, b.y));
		const double dc = static_cast<double>(b.x - a.x);
		const double dr = static_cast<double>(b.y - a.y);
		for (int r = r0; r <= r1; ++r) {
			const uint8_t *cr = comp.ptr<uint8_t>(r);
			for (int c = c0; c <= c1; ++c) {
				if (cr[c] != 0) {
					continue;
				}
				double enter = 0.0, leave = 1.0;
				const double off_c = static_cast<double>(c - a.x);
				const double off_r = static_cast<double>(r - a.y);
				if (dc == 0.0) {
					if (off_c != 0.0) {
						leave = 0.0;
					}
				} else {
					const double t1 = (off_c - 0.5) / dc;
					const double t2 = (off_c + 0.5) / dc;
					enter = std::max(enter, std::min(t1, t2));
					leave = std::min(leave, std::max(t1, t2));
				}
				if (dr == 0.0) {
					if (off_r != 0.0) {
						leave = 0.0;
					}
				} else {
					const double t1 = (off_r - 0.5) / dr;
					const double t2 = (off_r + 0.5) / dr;
					enter = std::max(enter, std::min(t1, t2));
					leave = std::min(leave, std::max(t1, t2));
				}
				if (enter < leave) {
					return false;
				}
			}
		}
	}
	return true;
}

} // namespace

using SurfaceCell = std::tuple<int, int, int, int>;

struct SurfacePatch
{
	cv::Vec3d center;
	struct u_room_scan_triangle triangles[2];
	uint32_t last_frame = 0;
	uint32_t observations = 0;
	double size = 0.0;
};

static int
surface_cell(double metres, double spacing)
{
	return static_cast<int>(std::floor(metres / spacing));
}

static struct xrt_vec3
surface_vertex(const cv::Vec3d &p)
{
	return {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
}

struct u_room_scan_live
{
	int src_w = 0;
	int src_h = 0;
	int rect_w = 0;
	int rect_h = 0;
	double fx = 0.0;
	double cx = 0.0;
	double cy = 0.0;
	double baseline = 0.0;
	cv::Mat map0x, map0y, map1x, map1y;
	cv::Matx33d R_head_from_rect0;
	cv::Vec3d t_head_from_cam0;
	cv::Ptr<cv::CLAHE> clahe;
	cv::Ptr<cv::StereoSGBM> sgbm;

	// Voxel grid anchored on first keyframe.
	bool grid_anchored = false;
	float min_x = 0.0f, min_y = 0.0f, min_z = 0.0f;
	struct xrt_vec3 seed_head_pos = {0, 0, 0};
	std::vector<uint16_t> occ;
	std::vector<uint16_t> free_vox;
	std::map<SurfaceCell, SurfacePatch> patches;
	double highest_head_y = 0.0;
	float previous_floor_y = 0.0f;
	unsigned floor_agreement = 0;
	uint64_t generation = 0;
	uint64_t worker_generation = 0;
	uint32_t keyframes_fused = 0;

	// Motion gating (enqueue thread).
	std::atomic<bool> enabled{false};
	bool has_last = false;
	int64_t last_ns = 0;
	struct xrt_pose last_pose = XRT_POSE_IDENTITY;

	// Worker synchronization.
	std::mutex queue_mutex;
	std::condition_variable queue_cv;
	bool stopping = false;
	bool reset_requested = false;
	struct xrt_frame *pending_left = nullptr;
	struct xrt_frame *pending_right = nullptr;
	struct xrt_pose pending_pose = XRT_POSE_IDENTITY;
	std::thread worker;

	// Published mesh snapshot.
	std::mutex mesh_mutex;
	struct u_room_scan_live_mesh published = {};

	inline size_t
	vidx(int ix, int iy, int iz) const
	{
		return (static_cast<size_t>(ix) * kGridY + static_cast<size_t>(iy)) * kGridZ + static_cast<size_t>(iz);
	}

	void
	reset_grid()
	{
		grid_anchored = false;
		keyframes_fused = 0;
		patches.clear();
		floor_agreement = 0;
		std::fill(occ.begin(), occ.end(), 0);
		std::fill(free_vox.begin(), free_vox.end(), 0);
		std::lock_guard<std::mutex> lock(mesh_mutex);
		std::memset(&published, 0, sizeof(published));
	}

	void
	process_keyframe(const struct xrt_frame *left_f, const struct xrt_frame *right_f, const struct xrt_pose &head_pose)
	{
		cv::Mat gray_l, gray_r, rect_l, rect_r, eq_l, eq_r;
		frame_to_gray(left_f, gray_l);
		frame_to_gray(right_f, gray_r);
		cv::remap(gray_l, rect_l, map0x, map0y, cv::INTER_LINEAR, cv::BORDER_CONSTANT);
		cv::remap(gray_r, rect_r, map1x, map1y, cv::INTER_LINEAR, cv::BORDER_CONSTANT);
		clahe->apply(rect_l, eq_l);
		clahe->apply(rect_r, eq_r);

		cv::Mat disp_l_16, disp_r_flip_16, eq_l_flip, eq_r_flip;
		sgbm->compute(eq_l, eq_r, disp_l_16);
		cv::flip(eq_l, eq_l_flip, 1);
		cv::flip(eq_r, eq_r_flip, 1);
		sgbm->compute(eq_r_flip, eq_l_flip, disp_r_flip_16);

		if (!grid_anchored) {
			min_x = head_pose.position.x - 0.5f * kGridX * kVoxelM;
			min_y = head_pose.position.y - 2.4f;
			min_z = head_pose.position.z - 0.5f * kGridZ * kVoxelM;
			seed_head_pos = head_pose.position;
			highest_head_y = head_pose.position.y;
			grid_anchored = true;
		}

		const cv::Matx33d R_wh = quat_to_mat(head_pose.orientation);
		const cv::Vec3d t_wh(head_pose.position.x, head_pose.position.y, head_pose.position.z);
		const cv::Matx33d R_wr = R_wh * R_head_from_rect0;
		const cv::Vec3d cam_orig = R_wh * t_head_from_cam0 + t_wh;

		std::vector<uint8_t> seen_occ(occ.size(), 0);
		std::vector<uint8_t> seen_free(occ.size(), 0);

		highest_head_y = std::max(highest_head_y, static_cast<double>(head_pose.position.y));
		const int stride = 2;
		cv::Mat_<cv::Vec3d> surface(rect_h / stride, rect_w / stride, cv::Vec3d(NAN, NAN, NAN));
		for (int y = 0; y < rect_h; y += stride) {
			const int16_t *dl_row = disp_l_16.ptr<int16_t>(y);
			const int16_t *dr_row = disp_r_flip_16.ptr<int16_t>(y);
			for (int x = 0; x < rect_w; x += stride) {
				const float d = static_cast<float>(dl_row[x]) / 16.0f;
				if (d <= 0.75f) {
					continue;
				}
				const int xr = static_cast<int>(std::lround(static_cast<float>(x) - d));
				if (xr < 0 || xr >= rect_w) {
					continue;
				}
				const float dr = static_cast<float>(dr_row[rect_w - 1 - xr]) / 16.0f;
				if (dr <= 0.0f || std::fabs(d - dr) > (d < 12.0f ? 0.75f : 1.25f)) {
					continue;
				}
				const double z = (fx * baseline) / static_cast<double>(d);
				if (z < 0.35 || z > kDepthMaxM) {
					continue;
				}
				const cv::Vec3d p_rect((static_cast<double>(x) - cx) * z / fx,
				                       (static_cast<double>(y) - cy) * z / fx, z);
				const cv::Vec3d p_w = R_wr * p_rect + cam_orig;
				surface(y / stride, x / stride) = p_w;

				const int ix = static_cast<int>(std::floor((p_w[0] - min_x) / kVoxelM));
				const int iy = static_cast<int>(std::floor((p_w[1] - min_y) / kVoxelM));
				const int iz = static_cast<int>(std::floor((p_w[2] - min_z) / kVoxelM));
				if (ix >= 0 && ix < kGridX && iy >= 0 && iy < kGridY && iz >= 0 && iz < kGridZ) {
					seen_occ[vidx(ix, iy, iz)] = 1;
				}
				const cv::Vec3d ray = p_w - cam_orig;
				const double dist = cv::norm(ray);
				const double max_s = dist - kVoxelM;
				if (max_s > 0.25 && dist > 1e-4) {
					const cv::Vec3d dir = ray * (1.0 / dist);
					for (double s = 0.25; s < max_s; s += 0.5 * kVoxelM) {
						const cv::Vec3d q = cam_orig + dir * s;
						const int fx_i = static_cast<int>(std::floor((q[0] - min_x) / kVoxelM));
						const int fy_i = static_cast<int>(std::floor((q[1] - min_y) / kVoxelM));
						const int fz_i = static_cast<int>(std::floor((q[2] - min_z) / kVoxelM));
						if (fx_i >= 0 && fx_i < kGridX && fy_i >= 0 && fy_i < kGridY &&
						    fz_i >= 0 && fz_i < kGridZ) {
							seen_free[vidx(fx_i, fy_i, fz_i)] = 1;
						}
					}
				}
			}
		}

		for (size_t i = 0; i < occ.size(); ++i) {
			if (seen_occ[i] && occ[i] < 65535) {
				occ[i]++;
			}
			if (seen_free[i] && free_vox[i] < 65535) {
				free_vox[i]++;
			}
		}
		keyframes_fused++;
		fuse_surfaces(surface, cam_orig);
		rebuild_mesh();
	}

	bool
	extract_candidate_polygon(float floor_y, struct u_play_area_polygon *out) const
	{
		const uint16_t req = keyframes_fused < 2 ? 1 : 2;
		auto is_occ = [&](int x, int y, int z) -> bool {
			const size_t i = vidx(x, y, z);
			return occ[i] >= req && static_cast<float>(occ[i]) >= 0.25f * static_cast<float>(free_vox[i]);
		};
		auto is_free = [&](int x, int y, int z) -> bool {
			const size_t i = vidx(x, y, z);
			return free_vox[i] >= req && occ[i] == 0;
		};
		auto y_to_iy = [&](float y) -> int {
			return std::clamp(static_cast<int>(std::floor((y - min_y) / kVoxelM)), 0, kGridY - 1);
		};
		const int f0 = y_to_iy(floor_y - 0.12f);
		const int f1 = std::min(kGridY - 1, y_to_iy(floor_y + 0.12f));
		const int o0 = y_to_iy(floor_y + 0.15f);
		if (floor_y + 2.0f >= min_y + kGridY * kVoxelM) {
			return false;
		}
		const int o1 = y_to_iy(floor_y + 2.00f);

		cv::Mat clean = cv::Mat::zeros(kGridX, kGridZ, CV_8UC1);
		for (int ix = 0; ix < kGridX; ++ix) {
			for (int iz = 0; iz < kGridZ; ++iz) {
				bool floor_seen = false;
				for (int iy = f0; iy <= f1; ++iy) {
					if (is_occ(ix, iy, iz)) {
						floor_seen = true;
						break;
					}
				}
				if (!floor_seen) {
					continue;
				}
				bool all_free = true;
				for (int iy = o0; iy <= o1; ++iy) {
					if (!is_free(ix, iy, iz)) {
						all_free = false;
						break;
					}
				}
				if (all_free) {
					clean.at<uint8_t>(ix, iz) = 1;
				}
			}
		}

		const int margin_vox = std::max(1, static_cast<int>(std::ceil(kSafetyMarginM / kVoxelM)));
		cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE,
		                                           cv::Size(2 * margin_vox + 1, 2 * margin_vox + 1));
		cv::Mat safe;
		cv::erode(clean, safe, kernel, cv::Point(-1, -1), 1, cv::BORDER_CONSTANT, cv::Scalar(0));

		cv::Mat labels, stats, centroids;
		int num_labels = cv::connectedComponentsWithStats(safe, labels, stats, centroids, 4, CV_32S);
		if (num_labels <= 1) {
			return false;
		}
		const int sx = std::clamp(static_cast<int>(std::floor((seed_head_pos.x - min_x) / kVoxelM)), 0, kGridX - 1);
		const int sz = std::clamp(static_cast<int>(std::floor((seed_head_pos.z - min_z) / kVoxelM)), 0, kGridZ - 1);
		int seed_label = labels.at<int>(sx, sz);
		if (seed_label == 0) {
			int best_area = 0;
			for (int l = 1; l < num_labels; ++l) {
				int area = stats.at<int>(l, cv::CC_STAT_AREA);
				if (area > best_area) {
					best_area = area;
					seed_label = l;
				}
			}
		}
		if (seed_label == 0) {
			return false;
		}

		cv::Mat comp = (labels == seed_label);
		comp.convertTo(comp, CV_8UC1, 1.0 / 255.0);
		std::vector<std::vector<cv::Point>> contours;
		cv::findContours(comp, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
		if (contours.empty()) {
			return false;
		}
		auto best_it = std::max_element(contours.begin(), contours.end(),
		                                [](const auto &a, const auto &b) { return cv::contourArea(a) < cv::contourArea(b); });

		static const double kEpsilons[] = {0.0, 0.8, 1.5, 2.5, 4.0, 6.0};
		for (double eps : kEpsilons) {
			std::vector<cv::Point> approx;
			cv::approxPolyDP(*best_it, approx, eps, true);
			if (approx.size() < 3 || approx.size() > U_PLAY_AREA_MAX_POINTS) {
				continue;
			}
			if (!contour_fits_component(approx, comp)) {
				continue;
			}
			struct u_play_area_polygon poly = {};
			poly.floor_y = floor_y;
			poly.count = static_cast<uint32_t>(approx.size());
			for (size_t i = 0; i < approx.size(); ++i) {
				poly.points[i].x = min_x + (static_cast<float>(approx[i].y) + 0.5f) * kVoxelM;
				poly.points[i].y = min_z + (static_cast<float>(approx[i].x) + 0.5f) * kVoxelM;
			}
			if (u_play_area_valid(&poly)) {
				*out = poly;
				return true;
			}
		}
		return false;
	}

	// Tessellate the measured depth image. The edge test skips occlusion boundaries
	// and isolated disparities, and separate views must agree in world space.
	void
	fuse_surfaces(const cv::Mat_<cv::Vec3d> &surface, const cv::Vec3d &camera)
	{
		constexpr int step = kSurfaceStride / 2;
		for (int y = step; y + step < surface.rows; y += step) {
			for (int x = step; x + step < surface.cols; x += step) {
				const auto &a = surface(y - step, x - step);
				const auto &b = surface(y - step, x + step);
				const auto &c = surface(y + step, x + step);
				const auto &d = surface(y + step, x - step);
				const auto &center = surface(y, x);
				if (!std::isfinite(center[0])) {
					continue;
				}
				const double range = cv::norm(center - camera);
				const double max_edge = std::clamp(0.085 * range, 0.12, 0.38);
				const double size =
				    std::max({cv::norm(a - b), cv::norm(b - c), cv::norm(c - d), cv::norm(d - a)});
				if (!(size < max_edge) || !(cv::norm(a - c) < 1.5 * max_edge) ||
				    !(cv::norm(b - d) < 1.5 * max_edge) ||
				    !(cv::norm(center - (a + b + c + d) * 0.25) < 0.35 * max_edge)) {
					continue;
				}
				const cv::Vec3d n0 = (b - a).cross(c - a), n1 = (c - a).cross(d - a);
				const double n0_size = cv::norm(n0), n1_size = cv::norm(n1);
				if (n0_size < 1e-6 || n1_size < 1e-6 || n0.dot(n1) < 0.8 * n0_size * n1_size) {
					continue;
				}
				const cv::Vec3d normal = n0 / n0_size;
				const int wall_axis = std::abs(normal[0]) > std::abs(normal[2]) ? 0 : 2;
				const int axis = std::abs(normal[1]) > 0.9 ? 1 : wall_axis;
				const SurfaceCell key{surface_cell(center[0], kSurfaceCellM),
				                      surface_cell(center[1], kSurfaceCellM),
				                      surface_cell(center[2], kSurfaceCellM), axis};
				auto &patch = patches[key];
				if (patch.last_frame != keyframes_fused) {
					patch.last_frame = keyframes_fused;
					++patch.observations;
				}
				if (size > patch.size) {
					patch.size = size;
					patch.center = center;
					patch.triangles[0] = {
					    {surface_vertex(a), surface_vertex(b), surface_vertex(c)}};
					patch.triangles[1] = {
					    {surface_vertex(a), surface_vertex(c), surface_vertex(d)}};
				}
			}
		}
	}

	// Fit a level plane to the lowest broadly supported horizontal patch. Count
	// distinct surface cells, so repeated views of a small object cannot dominate.
	bool
	estimate_floor(float &floor_y) const
	{
		constexpr double inlier_m = 0.055;
		std::vector<cv::Vec3d> horizontal;
		for (const auto &[key, patch] : patches) {
			const double below_head = highest_head_y - patch.center[1];
			if (std::get<3>(key) == 1 && has_surface_support(patch) && below_head >= 1.25 &&
			    below_head <= 2.3) {
				horizontal.push_back(patch.center);
			}
		}
		for (double y = highest_head_y - 2.3; y <= highest_head_y - 1.25; y += 0.04) {
			std::map<std::pair<int, int>, cv::Vec3d> cells;
			for (const auto &p : horizontal) {
				if (std::abs(p[1] - y) <= inlier_m) {
					cells.try_emplace(std::pair{surface_cell(p[0], kSurfaceCellM),
					                            surface_cell(p[2], kSurfaceCellM)},
					                  p);
				}
			}
			if (cells.size() < 24) {
				continue;
			}
			cv::Vec3d mean(0.0, 0.0, 0.0);
			for (const auto &[key, p] : cells) {
				mean += p;
			}
			mean *= 1.0 / cells.size();
			cv::Matx33d cov = cv::Matx33d::zeros();
			for (const auto &[key, p] : cells) {
				const cv::Vec3d centered = p - mean;
				cov += centered * centered.t();
			}
			cv::Vec3d values;
			cv::Matx33d axes;
			cv::eigen(cv::Mat(cov / static_cast<double>(cells.size())), values, axes);
			const double vertical = std::abs(axes(2, 1));
			if (values[1] < 0.05 || vertical < 0.985 || values[2] > 0.0016) {
				continue;
			}
			floor_y = static_cast<float>(mean[1]);
			return true;
		}
		return false;
	}

	bool
	has_surface_support(const SurfacePatch &patch) const
	{
		if (patch.observations < 2) {
			return false;
		}
		const auto &p = patch.center;
		const int x = surface_cell(p[0] - min_x, kVoxelM);
		const int y = surface_cell(p[1] - min_y, kVoxelM);
		const int z = surface_cell(p[2] - min_z, kVoxelM);
		if (x < 0 || x >= kGridX || y < 0 || y >= kGridY || z < 0 || z >= kGridZ) {
			return false;
		}
		const size_t i = vidx(x, y, z);
		return occ[i] >= free_vox[i];
	}

	void
	rebuild_mesh()
	{
		float floor_y = 0.0f;
		if (keyframes_fused >= 3 && estimate_floor(floor_y)) {
			floor_agreement =
			    std::abs(floor_y - previous_floor_y) <= 0.07f ? std::min(floor_agreement + 1, 3u) : 1;
			previous_floor_y = floor_y;
		} else {
			floor_agreement = 0;
		}
		const bool has_floor = floor_agreement >= 3;
		struct u_play_area_polygon candidate = {};
		const bool has_candidate = has_floor && extract_candidate_polygon(floor_y, &candidate);

		// Build a uniform, connected triangle blanket on the shared 3D voxel lattice
		// over confidently measured occupied/free boundaries. Unmeasured regions stay
		// open gaps, and separate obstacles (walls, table, sofa) form distinct blankets.
		const uint16_t req = keyframes_fused < 2 ? 1 : 2;
		auto is_conf_occ = [&](int x, int y, int z) -> bool {
			const size_t i = vidx(x, y, z);
			return occ[i] >= req && occ[i] >= free_vox[i];
		};
		auto is_conf_free = [&](int x, int y, int z) -> bool {
			const size_t i = vidx(x, y, z);
			return free_vox[i] >= req && occ[i] < free_vox[i];
		};

		struct BlanketQuad
		{
			uint32_t v[4];
			int parity;
			float dist2;
		};
		struct LatticeVertex
		{
			struct xrt_vec3 origin;
			struct xrt_vec3 pos;
			std::vector<uint32_t> neighbors;
		};

		std::unordered_map<uint32_t, uint32_t> vert_map;
		std::vector<LatticeVertex> verts;
		std::vector<BlanketQuad> quads;
		auto vert_key = [](int vx, int vy, int vz) -> uint32_t {
			return static_cast<uint32_t>(((vx * (kGridY + 1) + vy) * (kGridZ + 1)) + vz);
		};
		auto get_vert = [&](int vx, int vy, int vz) -> uint32_t {
			const uint32_t key = vert_key(vx, vy, vz);
			auto [it, inserted] = vert_map.emplace(key, static_cast<uint32_t>(verts.size()));
			if (inserted) {
				struct xrt_vec3 p = {min_x + static_cast<float>(vx) * kVoxelM,
				                     min_y + static_cast<float>(vy) * kVoxelM,
				                     min_z + static_cast<float>(vz) * kVoxelM};
				verts.push_back({p, p, {}});
			}
			return it->second;
		};

		// 6 cardinal faces: normal direction (dx, dy, dz) and 4 corner offsets in lattice coordinates.
		static const int kDirs[6][3] = {
		    {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
		};
		static const int kFaceCorners[6][4][3] = {
		    {{1, 0, 0}, {1, 1, 0}, {1, 1, 1}, {1, 0, 1}}, // +X
		    {{0, 0, 1}, {0, 1, 1}, {0, 1, 0}, {0, 0, 0}}, // -X
		    {{0, 1, 0}, {0, 1, 1}, {1, 1, 1}, {1, 1, 0}}, // +Y
		    {{0, 0, 1}, {0, 0, 0}, {1, 0, 0}, {1, 0, 1}}, // -Y
		    {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}}, // +Z
		    {{1, 0, 0}, {0, 0, 0}, {0, 1, 0}, {1, 1, 0}}, // -Z
		};

		for (int x = 1; x < kGridX - 1; ++x) {
			for (int y = 1; y < kGridY - 1; ++y) {
				for (int z = 1; z < kGridZ - 1; ++z) {
					if (!is_conf_occ(x, y, z)) {
						continue;
					}
					const float cx = min_x + (static_cast<float>(x) + 0.5f) * kVoxelM - seed_head_pos.x;
					const float cy = min_y + (static_cast<float>(y) + 0.5f) * kVoxelM - seed_head_pos.y;
					const float cz = min_z + (static_cast<float>(z) + 0.5f) * kVoxelM - seed_head_pos.z;
					const float d2 = cx * cx + cy * cy + cz * cz;
					for (int f = 0; f < 6; ++f) {
						if (!is_conf_free(x + kDirs[f][0], y + kDirs[f][1], z + kDirs[f][2])) {
							continue;
						}
						BlanketQuad q = {};
						q.parity = (x + y + z) & 1;
						q.dist2 = d2;
						for (int c = 0; c < 4; ++c) {
							q.v[c] = get_vert(x + kFaceCorners[f][c][0], y + kFaceCorners[f][c][1],
							                  z + kFaceCorners[f][c][2]);
						}
						quads.push_back(q);
					}
				}
			}
		}

		// Build vertex adjacency and connected components so stray 1-2 voxel specks are
		// filtered out while real blankets (walls, tables, sofas) stay intact.
		std::vector<std::vector<uint32_t>> vert_quads(verts.size());
		for (uint32_t qi = 0; qi < quads.size(); ++qi) {
			const auto &q = quads[qi];
			for (int c = 0; c < 4; ++c) {
				const uint32_t a = q.v[c];
				const uint32_t b = q.v[(c + 1) & 3];
				verts[a].neighbors.push_back(b);
				verts[b].neighbors.push_back(a);
				vert_quads[a].push_back(qi);
			}
		}
		for (auto &v : verts) {
			std::sort(v.neighbors.begin(), v.neighbors.end());
			v.neighbors.erase(std::unique(v.neighbors.begin(), v.neighbors.end()), v.neighbors.end());
		}

		// 2-pass clamped Laplacian smoothing drapes the lattice smoothly over obstacles.
		const float max_shift = 0.42f * kVoxelM;
		std::vector<struct xrt_vec3> next_pos(verts.size());
		for (int iter = 0; iter < 2; ++iter) {
			for (size_t i = 0; i < verts.size(); ++i) {
				const auto &v = verts[i];
				if (v.neighbors.empty()) {
					next_pos[i] = v.pos;
					continue;
				}
				float sx = 0.0f, sy = 0.0f, sz = 0.0f;
				for (uint32_t nb : v.neighbors) {
					sx += verts[nb].pos.x;
					sy += verts[nb].pos.y;
					sz += verts[nb].pos.z;
				}
				const float inv = 1.0f / static_cast<float>(v.neighbors.size());
				float nx = 0.5f * (v.pos.x + sx * inv);
				float ny = 0.5f * (v.pos.y + sy * inv);
				float nz = 0.5f * (v.pos.z + sz * inv);
				next_pos[i].x = std::clamp(nx, v.origin.x - max_shift, v.origin.x + max_shift);
				next_pos[i].y = std::clamp(ny, v.origin.y - max_shift, v.origin.y + max_shift);
				next_pos[i].z = std::clamp(nz, v.origin.z - max_shift, v.origin.z + max_shift);
			}
			for (size_t i = 0; i < verts.size(); ++i) {
				verts[i].pos = next_pos[i];
			}
		}

		// Keep connected blanket components with at least 4 quads (8 triangles).
		std::vector<uint8_t> visited(quads.size(), 0);
		std::vector<uint32_t> kept_quads;
		std::vector<uint32_t> stack;
		std::vector<uint32_t> component;
		for (uint32_t qi = 0; qi < quads.size(); ++qi) {
			if (visited[qi]) {
				continue;
			}
			component.clear();
			stack.push_back(qi);
			visited[qi] = 1;
			while (!stack.empty()) {
				const uint32_t cur = stack.back();
				stack.pop_back();
				component.push_back(cur);
				for (int c = 0; c < 4; ++c) {
					for (uint32_t nq : vert_quads[quads[cur].v[c]]) {
						if (!visited[nq]) {
							visited[nq] = 1;
							stack.push_back(nq);
						}
					}
				}
			}
			if (component.size() >= 4) {
				kept_quads.insert(kept_quads.end(), component.begin(), component.end());
			}
		}

		std::sort(kept_quads.begin(), kept_quads.end(),
		          [&](uint32_t a, uint32_t b) { return quads[a].dist2 < quads[b].dist2; });

		struct u_room_scan_live_mesh mesh = {};
		for (uint32_t qi : kept_quads) {
			if (mesh.triangle_count + 2 > U_ROOM_SCAN_LIVE_MAX_TRIANGLES) {
				break;
			}
			const auto &q = quads[qi];
			const struct xrt_vec3 &p0 = verts[q.v[0]].pos;
			const struct xrt_vec3 &p1 = verts[q.v[1]].pos;
			const struct xrt_vec3 &p2 = verts[q.v[2]].pos;
			const struct xrt_vec3 &p3 = verts[q.v[3]].pos;
			if (q.parity == 0) {
				mesh.triangles[mesh.triangle_count++] = {{p0, p1, p2}};
				mesh.triangles[mesh.triangle_count++] = {{p0, p2, p3}};
			} else {
				mesh.triangles[mesh.triangle_count++] = {{p0, p1, p3}};
				mesh.triangles[mesh.triangle_count++] = {{p1, p2, p3}};
			}
		}
		mesh.has_floor_y = has_floor;
		mesh.floor_y = has_floor ? floor_y : 0.0f;
		mesh.keyframes_fused = keyframes_fused;
		mesh.candidate_ready = has_candidate;
		mesh.candidate_polygon = candidate;

		std::lock_guard<std::mutex> queue_lock(queue_mutex);
		if (worker_generation == generation && enabled.load(std::memory_order_relaxed)) {
			std::lock_guard<std::mutex> lock(mesh_mutex);
			published = mesh;
		}
	}

	void
	worker_loop()
	{
		while (true) {
			struct xrt_frame *lf = nullptr;
			struct xrt_frame *rf = nullptr;
			struct xrt_pose pose = XRT_POSE_IDENTITY;
			bool do_reset = false;
			{
				std::unique_lock<std::mutex> lock(queue_mutex);
				queue_cv.wait(lock, [&]() { return stopping || reset_requested || pending_left != nullptr; });
				if (reset_requested) {
					do_reset = true;
					worker_generation = generation;
					reset_requested = false;
				}
				if (pending_left != nullptr) {
					lf = pending_left;
					rf = pending_right;
					pose = pending_pose;
					pending_left = nullptr;
					pending_right = nullptr;
				} else if (stopping && !do_reset) {
					break;
				}
			}
			if (do_reset) {
				reset_grid();
			}
			if (lf != nullptr) {
				process_keyframe(lf, rf, pose);
				xrt_frame_reference(&lf, nullptr);
				xrt_frame_reference(&rf, nullptr);
			}
		}
	}
};

struct u_room_scan_live *
u_room_scan_live_create(const struct u_passthrough_calibration *cal,
                        uint32_t width,
                        uint32_t height,
                        bool start_enabled)
{
	if (cal == nullptr || width < 64 || height < 64) {
		return nullptr;
	}
	auto *live = new u_room_scan_live();
	live->src_w = static_cast<int>(width);
	live->src_h = static_cast<int>(height);
	live->rect_w = 512;
	live->rect_h = 508;

	cv::Mat K[2], D[2];
	cv::Matx33d R_h_cv[2];
	cv::Vec3d t_h[2];
	const cv::Matx33d xrt_from_cv(1, 0, 0, 0, -1, 0, 0, 0, -1);
	for (int i = 0; i < 2; ++i) {
		const auto &c = cal->cameras[i];
		if (c.fx <= 0.0 || c.fy <= 0.0) {
			delete live;
			return nullptr;
		}
		K[i] = cv::Mat(cv::Matx33d(c.fx, 0, c.cx, 0, c.fy, c.cy, 0, 0, 1));
		D[i] = cv::Mat(cv::Vec4d(c.k[0], c.k[1], c.k[2], c.k[3]));
		R_h_cv[i] = quat_to_mat(c.head_from_camera.orientation) * xrt_from_cv;
		t_h[i] = cv::Vec3d(c.head_from_camera.position.x, c.head_from_camera.position.y,
		                   c.head_from_camera.position.z);
	}

	const cv::Matx33d R = R_h_cv[1].t() * R_h_cv[0];
	const cv::Vec3d T = R_h_cv[1].t() * (t_h[0] - t_h[1]);
	live->baseline = cv::norm(T);
	if (live->baseline < 0.01) {
		delete live;
		return nullptr;
	}

	cv::Mat R0, R1, P0_cv, P1_cv, Q;
	cv::fisheye::stereoRectify(K[0], D[0], K[1], D[1], cv::Size(live->src_w, live->src_h), cv::Mat(R), cv::Mat(T),
	                           R0, R1, P0_cv, P1_cv, Q, cv::CALIB_ZERO_DISPARITY,
	                           cv::Size(live->rect_w, live->rect_h), 0.0, 1.0);
	const double tx_sign = P1_cv.at<double>(0, 3) < 0.0 ? -1.0 : 1.0;
	live->fx = 0.43 * static_cast<double>(live->rect_w);
	live->cx = 0.5 * static_cast<double>(live->rect_w);
	live->cy = 0.5 * static_cast<double>(live->rect_h);
	cv::Mat P0(cv::Matx34d(live->fx, 0, live->cx, 0, 0, live->fx, live->cy, 0, 0, 0, 1, 0));
	cv::Mat P1(cv::Matx34d(live->fx, 0, live->cx, tx_sign * live->fx * live->baseline, 0, live->fx, live->cy, 0, 0,
	                       0, 1, 0));
	cv::fisheye::initUndistortRectifyMap(K[0], D[0], R0, P0, cv::Size(live->rect_w, live->rect_h), CV_32FC1,
	                                     live->map0x, live->map0y);
	cv::fisheye::initUndistortRectifyMap(K[1], D[1], R1, P1, cv::Size(live->rect_w, live->rect_h), CV_32FC1,
	                                     live->map1x, live->map1y);

	cv::Matx33d R0m;
	R0.copyTo(R0m);
	live->R_head_from_rect0 = R_h_cv[0] * R0m.t();
	live->t_head_from_cam0 = t_h[0];
	live->clahe = cv::createCLAHE(3.0, cv::Size(8, 8));
	live->sgbm = cv::StereoSGBM::create(0, 112, 5, 8 * 25, 32 * 25, 1, 10, 60, 2, cv::StereoSGBM::MODE_SGBM_3WAY);

	const size_t total_vox = static_cast<size_t>(kGridX) * kGridY * kGridZ;
	live->occ.assign(total_vox, 0);
	live->free_vox.assign(total_vox, 0);

	if (start_enabled) {
		u_room_scan_live_set_enabled(live, true);
	}
	return live;
}

void
u_room_scan_live_set_enabled(struct u_room_scan_live *live, bool enabled)
{
	if (live == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lock(live->queue_mutex);
	if (live->stopping) {
		return;
	}
	const bool was_enabled = live->enabled.load(std::memory_order_acquire);
	if (enabled == was_enabled) {
		return;
	}
	++live->generation;
	xrt_frame_reference(&live->pending_left, nullptr);
	xrt_frame_reference(&live->pending_right, nullptr);
	{
		std::lock_guard<std::mutex> mesh_lock(live->mesh_mutex);
		live->published = {};
	}
	live->enabled.store(enabled, std::memory_order_release);
	if (enabled) {
		live->has_last = false;
		live->reset_requested = true;
		if (!live->worker.joinable()) {
			live->worker = std::thread(&u_room_scan_live::worker_loop, live);
		}
		live->queue_cv.notify_one();
	}
}

bool
u_room_scan_live_is_enabled(struct u_room_scan_live *live)
{
	return live != nullptr && live->enabled.load(std::memory_order_acquire);
}

void
u_room_scan_live_destroy(struct u_room_scan_live **ptr)
{
	if (ptr == nullptr || *ptr == nullptr) {
		return;
	}
	struct u_room_scan_live *live = *ptr;
	*ptr = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_active_mutex);
		if (g_active_live == live) {
			g_active_live = nullptr;
		}
	}
	{
		std::lock_guard<std::mutex> lock(live->queue_mutex);
		live->enabled.store(false, std::memory_order_release);
		live->stopping = true;
		xrt_frame_reference(&live->pending_left, nullptr);
		xrt_frame_reference(&live->pending_right, nullptr);
	}
	live->queue_cv.notify_one();
	if (live->worker.joinable()) {
		live->worker.join();
	}
	delete live;
}

bool
u_room_scan_live_enqueue(struct u_room_scan_live *live,
                         struct xrt_frame *left,
                         struct xrt_frame *right,
                         const struct xrt_space_relation *head_relation)
{
	if (live == nullptr || !live->enabled.load(std::memory_order_acquire) || left == nullptr || right == nullptr ||
	    head_relation == nullptr) {
		return false;
	}
	if (left->width != static_cast<uint32_t>(live->src_w) || left->height != static_cast<uint32_t>(live->src_h) ||
	    right->width != left->width || right->height != left->height || left->format != right->format ||
	    (left->format != XRT_FORMAT_BC4 && left->format != XRT_FORMAT_L8)) {
		return false;
	}
	if (std::llabs(left->timestamp - right->timestamp) >= kMaxPairSkewNs) {
		return false;
	}
	const enum xrt_space_relation_flags required = static_cast<enum xrt_space_relation_flags>(
	    XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);
	if ((head_relation->relation_flags & required) != required) {
		return false;
	}
	if ((head_relation->relation_flags & XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT) != 0 &&
	    m_vec3_len(head_relation->angular_velocity) > kMaxAngularSpeed) {
		return false;
	}
	std::lock_guard<std::mutex> lock(live->queue_mutex);
	if (live->stopping || !live->enabled.load(std::memory_order_acquire) || live->pending_left != nullptr) {
		return false;
	}
	if (live->has_last) {
		if (left->timestamp - live->last_ns < kMinIntervalNs) {
			return false;
		}
		const float dist = m_vec3_len(m_vec3_sub(head_relation->pose.position, live->last_pose.position));
		const float ang = quat_angle(head_relation->pose.orientation, live->last_pose.orientation);
		if (dist < kMinTransM && ang < kMinRotRad) {
			return false;
		}
	}

	xrt_frame_reference(&live->pending_left, left);
	xrt_frame_reference(&live->pending_right, right);
	live->pending_pose = head_relation->pose;
	live->has_last = true;
	live->last_ns = left->timestamp;
	live->last_pose = head_relation->pose;
	live->queue_cv.notify_one();
	return true;
}

void
u_room_scan_live_snapshot(struct u_room_scan_live *live, struct u_room_scan_live_mesh *out)
{
	if (out == nullptr) {
		return;
	}
	if (live == nullptr) {
		std::memset(out, 0, sizeof(*out));
		return;
	}
	std::lock_guard<std::mutex> lock(live->mesh_mutex);
	*out = live->published;
}

#endif // XRT_HAVE_OPENCV
