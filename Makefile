# ilinux - build on macOS (Intel 10.8 through modern macOS, and Apple Silicon arm64) with Xcode / CLT.
#
#   make            build build/ilinux
#   make check      run the static hello guest

UNAME_M := $(shell uname -m)
SDK     ?= $(shell xcrun --show-sdk-path 2>/dev/null || echo /Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX10.8.sdk)
CC      := xcrun clang

MINVER := $(if $(findstring 10.8,$(SDK)),-mmacosx-version-min=10.8,)
CFLAGS := -O1 -Wall -Wno-unused-function -Wno-comment -isysroot $(SDK) $(MINVER)

ifeq ($(UNAME_M),arm64)
# Apple Silicon (arm64): XNU requires default 4 GB __PAGEZERO; modern Linux
# aarch64 ELFs (Alpine, Debian, Ubuntu) are PIE and map above 0x100000000.
# Setting LC_BUILD_VERSION sdk=11.0 enables XNU legacy x18 preservation across
# signal delivery and preemption (Linux aarch64 uses x18 as a normal GPR).
CFLAGS  += -mmacosx-version-min=11.0
LDFLAGS := -pthread -Wl,-platform_version,macos,11.0,11.0
ARCH_SRC := build/dbt_arm64.o
else
# Intel (x86_64): link non-PIE at 0x10000 with __ILX_LOW reserving
# 0x400000..0x10000000 so Linux non-PIE guests can load at 0x400000.
LD_CLASSIC  := $(shell printf 'int main(void){return 0;}\n' | $(CC) -Wl,-ld_classic -x c - -o /dev/null 2>/dev/null && echo -Wl,-ld_classic)
LD_NO_FIXUP := $(shell printf 'int main(void){return 0;}\n' | $(CC) -Wl,-no_fixup_chains -x c - -o /dev/null 2>/dev/null && echo -Wl,-no_fixup_chains)
CFLAGS  += -I/opt/local/include
LDFLAGS := $(LD_CLASSIC) $(LD_NO_FIXUP) -Wl,-no_pie -Wl,-image_base,0x10000 -Wl,-pagezero_size,0x4000 \
           -Wl,-segaddr,__ILX_LOW,0x400000 -Wl,-segprot,__ILX_LOW,rwx,-
ARCH_SRC := src/hde/hde64.c
endif

# Optional pluggable host hardware / I/O modules (toggleable for macOS vs iOS):
#   ILX_MOD_AMX=1   Accelerate.framework (Apple AMX / SME BLAS & vDSP)
#   ILX_MOD_GPU=1   Metal.framework + MoltenVK Vulkan ICD thunk
#   ILX_MOD_GLES=1  Native OpenGLES (iOS) / CGL OpenGL (macOS) hardware bridge
#   ILX_MOD_AUDIO=1 Native AudioToolbox (AudioQueue) OSS /dev/dsp + /dev/mixer
#   ILX_MOD_USB=1   USB-Serial (/dev/ttyUSB*, DTR/RTS, IOSSIOSPEED) & libusb
# Example iOS-style build without USB:  make ILX_MOD_USB=0
ILX_MOD_AMX   ?= $(if $(filter arm64,$(UNAME_M)),1,0)
ILX_MOD_GPU   ?= $(if $(filter arm64,$(UNAME_M)),1,0)
ILX_MOD_GLES  ?= $(if $(filter arm64,$(UNAME_M)),1,0)
ILX_MOD_AUDIO ?= 1
ILX_MOD_USB   ?= 1

MOD_SRC :=
ifeq ($(ILX_MOD_AMX),1)
CFLAGS  += -DILX_MOD_AMX=1
MOD_SRC += src/mod_amx.c
endif
ifeq ($(ILX_MOD_GPU),1)
CFLAGS  += -DILX_MOD_GPU=1
MOD_SRC += src/mod_gpu.c
endif
ifeq ($(ILX_MOD_GLES),1)
CFLAGS  += -DILX_MOD_GLES=1
MOD_SRC += src/mod_gles.c
endif
ifeq ($(ILX_MOD_AUDIO),1)
CFLAGS  += -DILX_MOD_AUDIO=1
MOD_SRC += src/mod_audio.c
endif
ifeq ($(ILX_MOD_USB),1)
CFLAGS  += -DILX_MOD_USB=1
MOD_SRC += src/mod_usb.c
endif

SRC    := src/main.c src/loader.c src/trap.c src/gs.c src/fs.c src/sig.c src/tty.c \
          src/event.c src/net.c src/proc.c src/thread.c src/epoll.c src/dis.c \
          src/inotify.c src/timerfd.c src/signalfd.c src/posixtimer.c src/ptrace.c \
          src/shm.c src/vdso.c src/hostcall.c $(MOD_SRC) $(ARCH_SRC) src/raw.S
HDR    := src/ilx.h src/hostcall.h src/ios_compat.h src/dbt_arm64.h

all: build/ilinux

build/dbt_arm64.o: src/dbt_arm64.c src/dbt_arm64.h $(HDR)
	@mkdir -p build
	$(CC) $(subst -O1,-O2,$(CFLAGS)) -c src/dbt_arm64.c -o $@

build/ilinux: $(SRC) $(HDR)
	@mkdir -p build
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC)

check: build/ilinux
	./build/ilinux guest/bin/hello

clean:
	rm -rf build

.PHONY: all check clean
