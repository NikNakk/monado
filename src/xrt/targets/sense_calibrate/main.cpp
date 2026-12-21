// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native 4-camera PS VR2 Sense self-calibrator installed in <prefix>/bin/.
 *
 * Refines cameras 1..3 relative 6DoF extrinsics and per-camera principal points
 * (holding fisheye distortion k1..k4 fixed to the nominal PS VR2 lens profile)
 * from a privacy-safe multi-camera LED centroid JSONL dump.
 */

#include "util/u_file.h"
#include "cjson/cJSON.h"

#include <Eigen/Dense>
#include <opencv2/calib3d.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct CamIntrinsics
{
	double fx = 0, fy = 0, cx = 0, cy = 0;
	double k[4] = {0, 0, 0, 0};
};

struct Obs
{
	int camera = 0;
	int led_id = 0;
	double u = 0, v = 0;
	Eigen::Vector3d led_pos = Eigen::Vector3d::Zero();
};

struct FrameObs
{
	std::vector<Obs> obs;
};

Eigen::Matrix3d
rodrigues(const Eigen::Vector3d &rvec)
{
	const double theta = rvec.norm();
	if (theta < 1e-12) {
		return Eigen::Matrix3d::Identity();
	}
	return Eigen::AngleAxisd(theta, rvec / theta).toRotationMatrix();
}

Eigen::Vector3d
rvec_from_rot(const Eigen::Matrix3d &R)
{
	Eigen::AngleAxisd aa(R);
	return aa.axis() * aa.angle();
}

Eigen::Vector2d
project_fisheye(const Eigen::Vector3d &p, const CamIntrinsics &ci)
{
	const double r = std::hypot(p.x(), p.y());
	const double theta = std::atan2(r, p.z());
	const double t2 = theta * theta;
	const double td = theta * (1.0 + t2 * (ci.k[0] + t2 * (ci.k[1] + t2 * (ci.k[2] + t2 * ci.k[3]))));
	const double s = r > 1e-9 ? td / r : 1.0;
	return {ci.fx * p.x() * s + ci.cx, ci.fy * p.y() * s + ci.cy};
}

bool
init_frame_pose(const FrameObs &f,
                const std::array<CamIntrinsics, 4> &intr,
                const std::array<Eigen::Matrix3d, 4> &R_rc,
                const std::array<Eigen::Vector3d, 4> &t_rc,
                Eigen::Vector3d &out_rvec,
                Eigen::Vector3d &out_tvec)
{
	std::vector<const Obs *> by_cam[4];
	for (const auto &o : f.obs) {
		if (o.camera >= 0 && o.camera < 4) {
			by_cam[o.camera].push_back(&o);
		}
	}
	int order[4] = {0, 1, 2, 3};
	std::sort(order, order + 4, [&](int a, int b) { return by_cam[a].size() > by_cam[b].size(); });

	for (int c : order) {
		if (by_cam[c].size() < 4) {
			continue;
		}
		const auto &ci = intr[c];
		cv::Mat K(cv::Matx33d(ci.fx, 0, ci.cx, 0, ci.fy, ci.cy, 0, 0, 1));
		cv::Mat D(cv::Vec4d(ci.k[0], ci.k[1], ci.k[2], ci.k[3]));
		std::vector<cv::Point3d> pts3d;
		std::vector<cv::Point2d> pts2d;
		pts3d.reserve(by_cam[c].size());
		pts2d.reserve(by_cam[c].size());
		for (const Obs *o : by_cam[c]) {
			pts3d.emplace_back(o->led_pos.x(), o->led_pos.y(), o->led_pos.z());
			pts2d.emplace_back(o->u, o->v);
		}
		std::vector<cv::Point2d> norm2d;
		cv::fisheye::undistortPoints(pts2d, norm2d, K, D);
		cv::Mat rvec_c, tvec_c;
		bool ok = cv::solvePnPRansac(pts3d, norm2d, cv::Mat::eye(3, 3, CV_64F), cv::noArray(), rvec_c, tvec_c, false,
		                             100, 0.05, 0.99, cv::noArray(), cv::SOLVEPNP_EPNP);
		if (!ok) {
			continue;
		}
		Eigen::Vector3d rv(rvec_c.at<double>(0), rvec_c.at<double>(1), rvec_c.at<double>(2));
		Eigen::Vector3d tv(tvec_c.at<double>(0), tvec_c.at<double>(1), tvec_c.at<double>(2));
		Eigen::Matrix3d R_r_ctrl = R_rc[c] * rodrigues(rv);
		Eigen::Vector3d t_r_ctrl = R_rc[c] * tv + t_rc[c];
		out_rvec = rvec_from_rot(R_r_ctrl);
		out_tvec = t_r_ctrl;
		return true;
	}
	return false;
}

struct CalResult
{
	std::array<CamIntrinsics, 4> intr;
	std::array<Eigen::Matrix3d, 4> R_rc;
	std::array<Eigen::Vector3d, 4> t_rc;
	int usable_frames = 0;
	std::array<int, 4> cam_counts = {0, 0, 0, 0};
	double initial_rms_px = 0.0;
	double final_rms_px = 0.0;
	double final_p95_px = 0.0;
	bool runtime_usable = false;
};

bool
run_bundle_adjustment(const std::array<CamIntrinsics, 4> &nom_intr,
                      const std::array<Eigen::Matrix3d, 4> &nom_R,
                      const std::array<Eigen::Vector3d, 4> &nom_t,
                      const std::vector<FrameObs> &frames,
                      bool refine_pp,
                      CalResult &out)
{
	std::vector<FrameObs> usable;
	std::vector<Eigen::Vector3d> init_r, init_t;
	for (const auto &f : frames) {
		Eigen::Vector3d rv, tv;
		if (init_frame_pose(f, nom_intr, nom_R, nom_t, rv, tv)) {
			usable.push_back(f);
			init_r.push_back(rv);
			init_t.push_back(tv);
		}
	}
	if (usable.size() < 6) {
		return false;
	}

	struct FlatObs
	{
		int frame;
		int cam;
		Eigen::Vector3d p3;
		Eigen::Vector2d uv;
	};
	std::vector<FlatObs> flat;
	out.cam_counts = {0, 0, 0, 0};
	for (size_t fi = 0; fi < usable.size(); ++fi) {
		for (const auto &o : usable[fi].obs) {
			if (o.camera >= 0 && o.camera < 4) {
				flat.push_back({static_cast<int>(fi), o.camera, o.led_pos, {o.u, o.v}});
				out.cam_counts[o.camera]++;
			}
		}
	}

	const int n_frames = static_cast<int>(usable.size());
	const int pp_off = 18;
	const int pose_off = pp_off + (refine_pp ? 8 : 0);
	const int n_params = pose_off + 6 * n_frames;
	const int n_prior = 18 + (refine_pp ? 8 : 0);
	const int n_data = static_cast<int>(flat.size()) * 2;

	std::array<Eigen::Vector3d, 4> nom_rvec;
	for (int c = 0; c < 4; ++c) {
		nom_rvec[c] = rvec_from_rot(nom_R[c]);
	}

	Eigen::VectorXd x(n_params);
	for (int idx = 0; idx < 3; ++idx) {
		x.segment<3>(idx * 6) = nom_rvec[idx + 1];
		x.segment<3>(idx * 6 + 3) = nom_t[idx + 1];
	}
	if (refine_pp) {
		for (int c = 0; c < 4; ++c) {
			x(pp_off + 2 * c) = nom_intr[c].cx;
			x(pp_off + 2 * c + 1) = nom_intr[c].cy;
		}
	}
	for (int fi = 0; fi < n_frames; ++fi) {
		x.segment<3>(pose_off + fi * 6) = init_r[fi];
		x.segment<3>(pose_off + fi * 6 + 3) = init_t[fi];
	}

	auto eval_data = [&](const Eigen::VectorXd &v, Eigen::VectorXd &res) {
		res.resize(n_data);
		std::array<Eigen::Matrix3d, 4> R_rc = nom_R;
		std::array<Eigen::Vector3d, 4> t_rc = nom_t;
		for (int idx = 0; idx < 3; ++idx) {
			R_rc[idx + 1] = rodrigues(v.segment<3>(idx * 6));
			t_rc[idx + 1] = v.segment<3>(idx * 6 + 3);
		}
		std::array<CamIntrinsics, 4> intr = nom_intr;
		if (refine_pp) {
			for (int c = 0; c < 4; ++c) {
				intr[c].cx = v(pp_off + 2 * c);
				intr[c].cy = v(pp_off + 2 * c + 1);
			}
		}
		std::vector<Eigen::Matrix3d> R_rf(n_frames);
		for (int fi = 0; fi < n_frames; ++fi) {
			R_rf[fi] = rodrigues(v.segment<3>(pose_off + fi * 6));
		}
		for (size_t i = 0; i < flat.size(); ++i) {
			const auto &o = flat[i];
			const Eigen::Vector3d p_rig = R_rf[o.frame] * o.p3 + v.segment<3>(pose_off + o.frame * 6 + 3);
			const Eigen::Vector3d p_cam = R_rc[o.cam].transpose() * (p_rig - t_rc[o.cam]);
			const Eigen::Vector2d pred = project_fisheye(p_cam, intr[o.cam]);
			res(2 * i) = pred.x() - o.uv.x();
			res(2 * i + 1) = pred.y() - o.uv.y();
		}
	};

	auto eval_full = [&](const Eigen::VectorXd &v, Eigen::VectorXd &res) {
		Eigen::VectorXd r_data;
		eval_data(v, r_data);
		res.resize(n_data + n_prior);
		res.head(n_data) = r_data;
		int p = n_data;
		for (int idx = 0; idx < 3; ++idx) {
			res.segment<3>(p) = (v.segment<3>(idx * 6) - nom_rvec[idx + 1]) / 0.05;
			p += 3;
			res.segment<3>(p) = (v.segment<3>(idx * 6 + 3) - nom_t[idx + 1]) / 0.005;
			p += 3;
		}
		if (refine_pp) {
			for (int c = 0; c < 4; ++c) {
				res(p++) = (v(pp_off + 2 * c) - nom_intr[c].cx) / 15.0;
				res(p++) = (v(pp_off + 2 * c + 1) - nom_intr[c].cy) / 15.0;
			}
		}
	};

	auto huber_cost = [](const Eigen::VectorXd &r, double delta = 2.0) -> double {
		double sum = 0.0;
		for (Eigen::Index i = 0; i < r.size(); ++i) {
			const double a = std::fabs(r(i));
			sum += (a <= delta) ? (0.5 * a * a) : (delta * (a - 0.5 * delta));
		}
		return sum;
	};

	Eigen::VectorXd r0;
	eval_data(x, r0);
	double sum0 = 0.0;
	for (size_t i = 0; i < flat.size(); ++i) {
		sum0 += r0(2 * i) * r0(2 * i) + r0(2 * i + 1) * r0(2 * i + 1);
	}
	out.initial_rms_px = std::sqrt(sum0 / static_cast<double>(flat.size()));

	// Damped Huber-weighted Levenberg-Marquardt.
	double lambda = 1e-2;
	Eigen::VectorXd r_cur;
	eval_full(x, r_cur);
	double cost_cur = huber_cost(r_cur);

	const double eps = 1e-6;
	Eigen::MatrixXd J(n_data + n_prior, n_params);
	for (int iter = 0; iter < 25; ++iter) {
		J.setZero();
		Eigen::VectorXd r_p;
		for (int j = 0; j < n_params; ++j) {
			Eigen::VectorXd x_p = x;
			x_p(j) += eps;
			eval_full(x_p, r_p);
			J.col(j) = (r_p - r_cur) / eps;
		}
		// IRLS Huber weights.
		Eigen::VectorXd w(r_cur.size());
		for (Eigen::Index i = 0; i < r_cur.size(); ++i) {
			const double a = std::fabs(r_cur(i));
			w(i) = (a <= 2.0) ? 1.0 : (2.0 / a);
		}
		Eigen::MatrixXd JW = J.array().colwise() * w.array();
		Eigen::MatrixXd H = J.transpose() * JW;
		Eigen::VectorXd g = J.transpose() * (w.array() * r_cur.array()).matrix();
		for (int j = 0; j < n_params; ++j) {
			H(j, j) += lambda * std::max(1.0, H(j, j));
		}
		Eigen::VectorXd step = H.ldlt().solve(-g);
		if (!step.allFinite() || step.norm() < 1e-7) {
			break;
		}
		Eigen::VectorXd x_next = x + step;
		Eigen::VectorXd r_next;
		eval_full(x_next, r_next);
		double cost_next = huber_cost(r_next);
		if (cost_next < cost_cur) {
			x = x_next;
			r_cur = r_next;
			cost_cur = cost_next;
			lambda = std::max(1e-6, lambda * 0.3);
		} else {
			lambda = std::min(1e6, lambda * 5.0);
		}
	}

	Eigen::VectorXd rf;
	eval_data(x, rf);
	std::vector<double> norms(flat.size());
	double sumf = 0.0;
	for (size_t i = 0; i < flat.size(); ++i) {
		const double n2 = rf(2 * i) * rf(2 * i) + rf(2 * i + 1) * rf(2 * i + 1);
		norms[i] = std::sqrt(n2);
		sumf += n2;
	}
	std::sort(norms.begin(), norms.end());
	out.usable_frames = n_frames;
	out.final_rms_px = std::sqrt(sumf / static_cast<double>(flat.size()));
	out.final_p95_px = norms[std::min(norms.size() - 1, static_cast<size_t>(norms.size() * 0.95))];
	out.intr = nom_intr;
	out.R_rc = nom_R;
	out.t_rc = nom_t;
	for (int idx = 0; idx < 3; ++idx) {
		out.R_rc[idx + 1] = rodrigues(x.segment<3>(idx * 6));
		out.t_rc[idx + 1] = x.segment<3>(idx * 6 + 3);
	}
	if (refine_pp) {
		for (int c = 0; c < 4; ++c) {
			out.intr[c].cx = x(pp_off + 2 * c);
			out.intr[c].cy = x(pp_off + 2 * c + 1);
		}
	}
	const bool all_cov = out.cam_counts[0] >= 30 && out.cam_counts[1] >= 30 && out.cam_counts[2] >= 30 &&
	                     out.cam_counts[3] >= 30;
	out.runtime_usable = all_cov && out.final_rms_px < 1.5 && out.final_p95_px < 3.0;
	return true;
}

cJSON *
xrt_pose_from_cv_transform(const Eigen::Matrix3d &R, const Eigen::Vector3d &t)
{
	Eigen::Matrix3d conv = Eigen::Vector3d(1.0, -1.0, -1.0).asDiagonal();
	Eigen::Matrix3d R_xrt = conv * R * conv;
	Eigen::Vector3d t_xrt = conv * t;
	Eigen::Quaterniond q(R_xrt);
	q.normalize();
	cJSON *pose = cJSON_CreateObject();
	cJSON *ori = cJSON_CreateObject();
	cJSON_AddNumberToObject(ori, "x", q.x());
	cJSON_AddNumberToObject(ori, "y", q.y());
	cJSON_AddNumberToObject(ori, "z", q.z());
	cJSON_AddNumberToObject(ori, "w", q.w());
	cJSON *pos = cJSON_CreateObject();
	cJSON_AddNumberToObject(pos, "x", t_xrt.x());
	cJSON_AddNumberToObject(pos, "y", t_xrt.y());
	cJSON_AddNumberToObject(pos, "z", t_xrt.z());
	cJSON_AddItemToObject(pose, "orientation", ori);
	cJSON_AddItemToObject(pose, "position", pos);
	return pose;
}

} // namespace

int
main(int argc, char **argv)
{
	std::string nom_path, obs_path, out_path, serial;
	bool refine_pp = true;
	for (int i = 1; i < argc; ++i) {
		std::string arg = argv[i];
		if (arg == "--output" && i + 1 < argc) {
			out_path = argv[++i];
		} else if (arg == "--headset-serial" && i + 1 < argc) {
			serial = argv[++i];
		} else if (arg == "--fix-principal-point") {
			refine_pp = false;
		} else if (nom_path.empty()) {
			nom_path = arg;
		} else if (obs_path.empty()) {
			obs_path = arg;
		}
	}
	if (nom_path.empty() || obs_path.empty()) {
		fprintf(stderr,
		        "Usage: monado-sense-calibrate <nominal_calibration.json> <observations.jsonl> "
		        "[--output <out.json>] [--headset-serial <serial>] [--fix-principal-point]\n");
		return 1;
	}

	char *nom_raw = u_file_read_content_from_path(nom_path.c_str(), NULL);
	if (nom_raw == NULL) {
		fprintf(stderr, "Cannot read nominal calibration: %s\n", nom_path.c_str());
		return 1;
	}
	cJSON *root = cJSON_Parse(nom_raw);
	free(nom_raw);
	if (root == NULL) {
		fprintf(stderr, "Invalid JSON in %s\n", nom_path.c_str());
		return 1;
	}

	std::array<CamIntrinsics, 4> nom_intr;
	std::array<Eigen::Matrix3d, 4> nom_R;
	std::array<Eigen::Vector3d, 4> nom_t;
	cJSON *cams = cJSON_GetObjectItemCaseSensitive(root, "cameras");
	if (!cJSON_IsArray(cams) || cJSON_GetArraySize(cams) != 4) {
		cJSON_Delete(root);
		fprintf(stderr, "Nominal calibration must have 4 cameras\n");
		return 1;
	}
	for (int i = 0; i < 4; ++i) {
		cJSON *c = cJSON_GetArrayItem(cams, i);
		int id = cJSON_GetObjectItemCaseSensitive(c, "camera")->valueint;
		cJSON *cal = cJSON_GetObjectItemCaseSensitive(c, "calibration");
		cJSON *in = cJSON_GetObjectItemCaseSensitive(cal, "intrinsics");
		cJSON *di = cJSON_GetObjectItemCaseSensitive(cal, "distortion");
		nom_intr[id].fx = cJSON_GetObjectItemCaseSensitive(in, "fx")->valuedouble;
		nom_intr[id].fy = cJSON_GetObjectItemCaseSensitive(in, "fy")->valuedouble;
		nom_intr[id].cx = cJSON_GetObjectItemCaseSensitive(in, "cx")->valuedouble;
		nom_intr[id].cy = cJSON_GetObjectItemCaseSensitive(in, "cy")->valuedouble;
		nom_intr[id].k[0] = cJSON_GetObjectItemCaseSensitive(di, "k1")->valuedouble;
		nom_intr[id].k[1] = cJSON_GetObjectItemCaseSensitive(di, "k2")->valuedouble;
		nom_intr[id].k[2] = cJSON_GetObjectItemCaseSensitive(di, "k3")->valuedouble;
		nom_intr[id].k[3] = cJSON_GetObjectItemCaseSensitive(di, "k4")->valuedouble;
		cJSON *T = cJSON_GetObjectItemCaseSensitive(c, "transform_to_rig_T_rig_camera_opencv");
		for (int r = 0; r < 3; ++r) {
			cJSON *row = cJSON_GetArrayItem(T, r);
			for (int col = 0; col < 3; ++col) {
				nom_R[id](r, col) = cJSON_GetArrayItem(row, col)->valuedouble;
			}
			nom_t[id](r) = cJSON_GetArrayItem(row, 3)->valuedouble;
		}
	}

	std::ifstream obs_file(obs_path);
	if (!obs_file) {
		cJSON_Delete(root);
		fprintf(stderr, "Cannot open observations: %s\n", obs_path.c_str());
		return 1;
	}
	std::vector<FrameObs> frames;
	std::string line;
	while (std::getline(obs_file, line)) {
		if (line.empty()) {
			continue;
		}
		cJSON *fj = cJSON_Parse(line.c_str());
		if (fj == NULL) {
			continue;
		}
		cJSON *arr = cJSON_GetObjectItemCaseSensitive(fj, "observations");
		if (cJSON_IsArray(arr)) {
			FrameObs fo;
			int n = cJSON_GetArraySize(arr);
			for (int k = 0; k < n; ++k) {
				cJSON *oj = cJSON_GetArrayItem(arr, k);
				cJSON *lp = cJSON_GetObjectItemCaseSensitive(oj, "led_pos");
				if (!cJSON_IsArray(lp) || cJSON_GetArraySize(lp) != 3) {
					continue;
				}
				Obs o;
				o.camera = cJSON_GetObjectItemCaseSensitive(oj, "camera")->valueint;
				o.led_id = cJSON_GetObjectItemCaseSensitive(oj, "led_id")->valueint;
				o.u = cJSON_GetObjectItemCaseSensitive(oj, "u")->valuedouble;
				o.v = cJSON_GetObjectItemCaseSensitive(oj, "v")->valuedouble;
				o.led_pos = {cJSON_GetArrayItem(lp, 0)->valuedouble, cJSON_GetArrayItem(lp, 1)->valuedouble,
				             cJSON_GetArrayItem(lp, 2)->valuedouble};
				fo.obs.push_back(o);
			}
			if (fo.obs.size() >= 4) {
				frames.push_back(std::move(fo));
			}
		}
		cJSON_Delete(fj);
	}

	CalResult res;
	if (!run_bundle_adjustment(nom_intr, nom_R, nom_t, frames, refine_pp, res)) {
		cJSON_Delete(root);
		printf("{\"usable_frames\":0,\"runtime_usable\":false,\"error\":\"insufficient_frames\"}\n");
		return 2;
	}

	if (!out_path.empty()) {
		if (!serial.empty()) {
			cJSON_ReplaceItemInObjectCaseSensitive(root, "headset_serial",
			                                       cJSON_CreateString(serial.c_str()));
		}
		cJSON_ReplaceItemInObjectCaseSensitive(root, "runtime_usable", cJSON_CreateBool(res.runtime_usable));
		cJSON_ReplaceItemInObjectCaseSensitive(
		    root, "status",
		    cJSON_CreateString(res.runtime_usable ? "self_calibrated_from_nominal_prior"
		                                          : "self_calibration_incomplete"));
		for (int i = 0; i < 4; ++i) {
			cJSON *c = cJSON_GetArrayItem(cams, i);
			int id = cJSON_GetObjectItemCaseSensitive(c, "camera")->valueint;
			cJSON *in = cJSON_GetObjectItemCaseSensitive(
			    cJSON_GetObjectItemCaseSensitive(c, "calibration"), "intrinsics");
			cJSON_ReplaceItemInObjectCaseSensitive(in, "cx", cJSON_CreateNumber(res.intr[id].cx));
			cJSON_ReplaceItemInObjectCaseSensitive(in, "cy", cJSON_CreateNumber(res.intr[id].cy));
			cJSON *T = cJSON_CreateArray();
			for (int r = 0; r < 4; ++r) {
				cJSON *row = cJSON_CreateArray();
				for (int col = 0; col < 4; ++col) {
					double val = (r < 3 && col < 3)   ? res.R_rc[id](r, col)
					             : (r < 3 && col == 3) ? res.t_rc[id](r)
					                                   : (r == col ? 1.0 : 0.0);
					cJSON_AddItemToArray(row, cJSON_CreateNumber(val));
				}
				cJSON_AddItemToArray(T, row);
			}
			cJSON_ReplaceItemInObjectCaseSensitive(c, "transform_to_rig_T_rig_camera_opencv", T);
			cJSON_ReplaceItemInObjectCaseSensitive(
			    c, "pose_in_tracking_origin_xrt", xrt_pose_from_cv_transform(res.R_rc[id], res.t_rc[id]));
		}
		char *printed = cJSON_Print(root);
		if (printed != NULL) {
			(void)u_file_write_private_atomic(out_path.c_str(), printed, strlen(printed));
			free(printed);
		}
	}
	cJSON_Delete(root);

	printf("{\"usable_frames\":%d,\"observations_per_camera\":[%d,%d,%d,%d],"
	       "\"initial_rms_px\":%.4f,\"final_rms_px\":%.4f,\"final_p95_px\":%.4f,\"runtime_usable\":%s}\n",
	       res.usable_frames, res.cam_counts[0], res.cam_counts[1], res.cam_counts[2], res.cam_counts[3],
	       res.initial_rms_px, res.final_rms_px, res.final_p95_px, res.runtime_usable ? "true" : "false");
	return res.runtime_usable ? 0 : 2;
}
