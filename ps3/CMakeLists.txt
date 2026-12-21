cmake_minimum_required(VERSION 3.25)

if(NOT CMAKE_TOOLCHAIN_FILE)
    message(FATAL_ERROR "Set CMAKE_TOOLCHAIN_FILE to PS3DK's ps3-ppu-toolchain.cmake")
endif()

project(dusklight_ps3 LANGUAGES C CXX ASM)

include(ps3-self)

set(AURORA_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/extern/aurora")
set(DUSKLIGHT_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight")
include("${DUSKLIGHT_SOURCE_DIR}/cmake/GameABIConfig.cmake")
include("${DUSKLIGHT_SOURCE_DIR}/extern/borealis/cmake/DetectVersion.cmake")
borealis_detect_version("${DUSKLIGHT_SOURCE_DIR}")
set(BOREALIS_PLATFORM_NAME ps3)
borealis_git_describe("${DUSKLIGHT_SOURCE_DIR}/extern/borealis" BOREALIS_LIB_DESCRIBE)
configure_file("${DUSKLIGHT_SOURCE_DIR}/extern/borealis/cmake/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/borealis/version.h" @ONLY)

add_library(dusklight_ps3_compile_options INTERFACE)
target_link_libraries(dusklight_ps3_compile_options INTERFACE dusklight_game_headers)
target_compile_features(dusklight_ps3_compile_options INTERFACE cxx_std_20)
target_compile_options(dusklight_ps3_compile_options INTERFACE -fsigned-char -include global.h)
target_compile_definitions(dusklight_ps3_compile_options INTERFACE
    DUSK_BUILDING_GAME=1 DUSK_PLATFORM_PS3=1 BOREALIS_BUILD_TYPE="$<CONFIG>")
set(PS3_DEPENDENCIES "${CMAKE_CURRENT_SOURCE_DIR}/../.ps3-sdk" CACHE PATH "PS3 dependency source checkouts")
set(ABSL_PROPAGATE_CXX_STD ON)
add_subdirectory("${PS3_DEPENDENCIES}/abseil" abseil EXCLUDE_FROM_ALL)
target_compile_definitions(absl_base PRIVATE __PS3__=1)
target_compile_definitions(absl_time_zone PRIVATE __PS3__=1)
target_compile_definitions(absl_debugging_internal PRIVATE __PS3__=1)
add_subdirectory("${PS3_DEPENDENCIES}/fmt" fmt EXCLUDE_FROM_ALL)
target_include_directories(dusklight_ps3_compile_options SYSTEM INTERFACE
    "${PS3_DEPENDENCIES}/tracy/public"
    "${PS3_DEPENDENCIES}/fmt/include"
    "${PS3_DEPENDENCIES}/abseil"
    "${PS3_DEPENDENCIES}/json/include"
    "${PS3_DEPENDENCIES}/xxhash"
    "${PS3_DEPENDENCIES}/cxxopts/include"
    "${PS3_DEPENDENCIES}/sdl/include"
    "${PS3_DEPENDENCIES}/imgui"
    "${PS3_DEPENDENCIES}/webgpu-headers"
    "${PS3_DEPENDENCIES}/RmlUi-f00a0fee38391b2f927114e11bea18dc0a7dba1e/Include"
    "${DUSKLIGHT_SOURCE_DIR}/extern/borealis/include")

set(DUSKLIGHT_PS3_ENGINE_ONLY ON)
add_subdirectory("${DUSKLIGHT_SOURCE_DIR}" dusklight-engine EXCLUDE_FROM_ALL)

set(MELEE_PS3_SOURCE_DIR "${PS3_DEPENDENCIES}/melee-ps3" CACHE PATH "Melee PS3 renderer source")
if(EXISTS "${MELEE_PS3_SOURCE_DIR}/ps3/gx/backend.c")
    add_library(ps3_reference_gx STATIC EXCLUDE_FROM_ALL)
    foreach(source IN ITEMS
            gx/fifo.c gx/fpgen.c gx/gp.c gx/tevgen.c
            gx/texdec.c gx/vpgen.c gx/vtx.c gx/vxjob.c gx/vxjob_cell.c gx/xfgen.c
            os/globals.c os/intr.c os/mem.c os/ppcarch.c os/sync_cell.c)
        target_sources(ps3_reference_gx PRIVATE "${MELEE_PS3_SOURCE_DIR}/ps3/${source}")
    endforeach()
    # Fork of the melee backend: scaled EFB (internal resolution), no Melee widescreen hack.
    target_sources(ps3_reference_gx PRIVATE rsx_backend.c)
    # PS3DK emits adjacent 32-bit entry and TOC words in the PPU descriptor.
    set(reference_device "${MELEE_PS3_SOURCE_DIR}/ps3/gx/rsxdev_cell.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${reference_device}")
    file(READ "${reference_device}" reference_device_source)
    string(REPLACE "const u64* opd = (const u64*)" "const u32* opd = (const u32*)"
        reference_device_source "${reference_device_source}")
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/reference_rsx_device.c" CONTENT "${reference_device_source}" @ONLY)
    target_sources(ps3_reference_gx PRIVATE reference_gx.c "${CMAKE_CURRENT_BINARY_DIR}/reference_rsx_device.c")
    target_include_directories(ps3_reference_gx PRIVATE
        "${MELEE_PS3_SOURCE_DIR}/ps3/include"
        "${MELEE_PS3_SOURCE_DIR}/ps3"
        "${MELEE_PS3_SOURCE_DIR}/ps3/gx"
        "${MELEE_PS3_SOURCE_DIR}/src"
        "${MELEE_PS3_SOURCE_DIR}/libs/doldecomp/include"
        "${MELEE_PS3_SOURCE_DIR}/libs/dolphin/include")
    set_target_properties(ps3_reference_gx PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
    target_compile_definitions(ps3_reference_gx PRIVATE TARGET_PC=1 TARGET_PS3=1
        OSCachedToPhysical=ps3_gx_cached_to_physical
        OSPhysicalToCached=ps3_gx_physical_to_cached
        OSPhysicalToUncached=ps3_gx_physical_to_uncached
        OSUncachedToPhysical=ps3_gx_uncached_to_physical
        OSCachedToUncached=ps3_gx_cached_to_uncached
        OSUncachedToCached=ps3_gx_uncached_to_cached
        OSDisableInterrupts=ps3_gx_disable_interrupts
        OSEnableInterrupts=ps3_gx_enable_interrupts
        OSRestoreInterrupts=ps3_gx_restore_interrupts
        __OSSetInterruptHandler=ps3_gx_set_interrupt_handler
        __OSUnmaskInterrupts=ps3_gx_unmask_interrupts
        OSClearContext=ps3_gx_clear_context
        OSSetCurrentContext=ps3_gx_set_current_context
        OSInitThreadQueue=ps3_gx_init_thread_queue
        OSSleepThread=ps3_gx_sleep_thread
        OSWakeupThread=ps3_gx_wake_thread)
    target_compile_options(ps3_reference_gx PRIVATE -fno-strict-aliasing)
    # Every vertex job of the SPU is also converted on the PPU and compared ("vx check:" log lines). Slow: to verify
    # a change of the vertex program on the console, never to ship.
    option(DUSKLIGHT_PS3_SPU_CHECK "Compare the vertex SPU's output with the PPU's" OFF)
    if(DUSKLIGHT_PS3_SPU_CHECK)
        target_compile_definitions(ps3_reference_gx PRIVATE GX_SPU_CHECK=1)
    endif()
    set_source_files_properties("${MELEE_PS3_SOURCE_DIR}/ps3/gx/vxjob_cell.c"
        PROPERTIES COMPILE_DEFINITIONS vx_spu_elf=vx_spu_bin)
    ps3_add_spu_image(ps3_reference_gx NAME vx_spu
        SOURCES "${MELEE_PS3_SOURCE_DIR}/ps3/gx/vxspu.c"
                "${MELEE_PS3_SOURCE_DIR}/ps3/gx/vxspu_cell.c"
                "${CMAKE_CURRENT_SOURCE_DIR}/spu/fastmem.c"
        LIBS sputhread)
else()
    message(FATAL_ERROR "Set MELEE_PS3_SOURCE_DIR to the PS3 GX renderer checkout")
endif()

# Aurora's display-list optimizer only needs GX enums; drop its WebGPU-backed state header.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AURORA_SOURCE_DIR}/lib/gx/dl.cpp")
file(READ "${AURORA_SOURCE_DIR}/lib/gx/dl.cpp" aurora_dl_source)
string(REPLACE "#include \"gx.hpp\"" "" aurora_dl_source "${aurora_dl_source}")
string(REPLACE "#include \"../internal.hpp\"" "#include \"lib/internal.hpp\"" aurora_dl_source "${aurora_dl_source}")
string(PREPEND aurora_dl_source "#include <dolphin/gx.h>\nnamespace aurora::gx { u8 comp_type_size(GXAttr, GXCompType) noexcept; u8 comp_cnt_count(GXAttr, GXCompCnt) noexcept; }\n")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/aurora_dl.cpp" CONTENT "${aurora_dl_source}" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AURORA_SOURCE_DIR}/lib/gx/attr_fmt.cpp")
file(READ "${AURORA_SOURCE_DIR}/lib/gx/attr_fmt.cpp" aurora_attr_fmt_source)
string(REPLACE "#include \"gx.hpp\"" "#include <dolphin/gx.h>" aurora_attr_fmt_source "${aurora_attr_fmt_source}")
string(REPLACE "#include \"../internal.hpp\"" "#include \"lib/internal.hpp\"" aurora_attr_fmt_source "${aurora_attr_fmt_source}")
string(REPLACE "#include \"gx_fmt.hpp\"" "#include \"lib/gx/gx_fmt.hpp\"" aurora_attr_fmt_source "${aurora_attr_fmt_source}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/aurora_attr_fmt.cpp" CONTENT "${aurora_attr_fmt_source}" @ONLY)
add_library(dusklight_ps3_engine STATIC
    "${DUSKLIGHT_SOURCE_DIR}/src/helpers/string.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/game_clock.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/settings.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/config.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/audio/JASCriticalSection.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/mods/item_actor.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/extern/borealis/src/log.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/frame_interpolation.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/camera.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/material.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/particle.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/vertex.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/line.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/version.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/m_Do/m_Do_dvd_thread.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_counter.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_list.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_list_iter.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_node.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_node_iter.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_tag.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_tag_iter.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_tree.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/SSystem/SComponent/c_tree_iter.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/globals.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/OSReport.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/layout.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/trigger_viewer.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/dvd_asset.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/language.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/game_mode.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/speedrun.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/interp/samples.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/helpers/batch.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/helpers/offset_ptr.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/extras_c.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/audio/DspStub.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/d/actor/d_a_alink_dusk.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/commands.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/touch_camera.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/stubs.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/mods/svc/flow.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gd/GDLight.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/dusk_platform.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/audio/DuskDsp.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/audio/DuskAudioSystem.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/sdl_audio_cell.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/dusk/audio/Adpcm.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/libs/freeverb/allpass.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/libs/freeverb/comb.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/libs/freeverb/revmodel.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/aurora_dl.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/aurora_attr_fmt.cpp")
target_link_libraries(dusklight_ps3_engine PRIVATE dusklight_ps3_compile_options absl::flat_hash_map fmt::fmt)
target_include_directories(dusklight_ps3_engine PRIVATE "${AURORA_SOURCE_DIR}" "${AURORA_SOURCE_DIR}/lib" "${DUSKLIGHT_SOURCE_DIR}/src" "${DUSKLIGHT_SOURCE_DIR}/libs/freeverb/include" "${DUSKLIGHT_SOURCE_DIR}/libs/freeverb/include/freeverb")
target_compile_definitions(dusklight_ps3_engine PRIVATE AURORA_PPU_GX=1 AURORA_RSX_GX=1)
target_precompile_headers(dusklight_ps3_engine PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:${DUSKLIGHT_SOURCE_DIR}/include/dusk_pch.hpp>")

add_library(dusklight_ps3_startup OBJECT EXCLUDE_FROM_ALL
    "${DUSKLIGHT_SOURCE_DIR}/src/m_Do/m_Do_main.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/m_Do/m_Do_machine.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/f_ap/f_ap_game.cpp"
    "${DUSKLIGHT_SOURCE_DIR}/src/d/d_s_logo.cpp")
target_link_libraries(dusklight_ps3_startup PRIVATE dusklight_ps3_compile_options)

add_library(aurora_ps3_mtx STATIC
    "${AURORA_SOURCE_DIR}/lib/dolphin/mtx/mtx.c"
    "${AURORA_SOURCE_DIR}/lib/dolphin/mtx/mtx44.c"
    "${AURORA_SOURCE_DIR}/lib/dolphin/mtx/mtxstack.c"
    "${AURORA_SOURCE_DIR}/lib/dolphin/mtx/mtxvec.c"
    "${AURORA_SOURCE_DIR}/lib/dolphin/mtx/quat.c"
    "${AURORA_SOURCE_DIR}/lib/dolphin/mtx/vec.c")
target_include_directories(aurora_ps3_mtx PUBLIC "${AURORA_SOURCE_DIR}/include")
# Aurora's fixed-width Dolphin types are required by the PPU's 64-bit ABI.
target_compile_definitions(aurora_ps3_mtx PUBLIC TARGET_PC=1)

set(ZSTD_SOURCE_DIR "${PS3_DEPENDENCIES}/zstd" CACHE PATH "Zstandard source checkout")
set(ZSTD_BUILD_PROGRAMS OFF)
set(ZSTD_BUILD_SHARED OFF)
set(ZSTD_BUILD_COMPRESSION OFF)
set(ZSTD_BUILD_DICTBUILDER OFF)
set(ZSTD_MULTITHREAD_SUPPORT OFF)
set(ZSTD_LEGACY_SUPPORT OFF)
add_subdirectory("${ZSTD_SOURCE_DIR}/build/cmake" zstd EXCLUDE_FROM_ALL)
add_library(ps3_rvz STATIC rvz_disc.cpp gamecube_disc.cpp dvd.cpp)
target_compile_features(ps3_rvz PUBLIC cxx_std_20)
target_compile_definitions(ps3_rvz PRIVATE TARGET_PC=1)
target_include_directories(ps3_rvz PRIVATE "${AURORA_SOURCE_DIR}/include")
target_link_libraries(ps3_rvz PRIVATE libzstd_static)

# Game-side helpers the PS3 front end calls (warp): built with the game's headers and flags.
add_library(ps3_warp_bridge STATIC warp_bridge.cpp game_profile.cpp xmb_icon.cpp png_write.cpp)
target_link_libraries(ps3_warp_bridge PRIVATE dusklight_ps3_compile_options)
target_compile_definitions(ps3_warp_bridge PRIVATE AVOID_UB=1 MTX_USE_PS=1 PARTIAL_DEBUG=1 TARGET_PC=1 VERSION=0
    WIDESCREEN_SUPPORT=1)
set_target_properties(ps3_warp_bridge PROPERTIES EXCLUDE_FROM_ALL TRUE)

# The job SPU (ps3/spujob.h): work moved off the PPU's two hardware threads. In a library of its own: the embedded
# SPU image must not be the first thing in the executable's .rodata, where the entry descriptor belongs (the game
# did not start at all with it there).
add_library(ps3_spujob STATIC EXCLUDE_FROM_ALL spujob.c)
ps3_add_spu_image(ps3_spujob NAME job_spu
    SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_main.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_grass.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_ptcl.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_mtx.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/fastmem.c"
    LIBS sputhread)
# The triangle culling's SPU: a big list's corners fill most of its local store.
set(PS3_CULL_MAIN "${CMAKE_CURRENT_BINARY_DIR}/cull_main.c")
file(WRITE "${PS3_CULL_MAIN}" "#define CULL_SPU 1\n#include \"${CMAKE_CURRENT_SOURCE_DIR}/spu/job_main.c\"\n")
ps3_add_spu_image(ps3_spujob NAME cull_spu
    SOURCES "${PS3_CULL_MAIN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_cull.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/fastmem.c"
    LIBS sputhread)
# The twin frames' SPU (ps3/twin.h), with the same main loop and a local store of its own.
set(PS3_TWIN_MAIN "${CMAKE_CURRENT_BINARY_DIR}/twin_main.c")
file(WRITE "${PS3_TWIN_MAIN}" "#define TWIN_SPU 1\n#include \"${CMAKE_CURRENT_SOURCE_DIR}/spu/job_main.c\"\n")
ps3_add_spu_image(ps3_spujob NAME twin_spu
    SOURCES "${PS3_TWIN_MAIN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/twin.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/fastmem.c"
    LIBS sputhread)
# The audio mixer's SPU: most of its local store is the reverb's delay lines.
set(PS3_AUDIO_MAIN "${CMAKE_CURRENT_BINARY_DIR}/audio_main.c")
file(WRITE "${PS3_AUDIO_MAIN}" "#define AUDIO_SPU 1\n#include \"${CMAKE_CURRENT_SOURCE_DIR}/spu/job_main.c\"\n")
ps3_add_spu_image(ps3_spujob NAME audio_spu
    SOURCES "${PS3_AUDIO_MAIN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_audio.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/spu/fastmem.c"
    LIBS sputhread m)
# The images follow their headers too, shared with the PPU side.
foreach(object job_spu/job_main job_spu/job_grass job_spu/job_ptcl cull_spu/cull_main cull_spu/job_cull job_spu/job_mtx audio_spu/audio_main audio_spu/job_audio twin_spu/twin_main twin_spu/twin)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/spu/${object}.c.o" APPEND DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/spujob.h" "${CMAKE_CURRENT_SOURCE_DIR}/twin.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_spu.h" "${CMAKE_CURRENT_SOURCE_DIR}/spu/job_main.c")
endforeach()

add_executable(dusklight_ps3_bootstrap
    bootstrap.cpp app_files.cpp debug_menu.cpp replay.cpp lab.cpp lab_link.c log_tee.c rsx_display.cpp aurora_gx_fifo.cpp gx_display_copy.cpp
    os_platform.cpp pad.cpp vi.cpp gx_extra.cpp memcard.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/src/dusk/OSContext.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/src/dusk/OSMessage.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/src/dusk/OSMutex.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/src/dusk/OSThread.cpp"
    "${AURORA_SOURCE_DIR}/lib/time.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/AR.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/os/OSAddress.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/os/OSArena.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/os/OSCache.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/os/OSInit.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/os/OSTime.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gd/GDBase.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gd/GDGeometry.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXCull.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXBump.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXDispList.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXExtra.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXFifo.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXGeometry.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXLighting.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXManage.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXPixel.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXTev.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXTexture.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXTransform.cpp"
    "${AURORA_SOURCE_DIR}/lib/dolphin/gx/GXVert.cpp")
target_sources(dusklight_ps3_bootstrap PRIVATE "${AURORA_SOURCE_DIR}/lib/dolphin/pad/clamp.cpp")
target_include_directories(dusklight_ps3_bootstrap PRIVATE "${AURORA_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../dusklight/include"
    "${DUSKLIGHT_SOURCE_DIR}/libs/JSystem/include"
    "${AURORA_SOURCE_DIR}/include/dolphin")
target_compile_definitions(dusklight_ps3_bootstrap PRIVATE AURORA_PPU_GX=1 AURORA_RSX_GX=1 DUSK_PLATFORM_PS3=1)
set(DUSKLIGHT_BOOTSTRAP_FRAMES 120 CACHE STRING "Number of frames the PS3 bootstrap presents")
target_compile_definitions(dusklight_ps3_bootstrap PRIVATE DUSKLIGHT_BOOTSTRAP_FRAMES=${DUSKLIGHT_BOOTSTRAP_FRAMES})
option(DUSKLIGHT_PS3_RUN_GAME "Boot the full game instead of the logo bootstrap" ON)
if(DUSKLIGHT_PS3_RUN_GAME)
    target_compile_definitions(dusklight_ps3_bootstrap PRIVATE DUSKLIGHT_PS3_RUN_GAME=1)
endif()
target_compile_features(dusklight_ps3_bootstrap PRIVATE cxx_std_20)
target_link_libraries(dusklight_ps3_bootstrap PRIVATE
    "-Wl,--start-group" dusklight_ps3_engine JSystem_JFramework JSystem_JKernel JSystem_JUtility JSystem_JSupport JSystem_JGadget JSystem_J2DGraph
    dusklight_ps3_game ps3_warp_bridge ${JSYSTEM_LIBRARIES} aurora_ps3_mtx ps3_rvz "-Wl,--end-group"
    ps3_reference_gx ps3_spujob gcm_cmd gcm_sys rsx sysutil sysutil_stub fs_stub audio_stub net sysmodule io lv2 m)
target_link_options(dusklight_ps3_bootstrap PRIVATE "-Wl,--gc-sections" "-Wl,--undefined=vx_start" "-Wl,--undefined=_Z6main01v")
set_target_properties(dusklight_ps3_bootstrap PROPERTIES EXCLUDE_FROM_ALL TRUE)
set_source_files_properties(memcard.cpp PROPERTIES COMPILE_DEFINITIONS TARGET_PC=1)
ps3_add_self(dusklight_ps3_bootstrap)
# Installable package: /dev_hdd0/game/DUSK00001. The title id must match ps3/app_files.hpp and the
# save directory prefix in ps3/memcard.cpp.
ps3_add_pkg(dusklight_ps3_bootstrap
    TITLE "Duskdega"
    CONTENTID "UP0001-DUSK00001_00-DUSKLIGHTPS30000")
set_target_properties(dusklight_ps3_bootstrap_pkg PROPERTIES EXCLUDE_FROM_ALL TRUE)
