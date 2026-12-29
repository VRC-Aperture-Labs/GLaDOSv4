################################################################################
######################### User configurable parameters #########################
# Prefer the complete Arm GNU toolchain, including its C++ runtime and binutils.
# Override for another installation: make TOOLCHAIN_ROOT=/path/to/arm-none-eabi
TOOLCHAIN_ROOT ?= $(firstword $(wildcard /Applications/ArmGNUToolchain/*/arm-none-eabi))
ifneq ($(strip $(TOOLCHAIN_ROOT)),)
override ARCHTUPLE := $(TOOLCHAIN_ROOT)/bin/arm-none-eabi-
endif
CXX_STANDARD ?= gnu++23

# filename extensions
CEXTS:=c
ASMEXTS:=s S
CXXEXTS:=cpp c++ cc

# probably shouldn't modify these, but you may need them below
ROOT=.
FWDIR:=$(ROOT)/firmware
BINDIR=$(ROOT)/bin
SRCDIR=$(ROOT)/src
INCDIR=$(ROOT)/include

WARNFLAGS+=
EXTRA_CFLAGS=
EXTRA_CXXFLAGS=

# Use one program binary to avoid cached-library metadata failures on upload.
# Set to 1 to restore hot/cold linking and smaller incremental uploads.
USE_PACKAGE:=0

# Add libraries you do not wish to include in the cold image here
# EXCLUDE_COLD_LIBRARIES:= $(FWDIR)/your_library.a
EXCLUDE_COLD_LIBRARIES:= 

# Set this to 1 to add additional rules to compile your project as a PROS library template
IS_LIBRARY:=0
# TODO: CHANGE THIS! 
# Be sure that your header files are in the include directory inside of a folder with the
# same name as what you set LIBNAME to below.
LIBNAME:=libbest
VERSION:=1.0.0
# EXCLUDE_SRC_FROM_LIB= $(SRCDIR)/unpublishedfile.c
# this line excludes opcontrol.c and similar files
EXCLUDE_SRC_FROM_LIB+=$(foreach file, $(SRCDIR)/main,$(foreach cext,$(CEXTS),$(file).$(cext)) $(foreach cxxext,$(CXXEXTS),$(file).$(cxxext)))

# files that get distributed to every user (beyond your source archive) - add
# whatever files you want here. This line is configured to add all header files
# that are in the directory include/LIBNAME
TEMPLATE_FILES=$(INCDIR)/$(LIBNAME)/*.h $(INCDIR)/$(LIBNAME)/*.hpp

.DEFAULT_GOAL=quick

# PROS monolith.bin depends on the output directory after a clean build.
$(BINDIR):
	@mkdir -p "$@"

# ---- Ocean -------------------------------------------------------------------
# The robot logic and GUI are Ocean (ocean/), built into three objects that PROS links in:
#   bin/ocean.o          the robot package plus ocean-v5/pros, compiled from LLVM IR
#   bin/ocean_shims.o    ARM C shims from ocean-v5/pros/shims.c
#   bin/ocean_runtime.o  the Ocean runtime (allocation, arrays, panics)
# Override paths on the command line, e.g. make OCEAN_V5=~/src/ocean-v5
OCEAN         ?= ocean
OCEAN_CLANG   ?= clang
OCEAN_DIR     := $(ROOT)/ocean
OCEAN_V5      ?= $(firstword $(wildcard $(ROOT)/../ocean-v5 $(if $(strip $(OCEAN_MOD_CACHE)),$(OCEAN_MOD_CACHE),$(HOME)/.cache/ocean/modules)/github.com/junglehornet/ocean-v5@latest))
# Vendored copy of compiler/runtime/core.c from the Ocean compiler, taken at
# commit 6463132 (v0.9.5), patched for 32-bit ARM/newlib (oc_u128 and memalign).
# It must match the installed compiler: recopy it after upgrading ocean.
OCEAN_RUNTIME ?= $(OCEAN_DIR)/runtime/core.c
# Recursive (=) so it picks up MFLAGS from common.mk: the object must use the
# same CPU, FPU, float ABI (hard on PROS 4.2) and Thumb mode as PROS.
OCEAN_ARCH     = --target=armv7a-none-eabi $(filter -mcpu=% -mfpu=% -mfloat-abi=% -mthumb,$(MFLAGS))
# Must be set before common.mk, which reads ELF_DEPS when it defines the link rules.
ELF_DEPS      += $(BINDIR)/ocean.o $(BINDIR)/ocean_shims.o $(BINDIR)/ocean_runtime.o

################################################################################
################################################################################
########## Nothing below this line should be edited by typical users ###########
-include ./common.mk

# ---- Ocean rules (after common.mk so MFLAGS/CC are defined) ------------------
OCEAN_SOURCES := $(shell find $(OCEAN_DIR) $(OCEAN_V5)/pros $(OCEAN_V5)/lvgl -name '*.oc' ! -name '*_test.oc' 2>/dev/null)

# 1. Ocean -> LLVM IR. Ocean has no V5 target: emit for wasm32 (32-bit pointers,
#    no embedded host runtime), then drop its target lines so clang targets ARM.
$(BINDIR)/ocean.ll: $(OCEAN_SOURCES) $(OCEAN_DIR)/ocean.mod $(OCEAN_DIR)/ocean.sum
	$(VV)mkdir -p $(BINDIR)
	$(call test_output_2,Compiled Ocean $(OCEAN_DIR) ,env OCOS=js OCARCH=wasm $(OCEAN) build --emit-llvm $(OCEAN_DIR) -o $(BINDIR)/ocean.wasm.ll,$(OK_STRING))
	$(VV)sed -E '/^target (datalayout|triple) =/d' $(BINDIR)/ocean.wasm.ll > $@

# 2. LLVM IR -> Cortex-A9 object.
$(BINDIR)/ocean.o: $(BINDIR)/ocean.ll
	$(call test_output_2,Compiled $< ,$(OCEAN_CLANG) $(OCEAN_ARCH) -Os -ffunction-sections -fdata-sections -funwind-tables -fno-pic -Wno-override-module -c -x ir $< -o $@,$(OK_STRING))

# 3. ARM C shims (aggregate sensor ABI and PROS 4.2.2 workarounds), built with PROS's GCC.
$(BINDIR)/ocean_shims.o: $(OCEAN_V5)/pros/shims.c
	$(VV)mkdir -p $(BINDIR)
	$(call test_output_2,Compiled Ocean shims ,$(CC) -c $(MFLAGS) $(INCLUDE) $(CPPFLAGS) $(GCCFLAGS) -o $@ $<,$(OK_STRING))

# 4. The Ocean runtime, built with PROS's GCC and newlib. -DOC_LIBRARY drops the
#    executable startup code (PROS provides main), as ocean does for library
#    builds. -D_longjmp=longjmp: newlib only has longjmp. -D__thread= makes its
#    thread-locals plain globals: newlib on the V5 has no thread pointer.
#    -D__wasm__ disables the 32 MiB mmap slab allocator (newlib has no sys/mman.h).
$(BINDIR)/ocean_runtime.o: $(OCEAN_RUNTIME)
	$(VV)mkdir -p $(BINDIR)
	$(call test_output_2,Compiled Ocean runtime ,$(CC) -c $(MFLAGS) $(CPPFLAGS) $(GCCFLAGS) -w -DOC_LIBRARY -D__thread= -D_longjmp=longjmp -D__wasm__ -o $@ $<,$(OK_STRING))
