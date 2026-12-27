cmake_minimum_required(VERSION 3.22)
project(megadrivevr CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Genesis Plus GX, fetched and patched by build.sh.
set(CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/genplus/core")
set(GLUE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/gpgx")
set(OPENXR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/openxr")

# --- OpenXR loader (extracted from the Khronos AAR by build.sh) -------------
add_library(openxr_loader SHARED IMPORTED)
set_target_properties(openxr_loader PROPERTIES
    IMPORTED_LOCATION "${OPENXR_DIR}/libs/${ANDROID_ABI}/libopenxr_loader.so")

# --- native_app_glue --------------------------------------------------------
add_library(native_app_glue STATIC
    "${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c")
target_include_directories(native_app_glue PUBLIC
    "${ANDROID_NDK}/sources/android/native_app_glue")

# --- Genesis Plus GX core ---------------------------------------------------
# Everything but the CD image libraries: Mega CD games are not offered.
file(GLOB CORE_SOURCES
    "${CORE_DIR}/*.c"
    "${CORE_DIR}/z80/*.c"
    "${CORE_DIR}/m68k/*.c"
    "${CORE_DIR}/sound/*.c"
    "${CORE_DIR}/input_hw/*.c"
    "${CORE_DIR}/cart_hw/*.c"
    "${CORE_DIR}/cart_hw/svp/*.c"
    "${CORE_DIR}/cd_hw/*.c"
    "${CORE_DIR}/ntsc/*.c")

add_library(genplus_core STATIC ${CORE_SOURCES}
    "${GLUE_DIR}/config.c" "${GLUE_DIR}/error.c" "${GLUE_DIR}/fileio.c"
    "${GLUE_DIR}/unzip.c" "${GLUE_DIR}/vr_glue.c")

# The glue directory comes first: its osd.h, config.h and main.h are the
# port's own.  The frontend's directory is deliberately not on this list,
# because the core has an input.h of its own.
target_include_directories(genplus_core PUBLIC
    "${GLUE_DIR}"
    "${CORE_DIR}" "${CORE_DIR}/z80" "${CORE_DIR}/m68k" "${CORE_DIR}/sound"
    "${CORE_DIR}/sound/minimp3" "${CORE_DIR}/input_hw" "${CORE_DIR}/cart_hw"
    "${CORE_DIR}/cart_hw/svp" "${CORE_DIR}/cd_hw" "${CORE_DIR}/ntsc")

target_compile_definitions(genplus_core PUBLIC
    LSB_FIRST USE_16BPP_RENDERING MAXROMSIZE=33554432
    HAVE_YM3438_CORE HAVE_OPLL_CORE HAVE_ALLOCA_H VR_LAYERS)

target_compile_options(genplus_core PRIVATE
    -O3 -fno-strict-aliasing -w)

# --- VR frontend ------------------------------------------------------------
add_library(megadrivevr SHARED
    main.cpp renderer.cpp emu.cpp audio.cpp input.cpp menu.cpp splash.cpp updater.cpp)
target_include_directories(megadrivevr PRIVATE "${OPENXR_DIR}/include")
if(NOT DEFINED MD3D_VERSION)
    set(MD3D_VERSION "dev")
endif()

target_compile_definitions(megadrivevr PRIVATE
    XR_USE_PLATFORM_ANDROID XR_USE_GRAPHICS_API_OPENGL_ES
    MD3D_VERSION="${MD3D_VERSION}")
target_compile_options(megadrivevr PRIVATE -O2)
# native_app_glue's entry point is only referenced by the framework, so keep
# --gc-sections from dropping it.
target_link_options(megadrivevr PRIVATE -u ANativeActivity_onCreate)
target_link_libraries(megadrivevr
    genplus_core native_app_glue openxr_loader
    android log EGL GLESv3 aaudio z)

# Which build this is and where its updates are published, for the updater.
if(NOT APP_VERSION_CODE)
    set(APP_VERSION_CODE 1)
endif()
target_compile_definitions(megadrivevr PRIVATE
    APP_VERSION_CODE=${APP_VERSION_CODE}
    APP_RELEASE_TAG="megadrive-3d-latest"
    APP_APK_NAME="MegaDrive-3D.apk")
