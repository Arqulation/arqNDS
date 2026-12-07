cmake_minimum_required(VERSION 3.13)
project(arqNDS C)

set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()

# Arqulators, from the arqulators submodule (git submodule update --init): the ARM CPU (cpu/arm).
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arqNDS builds with the arqulators submodule: git submodule update --init")
endif()
add_subdirectory(arqulators)

add_library(arq_nds STATIC
	src/aes.c
	src/arm7.c
	src/arm9.c
	src/camera.c
	src/cart.c
	src/crypto.c
	src/dsi.c
	src/dsiboot.c
	src/gpu3d.c
	src/io.c
	src/ndma.c
	src/nds.c
	src/rtc.c
	src/sdmmc.c
	src/spi.c
	src/spu.c
	src/state.c
	src/system.c
	src/video.c
	src/video2d.c
	src/vram.c
	src/wifi.c
)
target_include_directories(arq_nds PUBLIC src)

# Fast mode's recompiler: the front end, and a backend for the host's CPU where there is one.
option(ARQ_NDS_JIT "Build the recompiler, where there is a backend for the CPU" ON)
if(ARQ_NDS_JIT AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set(BACKEND src/cpu/x64/backend.c)
elseif(ARQ_NDS_JIT AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
	set(BACKEND src/cpu/a64/backend.c)
else()
	set(BACKEND src/cpu/nojit.c)
endif()
target_sources(arq_nds PRIVATE src/cpu/jit.c ${BACKEND})
find_package(Threads REQUIRED)
target_link_libraries(arq_nds PUBLIC arqulators-arm arqulators-emit Threads::Threads m)
target_compile_options(arq_nds PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Loop and jump targets on 32-byte lines: 0.5-4% faster on x86-64, no change on the Cortex-A76.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
	target_compile_options(arq_nds PRIVATE -falign-loops=32 -falign-jumps=32)
endif()
# No fused multiply-adds, so the 3D rasterizer's interpolation rounds the same on every host.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
	target_compile_options(arq_nds PRIVATE -ffp-contract=off)
endif()

add_executable(ndsrun tools/ndsrun.c)
target_link_libraries(ndsrun arq_nds)
