cmake_minimum_required(VERSION 3.20)
project(obs-lossless-scaling-bridge VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
	message(FATAL_ERROR "obs-lossless-scaling-bridge targets Windows x64 (Direct3D 11 + Lossless.dll)")
endif()

# Generate import library for obs.dll from cmake/obs.def if MSVC/LLVM tools are available
set(OBS_DEF "${CMAKE_CURRENT_SOURCE_DIR}/cmake/obs.def")
set(OBS_LIB "${CMAKE_CURRENT_BINARY_DIR}/obs.lib")

if(MSVC)
	add_custom_command(
		OUTPUT "${OBS_LIB}"
		COMMAND lib.exe /nologo /machine:x64 /def:"${OBS_DEF}" /out:"${OBS_LIB}"
		DEPENDS "${OBS_DEF}"
		COMMENT "Generating obs.lib from obs.def"
	)
else()
	find_program(DLLTOOL_EXE NAMES llvm-dlltool dlltool zig)
	if(DLLTOOL_EXE MATCHES "zig")
		add_custom_command(
			OUTPUT "${OBS_LIB}"
			COMMAND "${DLLTOOL_EXE}" dlltool -m i386:x86-64 -d "${OBS_DEF}" -l "${OBS_LIB}"
			DEPENDS "${OBS_DEF}"
			COMMENT "Generating obs.lib using zig dlltool"
		)
	else()
		add_custom_command(
			OUTPUT "${OBS_LIB}"
			COMMAND "${DLLTOOL_EXE}" -m i386:x86-64 -d "${OBS_DEF}" -l "${OBS_LIB}"
			DEPENDS "${OBS_DEF}"
			COMMENT "Generating obs.lib using dlltool"
		)
	endif()
endif()

add_custom_target(obs_import_lib DEPENDS "${OBS_LIB}")

add_library(obs-lossless-scaling-bridge SHARED
	src/lsfg-bridge.cpp
	src/ls-filter.cpp
	src/plugin-main.cpp
)

add_dependencies(obs-lossless-scaling-bridge obs_import_lib)

target_include_directories(obs-lossless-scaling-bridge PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/include"
	"${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(obs-lossless-scaling-bridge PRIVATE
	"${OBS_LIB}"
	d3d11
	dxgi
)

set_target_properties(obs-lossless-scaling-bridge PROPERTIES
	PREFIX ""
	OUTPUT_NAME "obs-lossless-scaling-bridge"
)

add_executable(test-headless-lsfg
	tests/test-headless-lsfg.cpp
	src/lsfg-bridge.cpp
)

target_include_directories(test-headless-lsfg PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/include"
	"${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(test-headless-lsfg PRIVATE
	d3d11
	dxgi
)
