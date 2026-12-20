// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "render_compute_test_fixture.h"
#include "render/render_depth_mesh.h"
#include "render_shaders_interface.h"

#include <array>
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

TEST_CASE("Depth mesh ASW residual motion extrapolates moving foreground object", "[render_depth_mesh][asw_motion][gpu]")
{
	setenv("XRT_COMPOSITOR_DEPTH_MESH", "1", 1);
	setenv("XRT_COMPOSITOR_DEPTH_MESH_DECIMATION", "1", 1);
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

	const uint32_t W = 128, H = 128;
	const float near_z = 0.1f, far_z = 100.0f;
	const float eye_x[2] = {-0.032f, +0.032f};
	const float fov_angle = 0.78539816339f;

	auto make_frame = [&](float card_x_min, float card_x_max, std::array<Image, 2> &c_imgs,
	                      std::array<Image, 2> &d_imgs) {
		for (uint32_t i = 0; i < 2; ++i) {
			std::vector<uint8_t> rgba(size_t(W) * H * 4);
			std::vector<float> depth(size_t(W) * H);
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
						depth[idx] = (far_z * (1.0f - near_z)) / (1.0f * (far_z - near_z));
					} else {
						rgba[idx * 4 + 0] = 20;
						rgba[idx * 4 + 1] = 30;
						rgba[idx * 4 + 2] = 220;
						rgba[idx * 4 + 3] = 255;
						depth[idx] = (far_z * (5.0f - near_z)) / (5.0f * (far_z - near_z));
					}
				}
			}
			f.create_image(c_imgs[i], {W, H}, VK_FORMAT_R8G8B8A8_UNORM, rgba.data(), rgba.size());
			f.create_image(d_imgs[i], {W, H}, VK_FORMAT_R32_SFLOAT, depth.data(),
			               depth.size() * sizeof(float));
		}
	};

	std::array<Image, 2> f1_color{}, f1_depth{}, f2_color{}, f2_depth{};
	// Frame 1: card at [-0.30, +0.10]; Frame 2: card moved right +0.08 to [-0.22, +0.18].
	make_frame(-0.30f, +0.10f, f1_color, f1_depth);
	make_frame(-0.22f, +0.18f, f2_color, f2_depth);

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
			e.target_extent = {W, H};
		}
		return in;
	};

	VkImageView out_views[2] = {};
	{
		auto in1 = make_input(f1_color, f1_depth, 0.0f);
		auto cmd = f.begin();
		REQUIRE(render_depth_mesh_run(&r, cmd, &in1, out_views));
		f.finish(cmd);
	}
	{
		auto in2 = make_input(f2_color, f2_depth, 0.0f);
		auto cmd = f.begin();
		REQUIRE(render_depth_mesh_run(&r, cmd, &in2, out_views));
		f.finish(cmd);
	}
	{
		auto in3 = make_input(f2_color, f2_depth, 1.0f);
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

	// Frame 2 right edge (eye 0 at x=-0.032): wx=+0.18 -> u=0.606 -> x=77.5.
	// Extrapolated +0.08 -> wx=+0.26 -> u=0.646 -> x=82.7.
	// So x=80, y=64 (BLUE in Frame 2) must now be RED/YELLOW foreground!
	float rgb[3];
	unpack_pixel(bytes, out_fmt, size_t(64) * W + 80, rgb);
	INFO("Extrapolated leading edge (x=80, y=64) rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
	CHECK(rgb[0] > 0.6f);
	CHECK(rgb[2] < 0.3f);

	// Static background far from the card must remain pure BLUE.
	unpack_pixel(bytes, out_fmt, size_t(64) * W + 16, rgb);
	INFO("Static background (x=16, y=64) rgb=(" << rgb[0] << "," << rgb[1] << "," << rgb[2] << ")");
	CHECK(rgb[2] > 0.7f);
	CHECK(rgb[0] < 0.3f);

	vk.vkUnmapMemory(vk.device, rb.memory);
	render_buffer_fini(&vk, &rb);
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

TEST_CASE("Color-only ASW 1.0 extrapolates moving foreground without depth", "[render_depth_mesh][asw_color][gpu]")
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

	const uint32_t W = 128, H = 128;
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
	// Fresh frames in color-only ASW return false (direct distortion renders them untouched) while updating motion.
	{
		auto in1 = make_input(f1_color, 0.0f);
		auto cmd = f.begin();
		REQUIRE_FALSE(render_depth_mesh_run(&r, cmd, &in1, out_views));
		f.finish(cmd);
	}
	{
		auto in2 = make_input(f2_color, 0.0f);
		auto cmd = f.begin();
		REQUIRE_FALSE(render_depth_mesh_run(&r, cmd, &in2, out_views));
		f.finish(cmd);
	}
	// Reused Frame 3 with alpha = 1.0 returns true and outputs extrapolated color-only ASW!
	{
		auto in3 = make_input(f2_color, 1.0f);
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
