# Copyright 2026, Nick Kennedy
# SPDX-License-Identifier: BSL-1.0

add_executable(monado-sense-calibrate main.cpp)
add_sanitizers(monado-sense-calibrate)

target_link_libraries(
	monado-sense-calibrate
	PRIVATE
		aux_util
		aux_math
		aux_os
		xrt-external-cjson
		Eigen3::Eigen
		${OpenCV_LIBRARIES}
	)
target_include_directories(monado-sense-calibrate SYSTEM PRIVATE ${OpenCV_INCLUDE_DIRS})

install(TARGETS monado-sense-calibrate RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
