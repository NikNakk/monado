// Copyright 2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  b_sink_bridge, b_frame_source and b_imu_source tests.
 * @author Jakob Bornecrantz <tbornecrantz@nvidia.com>
 */

#include "b_frame_source.h"
#include "b_imu_source.h"
#include "b_sink_bridge.h"

#include "catch_amalgamated.hpp"


namespace {

struct CountingFrameSink
{
	xrt_frame_sink base = {};
	int count = 0;

	CountingFrameSink()
	{
		base.push_frame = [](xrt_frame_sink *xs, xrt_frame *) {
			reinterpret_cast<CountingFrameSink *>(xs)->count++;
		};
	}
};

struct CountingImuSink
{
	xrt_imu_sink base = {};
	int count = 0;
	xrt_imu_sample last = {};

	CountingImuSink()
	{
		base.push_imu = [](xrt_imu_sink *xs, xrt_imu_sample *sample) {
			auto *self = reinterpret_cast<CountingImuSink *>(xs);
			self->count++;
			self->last = *sample;
		};
	}
};

struct CountingTimingSink
{
	t_timing_event_sink base = {};
	int count = 0;

	CountingTimingSink()
	{
		base.push_timing_event = [](t_timing_event_sink *sink, const t_timing_event *) {
			reinterpret_cast<CountingTimingSink *>(sink)->count++;
		};
	}
};

void
push(xrt_frame_sink *xs)
{
	xrt_frame xf = {};
	xrt_sink_push_frame(xs, &xf);
}

void
push(xrt_imu_sink *xs, xrt_imu_sample sample = {})
{
	xrt_sink_push_imu(xs, &sample);
}

xrt_imu_sample
make_imu_sample()
{
	xrt_imu_sample sample = {};
	sample.timestamp_ns = 123456789;
	sample.accel_m_s2 = {1.25, -2.5, 9.81};
	sample.gyro_rad_secs = {0.1, -0.2, 0.3};
	return sample;
}

void
check_imu_sample(const xrt_imu_sample &actual, const xrt_imu_sample &expected)
{
	CHECK(actual.timestamp_ns == expected.timestamp_ns);
	CHECK(actual.accel_m_s2.x == expected.accel_m_s2.x);
	CHECK(actual.accel_m_s2.y == expected.accel_m_s2.y);
	CHECK(actual.accel_m_s2.z == expected.accel_m_s2.z);
	CHECK(actual.gyro_rad_secs.x == expected.gyro_rad_secs.x);
	CHECK(actual.gyro_rad_secs.y == expected.gyro_rad_secs.y);
	CHECK(actual.gyro_rad_secs.z == expected.gyro_rad_secs.z);
}

//! Pushes a frame and/or IMU sample when broken apart.
struct ProducerNode
{
	xrt_frame_node node = {};
	xrt_frame_sink *sink = nullptr;
	xrt_imu_sink *imu_sink = nullptr;
	bool pushed = false;

	ProducerNode()
	{
		node.break_apart = [](xrt_frame_node *node) {
			ProducerNode *p = reinterpret_cast<ProducerNode *>(node);
			if (p->sink != nullptr) {
				push(p->sink);
			}
			if (p->imu_sink != nullptr) {
				push(p->imu_sink);
			}
			p->pushed = true;
		};
		node.destroy = [](xrt_frame_node *) {};
	}
};

void
push(t_timing_event_sink *sink)
{
	t_timing_event event = {};
	t_timing_event_sink_push_timing_event(sink, &event);
}

} // namespace


TEST_CASE("b_frame_source")
{
	xrt_frame_context xfctx = {};
	xrt_frame_sink *in = nullptr;
	xrt_frame_source *source = nullptr;
	REQUIRE(b_frame_source_create(&xfctx, &in, &source) == XRT_SUCCESS);

	CountingFrameSink a, b;
	CHECK(xrt_frame_source_add_sink(source, &a.base) == XRT_SUCCESS);
	CHECK(xrt_frame_source_add_sink(source, &b.base) == XRT_SUCCESS);
	push(in);
	CHECK(a.count == 1);
	CHECK(b.count == 1);

	xrt_frame_source_remove_sink(source, &a.base);
	push(in);
	CHECK(a.count == 1);
	CHECK(b.count == 2);

	xrt_frame_context_destroy_nodes(&xfctx);
}

TEST_CASE("b_imu_source")
{
	xrt_frame_context xfctx = {};

	// Added before the source so it's broken apart after it, like a producer that is still pushing.
	ProducerNode producer;
	xrt_frame_context_add(&xfctx, &producer.node);

	xrt_imu_sink *in = nullptr;
	xrt_imu_source *source = nullptr;
	REQUIRE(b_imu_source_create(&xfctx, &in, &source) == XRT_SUCCESS);
	producer.imu_sink = in;

	CountingImuSink sinks[16];
	size_t added = 0;
	xrt_result_t xret = XRT_SUCCESS;
	for (; added < sizeof(sinks) / sizeof(sinks[0]); added++) {
		xret = xrt_imu_source_add_sink(source, &sinks[added].base);
		if (xret != XRT_SUCCESS) {
			break;
		}
	}
	REQUIRE(added >= 1);
	CHECK(xret == XRT_ERROR_ALLOCATION);

	xrt_imu_sample sample = make_imu_sample();
	push(in, sample);
	for (size_t i = 0; i < added; i++) {
		CHECK(sinks[i].count == 1);
		check_imu_sample(sinks[i].last, sample);
	}

	// Removing an unknown sink is a no-op; removing sink 0 frees a slot.
	CountingImuSink extra;
	xrt_imu_source_remove_sink(source, &extra.base);
	xrt_imu_source_remove_sink(source, &sinks[0].base);
	push(in);
	CHECK(sinks[0].count == 1);
	for (size_t i = 1; i < added; i++) {
		CHECK(sinks[i].count == 2);
	}

	CHECK(xrt_imu_source_add_sink(source, &extra.base) == XRT_SUCCESS);
	push(in);
	CHECK(extra.count == 1);

	xrt_frame_context_destroy_nodes(&xfctx);
	CHECK(producer.pushed);
	CHECK(extra.count == 1);
	for (size_t i = 1; i < added; i++) {
		CHECK(sinks[i].count == 3);
	}
}

TEST_CASE("b_sink_bridge")
{
	xrt_frame_context send = {};
	xrt_frame_context recv = {};

	// Added before the bridge so it's broken apart after it, like a producer that is still pushing.
	ProducerNode producer;
	xrt_frame_context_add(&send, &producer.node);

	b_sink_bridge *bsb = nullptr;
	REQUIRE(b_sink_bridge_create(&send, &bsb) == XRT_SUCCESS);

	// Frame, IMU and timing sources are indexed separately, use different ones.
	xrt_frame_sink *frame_in = b_sink_bridge_get_frame_sink(bsb, 2);
	producer.sink = frame_in;
	xrt_imu_sink *imu_in = b_sink_bridge_get_imu_sink(bsb, 0);
	producer.imu_sink = imu_in;
	t_timing_event_sink *timing_in = b_sink_bridge_get_timing_sink(bsb, 1);
	CountingFrameSink frames;
	CountingImuSink imus;
	CountingTimingSink timings;

	// Nothing to add to before attach.
	CHECK(xrt_frame_source_add_sink(b_sink_bridge_get_frame_source(bsb, 2), &frames.base) != XRT_SUCCESS);
	CHECK(xrt_imu_source_add_sink(b_sink_bridge_get_imu_source(bsb, 0), &imus.base) != XRT_SUCCESS);
	CHECK(t_timing_event_source_add_sink(b_sink_bridge_get_timing_source(bsb, 1), &timings.base) != 0);
	push(frame_in);
	push(imu_in);

	REQUIRE(b_sink_bridge_attach(bsb, &recv) == XRT_SUCCESS);
	CHECK(b_sink_bridge_attach(bsb, &recv) != XRT_SUCCESS);
	CHECK(xrt_frame_source_add_sink(b_sink_bridge_get_frame_source(bsb, 2), &frames.base) == XRT_SUCCESS);
	CHECK(xrt_imu_source_add_sink(b_sink_bridge_get_imu_source(bsb, 0), &imus.base) == XRT_SUCCESS);
	CHECK(t_timing_event_source_add_sink(b_sink_bridge_get_timing_source(bsb, 1), &timings.base) == 0);

	xrt_imu_sample sample = make_imu_sample();
	push(frame_in);
	push(imu_in, sample);
	push(timing_in);
	push(b_sink_bridge_get_frame_sink(bsb, 1));  // Other frame source.
	push(b_sink_bridge_get_imu_sink(bsb, 1));    // Other IMU source.
	push(b_sink_bridge_get_timing_sink(bsb, 2)); // Other timing source.
	CHECK(frames.count == 1);
	CHECK(imus.count == 1);
	check_imu_sample(imus.last, sample);
	CHECK(timings.count == 1);

	SECTION("receiving context restarted")
	{
		xrt_frame_context_destroy_nodes(&recv);
		push(frame_in);
		push(imu_in);
		push(timing_in);
		CHECK(frames.count == 1);
		CHECK(imus.count == 1);
		CHECK(timings.count == 1);

		// Sinks were dropped with the old context.
		REQUIRE(b_sink_bridge_attach(bsb, &recv) == XRT_SUCCESS);
		push(frame_in);
		push(imu_in);
		CHECK(frames.count == 1);
		CHECK(imus.count == 1);

		CHECK(xrt_frame_source_add_sink(b_sink_bridge_get_frame_source(bsb, 2), &frames.base) == XRT_SUCCESS);
		CHECK(xrt_imu_source_add_sink(b_sink_bridge_get_imu_source(bsb, 0), &imus.base) == XRT_SUCCESS);
		push(frame_in);
		push(imu_in);
		CHECK(frames.count == 2);
		CHECK(imus.count == 2);

		xrt_imu_source_remove_sink(b_sink_bridge_get_imu_source(bsb, 0), &imus.base);
		push(imu_in);
		CHECK(imus.count == 2);

		xrt_frame_context_destroy_nodes(&recv);
		xrt_frame_context_destroy_nodes(&send);
	}

	SECTION("sending context destroyed first")
	{
		xrt_frame_context_destroy_nodes(&send);
		CHECK(producer.pushed);
		CHECK(frames.count == 1);
		CHECK(imus.count == 1);
		xrt_frame_context_destroy_nodes(&recv);
	}
}

TEST_CASE("b_sink_bridge every index")
{
	xrt_frame_context send = {};
	xrt_frame_context recv = {};
	b_sink_bridge *bsb = nullptr;
	REQUIRE(b_sink_bridge_create(&send, &bsb) == XRT_SUCCESS);
	REQUIRE(b_sink_bridge_attach(bsb, &recv) == XRT_SUCCESS);

	CountingFrameSink frames[B_SINK_BRIDGE_MAX_FRAME_SOURCES];
	for (uint32_t i = 0; i < B_SINK_BRIDGE_MAX_FRAME_SOURCES; i++) {
		CHECK(xrt_frame_source_add_sink(b_sink_bridge_get_frame_source(bsb, i), &frames[i].base) ==
		      XRT_SUCCESS);
		for (uint32_t k = 0; k <= i; k++) {
			push(b_sink_bridge_get_frame_sink(bsb, i));
		}
	}

	CountingImuSink imus[B_SINK_BRIDGE_MAX_IMU_SOURCES];
	for (uint32_t i = 0; i < B_SINK_BRIDGE_MAX_IMU_SOURCES; i++) {
		CHECK(xrt_imu_source_add_sink(b_sink_bridge_get_imu_source(bsb, i), &imus[i].base) == XRT_SUCCESS);
		for (uint32_t k = 0; k <= i; k++) {
			push(b_sink_bridge_get_imu_sink(bsb, i));
		}
	}

	CountingTimingSink timings[B_SINK_BRIDGE_MAX_TIMING_SOURCES];
	for (uint32_t i = 0; i < B_SINK_BRIDGE_MAX_TIMING_SOURCES; i++) {
		CHECK(t_timing_event_source_add_sink(b_sink_bridge_get_timing_source(bsb, i), &timings[i].base) == 0);
		for (uint32_t k = 0; k <= i; k++) {
			push(b_sink_bridge_get_timing_sink(bsb, i));
		}
	}

	for (uint32_t i = 0; i < B_SINK_BRIDGE_MAX_FRAME_SOURCES; i++) {
		CHECK(frames[i].count == int(i + 1));
	}
	for (uint32_t i = 0; i < B_SINK_BRIDGE_MAX_IMU_SOURCES; i++) {
		CHECK(imus[i].count == int(i + 1));
	}
	for (uint32_t i = 0; i < B_SINK_BRIDGE_MAX_TIMING_SOURCES; i++) {
		CHECK(timings[i].count == int(i + 1));
	}

	xrt_frame_context_destroy_nodes(&recv);
	xrt_frame_context_destroy_nodes(&send);
}

TEST_CASE("b_sink_bridge IMU fan-out and capacity")
{
	xrt_frame_context send = {};
	xrt_frame_context recv = {};
	b_sink_bridge *bsb = nullptr;
	REQUIRE(b_sink_bridge_create(&send, &bsb) == XRT_SUCCESS);
	REQUIRE(b_sink_bridge_attach(bsb, &recv) == XRT_SUCCESS);

	xrt_imu_sink *imu_in = b_sink_bridge_get_imu_sink(bsb, 0);
	xrt_imu_source *imu_src = b_sink_bridge_get_imu_source(bsb, 0);

	CountingImuSink sinks[B_SINK_BRIDGE_MAX_SINKS];
	for (size_t i = 0; i < B_SINK_BRIDGE_MAX_SINKS; i++) {
		CHECK(xrt_imu_source_add_sink(imu_src, &sinks[i].base) == XRT_SUCCESS);
	}
	CountingImuSink extra;
	CHECK(xrt_imu_source_add_sink(imu_src, &extra.base) == XRT_ERROR_ALLOCATION);

	xrt_imu_sample sample = make_imu_sample();
	push(imu_in, sample);
	for (size_t i = 0; i < B_SINK_BRIDGE_MAX_SINKS; i++) {
		CHECK(sinks[i].count == 1);
		check_imu_sample(sinks[i].last, sample);
	}
	CHECK(extra.count == 0);

	xrt_frame_context_destroy_nodes(&recv);
	xrt_frame_context_destroy_nodes(&send);
}

TEST_CASE("b_sink_bridge never attached")
{
	xrt_frame_context send = {};
	b_sink_bridge *bsb = nullptr;
	REQUIRE(b_sink_bridge_create(&send, &bsb) == XRT_SUCCESS);
	xrt_frame_context_destroy_nodes(&send);
}
