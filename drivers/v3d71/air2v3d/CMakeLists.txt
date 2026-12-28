cmake_minimum_required(VERSION 3.20)
project(air2v3d LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(MESA_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/mesa-v3d" CACHE PATH "Path to Mesa source tree")
set(MESA_BUILD_DIR "${MESA_SRC_DIR}/build" CACHE PATH "Path to Mesa Meson build tree")

find_program(LLVM_CONFIG_BIN llvm-config REQUIRED)
execute_process(
    COMMAND ${LLVM_CONFIG_BIN} --cxxflags
    OUTPUT_VARIABLE LLVM_CXXFLAGS_RAW
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
execute_process(
    COMMAND ${LLVM_CONFIG_BIN} --ldflags --libs core bitreader irreader asmparser passes analysis transformutils scalaropts instcombine --system-libs
    OUTPUT_VARIABLE LLVM_LDFLAGS_RAW
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
# Filter out conflicting -std= flags from llvm-config
string(REGEX REPLACE "-std=c\\+\\+[0-9a-zA-Z]+" "" LLVM_CXXFLAGS_CLEAN "${LLVM_CXXFLAGS_RAW}")
separate_arguments(LLVM_CXXFLAGS_LIST UNIX_COMMAND "${LLVM_CXXFLAGS_CLEAN}")
separate_arguments(LLVM_LDFLAGS_LIST UNIX_COMMAND "${LLVM_LDFLAGS_RAW}")

set(MESA_INCLUDE_DIRS
    ${MESA_SRC_DIR}/include
    ${MESA_BUILD_DIR}/include
    ${MESA_SRC_DIR}/src
    ${MESA_BUILD_DIR}/src
    ${MESA_SRC_DIR}/src/broadcom
    ${MESA_BUILD_DIR}/src/broadcom
    ${MESA_SRC_DIR}/src/broadcom/common
    ${MESA_SRC_DIR}/src/broadcom/compiler
    ${MESA_BUILD_DIR}/src/broadcom/compiler
    ${MESA_SRC_DIR}/src/broadcom/qpu
    ${MESA_SRC_DIR}/src/broadcom/cle
    ${MESA_BUILD_DIR}/src/broadcom/cle
    ${MESA_SRC_DIR}/src/compiler
    ${MESA_BUILD_DIR}/src/compiler
    ${MESA_SRC_DIR}/src/compiler/nir
    ${MESA_BUILD_DIR}/src/compiler/nir
    ${MESA_SRC_DIR}/src/util
    ${MESA_BUILD_DIR}/src/util
    ${MESA_SRC_DIR}/src/util/format
    ${MESA_SRC_DIR}/src/gallium/include
    ${MESA_SRC_DIR}/src/gallium/auxiliary
)

set(MESA_ARCHIVES
    ${MESA_BUILD_DIR}/src/broadcom/compiler/libbroadcom_compiler.a
    ${MESA_BUILD_DIR}/src/broadcom/qpu/libbroadcom_qpu.a
    ${MESA_BUILD_DIR}/src/broadcom/libbroadcom_v3d.a
    ${MESA_BUILD_DIR}/src/broadcom/libbroadcom-v71.a
    ${MESA_BUILD_DIR}/src/broadcom/cle/libbroadcom_cle.a
    ${MESA_BUILD_DIR}/src/compiler/nir/libnir.a
    ${MESA_BUILD_DIR}/src/compiler/libcompiler.a
    ${MESA_BUILD_DIR}/src/util/libmesa_util.a
    ${MESA_BUILD_DIR}/src/util/libmesa_util_simd.a
    ${MESA_BUILD_DIR}/src/c11/impl/libmesa_util_c11.a
    ${MESA_BUILD_DIR}/src/util/blake3/libblake3.a
)

add_library(air2v3d STATIC
    src/air_module.cpp
    src/air_to_nir.cpp
    src/v3d_backend.cpp
    src/air2v3d_api.cpp
)

target_include_directories(air2v3d
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(air2v3d SYSTEM PRIVATE ${MESA_INCLUDE_DIRS}
)

target_compile_definitions(air2v3d PRIVATE
    __STDC_CONSTANT_MACROS
    __STDC_FORMAT_MACROS
    __STDC_LIMIT_MACROS
    HAVE_PTHREAD
    USE_GCC_ATOMIC_BUILTINS
    HAVE___BUILTIN_CLZ
    HAVE___BUILTIN_CLZLL
    HAVE___BUILTIN_CTZ
    HAVE___BUILTIN_FFS
    HAVE___BUILTIN_FFSLL
    HAVE___BUILTIN_POPCOUNT
    HAVE___BUILTIN_POPCOUNTLL
    HAVE___BUILTIN_UNREACHABLE
    HAVE___BUILTIN_EXPECT
    HAVE_FUNC_ATTRIBUTE_PACKED
    HAVE_FUNC_ATTRIBUTE_UNUSED
    HAVE_FUNC_ATTRIBUTE_NORETURN
    HAVE_STRUCT_TIMESPEC
    MESA_DEBUG=0
    UTIL_ARCH_LITTLE_ENDIAN=1
    UTIL_ARCH_BIG_ENDIAN=0
)

target_compile_options(air2v3d PRIVATE
    ${LLVM_CXXFLAGS_LIST}
    -Wall -Wextra -Wno-unused-parameter -Wno-c99-designator -Wno-c++11-narrowing -Wno-missing-field-initializers
    -fno-rtti
)

target_link_libraries(air2v3d PUBLIC
    -Wl,--start-group
    ${MESA_ARCHIVES}
    -Wl,--end-group
    ${LLVM_LDFLAGS_LIST}
    zstd z m pthread dl
)

add_executable(air2v3d-cli src/main.cpp)
target_link_libraries(air2v3d-cli PRIVATE air2v3d)

enable_testing()
add_executable(test_air2v3d tests/test_air2v3d.cpp)
target_link_libraries(test_air2v3d PRIVATE air2v3d)
add_test(NAME air2v3d_suite COMMAND test_air2v3d)
