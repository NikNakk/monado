# Copyright 2020-2021, Collabora, Ltd.
# Copyright 2025-2026, NVIDIA CORPORATION.
# SPDX-License-Identifier: BSL-1.0

###
# Merge split protocol JSON files into single proto.json
file(GLOB PROTO_JSON_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shared/proto/*.json")

merge_json_files(
	OUTPUT
	"${CMAKE_CURRENT_BINARY_DIR}/proto.json"
	SOURCES
	${PROTO_JSON_FILES}
	IGNORE_SCHEMA
	)

###
# Generator

foreach(
	fn
	ipc_protocol_generated.h
	ipc_client_generated.h
	ipc_client_generated.c
	ipc_server_generated.h
	ipc_server_generated.c
	)
	add_custom_command(
		OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${fn}"
		COMMAND
			${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.py
			${CMAKE_CURRENT_BINARY_DIR}/proto.json "${CMAKE_CURRENT_BINARY_DIR}/${fn}"
		VERBATIM
		DEPENDS
			${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.py
			${CMAKE_CURRENT_SOURCE_DIR}/shared/ipcproto/common.py
			${CMAKE_CURRENT_BINARY_DIR}/proto.json
			${CMAKE_CURRENT_SOURCE_DIR}/shared/ipc_protocol_generated.h.template
		COMMENT "Generating ${fn} from protocol JSON description"
		)
endforeach()

# Generate IPC structures list in the build root
add_custom_command(
	OUTPUT "${CMAKE_BINARY_DIR}/ipc-structs.txt"
	COMMAND
		${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.py
		${CMAKE_CURRENT_BINARY_DIR}/proto.json "${CMAKE_BINARY_DIR}/ipc-structs.txt"
	VERBATIM
	DEPENDS
		${CMAKE_CURRENT_SOURCE_DIR}/shared/proto.py
		${CMAKE_CURRENT_SOURCE_DIR}/shared/ipcproto/common.py
		${CMAKE_CURRENT_BINARY_DIR}/proto.json
	COMMENT "Generating ipc-structs.txt from protocol JSON description"
	)

add_custom_target(ipc_structs_list ALL DEPENDS "${CMAKE_BINARY_DIR}/ipc-structs.txt")

set(IPC_COMMON_SOURCES
    ${CMAKE_CURRENT_BINARY_DIR}/ipc_protocol_generated.h
    shared/ipc_message_channel.h
    shared/ipc_shmem.c
    shared/ipc_shmem.h
    shared/ipc_utils.c
    shared/ipc_utils.h
	)

add_library(ipc_shared STATIC ${IPC_COMMON_SOURCES})
target_include_directories(
	ipc_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}
	)

if(WIN32)
	target_sources(ipc_shared PRIVATE shared/ipc_message_channel_windows.cpp)
	target_link_libraries(ipc_shared PRIVATE ws2_32 bcrypt)
else()
	target_sources(
		ipc_shared PRIVATE shared/ipc_message_channel_unix.c shared/ipc_socket_security.c
		)
endif()

if(APPLE)
	target_sources(ipc_shared PRIVATE shared/ipc_metal_xpc.h shared/ipc_metal_xpc.m)
	target_compile_options(ipc_shared PRIVATE -fblocks)
	target_link_libraries(ipc_shared PRIVATE "-framework Foundation" "-framework Metal")

	# Small standalone client ABI for external processes (notably Chromium's XR
	# and GPU processes). It deliberately exposes only opaque texture tokens and
	# void* Metal texture objects; all NSXPC/MTLSharedTextureHandle details stay
	# in Monado.
	add_library(
		monado_metal_xpc_client SHARED
		shared/ipc_metal_xpc.h shared/monado_metal_xpc_client.m
		shared/monado_metal_xpc_client.h
		)
	target_include_directories(
		monado_metal_xpc_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
					       ${CMAKE_CURRENT_BINARY_DIR}
		)
	target_compile_options(monado_metal_xpc_client PRIVATE -fblocks)
	target_link_libraries(
		monado_metal_xpc_client PRIVATE xrt-interfaces "-framework Foundation"
						"-framework Metal"
		)
	set_target_properties(
		monado_metal_xpc_client PROPERTIES OUTPUT_NAME monado_metal_xpc_client
		)
	install(TARGETS monado_metal_xpc_client LIBRARY DESTINATION lib)

	if(XRT_FEATURE_SERVICE)
		target_sources(
			ipc_shared
			PRIVATE shared/ipc_metal_xpc_service.h shared/ipc_metal_xpc_service.m
				shared/ipc_metal_xpc_service_internal.h
			)

		add_executable(ipc_metal_xpc_probe shared/ipc_metal_xpc_probe.m)
		set_target_properties(
			ipc_metal_xpc_probe PROPERTIES OUTPUT_NAME monado-ipc-metal-xpc-probe PREFIX
											      ""
			)
		target_compile_options(ipc_metal_xpc_probe PRIVATE -fblocks)
		target_link_libraries(
			ipc_metal_xpc_probe PRIVATE xrt-interfaces "-framework Foundation"
						    "-framework Metal"
			)

		add_executable(ipc_metal_xpc_broker shared/ipc_metal_xpc_broker.m)
		set_target_properties(
			ipc_metal_xpc_broker PROPERTIES OUTPUT_NAME monado-ipc-metal-xpc-broker
							PREFIX ""
			)
		target_compile_options(ipc_metal_xpc_broker PRIVATE -fblocks)
		target_link_libraries(
			ipc_metal_xpc_broker
			PRIVATE
				xrt-interfaces
				ipc_shared
				aux_os
				"-framework Foundation"
				"-framework Metal"
			)
	endif()
endif()

target_link_libraries(ipc_shared PRIVATE aux_util)

if(RT_LIBRARY)
	target_link_libraries(ipc_shared PUBLIC ${RT_LIBRARY})
endif()

###
# Client

add_library(
	ipc_client STATIC
	${CMAKE_CURRENT_BINARY_DIR}/ipc_client_generated.c
	${CMAKE_CURRENT_BINARY_DIR}/ipc_client_generated.h
	client/ipc_client.h
	client/ipc_client_app_policy.c
	client/ipc_client_compositor.c
	client/ipc_client_connection.c
	client/ipc_client_device.c
	client/ipc_client_future.c
	client/ipc_client_body_tracker.c
	client/ipc_client_body_tracker.h
	client/ipc_client_hand_tracker.c
	client/ipc_client_hand_tracker.h
	client/ipc_client_io_cache.c
	client/ipc_client_io_cache.h
	client/ipc_client_hmd.c
	client/ipc_client_instance.c
	client/ipc_client_session.c
	client/ipc_client_space_overseer.c
	client/ipc_client_system.c
	client/ipc_client_system_devices.c
	client/ipc_client_system_devices.h
	client/ipc_client_tracking_origin.c
	client/ipc_client_tracking_origin.h
	client/ipc_client_allocation_collection.c
	client/ipc_client_allocation_collection.h
	client/ipc_client_xdev.c
	client/ipc_client_xdev.h
	)
target_include_directories(
	ipc_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}
	)
if(WIN32)
	target_link_libraries(ipc_client PRIVATE winmm ws2_32)
endif()
target_link_libraries(ipc_client PRIVATE aux_util ipc_shared base)

if(APPLE AND XRT_FEATURE_SERVICE)
	target_sources(
		ipc_client PRIVATE client/ipc_metal_swapchain_import.c
				   client/ipc_metal_swapchain_import.h
		)
	target_compile_definitions(ipc_client PRIVATE XRT_IPC_MACOS_METAL_IMPORT)

	option(
		XRT_FEATURE_MACOS_CLIENT_COMPOSITOR
		"Compile the opt-in in-process macOS hosted compositor into ipc_client (pulls comp_main, OpenCV, and SDL2 into libopenxr_monado)"
		OFF
		)
	if(XRT_MODULE_COMPOSITOR_MAIN AND XRT_FEATURE_MACOS_CLIENT_COMPOSITOR)
		# Clients may composite in-process, hosted by the service. Opt-in at
		# build time with -DXRT_FEATURE_MACOS_CLIENT_COMPOSITOR=ON and at
		# run time with XRT_MACOS_CLIENT_COMPOSITOR=1.
		target_sources(
			ipc_client
			PRIVATE client/ipc_client_macos_hosted.c client/ipc_client_macos_hosted.h
				client/ipc_client_passthrough.c client/ipc_client_passthrough.h
				client/ipc_client_tracking_share.c client/ipc_client_tracking_share.h
			)
		target_compile_definitions(ipc_client PRIVATE XRT_IPC_MACOS_HOSTED_COMPOSITOR)
		target_link_libraries(ipc_client PRIVATE comp_main comp_multi aux_tracking)
	endif()
endif()

if(ANDROID)
	# Need android_instance_base on the client side too.
	target_link_libraries(ipc_client PRIVATE aux_android)
endif()

###
# Server

add_library(
	ipc_server STATIC
	${CMAKE_CURRENT_BINARY_DIR}/ipc_server_generated.c
	${CMAKE_CURRENT_BINARY_DIR}/ipc_server_generated.h
	server/ipc_server.h
	server/ipc_server_handle_helpers.h
	server/ipc_server_handler.c
	server/ipc_server_handler_allocation_collection.c
	server/ipc_server_handler_app_policy.c
	server/ipc_server_handler_body_tracker.c
	server/ipc_server_handler_hand_tracker.c
	server/ipc_server_handler_io_cache.c
	server/ipc_server_handler_swapchain.c
	server/ipc_server_per_client_thread.c
	server/ipc_server_floor_calibration.c
	server/ipc_server_session_record.c
	server/ipc_server_process.c
	server/ipc_server_thread_shutdown.c
	server/ipc_server_thread_shutdown.h
	server/ipc_server_objects.c
	server/ipc_server_objects.h
	)
target_include_directories(
	ipc_server
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
	PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
	)
target_link_libraries(ipc_server PRIVATE aux_util aux_util_room_scan aux_util_process aux_util_debug_gui ipc_shared)

if(XRT_HAVE_SYSTEMD)
	target_include_directories(ipc_server PRIVATE ${SYSTEMD_INCLUDE_DIRS})
	target_link_libraries(ipc_server PRIVATE ${SYSTEMD_LIBRARIES})
endif()

if(ANDROID)
	add_library(
		ipc_android STATIC
		android/ipc_client_android.cpp
		android/ipc_client_android.h
		android/org.freedesktop.monado.ipc.cpp
		android/org.freedesktop.monado.ipc.hpp
		android/org.freedesktop.monado.ipc.impl.hpp
		)
	target_link_libraries(
		ipc_android PUBLIC xrt-external-jni-wrap xrt-external-jnipp aux_android
		)
	target_sources(
		ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_android.c
		)
	target_link_libraries(
		ipc_shared
		PUBLIC ${ANDROID_LIBRARY}
		PRIVATE aux_android ipc_android
		)
elseif(XRT_HAVE_LINUX)
	target_sources(
		ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_linux.c
		)
elseif(APPLE)
	if(XRT_BUILD_DRIVER_PSVR2)
		target_compile_definitions(ipc_server PRIVATE XRT_IPC_PSVR2_TRACKING_SHARE)
		target_link_libraries(ipc_server PRIVATE drv_psvr2)
	endif()
	target_sources(
		ipc_server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_apple.c
				   server/ipc_server_metal.c server/ipc_server_macos_display_host.c
				   server/ipc_server_tracking_share.c
				   server/ipc_server_swapchain_wait.c server/ipc_server_swapchain_wait.h
		)

	if(XRT_FEATURE_SERVICE)
		target_sources(
			ipc_server
			PRIVATE server/ipc_server_mainloop_apple_xpc.m
				server/ipc_metal_client_cleanup.c server/ipc_metal_client_cleanup.h
			)
		# The window-close path broadcasts session events through b_system.
		target_link_libraries(ipc_server PRIVATE base)
	endif()
	set_source_files_properties(
		${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_apple.c PROPERTIES LANGUAGE
											  OBJC
		)

	target_link_libraries(
		ipc_server
		PRIVATE
			comp_util
			"-framework AppKit"
			"-framework CoreGraphics"
			"-framework Foundation"
			"-framework IOKit"
			"-framework Metal"
		)
elseif(WIN32)
	target_sources(
		ipc_server
		PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/server/ipc_server_mainloop_windows.cpp
		)

	target_link_libraries(ipc_server PRIVATE winmm)
endif()

if(APPLE)
	target_link_libraries(ipc_client PRIVATE target_ipc_defaults)
endif()
