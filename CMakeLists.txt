# ==============================================================================
# MEDUSA - CMake build
#
# Every variant of the simulator is its own target, and all of them can be built
# and tested from one build tree:
#
#   cmake -B build/release                     # Release: -O2 -g + LTO
#   cmake --build build/release -j
#   ctest --test-dir build/release -L pr -j    # what CI runs on every PR
#
#   cmake -B build/debug -DCMAKE_BUILD_TYPE=Debug                 # -O0 -g
#   cmake -B build/coverage -DCMAKE_BUILD_TYPE=Debug -DMEDUSA_COVERAGE=ON
#
# Variants (backend x leaf type x gate implementation):
#   medusa_buddy_doubles_{f32,f64,f80,f128}   MEDUSA_buddy_doubles_<t>
#   medusa_buddy_gmp                          MEDUSA_buddy_gmp
#   ..._cxx                                   the same with the C++ gate path
#                                             (and MOSF for the float builds)
#   medusa_sylvan_doubles_<t>, medusa_sylvan_gmp   with -DMEDUSA_SYLVAN=ON
#
# The Makefile remains the reference build until CI has moved over; flags here
# match it: the MEDUSA sources get -O2 -g (Release) or -O0 -g
# -fno-omit-frame-pointer (Debug), no -DNDEBUG, and LTO in Release; MoToBuddy
# and Sylvan keep CMake's Release flags (-O3 -DNDEBUG), or RelWithDebInfo's in
# Debug, exactly as `make init` builds them.
# ==============================================================================

cmake_minimum_required(VERSION 3.21)
project(MEDUSA LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Release or Debug" FORCE)
endif()
set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Release Debug)
if(NOT CMAKE_BUILD_TYPE MATCHES "^(Release|Debug)$")
  message(FATAL_ERROR "CMAKE_BUILD_TYPE must be Release or Debug, not '${CMAKE_BUILD_TYPE}'")
endif()

# ------------------------------------------------------------------------------
# Options
# ------------------------------------------------------------------------------
set(MEDUSA_FLOAT_TYPES "f32;f64;f80;f128" CACHE STRING
    "Float leaf types to build (subset of f32;f64;f80;f128)")
option(MEDUSA_GMP        "Build the algebraic GMP leaf variants"               ON)
option(MEDUSA_CXX_GATES  "Also build every variant with the C++ gate path"     ON)
option(MEDUSA_SYLVAN     "Build the optional Sylvan backend variants"          OFF)
option(MEDUSA_LTO        "Link-time optimisation in Release"                   ON)
option(MEDUSA_COVERAGE   "gcov instrumentation (requires CMAKE_BUILD_TYPE=Debug)" OFF)

# Float leaf types: reject anything else here, with a clear message, rather than
# later (gmp would register its variant twice; f16 would hit an #error).
foreach(_t IN LISTS MEDUSA_FLOAT_TYPES)
  if(NOT _t MATCHES "^(f32|f64|f80|f128)$")
    message(FATAL_ERROR "MEDUSA_FLOAT_TYPES: unknown float leaf type '${_t}' "
                        "(use a subset of f32;f64;f80;f128; the GMP variant is MEDUSA_GMP)")
  endif()
endforeach()
list(REMOVE_DUPLICATES MEDUSA_FLOAT_TYPES)
if(NOT MEDUSA_FLOAT_TYPES AND NOT MEDUSA_GMP)
  message(FATAL_ERROR "Nothing to build: MEDUSA_FLOAT_TYPES is empty and MEDUSA_GMP is OFF")
endif()
option(MEDUSA_DEBUG_LOG  "Compile in the MEDUSA_DEBUG runtime event log"       OFF)
option(MEDUSA_TESTS      "Build the test harnesses and register CTest tests"   ON)
set(MEDUSA_F128_SOFTFLOAT "AUTO" CACHE STRING
    "f128 on Berkeley SoftFloat (fetched and built here): AUTO = only where there is no native binary128, ON, OFF")
set_property(CACHE MEDUSA_F128_SOFTFLOAT PROPERTY STRINGS AUTO ON OFF)
# Any of CMake's boolean spellings (on, 1, TRUE, no, ...) for ON and OFF.
string(TOUPPER "${MEDUSA_F128_SOFTFLOAT}" _sf_mode)
if(_sf_mode MATCHES "^(ON|YES|Y|TRUE|1)$")
  set(_sf_mode ON)
elseif(_sf_mode MATCHES "^(OFF|NO|N|FALSE|0)$")
  set(_sf_mode OFF)
elseif(NOT _sf_mode STREQUAL "AUTO")
  message(FATAL_ERROR "MEDUSA_F128_SOFTFLOAT must be AUTO, ON or OFF, not '${MEDUSA_F128_SOFTFLOAT}'")
endif()
set(MEDUSA_LEAF_ABS_EPS "" CACHE STRING "Override LEAF_ABS_EPS (empty = per-type default)")
set(MEDUSA_LEAF_REL_EPS "" CACHE STRING "Override LEAF_REL_EPS (empty = per-type default)")
set(MEDUSA_STRESS_LEVEL 2 CACHE STRING "STRESS_LEVEL for the stress-test harnesses")
set(MEDUSA_TEST_TIMEOUT_MAX 0 CACHE STRING
    "Upper bound on every CTest timeout in seconds (0 = none); CI sets it below the job's own limit")

set(MEDUSA_MOTOBUDDY_REPO   "https://github.com/VeriFIT/MoToBuddy.git" CACHE STRING "")
# The pins are plain variables, not cache entries: a cache entry keeps the
# value of the first configure, so an existing tree would go on fetching the
# old commit after a pin change. (For a local checkout, set
# FETCHCONTENT_SOURCE_DIR_MOTOBUDDY / _SYLVAN / _SOFTFLOAT instead.)
# Keep in sync with MOTOBUDDY_COMMIT in the Makefile while both builds exist.
set(MEDUSA_MOTOBUDDY_COMMIT "3f9b6b412493be23b437ae82a596fdd198b161e4")
set(MEDUSA_SYLVAN_TAG       "v1.8.1")

if(MEDUSA_COVERAGE AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  message(FATAL_ERROR "MEDUSA_COVERAGE=ON needs CMAKE_BUILD_TYPE=Debug (line attribution needs -O0)")
endif()

# ------------------------------------------------------------------------------
# Dependencies. Their flags are fixed here, before they are added: CMake's
# Release defaults (-O3 -DNDEBUG), and RelWithDebInfo's (-O2 -g -DNDEBUG) in a
# Debug build - what `make init` / `make init BUILD=debug` produce. The
# MEDUSA flags are set further down; per-config flag variables are directory
# scoped, so the dependencies keep these.
# ------------------------------------------------------------------------------
set(CMAKE_C_FLAGS_DEBUG   "-O2 -g -DNDEBUG")
set(CMAKE_CXX_FLAGS_DEBUG "-O2 -g -DNDEBUG")

include(FetchContent)
set(BUDDY_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(motobuddy
  GIT_REPOSITORY ${MEDUSA_MOTOBUDDY_REPO}
  GIT_TAG        ${MEDUSA_MOTOBUDDY_COMMIT})
FetchContent_MakeAvailable(motobuddy)

if(MEDUSA_SYLVAN)
  set(SYLVAN_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SYLVAN_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
  # Sylvan's package-config step assumes it is the top-level project; the
  # patch makes it subproject-safe (see cmake/patch_sylvan.cmake). A local
  # FETCHCONTENT_SOURCE_DIR_SYLVAN skips PATCH_COMMAND, so point that at a
  # tree the script has been run on. Lace (v1.4.1) is fetched by Sylvan itself.
  FetchContent_Declare(sylvan
    GIT_REPOSITORY https://github.com/trolando/sylvan.git
    GIT_TAG        ${MEDUSA_SYLVAN_TAG}
    PATCH_COMMAND  ${CMAKE_COMMAND} -P ${CMAKE_SOURCE_DIR}/cmake/patch_sylvan.cmake
    UPDATE_DISCONNECTED ON)
  FetchContent_MakeAvailable(sylvan)
endif()

find_library(GMP_LIBRARY gmp REQUIRED)
find_path(GMP_INCLUDE_DIR gmp.h REQUIRED)
if(EMSCRIPTEN)
  # The Wasm build (.github/workflows/wasm.yml) has no threads (no -pthread);
  # nothing outside Sylvan uses them, and Sylvan is not built for Wasm.
  if(MEDUSA_SYLVAN)
    message(FATAL_ERROR "MEDUSA_SYLVAN needs threads, which the Emscripten build does not have")
  endif()
  add_library(Threads::Threads INTERFACE IMPORTED)
else()
  find_package(Threads REQUIRED)
endif()

# ------------------------------------------------------------------------------
# MEDUSA flags (this directory and below)
# ------------------------------------------------------------------------------
set(CMAKE_C_FLAGS_RELEASE   "-O2 -g")
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -g")
set(CMAKE_C_FLAGS_DEBUG     "-O0 -g -fno-omit-frame-pointer")
set(CMAKE_CXX_FLAGS_DEBUG   "-O0 -g -fno-omit-frame-pointer")

set(MEDUSA_IPO OFF)
if(MEDUSA_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT MEDUSA_IPO OUTPUT _ipo_msg LANGUAGES C CXX)
  if(NOT MEDUSA_IPO)
    message(WARNING "LTO requested but not supported: ${_ipo_msg}")
  endif()
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# GCC in C++ mode (-std=c++17, not gnu++17) accepts the q suffix of the
# __float128 literals in the f128 leaf header (1.0q) only with
# -fext-numeric-literals. Other compilers do not know the flag, and clang
# rejects it as an unknown argument (Apple clang's C++ gate variants failed on
# it); they get none.
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fext-numeric-literals MEDUSA_CXX_EXT_NUMERIC_LITERALS)
set(MEDUSA_CXX_LITERAL_FLAGS "")
if(MEDUSA_CXX_EXT_NUMERIC_LITERALS)
  set(MEDUSA_CXX_LITERAL_FLAGS -fext-numeric-literals)
endif()

set(SRC        ${CMAKE_SOURCE_DIR}/src)
set(IFACE      ${SRC}/interface_implementations)
set(BACKENDS   ${IFACE}/backends)
set(LEAF_PRIM  ${IFACE}/leaf_primitives)
set(LEAVES     ${IFACE}/leaves)

# f128 is IEEE binary128: __float128 with glibc's *f128 functions (x86_64,
# ppc64le), or long double where that is binary128 (aarch64, riscv64, s390x
# Linux) - neither needs libquadmath. Without glibc (musl, FreeBSD, macOS on
# x86_64 with GCC) the leaf header falls back to GCC's libquadmath, which the
# f128 variants then link (MEDUSA_F128_LIBS). Where none of that works (arm64
# macOS, clang without __float128, no libquadmath), f128 runs on Berkeley
# SoftFloat instead, fetched and built here (cmake/softfloat.cmake) - unless
# MEDUSA_F128_SOFTFLOAT=OFF, which stops with the reason. =ON takes SoftFloat
# even where native binary128 works (to test it there).
set(MEDUSA_F128_LIBS "")
# In the cache (INTERNAL, set on every configure) for the platform probe.
set(MEDUSA_F128_USES_SOFTFLOAT OFF CACHE INTERNAL "f128 runs on Berkeley SoftFloat")
if("f128" IN_LIST MEDUSA_FLOAT_TYPES)
  set(_f128_why "")
  if(_sf_mode STREQUAL "ON")
    set(_f128_why "MEDUSA_F128_SOFTFLOAT=ON")
  else()
    # Which route the header takes is asked of the header itself (it compiles
    # cmake/check_f128_route.c only on the libquadmath route), not inferred
    # from a failed link: a toolchain whose try_compile builds static
    # libraries does not link at all, and would pass the plain check without
    # libquadmath.
    try_compile(MEDUSA_F128_QUADMATH_ROUTE ${CMAKE_BINARY_DIR}/check_f128_route
      SOURCES ${CMAKE_SOURCE_DIR}/cmake/check_f128_route.c
      COMPILE_DEFINITIONS -DLEAF_FLOAT_TYPE=3
      CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${LEAF_PRIM}")
    set(_f128_link m)
    if(MEDUSA_F128_QUADMATH_ROUTE)
      find_library(MEDUSA_QUADMATH_LIBRARY quadmath HINTS ${CMAKE_C_IMPLICIT_LINK_DIRECTORIES})
      if(MEDUSA_QUADMATH_LIBRARY)
        set(_f128_link ${MEDUSA_QUADMATH_LIBRARY} m)
      else()
        set(_f128_why "without glibc's *f128 functions the f128 leaf uses GCC's "
                      "libquadmath, and no libquadmath was found")
        string(CONCAT _f128_why ${_f128_why})
      endif()
    endif()
    if(NOT _f128_why)
      try_compile(MEDUSA_F128_WORKS ${CMAKE_BINARY_DIR}/check_f128
        SOURCES ${CMAKE_SOURCE_DIR}/cmake/check_f128.c
        COMPILE_DEFINITIONS -DLEAF_FLOAT_TYPE=3
        CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${LEAF_PRIM}"
        LINK_LIBRARIES ${_f128_link}
        OUTPUT_VARIABLE _f128_out)
      if(NOT MEDUSA_F128_WORKS)
        string(REGEX MATCH "LEAF_FLOAT_TYPE=3 \\(f128[^\"]*" _f128_why "${_f128_out}")
        if(NOT _f128_why)
          set(_f128_why "the f128 check program (cmake/check_f128.c) does not build:\n${_f128_out}")
        endif()
      endif()
    endif()
    # SoftFloat stands in only where binary128 itself is missing: the
    # header's #error for no binary128 type or no *f128 functions, or no
    # libquadmath. Any other failure of the check (bad flags, a broken
    # sysroot) stops here as before, rather than quietly testing SoftFloat.
    if(_f128_why AND NOT _f128_why MATCHES "needs an IEEE binary128 type|needs glibc's roundf128|no libquadmath was found")
      message(FATAL_ERROR "f128 does not build here: ${_f128_why}\n"
        "Configure with the other leaf types, e.g. -DMEDUSA_FLOAT_TYPES=\"f32;f64;f80\".")
    endif()
    if(_f128_why AND _sf_mode STREQUAL "OFF")
      message(FATAL_ERROR "f128 does not build here: ${_f128_why}\n"
        "Configure with MEDUSA_F128_SOFTFLOAT=AUTO (f128 on Berkeley SoftFloat), or with "
        "the other leaf types, e.g. -DMEDUSA_FLOAT_TYPES=\"f32;f64;f80\".")
    endif()
  endif()
  if(_f128_why)
    set(MEDUSA_F128_USES_SOFTFLOAT ON CACHE INTERNAL "f128 runs on Berkeley SoftFloat")
    # The reason's first sentence: the header's #error goes on to suggest
    # what to do, which this has just done.
    string(REGEX REPLACE "\\. .*" "" _f128_short "${_f128_why}")
    message(STATUS "f128: on Berkeley SoftFloat, fetched and built here (${_f128_short})")
    # leaf_f128_soft.h has an #error for this too; say it before anything builds.
    if(NOT "${MEDUSA_LEAF_ABS_EPS}${MEDUSA_LEAF_REL_EPS}" STREQUAL "")
      message(FATAL_ERROR "MEDUSA_LEAF_ABS_EPS / MEDUSA_LEAF_REL_EPS cannot be overridden "
        "for f128 on SoftFloat: its constants are fixed binary128 bit patterns. Leave them "
        "empty, or configure without f128 (-DMEDUSA_FLOAT_TYPES=\"f32;f64;f80\").")
    endif()
    include(${CMAKE_SOURCE_DIR}/cmake/softfloat.cmake)
    set(MEDUSA_F128_LIBS medusa_softfloat)
  elseif(MEDUSA_F128_QUADMATH_ROUTE)
    set(MEDUSA_F128_LIBS ${MEDUSA_QUADMATH_LIBRARY})
    message(STATUS "f128: __float128 with libquadmath (${MEDUSA_QUADMATH_LIBRARY})")
  endif()
endif()

file(GLOB MEDUSA_ENGINE_SOURCES CONFIGURE_DEPENDS ${SRC}/*.c)
list(REMOVE_ITEM MEDUSA_ENGINE_SOURCES ${SRC}/main.c)
if(NOT MEDUSA_DEBUG_LOG)
  # medusa_debug.h provides inline no-ops when MEDUSA_DEBUG is off.
  list(REMOVE_ITEM MEDUSA_ENGINE_SOURCES ${SRC}/medusa_debug.c)
endif()

# The C++ gate path compiles gates.c / gates_symb.c as C++. A source file has
# one language per directory, and the C variants need them as C, so the C++
# variants compile one-line wrappers that include the originals. Includes inside
# gates.c still resolve relative to src/, as with the Makefile's `g++ -x c++`.
set(_cxx_wrap_dir ${CMAKE_BINARY_DIR}/cxx_gates)
foreach(_g gates gates_symb)
  file(CONFIGURE OUTPUT ${_cxx_wrap_dir}/${_g}.cpp
       CONTENT "/* generated: ${_g}.c compiled as C++ (MEDUSA C++ gate path) */\n#include \"${SRC}/${_g}.c\"\n")
endforeach()

# Applied to every MEDUSA target (simulators and test harnesses).
function(medusa_common_target_settings tgt)
  if(MEDUSA_IPO)
    set_property(TARGET ${tgt} PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  endif()
  if(MEDUSA_COVERAGE)
    target_compile_options(${tgt} PRIVATE --coverage)
    target_link_options(${tgt} PRIVATE --coverage)
    # As the Makefile's COVERAGE=1: lets test_sim_errors flush the counters
    # before its expected aborts.
    target_compile_definitions(${tgt} PRIVATE MEDUSA_COVERAGE)
  endif()
endfunction()

# ------------------------------------------------------------------------------
# medusa_variant(<name> BACKEND buddy|sylvan LEAF f32|f64|f80|f128|gmp [CXX])
#
# Defines
#   medusa_cfg_<name>   INTERFACE: include order, -D / -include, link libraries
#   medusa_core_<name>  STATIC: everything except main.c (what tests link)
#   medusa_<name>       the simulator, OUTPUT_NAME MEDUSA_<name>
# ------------------------------------------------------------------------------
function(medusa_variant name)
  cmake_parse_arguments(V "CXX" "BACKEND;LEAF" "" ${ARGN})

  if(V_LEAF STREQUAL "gmp")
    set(_leaf_hdr ${LEAF_PRIM}/leaf_primitive_mpz.h)
    set(_leaf_src ${LEAF_PRIM}/leaf_primitive_mpz.c ${LEAVES}/leaf_algebraic_mpz.c)
    set(_defs LEAF_BACKEND_GMP)
  else()
    string(REPLACE "f32" "0" _ft "${V_LEAF}")
    string(REPLACE "f64" "1" _ft "${_ft}")
    string(REPLACE "f80" "2" _ft "${_ft}")
    string(REPLACE "f128" "3" _ft "${_ft}")
    set(_leaf_hdr ${LEAF_PRIM}/leaf_primitive_double.h)
    set(_leaf_src ${LEAF_PRIM}/leaf_primitive_double.c ${LEAVES}/leaf_reim_double.c)
    set(_defs LEAF_BACKEND_DOUBLES LEAF_FLOAT_TYPE=${_ft})
    # Test for emptiness, not truth: 0 (or OFF) is a valid epsilon, and the
    # Makefile passes it through too.
    if(NOT "${MEDUSA_LEAF_ABS_EPS}" STREQUAL "")
      list(APPEND _defs LEAF_ABS_EPS=${MEDUSA_LEAF_ABS_EPS})
    endif()
    if(NOT "${MEDUSA_LEAF_REL_EPS}" STREQUAL "")
      list(APPEND _defs LEAF_REL_EPS=${MEDUSA_LEAF_REL_EPS})
    endif()
  endif()

  set(cfg medusa_cfg_${name})
  add_library(${cfg} INTERFACE)
  if(V_BACKEND STREQUAL "sylvan")
    set(_iface_hdr ${BACKENDS}/interface_sylvan.h)
    set(_iface_src ${BACKENDS}/interface_sylvan.c)
    list(APPEND _defs SYLVAN_BACKEND)
    target_include_directories(${cfg} INTERFACE ${BACKENDS}/sylvan_compat)
    target_link_libraries(${cfg} INTERFACE sylvan::sylvan)
  else()
    set(_iface_hdr ${BACKENDS}/interface_motobuddy.h)
    set(_iface_src ${BACKENDS}/interface_motobuddy.c)
    # MoToBuddy's headers (bdd.h, mtbdd.h) must come before src/: src/mtbdd.h
    # would otherwise shadow lib's mtbdd.h for files outside src/.
    # ${CMAKE_BINARY_DIR}/include is where MoToBuddy, built as part of this
    # project, puts the headers it downloads (nlohmann/json): the CMake
    # counterpart of the Makefile's lib/MoToBuddy/build/include.
    target_include_directories(${cfg} INTERFACE
      ${motobuddy_SOURCE_DIR}/src ${motobuddy_BINARY_DIR}/src ${CMAKE_BINARY_DIR}/include)
    target_link_libraries(${cfg} INTERFACE buddy)
  endif()
  target_include_directories(${cfg} INTERFACE
    ${SRC} ${IFACE}/inc ${BACKENDS} ${LEAF_PRIM} ${LEAVES} ${GMP_INCLUDE_DIR})
  if(MEDUSA_DEBUG_LOG)
    list(APPEND _defs MEDUSA_DEBUG)
  endif()
  target_compile_definitions(${cfg} INTERFACE ${_defs})
  target_compile_options(${cfg} INTERFACE
    "SHELL:-include ${_leaf_hdr}" "SHELL:-include ${_iface_hdr}"
    $<$<COMPILE_LANGUAGE:CXX>:${MEDUSA_CXX_LITERAL_FLAGS}>)
  target_link_libraries(${cfg} INTERFACE ${GMP_LIBRARY} Threads::Threads m)
  if(V_LEAF STREQUAL "f128" AND MEDUSA_F128_LIBS)
    # libquadmath, only where the leaf header falls back to it (no glibc), or
    # SoftFloat (which also brings its include directory)
    target_link_libraries(${cfg} INTERFACE ${MEDUSA_F128_LIBS})
  endif()
  if(V_LEAF STREQUAL "f128" AND MEDUSA_F128_USES_SOFTFLOAT)
    target_compile_definitions(${cfg} INTERFACE LEAF_F128_SOFTFLOAT)
  endif()

  set(_engine ${MEDUSA_ENGINE_SOURCES})
  if(V_CXX)
    list(REMOVE_ITEM _engine ${SRC}/gates.c ${SRC}/gates_symb.c)
    list(APPEND _engine ${_cxx_wrap_dir}/gates.cpp ${_cxx_wrap_dir}/gates_symb.cpp)
  endif()
  set(core medusa_core_${name})
  add_library(${core} STATIC ${_engine} ${_iface_src} ${_leaf_src})
  target_link_libraries(${core} PUBLIC ${cfg})
  set_target_properties(${core} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON
                                           CXX_EXTENSIONS OFF)
  medusa_common_target_settings(${core})

  set(exe medusa_${name})
  set(_main ${SRC}/main.c)
  if(V_CXX AND NOT V_LEAF STREQUAL "gmp" AND V_BACKEND STREQUAL "buddy")
    # MOSF (JSON input) exists only on the MoToBuddy float builds.
    list(APPEND _main ${SRC}/sim_mosf.cpp)
  endif()
  add_executable(${exe} ${_main})
  target_link_libraries(${exe} PRIVATE ${core})
  if(V_CXX AND NOT V_LEAF STREQUAL "gmp" AND V_BACKEND STREQUAL "buddy")
    target_compile_definitions(${exe} PRIVATE USE_MOSF)
  endif()
  set_target_properties(${exe} PROPERTIES OUTPUT_NAME MEDUSA_${name}
                                          CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON
                                          CXX_EXTENSIONS OFF LINKER_LANGUAGE CXX)
  medusa_common_target_settings(${exe})
  set_property(GLOBAL APPEND PROPERTY MEDUSA_VARIANTS ${name})
endfunction()

set(_leaves ${MEDUSA_FLOAT_TYPES})
if(MEDUSA_GMP)
  list(APPEND _leaves gmp)
endif()
foreach(_l IN LISTS _leaves)
  if(_l STREQUAL "gmp")
    set(_n gmp)
  else()
    set(_n doubles_${_l})
  endif()
  medusa_variant(buddy_${_n} BACKEND buddy LEAF ${_l})
  if(MEDUSA_CXX_GATES)
    medusa_variant(buddy_${_n}_cxx BACKEND buddy LEAF ${_l} CXX)
  endif()
  if(MEDUSA_SYLVAN)
    medusa_variant(sylvan_${_n} BACKEND sylvan LEAF ${_l})
  endif()
endforeach()

# ./MEDUSA, as `make` creates it.
if(TARGET medusa_buddy_doubles_f128)
  add_custom_command(TARGET medusa_buddy_doubles_f128 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink MEDUSA_buddy_doubles_f128
            ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/MEDUSA
    VERBATIM)
endif()

if(MEDUSA_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

get_property(_variants GLOBAL PROPERTY MEDUSA_VARIANTS)
message(STATUS "MEDUSA ${CMAKE_BUILD_TYPE}: LTO=${MEDUSA_IPO} coverage=${MEDUSA_COVERAGE} "
               "debug-log=${MEDUSA_DEBUG_LOG}")
message(STATUS "MEDUSA variants: ${_variants}")
