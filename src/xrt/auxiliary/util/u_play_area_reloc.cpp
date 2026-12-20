// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "util/u_play_area_reloc.h"

#include "os/os_time.h"
#include "util/u_file.h"
#include "util/u_logging.h"
#include "xrt/xrt_config_have.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef XRT_HAVE_OPENCV
#include <opencv2/calib3d.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/imgproc.hpp>
#endif

namespace {

constexpr uint8_t kAnchorMagic[8] = {'P', 'A', 'R', 'E', 'V', '1', 0, 0};
constexpr uint32_t kMinInliers = 10;
constexpr float kMaxRmseM = 0.07f;
constexpr float kMinPairBaselineM = 0.15f;
#ifdef XRT_HAVE_OPENCV
constexpr int64_t kRelocTimeoutNs = 6LL * 1000 * 1000 * 1000;
constexpr int64_t kMinFrameIntervalNs = 180LL * 1000 * 1000; // ~5.5 Hz
#endif

inline struct xrt_vec3
apply_4dof(const struct xrt_vec3 &p, float cy, float sy, float tx, float ty, float tz)
{
	return {cy * p.x + sy * p.z + tx, p.y + ty, -sy * p.x + cy * p.z + tz};
}

} // namespace

extern "C" bool
u_play_area_reloc_solve_4dof(const struct xrt_vec3 *saved_pts,
                             const struct xrt_vec3 *curr_pts,
                             size_t count,
                             float inlier_thresh_m,
                             struct u_play_area_reloc_transform *out)
{
	if (saved_pts == nullptr || curr_pts == nullptr || out == nullptr || count < kMinInliers ||
	    inlier_thresh_m <= 0.0f) {
		return false;
	}
	const float thresh_sq = inlier_thresh_m * inlier_thresh_m;
	const size_t max_pairs = std::min<size_t>(count, 80);

	uint32_t best_inliers = 0;
	float best_yaw = 0.0f, best_tx = 0.0f, best_ty = 0.0f, best_tz = 0.0f;
	float best_err_sum = 1e30f;

	for (size_t i = 0; i < max_pairs; ++i) {
		for (size_t j = i + 1; j < max_pairs; ++j) {
			const float sdx = saved_pts[j].x - saved_pts[i].x;
			const float sdz = saved_pts[j].z - saved_pts[i].z;
			const float s_len = std::hypot(sdx, sdz);
			if (s_len < kMinPairBaselineM) {
				continue;
			}
			const float cdx = curr_pts[j].x - curr_pts[i].x;
			const float cdz = curr_pts[j].z - curr_pts[i].z;
			const float c_len = std::hypot(cdx, cdz);
			if (std::fabs(c_len - s_len) > 2.0f * inlier_thresh_m) {
				continue;
			}
			// R_y(yaw) maps (x, z) -> (cos*x + sin*z, -sin*x + cos*z).
			const float dot = sdx * cdx + sdz * cdz;
			const float cross = sdz * cdx - sdx * cdz;
			const float yaw = std::atan2(cross, dot);
			const float cy = std::cos(yaw);
			const float sy = std::sin(yaw);

			const float rx = cy * saved_pts[i].x + sy * saved_pts[i].z;
			const float rz = -sy * saved_pts[i].x + cy * saved_pts[i].z;
			const float tx = curr_pts[i].x - rx;
			const float ty = 0.5f * ((curr_pts[i].y - saved_pts[i].y) + (curr_pts[j].y - saved_pts[j].y));
			const float tz = curr_pts[i].z - rz;

			uint32_t inliers = 0;
			float err_sum = 0.0f;
			for (size_t k = 0; k < count; ++k) {
				const struct xrt_vec3 q = apply_4dof(saved_pts[k], cy, sy, tx, ty, tz);
				const float ex = q.x - curr_pts[k].x;
				const float ey = q.y - curr_pts[k].y;
				const float ez = q.z - curr_pts[k].z;
				const float d2 = ex * ex + ey * ey + ez * ez;
				if (d2 <= thresh_sq) {
					++inliers;
					err_sum += d2;
				}
			}
			if (inliers > best_inliers || (inliers == best_inliers && err_sum < best_err_sum)) {
				best_inliers = inliers;
				best_err_sum = err_sum;
				best_yaw = yaw;
				best_tx = tx;
				best_ty = ty;
				best_tz = tz;
			}
		}
	}

	if (best_inliers < kMinInliers) {
		return false;
	}

	// Closed-form 4-DoF Procrustes refinement on the inlier set.
	const float cy0 = std::cos(best_yaw);
	const float sy0 = std::sin(best_yaw);
	std::vector<size_t> idx;
	idx.reserve(best_inliers);
	double sx_mean = 0, sy_mean = 0, sz_mean = 0;
	double cx_mean = 0, cy_mean = 0, cz_mean = 0;
	for (size_t k = 0; k < count; ++k) {
		const struct xrt_vec3 q = apply_4dof(saved_pts[k], cy0, sy0, best_tx, best_ty, best_tz);
		const float ex = q.x - curr_pts[k].x;
		const float ey = q.y - curr_pts[k].y;
		const float ez = q.z - curr_pts[k].z;
		if (ex * ex + ey * ey + ez * ez <= thresh_sq) {
			idx.push_back(k);
			sx_mean += saved_pts[k].x;
			sy_mean += saved_pts[k].y;
			sz_mean += saved_pts[k].z;
			cx_mean += curr_pts[k].x;
			cy_mean += curr_pts[k].y;
			cz_mean += curr_pts[k].z;
		}
	}
	if (idx.size() < kMinInliers) {
		return false;
	}
	const double inv_n = 1.0 / static_cast<double>(idx.size());
	sx_mean *= inv_n;
	sy_mean *= inv_n;
	sz_mean *= inv_n;
	cx_mean *= inv_n;
	cy_mean *= inv_n;
	cz_mean *= inv_n;

	double num = 0.0, den = 0.0;
	for (size_t k : idx) {
		const double sx = saved_pts[k].x - sx_mean;
		const double sz = saved_pts[k].z - sz_mean;
		const double cx = curr_pts[k].x - cx_mean;
		const double cz = curr_pts[k].z - cz_mean;
		num += sz * cx - sx * cz;
		den += sx * cx + sz * cz;
	}
	const float yaw = static_cast<float>(std::atan2(num, den));
	const float cy = std::cos(yaw);
	const float sy = std::sin(yaw);
	const float tx = static_cast<float>(cx_mean - (cy * sx_mean + sy * sz_mean));
	const float ty = static_cast<float>(cy_mean - sy_mean);
	const float tz = static_cast<float>(cz_mean - (-sy * sx_mean + cy * sz_mean));

	double err2 = 0.0;
	for (size_t k : idx) {
		const struct xrt_vec3 q = apply_4dof(saved_pts[k], cy, sy, tx, ty, tz);
		const double ex = q.x - curr_pts[k].x;
		const double ey = q.y - curr_pts[k].y;
		const double ez = q.z - curr_pts[k].z;
		err2 += ex * ex + ey * ey + ez * ez;
	}
	const float rmse = static_cast<float>(std::sqrt(err2 * inv_n));
	if (!std::isfinite(rmse) || rmse > kMaxRmseM) {
		return false;
	}
	out->tx = tx;
	out->ty = ty;
	out->tz = tz;
	out->yaw = yaw;
	out->inliers = static_cast<uint32_t>(idx.size());
	out->rmse_m = rmse;
	return true;
}

extern "C" void
u_play_area_reloc_transform_polygon(const struct u_play_area_polygon *in,
                                    const struct u_play_area_reloc_transform *t,
                                    struct u_play_area_polygon *out)
{
	if (in == nullptr || t == nullptr || out == nullptr) {
		return;
	}
	struct u_play_area_polygon result = *in;
	const float cy = std::cos(t->yaw);
	const float sy = std::sin(t->yaw);
	result.floor_y = in->floor_y + t->ty;
	for (uint32_t i = 0; i < in->count && i < U_PLAY_AREA_MAX_POINTS; ++i) {
		const float x = in->points[i].x;
		const float z = in->points[i].y;
		result.points[i].x = cy * x + sy * z + t->tx;
		result.points[i].y = -sy * x + cy * z + t->tz;
	}
	*out = result;
}

extern "C" bool
u_play_area_reloc_default_anchor_path(char out_path[4096])
{
	if (out_path == nullptr) {
		return false;
	}
	const char *override = std::getenv("XRT_MACOS_PLAY_AREA_FILE");
	int size = override != nullptr ? std::snprintf(out_path, 4096, "%s.anchors.bin", override)
	                               : u_file_get_path_in_config_dir("play-area-anchors-v1.bin", out_path, 4096);
	return size > 0 && size < 4096;
}

extern "C" bool
u_play_area_reloc_save_anchors(const char *path,
                               const struct u_play_area_reloc_anchor *anchors,
                               size_t count)
{
	if (path == nullptr || anchors == nullptr || count == 0 || count > U_PLAY_AREA_RELOC_MAX_ANCHORS) {
		return false;
	}
	const uint32_t n = static_cast<uint32_t>(count);
	const size_t total = sizeof(kAnchorMagic) + sizeof(n) + count * sizeof(struct u_play_area_reloc_anchor);
	std::vector<uint8_t> buf(total);
	std::memcpy(buf.data(), kAnchorMagic, sizeof(kAnchorMagic));
	std::memcpy(buf.data() + sizeof(kAnchorMagic), &n, sizeof(n));
	std::memcpy(buf.data() + sizeof(kAnchorMagic) + sizeof(n), anchors,
	            count * sizeof(struct u_play_area_reloc_anchor));
	return u_file_write_private_atomic(path, buf.data(), buf.size()) == 0;
}

extern "C" bool
u_play_area_reloc_load_anchors(const char *path,
                               struct u_play_area_reloc_anchor *out,
                               size_t capacity,
                               size_t *out_count)
{
	if (path == nullptr || out == nullptr || out_count == nullptr || capacity == 0) {
		return false;
	}
	*out_count = 0;
	FILE *file = std::fopen(path, "rb");
	if (file == nullptr) {
		return false;
	}
	uint8_t magic[sizeof(kAnchorMagic)] = {};
	uint32_t n = 0;
	bool ok = std::fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
	          std::memcmp(magic, kAnchorMagic, sizeof(kAnchorMagic)) == 0 &&
	          std::fread(&n, sizeof(n), 1, file) == 1 && n > 0 && n <= capacity &&
	          n <= U_PLAY_AREA_RELOC_MAX_ANCHORS;
	if (ok) {
		ok = std::fread(out, sizeof(struct u_play_area_reloc_anchor), n, file) == n;
	}
	std::fclose(file);
	if (!ok) {
		return false;
	}
	*out_count = n;
	return true;
}

#ifndef XRT_HAVE_OPENCV

struct u_play_area_reloc *
u_play_area_reloc_create(const struct u_passthrough_calibration *cal, uint32_t width, uint32_t height)
{
	(void)cal;
	(void)width;
	(void)height;
	return nullptr;
}

void
u_play_area_reloc_destroy(struct u_play_area_reloc **ptr)
{
	if (ptr != nullptr) {
		*ptr = nullptr;
	}
}

bool
u_play_area_reloc_needs_camera(struct u_play_area_reloc *reloc, bool client_active)
{
	(void)reloc;
	(void)client_active;
	return false;
}

bool
u_play_area_reloc_enqueue(struct u_play_area_reloc *reloc,
                          struct xrt_frame *left,
                          struct xrt_frame *right,
                          const struct xrt_space_relation *head_relation,
                          bool editing)
{
	(void)reloc;
	(void)left;
	(void)right;
	(void)head_relation;
	(void)editing;
	return false;
}

void
u_play_area_reloc_notify_confirmed_active(void)
{}

#else // XRT_HAVE_OPENCV

namespace {

std::mutex g_reloc_mutex;
struct u_play_area_reloc *g_active_reloc = nullptr;

inline cv::Matx33d
quat_to_mat(const struct xrt_quat &q)
{
	const double x = q.x, y = q.y, z = q.z, w = q.w;
	return cv::Matx33d(1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w), 2 * (x * y + z * w),
	                   1 - 2 * (x * x + z * z), 2 * (y * z - x * w), 2 * (x * z - y * w), 2 * (y * z + x * w),
	                   1 - 2 * (x * x + y * y));
}

void
decode_bc4_to_mat(const uint8_t *src, size_t size, int w, int h, cv::Mat &dst)
{
	dst.create(h, w, CV_8UC1);
	const int bx_count = w / 4;
	const int by_count = h / 4;
	if (size < static_cast<size_t>(bx_count) * by_count * 8u) {
		dst.setTo(0);
		return;
	}
	for (int by = 0; by < by_count; ++by) {
		for (int bx = 0; bx < bx_count; ++bx) {
			const uint8_t *blk = src + (static_cast<size_t>(by) * bx_count + bx) * 8u;
			const uint8_t a0 = blk[0], a1 = blk[1];
			uint8_t pal[8];
			pal[0] = a0;
			pal[1] = a1;
			if (a0 > a1) {
				for (int i = 1; i <= 6; ++i) {
					pal[1 + i] = static_cast<uint8_t>(((7 - i) * a0 + i * a1 + 3) / 7);
				}
			} else {
				for (int i = 1; i <= 4; ++i) {
					pal[1 + i] = static_cast<uint8_t>(((5 - i) * a0 + i * a1 + 2) / 5);
				}
				pal[6] = 0;
				pal[7] = 255;
			}
			uint64_t bits = 0;
			for (int i = 0; i < 6; ++i) {
				bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
			}
			for (int dy = 0; dy < 4; ++dy) {
				uint8_t *row = dst.ptr<uint8_t>(by * 4 + dy) + bx * 4;
				for (int dx = 0; dx < 4; ++dx) {
					row[dx] = pal[bits & 7u];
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

inline int64_t
voxel_key(float x, float y, float z)
{
	const int64_t vx = static_cast<int64_t>(std::floor(x * 20.0f)); // 5 cm voxels
	const int64_t vy = static_cast<int64_t>(std::floor(y * 20.0f));
	const int64_t vz = static_cast<int64_t>(std::floor(z * 20.0f));
	return ((vx & 0x1FFFFF) << 42) | ((vy & 0x1FFFFF) << 21) | (vz & 0x1FFFFF);
}

} // namespace

struct u_play_area_reloc
{
	int src_w = 0;
	int src_h = 0;
	int rect_w = 512;
	int rect_h = 508;
	double fx = 0.0, cx = 0.0, cy = 0.0, baseline = 0.0, tx_sign = -1.0;
	cv::Mat map0x, map0y, map1x, map1y;
	cv::Matx33d R_head_from_rect0;
	cv::Vec3d t_head_from_cam0;
	cv::Ptr<cv::ORB> orb;
	cv::Ptr<cv::BFMatcher> matcher;

	std::mutex mutex;
	std::condition_variable cv_work;
	std::thread worker;
	bool stopping = false;

	struct xrt_frame *pending_left = nullptr;
	struct xrt_frame *pending_right = nullptr;
	struct xrt_space_relation pending_head = {};
	bool pending_editing = false;
	int64_t last_enqueued_ns = 0;

	// Saved anchors loaded from disk for relocalization.
	std::vector<struct u_play_area_reloc_anchor> saved_anchors;
	cv::Mat saved_desc;
	std::vector<struct xrt_vec3> accum_saved;
	std::vector<struct xrt_vec3> accum_curr;
	std::atomic<bool> reloc_pending{false};
	std::atomic<bool> reloc_done{false};
	std::atomic<int64_t> reloc_started_ns{0};

	// Anchors captured while editing a play area.
	std::vector<struct u_play_area_reloc_anchor> captured_anchors;
	std::unordered_set<int64_t> captured_voxels;

	void
	extract_stereo_anchors(const cv::Mat &raw0,
	                       const cv::Mat &raw1,
	                       const struct xrt_space_relation &head,
	                       std::vector<struct u_play_area_reloc_anchor> &out)
	{
		cv::Mat r0, r1;
		cv::remap(raw0, r0, map0x, map0y, cv::INTER_LINEAR);
		cv::remap(raw1, r1, map1x, map1y, cv::INTER_LINEAR);

		std::vector<cv::KeyPoint> kp0, kp1;
		cv::Mat d0, d1;
		orb->detectAndCompute(r0, cv::noArray(), kp0, d0);
		orb->detectAndCompute(r1, cv::noArray(), kp1, d1);
		if (kp0.size() < 16 || kp1.size() < 16 || d0.empty() || d1.empty()) {
			return;
		}

		std::vector<std::vector<cv::DMatch>> knn;
		matcher->knnMatch(d0, d1, knn, 2);

		const cv::Matx33d R_w_h = quat_to_mat(head.pose.orientation);
		const cv::Vec3d t_w_h(head.pose.position.x, head.pose.position.y, head.pose.position.z);

		for (const auto &pair : knn) {
			if (pair.size() < 2) {
				continue;
			}
			const cv::DMatch &m = pair[0];
			if (m.distance > 42.0f || m.distance > 0.78f * pair[1].distance) {
				continue;
			}
			const cv::Point2f &p0 = kp0[m.queryIdx].pt;
			const cv::Point2f &p1 = kp1[m.trainIdx].pt;
			if (std::fabs(p0.y - p1.y) > 2.0f) {
				continue;
			}
			const double disp = (tx_sign < 0.0) ? (p0.x - p1.x) : (p1.x - p0.x);
			if (disp < 2.0 || disp > 128.0) {
				continue;
			}
			const double z = (fx * baseline) / disp;
			if (z < 0.35 || z > 6.0) {
				continue;
			}
			const double x = (p0.x - cx) * z / fx;
			const double y = (p0.y - cy) * z / fx;
			const cv::Vec3d p_head = R_head_from_rect0 * cv::Vec3d(x, y, z) + t_head_from_cam0;
			const cv::Vec3d p_world = R_w_h * p_head + t_w_h;

			struct u_play_area_reloc_anchor a = {};
			a.x = static_cast<float>(p_world[0]);
			a.y = static_cast<float>(p_world[1]);
			a.z = static_cast<float>(p_world[2]);
			std::memcpy(a.desc, d0.ptr<uint8_t>(m.queryIdx), 32);
			out.push_back(a);
		}
	}

	void
	worker_loop()
	{
		for (;;) {
			struct xrt_frame *f0 = nullptr;
			struct xrt_frame *f1 = nullptr;
			struct xrt_space_relation head = {};
			bool editing = false;
			{
				std::unique_lock<std::mutex> lock(mutex);
				cv_work.wait(lock, [&] { return stopping || pending_left != nullptr; });
				if (stopping) {
					break;
				}
				f0 = pending_left;
				f1 = pending_right;
				head = pending_head;
				editing = pending_editing;
				pending_left = nullptr;
				pending_right = nullptr;
			}

			cv::Mat g0, g1;
			frame_to_gray(f0, g0);
			frame_to_gray(f1, g1);
			xrt_frame_reference(&f0, nullptr);
			xrt_frame_reference(&f1, nullptr);

			std::vector<struct u_play_area_reloc_anchor> obs;
			extract_stereo_anchors(g0, g1, head, obs);
			if (obs.empty()) {
				continue;
			}

			if (editing) {
				std::lock_guard<std::mutex> lock(mutex);
				for (const auto &a : obs) {
					if (captured_anchors.size() >= U_PLAY_AREA_RELOC_MAX_ANCHORS) {
						break;
					}
					const int64_t vk = voxel_key(a.x, a.y, a.z);
					if (captured_voxels.insert(vk).second) {
						captured_anchors.push_back(a);
					}
				}
			} else if (reloc_pending.load(std::memory_order_acquire) && !saved_desc.empty()) {
				cv::Mat obs_desc(static_cast<int>(obs.size()), 32, CV_8UC1);
				for (size_t i = 0; i < obs.size(); ++i) {
					std::memcpy(obs_desc.ptr<uint8_t>(static_cast<int>(i)), obs[i].desc, 32);
				}
				std::vector<std::vector<cv::DMatch>> knn;
				matcher->knnMatch(obs_desc, saved_desc, knn, 2);
				for (const auto &pair : knn) {
					if (pair.size() < 2) {
						continue;
					}
					const cv::DMatch &m = pair[0];
					if (m.distance > 44.0f || m.distance > 0.78f * pair[1].distance) {
						continue;
					}
					const auto &s = saved_anchors[m.trainIdx];
					const auto &c = obs[m.queryIdx];
					accum_saved.push_back({s.x, s.y, s.z});
					accum_curr.push_back({c.x, c.y, c.z});
				}
				if (accum_saved.size() > 240) {
					accum_saved.erase(accum_saved.begin(), accum_saved.begin() + (accum_saved.size() - 240));
					accum_curr.erase(accum_curr.begin(), accum_curr.begin() + (accum_curr.size() - 240));
				}
				struct u_play_area_reloc_transform xf = {};
				if (accum_saved.size() >= kMinInliers &&
				    u_play_area_reloc_solve_4dof(accum_saved.data(), accum_curr.data(),
				                                 accum_saved.size(), 0.08f, &xf)) {
					if (u_play_area_apply_relocalization(xf.tx, xf.ty, xf.tz, xf.yaw)) {
						U_LOG_I(
						    "Play area relocalized automatically: t=(%.3f, %.3f, %.3f) m "
						    "yaw=%.1f deg (%u inliers, rmse=%.3f m)",
						    xf.tx, xf.ty, xf.tz, xf.yaw * (180.0f / 3.14159265f), xf.inliers,
						    xf.rmse_m);
					}
					reloc_pending.store(false, std::memory_order_release);
					reloc_done.store(true, std::memory_order_release);
					accum_saved.clear();
					accum_curr.clear();
				}
			}
		}
	}
};

extern "C" struct u_play_area_reloc *
u_play_area_reloc_create(const struct u_passthrough_calibration *cal, uint32_t width, uint32_t height)
{
	if (cal == nullptr || width < 64 || height < 64) {
		return nullptr;
	}
	auto *reloc = new u_play_area_reloc();
	reloc->src_w = static_cast<int>(width);
	reloc->src_h = static_cast<int>(height);

	cv::Mat K[2], D[2];
	cv::Matx33d R_h_cv[2];
	cv::Vec3d t_h[2];
	const cv::Matx33d xrt_from_cv(1, 0, 0, 0, -1, 0, 0, 0, -1);
	for (int i = 0; i < 2; ++i) {
		const auto &c = cal->cameras[i];
		if (c.fx <= 0.0 || c.fy <= 0.0) {
			delete reloc;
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
	reloc->baseline = cv::norm(T);
	if (reloc->baseline < 0.01) {
		delete reloc;
		return nullptr;
	}

	cv::Mat R0, R1, P0_cv, P1_cv, Q;
	cv::fisheye::stereoRectify(K[0], D[0], K[1], D[1], cv::Size(reloc->src_w, reloc->src_h), cv::Mat(R), cv::Mat(T),
	                           R0, R1, P0_cv, P1_cv, Q, cv::CALIB_ZERO_DISPARITY,
	                           cv::Size(reloc->rect_w, reloc->rect_h), 0.0, 1.0);
	reloc->tx_sign = P1_cv.at<double>(0, 3) < 0.0 ? -1.0 : 1.0;
	reloc->fx = 0.43 * static_cast<double>(reloc->rect_w);
	reloc->cx = 0.5 * static_cast<double>(reloc->rect_w);
	reloc->cy = 0.5 * static_cast<double>(reloc->rect_h);
	cv::Mat P0(cv::Matx34d(reloc->fx, 0, reloc->cx, 0, 0, reloc->fx, reloc->cy, 0, 0, 0, 1, 0));
	cv::Mat P1(cv::Matx34d(reloc->fx, 0, reloc->cx, reloc->tx_sign * reloc->fx * reloc->baseline, 0, reloc->fx,
	                       reloc->cy, 0, 0, 0, 1, 0));
	cv::fisheye::initUndistortRectifyMap(K[0], D[0], R0, P0, cv::Size(reloc->rect_w, reloc->rect_h), CV_32FC1,
	                                     reloc->map0x, reloc->map0y);
	cv::fisheye::initUndistortRectifyMap(K[1], D[1], R1, P1, cv::Size(reloc->rect_w, reloc->rect_h), CV_32FC1,
	                                     reloc->map1x, reloc->map1y);
	cv::Matx33d R0m;
	R0.copyTo(R0m);
	reloc->R_head_from_rect0 = R_h_cv[0] * R0m.t();
	reloc->t_head_from_cam0 = t_h[0];
	reloc->orb = cv::ORB::create(400);
	reloc->matcher = cv::BFMatcher::create(cv::NORM_HAMMING, false);

	char anchor_path[4096];
	if (u_play_area_reloc_default_anchor_path(anchor_path)) {
		std::vector<struct u_play_area_reloc_anchor> loaded(U_PLAY_AREA_RELOC_MAX_ANCHORS);
		size_t count = 0;
		if (u_play_area_reloc_load_anchors(anchor_path, loaded.data(), loaded.size(), &count) &&
		    count >= kMinInliers) {
			loaded.resize(count);
			reloc->saved_anchors = std::move(loaded);
			reloc->saved_desc.create(static_cast<int>(count), 32, CV_8UC1);
			for (size_t i = 0; i < count; ++i) {
				std::memcpy(reloc->saved_desc.ptr<uint8_t>(static_cast<int>(i)),
				            reloc->saved_anchors[i].desc, 32);
			}
			reloc->reloc_pending.store(true, std::memory_order_release);
			U_LOG_I("Loaded %zu saved play-area visual anchors for automatic 4-DoF relocalization.", count);
		}
	}

	reloc->worker = std::thread([reloc] { reloc->worker_loop(); });
	{
		std::lock_guard<std::mutex> lock(g_reloc_mutex);
		g_active_reloc = reloc;
	}
	u_play_area_set_confirm_callback(u_play_area_reloc_notify_confirmed_active);
	return reloc;
}

extern "C" void
u_play_area_reloc_destroy(struct u_play_area_reloc **ptr)
{
	if (ptr == nullptr || *ptr == nullptr) {
		return;
	}
	struct u_play_area_reloc *reloc = *ptr;
	*ptr = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_reloc_mutex);
		if (g_active_reloc == reloc) {
			g_active_reloc = nullptr;
			u_play_area_set_confirm_callback(nullptr);
		}
	}
	{
		std::lock_guard<std::mutex> lock(reloc->mutex);
		reloc->stopping = true;
		xrt_frame_reference(&reloc->pending_left, nullptr);
		xrt_frame_reference(&reloc->pending_right, nullptr);
	}
	reloc->cv_work.notify_all();
	if (reloc->worker.joinable()) {
		reloc->worker.join();
	}
	delete reloc;
}

extern "C" bool
u_play_area_reloc_needs_camera(struct u_play_area_reloc *reloc, bool client_active)
{
	if (reloc == nullptr || !client_active || !reloc->reloc_pending.load(std::memory_order_acquire)) {
		return false;
	}
	const int64_t now = os_monotonic_get_ns();
	int64_t started = reloc->reloc_started_ns.load(std::memory_order_acquire);
	if (started == 0) {
		reloc->reloc_started_ns.compare_exchange_strong(started, now, std::memory_order_acq_rel);
		started = reloc->reloc_started_ns.load(std::memory_order_acquire);
	}
	if (now - started > kRelocTimeoutNs) {
		if (reloc->reloc_pending.exchange(false, std::memory_order_acq_rel)) {
			U_LOG_I("Play-area automatic relocalization timed out after 6 s; pausing cameras.");
		}
		return false;
	}
	return true;
}

extern "C" bool
u_play_area_reloc_enqueue(struct u_play_area_reloc *reloc,
                          struct xrt_frame *left,
                          struct xrt_frame *right,
                          const struct xrt_space_relation *head_relation,
                          bool editing)
{
	if (reloc == nullptr || left == nullptr || right == nullptr || head_relation == nullptr) {
		return false;
	}
	if (!editing && !reloc->reloc_pending.load(std::memory_order_acquire)) {
		return false;
	}
	if ((head_relation->relation_flags &
	     (XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT)) !=
	    (XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_VALID_BIT)) {
		return false;
	}
	const int64_t now = os_monotonic_get_ns();
	std::unique_lock<std::mutex> lock(reloc->mutex, std::try_to_lock);
	if (!lock.owns_lock() || reloc->stopping) {
		return false;
	}
	if (now - reloc->last_enqueued_ns < kMinFrameIntervalNs) {
		return false;
	}
	reloc->last_enqueued_ns = now;
	xrt_frame_reference(&reloc->pending_left, left);
	xrt_frame_reference(&reloc->pending_right, right);
	reloc->pending_head = *head_relation;
	reloc->pending_editing = editing;
	lock.unlock();
	reloc->cv_work.notify_one();
	return true;
}

extern "C" void
u_play_area_reloc_notify_confirmed_active(void)
{
	std::lock_guard<std::mutex> glock(g_reloc_mutex);
	if (g_active_reloc == nullptr) {
		return;
	}
	std::vector<struct u_play_area_reloc_anchor> snapshot;
	{
		std::lock_guard<std::mutex> lock(g_active_reloc->mutex);
		snapshot = g_active_reloc->captured_anchors;
		g_active_reloc->captured_anchors.clear();
		g_active_reloc->captured_voxels.clear();
		g_active_reloc->reloc_pending.store(false, std::memory_order_release);
		g_active_reloc->reloc_done.store(true, std::memory_order_release);
	}
	if (snapshot.size() < kMinInliers) {
		return;
	}
	char path[4096];
	if (u_play_area_reloc_default_anchor_path(path) &&
	    u_play_area_reloc_save_anchors(path, snapshot.data(), snapshot.size())) {
		U_LOG_I("Saved %zu privacy-safe play-area visual anchors to '%s'.", snapshot.size(), path);
	}
}

#endif // XRT_HAVE_OPENCV
