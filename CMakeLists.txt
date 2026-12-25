cmake_minimum_required(VERSION 3.25)
project(gow_collection C CXX)

if(NOT XSDK)
	message(FATAL_ERROR "Configure with xsdk/cmake/xsdk.cmake as CMAKE_TOOLCHAIN_FILE")
endif()

set(GOW_ACTIVE_GAME "GOW1" CACHE STRING "Game profile to include in the title (GOW1 or GOW2)")
set_property(CACHE GOW_ACTIVE_GAME PROPERTY STRINGS GOW1 GOW2)
set(GOW_RECOMPILED_SOURCES "" CACHE STRING "Semicolon-separated C/C++ files generated for the selected game")
set(GOW_RECOMP_DIR "" CACHE PATH "Local VitaRecompiler/Nativ output for GoW 1 (gow1_part*.c); real functions for the stage-2 test are copied from it at build time")
set(GOW_GUEST_HEAP_MB 320 CACHE STRING "Guest heap address space to reserve, MiB (RAM is committed as it is used)")
set(GOW_MENU_RECOMP_DIR "" CACHE PATH "Local recompilation of the collection menu: a folder with eboot/, libc/ and libfios2/ (recomp.py --split output)")
set(GOW_MENU_ENTRY "0x81012d6c" CACHE STRING "The menu's module_start (eboot.bin)")
option(GOW_LINK_GOW1 "Link God of War I (GOW_MENU_RECOMP_DIR/gow1_linked) so the menu can launch it" OFF)
set(GOW_GOW1_ENTRY "0" CACHE STRING "God of War I's module_start (gow1.self)")
option(GOW_LINK_GOW2 "Link God of War II (GOW_MENU_RECOMP_DIR/gow2_linked) so the menu can launch it" OFF)
set(GOW_GOW2_ENTRY "0" CACHE STRING "God of War II's module_start (gow2.self)")
option(GOW_MEMORY_PROBE "Run the stage-2 guest memory selftest at boot" ON)
option(GOW_CPU_PROBE "Link the stage-1 CPU probe (recompiled/gow1_probe.c) and run its selftest at boot" ON)
if(NOT GOW_ACTIVE_GAME STREQUAL "GOW1" AND NOT GOW_ACTIVE_GAME STREQUAL "GOW2")
	message(FATAL_ERROR "GOW_ACTIVE_GAME must be GOW1 or GOW2")
endif()

add_executable(gow_collection
	source/main.c
	runtime/vitart/vitart.c
	runtime/recompiler/arm/arc_runtime.c
	runtime/xenon/cpu.c
	runtime/xenon/arc_platform.c
	runtime/recompiler/module_adapter.c
	platform/xbox360/adaptation.c
	graphics/xenos/renderer.c
	games/gow1/profile.c
	games/gow2/profile.c
	runtime/xenon/cpu_selftest.c
	runtime/xenon/nativ_platform.c
	memory/guest_memory.c
	memory/host_pages.c
	memory/memory_selftest.c
	${GOW_RECOMPILED_SOURCES}
)

# The probe defines its own arc_func_table, so it can't be linked together with real generated code.
if(GOW_CPU_PROBE AND GOW_RECOMPILED_SOURCES)
	message(STATUS "GOW_RECOMPILED_SOURCES given: CPU probe disabled")
	set(GOW_CPU_PROBE OFF)
endif()
if(GOW_CPU_PROBE AND NOT GOW_ACTIVE_GAME STREQUAL "GOW1")
	message(STATUS "CPU probe holds a GoW 1 function: disabled for ${GOW_ACTIVE_GAME}")
	set(GOW_CPU_PROBE OFF)
endif()
if(GOW_CPU_PROBE)
	target_sources(gow_collection PRIVATE recompiled/gow1_probe.c)
	target_compile_definitions(gow_collection PRIVATE GOW_CPU_PROBE=1 GOW_HAS_RECOMPILED_GOW1=1)
endif()
set_target_properties(gow_collection PROPERTIES C_STANDARD 17 C_EXTENSIONS ON CXX_STANDARD 17 CXX_EXTENSIONS ON)
target_compile_options(gow_collection PRIVATE
	"$<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-Werror>"
	"$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra>"
)
target_compile_definitions(gow_collection PRIVATE GOW_ACTIVE_GAME_${GOW_ACTIVE_GAME}=1)
target_compile_definitions(gow_collection PRIVATE GOW_GUEST_HEAP_MB=${GOW_GUEST_HEAP_MB}u)
if(GOW_MEMORY_PROBE)
	target_compile_definitions(gow_collection PRIVATE GOW_MEMORY_PROBE=1)
endif()

# Stage-2 test with real game code: a handful of call-free GoW 1 functions copied from the local recompilation into
# the build directory (never into the source tree).
set(GOW_STAGE2_FUNCTIONS
	fn_8113dd04 fn_81142ea8 fn_8118f624 fn_811a8f80 fn_8115c276
	fn_81152e8c fn_81152ea2 fn_81152eb6 fn_81128f2e fn_81108382 fn_81117136)
if(GOW_MEMORY_PROBE AND GOW_RECOMP_DIR)
	file(GLOB GOW_RECOMP_PARTS "${GOW_RECOMP_DIR}/gow1_part*.c")
	if(NOT GOW_RECOMP_PARTS)
		message(FATAL_ERROR "GOW_RECOMP_DIR has no gow1_part*.c: ${GOW_RECOMP_DIR}")
	endif()
	set(GOW_STAGE2_C "${CMAKE_BINARY_DIR}/gow1_stage2_functions.c")
	find_package(Python3 REQUIRED COMPONENTS Interpreter)
	add_custom_command(OUTPUT "${GOW_STAGE2_C}"
		COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/extract_recomp_functions.py" --big-endian
			"${GOW_RECOMP_DIR}" gow1 "${GOW_STAGE2_C}" ${GOW_STAGE2_FUNCTIONS}
		DEPENDS "${CMAKE_SOURCE_DIR}/tools/extract_recomp_functions.py" ${GOW_RECOMP_PARTS}
		COMMENT "Extracting stage-2 GoW 1 functions from the local recompilation")
	target_sources(gow_collection PRIVATE "${GOW_STAGE2_C}")
	set_source_files_properties("${GOW_STAGE2_C}" PROPERTIES COMPILE_OPTIONS "-w"
		INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/runtime/recompiler/nativ")
	target_compile_definitions(gow_collection PRIVATE GOW_STAGE2_REAL=1)
endif()

# Etapa 3: the Vita runtime and, with GOW_MENU_RECOMP_DIR, the menu's recompiled modules.
target_sources(gow_collection PRIVATE
	runtime/vita/vita_runtime.c runtime/vita/hle.c runtime/vita/hle_kernel.c runtime/vita/hle_thread.c
	runtime/vita/hle_io.c runtime/vita/hle_sys.c runtime/vita/hle_ngs.c runtime/vita/hle_gxm.c runtime/vita/gxm_soft.c runtime/vita/movie.c runtime/vita/particles.c)
# ATRAC9 (NGS voices): LibAtrac9's C decoder, MIT (third_party/libatrac9/LICENSE)
file(GLOB GOW_LIBATRAC9_SOURCES "${CMAKE_SOURCE_DIR}/third_party/libatrac9/*.c")
target_sources(gow_collection PRIVATE ${GOW_LIBATRAC9_SOURCES})
set_source_files_properties(${GOW_LIBATRAC9_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-O2;-D_GNU_SOURCE")
# Etapa 4: GXM draws rasterized by Xenos (graphics/xenos/gxm_gpu.c); off, the CPU rasterizer draws everything.
option(GOW_PROFILE "Sample which recompiled function main and Render are in (slower: for measuring)" OFF)
if(GOW_PROFILE)
	target_compile_definitions(gow_collection PRIVATE GOW_PROFILE=1)
endif()
option(GOW_GPU "Draw GXM scenes on the Xbox 360's GPU" ON)
if(GOW_GPU)
	target_sources(gow_collection PRIVATE graphics/xenos/gxm_gpu.c)
	xsdk_add_shaders(gow_collection graphics/xenos/shaders/gxm_draw.vert graphics/xenos/shaders/gxm_draw.frag
		graphics/xenos/shaders/gxm_mesh.vert graphics/xenos/shaders/gxm_yuv.frag graphics/xenos/shaders/gxm_fog.frag
		graphics/xenos/shaders/gxm_present.frag graphics/xenos/shaders/gxm_yuvp.frag
		graphics/xenos/shaders/gxm_fxaa.frag)
	target_compile_definitions(gow_collection PRIVATE GOW_GPU=1)
	# Xbox 360 UI art (the user's sprites and controller picture in assets/xbox_ui) as C arrays
	find_package(Python3 REQUIRED COMPONENTS Interpreter)
	set(GOW_XBOX_UI_C "${CMAKE_BINARY_DIR}/xbox_ui_assets.c")
	file(GLOB GOW_XBOX_UI_ASSETS "${CMAKE_SOURCE_DIR}/assets/xbox_ui/*")
	add_custom_command(OUTPUT "${GOW_XBOX_UI_C}"
		COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/make_xbox_ui.py" "${CMAKE_SOURCE_DIR}/assets/xbox_ui"
			"${GOW_XBOX_UI_C}"
		DEPENDS "${CMAKE_SOURCE_DIR}/tools/make_xbox_ui.py" ${GOW_XBOX_UI_ASSETS}
		COMMENT "Xbox UI art")
	target_sources(gow_collection PRIVATE "${GOW_XBOX_UI_C}")
	set_source_files_properties("${GOW_XBOX_UI_C}" PROPERTIES COMPILE_OPTIONS "-w;-O0")
endif()
if(GOW_MENU_RECOMP_DIR)
	# The generated C is compiled from copies in the build directory with the VFP register view fixed for the
	# big-endian Xenon (tools/vfp_big_endian.py); the local recompilation itself is left as it is.
	file(GLOB GOW_MENU_ORIGINALS RELATIVE "${GOW_MENU_RECOMP_DIR}"
		"${GOW_MENU_RECOMP_DIR}/eboot/eboot*.[ch]" "${GOW_MENU_RECOMP_DIR}/libc/libc*.[ch]"
		"${GOW_MENU_RECOMP_DIR}/libfios2/libfios2*.[ch]")
	if(GOW_LINK_GOW1)
		file(GLOB GOW_GOW1_ORIGINALS RELATIVE "${GOW_MENU_RECOMP_DIR}" "${GOW_MENU_RECOMP_DIR}/gow1_linked/gow1*.[ch]")
		list(APPEND GOW_MENU_ORIGINALS ${GOW_GOW1_ORIGINALS})
	endif()
	if(GOW_LINK_GOW2)
		file(GLOB GOW_GOW2_ORIGINALS RELATIVE "${GOW_MENU_RECOMP_DIR}" "${GOW_MENU_RECOMP_DIR}/gow2_linked/gow2*.[ch]")
		if(NOT GOW_GOW2_ORIGINALS)
			message(FATAL_ERROR "GOW_LINK_GOW2: no gow2_linked/gow2*.c in ${GOW_MENU_RECOMP_DIR}")
		endif()
		list(APPEND GOW_MENU_ORIGINALS ${GOW_GOW2_ORIGINALS})
	endif()
	if(NOT GOW_MENU_ORIGINALS)
		message(FATAL_ERROR "GOW_MENU_RECOMP_DIR has no eboot/libc/libfios2 sources: ${GOW_MENU_RECOMP_DIR}")
	endif()
	find_package(Python3 REQUIRED COMPONENTS Interpreter)
	set(GOW_MENU_BE "${CMAKE_BINARY_DIR}/menu_be")
	set(GOW_MENU_SOURCES "")
	set(GOW_MENU_OUTPUTS "")
	set(GOW_MENU_INPUTS "")
	foreach(f IN LISTS GOW_MENU_ORIGINALS)
		list(APPEND GOW_MENU_OUTPUTS "${GOW_MENU_BE}/${f}")
		list(APPEND GOW_MENU_INPUTS "${GOW_MENU_RECOMP_DIR}/${f}")
		if(f MATCHES "\\.c$")
			list(APPEND GOW_MENU_SOURCES "${GOW_MENU_BE}/${f}")
		endif()
	endforeach()
	add_custom_command(OUTPUT ${GOW_MENU_OUTPUTS}
		COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/vfp_big_endian.py" "${GOW_MENU_RECOMP_DIR}"
			"${GOW_MENU_BE}" ${GOW_MENU_ORIGINALS}
		DEPENDS "${CMAKE_SOURCE_DIR}/tools/vfp_big_endian.py" "${CMAKE_SOURCE_DIR}/tools/neon_locals.py" "${CMAKE_SOURCE_DIR}/tools/call_protocol.py" "${CMAKE_SOURCE_DIR}/tools/call_registers.py" "${CMAKE_SOURCE_DIR}/tools/flags.py" "${CMAKE_SOURCE_DIR}/tools/float_groups.py" "${CMAKE_SOURCE_DIR}/tools/recomp_hooks.py" "${CMAKE_SOURCE_DIR}/tools/vfp_scalar.py" "${CMAKE_SOURCE_DIR}/tools/prof_marks.py" ${GOW_MENU_INPUTS}
		COMMENT "Fixing the VFP register view of the menu's recompiled C for big-endian")
	target_sources(gow_collection PRIVATE ${GOW_MENU_SOURCES})
	set_source_files_properties(${GOW_MENU_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-O1"
		INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/runtime/recompiler/nativ")
	# The games, libc (memcpy, memset, strings: called all the time) and libfios2 (file reads) get -O2 (about a tenth
	# less code than -O1, faster on the console, at 1.6 times the compile time); the collection menu stays at -O1.
	set(GOW_HOT_SOURCES ${GOW_MENU_SOURCES})
	list(FILTER GOW_HOT_SOURCES INCLUDE REGEX "/(gow[12]_linked|libc|libfios2)/")
	if(GOW_HOT_SOURCES)
		set_source_files_properties(${GOW_HOT_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-O2")
	endif()
	target_compile_definitions(gow_collection PRIVATE GOW_MENU=1 GOW_MENU_ENTRY=${GOW_MENU_ENTRY}u
		GOW_GOW1_ENTRY=${GOW_GOW1_ENTRY}u GOW_GOW2_ENTRY=${GOW_GOW2_ENTRY}u)
endif()

if(GOW_RECOMPILED_SOURCES)
	target_compile_definitions(gow_collection PRIVATE GOW_HAS_RECOMPILED_${GOW_ACTIVE_GAME}=1)
endif()
target_include_directories(gow_collection PRIVATE runtime/recompiler runtime/recompiler/arm)
target_compile_options(gow_collection PRIVATE -fwrapv -fno-strict-aliasing -ffp-contract=off -fno-math-errno)
if(GOW_RECOMPILED_SOURCES)
	set_source_files_properties(${GOW_RECOMPILED_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
endif()

# The dashboard's name and icon (the user's cover, assets/xbox_ui/cover.jpg): an XDBF database in section .xsdk.title,
# which xsdk's elf2xex makes the title's resource
set(GOW_TITLE_NAME "God Of War Collection")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(GOW_TITLE_DB_C "${CMAKE_BINARY_DIR}/title_db.c")
add_custom_command(OUTPUT "${GOW_TITLE_DB_C}"
	COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/make_title_db.py" "${CMAKE_SOURCE_DIR}/assets/xbox_ui/cover.jpg"
		"${GOW_TITLE_NAME}" "${GOW_TITLE_DB_C}"
	DEPENDS "${CMAKE_SOURCE_DIR}/tools/make_title_db.py" "${CMAKE_SOURCE_DIR}/assets/xbox_ui/cover.jpg"
	COMMENT "The title's dashboard database (name and icon)")
target_sources(gow_collection PRIVATE "${GOW_TITLE_DB_C}")
set_source_files_properties("${GOW_TITLE_DB_C}" PROPERTIES COMPILE_OPTIONS "-w;-O0")

xsdk_add_xex(gow_collection
	TITLE_ID 0x47574331
	NAME "${GOW_TITLE_NAME}"
	VERSION 0.1.0.0
)
