#!/bin/sh
# Build the Linux test guests.  Run this on the Linux side; the resulting ELFs
# land in guest/bin and are read by ilinux on the Mac.
set -e
cd "$(dirname "$0")/.."
mkdir -p guest/bin
CC=${CC:-cc}
# -pie: macOS cannot map below 4 GB, so guests must not link at 0x400000.
$CC -nostdlib -static-pie -o guest/bin/hello guest/hello.S
$CC -static-pie -o guest/bin/hello-glibc guest/hello-glibc.c
$CC -static-pie -o guest/bin/fork guest/fork.c
$CC -static-pie -o guest/bin/sig guest/sig.c
$CC -static-pie -o guest/bin/ttyinfo guest/ttyinfo.c
$CC -static-pie -o guest/bin/blk guest/blk.c
$CC -static-pie -o guest/bin/ttyraw guest/ttyraw.c
$CC -static-pie -o guest/bin/sock guest/sock.c
$CC -static-pie -o guest/bin/timerfd guest/timerfd.c
$CC -static-pie -o guest/bin/signalfd guest/signalfd.c
$CC -static-pie -o guest/bin/pt guest/pt.c
$CC -g -O0 -static-pie -o guest/bin/gdbtest guest/gdbtest.c
$CC -static-pie -o guest/bin/fifoprobe guest/fifoprobe.c
$CC -static-pie -o guest/bin/jobtest guest/jobtest.c
$CC -static-pie -o guest/bin/dns guest/dns.c
$CC -static-pie -o guest/bin/icmp guest/icmp.c
echo "built guest/bin/{hello,hello-glibc,fork,sig,ttyinfo,blk,sock,dns,icmp}"
