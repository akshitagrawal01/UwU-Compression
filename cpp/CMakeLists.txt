cmake_minimum_required(VERSION 3.16...3.31)
project(uwu_compression VERSION 3.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type (Release, Debug, RelWithDebInfo, MinSizeRel)" FORCE)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    message(FATAL_ERROR "cl.exe is not supported (the code uses GCC/Clang built-ins). Use MSYS2 g++ or clang++.")
endif()

# Output bytes and pixels are the same for every choice; only the speed and the needed CPU differ.
#   native    tune for this PC (default; never publish such a build)
#   portable  baseline of the target: any x86-64 or any ARM64 CPU
#   avx2      x86-64-v3: PCs since about 2013
if(NOT SKBUILD)
    set(default_arch native)
elseif(WIN32)
    set(default_arch avx2)      # has the CPU check below
else()
    set(default_arch portable)  # Linux x86-64 wheels get an extra AVX2 library
endif()
set(CODEC_ARCH "${default_arch}" CACHE STRING "native, portable or avx2")
set_property(CACHE CODEC_ARCH PROPERTY STRINGS native portable avx2)
option(PORTABLE "Same as -DCODEC_ARCH=portable" OFF)
option(CODEC_BUILD_CLI "Build codec_cli" ON)
option(CODEC_BUILD_LINUX_DESKTOP "Build the gdk-pixbuf loader and thumbnailer in integrations/linux" OFF)
if(PORTABLE)
    set(CODEC_ARCH portable)
endif()

find_package(Threads REQUIRED)

# Every codec*.cpp is part of the codec; codec_capi*.cpp is the C interface of the shared library.
file(GLOB CORE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/codec*.cpp)
file(GLOB CAPI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/codec_capi*.cpp)
list(REMOVE_ITEM CORE_SOURCES ${CAPI_SOURCES})

include(CheckCXXCompilerFlag)
set(ARCH_FLAGS "")
if(CODEC_ARCH STREQUAL "native")
    check_cxx_compiler_flag("-march=native" COMPILER_SUPPORTS_MARCH_NATIVE)
    if(COMPILER_SUPPORTS_MARCH_NATIVE)
        set(ARCH_FLAGS -march=native)
    endif()
elseif(CODEC_ARCH STREQUAL "avx2")
    set(ARCH_FLAGS -march=x86-64-v3)
elseif(NOT CODEC_ARCH STREQUAL "portable")
    message(FATAL_ERROR "CODEC_ARCH must be native, portable or avx2, not '${CODEC_ARCH}'")
endif()

# Everything except the CPU choice.
add_library(codec_base_options INTERFACE)
target_include_directories(codec_base_options INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(codec_base_options INTERFACE Threads::Threads)
# No FMA contraction: it would change the decoded pixels. (GCC and Clang turn it on by default on ARM64.)
target_compile_options(codec_base_options INTERFACE
    -ffp-contract=off -fno-math-errno -Wall -Wextra $<$<CONFIG:Release>:-O3>)
if(MINGW)
    target_link_options(codec_base_options INTERFACE -static)
endif()
add_library(codec_options INTERFACE)
target_link_libraries(codec_options INTERFACE codec_base_options)
target_compile_options(codec_options INTERFACE ${ARCH_FLAGS})

add_library(codec_core OBJECT ${CORE_SOURCES})
target_link_libraries(codec_core PUBLIC codec_options)
set_target_properties(codec_core PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

add_library(codec_native SHARED $<TARGET_OBJECTS:codec_core> ${CAPI_SOURCES})
target_link_libraries(codec_native PRIVATE codec_options)
# codec_cpp.py loads codec_native.dll / codec_native.so / codec_native.dylib without a "lib" prefix.
set_target_properties(codec_native PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if(APPLE)
    set_target_properties(codec_native PROPERTIES SUFFIX ".dylib")
endif()

if(CODEC_BUILD_CLI)
    add_executable(codec_cli $<TARGET_OBJECTS:codec_core> main_cli.cpp)
    target_link_libraries(codec_cli PRIVATE codec_options)
endif()

# Windows AVX2 builds refuse to load on an older CPU instead of crashing. The check itself must run anywhere.
if(WIN32 AND CODEC_ARCH STREQUAL "avx2")
    foreach(tgt codec_native codec_cli)
        if(TARGET ${tgt})
            add_library(${tgt}_cpu_check OBJECT cpu_check.cpp)
            target_compile_options(${tgt}_cpu_check PRIVATE -O2 -march=x86-64 -Wall -Wextra)
            target_sources(${tgt} PRIVATE $<TARGET_OBJECTS:${tgt}_cpu_check>)
        endif()
    endforeach()
    target_compile_definitions(codec_native_cpu_check PRIVATE CODEC_CPU_CHECK_DLL)
endif()

if(CODEC_BUILD_LINUX_DESKTOP)
    add_subdirectory(../integrations/linux linux_desktop)
endif()

# Python wheel (pyproject.toml, scikit-build-core).
if(SKBUILD)
    # A finished library, such as the profile-guided release DLL, can be packed instead of the one built here.
    set(CODEC_PREBUILT_LIB "" CACHE FILEPATH "Pack this library in the wheel")
    if(CODEC_PREBUILT_LIB)
        install(FILES "${CODEC_PREBUILT_LIB}" DESTINATION uwu_codec/cpp
                RENAME "codec_native${CMAKE_SHARED_LIBRARY_SUFFIX}")
    else()
        install(TARGETS codec_native RUNTIME DESTINATION uwu_codec/cpp LIBRARY DESTINATION uwu_codec/cpp)
    endif()
    # Linux has no clean way to refuse a library on an old CPU, so the wheel has both and uwu_codec chooses.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        add_library(codec_native_avx2 SHARED ${CORE_SOURCES} ${CAPI_SOURCES})
        target_link_libraries(codec_native_avx2 PRIVATE codec_base_options)
        target_compile_options(codec_native_avx2 PRIVATE -march=x86-64-v3)
        set_target_properties(codec_native_avx2 PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden
                              VISIBILITY_INLINES_HIDDEN ON)
        install(TARGETS codec_native_avx2 LIBRARY DESTINATION uwu_codec/cpp)
    endif()
    install(FILES ../codec_cpp.py DESTINATION uwu_codec)
endif()
