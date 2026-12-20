# ilinux - build on macOS (10.8 through modern Intel macOS) with Xcode / CLT.
#
#   make            build build/ilinux
#   make guests     build the Linux test guests (needs a Linux host; normally done
#                   on the Linux side and shipped over, see scripts/build-guest.sh)
#   make check      run the static hello guest

SDK    ?= $(shell xcrun --show-sdk-path 2>/dev/null || echo /Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX10.8.sdk)
CC     := xcrun clang
# On Xcode 15+ (ld_prime), -no_pie is only supported by the classic linker.
LD_CLASSIC := $(shell printf 'int main(void){return 0;}\n' | $(CC) -Wl,-ld_classic -x c - -o /dev/null 2>/dev/null && echo -Wl,-ld_classic)
# On macOS 12+ ld enables chained fixups by default, which disables -image_base.
LD_NO_FIXUP := $(shell printf 'int main(void){return 0;}\n' | $(CC) -Wl,-no_fixup_chains -x c - -o /dev/null 2>/dev/null && echo -Wl,-no_fixup_chains)
# Target 10.8 only when building against the 10.8 SDK; newer SDKs default to
# their own minimum deployment target.
MINVER := $(if $(findstring 10.8,$(SDK)),-mmacosx-version-min=10.8,)
# NOTE: no -g -- on Mach-O the DWARF lives inside __TEXT, and the loader has to
# stay small because it is pinned at 0x10000 (see LDFLAGS).
CFLAGS := -O1 -Wall -Wno-unused-function -Wno-comment -I/opt/local/include -isysroot $(SDK) $(MINVER)
# ilinux must be linked non-PIE at a very low address: macOS will not let a
# process map below its own main executable, and Linux non-PIE guests need
# 0x400000.  __ILX_LOW is a zero-file-size PROT_NONE Mach-O segment spanning
# 0x400000..0x10000000 so XNU reserves the non-PIE guest range before dyld and
# libmalloc initialize (preventing libmalloc from placing regions with cookies
# inside 0x400000..0x10000000 on macOS 10.15+).
LDFLAGS := $(LD_CLASSIC) $(LD_NO_FIXUP) -Wl,-no_pie -Wl,-image_base,0x10000 -Wl,-pagezero_size,0x4000 \
           -Wl,-segaddr,__ILX_LOW,0x400000 -Wl,-segprot,__ILX_LOW,rwx,-
# HDE64 (a small BSD-licensed decoder, src/hde/) replaced capstone: the runtime
# rewrites every library as it is mapped, so the decoder has to be inside the
# loader image, and capstone's 6 MB moved dyld into the guest's address space.
ILX_MOD_USB ?= 1
MOD_SRC :=
ifeq ($(ILX_MOD_USB),1)
CFLAGS  += -DILX_MOD_USB=1
MOD_SRC += src/mod_usb.c
endif

SRC    := src/main.c src/loader.c src/trap.c src/gs.c src/fs.c src/sig.c src/tty.c \
          src/event.c src/net.c src/proc.c src/thread.c src/epoll.c src/dis.c \
          src/inotify.c src/timerfd.c src/signalfd.c src/posixtimer.c src/ptrace.c \
          src/shm.c src/vdso.c $(MOD_SRC) src/hde/hde64.c src/raw.S
HDR    := src/ilx.h

all: build/ilinux

build/ilinux: $(SRC) $(HDR)
	@mkdir -p build
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC)

check: build/ilinux
	./build/ilinux guest/bin/hello

clean:
	rm -rf build

.PHONY: all check clean
