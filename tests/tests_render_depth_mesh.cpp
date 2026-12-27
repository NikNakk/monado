// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "render_compute_test_fixture.h"
#include "render/render_depth_mesh.h"
#include "render_shaders_interface.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
// MSVC has no setenv; as in tests_pacing.cpp.
static int
setenv(const char *name, const char *value, int)
{
	return _putenv_s(name, value);
}
static int
unsetenv(const char *name)
{
	return _putenv_s(name, "");
}
#endif

namespace {

static float
encode_window_depth(float z, float near_z, float far_z)
{
	// Monado / OpenXR conventional window depth: 1/z = mix(1/near, 1/far, d).
	float inv_near = 1.0f / near_z;
	float inv_far = 1.0f / far_z;
	float inv_z = 1.0f / z;
	return (inv_z - inv_near) / (inv_far - inv_near);
}

static void
render_synthetic_eye(uint32_t w,
                     uint32_t h,
                     float eye_x,
                     float near_z,
                     float far_z,
                     std::vector<uint8_t> &out_rgba,
                     std::vector<float> &out_depth)
{
	out_rgba.resize(size_t(w) * h * 4);
	out_depth.resize(size_t(w) * h);
	// Symmetric 90 deg FOV: tan(left)=-1, tan(right)=+1, tan(down)=-1, tan(up)=+1.
	// Foreground red pillar at z = 1.0 m, world X in [-0.25, +0.25], world Y in [-0.5, +0.5].
	// Background blue wall at z = 4.0 m everywhere.
	for (uint32_t y = 0; y < h; ++y) {
		float v = (float(y) + 0.5f) / float(h);
		float ty = 1.0f - 2.0f * v; // +1 top, -1 bottom
		for (uint32_t x = 0; x < w; ++x) {
			float u = (float(x) + 0.5f) / float(w);
			float tx = -1.0f + 2.0f * u; // -1 left, +1 right

			// Ray from (eye_x, 0, 0) in direction (tx, ty, -1) hits z = -1.0 at:
			float wx = eye_x + tx * 1.0f;
			float wy = ty * 1.0f;
			bool hit_card = (wx >= -0.25f && wx <= 0.25f && wy >= -0.50f && wy <= 0.50f);

			size_t idx = size_t(y) * w + x;
			if (hit_card) {
				out_rgba[idx * 4 + 0] = 235;
				out_rgba[idx * 4 + 1] = 25;
				out_rgba[idx * 4 + 2] = 25;
				out_rgba[idx * 4 + 3] = 255;
				out_depth[idx] = encode_window_depth(1.0f, near_z, far_z);
			} else {
				out_rgba[idx * 4 + 0] = 25;
				out_rgba[idx * 4 + 1] = 50;
				out_rgba[idx * 4 + 2] = 235;
				out_rgba[idx * 4 + 3] = 255;
				out_depth[idx] = encode_window_depth(4.0f, near_z, far_z);
			}
		}
	}
}

static void
unpack_pixel(const uint8_t *buf, VkFormat fmt, size_t idx, float out_rgb[3])
{
	if (fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
		uint32_t v = 0;
		std::memcpy(&v, buf + idx * 4, 4);
		out_rgb[0] = float(v & 0x3FFu) / 1023.0f;
		out_rgb[1] = float((v >> 10) & 0x3FFu) / 1023.0f;
		out_rgb[2] = float((v >> 20) & 0x3FFu) / 1023.0f;
	} else {
		// RGBA16F fallback: approximate unpack for [0, 1] values.
		const uint16_t *h = reinterpret_cast<const uint16_t *>(buf) + idx * 4;
		for (int c = 0; c < 3; ++c) {
			uint16_t bits = h[c];
			uint32_t exp = (bits >> 10) & 0x1Fu;
			uint32_t frac = bits & 0x3FFu;
			if (exp == 0) {
				out_rgb[c] = 0.0f;
			} else {
				out_rgb[c] = ldexpf(1.0f + float(frac) / 1024.0f, int(exp) - 15);
			}
		}
	}
}

} // namespace

TEST_CASE("Depth mesh reprojection lazy activation and opposite-eye disocclusion recovery", "[render_depth_mesh][gpu]")
{
	// Enable depth mesh for this test process.
	setenv("XRT_COMPOSITOR_DEPTH_MESH", "1", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_DECIMATION", "1", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_MIN_TRANSLATION_MM", "2.0", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_OPPOSITE_EYE", "1", 1);

	Fixture f;
	f.init(128, 128);
	auto &vk = f.vk();

	render_shaders shaders{};
	REQUIRE(render_shaders_load(&shaders, &vk));

	render_resources r{};
	r.vk = &vk;
	r.shaders = &shaders;
	r.view_count = 2;

	VkSampler linear_sampler{};
	VkSampler nearest_sampler{};
	REQUIRE(vk_create_sampler(&vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &linear_sampler) == VK_SUCCESS);
	REQUIRE(vk_create_sampler_with_filter(&vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_FILTER_NEAREST,
	                                      &nearest_sampler) == VK_SUCCESS);

	const uint32_t W = 128, H = 128;
	const float near_z = 0.1f, far_z = 100.0f;
	const float eye_x[2] = {-0.032f, +0.032f};

	std::array<Image, 2> color_imgs{}, depth_imgs{};
	for (uint32_t i = 0; i < 2; ++i) {
		std::vector<uint8_t> rgba;
		std::vector<float> depth;
		render_synthetic_eye(W, H, eye_x[i], near_z, far_z, rgba, depth);
		f.create_image(color_imgs[i], {W, H}, VK_FORMAT_R8G8B8A8_UNORM, rgba.data(), rgba.size());
		f.create_image(depth_imgs[i], {W, H}, VK_FORMAT_R32_SFLOAT, depth.data(),
		               depth.size() * sizeof(float));
	}

	const float fov_angle = 0.78539816339f; // 45 deg -> tan = 1.0
	render_depth_mesh_input in{};
	for (uint32_t i = 0; i < 2; ++i) {
		auto &e = in.eyes[i];
		e.color_sampler = linear_sampler;
		e.color_view = color_imgs[i].view;
		e.color_norm_rect = {0.0f, 0.0f, 1.0f, 1.0f};
		e.depth_sampler = nearest_sampler;
		e.depth_view = depth_imgs[i].view;
		e.depth_norm_rect = {0.0f, 0.0f, 1.0f, 1.0f};
		e.depth_data.min_depth = 0.0f;
		e.depth_data.max_depth = 1.0f;
		e.depth_data.near_z = near_z;
		e.depth_data.far_z = far_z;
		e.depth_extent = {W, H};
		e.src_pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
		e.src_pose.position = {eye_x[i], 0.0f, 0.0f};
		e.src_fov = {-fov_angle, fov_angle, fov_angle, -fov_angle};
		e.target_pose = e.src_pose;
		e.target_fov = e.src_fov;
		e.target_extent = {W, H};
	}

	// 1. Fresh frame with 0 mm translation must be skipped (lazy activation).
	VkImageView out_views[2] = {};
	{
		auto cmd = f.begin();
		bool ran = render_depth_mesh_run(&r, cmd, &in, out_views);
		REQUIRE_FALSE(ran);
		f.finish(cmd);
	}

	// 2. Reused frame (same depth_view + src_pose) with +10 cm rightward head translation:
	//    the red foreground card shifts left, opening a disocclusion on its right edge
	//    that the right eye (already at +3.2 cm) saw as blue background.
	in.eyes[0].target_pose.position.x = eye_x[0] + 0.10f;
	in.eyes[1].target_pose.position.x = eye_x[1] + 0.10f;

	{
		auto cmd = f.begin();
		bool ran = render_depth_mesh_run(&r, cmd, &in, out_views);
		REQUIRE(ran);
		REQUIRE(out_views[0] != VK_NULL_HANDLE);
		REQUIRE(out_views[1] != VK_NULL_HANDLE);
		f.finish(cmd);
	}

	// Read back eye 0 output image.
	VkImage out_img = render_depth_mesh_get_output_image(&r, 0);
	VkFormat out_fmt = render_depth_mesh_get_output_format(&r);
	REQUIRE(out_img != VK_NULL_HANDLE);
	const size_t bpp = (out_fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? 4 : 8;
	render_buffer rb{};
	REQUIRE(render_buffer_init(&vk, &rb, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_memory, size_t(W) * H * bpp) ==
	        VK_SUCCESS);
	{
		auto cmd = f.begin();
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = out_img;
		b.subresourceRange = color_range;
		vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
		                        nullptr, 0, nullptr, 1, &b);
		VkBufferImageCopy copy{};
		copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		copy.imageExtent = {W, H, 1};
		vk.vkCmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &copy);
		f.finish(cmd);
	}

	void *mapped = nullptr;
	REQUIRE(vk.vkMapMemory(vk.device, rb.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS);
	const auto *bytes = static_cast<const uint8_t *>(mapped);

	// In target eye 0 (x = +0.068 m), the foreground red card (world X in [-0.25, +0.25] at z=1)
	// projects to tx in [-0.318, +0.182], i.e. u in [0.341, 0.591] -> x in [44, 75].
	// In source eye 0 (x = -0.032 m), the red card covered u in [0.391, 0.641] -> x in [50, 82].
	// Therefore x in [77, 81] at y = 64 was RED in source eye 0, is DISOCCLUDED in target eye 0,
	// and MUST be BLUE (recovered from opposite eye / background), while x in [46, 73] MUST be RED!
	float rgb[3];
	unpack_pixel(bytes, out_fmt, size_t(64) * W + 58, rgb);
	INFO("Shifted foreground center rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
	CHECK(rgb[0] > 0.7f);
	CHECK(rgb[2] < 0.3f);

	// Newly revealed disocclusion region on right edge of card (x = 79, y = 64):
	unpack_pixel(bytes, out_fmt, size_t(64) * W + 79, rgb);
	INFO("Disoccluded right edge rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
	CHECK(rgb[2] > 0.7f);
	CHECK(rgb[0] < 0.3f);

	// 3. Large +30 cm rightward translation (far beyond the 6.4 cm opposite-eye baseline):
	//    the red foreground card shifts way left to u in [0.241, 0.491] -> x in [31, 63].
	//    The huge disocclusion at x = 75 (where the red card used to sit in BOTH eyes!)
	//    must be filled with BLUE background by the farthest-depth mip pyramid, never red!
	in.eyes[0].target_pose.position.x = eye_x[0] + 0.30f;
	in.eyes[1].target_pose.position.x = eye_x[1] + 0.30f;
	{
		auto cmd = f.begin();
		bool ran = render_depth_mesh_run(&r, cmd, &in, out_views);
		REQUIRE(ran);
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = out_img;
		b.subresourceRange = color_range;
		vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
		                        nullptr, 0, nullptr, 1, &b);
		VkBufferImageCopy copy{};
		copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		copy.imageExtent = {W, H, 1};
		vk.vkCmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &copy);
		f.finish(cmd);
	}
	unpack_pixel(bytes, out_fmt, size_t(64) * W + 47, rgb);
	INFO("Large-shift foreground center rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
	CHECK(rgb[0] > 0.7f);
	CHECK(rgb[2] < 0.3f);

	unpack_pixel(bytes, out_fmt, size_t(64) * W + 75, rgb);
	INFO("Large-shift disocclusion (was foreground in both eyes) rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2]
	                                                                   << ")");
	CHECK(rgb[2] > 0.7f);
	CHECK(rgb[0] < 0.3f);

	vk.vkUnmapMemory(vk.device, rb.memory);
	render_buffer_fini(&vk, &rb);
	render_depth_mesh_fini(&r);
	for (uint32_t i = 0; i < 2; ++i) {
		vk.vkDestroyImageView(vk.device, color_imgs[i].view, nullptr);
		vk.vkDestroyImage(vk.device, color_imgs[i].image, nullptr);
		vk.vkFreeMemory(vk.device, color_imgs[i].memory, nullptr);
		vk.vkDestroyImageView(vk.device, depth_imgs[i].view, nullptr);
		vk.vkDestroyImage(vk.device, depth_imgs[i].image, nullptr);
		vk.vkFreeMemory(vk.device, depth_imgs[i].memory, nullptr);
	}
	vk.vkDestroySampler(vk.device, linear_sampler, nullptr);
	vk.vkDestroySampler(vk.device, nearest_sampler, nullptr);
	render_shaders_fini(&shaders, &vk);
}

enum class DepthScenario
{
	Moving,
	Solid,
	Yaw,
	Benchmark,
	Detailed,
	Scroll,
};

static void
run_depth_asw(DepthScenario scenario)
{
	const bool detailed = scenario == DepthScenario::Detailed;
	const bool benchmark = detailed || scenario == DepthScenario::Benchmark;
	const bool yaw = scenario == DepthScenario::Yaw;
	const bool solid = scenario == DepthScenario::Solid;
	const bool scroll = scenario == DepthScenario::Scroll;
	setenv("XRT_COMPOSITOR_DEPTH_MESH", "1", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_DECIMATION", benchmark ? "2" : "1", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_MIN_TRANSLATION_MM", "2.0", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_OPPOSITE_EYE", "1", 1);
	setenv("XRT_COMPOSITOR_ASW_MOTION", "force", 1);
	struct AswEnvReset
	{
		~AswEnvReset() { unsetenv("XRT_COMPOSITOR_ASW_MOTION"); }
	} env_reset;

	Fixture f;
	f.init(128, 128);
	auto &vk = f.vk();

	render_shaders shaders{};
	REQUIRE(render_shaders_load(&shaders, &vk));

	render_resources r{};
	r.vk = &vk;
	r.shaders = &shaders;
	r.view_count = 2;

	VkSampler linear_sampler{};
	VkSampler nearest_sampler{};
	REQUIRE(vk_create_sampler(&vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &linear_sampler) == VK_SUCCESS);
	REQUIRE(vk_create_sampler_with_filter(&vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_FILTER_NEAREST,
	                                      &nearest_sampler) == VK_SUCCESS);

	const uint32_t W = benchmark ? 2800 : (scroll ? 256 : 128), H = benchmark ? 2856 : (scroll ? 256 : 128);
	const float near_z = 0.1f, far_z = 100.0f;
	const float eye_x[2] = {-0.032f, +0.032f};
	const float fov_angle = 0.78539816339f;

	const float angle = yaw ? 0.10f : 0.0f;
	auto make_frame = [&](float source_yaw, float card_x_min, float card_x_max, std::array<Image, 2> &c_imgs,
	                      std::array<Image, 2> &d_imgs) {
		for (uint32_t i = 0; i < 2; ++i) {
			std::vector<uint8_t> rgba(size_t(W) * H * 4);
			std::vector<float> depth(size_t(W) * H);
			for (uint32_t y = 0; y < H; ++y) {
				float ty = 1.0f - 2.0f * (float(y) + 0.5f) / float(H);
				for (uint32_t x = 0; x < W; ++x) {
					float tx = -1.0f + 2.0f * (float(x) + 0.5f) / float(W);
					float z = cosf(source_yaw) + tx * sinf(source_yaw);
					float wx1 = eye_x[i] + (tx * cosf(source_yaw) - sinf(source_yaw)) / z;
					float wy1 = ty / z;
					bool on_card =
					    (wx1 >= card_x_min && wx1 <= card_x_max && wy1 >= -0.35f && wy1 <= 0.35f);
					size_t idx = size_t(y) * W + x;
					if (on_card) {
						int cx = int(floorf((wx1 - card_x_min) * 20.0f));
						int cy = int(floorf((wy1 + 0.35f) * 20.0f));
						bool bright = solid || ((cx + cy) & 1) == 0;
						rgba[idx * 4 + 0] = 240;
						rgba[idx * 4 + 1] = bright ? 200 : 25;
						rgba[idx * 4 + 2] = 20;
						rgba[idx * 4 + 3] = 255;
						depth[idx] = (far_z * (1.0f - z * near_z)) / (1.0f * (far_z - near_z));
					} else {
						rgba[idx * 4 + 0] = 20;
						rgba[idx * 4 + 1] = 30;
						rgba[idx * 4 + 2] = 220;
						rgba[idx * 4 + 3] = 255;
						depth[idx] = (far_z * (5.0f - z * near_z)) / (5.0f * (far_z - near_z));
					}
				}
			}
			f.create_image(c_imgs[i], {W, H}, VK_FORMAT_R8G8B8A8_UNORM, rgba.data(), rgba.size());
			f.create_image(d_imgs[i], {W, H}, VK_FORMAT_R32_SFLOAT, depth.data(),
			               depth.size() * sizeof(float));
		}
	};

	// Textured room with objects moving at different speeds and depths, seen by a moving camera.
	const float camera_step = 0.01f;
	auto make_detailed_frame = [&](float frame, std::array<Image, 2> &c_imgs, std::array<Image, 2> &d_imgs) {
		auto noise = [](float u, float v) {
			auto hash = [](int x, int y) {
				uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u;
				h = (h ^ (h >> 13)) * 1274126177u;
				return float((h ^ (h >> 16)) & 255u) / 255.0f;
			};
			int x = int(floorf(u)), y = int(floorf(v));
			float fx = u - floorf(u), fy = v - floorf(v);
			float a = hash(x, y) * (1 - fx) + hash(x + 1, y) * fx;
			float b = hash(x, y + 1) * (1 - fx) + hash(x + 1, y + 1) * fx;
			return a * (1 - fy) + b * fy;
		};
		for (uint32_t i = 0; i < 2; ++i) {
			std::vector<uint8_t> rgba(size_t(W) * H * 4);
			std::vector<float> depth(size_t(W) * H);
			const float cam_x = eye_x[i] + camera_step * frame;
			for (uint32_t y = 0; y < H; ++y) {
				float ty = 1.0f - 2.0f * (float(y) + 0.5f) / float(H);
				for (uint32_t x = 0; x < W; ++x) {
					float tx = -1.0f + 2.0f * (float(x) + 0.5f) / float(W);
					float z = 5.0f;
					if (ty < 0.0f && -1.5f / ty < z)
						z = -1.5f / ty;
					float u = cam_x + tx * z, v = z < 5.0f ? z : ty * z;
					float hue = 0.2f;
					for (int o = 0; o < 6; ++o) {
						float oz = 1.0f + 0.4f * float(o);
						float speed = (o & 1 ? -1.0f : 1.0f) * (0.01f + 0.01f * float(o));
						float ox = -1.0f + 0.4f * float(o) + speed * frame;
						float oy = -0.5f + 0.2f * float(o);
						float wx = cam_x + tx * oz - ox, wy = ty * oz - oy;
						if (oz < z && wx * wx + wy * wy < 0.05f) {
							z = oz, u = wx + float(o), v = wy, hue = 0.4f + 0.1f * float(o);
						}
					}
					float n =
					    0.6f * noise(u * 12.0f, v * 12.0f) + 0.4f * noise(u * 60.0f, v * 60.0f);
					size_t idx = size_t(y) * W + x;
					rgba[idx * 4 + 0] = uint8_t(255.0f * n * hue);
					rgba[idx * 4 + 1] = uint8_t(255.0f * n);
					rgba[idx * 4 + 2] = uint8_t(255.0f * n * (1.0f - hue));
					rgba[idx * 4 + 3] = 255;
					depth[idx] = (far_z * (z - near_z)) / (z * (far_z - near_z));
				}
			}
			f.create_image(c_imgs[i], {W, H}, VK_FORMAT_R8G8B8A8_UNORM, rgba.data(), rgba.size());
			f.create_image(d_imgs[i], {W, H}, VK_FORMAT_R32_SFLOAT, depth.data(),
			               depth.size() * sizeof(float));
		}
	};

	// Posts in front of a wall, all scrolling past, behind a menu which stays with the player.
	auto scroll_texel = [&](float frame, float cam_x, float tx, float ty, float &z) {
		const float world_x = cam_x + 0.3f * frame;
		auto pattern = [](float u, float v) {
			return 0.45f + 0.2f * sinf(u * 9.0f + 2.0f * sinf(v * 4.0f)) + 0.2f * sinf(v * 7.0f + u * 3.1f);
		};
		z = 0.7f;
		if (fabsf(cam_x + tx * z + 0.3f) < 0.15f && fabsf(ty * z - 0.2f) < 0.15f) {
			return fmodf(ty * z * 20.0f + 20.0f, 1.0f) < 0.5f ? 0.95f : 0.1f;
		}
		z = 2.0f;
		const float post = (world_x + tx * z) / 0.8f;
		if (fabsf(post - roundf(post)) < 0.2f) {
			return pattern(post * 2.0f, ty * z);
		}
		z = 5.0f;
		return pattern(world_x + tx * z, ty * z + 1.0f);
	};
	auto make_scroll_frame = [&](float frame, std::array<Image, 2> &c_imgs, std::array<Image, 2> &d_imgs) {
		for (uint32_t i = 0; i < 2; ++i) {
			std::vector<uint8_t> rgba(size_t(W) * H * 4, 255);
			std::vector<float> depth(size_t(W) * H);
			for (uint32_t idx = 0; idx < W * H; ++idx) {
				float tx = -1.0f + 2.0f * (float(idx % W) + 0.5f) / float(W);
				float ty = 1.0f - 2.0f * (float(idx / W) + 0.5f) / float(H);
				float z;
				float c = scroll_texel(frame, eye_x[i], tx, ty, z);
				rgba[idx * 4 + 0] = rgba[idx * 4 + 1] = rgba[idx * 4 + 2] = uint8_t(255.0f * c);
				depth[idx] = (far_z * (z - near_z)) / (z * (far_z - near_z));
			}
			f.create_image(c_imgs[i], {W, H}, VK_FORMAT_R8G8B8A8_UNORM, rgba.data(), rgba.size());
			f.create_image(d_imgs[i], {W, H}, VK_FORMAT_R32_SFLOAT, depth.data(),
			               depth.size() * sizeof(float));
		}
	};

	std::array<Image, 2> f1_color{}, f1_depth{}, f2_color{}, f2_depth{};
	// Frame 1: card at [-0.30, +0.10]; Frame 2: card moved right +0.08 to [-0.22, +0.18].
	if (detailed) {
		make_detailed_frame(0, f1_color, f1_depth);
		make_detailed_frame(1, f2_color, f2_depth);
	} else if (scroll) {
		make_scroll_frame(0, f1_color, f1_depth);
		make_scroll_frame(1, f2_color, f2_depth);
	} else {
		make_frame(-angle, yaw ? -0.22f : -0.30f, yaw ? +0.18f : +0.10f, f1_color, f1_depth);
		make_frame(0.0f, -0.22f, +0.18f, f2_color, f2_depth);
	}

	auto make_input = [&](const std::array<Image, 2> &c, const std::array<Image, 2> &d, float alpha) {
		render_depth_mesh_input in{};
		in.extrapolate_scale = alpha;
		for (uint32_t i = 0; i < 2; ++i) {
			auto &e = in.eyes[i];
			e.color_sampler = linear_sampler;
			e.color_view = c[i].view;
			e.color_norm_rect = {0.0f, 0.0f, 1.0f, 1.0f};
			e.depth_sampler = nearest_sampler;
			e.depth_view = d[i].view;
			e.depth_norm_rect = {0.0f, 0.0f, 1.0f, 1.0f};
			e.depth_data.min_depth = 0.0f;
			e.depth_data.max_depth = 1.0f;
			e.depth_data.near_z = near_z;
			e.depth_data.far_z = far_z;
			e.depth_extent = {W, H};
			e.src_pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
			e.src_pose.position = {eye_x[i], 0.0f, 0.0f};
			e.src_fov = {-fov_angle, fov_angle, fov_angle, -fov_angle};
			e.target_pose = e.src_pose;
			e.target_fov = e.src_fov;
			e.target_extent = benchmark ? VkExtent2D{2000, 2040} : VkExtent2D{W, H};
		}
		return in;
	};

	VkImageView out_views[2] = {};
	if (benchmark) {
		std::array<std::vector<double>, 2> times;
		for (int n = 1; n <= 90; ++n) {
			auto in = n % 2 ? make_input(f1_color, f1_depth, 0) : make_input(f2_color, f2_depth, 0);
			for (int i = 0; detailed && i < 2; ++i) {
				in.eyes[i].src_pose.position.x += n % 2 ? 0.0f : camera_step;
				in.eyes[i].target_pose.position.x += n % 2 ? 0.0f : 1.5f * camera_step;
			}
			in.source_display_ns = n * 22222222LL;
			for (int repeat : {0, 1}) {
				in.target_display_ns = in.source_display_ns + repeat * 11111111LL;
				auto start = std::chrono::steady_clock::now();
				auto cmd = f.begin();
				const bool drawn = render_depth_mesh_run(&r, cmd, &in, out_views);
				REQUIRE((detailed || drawn == (repeat != 0)));
				f.finish(cmd);
				auto elapsed = std::chrono::steady_clock::now() - start;
				if (n > 60) times[repeat].push_back(std::chrono::duration<double, std::milli>(elapsed).count());
			}
		}
		for (int repeat : {0, 1}) {
			auto &samples = times[repeat];
			std::sort(samples.begin(), samples.end());
			std::printf("Stereo depth%s %ux%u %s wall median %.3f ms, p95 %.3f ms\n",
			            detailed ? " detailed" : "", W, H, repeat ? "repeat" : "fresh",
			            (samples[14] + samples[15]) / 2, samples[28]);
		}
	} else {
		{
			auto in1 = make_input(f1_color, f1_depth, 0.0f);
			for (auto &eye : in1.eyes) {
				eye.src_pose.orientation = {0, -sinf(angle / 2), 0, cosf(angle / 2)};
			}
			auto cmd = f.begin();
			REQUIRE_FALSE(render_depth_mesh_run(&r, cmd, &in1, out_views));
			f.finish(cmd);
		}
		{
			auto in2 = make_input(f2_color, f2_depth, 0.0f);
			auto cmd = f.begin();
			REQUIRE_FALSE(render_depth_mesh_run(&r, cmd, &in2, out_views));
			f.finish(cmd);
		}
		{
			auto in3 = make_input(f2_color, f2_depth, solid || scroll ? 0.5f : 1.0f);
			for (auto &eye : in3.eyes) {
				eye.target_pose.orientation = {0, sinf(angle / 2), 0, cosf(angle / 2)};
			}
			auto cmd = f.begin();
			REQUIRE(render_depth_mesh_run(&r, cmd, &in3, out_views));
			f.finish(cmd);
		}

		VkImage out_img = render_depth_mesh_get_output_image(&r, 0);
		VkFormat out_fmt = render_depth_mesh_get_output_format(&r);
		const size_t bpp = (out_fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? 4 : 8;
		render_buffer rb{};
		REQUIRE(render_buffer_init(&vk, &rb, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_memory, size_t(W) * H * bpp) ==
		        VK_SUCCESS);
		{
			auto cmd = f.begin();
			VkImageMemoryBarrier b{};
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = out_img;
			b.subresourceRange = color_range;
			vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
			                        nullptr, 0, nullptr, 1, &b);
			VkBufferImageCopy copy{};
			copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			copy.imageExtent = {W, H, 1};
			vk.vkCmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &copy);
			f.finish(cmd);
		}

		void *mapped = nullptr;
		REQUIRE(vk.vkMapMemory(vk.device, rb.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS);
		const auto *bytes = static_cast<const uint8_t *>(mapped);

		if (scroll) {
			// Compare the first eye with the true picture, half a frame further on.
			double error[2] = {}, repeat_error = 0.0; // [world, menu]
			int count[2] = {};
			for (int y = 16; y < int(H) - 16; ++y) {
				for (int x = 16; x < int(W) - 16; ++x) {
					float tx = -1.0f + 2.0f * (float(x) + 0.5f) / float(W);
					float ty = 1.0f - 2.0f * (float(y) + 0.5f) / float(H);
					float z, z_repeat, rgb[3];
					float truth = scroll_texel(1.5f, eye_x[0], tx, ty, z);
					float repeated = scroll_texel(1.0f, eye_x[0], tx, ty, z_repeat);
					unpack_pixel(bytes, out_fmt, size_t(y) * W + x, rgb);
					const int menu = z < 1.0f;
					error[menu] += fabsf(rgb[1] - truth);
					count[menu]++;
					repeat_error += menu ? 0.0f : fabsf(repeated - truth);
				}
			}
			CAPTURE(error[0] / count[0], error[1] / count[1], repeat_error / count[0]);
			CHECK(error[0] < 0.2 * repeat_error);
			CHECK(error[1] / count[1] < 0.004);
			vk.vkUnmapMemory(vk.device, rb.memory);
			render_buffer_fini(&vk, &rb);
		} else {
			// The right edge moves from x=77.6 to 80.1 at half scale or 82.7 at full scale.
			const int edge = solid ? 78 : 80;
			float rgb[3];
			unpack_pixel(bytes, out_fmt, size_t(64) * W + edge, rgb);
			INFO("Extrapolated leading edge (x=" << edge << ", y=64) rgb=(" << rgb[0] << "," << rgb[1]
			                                     << "," << rgb[2] << ")");
			CHECK(rgb[0] > 0.6f);
			CHECK(rgb[2] < 0.3f);

			// Check coverage across the face, including the region swept by the leading edge.
			int holes = 0;
			for (int y = 46; y < 82; ++y) {
				for (int x = 61; x <= edge; ++x) {
					unpack_pixel(bytes, out_fmt, size_t(y) * W + x, rgb);
					holes += rgb[0] < 0.5f;
				}
			}
			CAPTURE(yaw);
			CHECK(holes == 0);

			if (yaw) {
				// A fixed card's right edge moves from x=77.6 to x=84.4 under +0.1 rad yaw.
				for (int x : {83, 85}) {
					unpack_pixel(bytes, out_fmt, size_t(64) * W + x, rgb);
					CHECK((rgb[0] > rgb[2]) == (x == 83));
				}
			}

			// Static background far from the card must remain pure BLUE.
			unpack_pixel(bytes, out_fmt, size_t(64) * W + 16, rgb);
			INFO("Static background (x=16, y=64) rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
			CHECK(rgb[2] > 0.7f);
			CHECK(rgb[0] < 0.3f);

			vk.vkUnmapMemory(vk.device, rb.memory);
			render_buffer_fini(&vk, &rb);
		}
	}
	render_depth_mesh_fini(&r);
	for (uint32_t i = 0; i < 2; ++i) {
		for (Image *img : {&f1_color[i], &f1_depth[i], &f2_color[i], &f2_depth[i]}) {
			vk.vkDestroyImageView(vk.device, img->view, nullptr);
			vk.vkDestroyImage(vk.device, img->image, nullptr);
			vk.vkFreeMemory(vk.device, img->memory, nullptr);
		}
	}
	vk.vkDestroySampler(vk.device, linear_sampler, nullptr);
	vk.vkDestroySampler(vk.device, nearest_sampler, nullptr);
	render_shaders_fini(&shaders, &vk);
}

TEST_CASE("Depth mesh ASW residual motion extrapolates moving foreground object", "[render_depth_mesh][asw_motion][gpu]")
{
	run_depth_asw(DepthScenario::Moving);
}

TEST_CASE("Depth ASW keeps a solid moving face intact at half scale", "[render_depth_mesh][asw_motion][gpu]")
{
	run_depth_asw(DepthScenario::Solid);
}

TEST_CASE("Depth ASW keeps a stationary card fixed in world space during yaw", "[render_depth_mesh][asw_motion][gpu]")
{
	run_depth_asw(DepthScenario::Yaw);
}

TEST_CASE("Stereo depth ASW at PS VR2 resolution", "[.asw_depth_benchmark][gpu]")
{
	run_depth_asw(DepthScenario::Benchmark);
}

TEST_CASE("Depth mesh ASW moves a scrolling world as one and leaves a menu still",
          "[render_depth_mesh][asw_motion][gpu]")
{
	run_depth_asw(DepthScenario::Scroll);
}

TEST_CASE("Stereo depth ASW in a detailed moving scene", "[.asw_depth_benchmark][gpu]")
{
	run_depth_asw(DepthScenario::Detailed);
}

static void
run_color_asw(bool benchmark)
{
	setenv("XRT_COMPOSITOR_ASW_MOTION", "force", 1);
	struct AswEnvReset
	{
		~AswEnvReset() { unsetenv("XRT_COMPOSITOR_ASW_MOTION"); }
	} env_reset;

	Fixture f;
	f.init(128, 128);
	auto &vk = f.vk();

	render_shaders shaders{};
	REQUIRE(render_shaders_load(&shaders, &vk));

	render_resources r{};
	r.vk = &vk;
	r.shaders = &shaders;
	r.view_count = 2;

	VkSampler linear_sampler{};
	REQUIRE(vk_create_sampler(&vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &linear_sampler) == VK_SUCCESS);

	const uint32_t W = benchmark ? 2000 : 128, H = benchmark ? 2040 : 128;
	const float eye_x[2] = {-0.032f, +0.032f};
	const float fov_angle = 0.78539816339f;

	auto make_color_frame = [&](float card_x_min, float card_x_max, std::array<Image, 2> &c_imgs) {
		for (uint32_t i = 0; i < 2; ++i) {
			std::vector<uint8_t> rgba(size_t(W) * H * 4);
			for (uint32_t y = 0; y < H; ++y) {
				float ty = 1.0f - 2.0f * (float(y) + 0.5f) / float(H);
				for (uint32_t x = 0; x < W; ++x) {
					float tx = -1.0f + 2.0f * (float(x) + 0.5f) / float(W);
					float wx1 = eye_x[i] + tx * 1.0f;
					float wy1 = ty * 1.0f;
					bool on_card =
					    (wx1 >= card_x_min && wx1 <= card_x_max && wy1 >= -0.35f && wy1 <= 0.35f);
					size_t idx = size_t(y) * W + x;
					if (on_card) {
						int cx = int(floorf((wx1 - card_x_min) * 20.0f));
						int cy = int(floorf((wy1 + 0.35f) * 20.0f));
						bool bright = ((cx + cy) & 1) == 0;
						rgba[idx * 4 + 0] = 240;
						rgba[idx * 4 + 1] = bright ? 200 : 25;
						rgba[idx * 4 + 2] = 20;
						rgba[idx * 4 + 3] = 255;
					} else {
						rgba[idx * 4 + 0] = 20;
						rgba[idx * 4 + 1] = 30;
						rgba[idx * 4 + 2] = 220;
						rgba[idx * 4 + 3] = 255;
					}
				}
			}
			f.create_image(c_imgs[i], {W, H}, VK_FORMAT_R8G8B8A8_UNORM, rgba.data(), rgba.size());
		}
	};

	std::array<Image, 2> f1_color{}, f2_color{};
	make_color_frame(-0.30f, +0.10f, f1_color);
	make_color_frame(-0.22f, +0.18f, f2_color);

	auto make_input = [&](const std::array<Image, 2> &c, float alpha) {
		render_depth_mesh_input in{};
		in.extrapolate_scale = alpha;
		for (uint32_t i = 0; i < 2; ++i) {
			auto &e = in.eyes[i];
			e.color_sampler = linear_sampler;
			e.color_view = c[i].view;
			e.color_norm_rect = {0.0f, 0.0f, 1.0f, 1.0f};
			e.depth_view = VK_NULL_HANDLE;
			e.src_pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
			e.src_pose.position = {eye_x[i], 0.0f, 0.0f};
			e.src_fov = {-fov_angle, fov_angle, fov_angle, -fov_angle};
			e.target_pose = e.src_pose;
			e.target_fov = e.src_fov;
			e.target_extent = {W, H};
		}
		return in;
	};

	VkImageView out_views[2] = {};
	auto submit = [&](const std::array<Image, 2> &images, int64_t source, int64_t target, bool expect_warp) {
		auto in = make_input(images, 0.0f);
		in.source_display_ns = source;
		in.target_display_ns = target;
		auto cmd = f.begin();
		if (r.gpu_pass_timing) {
			vk.vkCmdResetQueryPool(cmd, r.query_pool, 0, 9);
			for (unsigned q : {2u, 3u, 4u}) {
				vk.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.query_pool, q);
			}
		}
		REQUIRE(render_depth_mesh_run(&r, cmd, &in, out_views) == expect_warp);
		if (r.gpu_pass_timing) {
			vk.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.query_pool, 5);
		}
		f.finish(cmd);
	};

	if (benchmark) {
		REQUIRE(f.queries != VK_NULL_HANDLE);
		VkQueryPoolCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		info.queryType = VK_QUERY_TYPE_TIMESTAMP;
		info.queryCount = 9;
		REQUIRE(vk.vkCreateQueryPool(vk.device, &info, nullptr, &r.query_pool) == VK_SUCCESS);
		// Compare complete serial submissions with and without the profiling work.
		// A pass timestamp alone cannot tell us how much the queries themselves cost.
		for (bool instrument : {false, true}) {
			r.gpu_pass_timing = instrument;
			std::vector<uint64_t> fresh, repeated, ingest, warp;
			constexpr int64_t refresh = 11111111;
			constexpr int warmup = 60;
			for (int frame = 1; frame <= warmup + 30; ++frame) {
				const auto &images = frame % 2 ? f1_color : f2_color;
				const int64_t source = 2 * frame * refresh;
				for (bool repeat : {false, true}) {
					const auto start = std::chrono::steady_clock::now();
					submit(images, source, source + (repeat ? refresh : 0), repeat && frame > 1);
					const auto elapsed = std::chrono::steady_clock::now() - start;
					if (frame <= warmup) continue;
					(repeat ? repeated : fresh).push_back(
					    std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
					if (instrument) {
						REQUIRE(r.gpu_mesh_mode == 2);
						REQUIRE(r.gpu_mesh_reused == repeat);
						uint64_t composition, distortion, ingest_ns, warp_ns;
						REQUIRE(render_resources_get_pass_durations(
						    &r, &composition, &distortion, &ingest_ns, &warp_ns));
						(repeat ? warp : ingest).push_back(repeat ? warp_ns : ingest_ns);
					}
				}
			}
			auto report = [&](const char *name, std::vector<uint64_t> &samples) {
				std::sort(samples.begin(), samples.end());
				std::printf("Stereo %ux%u per eye %s (queries %s, 30 samples) median %.3f ms, p95 %.3f ms\n",
				            W, H, name, instrument ? "on" : "off",
				            (samples[14] + samples[15]) / 2e6, samples[28] / 1e6);
			};
			report("fresh wall", fresh);
			report("repeat wall", repeated);
			if (instrument) {
				report("GPU ingest/flow", ingest);
				report("GPU warp", warp);
			}
		}
		vk.vkDestroyQueryPool(vk.device, r.query_pool, nullptr);
	} else {
		// A full source interval of extrapolation, independent of host scheduling.
		submit(f1_color, 20000000, 20000000, false);
		submit(f2_color, 40000000, 40000000, false);
		submit(f2_color, 40000000, 60000000, true);

		VkImage out_img = render_depth_mesh_get_output_image(&r, 0);
		VkFormat out_fmt = render_depth_mesh_get_output_format(&r);
		const size_t bpp = (out_fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? 4 : 8;
		render_buffer rb{};
		REQUIRE(render_buffer_init(&vk, &rb, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_memory, size_t(W) * H * bpp) ==
		        VK_SUCCESS);
		{
			auto cmd = f.begin();
			VkImageMemoryBarrier b{};
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = out_img;
			b.subresourceRange = color_range;
			vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
			                        nullptr, 0, nullptr, 1, &b);
			VkBufferImageCopy copy{};
			copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			copy.imageExtent = {W, H, 1};
			vk.vkCmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &copy);
			f.finish(cmd);
		}

		void *mapped = nullptr;
		REQUIRE(vk.vkMapMemory(vk.device, rb.memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS);
		const auto *bytes = static_cast<const uint8_t *>(mapped);

		float rgb[3];
		unpack_pixel(bytes, out_fmt, size_t(64) * W + 80, rgb);
		INFO("Color-only ASW leading edge (x=80, y=64) rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
		CHECK(rgb[0] > 0.6f);
		CHECK(rgb[2] < 0.3f);

		unpack_pixel(bytes, out_fmt, size_t(64) * W + 16, rgb);
		INFO("Color-only ASW static bg (x=16, y=64) rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
		CHECK(rgb[2] > 0.7f);
		CHECK(rgb[0] < 0.3f);

		vk.vkUnmapMemory(vk.device, rb.memory);
		render_buffer_fini(&vk, &rb);

		// New content can reuse the same views and pose. A pause must discard old motion.
		submit(f2_color, 60000000, 60000000, false);
		submit(f2_color, 60000000, 70000000, true);
		submit(f2_color, 60000000, 200000000, false);
		submit(f2_color, 300000000, 300000000, false);
		submit(f2_color, 300000000, 310000000, false);
	}
	render_depth_mesh_fini(&r);
	for (uint32_t i = 0; i < 2; ++i) {
		for (Image *img : {&f1_color[i], &f2_color[i]}) {
			vk.vkDestroyImageView(vk.device, img->view, nullptr);
			vk.vkDestroyImage(vk.device, img->image, nullptr);
			vk.vkFreeMemory(vk.device, img->memory, nullptr);
		}
	}
	vk.vkDestroySampler(vk.device, linear_sampler, nullptr);
	render_shaders_fini(&shaders, &vk);
}

TEST_CASE("Color-only ASW 1.0 extrapolates moving foreground without depth", "[render_depth_mesh][asw_color][gpu]")
{
	run_color_asw(false);
}

TEST_CASE("Stereo color ASW pass timings at PS VR2 resolution", "[.asw_benchmark][gpu]")
{
	run_color_asw(true);
}
