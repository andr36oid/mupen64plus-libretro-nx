LOCAL_PATH := $(call my-dir)

ROOT_DIR     := $(LOCAL_PATH)/../..
LIBRETRO_DIR := $(ROOT_DIR)/libretro
INCFLAGS     := -I$(ROOT_DIR)/GLideN64/src/GLideNHQ/inc

# Reset flags that the common makefile doesn't properly handle
platform     := android
COREFLAGS    :=
COREASMFLAGS :=
CORELDLIBS   :=
DYNAFLAGS    :=
GLES         :=
GLFLAGS      :=
HAVE_NEON    :=
SOURCES_C    :=
SOURCES_CXX  :=
SOURCES_ASM  :=
SOURCES_NASM :=
ANDROID      := 1
AWK          ?= awk
STRINGS      ?= strings
TR           ?= tr
HAVE_PARALLEL_RSP ?= 0
HAVE_PARALLEL_RDP ?= 0
HAVE_THR_AL       ?= 0
LLE               ?= 0
LOCAL_SHORT_COMMANDS := true
WITH_DYNAREC :=

ifeq ($(TARGET_ARCH_ABI),armeabi-v7a)
  WITH_DYNAREC := arm
  HAVE_NEON := 1
  STRINGS := arm-linux-androideabi-$(STRINGS)
  LLE = 1
  HAVE_PARALLEL_RSP = 1
  HAVE_PARALLEL_RDP = 1
  HAVE_THR_AL = 1
else ifeq ($(TARGET_ARCH_ABI),arm64-v8a)
  WITH_DYNAREC := aarch64
  STRINGS := aarch64-linux-android-$(STRINGS)
  LLE = 1
  HAVE_PARALLEL_RSP = 1
  HAVE_PARALLEL_RDP = 1
  HAVE_THR_AL = 1
else ifeq ($(TARGET_ARCH_ABI),x86)
  WITH_DYNAREC := x86
  STRINGS := i686-linux-android-$(STRINGS)
  COREASMFLAGS := -f elf -d ELF_TYPE -DPIC
  COREFLAGS := -fPIC
else ifeq ($(TARGET_ARCH_ABI),x86_64)
  WITH_DYNAREC := x86_64
  STRINGS := x86_64-linux-android-$(STRINGS)
endif

ifeq ($(GLES3),1)
  GLLIB := -lGLESv3
else
  GLES  := 1
  GLLIB := -lGLESv2
endif

include $(ROOT_DIR)/Makefile.common

COREFLAGS += -D__LIBRETRO__ -DOS_ANDROID -DUSE_FILE32API -DM64P_PLUGIN_API -DM64P_CORE_PROTOTYPES -D_ENDUSER_RELEASE -DSINC_LOWER_QUALITY -DMUPENPLUSAPI -DTXFILTER_LIB -D__VEC4_OPT $(INCFLAGS) $(GLFLAGS) $(DYNAFLAGS) -DANDROID -DEGL_EGLEXT_PROTOTYPES -DHAVE_POSIX_MEMALIGN=1

ifeq ($(LLE), 1)
   COREFLAGS += -DHAVE_LLE
endif

ifeq ($(HAVE_PARALLEL_RSP), 1)
   COREFLAGS += -DHAVE_MMAP=1
endif

GIT_VERSION := " $(shell git rev-parse --short HEAD || echo unknown)"
ifneq ($(GIT_VERSION)," unknown")
  COREFLAGS += -DGIT_VERSION=\"$(GIT_VERSION)\"
endif

include $(CLEAR_VARS)

# andr36oid: A35=1 tunes for the RK3326 (Cortex-A35, ARMv8.0, no LSE); PGO=<file> adds -fprofile-use
A35_FLAGS :=
A35_LDFLAGS :=
ifeq ($(A35),1)
  A35_FLAGS += -mcpu=cortex-a35 -mno-outline-atomics -fomit-frame-pointer -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
  # ThinLTO (A35_LTO=0 turns it off for comparisons): 1 to 2 % less CPU per frame on the Ultra, same emulated RAM
  ifneq ($(A35_LTO),0)
    A35_FLAGS += -flto=thin
    A35_LDFLAGS += -flto=thin
  endif
endif
# BENCH=1: measurement build (libretro.c N64A35_BENCH: state, input script and frame log from RetroArch's files/n64bench)
ifeq ($(BENCH),1)
  A35_FLAGS += -DN64A35_BENCH
endif
ifneq ($(PGO),)
  A35_FLAGS += -fprofile-use=$(abspath $(LIBRETRO_DIR)/$(PGO)) -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled
endif

include $(CLEAR_VARS)
LOCAL_MODULE           := retro
LOCAL_SRC_FILES        := $(SOURCES_CXX) $(SOURCES_C) $(SOURCES_ASM) $(SOURCES_NASM)
LOCAL_ASMFLAGS         := $(COREASMFLAGS)
LOCAL_CPPFLAGS         := -std=gnu++11 $(CXXFLAGS) $(COREFLAGS) $(A35_FLAGS)
LOCAL_CFLAGS           := $(CFLAGS) $(COREFLAGS) $(A35_FLAGS)
LOCAL_LDFLAGS          := -Wl,-version-script=$(LIBRETRO_DIR)/link.T $(A35_LDFLAGS)
LOCAL_LDLIBS           := -llog -lEGL $(GLLIB) $(CORELDLIBS)
LOCAL_STATIC_LIBRARIES := 
LOCAL_CPP_FEATURES     := exceptions
LOCAL_ARM_MODE         := arm
LOCAL_ARM_NEON         := true
LOCAL_CONLYFLAGS       := -std=gnu11

include $(BUILD_SHARED_LIBRARY)
