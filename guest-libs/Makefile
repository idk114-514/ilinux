# Build distro- & libc-independent Linux aarch64 bridge shared libraries
# (DT_NEEDED is empty; works identically on Alpine musl, Debian/Ubuntu glibc, etc.)
#
# Compile ELF .o natively on macOS using Apple Clang (--target=aarch64-linux-gnu),
# then link via Linux aarch64 GNU ld (either native or via ilinux + Alpine binutils).

CC_ELF   := xcrun clang --target=aarch64-linux-gnu
CFLAGS   := -O2 -Wall -Wextra -fPIC -ffreestanding -fno-builtin -fno-stack-protector
ILX_BIN  ?= ../build/ilinux
ILX_ROOT ?= ../../alpine-root
LD_ELF   ?= ILX_ROOT=$(ILX_ROOT) $(ILX_BIN) /usr/bin/ld
LDFLAGS  := -shared -nostdlib --hash-style=both -z noexecstack -z max-page-size=16384

LIBS := libilx_cblas.so libilx_gpu.so libilx_vk_icd.so

all: $(LIBS)

%.o: %.c
	$(CC_ELF) $(CFLAGS) -c $< -o $@

libilx_cblas.so: libilx_cblas.o
	$(LD_ELF) $(LDFLAGS) -soname $@ -o $@ $<
	@rm -f $<

libilx_gpu.so: libilx_gpu.o
	$(LD_ELF) $(LDFLAGS) -soname $@ -o $@ $<
	@rm -f $<

libilx_vk_icd.so: libilx_vk_icd.o
	$(LD_ELF) $(LDFLAGS) -soname $@ -o $@ $<
	@rm -f $<

clean:
	rm -f *.o *.so

.PHONY: all clean
