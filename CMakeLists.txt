# DroidNew - native build of the Super Mario 64 decompilation.
#
# The same CMake project is used by:
#   * the Android app (android/app/build.gradle.kts -> externalNativeBuild), producing libdroidnew.so
#   * the desktop test harness (SDL2), producing ./droidnew-desktop
#
# No ROM is needed to build: textures/sounds are installed at runtime from the
# user's own ROM (see droid/tools/gen_assets.py and droid/src/core/rom_assets.c).
cmake_minimum_required(VERSION 3.18)
project(DroidNew C)

set(CMAKE_C_STANDARD 11)
set(SM64_VERSION "us" CACHE STRING "Game version (only 'us' is supported for now)")
string(TOUPPER ${SM64_VERSION} SM64_VERSION_UPPER)

option(DROID_DESKTOP "Build the SDL2 desktop harness instead of the Android library" OFF)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR})
set(GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)

# ---------------------------------------------------------------------------
# Host tools + generated sources (text, placeholders, anim/demo data)
# ---------------------------------------------------------------------------
if(CMAKE_CROSSCOMPILING)
    find_program(HOST_CC NAMES cc gcc clang REQUIRED)
else()
    set(HOST_CC ${CMAKE_C_COMPILER})
endif()
find_program(HOST_CPP_CLANG NAMES clang)
if(HOST_CPP_CLANG)
    set(HOST_CPP ${HOST_CPP_CLANG})
else()
    set(HOST_CPP ${HOST_CC})
endif()

set(TEXTCONV ${CMAKE_CURRENT_BINARY_DIR}/host/textconv)
add_custom_command(
    OUTPUT ${TEXTCONV}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/host
    COMMAND ${HOST_CC} -O2 -o ${TEXTCONV} ${REPO}/tools/textconv.c ${REPO}/tools/utf8.c ${REPO}/tools/hashtable.c
    DEPENDS ${REPO}/tools/textconv.c
    COMMENT "Building host textconv")

file(GLOB_RECURSE TEXT_INPUTS ${REPO}/text/*.h ${REPO}/text/*.c)
set(GEN_STAMP ${GEN}/stamp)
add_custom_command(
    OUTPUT ${GEN_STAMP} ${GEN}/droid_asset_table.c ${GEN}/assets/mario_anim_data.c ${GEN}/assets/demo_data.c
    COMMAND ${Python3_EXECUTABLE} ${REPO}/droid/tools/gen_assets.py --repo ${REPO} --out ${GEN}
            --version ${SM64_VERSION} --cc ${HOST_CPP} --textconv ${TEXTCONV}
    DEPENDS ${TEXTCONV} ${REPO}/droid/tools/gen_assets.py ${REPO}/assets.json ${TEXT_INPUTS}
            ${REPO}/charmap.txt ${REPO}/include/text_strings.h.in
    COMMENT "Generating ROM-free asset placeholders and text")
add_custom_target(droid_generated DEPENDS ${GEN_STAMP})

set(SKYBOXES bbh bidw bitfs bits ccm cloud_floor clouds ssl water wdw)
set(SKYBOX_SRCS "")
foreach(sb ${SKYBOXES})
    list(APPEND SKYBOX_SRCS ${GEN}/bin/${sb}_skybox.c)
endforeach()
set_source_files_properties(${SKYBOX_SRCS} PROPERTIES GENERATED TRUE)

# ---------------------------------------------------------------------------
# Game sources (upstream decomp, unmodified as far as possible)
# ---------------------------------------------------------------------------
file(GLOB GAME_SRCS
    ${REPO}/src/engine/*.c
    ${REPO}/src/game/*.c
    ${REPO}/src/audio/*.c
    ${REPO}/src/menu/*.c
    ${REPO}/src/buffers/*.c
    ${REPO}/src/goddard/*.c
    ${REPO}/src/goddard/dynlists/*.c
    ${REPO}/actors/*.c
    ${REPO}/levels/*.c
    ${REPO}/levels/*/leveldata.c
    ${REPO}/levels/*/script.c
    ${REPO}/levels/*/geo.c
    ${REPO}/bin/*.c
    ${REPO}/data/*.c)
# Replaced by the DroidNew runtime (droid/src/core/n64_runtime.c, droid/src/audio/sound_blobs.c)
list(REMOVE_ITEM GAME_SRCS
    ${REPO}/src/game/main.c
    ${REPO}/src/audio/load_sh.c
    ${REPO}/src/audio/port_eu.c
    ${REPO}/src/audio/shindou_debug_prints.c)
file(GLOB SH_ONLY ${REPO}/src/audio/*_sh.c)
if(SH_ONLY)
    list(REMOVE_ITEM GAME_SRCS ${SH_ONLY})
endif()

set(ULTRA_SRCS
    ${REPO}/lib/src/alBnkfNew.c
    ${REPO}/lib/src/guLookAtRef.c
    ${REPO}/lib/src/guMtxF2L.c
    ${REPO}/lib/src/guNormalize.c
    ${REPO}/lib/src/guOrthoF.c
    ${REPO}/lib/src/guPerspectiveF.c
    ${REPO}/lib/src/guRotateF.c
    ${REPO}/lib/src/guScaleF.c
    ${REPO}/lib/src/guTranslateF.c)

set(GEN_SRCS
    ${GEN}/droid_asset_table.c
    ${GEN}/assets/mario_anim_data.c
    ${GEN}/assets/demo_data.c
    ${SKYBOX_SRCS})

# ---------------------------------------------------------------------------
# DroidNew runtime
# ---------------------------------------------------------------------------
file(GLOB DROID_CORE_SRCS
    ${REPO}/droid/src/core/*.c
    ${REPO}/droid/src/gfx/*.c
    ${REPO}/droid/src/audio/*.c
    ${REPO}/droid/src/input/*.c
    ${REPO}/droid/src/ui/*.c)

set(ALL_SRCS ${GAME_SRCS} ${ULTRA_SRCS} ${GEN_SRCS} ${DROID_CORE_SRCS})

if(DROID_DESKTOP)
    file(GLOB DROID_PLATFORM_SRCS ${REPO}/droid/src/desktop/*.c)
    find_package(SDL2 REQUIRED)
    add_executable(droidnew ${ALL_SRCS} ${DROID_PLATFORM_SRCS})
    target_include_directories(droidnew PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(droidnew PRIVATE ${SDL2_LIBRARIES} GLESv2 m pthread dl)
    target_compile_definitions(droidnew PRIVATE DROID_PLATFORM_DESKTOP=1)
else()
    file(GLOB DROID_PLATFORM_SRCS ${REPO}/droid/src/android/*.c)
    add_library(droidnew SHARED ${ALL_SRCS} ${DROID_PLATFORM_SRCS})
    target_link_libraries(droidnew PRIVATE android log EGL GLESv3 aaudio m dl)
    target_compile_definitions(droidnew PRIVATE DROID_PLATFORM_ANDROID=1)
    # --rosegment: keep read-only data out of the executable segment. The ROM
    # asset installer patches placeholders in rodata at runtime, which is only
    # possible on non-executable pages (Android enforces W^X).
    target_link_options(droidnew PRIVATE "-Wl,-z,max-page-size=16384" "-Wl,--rosegment")
endif()

add_dependencies(droidnew droid_generated)

target_include_directories(droidnew PRIVATE
    ${REPO}/droid/include
    ${REPO}/include
    ${GEN}
    ${GEN}/include
    ${REPO}/src
    ${REPO})

target_compile_definitions(droidnew PRIVATE
    VERSION_${SM64_VERSION_UPPER}=1
    F3DEX_GBI_2=1 F3DEX_GBI_SHARED=1
    NON_MATCHING=1 AVOID_UB=1
    NO_SEGMENTED_MEMORY=1
    _LANGUAGE_C=1 _FINALROM=1
    DROIDNEW=1)

target_compile_options(droidnew PRIVATE
    -fsigned-char -fno-strict-aliasing -fwrapv
    -Wno-int-conversion -Wno-incompatible-pointer-types
    -Wno-everything -Werror=implicit-function-declaration)
if(NOT CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "Release")
    target_compile_options(droidnew PRIVATE -O2)
endif()
