# RE:INTEGRAL (Metal Gear Solid Integral, native port) on the PS Vita.
#
# Inputs (vita/bootstrap.mjs fetches the pinned ones into vita/vendor):
#   ..                     RE:INTEGRAL itself: host code, stage configuration
#   vendor/mgs             FoxdieTeam/mgs_reversing + RE:INTEGRAL's patch stack
#                          + patches/mgs
#   vendor/psyz            PsyZ + RE:INTEGRAL's patch stack + patches/psyz
#   vendor/sdl3            SDL3 for the Vita (the VitaSDK package)
#   vendor/SceShaccCgExt   bythos14/SceShaccCgExt
#   tools/re-generate.mjs  RE:INTEGRAL's source generator, ported to Node
#
# Build: node vita/build.mjs (bootstrap, configure, build: vita/build/mgs_vita.vpk)
# The flags follow RE:INTEGRAL's own CMakeLists.txt, where each one matters.

cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VITASDK})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake"
            CACHE PATH "toolchain file")
    else()
        message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
    endif()
endif()

project(mgs_reintegral_vita C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

# (2026-12-10: -fno-short-enums tried against the dock fall, no effect: the
# toolchain's packed enums stay, as the prebuilt libraries use them)

set(VITA_APP_NAME "Metal Gear Solid~RE:INTEGRAL") # '~': a line break (param.sfo, below)
set(VITA_TITLEID  "MGSV00001")
set(VITA_VERSION  "00.10")
set(VITA_RELEASE  "0.10.0") # the release (tag vita-<this>), named in licenses/NOTICE.txt
                           # and on the LiveArea (@VITA_RELEASE@ in template.xml)
set(MGS_RELEASE_VERSION "0.3.1-vita" CACHE STRING "Release version")
set(MGS_BUILD_COMMIT "ac80502" CACHE STRING "RE:INTEGRAL source commit")

get_filename_component(RE "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(VITA_VENDOR ${CMAKE_CURRENT_SOURCE_DIR}/vendor CACHE PATH
    "the pinned sources fetched by vita/bootstrap.mjs")
set(MGS_ROOT  ${VITA_VENDOR}/mgs)
set(PSYZ_ROOT ${VITA_VENDOR}/psyz/psyz)
set(SHACCCG   ${VITA_VENDOR}/SceShaccCgExt)
set(VITA_SRC  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set(VITA_TOOLS ${CMAKE_CURRENT_SOURCE_DIR}/tools)
set(GEN       ${CMAKE_CURRENT_BINARY_DIR}/gen)
if(NOT EXISTS ${MGS_ROOT}/source OR NOT EXISTS ${PSYZ_ROOT}/CMakeLists.txt)
    message(FATAL_ERROR "Missing ${VITA_VENDOR}: run node vita/bootstrap.mjs first")
endif()
# no build machine paths in the binary (__FILE__ in PsyZ's logs): relative ones
add_compile_options("-ffile-prefix-map=${RE}/=")

configure_file(${RE}/include/mgs_build.h.in mgs_build.h @ONLY)

# ---- the recovered game, as RE:INTEGRAL lays it out -------------------------
find_program(NODE_EXECUTABLE node REQUIRED)
file(GLOB_RECURSE MGS_SOURCE_INPUTS CONFIGURE_DEPENDS
    "${MGS_ROOT}/source/*.c" "${MGS_ROOT}/source/*.h" "${MGS_ROOT}/source/*.cnf")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${MGS_SOURCE_INPUTS} ${RE}/config/stages.json ${VITA_TOOLS}/re-generate.mjs)
execute_process(
    COMMAND "${NODE_EXECUTABLE}" "${VITA_TOOLS}/re-generate.mjs"
            --source "${MGS_ROOT}" --project "${RE}" --out "${GEN}"
    RESULT_VARIABLE generate_result)
if(NOT generate_result EQUAL 0)
    message(FATAL_ERROR "vita/tools/re-generate.mjs failed")
endif()
include(${GEN}/mgs_sources.cmake)

# ---- PSY-Z ------------------------------------------------------------------
# The core list is read from PSY-Z's own CMakeLists.txt so the two never drift.
file(READ ${PSYZ_ROOT}/CMakeLists.txt psyz_cmakelists)
string(REGEX MATCH "set\\(PSYZ_SOURCES([^)]*)\\)" psyz_match "${psyz_cmakelists}")
string(REGEX REPLACE "[ \t\r\n]+" ";" psyz_core "${CMAKE_MATCH_1}")
set(PSYZ_SOURCES)
foreach(source ${psyz_core})
    if(source)
        list(APPEND PSYZ_SOURCES ${PSYZ_ROOT}/${source})
    endif()
endforeach()
list(APPEND PSYZ_SOURCES
    ${PSYZ_ROOT}/src/psyz/libgte_sw_sqrt.c
    ${PSYZ_ROOT}/src/psyz/vlc.c           # RE:INTEGRAL adds the MDEC decoder
    ${PSYZ_ROOT}/src/psyz/mdec_decode.c
    ${PSYZ_ROOT}/src/psyz/psyz_spu.c
    ${VITA_SRC}/vita_file.c               # RE:INTEGRAL's plat_win.c on newlib
    ${PSYZ_ROOT}/src/platform/sdl3_log.c
    ${VITA_SRC}/vita_audio.c              # sceAudioOut instead of SDL's audio stream
    ${PSYZ_ROOT}/src/platform/sdl3_os.c
    ${VITA_SRC}/vita_input.c
    ${VITA_SRC}/vita_profile.c
    ${VITA_SRC}/vita_ubsan.c             # shift-count diagnostics (see below)
    ${VITA_SRC}/vita_gpu_thread.c)       # the PS1 GPU queue on its own core

# the renderer backend: the GPU one, or PSY-Z's software rasterizer shown
# through SDL's GXM 2D renderer (the first validation stage)
set(VITA_RENDERER gxm CACHE STRING "gxm (SceGxm GPU) or sw (software)")
if(VITA_RENDERER STREQUAL "sw")
    list(APPEND PSYZ_SOURCES
        ${PSYZ_ROOT}/src/platform/sdl3_software.c
        ${VITA_SRC}/vita_render_sw.c)
else()
    list(APPEND PSYZ_SOURCES ${VITA_SRC}/vita_render_gxm.c)
endif()

# outside the SDK's sysroot, which the Vita toolchain otherwise re-roots into
find_package(SDL3 CONFIG REQUIRED
    PATHS ${VITA_VENDOR}/sdl3/lib/cmake/SDL3 NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)

add_library(psyz STATIC ${PSYZ_SOURCES})
target_include_directories(psyz PUBLIC ${PSYZ_ROOT}/include)
target_include_directories(psyz PRIVATE
    ${PSYZ_ROOT}/src ${PSYZ_ROOT}/src/platform)
target_compile_definitions(psyz PUBLIC __psyz)
target_compile_definitions(psyz PRIVATE
    PSYZ_POLL_IRQ_ONLY          # RE:INTEGRAL services interrupts on its thread
    PSYZ_PLATFORM_PAD_HOOK      # vita_input.c: the touch zones, the keys of the actions
    PSYZ_CUSTOM_PRESENTATION    # --widescreen: 16:9 presentation of the 4:3 buffer
    "PSYZ_TITLE=\"RE:INTEGRAL\"")
target_compile_options(psyz PRIVATE
    -std=gnu17 -O2 -fno-strict-aliasing -fwrapv -w)
set_source_files_properties(
    ${VITA_SRC}/vita_render_sw.c ${VITA_SRC}/vita_render_gxm.c ${VITA_SRC}/vita_input.c
    ${VITA_SRC}/vita_file.c ${VITA_SRC}/vita_profile.c ${VITA_SRC}/vita_audio.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wno-unused-function;-Wno-unused-variable")
target_include_directories(psyz PRIVATE ${VITA_SRC})
target_link_libraries(psyz PUBLIC SDL3::SDL3)

# ---- the game: linked as objects so the linker script can find overlay units -
add_library(mgs_game OBJECT ${MGS_SOURCES})
target_include_directories(mgs_game BEFORE PRIVATE
    ${RE}/include ${GEN}/native-source ${GEN}/native-source/include)
target_compile_definitions(mgs_game PRIVATE INTEGRAL MGS_NATIVE)
target_compile_options(mgs_game PRIVATE
    -std=gnu17 -O2
    -fno-strict-aliasing -fwrapv
    -funsigned-char               # the PS1's char, and RE:INTEGRAL's flag
    -fno-common
    # the PS1 code relies on its data layout in places (a table indexed with
    # -1 reaching the global defined just before it: Snake's no-weapon
    # motions, the dock fall of 2026-12-10). Clang, RE:INTEGRAL's compiler,
    # keeps globals in source order; GCC reorders them unless told not to
    -fno-toplevel-reorder
    # loops that read one element past an array (script.c, radio.c,
    # watcher.c...): no iteration bounds derived from that undefined access
    -fno-aggressive-loop-optimizations
    -w
    # GCC 14+ turns these into errors where clang (RE:INTEGRAL's compiler)
    # only warns; the PS1-era code is full of them
    -Wno-error=incompatible-pointer-types
    -Wno-error=int-conversion
    -Wno-error=implicit-function-declaration
    -Wno-error=return-mismatch
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/compat/vita_compat.h"
    "SHELL:-include ${RE}/include/mgs_native.h")
target_link_libraries(mgs_game PUBLIC psyz)
# shift counts out of the operand's width (or negative): the PS1's MIPS masks
# them to 5 bits, ARM does not, and GCC treats them as undefined behaviour;
# this logs each site hit once ([ubsan] lines, src/vita_ubsan.c). Diagnostics
# only: found the sites fixed in motion.c, trans.c and menu/ (2026-12-10; the
# dock fall itself turned out to be the -1 table index, see above)
option(MGS_SHIFT_CHECK "log out-of-range shift counts in the game code" OFF)
if(MGS_SHIFT_CHECK)
    target_compile_options(mgs_game PRIVATE
        -fsanitize=shift-exponent -fsanitize-recover=shift-exponent)
endif()
set_source_files_properties(${GEN}/native-source/main/main.c
    PROPERTIES COMPILE_DEFINITIONS "main=mgs_main")
set_source_files_properties(${GEN}/native-source/libsio/dummy.c
    PROPERTIES COMPILE_DEFINITIONS "getchar=mgs_sio_getchar")

# ---- SceShaccCgExt (bythos14, LGPL-2.1): re-enables the Vita Cg extensions
# (__nativecolor...) in the console's runtime shader compiler. Only the shader
# compilation path uses it; precompiled shaders do not need it.
add_subdirectory(${SHACCCG} ${CMAKE_CURRENT_BINARY_DIR}/shacccg_ext EXCLUDE_FROM_ALL)
# pre-C23 code: calls through 'void *(*)()' pointers with arguments
target_compile_options(SceShaccCgExt PRIVATE $<$<COMPILE_LANGUAGE:C>:-std=gnu17>)

# ---- RE:INTEGRAL's host code + the Vita layer -------------------------------
set(RE_HOST_SOURCES
    main.c mgs_disc.c mgs_memory.c mgs_stages.c mgs_overlay.c mgs_log.c
    mgs_gte.c mgs_math.c mgs_gpu.c mgs_mods.c mgs_sdk.c mgs_rotation.c
    mgs_sight.c mgs_capture.c mgs_probe.c mgs_dock_route.c mgs_cadence.c
    mgs_player.c mgs_pocket_device.c mgs_bonus_items.c mgs_invulnerability.c
    mgs_game_options.c mgs_input_movie.c mgs_input_log.c
    mgs_controller_ports.c mgs_mantis_memory.c mgs_checkpoint.c
    mgs_ending_probe.c mgs_completed_load_probe.c mgs_escape_route.c
    mgs_rex_probe.c mgs_liquid_probe.c mgs_garage_route.c mgs_video.c
    mgs_visibility.c mgs_frame_timing.c
    mgs_loading.c mgs_language.c mgs_subtitles.c mgs_text_layout.c
    mgs_radar.c mgs_save_ui.c mgs_save_menu.c)
# replaced: mgs_threads.c (Windows fibers), mgs_crash_win32.c (minidumps),
# mgs_texture_correction.c (vita_texture_correction.c: the same, faster on the Vita)
list(TRANSFORM RE_HOST_SOURCES PREPEND ${RE}/src/)

add_executable(mgs_vita ${RE_HOST_SOURCES}
    ${VITA_SRC}/vita_main.c
    ${VITA_SRC}/vita_texture_correction.c  # RE:INTEGRAL projected geometry (see the file)
    ${VITA_SRC}/vita_settings.c           # the settings: names, values, pages, args.txt
    ${VITA_SRC}/vita_menu.c               # options menu before the game (LiveArea)
    ${VITA_SRC}/vita_pause.c              # settings and quick save in the pause screen
    ${VITA_SRC}/vita_card.c               # the memory card side of the quick save, Continue
    ${VITA_SRC}/vita_livearea.c           # the LiveArea Continue item, shown with a save
    ${VITA_SRC}/vita_autosave.c           # a save at each area entered, and its warnings
    ${VITA_SRC}/vita_threads.c
    ${VITA_SRC}/vita_crash.c
    ${VITA_SRC}/vita_log.c
    ${VITA_SRC}/vita_selftest.c
    ${VITA_SRC}/vita_shader.c)
target_include_directories(mgs_vita PRIVATE
    ${RE}/include ${GEN}/native-source ${GEN}/native-source/include
    ${GEN}                                 # stage registry, overlay regions
    ${CMAKE_CURRENT_BINARY_DIR}            # mgs_build.h
    ${CMAKE_CURRENT_SOURCE_DIR}/compat     # windows.h for src/main.c
    ${VITA_SRC}
    ${SHACCCG}/include)
target_compile_options(mgs_vita PRIVATE
    -std=gnu17 -O2 -fno-strict-aliasing -fwrapv
    -Wno-error=incompatible-pointer-types
    "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/compat/vita_compat.h")
set_source_files_properties(${RE}/src/main.c
    PROPERTIES COMPILE_DEFINITIONS "main=reintegral_main")
set_source_files_properties(
    ${VITA_SRC}/vita_main.c ${VITA_SRC}/vita_settings.c ${VITA_SRC}/vita_menu.c
    ${VITA_SRC}/vita_pause.c ${VITA_SRC}/vita_card.c
    ${VITA_SRC}/vita_livearea.c ${VITA_SRC}/vita_autosave.c
    ${VITA_SRC}/vita_threads.c
    ${VITA_SRC}/vita_crash.c ${VITA_SRC}/vita_log.c ${VITA_SRC}/vita_selftest.c
    ${VITA_SRC}/vita_shader.c
    PROPERTIES COMPILE_OPTIONS "-Wall")

# Overlay data regions: the generated script gathers each overlay unit's
# .data/.bss between MgsOverlay_<id>_begin/_end (mgs_overlay.c restores them
# on every stage load, as the PS1 reloaded the overlay from disc).
target_link_options(mgs_vita PRIVATE
    "-Wl,-T,${GEN}/mgs_overlays.ld"
    "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/mgs_vita.map"
    # room for the SCE module info that vita-elf-create appends to the code
    # segment, before the data segment's 64 KiB boundary (the VitaSDK's
    # linker script reads __sce_headroom). Without it a code segment ending
    # less than ~5 KiB below a boundary fails the conversion ("Cannot
    # allocate ... for SCE data"), which on Windows crashes the tool
    # (0xC0000374: it frees a pointer it never allocated), 2026-12-10.
    "-Wl,--defsym,__sce_headroom=0x4000"
    # vita_profile.c times these from outside (fread/fseek: disc reads)
    "-Wl,--wrap=Psyz_SpuPullSamplesServiced"
    "-Wl,--wrap=Psyz_SpuPullFramesServiced"
    "-Wl,--wrap=VSync"
    "-Wl,--wrap=fread"
    "-Wl,--wrap=fseek"
    "-Wl,--wrap=Psyz_AudioPump"
    "-Wl,--wrap=Psyz_CdVBlank"
    "-Wl,--wrap=Psyz_KernelVBlank"
    "-Wl,--wrap=Psyz_KernelPoll"
    "-Wl,--wrap=Psyz_VideoVSync"
    # vita_main.c: the disc images under either spelling (disc1, disk1)
    "-Wl,--wrap=fopen"
    # vita_log.c: log writes go through a background thread
    "-Wl,--wrap=_write_r")
set_property(TARGET mgs_vita APPEND PROPERTY LINK_DEPENDS ${GEN}/mgs_overlays.ld)

target_link_libraries(mgs_vita PRIVATE
    mgs_game
    psyz
    SDL3::SDL3
    SceFiber_stub
    SceShaccCgExt
    SceShaccCg_stub      # resolved when vita_shader.c loads libshacccg.suprx
    SceTouch_stub
    ScePower_stub
    SceSysmodule_stub
    SceAppMgr_stub
    SceAppUtil_stub
    SceAudio_stub
    SceAudioIn_stub
    SceCtrl_stub
    SceDisplay_stub
    SceGxm_stub
    SceCommonDialog_stub
    SceHid_stub
    SceMotion_stub
    SceIofilemgr_stub
    SceProcessmgr_stub
    SceCamera_stub
    ScePvf_stub          # the system's vector font, for the options menu
    SceLiveArea_stub     # the LiveArea's Continue item rewritten by the game
    m)

# The LiveArea: the images of vita/sce_sys, made from the RE:INTEGRAL logo
# (tools/make-livearea.mjs), or a set of your own in vita/.local/sce_sys,
# which git ignores: pictures you may not share stay out of the repository
# and out of the releases' VPK. Reconfigure after adding or removing it. Its
# Options and Continue items start the application with -options and
# -continue (vita_menu.c, vita_main.c).
set(LIVEAREA ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/.local/sce_sys/livearea/contents/template.xml)
    set(LIVEAREA ${CMAKE_CURRENT_SOURCE_DIR}/.local/sce_sys)
    message(STATUS "LiveArea: vita/.local/sce_sys")
endif()
vita_create_self(eboot.bin mgs_vita UNSAFE)
# every file of livearea/contents (a LiveArea of your own may add images);
# in template.xml, @VITA_RELEASE@ becomes the release's number, so that the
# LiveArea shows the version installed
file(GLOB LIVEAREA_CONTENTS RELATIVE ${LIVEAREA}/livearea/contents
     CONFIGURE_DEPENDS ${LIVEAREA}/livearea/contents/*)
set(LIVEAREA_FILES)
foreach(name IN LISTS LIVEAREA_CONTENTS)
    set(source ${LIVEAREA}/livearea/contents/${name})
    if(name STREQUAL "template.xml")
        configure_file(${source} ${CMAKE_CURRENT_BINARY_DIR}/livearea/template.xml @ONLY)
        set(source ${CMAKE_CURRENT_BINARY_DIR}/livearea/template.xml)
    endif()
    list(APPEND LIVEAREA_FILES FILE ${source} sce_sys/livearea/contents/${name})
endforeach()
# The notices of what the package contains, in licenses/ beside the
# application (ux0:app/MGSV00001/licenses): NOTICE.txt says which license
# covers what, and where the source is.
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/licenses/NOTICE.txt.in
               ${CMAKE_CURRENT_BINARY_DIR}/NOTICE.txt @ONLY)
set(LICENSE_FILES
    FILE ${CMAKE_CURRENT_BINARY_DIR}/NOTICE.txt licenses/NOTICE.txt
    FILE ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE licenses/VITA-PORT-MIT.txt
    FILE ${RE}/LICENSE licenses/RE-INTEGRAL.txt
    FILE ${VITA_VENDOR}/psyz/LICENSE licenses/PSYZ-INVENTORY.txt
    FILE ${PSYZ_ROOT}/src/psyz/LICENSE licenses/MPL-2.0.txt
    FILE ${VITA_VENDOR}/psyz/decomp/LICENSE licenses/PSYZ-DECOMP-MIT.txt
    FILE ${PSYZ_ROOT}/LICENSE-psxe.txt licenses/PSXE-MIT.txt
    FILE ${SHACCCG}/LICENSE licenses/LGPL-2.1.txt
    FILE ${VITA_VENDOR}/sdl3/share/licenses/SDL3/LICENSE.txt licenses/SDL3-ZLIB.txt)
vita_create_vpk(mgs_vita.vpk ${VITA_TITLEID} eboot.bin
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
    FILE ${LIVEAREA}/icon0.png sce_sys/icon0.png
    ${LIVEAREA_FILES}
    ${LICENSE_FILES})
# The title on two lines under the bubble: vita-mksfoex cannot take a line
# break through a Windows command line, so the name carries a '~' that the
# param.sfo it writes turns into one (tools/sfo-line-break.mjs).
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/mgs_vita.vpk_param.sfo APPEND
    COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/sfo-line-break.mjs
            ${CMAKE_CURRENT_BINARY_DIR}/mgs_vita.vpk_param.sfo)
