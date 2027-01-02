// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0

#include "catch_amalgamated.hpp"
#include "joint_pose_solver.hpp"
#include "stereo_bootstrap.hpp"
#include "oriented_bootstrap.hpp"
#include "t_constellation_tracker_internal.hpp"

// M_PI on MSVC.
#include "math/m_mathinclude.h"

#include <Eigen/Geometry>

#include <cmath>
#include <random>
#include <vector>

#include "joint_pose_solver_fixtures.hpp"

namespace {

/*
 * libstdc++ and libc++ implement the standard distributions differently, so
 * the same seed produced different scenes on Linux and macOS. These draw from
 * std::mt19937 directly (which is portable) so every platform tests the same
 * scenes.
 */
class PortableUniform
{
public:
	PortableUniform(double lo, double hi) : lo_(lo), hi_(hi) {}
	double
	operator()(std::mt19937 &rng) const
	{
		return lo_ + (hi_ - lo_) * ((double)rng() / 4294967296.0);
	}

private:
	double lo_, hi_;
};

class PortableNormal
{
public:
	PortableNormal(double mean, double stddev) : mean_(mean), stddev_(stddev) {}
	double
	operator()(std::mt19937 &rng) const
	{
		// Box-Muller; u1 is in (0, 1] so the logarithm is finite.
		double u1 = ((double)rng() + 1.0) / 4294967296.0;
		double u2 = (double)rng() / 4294967296.0;
		return mean_ + stddev_ * std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * M_PI * u2);
	}

private:
	double mean_, stddev_;
};

} // namespace

using namespace xrt::tracking::constellation;

namespace {

xrt_pose
make_pose(const Eigen::Quaterniond &q, const Eigen::Vector3d &t)
{
	xrt_pose p;
	p.orientation = xrt_quat{(float)q.x(), (float)q.y(), (float)q.z(), (float)q.w()};
	p.position = xrt_vec3{(float)t.x(), (float)t.y(), (float)t.z()};
	return p;
}

Eigen::Quaterniond
quat_of(const xrt_pose &p)
{
	return Eigen::Quaterniond(p.orientation.w, p.orientation.x, p.orientation.y, p.orientation.z);
}

Eigen::Vector3d
pos_of(const xrt_pose &p)
{
	return Eigen::Vector3d(p.position.x, p.position.y, p.position.z);
}

/*!
 * A 17-LED ring roughly the size of a Sense ring (radius 45 mm), LEDs facing outwards and forwards (-z device).
 * Spacing and heights are irregular, like the real ring: an evenly spaced ring is ambiguous under rotation by one
 * LED, and a solve can then settle one LED round with a plausible error.
 */
struct Ring
{
	std::vector<t_constellation_tracker_led> leds;
	t_constellation_tracker_led_model model{};

	//! @p mirror builds the other hand's ring: positions and normals reflected in x.
	explicit Ring(bool mirror = false)
	{
		for (int i = 0; i < 17; i++) {
			static const double jitter[17] = {0.0,   0.21, -0.13, 0.34, -0.27, 0.08, 0.41, -0.19, 0.15,
			                                  -0.36, 0.29, -0.05, 0.23, -0.31, 0.11, 0.38, -0.22};
			static const double height_mm[17] = {-6, 4, 9, -2, -8, 7,  1, -5, 10,
			                                     -9, 3, 6, -4, 8,  -7, 2, -1};
			double a = 2.0 * M_PI * (i + jitter[i]) / 17.0;
			double z = height_mm[i] / 1000.0;
			Eigen::Vector3d n = Eigen::Vector3d(std::cos(a), std::sin(a), -0.8).normalized();
			t_constellation_tracker_led led{};
			double sx = mirror ? -1.0 : 1.0;
			led.position =
			    xrt_vec3{(float)(sx * 0.045 * std::cos(a)), (float)(0.045 * std::sin(a)), (float)z};
			led.normal = xrt_vec3{(float)(sx * n.x()), (float)n.y(), (float)n.z()};
			led.radius_m = 0.002f;
			led.visibility_angle = (float)(80.0 * M_PI / 180.0);
			led.id = (t_constellation_led_id_it)i;
			leds.push_back(led);
		}
		model.leds = leds.data();
		model.led_count = leds.size();
	}
};

//! Four fisheye cameras on a headset-like rig: two lower (81 mm apart) and two upper, all looking forward (+z).
struct Rig
{
	t_camera_model_params model{};
	std::vector<xrt_pose> cam_poses;

	Rig()
	{
		model.fx = model.fy = 188.0f;
		model.cx = model.cy = 254.0f;
		model.fisheye = t_camera_calibration_kb4_params_float{0.05f, -0.01f, 0.002f, -0.0005f};
		model.model = T_DISTORTION_FISHEYE_KB4;

		auto yaw_pitch = [](double yaw_deg, double pitch_deg) {
			return Eigen::Quaterniond(
			    Eigen::AngleAxisd(yaw_deg * M_PI / 180.0, Eigen::Vector3d::UnitY()) *
			    Eigen::AngleAxisd(pitch_deg * M_PI / 180.0, Eigen::Vector3d::UnitX()));
		};
		cam_poses.push_back(make_pose(yaw_pitch(-20, 20), Eigen::Vector3d(-0.0405, 0.03, 0)));
		cam_poses.push_back(make_pose(yaw_pitch(20, 20), Eigen::Vector3d(0.0405, 0.03, 0)));
		cam_poses.push_back(make_pose(yaw_pitch(-35, -15), Eigen::Vector3d(-0.075, -0.04, -0.02)));
		cam_poses.push_back(make_pose(yaw_pitch(35, -15), Eigen::Vector3d(0.075, -0.04, -0.02)));
	}
};

//! Project the ring at @p truth into every camera as blobs, with noise and distractors.
std::vector<std::vector<t_blob>>
render(const Rig &rig, const Ring &ring, const xrt_pose &truth, double noise_px, int distractors, std::mt19937 &rng)
{
	PortableNormal noise(0.0, 1.0);
	PortableUniform anywhere(0.0, 500.0);
	std::vector<std::vector<t_blob>> out(rig.cam_poses.size());

	Eigen::Quaterniond qd = quat_of(truth);
	Eigen::Vector3d td = pos_of(truth);
	for (size_t c = 0; c < rig.cam_poses.size(); c++) {
		Eigen::Matrix3d R_cw = quat_of(rig.cam_poses[c]).toRotationMatrix().transpose();
		Eigen::Vector3d t_wc = pos_of(rig.cam_poses[c]);
		for (const auto &led : ring.leds) {
			Eigen::Vector3d p =
			    R_cw * (qd * Eigen::Vector3d(led.position.x, led.position.y, led.position.z) + td - t_wc);
			Eigen::Vector3d n = R_cw * (qd * Eigen::Vector3d(led.normal.x, led.normal.y, led.normal.z));
			if (p.z() <= 0.02 || p.normalized().dot(n) > std::cos(M_PI - led.visibility_angle)) {
				continue;
			}
			float u, v;
			if (!t_camera_models_project(&rig.model, (float)p.x(), (float)p.y(), (float)p.z(), &u, &v) ||
			    u < 0 || v < 0 || u >= 508 || v >= 508) {
				continue;
			}
			t_blob b{};
			b.center = xrt_vec2{(float)(u + noise_px * noise(rng)), (float)(v + noise_px * noise(rng))};
			out[c].push_back(b);
		}
		for (int i = 0; i < distractors; i++) {
			t_blob b{};
			b.center = xrt_vec2{(float)anywhere(rng), (float)anywhere(rng)};
			out[c].push_back(b);
		}
	}
	return out;
}

std::vector<JointSolveCamera>
cameras_for(const Rig &rig, const std::vector<std::vector<t_blob>> &blobs)
{
	std::vector<JointSolveCamera> cams;
	for (size_t c = 0; c < rig.cam_poses.size(); c++) {
		cams.push_back(JointSolveCamera{rig.cam_poses[c], &rig.model, 508, 508, blobs[c].data(),
		                                (uint32_t)blobs[c].size(), nullptr});
	}
	return cams;
}

//! The cameras point into @p blobs, so a temporary would leave them dangling.
std::vector<JointSolveCamera>
cameras_for(const Rig &rig, std::vector<std::vector<t_blob>> &&blobs) = delete;

double
angle_deg(const Eigen::Quaterniond &a, const Eigen::Quaterniond &b)
{
	return a.angularDistance(b) * 180.0 / M_PI;
}

//! Match the runtime's stereo-first acquisition followed by aligned-IMU orientation recovery.
bool
bootstrap_for_tracking(const std::vector<JointSolveCamera> &cams,
                       const t_constellation_tracker_led_model &model,
                       const xrt_quat &orientation,
                       JointSolveResult &result,
                       int &stereo_found)
{
	StereoBootstrapResult stereo;
	if (stereo_bootstrap(cams, model, StereoBootstrapParams{}, stereo)) {
		++stereo_found;
		result = stereo.refined;
		return true;
	}
	OrientedBootstrapResult oriented;
	if (!oriented_bootstrap(cams, model, orientation, OrientedBootstrapParams{}, oriented)) {
		return false;
	}
	result = oriented.refined;
	return true;
}

} // namespace

namespace {

struct Trial
{
	xrt_pose truth;
	xrt_pose prior;
	std::vector<std::vector<t_blob>> blobs;
};

//! Ring 30-50 cm in front of the rig, its LEDs (device -z) facing the cameras, random tilt; prior off by the given
//! position and angle.
Trial
make_trial(const Rig &rig, const Ring &ring, std::mt19937 &rng, double prior_m, double prior_deg, double noise_px = 0.2)
{
	PortableUniform u(-1.0, 1.0);
	Eigen::Quaterniond q_truth(Eigen::AngleAxisd(0.4 * u(rng), Eigen::Vector3d::UnitX()) *
	                           Eigen::AngleAxisd(0.4 * u(rng), Eigen::Vector3d::UnitY()));
	Eigen::Vector3d t_truth(0.1 * u(rng), 0.05 * u(rng), 0.4 + 0.1 * u(rng));
	Eigen::Vector3d axis = Eigen::Vector3d(u(rng), u(rng), u(rng)).normalized();
	Eigen::Quaterniond q_prior = Eigen::AngleAxisd(prior_deg * M_PI / 180.0, axis) * q_truth;
	Eigen::Vector3d t_prior = t_truth + prior_m * Eigen::Vector3d(u(rng), u(rng), u(rng)).normalized();

	Trial trial;
	trial.truth = make_pose(q_truth, t_truth);
	trial.prior = make_pose(q_prior, t_prior);
	trial.blobs = render(rig, ring, trial.truth, noise_px, 3, rng);
	return trial;
}

} // namespace

TEST_CASE("Joint solve converges from a tracking-sized prior")
{
	// 6 mm and 2 degrees: a tracking-sized prior at 60 Hz and ~35 cm/s. This case refines optical data alone.
	Ring ring;
	Rig rig;
	std::mt19937 rng(7);

	double angular_error_squared = 0.0;
	for (int i = 0; i < 50; i++) {
		CAPTURE(i);
		Trial trial = make_trial(rig, ring, rng, 0.006, 2.0);
		auto cams = cameras_for(rig, trial.blobs);

		JointSolveResult result;
		bool ok = joint_solve_refine(cams, ring.model, trial.prior, JointSolveParams{}, result);
		CAPTURE(result.matches, result.cameras_used, result.rms_px, result.coverage);
		REQUIRE(ok);
		CHECK(result.cameras_used >= 2);
		CHECK(result.rms_px < 0.5f);
		// A 45 mm ring at 40 cm constrains tilt weakly: 0.6 degrees moves the LEDs ~0.2 px.
		CHECK((pos_of(result.Tcv_world_device) - pos_of(trial.truth)).norm() < 0.002);
		JointSolveResult at_truth;
		REQUIRE(joint_solve_refine(cams, ring.model, trial.truth, JointSolveParams{}, at_truth));
		// Gaussian pixel noise does not guarantee a per-trial angular bound on a weakly observed tilt.
		// Check convergence to the fit obtained from the exact truth, and population accuracy separately.
		CHECK(angle_deg(quat_of(result.Tcv_world_device), quat_of(at_truth.Tcv_world_device)) < 0.25);
		double error = angle_deg(quat_of(result.Tcv_world_device), quat_of(trial.truth));
		angular_error_squared += error * error;
	}
	CHECK(std::sqrt(angular_error_squared / 50.0) < 0.5);
}

TEST_CASE("Joint solve converges accurately without observation noise")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(7);
	for (int i = 0; i < 50; i++) {
		CAPTURE(i);
		Trial trial = make_trial(rig, ring, rng, 0.006, 2.0, 0.0);
		auto cams = cameras_for(rig, trial.blobs);
		JointSolveResult result;
		REQUIRE(joint_solve_refine(cams, ring.model, trial.prior, JointSolveParams{}, result));
		CHECK((pos_of(result.Tcv_world_device) - pos_of(trial.truth)).norm() < 0.00001);
		CHECK(angle_deg(quat_of(result.Tcv_world_device), quat_of(trial.truth)) < 0.01);
	}
}

TEST_CASE("Joint solve never accepts a wrong pose from a re-acquisition-sized prior")
{
	/*
	 * 2 cm of position error shifts the image by about the ~8 px between neighbouring LEDs, so association can slip
	 * one LED round; that is the bootstrap's job. The solve may fail here, but must not accept a wrong pose. The
	 * orientation comes from an aligned IMU (2 degrees off, used as a 2-degree prior): without it a ring at arm's
	 * length can settle several degrees off in tilt at a sub-pixel RMS.
	 */
	Ring ring;
	Rig rig;
	std::mt19937 rng(19);

	int accepted = 0;
	for (int i = 0; i < 100; i++) {
		CAPTURE(i);
		Trial trial = make_trial(rig, ring, rng, 0.02, 2.0);
		auto cams = cameras_for(rig, trial.blobs);

		JointSolveParams params;
		params.orientation_prior_sigma_deg = 2.0f;
		// Provisional: synthetic noise is 0.2 px, so correct solves sit near 0.28 px while a stuck tilt reaches
		// ~0.95 px. The default must be set from real multi-camera residuals, which include rig calibration
		// error.
		params.max_rms_px = 0.8f;
		JointSolveResult result;
		if (!joint_solve_refine(cams, ring.model, trial.prior, trial.prior.orientation, params, result)) {
			continue;
		}
		accepted++;
		CAPTURE(result.matches, result.rms_px, result.coverage, result.outliers);
		CHECK((pos_of(result.Tcv_world_device) - pos_of(trial.truth)).norm() < 0.003);
		// Weakly constrained tilt sits between the truth and the 2-degree prior.
		CHECK(angle_deg(quat_of(result.Tcv_world_device), quat_of(trial.truth)) < 2.0);
	}
	INFO("accepted " << accepted << " of 100");
	CHECK(accepted > 50);
}

TEST_CASE("Joint solve rejects a prior with nothing to match")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(11);
	std::vector<std::vector<t_blob>> blobs(4);
	PortableUniform anywhere(0.0, 500.0);
	for (auto &cam : blobs) {
		for (int i = 0; i < 6; i++) {
			t_blob b{};
			b.center = xrt_vec2{(float)anywhere(rng), (float)anywhere(rng)};
			cam.push_back(b);
		}
	}
	auto cams = cameras_for(rig, blobs);
	xrt_pose prior = make_pose(Eigen::Quaterniond::Identity(), Eigen::Vector3d(0, 0, 0.4));
	JointSolveResult result;
	CHECK_FALSE(joint_solve_refine(cams, ring.model, prior, JointSolveParams{}, result));
}

TEST_CASE("Joint solve skips blobs owned by another device")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(3);
	xrt_pose truth = make_pose(Eigen::Quaterniond::Identity(), Eigen::Vector3d(0.02, 0.0, 0.4));
	auto blobs = render(rig, ring, truth, 0.2, 0, rng);
	std::vector<std::vector<t_constellation_device_id_t>> owners(4);
	for (size_t c = 0; c < 4; c++) {
		owners[c].assign(blobs[c].size(), 1); // everything already claimed by device 1
	}
	auto cams = cameras_for(rig, blobs);
	for (size_t c = 0; c < 4; c++) {
		cams[c].blob_owner = owners[c].data();
	}
	JointSolveResult result;
	CHECK_FALSE(joint_solve_refine(cams, ring.model, truth, JointSolveParams{}, result));
	CHECK(result.matches == 0);
}

namespace {

//! Merge two rings' renders (e.g. both controllers in view).
std::vector<std::vector<t_blob>>
merge_blobs(std::vector<std::vector<t_blob>> a, const std::vector<std::vector<t_blob>> &b)
{
	for (size_t c = 0; c < a.size(); c++) {
		a[c].insert(a[c].end(), b[c].begin(), b[c].end());
	}
	return a;
}

xrt_pose
random_pose(std::mt19937 &rng, double x_offset)
{
	PortableUniform u(-1.0, 1.0);
	Eigen::Quaterniond q(Eigen::AngleAxisd(0.5 * u(rng), Eigen::Vector3d::UnitX()) *
	                     Eigen::AngleAxisd(0.5 * u(rng), Eigen::Vector3d::UnitY()) *
	                     Eigen::AngleAxisd(0.5 * u(rng), Eigen::Vector3d::UnitZ()));
	return make_pose(q, Eigen::Vector3d(x_offset + 0.05 * u(rng), 0.05 * u(rng), 0.4 + 0.1 * u(rng)));
}

} // namespace

TEST_CASE("Stereo bootstrap finds a ring with no prior")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(23);

	int found = 0;
	for (int i = 0; i < 30; i++) {
		CAPTURE(i);
		xrt_pose truth = random_pose(rng, 0.0);
		auto blobs = render(rig, ring, truth, 0.2, 3, rng);
		auto cams = cameras_for(rig, blobs);

		StereoBootstrapResult result;
		if (!stereo_bootstrap(cams, ring.model, StereoBootstrapParams{}, result)) {
			continue;
		}
		found++;
		CAPTURE(result.points, result.inliers, result.hypotheses, result.refined.rms_px);
		CHECK((pos_of(result.refined.Tcv_world_device) - pos_of(truth)).norm() < 0.003);
		CHECK(angle_deg(quat_of(result.refined.Tcv_world_device), quat_of(truth)) < 2.0);
	}
	INFO("found " << found << " of 30");
	CHECK(found >= 27);
}

TEST_CASE("Bootstrap separates two mirror-image rings with aligned orientation recovery")
{
	Ring left(false);
	Ring right(true);
	Rig rig;
	std::mt19937 rng(29);
	int stereo_found = 0;

	for (int i = 0; i < 10; i++) {
		CAPTURE(i);
		xrt_pose left_truth = random_pose(rng, -0.12);
		xrt_pose right_truth = random_pose(rng, 0.12);
		auto blobs = merge_blobs(render(rig, left, left_truth, 0.2, 2, rng),
		                         render(rig, right, right_truth, 0.2, 0, rng));
		auto cams = cameras_for(rig, blobs);
		std::vector<std::vector<t_constellation_device_id_t>> owners(cams.size());
		for (size_t c = 0; c < cams.size(); c++) {
			owners[c].assign(cams[c].blob_count, XRT_CONSTELLATION_INVALID_DEVICE_ID);
			cams[c].blob_owner = owners[c].data();
		}

		JointSolveResult left_result;
		REQUIRE(bootstrap_for_tracking(cams, left.model, left_truth.orientation, left_result, stereo_found));
		CHECK((pos_of(left_result.Tcv_world_device) - pos_of(left_truth)).norm() < 0.003);
		for (const JointSolveMatch &m : left_result.correspondences) {
			owners[m.camera][m.blob] = 0;
		}

		JointSolveResult right_result;
		REQUIRE(bootstrap_for_tracking(cams, right.model, right_truth.orientation, right_result, stereo_found));
		CHECK((pos_of(right_result.Tcv_world_device) - pos_of(right_truth)).norm() < 0.003);
	}
	CHECK(stereo_found >= 18); // Keep the default stereo path successful for at least 90% of these acquisitions.
}

TEST_CASE("Stereo bootstrap does not fit a model to its mirror image")
{
	Ring left(false);
	Ring right(true);
	Rig rig;
	std::mt19937 rng(31);

	int wrong = 0;
	for (int i = 0; i < 30; i++) {
		xrt_pose truth = random_pose(rng, 0.0);
		auto cams_blobs = render(rig, right, truth, 0.2, 2, rng);
		auto cams = cameras_for(rig, cams_blobs);
		StereoBootstrapResult result;
		bool ok = stereo_bootstrap(cams, left.model, StereoBootstrapParams{}, result);
		if (ok) {
			UNSCOPED_INFO("mirror accepted: points "
			              << result.points << " inliers " << result.inliers << " matches "
			              << result.refined.matches << " rms " << result.refined.rms_px << " coverage "
			              << result.refined.coverage << " outliers " << result.refined.outliers
			              << " cameras " << result.refined.cameras_used);
		}
		wrong += ok ? 1 : 0;
	}
	CHECK(wrong == 0);
}

TEST_CASE("Joint solve drops a miscalibrated camera")
{
	// Rig calibration error: blobs rendered with the true rig, solved with camera 2 rotated by 0.8 degrees.
	Ring ring;
	Rig rig;
	std::mt19937 rng(41);

	int dropout_ok = 0, plain_ok = 0;
	for (int i = 0; i < 30; i++) {
		CAPTURE(i);
		Trial trial = make_trial(rig, ring, rng, 0.004, 1.0);

		Rig wrong = rig;
		Eigen::Quaterniond q2 = quat_of(wrong.cam_poses[2]);
		q2 = Eigen::AngleAxisd(0.8 * M_PI / 180.0, Eigen::Vector3d(0.3, 1.0, 0.2).normalized()) * q2;
		wrong.cam_poses[2] = make_pose(q2, pos_of(wrong.cam_poses[2]));
		auto cams = cameras_for(wrong, trial.blobs);

		JointSolveParams plain;
		plain.camera_dropout = false;
		JointSolveResult plain_result;
		plain_ok += joint_solve_refine(cams, ring.model, trial.prior, plain, plain_result) ? 1 : 0;

		JointSolveResult result;
		if (!joint_solve_refine(cams, ring.model, trial.prior, JointSolveParams{}, result)) {
			continue;
		}
		dropout_ok++;
		CAPTURE(result.rms_px, result.dropped_camera, result.cameras_used);
		CHECK((pos_of(result.Tcv_world_device) - pos_of(trial.truth)).norm() < 0.003);
		CHECK(angle_deg(quat_of(result.Tcv_world_device), quat_of(trial.truth)) < 1.5);
		if (result.dropped_camera >= 0) {
			CHECK(result.dropped_camera == 2);
		}
	}
	INFO("plain accepted " << plain_ok << ", with dropout " << dropout_ok << " of 30");
	CHECK(dropout_ok > plain_ok);
	CHECK(dropout_ok >= 25);
}

namespace {

//! Keep only camera @p keep's blobs, as when the ring is seen by a single camera.
std::vector<std::vector<t_blob>>
only_camera(std::vector<std::vector<t_blob>> blobs, size_t keep)
{
	for (size_t c = 0; c < blobs.size(); c++) {
		if (c != keep) {
			blobs[c].clear();
		}
	}
	return blobs;
}

//! @p truth's orientation rotated by @p deg about a random axis: the IMU orientation as the tracker knows it.
xrt_quat
perturbed_orientation(const xrt_pose &truth, double deg, std::mt19937 &rng)
{
	PortableUniform u(-1.0, 1.0);
	Eigen::Vector3d axis = Eigen::Vector3d(u(rng), u(rng), u(rng)).normalized();
	Eigen::Quaterniond q = Eigen::AngleAxisd(deg * M_PI / 180.0, axis) * quat_of(truth);
	return make_pose(q, Eigen::Vector3d::Zero()).orientation;
}

} // namespace

TEST_CASE("Oriented bootstrap finds a ring that only one camera sees")
{
	// 5 Oct OpenBrush: rings lit in a single camera for 15-25 s of 6.5 minutes were never re-acquired.
	Ring ring;
	Rig rig;
	std::mt19937 rng(31);

	int trials = 0, found = 0, stereo_found = 0;
	for (int i = 0; i < 60; i++) {
		CAPTURE(i);
		xrt_pose truth = random_pose(rng, 0.0);
		size_t camera = (size_t)i % rig.cam_poses.size();
		auto blobs = only_camera(render(rig, ring, truth, 0.2, 3, rng), camera);
		if (blobs[camera].size() < 3 + 6) { // Too few of the ring's LEDs in that camera.
			continue;
		}
		trials++;
		/*
		 * Only that camera, as when the ring is outside the others' fields of view: they then predict none of
		 * its LEDs visible. (A ring the others should see but do not, being covered, fails the joint coverage
		 * test in tracking as well as here.)
		 */
		auto all = cameras_for(rig, blobs);
		std::vector<JointSolveCamera> cams{all[camera]};

		StereoBootstrapResult stereo;
		stereo_found += stereo_bootstrap(cams, ring.model, StereoBootstrapParams{}, stereo) ? 1 : 0;

		OrientedBootstrapResult result;
		xrt_quat orientation = perturbed_orientation(truth, 3.0 * (i % 4) / 3.0, rng);
		if (!oriented_bootstrap(cams, ring.model, orientation, OrientedBootstrapParams{}, result)) {
			continue;
		}
		found++;
		CAPTURE(result.camera, result.inliers, result.hypotheses, result.refined.matches,
		        result.refined.rms_px);
		CHECK(result.camera == 0);
		// One camera constrains depth less well than stereo.
		CHECK((pos_of(result.refined.Tcv_world_device) - pos_of(truth)).norm() < 0.01);
		CHECK(angle_deg(quat_of(result.refined.Tcv_world_device), quat_of(truth)) < 3.0);
	}
	INFO("found " << found << " of " << trials << ", stereo " << stereo_found);
	REQUIRE(trials >= 20);
	CHECK(stereo_found == 0);
	CHECK(found >= trials * 8 / 10);
}

TEST_CASE("Oriented bootstrap tolerates a few degrees of orientation error")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(37);

	int trials = 0, found = 0;
	for (int i = 0; i < 40; i++) {
		xrt_pose truth = random_pose(rng, 0.0);
		auto blobs = render(rig, ring, truth, 0.2, 3, rng);
		trials++;
		auto cams = cameras_for(rig, blobs);
		OrientedBootstrapResult result;
		if (oriented_bootstrap(cams, ring.model, perturbed_orientation(truth, 5.0, rng),
		                       OrientedBootstrapParams{}, result)) {
			found++;
			CHECK((pos_of(result.refined.Tcv_world_device) - pos_of(truth)).norm() < 0.01);
		}
	}
	INFO("found " << found << " of " << trials);
	CHECK(found >= trials * 8 / 10);
}

TEST_CASE("Oriented bootstrap still finds its own ring with the other hand as a rival")
{
	Ring ring;
	Ring mirror(true);
	Rig rig;
	std::mt19937 rng(31);

	int trials = 0, found_alone = 0, found_with_rival = 0;
	for (int i = 0; i < 60; i++) {
		CAPTURE(i);
		xrt_pose truth = random_pose(rng, 0.0);
		size_t camera = (size_t)i % rig.cam_poses.size();
		auto blobs = only_camera(render(rig, ring, truth, 0.2, 3, rng), camera);
		if (blobs[camera].size() < 3 + 6) {
			continue;
		}
		trials++;
		auto all = cameras_for(rig, blobs);
		std::vector<JointSolveCamera> cams{all[camera]};
		xrt_quat orientation = perturbed_orientation(truth, 2.0, rng);
		// The other hand somewhere else at an unrelated orientation, or at about this hand's (the worst case).
		xrt_quat other = i % 2 ? random_pose(rng, 0.0).orientation : perturbed_orientation(truth, 2.0, rng);
		std::vector<OrientedBootstrapRival> rivals{OrientedBootstrapRival{&mirror.model, other}};

		OrientedBootstrapResult alone;
		found_alone += oriented_bootstrap(cams, ring.model, orientation, OrientedBootstrapParams{}, alone);
		OrientedBootstrapResult result;
		if (!oriented_bootstrap(cams, ring.model, orientation, OrientedBootstrapParams{}, result, &rivals)) {
			continue;
		}
		found_with_rival++;
		CHECK((pos_of(result.refined.Tcv_world_device) - pos_of(truth)).norm() < 0.01);
	}
	INFO("found " << found_with_rival << " with a rival, " << found_alone << " alone, of " << trials);
	REQUIRE(trials >= 20);
	// The true model fits its own ring better than the mirror image does, so a rival costs few sightings.
	CHECK(found_with_rival * 10 >= found_alone * 9);
}

TEST_CASE("Oriented bootstrap does not fit the other hand's ring")
{
	// The other controller's ring, untracked and seen by one camera, with this hand's model and orientation.
	Ring ring;
	Ring mirror(true);
	Rig rig;
	std::mt19937 rng(41);

	int accepted = 0, trials = 0;
	for (int i = 0; i < 60; i++) {
		xrt_pose other = random_pose(rng, 0.0);
		size_t camera = (size_t)i % rig.cam_poses.size();
		auto blobs = only_camera(render(rig, mirror, other, 0.2, 3, rng), camera);
		if (blobs[camera].size() < 3 + 6) {
			continue;
		}
		trials++;
		auto all = cameras_for(rig, blobs);
		std::vector<JointSolveCamera> cams{all[camera]};
		// This hand's orientation: unrelated to the other ring's, or the same (the worst case).
		xrt_quat orientation =
		    i % 2 ? random_pose(rng, 0.0).orientation : perturbed_orientation(other, 2.0, rng);
		// As in tracking, the other hand is a rival at its own (IMU) orientation. Without it, the
		// same-orientation case can pass the acceptance limits by a hair (x86-64 accepted 2 of 60 at 0.78 px,
		// 0.50 coverage).
		std::vector<OrientedBootstrapRival> rivals{
		    OrientedBootstrapRival{&mirror.model, perturbed_orientation(other, 2.0, rng)}};
		OrientedBootstrapResult result;
		if (oriented_bootstrap(cams, ring.model, orientation, OrientedBootstrapParams{}, result, &rivals)) {
			accepted++;
			CAPTURE(i, result.inliers, result.refined.matches, result.refined.rms_px,
			        result.refined.coverage);
		}
	}
	INFO("accepted " << accepted << " of " << trials);
	REQUIRE(trials >= 20);
	CHECK(accepted == 0);
}

TEST_CASE("Joint solver reproduces frozen Linux regression inputs")
{
	Ring ring;
	Rig rig;
	SECTION("Noisy tilt converges to the same fit from a tracking prior or the exact truth")
	{
		auto fixture = joint_pose_fixtures::tracking();
		auto cams = cameras_for(rig, fixture.blobs);
		JointSolveResult result, oracle;
		REQUIRE(joint_solve_refine(cams, ring.model, fixture.prior, JointSolveParams{}, result));
		REQUIRE(joint_solve_refine(cams, ring.model, fixture.truth, JointSolveParams{}, oracle));
		CHECK(result.rms_px < 0.5f);
		CHECK((pos_of(result.Tcv_world_device) - pos_of(fixture.truth)).norm() < 0.002);
		CHECK(angle_deg(quat_of(result.Tcv_world_device), quat_of(oracle.Tcv_world_device)) < 0.25);
	}
	SECTION("Re-acquisition does not retain a wrong blob association")
	{
		auto fixture = joint_pose_fixtures::reacquire();
		auto cams = cameras_for(rig, fixture.blobs);
		JointSolveParams params;
		params.orientation_prior_sigma_deg = 2.0f;
		params.max_rms_px = 0.8f;
		JointSolveResult result;
		REQUIRE(joint_solve_refine(cams, ring.model, fixture.prior, fixture.prior.orientation, params, result));
		CHECK((pos_of(result.Tcv_world_device) - pos_of(fixture.truth)).norm() < 0.003);
		CHECK(angle_deg(quat_of(result.Tcv_world_device), quat_of(fixture.truth)) < 2.0);
	}
	SECTION("Stereo-first acquisition recovers both rings using aligned orientation")
	{
		Ring right(true);
		int stereo_found = 0;
		auto fixture = joint_pose_fixtures::stereo();
		auto cams = cameras_for(rig, fixture.blobs);
		std::vector<std::vector<t_constellation_device_id_t>> owners(cams.size());
		for (size_t c = 0; c < cams.size(); c++) {
			owners[c].assign(cams[c].blob_count, XRT_CONSTELLATION_INVALID_DEVICE_ID);
			cams[c].blob_owner = owners[c].data();
		}
		JointSolveResult left_result, right_result;
		REQUIRE(bootstrap_for_tracking(cams, ring.model, fixture.truth.orientation, left_result, stereo_found));
		CHECK((pos_of(left_result.Tcv_world_device) - pos_of(fixture.truth)).norm() < 0.003);
		for (const auto &m : left_result.correspondences) {
			owners[m.camera][m.blob] = 0;
		}
		REQUIRE(
		    bootstrap_for_tracking(cams, right.model, fixture.prior.orientation, right_result, stereo_found));
		CHECK((pos_of(right_result.Tcv_world_device) - pos_of(fixture.prior)).norm() < 0.003);
	}
	SECTION("Default stereo acquisition rejects a mirror-image candidate")
	{
		auto fixture = joint_pose_fixtures::mirror();
		auto cams = cameras_for(rig, fixture.blobs);
		StereoBootstrapResult result;
		CHECK_FALSE(stereo_bootstrap(cams, ring.model, StereoBootstrapParams{}, result));
	}
}

namespace {

//! Camera @p keep alone, with only @p k of the ring's blobs plus @p distractors stray blobs.
std::vector<std::vector<t_blob>>
sparse_camera(std::vector<std::vector<t_blob>> blobs, size_t keep, size_t k, int distractors, std::mt19937 &rng)
{
	blobs = only_camera(std::move(blobs), keep);
	std::shuffle(blobs[keep].begin(), blobs[keep].end(), rng);
	if (blobs[keep].size() > k) {
		blobs[keep].resize(k);
	}
	PortableUniform anywhere(0.0, 500.0);
	for (int i = 0; i < distractors; i++) {
		t_blob b{};
		b.center = xrt_vec2{(float)anywhere(rng), (float)anywhere(rng)};
		blobs[keep].push_back(b);
	}
	return blobs;
}

xrt_vec3
offset_position(const xrt_pose &truth, double metres, std::mt19937 &rng)
{
	PortableNormal n(0.0, 1.0);
	Eigen::Vector3d d = Eigen::Vector3d(n(rng), n(rng), n(rng)).normalized() * metres;
	Eigen::Vector3d p = pos_of(truth) + d;
	return xrt_vec3{(float)p.x(), (float)p.y(), (float)p.z()};
}

} // namespace

TEST_CASE("Prior re-acquisition finds a sparsely seen ring near its prior")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(53);

	int trials = 0, found = 0, oriented_found = 0, over_2cm = 0, over_4cm = 0;
	double position_error_squared = 0.0;
	for (int i = 0; i < 80; i++) {
		CAPTURE(i);
		xrt_pose truth = random_pose(rng, 0.0);
		size_t camera = (size_t)i % rig.cam_poses.size();
		size_t k = 3 + (size_t)i % 2; // three or four of the ring's LEDs
		auto full = render(rig, ring, truth, 0.2, 0, rng);
		if (full[camera].size() < k) {
			continue;
		}
		auto blobs = sparse_camera(full, camera, k, 2, rng);
		auto all = cameras_for(rig, blobs);
		std::vector<JointSolveCamera> cams{all[camera]};
		trials++;

		xrt_quat orientation = perturbed_orientation(truth, 0.5, rng);
		OrientedBootstrapResult oriented;
		oriented_found +=
		    oriented_bootstrap(cams, ring.model, orientation, OrientedBootstrapParams{}, oriented);

		OrientedBootstrapResult result;
		if (!prior_reacquire(cams, ring.model, orientation, offset_position(truth, 0.04, rng),
		                     PriorReacquireParams{}, result)) {
			continue;
		}
		found++;
		CAPTURE(result.inliers, result.hypotheses, result.refined.matches, result.refined.rms_px);
		// One camera and three or four noisy LEDs constrain depth weakly, with occasional wrong associations.
		// Measure aggregate accuracy rather than promising a hard bound on every accepted sparse observation.
		double error = (pos_of(result.refined.Tcv_world_device) - pos_of(truth)).norm();
		position_error_squared += error * error;
		CHECK(error < 0.10);
		over_2cm += error > 0.02 ? 1 : 0;
		over_4cm += error > 0.04 ? 1 : 0;
	}
	INFO("found " << found << " of " << trials << ", oriented bootstrap " << oriented_found << ", over 2 cm "
	              << over_2cm << ", over 4 cm " << over_4cm);
	CHECK(over_2cm * 10 <= found);
	CHECK(over_4cm * 20 <= found);
	REQUIRE(trials >= 40);
	CHECK(oriented_found == 0);
	CHECK(found >= trials * 6 / 10);
	REQUIRE(found > 0);
	CHECK(std::sqrt(position_error_squared / found) < 0.01);
}

TEST_CASE("Prior re-acquisition stays within its search radius")
{
	Ring ring;
	Rig rig;
	std::mt19937 rng(59);

	int accepted = 0, trials = 0;
	for (int i = 0; i < 40; i++) {
		xrt_pose truth = random_pose(rng, 0.0);
		auto blobs = render(rig, ring, truth, 0.2, 3, rng);
		auto cams = cameras_for(rig, blobs);
		trials++;
		OrientedBootstrapResult result;
		// A prior half a metre away: the ring is well seen, but not where the device was.
		if (prior_reacquire(cams, ring.model, perturbed_orientation(truth, 0.5, rng),
		                    offset_position(truth, 0.5, rng), PriorReacquireParams{}, result)) {
			accepted++;
		}
	}
	// A wrong pose near the prior can fit two or three blobs: rare, and the tracker trusts a prior re-acquisition
	// only once consecutive exposures agree.
	INFO("accepted " << accepted << " of " << trials);
	CHECK(trials == 40);
	CHECK(accepted <= 2);
}


TEST_CASE("Tentative joint tracks confirm despite a drifting device position prior")
{
	using namespace xrt::tracking::constellation;
	Ring ring;
	Rig rig;
	const xrt_pose truth = make_pose(Eigen::Quaterniond::Identity(), Eigen::Vector3d(0, 0, 0.5));
	std::mt19937 rng(7);
	auto blobs = render(rig, ring, truth, 0.0, 0, rng);
	t_constellation_tracker_params params{};
	params.flags = T_CONSTELLATION_TRACKER_FLAGS_DETERMINISTIC;
	params.num_mosaics = 1;
	params.mosaics[0].num_cameras = 4;
	for (auto &camera : params.mosaics[0].cameras) {
		camera.calibration.image_size_pixels = {508, 508};
		camera.calibration.intrinsics[0][0] = camera.calibration.intrinsics[1][1] = 188.0;
		camera.calibration.intrinsics[0][2] = camera.calibration.intrinsics[1][2] = 254.0;
		camera.calibration.intrinsics[2][2] = 1.0;
		camera.calibration.distortion_model = T_DISTORTION_OPENCV_RADTAN_8;
		camera.pose_in_origin = XRT_POSE_IDENTITY;
		camera.has_concrete_pose = true;
	}
	ConstellationTracker tracker(&params);
	for (auto &camera : tracker.mosaics[0]->cameras) {
		camera->model.calib = rig.model;
	}
	JointProcessor joint(&tracker, 4, true);
	struct Device : t_constellation_tracker_device
	{
		int pushes{0};
		xrt_space_relation *feedback{nullptr};
		bool reset_orientation{false};
	} device{};
	device.push_optical_sample = [](t_constellation_tracker_device *base, t_constellation_tracker_sample *) {
		auto *device = static_cast<Device *>(base);
		if (++device->pushes == 1) {
			device->feedback->pose.position.x -= 0.2f;
			if (device->reset_orientation) {
				// A source can change orientation frame when optical acceptance resets its filter.
				device->feedback->pose.orientation = {0.0f, 0.0f, (float)M_SQRT1_2, (float)M_SQRT1_2};
			}
		}
		return true;
	};
	struct Source : t_constellation_tracker_tracking_source
	{
		xrt_space_relation relation{};
	} source{};
	device.feedback = &source.relation;
	device.reset_orientation = GENERATE(false, true);
	math_pose_convert_from_opencv(&truth, &source.relation.pose);
	source.relation.pose.position.x += 0.2f;
	source.relation.relation_flags = (xrt_space_relation_flags)(XRT_SPACE_RELATION_POSITION_VALID_BIT |
	                                                            XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                                            XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);
	source.get_tracked_pose = [](t_constellation_tracker_tracking_source *base, int64_t, xrt_space_relation *out) {
		*out = static_cast<Source *>(base)->relation;
	};
	t_constellation_tracker_device_params dparams{};
	dparams.led_model = ring.model;
	// The driver API takes an OpenXR model; the solver fixture and blobs use OpenCV.
	auto xr_leds = ring.leds;
	for (auto &led : xr_leds) {
		math_vec3_convert_from_opencv(&led.position, &led.position);
		math_vec3_convert_from_opencv(&led.normal, &led.normal);
	}
	dparams.led_model.leds = xr_leds.data();
	dparams.tracking_source = &source;
	const auto id = tracker.addDevice(&dparams, &device);
	auto &state = joint.devices[id];
	state.tracking = true;
	state.confirmations = 1;
	state.Tcv_world_device = truth;
	state.last_solved_ns = 1'000'000'000;
	state.have_align = true;
	state.align = XRT_QUAT_IDENTITY;

	const bool missing_confirmation = GENERATE(false, true);
	for (int frame = 1; frame <= (missing_confirmation ? 2 : 4); frame++) {
		JointExposure exposure;
		exposure.timestamp_ns = 1'000'000'000 + frame * 16'666'667;
		exposure.samples.resize(4);
		for (size_t c = 0; c < 4; c++) {
			CameraSample sample{};
			sample.timestamp_ns = exposure.timestamp_ns;
			sample.mosaic_index = 0;
			sample.camera_index = c;
			xrt_pose camera_pose;
			math_pose_convert_from_opencv(&rig.cam_poses[c], &camera_pose);
			sample.Txr_world_cam = camera_pose;
			if (frame == 2 && missing_confirmation) {
				// A missing confirming exposure must not publish the tentative pose.
				sample.blob_count = 0;
			} else {
				sample.blob_count = blobs[c].size();
				std::copy(blobs[c].begin(), blobs[c].end(), sample.blobs);
			}
			exposure.samples[c] = sample;
		}
		joint.process(exposure);
		if (frame == 1) {
			CHECK(device.pushes == 0);
			CHECK(state.confirmations == 2);
		} else if (frame == 2) {
			const bool visible = exposure.samples[0]->blob_count != 0;
			CHECK(device.pushes == (visible ? 1 : 0));
		} else {
			CHECK(device.pushes == frame - 1);
			CHECK(state.confirmations == (uint32_t)frame + 1);
		}
	}
}
