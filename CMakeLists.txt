cmake_minimum_required(VERSION 3.13)
project(arqNDS C)

# A Mac builds for the other kind of Mac too: the processor asked for, not this one's (one at a time)
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
	set(CMAKE_SYSTEM_PROCESSOR ${CMAKE_OSX_ARCHITECTURES})
endif()

set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
# Everything can go into the libretro core, a shared library (OFF builds only ndsrun, to time it).
option(ARQ_NDS_PIC "Build position-independent code, for the libretro core" ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ${ARQ_NDS_PIC})

# Arqulators, from the arqulators submodule (git submodule update --init): the ARM CPU (cpu/arm), the
# libretro pieces, archive reading, and retrorun, lrshot and optcheck for checking the core.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arqNDS builds with the arqulators submodule: git submodule update --init")
endif()
set(ARQULATORS_TOOLS ON)
add_subdirectory(arqulators)

add_library(arq_nds STATIC
	src/aes.c
	src/arm7.c
	src/arm9.c
	src/bios-image.c
	src/camera.c
	src/cart.c
	src/cheats.c
	src/crypto.c
	src/debug.c
	src/dsi.c
	src/dsiboot.c
	src/dsidsp.c
	src/dsimic.c
	src/dsiwifi.c
	src/dsp/teak.c
	src/gpu3d.c
	src/io.c
	src/link.c
	src/movie.c
	src/online.c
	src/script.c
	src/ndma.c
	src/nds.c
	src/rtc.c
	src/sdmmc.c
	src/slot2.c
	src/sd.c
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
elseif(ARQ_NDS_JIT AND CMAKE_SYSTEM_PROCESSOR MATCHES "^arm" AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^armv[4-6]")
	# ARMv7 and later in 32-bit mode (the backend uses BFI and MOVW/MOVT).
	set(BACKEND src/cpu/a32/backend.c)
else()
	set(BACKEND src/cpu/nojit.c)
endif()
target_sources(arq_nds PRIVATE src/cpu/jit.c ${BACKEND})
find_package(Threads REQUIRED)
# Lua 5.4 (deps/lua, MIT) for scripts, built as it comes, with its own warnings.
file(GLOB ARQ_NDS_LUA_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/deps/lua/src/*.c)
add_library(arq_nds_lua STATIC ${ARQ_NDS_LUA_SOURCES})
target_include_directories(arq_nds_lua PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/deps/lua/src)
target_compile_options(arq_nds_lua PRIVATE -w)
if(NOT WIN32)
	target_compile_definitions(arq_nds_lua PRIVATE LUA_USE_POSIX)
endif()
target_link_libraries(arq_nds PUBLIC arqulators-arm arqulators-emit arq_nds_lua Threads::Threads m)
target_compile_options(arq_nds PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Position-independent code without assuming a function could be swapped at load time, so calls
# within the emulator stay direct and can be inlined, and its names hidden outside the core.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
	target_compile_options(arq_nds PRIVATE -fno-semantic-interposition)
endif()
set_target_properties(arq_nds PROPERTIES C_VISIBILITY_PRESET hidden)
# Loop and jump targets on 32-byte lines: 0.5-4% faster on x86-64, no change on the Cortex-A76.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
	target_compile_options(arq_nds PRIVATE -falign-loops=32 -falign-jumps=32)
endif()
# No fused multiply-adds, so the 3D rasterizer's interpolation rounds the same on every host.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
	target_compile_options(arq_nds PRIVATE -ffp-contract=off)
endif()

# The GPU renderer (src/gpu), on Arqulators' gfx: Vulkan, or GL and GLES 3.0. Its shaders are compiled to
# SPIR-V, and to GLSL for GL, as it builds. gfx needs C++ for AMD's Vulkan Memory Allocator, so what links
# it links as C++.
option(ARQ_NDS_GPU "Build the GPU renderer" ON)
set(ARQ_NDS_LINKER_LANGUAGE C)
if(ARQ_NDS_GPU)
	enable_language(CXX)
	arqulators_gfx()
	add_library(arq_nds_gpu STATIC src/gpu/gpu.c)
	target_link_libraries(arq_nds_gpu PUBLIC arq_nds arqulators-gfx)
	# (gfx-vulkan.h reads libretro.h, the one the core has)
	target_include_directories(arq_nds_gpu PUBLIC src arqulators/libretro)
	target_compile_options(arq_nds_gpu PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
	target_compile_definitions(arq_nds_gpu PUBLIC ARQ_NDS_GPU)
	arqulators_spirv(arq_nds_gpu src/gpu/shaders/scene.vert src/gpu/shaders/lines.frag src/gpu/shaders/scene.frag src/gpu/shaders/opaque.frag src/gpu/shaders/plain.frag
		src/gpu/shaders/plainopaque.frag src/gpu/shaders/plainpicture.frag src/gpu/shaders/again.vert src/gpu/shaders/full.vert
		src/gpu/shaders/rear.frag src/gpu/shaders/finish.frag src/gpu/shaders/picture.vert src/gpu/shaders/picture.frag src/gpu/shaders/capture.frag
		src/gpu/shaders/fast.vert src/gpu/shaders/fast.frag src/gpu/shaders/fastfinish.frag)
	set(ARQ_NDS_LINKER_LANGUAGE CXX)
endif()

add_executable(ndsrun tools/ndsrun.c)
target_link_libraries(ndsrun arq_nds)
if(ARQ_NDS_GPU)
	target_link_libraries(ndsrun arq_nds_gpu)
endif()
set_target_properties(ndsrun PROPERTIES LINKER_LANGUAGE ${ARQ_NDS_LINKER_LANGUAGE})

# The DSP core's check against instruction results recorded on hardware (tools/teaktest.c).
add_executable(teaktest tools/teaktest.c)
target_link_libraries(teaktest arq_nds)

# The libretro core, with Arqulators' libretro pieces and its archive reading (games in a .zip or .7z).
add_library(arq_nds_libretro SHARED libretro/libretro.c libretro/png.c)
# libdl for the local wireless link's library (dlopen), which older glibc keeps out of libc.
target_link_libraries(arq_nds_libretro PRIVATE arq_nds arqulators-libretro arqulators-archive ${CMAKE_DL_LIBS})
if(ARQ_NDS_GPU)
	target_link_libraries(arq_nds_libretro PRIVATE arq_nds_gpu)
endif()
target_compile_options(arq_nds_libretro PRIVATE -Wall -Wextra)
set_target_properties(arq_nds_libretro PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden LINKER_LANGUAGE ${ARQ_NDS_LINKER_LANGUAGE})
if(APPLE)
	# Apple's linker has no version script; it exports by name and refuses undefined names by itself
	target_link_options(arq_nds_libretro PRIVATE -Wl,-exported_symbol,_retro_*)
else()
	target_link_options(arq_nds_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
endif()

# arq_nds, the standalone app: Arqulators' (arqulators/app) with the core linked in, named by app.cmake.
option(ARQ_NDS_APP "Build arq_nds, the standalone SDL2 app" OFF)
if(ARQ_NDS_APP)
	set(APP_LIBS arq_nds)
	if(ARQ_NDS_GPU)
		list(APPEND APP_LIBS arq_nds_gpu)
	endif()
	arqulators_app(arq_nds-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c libretro/png.c app/hooks.c INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/libretro
		LIBS ${APP_LIBS} ARCHIVE arqulators-archive VULKAN_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/deps/vulkan/include)
	set_target_properties(arq_nds-app PROPERTIES LINKER_LANGUAGE ${ARQ_NDS_LINKER_LANGUAGE})
endif()
