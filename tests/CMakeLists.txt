# ==============================================================================
# MEDUSA tests under CTest.
#
# Labels map onto the CI jobs:
#   pr       tests.yml "MoToBuddy (default product)": make test,
#            test-unit-leaf-types, test-grover
#   cxx      tests.yml "C++ gate implementations": make test / test-grover
#            USE_CXX=1
#   memory   tests.yml "Stress and leak checks": test-stress, test-leaks
#            (valgrind, so `valgrind` must be installed)
#   sylvan   tests.yml "Sylvan": test-sylvan (needs -DMEDUSA_SYLVAN=ON)
#   nightly  nightly.yml: the slow suites
#
#   ctest --test-dir build/release -L pr -j8
#
# C harnesses run in their own directory under test-work/, with benchmarks/ and
# tests/ linked in (they open inputs relative to the repository root), so they
# can run in parallel. The shell suites each run the simulator in a directory
# of their own (.test-work/<suite>_<pid> in the source tree), so they run in
# parallel too - also across build trees and concurrent ctest runs.
#
# The configure_* tests configure MEDUSA again in a scratch tree and check that
# bad variant lists are refused and that tests a configuration cannot run are
# registered as disabled (tests/check_configure.cmake).
# ==============================================================================

set(TEST_SRC ${CMAKE_SOURCE_DIR}/tests)
set(WORK_ROOT ${CMAKE_BINARY_DIR}/test-work)

function(medusa_workdir out name)
  set(dir ${WORK_ROOT}/${name})
  file(MAKE_DIRECTORY ${dir})
  foreach(link benchmarks tests)
    # Recreated on every configure: if the checkout has moved, the old link
    # dangles and EXISTS (which follows links) is false while the path is
    # still taken. CMake 3.28's CREATE_LINK replaces it anyway; removing it
    # first does not depend on that.
    if(IS_SYMLINK ${dir}/${link})
      file(REMOVE ${dir}/${link})
    endif()
    if(NOT EXISTS ${dir}/${link})
      file(CREATE_LINK ${CMAKE_SOURCE_DIR}/${link} ${dir}/${link} SYMBOLIC)
    endif()
  endforeach()
  set(${out} ${dir} PARENT_SCOPE)
endfunction()

# medusa_harness(<target> <source> <variant> [defines...])
function(medusa_harness tgt src variant)
  if(NOT TARGET medusa_core_${variant})
    return()
  endif()
  add_executable(${tgt} ${TEST_SRC}/${src})
  target_link_libraries(${tgt} PRIVATE medusa_core_${variant})
  target_include_directories(${tgt} PRIVATE ${TEST_SRC})
  if(ARGN)
    target_compile_definitions(${tgt} PRIVATE ${ARGN})
  endif()
  set_target_properties(${tgt} PROPERTIES LINKER_LANGUAGE CXX)
  medusa_common_target_settings(${tgt})
endfunction()

# A test whose variant is not configured (e.g. MEDUSA_GMP=OFF) is registered
# anyway, disabled, so ctest lists it as "Not Run (Disabled)" rather than the
# suite quietly running less; the end of this file warns about them.
function(medusa_disabled_test name labels)
  add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -E false)
  set_tests_properties(${name} PROPERTIES LABELS "${labels}" DISABLED TRUE)
  set_property(GLOBAL APPEND PROPERTY MEDUSA_DISABLED_TESTS ${name})
endfunction()

# Timeout for a test: its own, else 900 s, capped by MEDUSA_TEST_TIMEOUT_MAX.
function(medusa_timeout out t)
  if(NOT t)
    set(t 900)
  endif()
  if(MEDUSA_TEST_TIMEOUT_MAX GREATER 0 AND t GREATER MEDUSA_TEST_TIMEOUT_MAX)
    set(t ${MEDUSA_TEST_TIMEOUT_MAX})
  endif()
  set(${out} ${t} PARENT_SCOPE)
endfunction()

# medusa_c_test(<name> <target> LABELS ... [TIMEOUT s] [WRAP cmd...])
function(medusa_c_test name tgt)
  cmake_parse_arguments(T "" "TIMEOUT" "LABELS;WRAP" ${ARGN})
  if(NOT TARGET ${tgt})
    medusa_disabled_test(${name} "${T_LABELS}")
    return()
  endif()
  medusa_workdir(dir ${name})
  add_test(NAME ${name} COMMAND ${T_WRAP} $<TARGET_FILE:${tgt}> WORKING_DIRECTORY ${dir})
  medusa_timeout(T_TIMEOUT "${T_TIMEOUT}")
  set_tests_properties(${name} PROPERTIES LABELS "${T_LABELS}" TIMEOUT ${T_TIMEOUT})
endfunction()

# medusa_sh_test(<name> <script> LABELS ... [NEEDS targets...] [ENV k=v...] [TIMEOUT s])
function(medusa_sh_test name script)
  cmake_parse_arguments(T "" "TIMEOUT" "LABELS;NEEDS;ENV" ${ARGN})
  foreach(t IN LISTS T_NEEDS)
    if(NOT TARGET ${t})
      medusa_disabled_test(${name} "${T_LABELS}")
      return()
    endif()
  endforeach()
  medusa_timeout(T_TIMEOUT "${T_TIMEOUT}")
  # No lock: each suite runs the simulator in its own .test-work/ directory.
  add_test(NAME ${name} COMMAND bash ${TEST_SRC}/${script}
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(${name} PROPERTIES LABELS "${T_LABELS}" TIMEOUT ${T_TIMEOUT}
                       ENVIRONMENT "${T_ENV}")
endfunction()

set(BIN ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})

# ------------------------------------------------------------------------------
# MoToBuddy C harnesses, C and C++ gate paths
# ------------------------------------------------------------------------------
set(_gate_paths "")
# The whole matrix is registered whatever is configured: the helpers disable a
# test whose variant is not built, so `ctest -L cxx` on a tree configured with
# MEDUSA_CXX_GATES=OFF lists the C++ tests as disabled instead of finding none.
set(_all_float_types f32 f64 f80 f128)
list(APPEND _gate_paths "|pr" "_cxx|cxx")

foreach(_gp IN LISTS _gate_paths)
  string(REPLACE "|" ";" _gp "${_gp}")
  list(GET _gp 0 sfx)
  list(GET _gp 1 lbl)

  # test_unit_api for every float leaf type (make test-unit-leaf-types); the f128
  # binary keeps the Makefile's name. The C++ job only ever ran it on f128.
  foreach(ft IN LISTS _all_float_types)
    if(sfx STREQUAL "_cxx" AND NOT ft STREQUAL "f128")
      continue()
    endif()
    if(ft STREQUAL "f128")
      set(t test_unit_api${sfx})
    else()
      set(t test_unit_api_${ft}${sfx})
    endif()
    medusa_harness(${t} test_unit_api.c buddy_doubles_${ft}${sfx})
    medusa_c_test(unit_api_${ft}${sfx} ${t} LABELS ${lbl})
  endforeach()

  medusa_harness(test_benchmark_semantics${sfx} test_benchmark_semantics.c buddy_doubles_f128${sfx})
  medusa_c_test(benchmark_semantics${sfx} test_benchmark_semantics${sfx} LABELS ${lbl})

  medusa_harness(test_metamorphic${sfx} test_metamorphic.c buddy_doubles_f128${sfx})
  medusa_c_test(metamorphic${sfx} test_metamorphic${sfx} LABELS ${lbl})

  # make test-sim-errors
  # _GNU_SOURCE for fopencookie: glibc before 2.39 declares it only then, and
  # the forced leaf header includes <stdio.h> before the test's own source.
  medusa_harness(test_sim_errors${sfx} test_sim_errors.c buddy_doubles_f128${sfx} _GNU_SOURCE)
  medusa_c_test(sim_errors${sfx} test_sim_errors${sfx} LABELS ${lbl})

  # make test-sim-api, for f128 and f32 (where the sampling's precision shows).
  # _GNU_SOURCE for RTLD_NEXT (the test stands in for fmemopen); dl for dlsym.
  foreach(ft f128 f32)
    medusa_harness(test_sim_api_${ft}${sfx} test_sim_api.c buddy_doubles_${ft}${sfx} _GNU_SOURCE)
    if(TARGET test_sim_api_${ft}${sfx})
      target_link_libraries(test_sim_api_${ft}${sfx} PRIVATE ${CMAKE_DL_LIBS})
    endif()
    medusa_c_test(sim_api_${ft}${sfx} test_sim_api_${ft}${sfx} LABELS ${lbl})
  endforeach()

  medusa_harness(test_unit_leaf_gmp${sfx} test_unit_leaf_gmp.c buddy_gmp${sfx})
  medusa_c_test(unit_leaf_gmp${sfx} test_unit_leaf_gmp${sfx} LABELS ${lbl})

  # Grover matrix: every float type and GMP (make test-grover).
  foreach(l IN LISTS _all_float_types ITEMS gmp)
    if(l STREQUAL "gmp")
      set(v buddy_gmp${sfx})
    else()
      set(v buddy_doubles_${l}${sfx})
    endif()
    medusa_harness(test_grover_${l}${sfx} test_grover_matrix.c ${v})
    medusa_c_test(grover_${l}${sfx} test_grover_${l}${sfx} LABELS ${lbl})
  endforeach()
endforeach()

medusa_harness(test_unit_htab test_unit_htab.c buddy_doubles_f128)
medusa_c_test(unit_htab test_unit_htab LABELS pr)

# make test-build-config, the build-system independent part: the f128 leaf
# header compiled as other platforms would (no quadmath.h, no glibc *f128, no
# binary128). Skipped (77) where gcc is not GNU GCC.
medusa_sh_test(f128_header test_f128_header.sh LABELS pr TIMEOUT 120)
set_tests_properties(f128_header PROPERTIES SKIP_RETURN_CODE 77)

# No link command or binary of this tree uses libquadmath (the Makefile's
# gmp-no-quadmath and f128-no-quadmath-link). It reads what the build left, so
# it runs after the build, as ctest does.
# Skipped where f128 falls back to libquadmath (no glibc *f128); f128 on
# SoftFloat links no libquadmath either, so it runs there.
if(MEDUSA_F128_LIBS AND NOT MEDUSA_F128_USES_SOFTFLOAT)
  add_test(NAME no_quadmath COMMAND ${CMAKE_COMMAND} -E echo
           "skipped: f128 uses libquadmath here (no glibc *f128)")
  set_tests_properties(no_quadmath PROPERTIES SKIP_REGULAR_EXPRESSION "skipped:")
else()
  add_test(NAME no_quadmath COMMAND bash ${TEST_SRC}/test_no_quadmath.sh ${CMAKE_BINARY_DIR})
endif()
set_tests_properties(no_quadmath PROPERTIES LABELS pr TIMEOUT 120)

# Where f128 runs on SoftFloat (MEDUSA_F128_USES_SOFTFLOAT, see CMakeLists.txt):
# its helpers and its printing, digit for digit as glibc's strfromf128 prints
# (make test-unit-softfloat). Not registered elsewhere: there is nothing to test.
if(MEDUSA_F128_USES_SOFTFLOAT)
  medusa_harness(test_unit_softfloat test_unit_softfloat.c buddy_doubles_f128)
  medusa_c_test(unit_softfloat test_unit_softfloat LABELS pr)
endif()

# ------------------------------------------------------------------------------
# Shell suites (make test-cli / test-mosf / test-circuits / test-benchmarks).
# Of make test-build-config, the f128 header checks are here (f128_header); the
# fat-LTO ones check the Makefile itself, and no_quadmath checks this tree's
# links in place of the Makefile's.
# ------------------------------------------------------------------------------
foreach(_gp IN LISTS _gate_paths)
  string(REPLACE "|" ";" _gp "${_gp}")
  list(GET _gp 0 sfx)
  list(GET _gp 1 lbl)
  set(f128 ${BIN}/MEDUSA_buddy_doubles_f128${sfx})
  set(gmp  ${BIN}/MEDUSA_buddy_gmp${sfx})
  medusa_sh_test(cli${sfx} test_cli.sh LABELS ${lbl}
    NEEDS medusa_buddy_doubles_f128${sfx} medusa_buddy_gmp${sfx}
    ENV MEDUSA_BIN=${f128} MEDUSA_GMP_BIN=${gmp})
  medusa_sh_test(circuits${sfx} test_circuits.sh LABELS ${lbl}
    NEEDS medusa_buddy_doubles_f128${sfx} ENV MEDUSA_BIN=${f128})
  medusa_sh_test(rotation_cache${sfx} test_rotation_cache.sh LABELS ${lbl}
    NEEDS medusa_buddy_doubles_f128${sfx} ENV MEDUSA_BIN=${f128})
  medusa_sh_test(benchmarks${sfx} test_benchmarks.sh LABELS ${lbl}
    NEEDS medusa_buddy_doubles_f128${sfx} ENV MEDUSA_BIN=${f128})
  # test_mosf.sh skips itself on a binary without MOSF, as under plain `make test`.
  medusa_sh_test(mosf${sfx} test_mosf.sh LABELS ${lbl}
    NEEDS medusa_buddy_doubles_f128${sfx}
    ENV MEDUSA_BIN=${f128} MOTOBUDDY_SRC=${motobuddy_SOURCE_DIR})
endforeach()

# ------------------------------------------------------------------------------
# Stress and leaks (make test-stress / test-leaks)
# ------------------------------------------------------------------------------
medusa_harness(test_stress_f128 test_stress.c buddy_doubles_f128 STRESS_LEVEL=${MEDUSA_STRESS_LEVEL})
medusa_c_test(stress_f128 test_stress_f128 LABELS memory TIMEOUT 1800)
medusa_harness(test_stress_gmp test_stress.c buddy_gmp STRESS_LEVEL=${MEDUSA_STRESS_LEVEL})
medusa_c_test(stress_gmp test_stress_gmp LABELS memory TIMEOUT 1800)

# test_leaks.sh's checks, one CTest test each: same valgrind flags, and the
# stress binary at STRESS_LEVEL=1 as that script builds it.
# Without valgrind the leak tests are still registered, but disabled: ctest then
# lists them as "Not Run (Disabled)" instead of `-L memory` passing silently
# with no leak coverage. (make test-leaks fails outright in that case.)
find_program(VALGRIND valgrind)
set(_vg ${VALGRIND})
if(NOT VALGRIND)
  message(WARNING "valgrind not found: the leak checks (label 'memory') are disabled")
  set(_vg valgrind)
endif()
set(VG ${_vg} --leak-check=full --show-leak-kinds=all
    --errors-for-leak-kinds=definite,indirect,possible,reachable
    --error-exitcode=42 --child-silent-after-fork=yes --quiet)
medusa_harness(test_stress_f128_l1 test_stress.c buddy_doubles_f128 STRESS_LEVEL=1)
foreach(t test_unit_api test_stress_f128_l1 test_benchmark_semantics test_metamorphic
          test_sim_errors test_sim_api_f128)
  medusa_c_test(leaks_${t} ${t} LABELS memory TIMEOUT 3600 WRAP ${VG})
endforeach()
if(TARGET medusa_buddy_doubles_f128)
  medusa_workdir(dir leaks_symbolic_grover05)
  add_test(NAME leaks_symbolic_grover05
           COMMAND ${VG} $<TARGET_FILE:medusa_buddy_doubles_f128> --symbolic
                   --file ${CMAKE_SOURCE_DIR}/benchmarks/no-measure/LP-Grover/05.qasm
           WORKING_DIRECTORY ${dir})
  medusa_timeout(_t 1800)
  set_tests_properties(leaks_symbolic_grover05 PROPERTIES LABELS memory TIMEOUT ${_t})
else()
  medusa_disabled_test(leaks_symbolic_grover05 memory)
endif()
# The leaf value free list (leaf_reim_double.c) is off for these, so valgrind
# sees every free: on the list a block stays allocated, which would hide a
# use-after-free or a double free. leaks_leaf_cache keeps it on, so that the
# list itself is leak-checked (released by freePackage and at exit).
foreach(t leaks_test_unit_api leaks_test_stress_f128_l1 leaks_test_benchmark_semantics
          leaks_test_metamorphic leaks_test_sim_errors leaks_test_sim_api_f128 leaks_symbolic_grover05)
  if(TEST ${t})
    set_tests_properties(${t} PROPERTIES ENVIRONMENT MEDUSA_NO_LEAF_CACHE=1)
  endif()
endforeach()
if(TARGET test_unit_api)
  medusa_workdir(dir leaks_leaf_cache)
  add_test(NAME leaks_leaf_cache COMMAND ${VG} $<TARGET_FILE:test_unit_api> WORKING_DIRECTORY ${dir})
  medusa_timeout(_t 3600)
  # Explicitly on: an exported MEDUSA_NO_LEAF_CACHE=1 would otherwise turn the
  # list off and leave this test checking nothing it is meant to.
  set_tests_properties(leaks_leaf_cache PROPERTIES LABELS memory TIMEOUT ${_t}
    ENVIRONMENT MEDUSA_NO_LEAF_CACHE=0)
else()
  medusa_disabled_test(leaks_leaf_cache memory)
endif()
if(NOT VALGRIND)
  foreach(t leaks_test_unit_api leaks_test_stress_f128_l1 leaks_test_benchmark_semantics
            leaks_test_metamorphic leaks_test_sim_errors leaks_test_sim_api_f128 leaks_symbolic_grover05
            leaks_leaf_cache)
    if(TEST ${t})
      set_tests_properties(${t} PROPERTIES DISABLED TRUE)
    endif()
  endforeach()
endif()

# ------------------------------------------------------------------------------
# Nightly
# ------------------------------------------------------------------------------
medusa_sh_test(lp_symbolic test_lp_symbolic.sh LABELS nightly TIMEOUT 3600
  NEEDS medusa_buddy_doubles_f128 ENV MEDUSA_BIN=${BIN}/MEDUSA_buddy_doubles_f128)

# ------------------------------------------------------------------------------
# Sylvan (make test-sylvan, test-sylvan-leaf-types, test-grover-sylvan;
# test-sylvan-metamorphic is nightly)
# ------------------------------------------------------------------------------
if(MEDUSA_SYLVAN)
  set(syl ${BIN}/MEDUSA_sylvan_doubles_f128)
  medusa_sh_test(sylvan_circuits test_circuits.sh LABELS sylvan
    NEEDS medusa_sylvan_doubles_f128 ENV MEDUSA_BIN=${syl})
  medusa_sh_test(sylvan_rotation_cache test_rotation_cache.sh LABELS sylvan
    NEEDS medusa_sylvan_doubles_f128 ENV MEDUSA_BIN=${syl})
  medusa_sh_test(sylvan_benchmarks test_benchmarks.sh LABELS sylvan
    NEEDS medusa_sylvan_doubles_f128 ENV MEDUSA_BIN=${syl} MEDUSA_TEST_TIMEOUT=90)
  medusa_sh_test(sylvan_compare test_sylvan.sh LABELS sylvan
    NEEDS medusa_sylvan_doubles_f128 medusa_sylvan_gmp medusa_buddy_doubles_f128 medusa_buddy_gmp
    ENV MEDUSA_SYLVAN_F128=${syl} MEDUSA_SYLVAN_GMP=${BIN}/MEDUSA_sylvan_gmp
        MEDUSA_BUDDY_F128=${BIN}/MEDUSA_buddy_doubles_f128 MEDUSA_BUDDY_GMP=${BIN}/MEDUSA_buddy_gmp)
  foreach(l IN LISTS _all_float_types ITEMS gmp)
    if(l STREQUAL "gmp")
      set(v sylvan_gmp)
    else()
      set(v sylvan_doubles_${l})
      medusa_harness(test_benchmark_semantics_sylvan_${l} test_benchmark_semantics.c ${v})
      medusa_c_test(sylvan_benchmark_semantics_${l} test_benchmark_semantics_sylvan_${l} LABELS sylvan)
      if(l STREQUAL "f80" OR l STREQUAL "f128")
        medusa_harness(test_metamorphic_sylvan_${l} test_metamorphic.c ${v})
        medusa_c_test(sylvan_metamorphic_${l} test_metamorphic_sylvan_${l}
                      LABELS "nightly;sylvan" TIMEOUT 1800)
      endif()
    endif()
    medusa_harness(test_grover_sylvan_${l} test_grover_matrix.c ${v})
    medusa_c_test(sylvan_grover_${l} test_grover_sylvan_${l} LABELS sylvan)
  endforeach()
endif()

# ------------------------------------------------------------------------------
# The configuration itself: each test configures MEDUSA again, in a scratch
# tree under this build directory, and checks what comes out.
# ------------------------------------------------------------------------------
# medusa_configure_test(<name> [EXPECT_FAIL] [ARGS ...] [EXPECT ...] [DISABLED ...])
function(medusa_configure_test name)
  cmake_parse_arguments(T "EXPECT_FAIL" "" "ARGS;EXPECT;DISABLED" ${ARGN})
  foreach(v ARGS EXPECT DISABLED)
    string(REPLACE ";" "|" T_${v} "${T_${v}}")
  endforeach()
  add_test(NAME ${name}
           COMMAND ${CMAKE_COMMAND}
                   -DSRC=${PROJECT_SOURCE_DIR} -DBUILD=${CMAKE_CURRENT_BINARY_DIR}/configure/${name}
                   -DGENERATOR=${CMAKE_GENERATOR} -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
                   -DC_COMPILER=${CMAKE_C_COMPILER} -DCXX_COMPILER=${CMAKE_CXX_COMPILER}
                   "-DARGS=${T_ARGS}" "-DEXPECT=${T_EXPECT}" "-DEXPECT_DISABLED=${T_DISABLED}"
                   -DEXPECT_FAIL=${T_EXPECT_FAIL}
                   -P ${TEST_SRC}/check_configure.cmake)
  medusa_timeout(_t 300)
  set_tests_properties(${name} PROPERTIES LABELS pr TIMEOUT ${_t})
endfunction()

# The checks on the variant list run before any dependency is fetched, so
# these two need neither the network nor a MoToBuddy checkout.
medusa_configure_test(configure_rejects_unknown_leaf_type EXPECT_FAIL
  ARGS -DMEDUSA_FLOAT_TYPES=f99
  EXPECT "unknown float leaf type 'f99'")
medusa_configure_test(configure_rejects_empty_build EXPECT_FAIL
  ARGS -DMEDUSA_FLOAT_TYPES= -DMEDUSA_GMP=OFF
  EXPECT "Nothing to build")

# A narrow configuration (f64 only, no GMP, no C++ gates) without valgrind
# (VALGRIND=OFF stops find_program from looking). The tests it cannot run -
# other leaf types, GMP, the C++ gate path, the leak checks - are still
# registered, disabled, and the configure step says so. MoToBuddy comes
# from this build's own checkout, so nothing is downloaded.
medusa_configure_test(configure_reports_disabled_tests
  ARGS -DMEDUSA_FLOAT_TYPES=f64 -DMEDUSA_GMP=OFF -DMEDUSA_CXX_GATES=OFF -DMEDUSA_SYLVAN=OFF
       -DVALGRIND=OFF -DFETCHCONTENT_SOURCE_DIR_MOTOBUDDY=${motobuddy_SOURCE_DIR}
  EXPECT "valgrind not found: the leak checks"
         "test\\(s\\) disabled because their variant is not configured"
  DISABLED unit_leaf_gmp circuits leaks_test_unit_api
           unit_api_f32 grover_f80 unit_api_f128_cxx cli_cxx)

get_property(_disabled GLOBAL PROPERTY MEDUSA_DISABLED_TESTS)
if(_disabled)
  list(LENGTH _disabled _n)
  string(REPLACE ";" ", " _list "${_disabled}")
  message(WARNING "${_n} test(s) disabled because their variant is not configured: ${_list}")
endif()
