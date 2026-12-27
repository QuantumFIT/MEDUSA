# ==============================================================================
# MEDUSA Makefile
# Default product is MoToBuddy (preferred). Sylvan is an optional C backend.
# ==============================================================================

SRC_DIR     := src
OBJ_ROOT    := obj
BIN_DIR     := .
LIB_DIR     := lib
BUDDY_DIR   := $(LIB_DIR)/MoToBuddy

# MoToBuddy commit: op-cache keyed on the full size_t param (rotation angles),
# mtbdd_findterminal skips internal nodes sharing a hash bucket (#34), the
# bddcalc example no longer needs flex/bison to configure, and node and cache
# hashing are cheaper (no divisions, fewer multiplications).
# Pin like Sylvan's tag so `make init` does not silently keep an old clone.
# Keep in sync with MEDUSA_MOTOBUDDY_COMMIT in CMakeLists.txt while both builds exist.
MOTOBUDDY_REPO   := https://github.com/VeriFIT/MoToBuddy.git
MOTOBUDDY_COMMIT := 3f9b6b412493be23b437ae82a596fdd198b161e4

# ==============================================================================
# Source and object file lists
# ==============================================================================

# ==============================================================================
# Build type
#
#   make                  release: -O2 -g, LTO on (fat objects, so LTO=0 relinks
#                                  without a rebuild). What CI tests and what
#                                  benchmarks measure.
#   make BUILD=debug      debug:   -O0 -g, frame pointers. For gdb, valgrind and
#                                  gcov: every local is visible, every line is
#                                  its own line.
#
# COVERAGE=1 is the debug build plus --coverage; PROFILE=1 is an alias for
# BUILD=debug kept for the README's callgrind recipe. USE_CXX=1 (C++ gates) and
# MEDUSA_DEBUG=1 (the runtime event log, see below) stay independent knobs and
# combine with either build type.
#
# Every distinct combination compiles into its own tree under obj/, so
# switching between them never links stale objects and needs no clean:
#   obj/release, obj/debug, obj/coverage, obj/release-cxx, obj/debug-dbglog, ...
# ==============================================================================

BUILD        ?= release
COVERAGE     ?= 0
PROFILE      ?= 0
MEDUSA_DEBUG ?= 0
USE_CXX      ?= 0
LTO          ?= 1

ifeq ($(PROFILE), 1)
  BUILD := debug
endif
ifeq ($(COVERAGE), 1)
  BUILD := debug
endif

ifeq ($(BUILD), release)
  CFLAGS := -O2 -g
  ifeq ($(LTO), 1)
    CFLAGS += -flto=auto
  endif
else ifeq ($(BUILD), debug)
  CFLAGS := -O0 -g -fno-omit-frame-pointer
else
  $(error Unknown BUILD=$(BUILD); use release or debug)
endif
OBJ_TAG := $(BUILD)

ifeq ($(COVERAGE), 1)
  # CFLAGS is used for both compiling and linking, so --coverage in it
  # instruments the objects and pulls in libgcov at link time. -O0 keeps the
  # line attribution honest; optimised builds fold lines together.
  # MEDUSA_COVERAGE lets a test flush the counters itself before an expected
  # abort (test_sim_errors.c), which libgcov's exit handler never sees.
  CFLAGS  += --coverage -DMEDUSA_COVERAGE
  OBJ_TAG := coverage
endif

ifeq ($(USE_CXX), 1)
  OBJ_TAG := $(OBJ_TAG)-cxx
endif

ifeq ($(MEDUSA_DEBUG), 1)
  CFLAGS  += -DMEDUSA_DEBUG
  OBJ_TAG := $(OBJ_TAG)-dbglog
endif

# f128 on Berkeley SoftFloat (src/.../leaf_f128_soft.h), for targets with no
# binary128 type. On by default only on macOS; Linux builds neither need nor
# use it. The first f128 build that needs it fetches and builds it in
# lib/softfloat (make init-softfloat), and so does one after the pin changes.
ifeq ($(shell uname -s),Darwin)
  SOFTFLOAT ?= 1
else
  SOFTFLOAT ?= 0
endif
ifeq ($(SOFTFLOAT), 1)
  OBJ_TAG := $(OBJ_TAG)-softfloat
endif

OBJ_DIR := $(OBJ_ROOT)/$(OBJ_TAG)

SRCS             := $(wildcard $(SRC_DIR)/*.c)
# medusa_debug.c is only needed when MEDUSA_DEBUG=1 (header provides inlines otherwise).
ifneq ($(MEDUSA_DEBUG),1)
SRCS             := $(filter-out $(SRC_DIR)/medusa_debug.c,$(SRCS))
endif
EXEC             := $(BIN_DIR)/MEDUSA
OBJS_BUDDY_GMP   := $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/buddy_gmp/%.o, $(SRCS))

# ==============================================================================
# Interface / leaf subdirectories
# ==============================================================================

INTERFACE_DIR     := $(SRC_DIR)/interface_implementations
BACKENDS_DIR      := $(INTERFACE_DIR)/backends
LEAF_PRIM_DIR     := $(INTERFACE_DIR)/leaf_primitives
LEAF_ALG_DIR      := $(INTERFACE_DIR)/leaves
INC_DIR_INTERFACE := $(INTERFACE_DIR)/inc

# ==============================================================================
# Interface and leaf object paths
# ==============================================================================

INTERFACE_OBJ_motobuddy      := $(OBJ_DIR)/interface_motobuddy.o
LEAF_OBJ_mpz                 := $(OBJ_DIR)/leaf_primitive_mpz.o
LEAF_OBJ_algebraic           := $(OBJ_DIR)/leaf_algebraic_mpz.o

# ==============================================================================
# Compiler and base flags
# ==============================================================================

CC     := gcc
CXX    := g++
CLIBS  := -lgmp -lpthread -lm
# dlsym, for test_sim_api: in libdl before glibc 2.34, in libSystem on macOS.
LIBDL  := $(if $(filter Linux,$(shell uname -s)),-ldl)

# SoftFloat 3e, pinned. Its build directory is named Linux-x86_64-GCC, but it is
# SoftFloat's generic 64-bit little-endian configuration and builds with any
# GCC or clang (8086-SSE only selects NaN encodings, which MEDUSA never uses).
SOFTFLOAT_REPO   := https://github.com/ucb-bar/berkeley-softfloat-3.git
SOFTFLOAT_COMMIT := a0c6494cdc11865811dec815d5c0049fba9d82a8
SOFTFLOAT_DIR    := $(LIB_DIR)/softfloat
SOFTFLOAT_LIB    := $(SOFTFLOAT_DIR)/build/Linux-x86_64-GCC/softfloat.a
# Its state (exception flags, rounding mode) is thread-local, for Sylvan's
# worker threads: leaf_f128_soft.h declares it so, and the library must be
# built to match. The stamp marks a library built that way by init-softfloat;
# one built before is not, and is built again.
SOFTFLOAT_OPTS   := -DSOFTFLOAT_ROUND_ODD -DINLINE_LEVEL=5 -DSOFTFLOAT_FAST_DIV32TO16 \
                    -DSOFTFLOAT_FAST_DIV64TO32 -DTHREAD_LOCAL=_Thread_local
SOFTFLOAT_STAMP  := $(SOFTFLOAT_DIR)/.medusa-thread-local
# What init-softfloat writes into the stamp, and every f128 SoftFloat build
# compares it with: a library built from another pin or other options (or an
# older, empty stamp) is built again (softfloat-lib).
SOFTFLOAT_BUILT  := $(SOFTFLOAT_COMMIT) $(SOFTFLOAT_OPTS)

# Fat LTO objects carry ordinary code beside the IR, so an LTO=0 link can reuse
# them. Only where the compiler accepts the flag: Apple clang rejects it, but
# only alongside -flto, so the check has to pass both. CFLAGS also reaches the
# C++ compiles of USE_CXX=1 (gates.c, sim_mosf.cpp), so then $(CXX) is checked
# as well.
ifeq ($(BUILD)$(LTO),release1)
  FAT_LTO := $(shell $(CC) -flto=auto -ffat-lto-objects -x c -c /dev/null -o /dev/null 2>/dev/null \
                     && { [ "$(USE_CXX)" != 1 ] \
                          || $(CXX) -flto=auto -ffat-lto-objects -x c++ -c /dev/null -o /dev/null 2>/dev/null; } \
                     && echo -ffat-lto-objects)
  CFLAGS += $(FAT_LTO)
  # GCC always accepts the flag, so there a failed check means the test compile
  # itself failed (no LTO plugin, no writable temp dir, ...) rather than that the
  # flag is unsupported. Say so: the objects are then LTO-only, and a later
  # `make LTO=0` has to rebuild instead of relinking. GCC: defines __GNUC__
  # but not __clang__ (which defines both).
  # Only the top-level make warns; recursive ones see the same compilers.
  ifeq ($(FAT_LTO)$(MAKELEVEL),0)
    CC_IS_GCC := $(shell $(CC) -dM -E -x c /dev/null 2>/dev/null \
                         | awk '$$2 == "__clang__" { c = 1 } $$2 == "__GNUC__" { g = 1 } END { if (g && !c) print 1 }')
    ifeq ($(CC_IS_GCC),1)
      $(warning -flto -ffat-lto-objects failed a test compile with $(CC)$(if $(filter 1,$(USE_CXX)), or $(CXX)); building without fat LTO objects, so a later "make LTO=0" rebuilds instead of relinking)
    endif
  endif
endif

# USE_CXX=1 compiles gates.c as C++ (enables mtbdd_traverse_to/mtbdd_swap path)
# and also compiles sim_mosf.cpp (MOSF simulation support).
# All other files are always compiled with gcc.
ifeq ($(USE_CXX), 1)
  # GCC needs -fext-numeric-literals for the q suffix of the __float128
  # literals (1.0q) in strict C++17; clang rejects the flag, so only a
  # compiler that accepts it gets it.
  CXX_LITERAL_FLAGS := $(shell $(CXX) -x c++ -std=c++17 -fext-numeric-literals -fsyntax-only - \
                          < /dev/null > /dev/null 2>&1 && echo -fext-numeric-literals)
  GATES_CC      := $(CXX)
  GATES_FLAGS   := -x c++ -std=c++17 $(CXX_LITERAL_FLAGS) -g
  LINKER        := $(CXX)
  USE_MOSF_FLAG := -DUSE_MOSF
else
  GATES_CC      := $(CC)
  GATES_FLAGS   :=
  LINKER        := $(CC)
  USE_MOSF_FLAG :=
endif

# ==============================================================================
# Medusa debug tracing (GC / protect / symb flakes)
# Usage: make buddy_doubles_f128 MEDUSA_DEBUG=1   (with either BUILD)
# Runtime: MEDUSA_DEBUG=gc,symb,norm MEDUSA_DEBUG_FILE=/tmp/medusa.jsonl
# See src/medusa_debug.h
#
# Coverage (gcov, reported to Codecov by CI): make test COVERAGE=1, then
# make coverage-report. Both are wired into the build-type block above.
# ==============================================================================

# ==============================================================================
# Float type selection for buddy_doubles
# 0 = float   1 = double   2 = long double   3 = IEEE binary128 (default)
# ==============================================================================

LEAF_FLOAT_TYPE ?= 3

ifeq ($(LEAF_FLOAT_TYPE), 0)
  FLOAT_SUFFIX := f32
else ifeq ($(LEAF_FLOAT_TYPE), 1)
  FLOAT_SUFFIX := f64
else ifeq ($(LEAF_FLOAT_TYPE), 2)
  FLOAT_SUFFIX := f80
else ifeq ($(LEAF_FLOAT_TYPE), 3)
  FLOAT_SUFFIX := f128
  ifeq ($(SOFTFLOAT), 1)
    CFLAGS += -DLEAF_F128_SOFTFLOAT -I $(SOFTFLOAT_DIR)/source/include
    # Only the float-leaf binaries link it (CLIBS_DOUBLES): a GMP build on
    # macOS needs no SoftFloat. F128_DEPS gates their object directories, so
    # softfloat-lib builds the library, where it is missing or stale, before
    # anything compiles against softfloat.h.
    F128_LIBS := $(SOFTFLOAT_LIB)
    F128_DEPS := softfloat-lib
    # A prerequisite of the float test harnesses, so they relink when
    # softfloat-lib rebuilds the library (the simulator always relinks).
    F128_LINK_DEPS := $(SOFTFLOAT_LIB)
    # leaf_f128_soft.h has an #error for this too, but only a compile sees it:
    # with the objects up to date, make would just relink and ignore it. So
    # the f128 float leaves wait for a check that fails; it runs only where
    # they are built, not for clean, init, the GMP builds or the f32/f64/f80
    # aliases (whose own make picks another type), and also under make -n.
    ifneq ($(strip $(LEAF_ABS_EPS)$(LEAF_REL_EPS)),)
      F128_DEPS += softfloat-eps-check
    endif
  else
    # Without glibc's *f128 functions (musl, FreeBSD, macOS on x86_64 with GCC)
    # the leaf header falls back to GCC's libquadmath; link it only then, and
    # only into the float binaries (F128_LIBS, like SoftFloat's library).
    # Asked with the build's own flags, so a --sysroot (another glibc) counts.
    F128_USES_LIBQUADMATH := $(shell printf '\043include "leaf_primitive_double.h"\n\043ifdef LEAF_QUAD_LIBQUADMATH\nMEDUSA_F128_LIBQUADMATH\n\043endif\n' \
        | $(CC) $(CPPFLAGS) $(CFLAGS) -E -P -DLEAF_FLOAT_TYPE=3 -Isrc/interface_implementations/leaf_primitives -x c - 2>/dev/null \
        | grep -c MEDUSA_F128_LIBQUADMATH)
    ifneq ($(F128_USES_LIBQUADMATH),0)
      F128_LIBS := -lquadmath
    endif
  endif
else
  $(error Unknown LEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE))
endif

# libbuddy.a always includes mtbddop.cxx. C-linked buddy binaries still need
# the C++ runtime (operator new/delete, std::function, __gxx_personality_v0).
CLIBS += -lstdc++
CLIBS_DOUBLES := $(CLIBS) $(F128_LIBS)

# The GMP binaries never use the f128 leaf: F128_LIBS (SoftFloat, or the
# libquadmath fallback) is not in CLIBS, and the filter keeps it that way.
CLIBS_GMP := $(filter-out -lquadmath,$(CLIBS))

# ==============================================================================
# buddy_doubles paths
# ==============================================================================

DOUBLES_OBJ_DIR    := $(OBJ_DIR)/buddy_doubles_$(FLOAT_SUFFIX)
OBJS_BUDDY_DOUBLES := $(patsubst $(SRC_DIR)/%.c, $(DOUBLES_OBJ_DIR)/%.o, $(SRCS))

INTERFACE_OBJ_buddy_doubles := $(DOUBLES_OBJ_DIR)/interface_motobuddy.o
LEAF_OBJ_double             := $(OBJ_DIR)/leaf_primitive_double_$(FLOAT_SUFFIX).o
LEAF_OBJ_reim               := $(OBJ_DIR)/leaf_reim_double_$(FLOAT_SUFFIX).o

# ==============================================================================
# Include paths
# MoToBuddy headers (bdd.h, mtbdd.h) must come before $(SRC_DIR) in all buddy
# backends to prevent src/mtbdd.h from shadowing lib/MoToBuddy/src/mtbdd.h.
# ==============================================================================

INC_DIRS_BUDDY_GMP := -I $(BUDDY_DIR)/src/
INC_DIRS_BUDDY_GMP += -I $(SRC_DIR)
INC_DIRS_BUDDY_GMP += -I $(INC_DIR_INTERFACE)
INC_DIRS_BUDDY_GMP += -I $(BACKENDS_DIR) -I $(LEAF_PRIM_DIR) -I $(LEAF_ALG_DIR)

INC_DIRS_BUDDY_DOUBLES := -I $(BUDDY_DIR)/src/
INC_DIRS_BUDDY_DOUBLES += -I $(BUDDY_DIR)/build/include
INC_DIRS_BUDDY_DOUBLES += -I $(SRC_DIR)
INC_DIRS_BUDDY_DOUBLES += -I $(INC_DIR_INTERFACE)
INC_DIRS_BUDDY_DOUBLES += -I $(BACKENDS_DIR) -I $(LEAF_PRIM_DIR) -I $(LEAF_ALG_DIR)

# ==============================================================================
# Backend-specific compile flags
# ==============================================================================

BUDDY_GMP_CFLAGS := -DLEAF_BACKEND_GMP \
                    -include $(LEAF_PRIM_DIR)/leaf_primitive_mpz.h \
                    -include $(BACKENDS_DIR)/interface_motobuddy.h

LEAF_ABS_EPS ?=
LEAF_REL_EPS ?=

BUDDY_DOUBLES_CFLAGS := -DLEAF_BACKEND_DOUBLES \
                        -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
                        $(if $(LEAF_ABS_EPS),-DLEAF_ABS_EPS=$(LEAF_ABS_EPS)) \
                        $(if $(LEAF_REL_EPS),-DLEAF_REL_EPS=$(LEAF_REL_EPS)) \
                        -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
                        -include $(BACKENDS_DIR)/interface_motobuddy.h

# ==============================================================================
# Misc config
# ==============================================================================

N_JOBS             := $(shell nproc 2>/dev/null || echo 4)
OF_TYPE            := pdf
F_OUT_NAME         := res
LONG_NUMS_OUT_FILE := res-vars.txt
COVERAGE_XML       := coverage.xml
COVERAGE_XML_CXX   := coverage-cxx.xml
BSCRIPT_PATH       := benchmark-utils/scripts

# ==============================================================================
# Phony targets
# ==============================================================================

.DEFAULT_GOAL := all

.PHONY: all help clean clean-all clean-artifacts clean-deps clean-benchmark \
        plot benchmarks                                                     \
        init init-motobuddy make-motobuddy download-motobuddy               \
        init-sylvan make-sylvan download-sylvan init-softfloat              \
        make-sliqsim                                                        \
        sylvan_gmp sylvan_doubles buddy_mpfr                                \
        buddy_gmp                                                           \
        buddy_doubles                                                      \
        buddy_doubles_f32 buddy_doubles_f64 buddy_doubles_f80              \
        buddy_doubles_f128 buddy_doubles_all                               \
        test test-unit test-unit-htab test-unit-gmp test-cli test-mosf     \
        test-unit-softfloat                                               \
        test-build-config                                                  \
        test-unit-leaf-types                                               \
        test-circuits                                                      \
        test-benchmarks test-metamorphic test-sim-errors test-sim-api      \
        coverage coverage-all coverage-cxx coverage-report                 \
        test-sylvan test-all test-sylvan-leaf-types                        \
        test-sylvan-metamorphic test-sylvan-all                            \
        test-grover-sylvan run-sylvan-grover                                \
        run-sylvan-sem run-sylvan-meta                                     \
        test-stress test-stress-f64 test-stress-f128 test-stress-gmp       \
        test-leaks test-lp-symbolic                                                         \
        test-grover test-grover-all test-grover-f32 test-grover-f64        \
        test-grover-f80 test-grover-f128 test-grover-gmp                   \
        test-mutation

# ==============================================================================
# Default: MoToBuddy doubles (f128)
# ==============================================================================

all: buddy_doubles_f128

help:
	@echo "MEDUSA (default / preferred: MoToBuddy)"
	@echo "  make                  -> buddy_doubles_f128  (./MEDUSA -> ./MEDUSA_buddy_doubles_f128)"
	@echo "  make buddy_gmp        algebraic GMP leaves (MoToBuddy)"
	@echo "  make buddy_doubles_f32|f64|f80|f128|all"
	@echo "  make USE_CXX=1 ...    C++ tree gates + MOSF (MoToBuddy only, experimental)"
	@echo "  make BUILD=debug ...  -O0 -g for gdb/valgrind/gcov (default: release, -O2 -g + LTO)"
	@echo "  make LTO=0 ...        release without link-time optimisation"
	@echo "  make init             clone/pin MoToBuddy @ $(MOTOBUDDY_COMMIT) and build"
	@echo "  make init-sylvan      clone and build lib/sylvan (optional; Lace via CMake)"
	@echo "  make init-softfloat   clone and build lib/softfloat (SOFTFLOAT=1 builds do it themselves)"
	@echo "  make sylvan_gmp       algebraic GMP leaves on Sylvan (C path, no MOSF)"
	@echo "  make sylvan_doubles   float leaves on Sylvan (LEAF_FLOAT_TYPE, default f128)"
	@echo "  make test             MoToBuddy unit + circuits + benchmarks + metamorphic"
	@echo "  make test-sylvan      Sylvan circuit/benchmark replay + harder Grover/CCX"
	@echo "  make test-sylvan-leaf-types  benchmark semantics on Sylvan, every leaf type"
	@echo "  make test-sylvan-metamorphic Sylvan metamorphic sweep (slow; nightly)"
	@echo "  make test-unit-htab   unit tests for the hash table"
	@echo "  make test-unit-softfloat  SoftFloat f128 helpers and printing (SOFTFLOAT=1)"
	@echo "  make test-unit-gmp    unit tests for the GMP leaf primitive"
	@echo "  make test-cli         CLI, parser diagnostics, long-number output"
	@echo "  make test-build-config fat LTO, f128 without libquadmath, GMP without libquadmath"
	@echo "  make test-sim-errors  sim_file returns (no exit) on invalid input"
	@echo "  make test-sim-api     sim_string, and measure_all with a seed into a buffer"
	@echo "  make test-mosf        MOSF JSON input (needs USE_CXX=1, else skips)"
	@echo "  make test-grover-sylvan  Grover matrix on Sylvan, every leaf type + GMP"
	@echo "  make test-sylvan-all  test-sylvan + the slow metamorphic sweep"
	@echo "  make test-all         test + test-sylvan"
	@echo "  make test USE_CXX=1   the same suite against the C++ gate impls"
	@echo "  make coverage         gcov/gcovr report (test + test-grover)"
	@echo "  make coverage-all     as CI measures it (adds test-sylvan)"
	@echo "  make coverage-cxx     report for the C++ gate impls (USE_CXX=1)"
	@echo "buddy_mpfr is not implemented."

# ==============================================================================
# Optional Sylvan backend (original MEDUSA MTBDD package).
# C path only (USE_CXX=0); MoToBuddy remains the default product.
# ==============================================================================

SYLVAN_DIR   := $(LIB_DIR)/sylvan
SYLVAN_BUILD := $(SYLVAN_DIR)/build
LACE_DIR     := $(SYLVAN_BUILD)/_deps
SYLVAN_COMPAT_DIR := $(BACKENDS_DIR)/sylvan_compat

SYLVAN_LIB = $(firstword $(wildcard \
	$(SYLVAN_BUILD)/src/lib/libsylvan.a \
	$(SYLVAN_BUILD)/src/libsylvan.a \
	$(SYLVAN_BUILD)/libsylvan.a))
LACE_LIB = $(firstword $(wildcard \
	$(LACE_DIR)/lace-build/lib/liblace.a \
	$(LACE_DIR)/lace-build/liblace.a \
	$(SYLVAN_BUILD)/lib/liblace.a))

INC_DIRS_SYLVAN := -I $(SYLVAN_COMPAT_DIR)
INC_DIRS_SYLVAN += -I $(SYLVAN_DIR)/src
INC_DIRS_SYLVAN += -I $(SYLVAN_DIR)/deps/lace/src
INC_DIRS_SYLVAN += -I $(LACE_DIR)/lace-src/src
INC_DIRS_SYLVAN += -I $(LACE_DIR)/lace-build
INC_DIRS_SYLVAN += -I $(LACE_DIR)/lace-build/src
INC_DIRS_SYLVAN += -I $(SRC_DIR)
INC_DIRS_SYLVAN += -I $(INC_DIR_INTERFACE)
INC_DIRS_SYLVAN += -I $(BACKENDS_DIR) -I $(LEAF_PRIM_DIR) -I $(LEAF_ALG_DIR)

SYLVAN_GMP_CFLAGS := -DSYLVAN_BACKEND -DLEAF_BACKEND_GMP \
                     -include $(LEAF_PRIM_DIR)/leaf_primitive_mpz.h \
                     -include $(BACKENDS_DIR)/interface_sylvan.h

SYLVAN_DOUBLES_CFLAGS := -DSYLVAN_BACKEND -DLEAF_BACKEND_DOUBLES \
                         -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
                         $(if $(LEAF_ABS_EPS),-DLEAF_ABS_EPS=$(LEAF_ABS_EPS)) \
                         $(if $(LEAF_REL_EPS),-DLEAF_REL_EPS=$(LEAF_REL_EPS)) \
                         -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
                         -include $(BACKENDS_DIR)/interface_sylvan.h

SYLVAN_GMP_OBJ_DIR     := $(OBJ_DIR)/sylvan_gmp
SYLVAN_DOUBLES_OBJ_DIR := $(OBJ_DIR)/sylvan_doubles_$(FLOAT_SUFFIX)
OBJS_SYLVAN_GMP        := $(patsubst $(SRC_DIR)/%.c, $(SYLVAN_GMP_OBJ_DIR)/%.o, $(SRCS))
OBJS_SYLVAN_DOUBLES    := $(patsubst $(SRC_DIR)/%.c, $(SYLVAN_DOUBLES_OBJ_DIR)/%.o, $(SRCS))
INTERFACE_OBJ_sylvan_gmp     := $(SYLVAN_GMP_OBJ_DIR)/interface_sylvan.o
INTERFACE_OBJ_sylvan_doubles := $(SYLVAN_DOUBLES_OBJ_DIR)/interface_sylvan.o
LEAF_OBJ_sylvan_mpz          := $(SYLVAN_GMP_OBJ_DIR)/leaf_primitive_mpz.o
LEAF_OBJ_sylvan_algebraic    := $(SYLVAN_GMP_OBJ_DIR)/leaf_algebraic_mpz.o
LEAF_OBJ_sylvan_double       := $(SYLVAN_DOUBLES_OBJ_DIR)/leaf_primitive_double.o
LEAF_OBJ_sylvan_reim         := $(SYLVAN_DOUBLES_OBJ_DIR)/leaf_reim_double.o

sylvan_gmp: $(OBJS_SYLVAN_GMP) $(INTERFACE_OBJ_sylvan_gmp) \
            $(LEAF_OBJ_sylvan_mpz) $(LEAF_OBJ_sylvan_algebraic) | $(BIN_DIR)
	@test -n "$(SYLVAN_LIB)" && test -n "$(LACE_LIB)" || \
	    { echo >&2 "error: libsylvan/liblace not found. Run: make init-sylvan"; exit 1; }
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) -o $(BIN_DIR)/MEDUSA_sylvan_gmp \
	    $(OBJS_SYLVAN_GMP) $(INTERFACE_OBJ_sylvan_gmp) \
	    $(LEAF_OBJ_sylvan_mpz) $(LEAF_OBJ_sylvan_algebraic) \
	    $(SYLVAN_LIB) $(LACE_LIB) $(CLIBS_GMP)

sylvan_doubles: $(OBJS_SYLVAN_DOUBLES) $(INTERFACE_OBJ_sylvan_doubles) \
                $(LEAF_OBJ_sylvan_double) $(LEAF_OBJ_sylvan_reim) | $(BIN_DIR)
	@test -n "$(SYLVAN_LIB)" && test -n "$(LACE_LIB)" || \
	    { echo >&2 "error: libsylvan/liblace not found. Run: make init-sylvan"; exit 1; }
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) -o $(BIN_DIR)/MEDUSA_sylvan_doubles_$(FLOAT_SUFFIX) \
	    $(OBJS_SYLVAN_DOUBLES) $(INTERFACE_OBJ_sylvan_doubles) \
	    $(LEAF_OBJ_sylvan_double) $(LEAF_OBJ_sylvan_reim) \
	    $(SYLVAN_LIB) $(LACE_LIB) $(CLIBS_DOUBLES)

$(SYLVAN_GMP_OBJ_DIR)/interface_sylvan.o: $(BACKENDS_DIR)/interface_sylvan.c | $(SYLVAN_GMP_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_GMP_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_GMP_OBJ_DIR)/leaf_primitive_mpz.o: $(LEAF_PRIM_DIR)/leaf_primitive_mpz.c | $(SYLVAN_GMP_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_GMP_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_GMP_OBJ_DIR)/leaf_algebraic_mpz.o: $(LEAF_ALG_DIR)/leaf_algebraic_mpz.c | $(SYLVAN_GMP_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_GMP_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_GMP_OBJ_DIR)/%.o: $(SRC_DIR)/%.c | $(SYLVAN_GMP_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_GMP_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_DOUBLES_OBJ_DIR)/interface_sylvan.o: $(BACKENDS_DIR)/interface_sylvan.c | $(SYLVAN_DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_DOUBLES_OBJ_DIR)/leaf_primitive_double.o: $(LEAF_PRIM_DIR)/leaf_primitive_double.c | $(SYLVAN_DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_DOUBLES_OBJ_DIR)/leaf_reim_double.o: $(LEAF_ALG_DIR)/leaf_reim_double.c | $(SYLVAN_DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@

$(SYLVAN_DOUBLES_OBJ_DIR)/%.o: $(SRC_DIR)/%.c | $(SYLVAN_DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_SYLVAN) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@

buddy_mpfr:
	@echo >&2 "error: buddy_mpfr is not implemented (leaf_primitive_mpfr is missing)."
	@echo >&2 "       Use:  make buddy_doubles_f128  or  make buddy_gmp"
	@false

# ==============================================================================
# Tests - MoToBuddy is the preferred suite (`make test`).
# `make test-sylvan` is optional and needs `make init-sylvan`.
# ==============================================================================

TEST_DIR          := tests

# The test harnesses keep one name (test_unit_api, test_sim_errors, ...) across
# configurations, but link objects from a directory per configuration. Switch
# SOFTFLOAT, LEAF_FLOAT_TYPE, COVERAGE or USE_CXX and back, and the older
# objects of the first configuration would not make make relink a harness the
# second one left behind. This file holds the last configuration, and every
# harness depends on it. Its rule runs on every make that needs a harness but
# rewrites it only when the configuration differs, so the harnesses relink
# exactly then; make -n, and a make that links no harness, leave it alone.
TEST_CONFIG_STAMP := $(OBJ_ROOT)/test-config
TEST_CONFIG       := $(OBJ_TAG) $(FLOAT_SUFFIX)

$(TEST_CONFIG_STAMP): FORCE
	@mkdir -p $(@D)
	@[ "$$(cat $@ 2>/dev/null)" = "$(TEST_CONFIG)" ] || echo "$(TEST_CONFIG)" > $@

.PHONY: FORCE
FORCE:

TEST_HARNESS_H    := $(TEST_DIR)/test_harness.h
TEST_UNIT_BIN     := $(BIN_DIR)/test_unit_api
TEST_UNIT_SRC     := $(TEST_DIR)/test_unit_api.c
# Link all buddy_doubles objects except main.o
TEST_UNIT_OBJS    := $(filter-out $(DOUBLES_OBJ_DIR)/main.o, $(OBJS_BUDDY_DOUBLES)) \
                     $(INTERFACE_OBJ_buddy_doubles) $(LEAF_OBJ_double) $(LEAF_OBJ_reim)

TEST_SEM_BIN      := $(BIN_DIR)/test_benchmark_semantics
TEST_SEM_SRC      := $(TEST_DIR)/test_benchmark_semantics.c

TEST_META_BIN     := $(BIN_DIR)/test_metamorphic
TEST_META_SRC     := $(TEST_DIR)/test_metamorphic.c

TEST_SIMERR_BIN   := $(BIN_DIR)/test_sim_errors
TEST_SIMERR_SRC   := $(TEST_DIR)/test_sim_errors.c
TEST_SIMAPI_BIN   := $(BIN_DIR)/test_sim_api_$(FLOAT_SUFFIX)
TEST_SIMAPI_SRC   := $(TEST_DIR)/test_sim_api.c

# ------------------------------------------------------------------------------
# Sylvan-linked variants of the two backend-agnostic C suites.
#
# test_circuits.sh / test_benchmarks.sh reach Sylvan for free because they exec
# $MEDUSA_BIN. The C suites cannot: they bake the backend in at compile time via
# -include, so running them on Sylvan needs a second link of the same sources.
#
# test_unit_api is deliberately absent. It includes mtbdd.h/kernel.h/terminal.h
# and asserts on the MoToBuddy node and terminal tables themselves - dedup,
# bddnodes[].refcou, table realloc. Sylvan's node table and GC model differ
# enough that there is nothing to port it to.
#
# The binaries carry $(FLOAT_SUFFIX) so a leaf-type sweep cannot pick up a
# stale build from the previous iteration.
# ------------------------------------------------------------------------------
TEST_SEM_SYLVAN_BIN  := $(BIN_DIR)/test_benchmark_semantics_sylvan_$(FLOAT_SUFFIX)
TEST_META_SYLVAN_BIN := $(BIN_DIR)/test_metamorphic_sylvan_$(FLOAT_SUFFIX)

TEST_SYLVAN_OBJS  := $(filter-out $(SYLVAN_DOUBLES_OBJ_DIR)/main.o, $(OBJS_SYLVAN_DOUBLES)) \
                     $(INTERFACE_OBJ_sylvan_doubles) \
                     $(LEAF_OBJ_sylvan_double) $(LEAF_OBJ_sylvan_reim)

STRESS_LEVEL ?= 2
TEST_STRESS_SRC      := $(TEST_DIR)/test_stress.c
TEST_STRESS_DOUBLES_BIN := $(BIN_DIR)/test_stress_$(FLOAT_SUFFIX)
TEST_STRESS_F64_BIN  := $(BIN_DIR)/test_stress_f64
TEST_STRESS_F128_BIN := $(BIN_DIR)/test_stress_f128
TEST_STRESS_GMP_BIN  := $(BIN_DIR)/test_stress_gmp

TEST_STRESS_GMP_OBJS := $(filter-out $(OBJ_DIR)/buddy_gmp/main.o, $(OBJS_BUDDY_GMP)) \
                        $(INTERFACE_OBJ_motobuddy) $(LEAF_OBJ_mpz) $(LEAF_OBJ_algebraic)

test: test-unit test-unit-htab test-unit-gmp test-build-config test-cli test-sim-errors test-sim-api test-mosf \
      test-circuits test-benchmarks test-metamorphic \
      $(if $(filter 1,$(SOFTFLOAT)),test-unit-softfloat)

test-all: test test-sylvan

# Replay the circuit + benchmark smokes on Sylvan, then harder Grover/CCX extras.
# Requires: make init-sylvan && make sylvan_doubles (and sylvan_gmp for GMP cases).
test-sylvan:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) buddy_gmp
	$(MAKE) sylvan_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) sylvan_gmp
	MEDUSA_BIN=$(CURDIR)/MEDUSA_sylvan_doubles_f128 \
	    bash $(TEST_DIR)/test_circuits.sh
	@chmod +x $(TEST_DIR)/test_rotation_cache.sh
	MEDUSA_BIN=$(CURDIR)/MEDUSA_sylvan_doubles_f128 \
	    bash $(TEST_DIR)/test_rotation_cache.sh
	MEDUSA_BIN=$(CURDIR)/MEDUSA_sylvan_doubles_f128 \
	    MEDUSA_TEST_TIMEOUT=$(or $(SYLVAN_TEST_TIMEOUT),90) \
	    bash $(TEST_DIR)/test_benchmarks.sh
	@chmod +x $(TEST_DIR)/test_sylvan.sh
	bash $(TEST_DIR)/test_sylvan.sh
	$(MAKE) test-sylvan-leaf-types
	$(MAKE) test-grover-sylvan

# MOSF, the JSON input path. Deliberately does not force USE_CXX=1: forcing it
# here would build a second binary inside a plain `make test`. Instead it uses
# whatever binary the current settings produce, and test_mosf.sh skips itself
# when MOSF is not compiled in. So `make test` skips it and `make test USE_CXX=1`
# runs it.
test-mosf:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	@chmod +x $(TEST_DIR)/test_mosf.sh
	bash $(TEST_DIR)/test_mosf.sh

# CLI handling, parser diagnostics and the long-number output path. Needs the
# GMP binary too: res-vars.txt is only produced by the algebraic backend.
test-cli:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) buddy_gmp
	@chmod +x $(TEST_DIR)/test_cli.sh
	bash $(TEST_DIR)/test_cli.sh

test-unit:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) $(TEST_UNIT_BIN) LEAF_FLOAT_TYPE=3
	$(TEST_UNIT_BIN)

# The unit suite across leaf representations, not just the default f128.
#
# This is the guard that was missing: the terminal-dedup assertions already
# detected the long double padding bug (see the LEAF_SCALAR_HASH_BYTES comment
# in leaf_primitive_double.h), but nothing ever built them for f80, so it only
# ever surfaced as an intermittent test-grover-f80 failure.
#
# All four float representations. The comparison tolerances in test_unit_api.c
# are floored per leaf type (UNIT_EPS there), because the literals at those call
# sites are finer than single precision can resolve at all.
UNIT_LEAF_TYPES := 0 1 2 3

test-unit-leaf-types:
	@for t in $(UNIT_LEAF_TYPES); do \
	    echo "=== test_unit_api with LEAF_FLOAT_TYPE=$$t ==="; \
	    $(MAKE) --no-print-directory clean-artifacts || exit 1; \
	    $(MAKE) --no-print-directory buddy_doubles LEAF_FLOAT_TYPE=$$t || exit 1; \
	    $(MAKE) --no-print-directory $(TEST_UNIT_BIN) LEAF_FLOAT_TYPE=$$t || exit 1; \
	    $(TEST_UNIT_BIN) || exit 1; \
	done

$(TEST_UNIT_BIN): $(TEST_UNIT_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                  $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_UNIT_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

$(TEST_SEM_BIN): $(TEST_SEM_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                 $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_SEM_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

# ------------------------------------------------------------------------------
# Float leaf representations swept on Sylvan.
#
# test-sylvan built only f128 (plus GMP), so f32/f64/f80 had no Sylvan testing
# at all. Issue #6 was an f80-specific fault in the leaf hash that no amount of
# f128 testing could have found - that is the case for sweeping.
#
# test_benchmark_semantics costs under a second per type and its tolerances are
# floored per representation (SEM_EPS), so it runs on all four.
#
# test_metamorphic costs ~170s per type, and f32 cannot sustain it: deep random
# circuits plus a 12000-angle rx flood put the worst basis amplitude 5e-3 off,
# and a floor that loose would stop the assertions meaning anything (the
# measured median is 1e-6, so most of it would pass - but not the tail). f64 is
# left out as redundant with f128; f80 is the representation that produced #6
# and is the reason the sweep exists. Both lists are overridable.
# ------------------------------------------------------------------------------
SYLVAN_SEM_LEAF_TYPES  ?= 0 1 2 3
SYLVAN_META_LEAF_TYPES ?= 2 3

# Cheap enough for every PR: under a second per leaf type.
test-sylvan-leaf-types:
	@for t in $(SYLVAN_SEM_LEAF_TYPES); do \
	    echo "=== test_benchmark_semantics on Sylvan, LEAF_FLOAT_TYPE=$$t ==="; \
	    $(MAKE) --no-print-directory run-sylvan-sem LEAF_FLOAT_TYPE=$$t || exit 1; \
	done

# ~170s per leaf type, so this is the nightly half of the sweep rather than
# something every PR should wait on. See .github/workflows/nightly.yml.
test-sylvan-metamorphic:
	@for t in $(SYLVAN_META_LEAF_TYPES); do \
	    echo "=== test_metamorphic on Sylvan, LEAF_FLOAT_TYPE=$$t ==="; \
	    $(MAKE) --no-print-directory run-sylvan-meta LEAF_FLOAT_TYPE=$$t || exit 1; \
	done

# Everything test-sylvan runs, plus the slow metamorphic sweep.
test-sylvan-all: test-sylvan test-sylvan-metamorphic

run-sylvan-sem: $(TEST_SEM_SYLVAN_BIN)
	$(TEST_SEM_SYLVAN_BIN)

run-sylvan-meta: $(TEST_META_SYLVAN_BIN)
	$(TEST_META_SYLVAN_BIN)

$(TEST_SEM_SYLVAN_BIN): $(TEST_SEM_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_SYLVAN_OBJS)
	@test -n "$(SYLVAN_LIB)" && test -n "$(LACE_LIB)" || \
	    { echo >&2 "error: libsylvan/liblace not found. Run: make init-sylvan"; exit 1; }
	$(CC) $(INC_DIRS_SYLVAN) -I $(TEST_DIR) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) \
	    -o $@ $(TEST_SEM_SRC) $(TEST_SYLVAN_OBJS) \
	    $(SYLVAN_LIB) $(LACE_LIB) $(CLIBS_DOUBLES)

$(TEST_META_SYLVAN_BIN): $(TEST_META_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_SYLVAN_OBJS)
	@test -n "$(SYLVAN_LIB)" && test -n "$(LACE_LIB)" || \
	    { echo >&2 "error: libsylvan/liblace not found. Run: make init-sylvan"; exit 1; }
	$(CC) $(INC_DIRS_SYLVAN) -I $(TEST_DIR) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) \
	    -o $@ $(TEST_META_SRC) $(TEST_SYLVAN_OBJS) \
	    $(SYLVAN_LIB) $(LACE_LIB) $(CLIBS_DOUBLES)

test-circuits:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	bash $(TEST_DIR)/test_circuits.sh
	@chmod +x $(TEST_DIR)/test_rotation_cache.sh
	bash $(TEST_DIR)/test_rotation_cache.sh

test-benchmarks:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) $(TEST_SEM_BIN) LEAF_FLOAT_TYPE=3
	@chmod +x $(TEST_DIR)/test_benchmarks.sh
	bash $(TEST_DIR)/test_benchmarks.sh
	$(TEST_SEM_BIN)

$(TEST_META_BIN): $(TEST_META_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                  $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_META_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

test-metamorphic:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) $(TEST_META_BIN) LEAF_FLOAT_TYPE=3
	$(TEST_META_BIN)

# sim_file on invalid input returns an error and leaves the package usable,
# rather than ending the process (the CLI side of the same errors is test-cli).
$(TEST_SIMERR_BIN): $(TEST_SIMERR_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) -D_GNU_SOURCE \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_SIMERR_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

test-sim-errors:
	$(MAKE) $(TEST_SIMERR_BIN) LEAF_FLOAT_TYPE=3
	$(TEST_SIMERR_BIN)

# The core as a library calls it: circuits from a string, seeded sampling.
$(TEST_SIMAPI_BIN): $(TEST_SIMAPI_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) -D_GNU_SOURCE \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_SIMAPI_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES) $(LIBDL)

# f128 and f32: the sampling's comparisons are where precision shows.
test-sim-api:
	$(MAKE) $(BIN_DIR)/test_sim_api_f128 LEAF_FLOAT_TYPE=3
	$(BIN_DIR)/test_sim_api_f128
	$(MAKE) $(BIN_DIR)/test_sim_api_f32 LEAF_FLOAT_TYPE=0
	$(BIN_DIR)/test_sim_api_f32

# ------------------------------------------------------------------------------
# Unit tests for the GMP leaf primitive.
#
# test_unit_api cannot cover this: it is hard-wired to LEAF_BACKEND_DOUBLES and
# reads leaf.pImpl->re / ->im throughout, so leaf_primitive_mpz.c had no unit
# coverage at all (48.9% line, seven functions never executed). That blind spot
# is where the componentwise mulLeaf/divLeaf bug lived - see #12.
# ------------------------------------------------------------------------------
# ------------------------------------------------------------------------------
# Hash table unit tests.
#
# htab_resize is static and fires from htab_m_lookup_add once the load
# factor passes AVG_LEN_MAX, but no suite ever put enough entries in a table to
# reach it - htab.c sat at 70.4% line, 59.4% branch, with resize and m_clear
# never executed. The table needs no BDD package, so this links against the
# ordinary doubles objects and runs in milliseconds. The same binary tests the
# symbolic expressions and their intern table (src/symexp.c).
# ------------------------------------------------------------------------------
TEST_HTAB_SRC := $(TEST_DIR)/test_unit_htab.c
TEST_HTAB_BIN := $(BIN_DIR)/test_unit_htab

$(TEST_HTAB_BIN): $(TEST_HTAB_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                  $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_HTAB_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

test-unit-htab:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) $(TEST_HTAB_BIN) LEAF_FLOAT_TYPE=3
	$(TEST_HTAB_BIN)

# ------------------------------------------------------------------------------
# SoftFloat f128 (SOFTFLOAT=1 only): leaf helpers, snap, (1/sqrt 2)^k and the
# "%.30g" printing against fixed values, and against __float128 / glibc where
# those exist too (x86_64 Linux). Needs only the leaf primitive object.
# ------------------------------------------------------------------------------
TEST_SOFTFLOAT_SRC := $(TEST_DIR)/test_unit_softfloat.c
TEST_SOFTFLOAT_BIN := $(BIN_DIR)/test_unit_softfloat

$(TEST_SOFTFLOAT_BIN): $(TEST_SOFTFLOAT_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(LEAF_OBJ_double) | $(F128_DEPS)
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) $(BUDDY_DOUBLES_CFLAGS) \
	    -o $@ $(TEST_SOFTFLOAT_SRC) $(LEAF_OBJ_double) $(CLIBS_DOUBLES)

test-unit-softfloat:
	$(MAKE) $(TEST_SOFTFLOAT_BIN) SOFTFLOAT=1 LEAF_FLOAT_TYPE=3
	$(TEST_SOFTFLOAT_BIN)

TEST_UNIT_GMP_SRC := $(TEST_DIR)/test_unit_leaf_gmp.c
TEST_UNIT_GMP_BIN := $(BIN_DIR)/test_unit_leaf_gmp

$(TEST_UNIT_GMP_BIN): $(TEST_UNIT_GMP_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(TEST_STRESS_GMP_OBJS) \
                      $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_GMP) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_GMP \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_mpz.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_UNIT_GMP_SRC) $(TEST_STRESS_GMP_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_GMP)

test-unit-gmp: buddy_gmp $(TEST_UNIT_GMP_BIN)
	$(TEST_UNIT_GMP_BIN)

# What this Makefile does with other compilers and C libraries (Apple clang's
# fat-LTO refusal, f128 without libquadmath or glibc, GMP without libquadmath),
# simulated on the CI's Linux/GCC. Inspects the GMP binaries, hence the deps.
test-build-config: buddy_gmp $(TEST_UNIT_GMP_BIN)
	bash $(TEST_DIR)/test_build_config.sh
	bash $(TEST_DIR)/test_f128_header.sh || [ $$? -eq 77 ]  # 77: all skipped (not GNU GCC)

TEST_GROVER_SRC := $(TEST_DIR)/test_grover_matrix.c
TEST_GROVER_BIN := $(BIN_DIR)/test_grover_$(FLOAT_SUFFIX)
TEST_GROVER_GMP_BIN := $(BIN_DIR)/test_grover_gmp

$(TEST_GROVER_BIN): $(TEST_GROVER_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_GROVER_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

$(TEST_GROVER_GMP_BIN): $(TEST_GROVER_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(TEST_STRESS_GMP_OBJS) \
                        $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_GMP) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_GMP \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_mpz.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_GROVER_SRC) $(TEST_STRESS_GMP_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_GMP)

# ------------------------------------------------------------------------------
# The same Grover matrix on Sylvan.
#
# test_grover_matrix.c is backend-agnostic (test_harness.h, sim.h, interface.h,
# symb_utils.h and nothing else), so it needs only a second link. This is what
# gives Sylvan the representation breadth MoToBuddy already had from
# test-grover: before this, the Sylvan binary was only ever exercised at f128
# and GMP, so f32/f64/f80 had no Grover coverage on that backend at all.
#
# The float objects are shared with the Sylvan C suites above, so per leaf type
# this costs a link and a run rather than a rebuild.
# ------------------------------------------------------------------------------
TEST_GROVER_SYLVAN_BIN     := $(BIN_DIR)/test_grover_sylvan_$(FLOAT_SUFFIX)
TEST_GROVER_SYLVAN_GMP_BIN := $(BIN_DIR)/test_grover_sylvan_gmp

TEST_SYLVAN_GMP_OBJS := $(filter-out $(SYLVAN_GMP_OBJ_DIR)/main.o, $(OBJS_SYLVAN_GMP)) \
                        $(INTERFACE_OBJ_sylvan_gmp) \
                        $(LEAF_OBJ_sylvan_mpz) $(LEAF_OBJ_sylvan_algebraic)

$(TEST_GROVER_SYLVAN_BIN): $(TEST_GROVER_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_SYLVAN_OBJS)
	@test -n "$(SYLVAN_LIB)" && test -n "$(LACE_LIB)" || \
	    { echo >&2 "error: libsylvan/liblace not found. Run: make init-sylvan"; exit 1; }
	$(CC) $(INC_DIRS_SYLVAN) -I $(TEST_DIR) $(CFLAGS) $(SYLVAN_DOUBLES_CFLAGS) \
	    -o $@ $(TEST_GROVER_SRC) $(TEST_SYLVAN_OBJS) \
	    $(SYLVAN_LIB) $(LACE_LIB) $(CLIBS_DOUBLES)

$(TEST_GROVER_SYLVAN_GMP_BIN): $(TEST_GROVER_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(TEST_SYLVAN_GMP_OBJS)
	@test -n "$(SYLVAN_LIB)" && test -n "$(LACE_LIB)" || \
	    { echo >&2 "error: libsylvan/liblace not found. Run: make init-sylvan"; exit 1; }
	$(CC) $(INC_DIRS_SYLVAN) -I $(TEST_DIR) $(CFLAGS) $(SYLVAN_GMP_CFLAGS) \
	    -o $@ $(TEST_GROVER_SRC) $(TEST_SYLVAN_GMP_OBJS) \
	    $(SYLVAN_LIB) $(LACE_LIB) $(CLIBS_GMP)

SYLVAN_GROVER_LEAF_TYPES ?= 0 1 2 3

# The algebraic GMP case runs too. It was skipped while issue #11 was open -
# symbolic simulation segfaulted on Sylvan with algebraic GMP leaves, because
# interface_sylvan.c sized symbolic leaf payloads with a struct declared
# locally carrying the re/im shell's two fields while the algebraic shell has
# four, so reads of the last two ran off the end of the block. Adding this
# target is what found it: nothing had ever run --symbolic on that combination.
#
# This case catches the crash but not a merely truncated copy of the same
# payload - Grover's amplitudes are all in the first component, so losing the
# others is invisible here. test_sylvan.sh compares terminal labels against
# MoToBuddy+GMP on a T/H circuit for that.
test-grover-sylvan:
	@for t in $(SYLVAN_GROVER_LEAF_TYPES); do \
	    echo "=== test_grover_matrix on Sylvan, LEAF_FLOAT_TYPE=$$t ==="; \
	    $(MAKE) --no-print-directory run-sylvan-grover LEAF_FLOAT_TYPE=$$t || exit 1; \
	done
	@echo "=== test_grover_matrix on Sylvan, algebraic GMP ==="
	$(MAKE) --no-print-directory $(TEST_GROVER_SYLVAN_GMP_BIN)
	$(TEST_GROVER_SYLVAN_GMP_BIN)

run-sylvan-grover: $(TEST_GROVER_SYLVAN_BIN)
	$(TEST_GROVER_SYLVAN_BIN)

test-grover: test-grover-all

test-grover-all: test-grover-f32 test-grover-f64 test-grover-f80 \
                 test-grover-f128 test-grover-gmp

test-grover-f32:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=0
	$(MAKE) $(BIN_DIR)/test_grover_f32 LEAF_FLOAT_TYPE=0
	$(BIN_DIR)/test_grover_f32

test-grover-f64:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=1
	$(MAKE) $(BIN_DIR)/test_grover_f64 LEAF_FLOAT_TYPE=1
	$(BIN_DIR)/test_grover_f64

test-grover-f80:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=2
	$(MAKE) $(BIN_DIR)/test_grover_f80 LEAF_FLOAT_TYPE=2
	$(BIN_DIR)/test_grover_f80

test-grover-f128:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) $(BIN_DIR)/test_grover_f128 LEAF_FLOAT_TYPE=3
	$(BIN_DIR)/test_grover_f128

test-grover-gmp: buddy_gmp $(TEST_GROVER_GMP_BIN)
	$(TEST_GROVER_GMP_BIN)

test-stress: test-stress-f128 test-stress-gmp

test-stress-f128:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	@rm -f $(TEST_STRESS_F128_BIN)
	$(MAKE) $(TEST_STRESS_F128_BIN) STRESS_LEVEL=$(STRESS_LEVEL) LEAF_FLOAT_TYPE=3
	$(TEST_STRESS_F128_BIN)

test-stress-f64:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=1
	@rm -f $(TEST_STRESS_F64_BIN)
	$(MAKE) $(TEST_STRESS_F64_BIN) STRESS_LEVEL=$(STRESS_LEVEL) LEAF_FLOAT_TYPE=1
	$(TEST_STRESS_F64_BIN)

test-stress-gmp: buddy_gmp
	@rm -f $(TEST_STRESS_GMP_BIN)
	$(MAKE) $(TEST_STRESS_GMP_BIN) STRESS_LEVEL=$(STRESS_LEVEL)
	$(TEST_STRESS_GMP_BIN)

test-leaks:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	$(MAKE) $(TEST_UNIT_BIN) LEAF_FLOAT_TYPE=3
	@chmod +x $(TEST_DIR)/test_leaks.sh
	bash $(TEST_DIR)/test_leaks.sh

# Symbolic sweep over the loop-program benchmarks (LP-*), each circuit under a
# wall-clock and an address-space cap. Slow (~15 min worst case), so nightly.
# MEDUSA_TEST_TIMEOUT / MEDUSA_TEST_MEM_KB override the caps.
test-lp-symbolic:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3
	@chmod +x $(TEST_DIR)/test_lp_symbolic.sh
	bash $(TEST_DIR)/test_lp_symbolic.sh

# Builds its own CMake tree (build/mutation), not this Makefile's binaries.
test-mutation:
	bash $(TEST_DIR)/test_mutation.sh

# Instrumented build + full suite + Cobertura XML for Codecov.
# clean-artifacts first so stale .gcda counts from an earlier run do not add in.
# Default product (MoToBuddy, all leaf types). Needs no optional dependency.
coverage:
	$(MAKE) clean-artifacts
	$(MAKE) test COVERAGE=1
	$(MAKE) test-grover COVERAGE=1
	$(MAKE) coverage-report

# Coverage for the C++ gate implementations (the #else branches of the
# __cplusplus splits in gates.c / gates_symb.c). The C and C++ builds have their
# own object trees (obj/coverage vs obj/coverage-cxx), but gcovr reads every
# .gcda under the tree, so this target still starts clean and CI keeps it in
# its own job. The report goes to a separate file because the two builds
# instrument different line sets of the same sources; Codecov unions them via
# flags.
coverage-cxx:
	$(MAKE) clean-artifacts
	$(MAKE) test USE_CXX=1 COVERAGE=1
	$(MAKE) test-grover USE_CXX=1 COVERAGE=1
	$(MAKE) coverage-report COVERAGE_XML=$(COVERAGE_XML_CXX)

# Exactly what CI measures: adds the optional Sylvan backend, so the number
# matches the Codecov badge. Requires init-sylvan.
coverage-all:
	$(MAKE) clean-artifacts
	$(MAKE) test COVERAGE=1
	$(MAKE) test-grover COVERAGE=1
	$(MAKE) init-sylvan
	$(MAKE) test-sylvan COVERAGE=1
	$(MAKE) coverage-report

# Turn the .gcda/.gcno files under $(OBJ_DIR) into a report over $(SRC_DIR).
# Needs gcovr (pip install gcovr).
coverage-report:
	gcovr --root . --filter '$(SRC_DIR)/' --exclude '$(TEST_DIR)/' \
	      --xml-pretty --output $(COVERAGE_XML) --print-summary

$(TEST_STRESS_DOUBLES_BIN): $(TEST_STRESS_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(F128_LINK_DEPS) $(TEST_UNIT_OBJS) \
                        $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_DOUBLES -DLEAF_FLOAT_TYPE=$(LEAF_FLOAT_TYPE) \
	    -DSTRESS_LEVEL=$(STRESS_LEVEL) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_double.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_STRESS_SRC) $(TEST_UNIT_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_DOUBLES)

$(TEST_STRESS_GMP_BIN): $(TEST_STRESS_SRC) $(TEST_HARNESS_H) $(TEST_CONFIG_STAMP) $(TEST_STRESS_GMP_OBJS) \
                        $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a
	$(CC) $(INC_DIRS_BUDDY_GMP) -I $(TEST_DIR) $(CFLAGS) \
	    -DLEAF_BACKEND_GMP -DSTRESS_LEVEL=$(STRESS_LEVEL) \
	    -include $(LEAF_PRIM_DIR)/leaf_primitive_mpz.h \
	    -include $(BACKENDS_DIR)/interface_motobuddy.h \
	    -o $@ $(TEST_STRESS_SRC) $(TEST_STRESS_GMP_OBJS) \
	    $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a $(CLIBS_GMP)

# ==============================================================================
# buddy_gmp target
# ==============================================================================

buddy_gmp: $(OBJS_BUDDY_GMP) $(INTERFACE_OBJ_motobuddy) \
           $(LEAF_OBJ_mpz) $(LEAF_OBJ_algebraic) \
           $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a | $(BIN_DIR)
	$(LINKER) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) -o $(BIN_DIR)/MEDUSA_buddy_gmp $^ $(CLIBS_GMP)

# ==============================================================================
# buddy_doubles target (parameterized by LEAF_FLOAT_TYPE)
# ==============================================================================

ifeq ($(USE_CXX), 1)
SIM_MOSF_OBJ := $(DOUBLES_OBJ_DIR)/sim_mosf.o
else
SIM_MOSF_OBJ :=
endif

buddy_doubles: $(SIM_MOSF_OBJ) \
               $(OBJS_BUDDY_DOUBLES) \
               $(INTERFACE_OBJ_buddy_doubles) \
               $(LEAF_OBJ_double) \
               $(LEAF_OBJ_reim) \
               $(LIB_DIR)/MoToBuddy/build/src/libbuddy.a | $(BIN_DIR)
	$(LINKER) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) \
	    -o $(BIN_DIR)/MEDUSA_buddy_doubles_$(FLOAT_SUFFIX) $^ $(CLIBS_DOUBLES)
ifeq ($(LEAF_FLOAT_TYPE),3)
	ln -sfn MEDUSA_buddy_doubles_$(FLOAT_SUFFIX) $(EXEC)
endif

# Convenience aliases - recurse with the correct LEAF_FLOAT_TYPE
buddy_doubles_f32:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=0

buddy_doubles_f64:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=1

buddy_doubles_f80:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=2

buddy_doubles_f128:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3

# Build all four float variants in sequence
buddy_doubles_all:
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=0
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=1
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=2
	$(MAKE) buddy_doubles LEAF_FLOAT_TYPE=3

# ==============================================================================
# Object rules - buddy_doubles
# gates.o and gates_symb.o use GATES_CC/GATES_FLAGS (g++ -x c++ when USE_CXX=1).
# main.o gets USE_MOSF_FLAG to conditionally expose sim_mosf_file.
# sim_mosf.o only built when USE_CXX=1.
# All other objects always use CC (gcc).
# ==============================================================================

$(DOUBLES_OBJ_DIR)/gates.o: $(SRC_DIR)/gates.c | $(DOUBLES_OBJ_DIR)
	$(GATES_CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(GATES_FLAGS) \
	    $(BUDDY_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@

$(DOUBLES_OBJ_DIR)/gates_symb.o: $(SRC_DIR)/gates_symb.c | $(DOUBLES_OBJ_DIR)
	$(GATES_CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(GATES_FLAGS) \
	    $(BUDDY_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@

$(DOUBLES_OBJ_DIR)/main.o: $(SRC_DIR)/main.c | $(DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(BUDDY_DOUBLES_CFLAGS) \
	    $(USE_MOSF_FLAG) -MMD -MP -c $< -o $@

ifeq ($(USE_CXX), 1)
$(DOUBLES_OBJ_DIR)/sim_mosf.o: $(SRC_DIR)/sim_mosf.cpp | $(DOUBLES_OBJ_DIR)
	$(CXX) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) -std=c++17 $(CXX_LITERAL_FLAGS) \
	    $(BUDDY_DOUBLES_CFLAGS) -MMD -MP -c $< -o $@
endif

$(DOUBLES_OBJ_DIR)/interface_motobuddy.o: $(BACKENDS_DIR)/interface_motobuddy.c \
                                          | $(DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(BUDDY_DOUBLES_CFLAGS) \
	    -MMD -MP -c $< -o $@

$(OBJ_DIR)/leaf_primitive_double_$(FLOAT_SUFFIX).o: \
        $(LEAF_PRIM_DIR)/leaf_primitive_double.c | $(OBJ_DIR) $(F128_DEPS)
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(BUDDY_DOUBLES_CFLAGS) \
	    -MMD -MP -c $< -o $@

$(OBJ_DIR)/leaf_reim_double_$(FLOAT_SUFFIX).o: \
        $(LEAF_ALG_DIR)/leaf_reim_double.c | $(OBJ_DIR) $(F128_DEPS)
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(BUDDY_DOUBLES_CFLAGS) \
	    -MMD -MP -c $< -o $@

$(DOUBLES_OBJ_DIR)/%.o: $(SRC_DIR)/%.c | $(DOUBLES_OBJ_DIR)
	$(CC) $(INC_DIRS_BUDDY_DOUBLES) $(CFLAGS) $(BUDDY_DOUBLES_CFLAGS) \
	    -MMD -MP -c $< -o $@

# ==============================================================================
# Object rules - buddy_gmp
# ==============================================================================

$(OBJ_DIR)/buddy_gmp/gates.o: $(SRC_DIR)/gates.c | $(OBJ_DIR)/buddy_gmp
	$(GATES_CC) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) $(GATES_FLAGS) \
	    $(BUDDY_GMP_CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR)/buddy_gmp/gates_symb.o: $(SRC_DIR)/gates_symb.c | $(OBJ_DIR)/buddy_gmp
	$(GATES_CC) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) $(GATES_FLAGS) \
	    $(BUDDY_GMP_CFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR)/interface_motobuddy.o: $(BACKENDS_DIR)/interface_motobuddy.c | $(OBJ_DIR)
	$(CC) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) $(BUDDY_GMP_CFLAGS) \
	    -MMD -MP -c $< -o $@

$(OBJ_DIR)/leaf_primitive_mpz.o: $(LEAF_PRIM_DIR)/leaf_primitive_mpz.c | $(OBJ_DIR)
	$(CC) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) $(BUDDY_GMP_CFLAGS) \
	    -MMD -MP -c $< -o $@

$(OBJ_DIR)/leaf_algebraic_mpz.o: $(LEAF_ALG_DIR)/leaf_algebraic_mpz.c | $(OBJ_DIR)
	$(CC) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) $(BUDDY_GMP_CFLAGS) \
	    -MMD -MP -c $< -o $@

$(OBJ_DIR)/buddy_gmp/%.o: $(SRC_DIR)/%.c | $(OBJ_DIR)/buddy_gmp
	$(CC) $(INC_DIRS_BUDDY_GMP) $(CFLAGS) $(BUDDY_GMP_CFLAGS) \
	    -MMD -MP -c $< -o $@

# ==============================================================================
# Directory creation
# ==============================================================================

$(BIN_DIR) $(OBJ_DIR) $(OBJ_DIR)/buddy_gmp $(DOUBLES_OBJ_DIR) \
$(SYLVAN_GMP_OBJ_DIR) $(SYLVAN_DOUBLES_OBJ_DIR):
	mkdir -p $@

# Everything compiled against the float leaves waits for SoftFloat (if used).
$(DOUBLES_OBJ_DIR) $(SYLVAN_DOUBLES_OBJ_DIR): | $(F128_DEPS)

# ==============================================================================
# Dependency inclusion
# ==============================================================================

-include $(OBJS_BUDDY_GMP:.o=.d)
-include $(OBJS_BUDDY_DOUBLES:.o=.d)
# The leaf objects live outside the per-backend object dirs, so their .d files
# need including too - otherwise a header-only change (e.g. the inline wrappers
# in interface_motobuddy.h) leaves them stale and the link fails.
-include $(LEAF_OBJ_double:.o=.d) $(LEAF_OBJ_reim:.o=.d)
-include $(OBJ_DIR)/leaf_primitive_mpz.d $(OBJ_DIR)/leaf_algebraic_mpz.d
-include $(OBJS_SYLVAN_GMP:.o=.d)
-include $(OBJS_SYLVAN_DOUBLES:.o=.d)

# ==============================================================================
# Utility targets
# ==============================================================================

plot:
	@dot -T$(OF_TYPE) $(F_OUT_NAME).dot -o $(F_OUT_NAME).$(OF_TYPE)

benchmarks:
	@bash ./$(BSCRIPT_PATH)/run-benchmarks.sh

# ==============================================================================
# Init / dependency targets
# ==============================================================================

init: init-motobuddy

# Only for f128 on macOS (SOFTFLOAT=1); see SOFTFLOAT_COMMIT above. The build
# runs it by itself where needed (softfloat-lib). SoftFloat's own makefile
# compiles with a hard-coded gcc; COMPILE_C makes it use $(CC).
init-softfloat:
	rm -rf $(SOFTFLOAT_DIR)
	git clone -q $(SOFTFLOAT_REPO) $(SOFTFLOAT_DIR)
	git -C $(SOFTFLOAT_DIR) checkout -q $(SOFTFLOAT_COMMIT)
	$(MAKE) -C $(dir $(SOFTFLOAT_LIB)) SPECIALIZE_TYPE=8086-SSE SOFTFLOAT_OPTS="$(SOFTFLOAT_OPTS)" \
	    COMPILE_C='$(CC) -c -Werror-implicit-function-declaration -DSOFTFLOAT_FAST_INT64 $$(SOFTFLOAT_OPTS) $$(C_INCLUDES) -O2 -o $$@'
	echo '$(SOFTFLOAT_BUILT)' > $(SOFTFLOAT_STAMP)

# See F128_DEPS: '+' runs it under make -n too.
.PHONY: softfloat-eps-check
softfloat-eps-check:
	+@echo >&2 "error: LEAF_ABS_EPS / LEAF_REL_EPS cannot be overridden in the SoftFloat f128 build (SOFTFLOAT=1): its constants are fixed binary128 bit patterns"; exit 1

# Builds SoftFloat (init-softfloat) where it is missing, or was built from
# another pin or other options (SOFTFLOAT_BUILT); otherwise does nothing.
#
# The lock is for parallel sub-makes (make -j test) that would otherwise both
# fetch it into the same directory: the second waits, then finds it built. It
# holds the owner's PID; a lock whose owner is gone (a build killed with
# SIGKILL) is taken over, and so is one without a PID after a minute (killed
# between taking it and writing the PID). Taking over is itself serialized
# (SOFTFLOAT_LOCK.takeover), and the stale owner is checked again inside it, so
# of two waiters that saw the same dead owner, the second cannot remove the
# lock the first has just taken.
#
# The sub-make is named through SOFTFLOAT_INIT, not as $(MAKE) in the recipe:
# GNU make runs a recipe line that names $(MAKE) even under make -n, and a dry
# run must neither take the lock nor fetch anything. Under -n this is printed.
SOFTFLOAT_INIT = $(MAKE) --no-print-directory init-softfloat
SOFTFLOAT_LOCK = $(SOFTFLOAT_DIR).lock
# softfloat-lib makes it; without a recipe of its own make would have no rule
# for it where it is missing. Order-only, so an existing one is not remade.
$(SOFTFLOAT_LIB): | softfloat-lib ;

.PHONY: softfloat-lib
softfloat-lib:
	@softfloat_ok() { [ -f $(SOFTFLOAT_LIB) ] && \
	      [ "$$(cat $(SOFTFLOAT_STAMP) 2>/dev/null)" = "$(SOFTFLOAT_BUILT)" ]; }; \
	stale() { if [ -n "$$1" ]; then ! kill -0 "$$1" 2>/dev/null; \
	          else [ -d $(SOFTFLOAT_LOCK) ] && [ -n "$$(find $(SOFTFLOAT_LOCK) -maxdepth 0 -mmin +1)" ]; fi; }; \
	if ! softfloat_ok; then \
	    mkdir -p $(dir $(SOFTFLOAT_DIR)) || exit 1; \
	    until mkdir $(SOFTFLOAT_LOCK) 2>/dev/null; do \
	        [ -d $(SOFTFLOAT_LOCK) ] || { echo >&2 "error: cannot create $(SOFTFLOAT_LOCK)"; exit 1; }; \
	        owner=$$(cat $(SOFTFLOAT_LOCK)/pid 2>/dev/null); \
	        if stale "$$owner"; then \
	            if mkdir $(SOFTFLOAT_LOCK).takeover 2>/dev/null; then \
	                if [ "$$(cat $(SOFTFLOAT_LOCK)/pid 2>/dev/null)" = "$$owner" ] && stale "$$owner"; then \
	                    echo "removing a stale $(SOFTFLOAT_LOCK) (its make is gone)"; \
	                    rm -rf $(SOFTFLOAT_LOCK); \
	                fi; \
	                rmdir $(SOFTFLOAT_LOCK).takeover; continue; \
	            elif [ -n "$$(find $(SOFTFLOAT_LOCK).takeover -maxdepth 0 -mmin +1 2>/dev/null)" ]; then \
	                rmdir $(SOFTFLOAT_LOCK).takeover 2>/dev/null; continue; \
	            fi; \
	        fi; \
	        [ -n "$$waited" ] || echo "waiting for $(SOFTFLOAT_LOCK): make $$owner is building SoftFloat"; \
	        waited=1; sleep 1; \
	    done; \
	    trap 'rm -rf $(SOFTFLOAT_LOCK)' EXIT; trap 'exit 1' INT TERM; \
	    echo $$$$ > $(SOFTFLOAT_LOCK)/pid; \
	    if ! softfloat_ok; then \
	        echo "SoftFloat $(SOFTFLOAT_COMMIT) is not built in $(SOFTFLOAT_DIR) (or from other" \
	             "options): building it (make init-softfloat)"; \
	        $(SOFTFLOAT_INIT) || exit 1; \
	    fi; \
	fi

init-motobuddy: make-motobuddy
	mkdir -p $(LIB_DIR) && rm -rf $(LIB_DIR)/MoToBuddy && mv MoToBuddy $(LIB_DIR)

init-sylvan: make-sylvan
	mkdir -p $(LIB_DIR) && rm -rf $(LIB_DIR)/sylvan && mv sylvan $(LIB_DIR)

make-sylvan: download-sylvan
	cd sylvan && \
	mkdir -p deps && \
	if [ ! -d deps/lace ]; then git clone --branch v1.4.1 --depth 1 https://github.com/trolando/lace.git deps/lace; fi && \
	mkdir -p build && \
	cd build && \
	cmake .. -DCMAKE_BUILD_TYPE=$(if $(filter debug,$(BUILD)),RelWithDebInfo,Release) \
	         -DFETCHCONTENT_SOURCE_DIR_LACE="$(CURDIR)/sylvan/deps/lace" && \
	$(MAKE) -j$(N_JOBS)

download-sylvan:
	@git clone --branch v1.8.1 --depth 1 https://github.com/trolando/sylvan.git || true

make-motobuddy: download-motobuddy
	cd MoToBuddy && \
	mkdir -p build && \
	cd build && \
	cmake .. -DCMAKE_CXX_STANDARD=17 \
	         -DCMAKE_BUILD_TYPE=$(if $(filter debug,$(BUILD)),RelWithDebInfo,Release) && \
	make -j$(N_JOBS) buddy

download-motobuddy:
	@if [ ! -d MoToBuddy/.git ]; then \
		rm -rf MoToBuddy && \
		git clone "$(MOTOBUDDY_REPO)" MoToBuddy; \
	fi
	@cd MoToBuddy && git fetch --quiet origin && git checkout --quiet "$(MOTOBUDDY_COMMIT)"

make-sliqsim:
	cd .. && \
	git clone https://github.com/NTU-ALComLab/SliQSim.git || true && \
	cd SliQSim/cudd && \
	./configure --enable-dddmp --enable-obj --enable-shared --enable-static && \
	cd .. && make

# ==============================================================================
# Clean targets
# ==============================================================================

clean: clean-artifacts

clean-all: clean-artifacts clean-deps clean-benchmark

clean-artifacts:
	rm -rf $(EXEC) $(F_OUT_NAME).dot $(F_OUT_NAME).$(OF_TYPE) \
	       $(LONG_NUMS_OUT_FILE) $(OBJ_ROOT) \
	       MEDUSA_buddy_doubles_f32 MEDUSA_buddy_doubles_f64 \
	       MEDUSA_buddy_doubles_f80 MEDUSA_buddy_doubles_f128 \
	       MEDUSA_buddy_gmp \
	       MEDUSA_buddy_mpfr_256 MEDUSA_buddy_mpfr_512 \
	       MEDUSA_sylvan_gmp MEDUSA_sylvan_doubles MEDUSA_sylvan_doubles_f32 \
	       MEDUSA_sylvan_doubles_f64 MEDUSA_sylvan_doubles_f80 \
	       MEDUSA_sylvan_doubles_f128 \
	       $(TEST_UNIT_BIN) $(TEST_UNIT_GMP_BIN) $(TEST_HTAB_BIN) $(TEST_SOFTFLOAT_BIN) \
	       $(TEST_STRESS_F64_BIN) $(TEST_STRESS_F128_BIN) \
	       $(TEST_STRESS_GMP_BIN) \
	       $(TEST_SEM_BIN) $(TEST_META_BIN) $(TEST_SIMERR_BIN) $(BIN_DIR)/test_sim_api_* \
	       $(BIN_DIR)/test_benchmark_semantics_sylvan_* \
	       $(BIN_DIR)/test_grover_sylvan_* \
	       $(BIN_DIR)/test_metamorphic_sylvan_* \
	       $(BIN_DIR)/test_grover_f32 $(BIN_DIR)/test_grover_f64 \
	       $(BIN_DIR)/test_grover_f80 $(BIN_DIR)/test_grover_f128 \
	       $(TEST_GROVER_GMP_BIN)
	@rm -f $(COVERAGE_XML) $(COVERAGE_XML_CXX) $(BIN_DIR)/*.gcda $(BIN_DIR)/*.gcno $(BIN_DIR)/*.gcov

clean-deps:
	rm -rf $(LIB_DIR)

clean-benchmark:
	cd .. && rm -rf SliQSim
