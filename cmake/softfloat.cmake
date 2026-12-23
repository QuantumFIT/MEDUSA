# Berkeley SoftFloat 3 as the static library medusa_softfloat, for f128 where
# the compiler has no usable binary128 type (arm64 macOS, clang without
# __float128). Fetched at configure time, at the commit the Makefile pins, and
# built from the same file lists as SoftFloat's own build/Linux-x86_64-GCC
# makefile (the one `make init-softfloat` runs), with the same options.
#
# Included by CMakeLists.txt only when f128 takes the SoftFloat route, so a
# build that does not need it never downloads it.

# Keep in sync with SOFTFLOAT_COMMIT and SOFTFLOAT_OPTS in the Makefile while
# both builds exist (test_build_config.sh checks that they agree).
# Not cache entries, so a pin change reaches existing build trees (see
# MEDUSA_MOTOBUDDY_COMMIT in CMakeLists.txt).
set(MEDUSA_SOFTFLOAT_REPO   "https://github.com/ucb-bar/berkeley-softfloat-3.git")
set(MEDUSA_SOFTFLOAT_COMMIT "a0c6494cdc11865811dec815d5c0049fba9d82a8")
# THREAD_LOCAL: the state (exception flags, rounding mode) is per thread, for
# Sylvan's workers; leaf_f128_soft.h declares it so.
set(MEDUSA_SOFTFLOAT_OPTS
    SOFTFLOAT_ROUND_ODD INLINE_LEVEL=5 SOFTFLOAT_FAST_DIV32TO16
    SOFTFLOAT_FAST_DIV64TO32 THREAD_LOCAL=_Thread_local)

FetchContent_Declare(softfloat
  GIT_REPOSITORY ${MEDUSA_SOFTFLOAT_REPO}
  GIT_TAG        ${MEDUSA_SOFTFLOAT_COMMIT})
# SoftFloat has no CMakeLists.txt: this only downloads it.
FetchContent_MakeAvailable(softfloat)

set(_sf_build ${softfloat_SOURCE_DIR}/build/Linux-x86_64-GCC)
file(READ ${_sf_build}/Makefile _sf_mk)
# OBJS_PRIMITIVES and OBJS_OTHERS come from source/, OBJS_SPECIALIZE from
# source/8086-SSE/ (SPECIALIZE_TYPE; it only selects NaN encodings, which
# MEDUSA never uses).
set(_sf_sources "")
foreach(_list PRIMITIVES SPECIALIZE OTHERS)
  string(REGEX MATCH "\nOBJS_${_list} = [^\n]*(\n[^\n]+)*" _block "${_sf_mk}")
  string(REGEX MATCHALL "[A-Za-z0-9_]+\\$\\(OBJ\\)" _objs "${_block}")
  if(NOT _objs)
    message(FATAL_ERROR "cmake/softfloat.cmake: no OBJS_${_list} in ${_sf_build}/Makefile")
  endif()
  set(_dir ${softfloat_SOURCE_DIR}/source)
  if(_list STREQUAL "SPECIALIZE")
    set(_dir ${_dir}/8086-SSE)
  endif()
  foreach(_o IN LISTS _objs)
    string(REPLACE "$(OBJ)" ".c" _c "${_o}")
    list(APPEND _sf_sources ${_dir}/${_c})
  endforeach()
endforeach()

add_library(medusa_softfloat STATIC ${_sf_sources})
target_include_directories(medusa_softfloat
  PRIVATE ${_sf_build} ${softfloat_SOURCE_DIR}/source/8086-SSE
  PUBLIC  ${softfloat_SOURCE_DIR}/source/include)
target_compile_definitions(medusa_softfloat PRIVATE SOFTFLOAT_FAST_INT64 ${MEDUSA_SOFTFLOAT_OPTS})
# Third-party code: built as SoftFloat's makefile builds it, not with MEDUSA's
# warnings or LTO.
target_compile_options(medusa_softfloat PRIVATE -O2 -w)
set_target_properties(medusa_softfloat PROPERTIES
  INTERPROCEDURAL_OPTIMIZATION OFF POSITION_INDEPENDENT_CODE ON)
list(LENGTH _sf_sources _sf_n)
message(STATUS "f128: Berkeley SoftFloat ${MEDUSA_SOFTFLOAT_COMMIT} (${_sf_n} files, built here)")
