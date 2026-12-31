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
# The robot logic and GUI are Ocean (ocean/), built into two objects that PROS links in:
#   bin/ocean.o          the robot package, ocean-v5, and Ocean's bare-metal V5 runtime
#   bin/ocean_shims.o    ARM C shims from ocean-v5/pros/shims.c
# Override paths on the command line, e.g. make OCEAN_V5=~/src/ocean-v5 OCEAN_SYSROOT=/usr/arm-none-eabi
OCEAN         ?= ocean
OCEAN_DIR     := $(ROOT)/ocean
OCEAN_V5      ?= $(firstword $(wildcard $(ROOT)/../ocean-v5 $(if $(strip $(OCEAN_MOD_CACHE)),$(OCEAN_MOD_CACHE),$(HOME)/.cache/ocean/modules)/github.com/junglehornet/ocean-v5@latest))
OCEAN_SYSROOT ?= $(firstword $(wildcard $(TOOLCHAIN_ROOT)/arm-none-eabi /usr/arm-none-eabi) $(shell $(ARCHTUPLE)gcc -print-sysroot 2>/dev/null))
# PROS 4.2 compiles with -mfloat-abi=hard; leave empty for older softfp templates.
OCEAN_CFLAGS  ?= -mfloat-abi=hard
# Must be set before common.mk, which reads ELF_DEPS when it defines the link rules.
ELF_DEPS      += $(BINDIR)/ocean.o $(BINDIR)/ocean_shims.o

################################################################################
################################################################################
########## Nothing below this line should be edited by typical users ###########
-include ./common.mk

# Silence GNU ld 2.39+ warning on PROS's prebuilt libm.a missing .note.GNU-stack.
LNK_FLAGS += -z noexecstack

# ---- Ocean rules (after common.mk so MFLAGS/CC are defined) ------------------
OCEAN_SOURCES := $(shell find $(OCEAN_DIR) $(OCEAN_V5)/pros $(OCEAN_V5)/runtime $(OCEAN_V5)/lvgl -name '*.oc' ! -name '*_test.oc' 2>/dev/null)

# 1. Ocean -> Cortex-A9 object (includes Ocean's bare-metal VEX V5 runtime).
$(BINDIR)/ocean.o: $(OCEAN_SOURCES) $(OCEAN_DIR)/ocean.mod $(OCEAN_DIR)/ocean.sum
	$(VV)mkdir -p $(BINDIR)
	$(call test_output_2,Compiled Ocean $(OCEAN_DIR) ,env OCEAN_SYSROOT="$(OCEAN_SYSROOT)" $(OCEAN) build --target=armv7a-vexv5 -c --clangflags "$(OCEAN_CFLAGS)" $(OCEAN_DIR) -o $@,$(OK_STRING))

# 2. ARM C shims (per-task Ocean TLS, aggregate sensor ABI, PROS 4.2.2 workarounds), built with PROS's GCC.
$(BINDIR)/ocean_shims.o: $(OCEAN_V5)/pros/shims.c
	$(VV)mkdir -p $(BINDIR)
	$(call test_output_2,Compiled Ocean shims ,$(CC) -c $(MFLAGS) $(INCLUDE) $(CPPFLAGS) $(GCCFLAGS) -o $@ $<,$(OK_STRING))
