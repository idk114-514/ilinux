/*
 * loader.c - map a Linux ELF into this process and rewrite its syscalls.
 *
 * Everything here runs on the loader thread, before any guest code executes, so
 * Darwin libc is fair game (the guest's %gs trickery has not started yet).
 */
#include "ilx.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <mach-o/loader.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include "ios_compat.h"
#include "dbt_arm64.h"

int ilx_verbose = 0;

#define PAGE ILX_PAGE_SIZE
#define ALIGN_DOWN(x) ((x) & ~(uint64_t)(PAGE - 1))
#define ALIGN_UP(x)   (((x) + PAGE - 1) & ~(uint64_t)(PAGE - 1))

/* Linux picks 0x555555554000 for PIE images and 0x400000 for non-PIE.  The low
   4 GB is not mappable on macOS (kernel policy), so non-PIE is a hard error and
   PIE gets the address Linux itself would have used. */
#ifdef ILX_IOS
/* iOS caps the user vm_map below 0x1000000000 (64 GB): mach_vm_allocate above
   that fails with KERN_INVALID_ADDRESS (and mmap(MAP_FIXED) there even kills
   the process). The macOS layout is out of reach, so the Guest lives in the
   16..64 GB window:
     0x400000000 PIE images, 0x480000000 interpreter, 0x500000000 brk/mmap,
     stack top 0xff0000000. */
#define ILX_PIE_BASE    0x400000000ULL
#define ILX_LOW_LIMIT   0x100000000ULL
#define ILX_INTERP_BASE 0x480000000ULL
#define ILX_STACK_TOP   0xf00000000ULL
#define ILX_STACK_SIZE  (8ULL << 20)
#else
#define ILX_PIE_BASE  0x555555554000ULL
#define ILX_LOW_LIMIT 0x100000000ULL

/* The guest stack lives high up, like Linux's.  0x7ffffffde000 is inside
   macOS's commpage, so we sit a little lower. */
#define ILX_INTERP_BASE 0x7f0000000000ULL   /* where ld-linux goes */
#define ILX_STACK_TOP  0x7ffe00000000ULL
#define ILX_STACK_SIZE (8ULL << 20)
#endif

/*
 * Reserve the guest's span before Darwin can put anything of *ours* in it.
 *
 * A non-PIE guest is linked at 0x400000 and has to be mapped there, MAP_FIXED --
 * but this Mac's heap lives just above that.  The environment vector was the
 * first casualty: ilx_fs_init() calls setenv(), setenv() malloc's a new vector,
 * and Darwin's malloc handed it 0x803700 -- inside the span python3.13 wants.
 * The mapping then wiped it, and the very next strncmp() over environ read guest
 * code as a pointer ("SIGSEGV at rip=libsystem_c+0x26c0, rdi=0x65b").
 *
 * So the holes in the span are taken with PROT_NONE first, before anything of
 * ours is allocated; malloc then puts its regions somewhere else entirely.  The
 * parts that are already in use -- libcapstone, our own image -- are left alone:
 * they are needed until the guest has been rewritten and mapped, which is the
 * same reason ilx_capstone_dead is set afterwards.
 *
 * Called from main() before ilx_fs_init(), i.e. before the process has malloc'd
 * anything.  Best effort: the path may still need the guest overlay (which is
 * not up yet), in which case nothing is reserved and the loader's own collision
 * checks are all that is left.
 */
/*
 * The allocator's own regions are the other half of that problem, and reserving
 * holes does not touch them: Darwin maps its first heap regions while libsystem
 * initialises, long before main() runs, and on this machine they land at
 * 0x800000 (1 MB) and 0x1000000 (8 MB) -- the first of which is inside the span
 * a large guest wants.  Mapping the guest over it leaves the allocator's free
 * lists pointing into guest data, and the next malloc hands out memory in the
 * middle of the guest's read-only segment.  (That is not hypothetical: the
 * environment vector went to 0x803700, and the mapping wiped it.)
 *
 * So the region is drained instead: every block it can still hand out is taken
 * and deliberately never freed.  The allocator then has to grow into a *fresh*
 * region, and a fresh region cannot land in the span -- every hole there is
 * already mapped PROT_NONE by the caller.  The blocks are a few hundred KB that
 * turn into guest memory a moment later; nothing is lost but the address space.
 */
/* Take every hole in [lo, hi) with PROT_NONE, so that Darwin can never hand the
   range out to something of ours later.  What is already mapped is left alone
   and reported: it is either one of our own images (needed until the guest has
   been rewritten) or an allocator region, which drain_heap_inside() handles. */
static uint64_t take_holes(uint64_t lo, uint64_t hi, const char *what, int *had_rw)
{
    uint64_t a = lo, taken = 0;
    if (had_rw) *had_rw = 0;
    while (a < hi) {
        mach_vm_address_t probe = a;
        mach_vm_size_t sz = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &probe, &sz,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &cnt, &obj);
        if (kr != KERN_SUCCESS) {            /* nothing mapped from here on */
            if (mmap((void *)(uintptr_t)a, (size_t)(hi - a), PROT_NONE,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED)
                taken += hi - a;
            break;
        }
        if (probe < a) probe = a;            /* the region containing a */
        if (probe < hi && info.protection != VM_PROT_NONE && had_rw) *had_rw = 1;
        if (ilx_verbose && probe > a)
            printf("  free range in %s: 0x%llx..0x%llx\n", what,
                   (unsigned long long)a, (unsigned long long)probe);
        else if (ilx_verbose)
            printf("  already mapped in %s: 0x%llx..0x%llx prot=%d\n", what,
                   (unsigned long long)probe, (unsigned long long)(probe + sz),
                   (int)info.protection);
        if (probe > a) {
            uint64_t n = probe - a;
            if (n > hi - a) n = hi - a;
            if (mmap((void *)(uintptr_t)a, (size_t)n, PROT_NONE,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED)
                taken += n;
        }
        uint64_t next = probe + sz;
        if (next <= a) break;                /* no progress: give up quietly */
        a = next;
    }
    if (ilx_verbose)
        printf("[ilx] reserved %llu bytes of holes in %s (0x%llx..0x%llx)\n",
               (unsigned long long)taken, what,
               (unsigned long long)lo, (unsigned long long)hi);
    return taken;
}

static void drain_heap_inside(uint64_t lo, uint64_t hi)
{
    /* Sizes across the allocator's zone boundaries: Darwin serves <=256 bytes
       from its nano zone, a few KB from tiny, and larger ones from small. */
    static const size_t sizes[] = { 16, 64, 256, 1024, 4096, 16384 };
    /* The blocks are deliberately leaked -- they must stay allocated -- but the
       pointers are not kept: one XOR sink keeps the calls from being elided,
       where an array of them would add 1.6 MB to this image's BSS and push
       libcapstone (and with it every other dylib) up into the guest's range. */
    static volatile uintptr_t sink;
    int drained = 0;
    for (unsigned s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        int outside = 0;
        for (int i = 0; i < 200000 && outside < 16; i++) {
            void *p = malloc(sizes[s]);
            if (!p) break;
            uint64_t v = (uint64_t)(uintptr_t)p;
            sink ^= v;
            if (v >= lo && v < hi) { outside = 0; drained++; }
            else outside++;
        }
    }
    if (ilx_verbose)
        printf("[ilx] drained %d blocks out of 0x%llx..0x%llx\n", drained,
               (unsigned long long)lo, (unsigned long long)hi);
}

void ilx_reserve_guest_span(const char *path)
{
    if (!path) return;
    /* The overlay is not up yet, so the same rule is applied by hand: an
       absolute guest path is usually the userland we ship ("/" + path), and
       otherwise the Mac's own file of that name. */
    int fd = -1;
    if (path[0] == '/') {
        const char *root = getenv("ILX_ROOT");
        if (!root) root = "root";
        char cand[4096];
        if (strlen(root) + strlen(path) + 1 <= sizeof cand) {
            strcpy(cand, root); strcat(cand, path);
            fd = open(cand, O_RDONLY);
        }
    }
    if (fd < 0) fd = open(path, O_RDONLY);
    if (fd < 0) return;
    Elf64_Ehdr eh;
    if (read(fd, &eh, sizeof eh) != (ssize_t)sizeof eh ||
        memcmp(eh.e_ident, "\177ELF", 4) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 || eh.e_phnum > 128) {
        close(fd);
        return;
    }
    Elf64_Phdr ph[128];
    if (pread(fd, ph, (size_t)eh.e_phnum * sizeof ph[0], (off_t)eh.e_phoff) !=
        (ssize_t)((size_t)eh.e_phnum * sizeof ph[0])) {
        close(fd);
        return;
    }
    close(fd);

    uint64_t bias = (eh.e_type == ET_DYN) ? ILX_PIE_BASE : 0;
    uint64_t lo = ~0ULL, hi = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    if (hi == 0) return;
    uint64_t start = ALIGN_DOWN(bias + lo), end = ALIGN_UP(bias + hi);
    if (start < ALIGN_UP(sizeof(Elf64_Ehdr))) return;   /* never take page zero */

    int rw = 0;
    take_holes(start, end, "the guest's span", &rw);
    if (rw) drain_heap_inside(start, end);

    /*
     * ... and the whole low range a non-PIE image could ever ask for, not just
     * the image we were started with.
     *
     * `ld-linux --list /usr/bin/python3.13` is the case that found this: ld.so
     * maps *that* program, at 0x400000, because it is non-PIE -- and the mapping
     * covers Darwin's heap at 0x800000, which we had already filled but not
     * reserved, so the allocator's own region vanished and the next malloc'd
     * buffer in this runtime turned into a SIGBUS inside ilx_patch_mapped.
     *
     * The span of the image we were started with is not the only one that will
     * ever be mapped; the guest's ld.so maps others.  Taking the holes here
     * costs address space that nothing else wanted (that is what "hole" means),
     * and it makes every fixed mapping in the range safe -- the guest's own
     * MAP_FIXED simply replaces our PROT_NONE.
     */
#ifndef __aarch64__
    {
        uint64_t lo2 = 0x400000, hi2 = 0x10000000;   /* every non-PIE image lives here */
        if (hi2 > start || lo2 < end) {              /* only the part not already done */
            int rw2 = 0;
            take_holes(lo2, hi2, "the low range", &rw2);
            if (rw2) drain_heap_inside(lo2, hi2);
        }
    }
#endif
}

/*
 * The guest's brk() area needs the same treatment, and for the same reason: it
 * is memory the guest takes with MAP_FIXED, growing upwards from its first
 * malloc.  Linux puts it right after the image's bss, and that is where this
 * used to go too -- until two megabytes of python's heap ran into the signal alt
 * stack that Darwin had happened to place at 0xb00000.  The handler was running
 * on that stack at the time (it was in the middle of translating the brk call),
 * the mapping zeroed it, and its next `ret` jumped to 0: "fault in the RUNTIME,
 * not the guest: SIGSEGV at rip=0x0", with %rsp inside the guest's brand-new
 * heap and a stack of nothing but zeros.
 *
 * So the guest's break is placed at ILX_BRK_BASE instead, far above everything
 * Darwin uses, and the range is reserved here before anything of ours is
 * allocated.  A guest cannot tell the difference -- glibc's malloc learns where
 * the heap is from its first brk(0), exactly as it would on Linux.
 */
void ilx_reserve_heap_area(void)
{
    int rw = 0;
    take_holes(ILX_BRK_BASE, ILX_BRK_BASE + ILX_BRK_RESERVE, "the guest's heap", &rw);
    if (rw) {
        /* Draining exists to stop the host allocator from handing out memory
           in the Guest's heap range. Only do it when a probe allocation
           actually lands there: on iOS the malloc zones live elsewhere and
           draining just walks the allocator up to the jetsam limit. */
        void *probe = malloc(4096);
        uintptr_t pv = (uintptr_t)probe;
        free(probe);
        if (pv >= ILX_BRK_BASE && pv < ILX_BRK_BASE + ILX_BRK_RESERVE)
            drain_heap_inside(ILX_BRK_BASE, ILX_BRK_BASE + ILX_BRK_RESERVE);
    }
}

/*
 * Where this loader itself lives.  Guests must not be mapped on top of it, and
 * keeping the loader low is what makes the low addresses available at all: macOS
 * refuses to map below the main executable, so linking ilinux non-PIE at 0x10000
 * is what lets a Linux non-PIE guest (-p_vaddr 0x400000) land where it expects.
 * See the link flags in the Makefile and probe10/probe11 in src/.
 */
extern char _mh_execute_header;
/* For /proc/self/maps: where the guest image and its interpreter landed. */
static ilx_image *g_last_img;
void ilx_guest_image(uint64_t *base, uint64_t *end, const char **interp, uint64_t *ibase)
{
    if (!g_last_img) { *base = *end = *ibase = 0; *interp = NULL; return; }
    *base = g_last_img->base;
    *end = g_last_img->load_end;
    *interp = g_last_img->is_dyn ? g_last_img->interp : NULL;
    *ibase = g_last_img->interp_base;
}
void ilx_guest_image_note(ilx_image *img) { g_last_img = img; }

void ilx_self_extent(uint64_t *lo, uint64_t *hi)
{
    const struct mach_header_64 *mh = (const struct mach_header_64 *)&_mh_execute_header;
    uint64_t base = (uint64_t)(uintptr_t)mh, end = base;
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            if (strcmp(sg->segname, "__ILX_LOW") != 0 &&
                strcmp(sg->segname, "__PAGEZERO") != 0 &&
                sg->vmsize && sg->vmaddr + sg->vmsize > end)
                end = sg->vmaddr + sg->vmsize;
        }
        lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
    }
    *lo = base; *hi = end;
}

static void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "ilinux: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

#include <stdarg.h>

/* ------------------------------------------------------------------ load */

static void *read_file(const char *path, size_t *size_out)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) die("cannot open %s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0) die("cannot stat %s: %s", path, strerror(errno));
    void *buf = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (buf == MAP_FAILED) {
        /* fall back to plain read */
        buf = malloc((size_t)st.st_size);
        if (!buf) die("out of memory reading %s", path);
        if (read(fd, buf, (size_t)st.st_size) != st.st_size) die("short read on %s", path);
    }
    close(fd);
    *size_out = (size_t)st.st_size;
    return buf;
}

/* Two things in the guest's code have to change for it to run here:
 *
 *   `syscall`  (0f 05)  ->  int3; nop   (cc 90)   the trap handler sees every call
 *   FS prefix  (0x64)   ->  GS prefix    (0x65)   Linux TLS lands in Darwin's %gs
 *
 * Both bytes are common as immediate or displacement bytes, so instruction
 * boundaries come from the decoder (src/dis.c) -- rewriting a 0x64 inside an
 * operand would
 * silently corrupt the program.  (Same reason Darling/Wine disassemble rather
 * than byte-scan.)  Two bytes in, two bytes out for the syscall patch, one byte
 * in, one byte out for the prefix, so no instruction ever moves.
 */
static void rewrite_code(unsigned char *code, size_t len, uint64_t vaddr, ilx_image *img)
{
    (void)vaddr;
#ifdef __aarch64__
    for (size_t at = 0; at + 4 <= len; at += 4) {
        uint32_t w;
        memcpy(&w, code + at, 4);
        if (w == 0xd4000001u) {
            /* svc #0 -> brk #0x11 */
            uint32_t patched = 0xd4200220u;
            memcpy(code + at, &patched, 4);
            img->patches++;
        } else if ((w & 0xffffffe0u) == 0xd53bd040u) {
            /* mrs xRt, tpidr_el0 -> mrs xRt, tpidrro_el0 */
            uint32_t patched = w | 0x20u;
            memcpy(code + at, &patched, 4);
            img->prefixes++;
        } else if ((w & 0xffffffe0u) == 0xd51bd040u) {
            /* msr tpidr_el0, xRt -> brk #(0x40 + Rt) */
            uint32_t rt = w & 0x1fu;
            uint32_t patched = 0xd4200800u | (rt << 5);
            memcpy(code + at, &patched, 4);
            img->prefixes++;
        }
    }
#else
    size_t at = 0;
    while (at < len) {
        unsigned l = 0;
        int sys = 0, fsat = -1;
        if (ilx_decode(code + at, len - at, &l, &sys, &fsat) != 0) {
            at++;                               /* data byte: resynchronise */
            continue;
        }
        if (sys) {
            code[at] = 0xcc; code[at + 1] = 0x90;
            img->patches++;
        } else if (fsat >= 0) {
            /* the FS prefix sits in the instruction's prefix run */
            code[at + fsat] = 0x65;
            img->prefixes++;
        }
        at += l;
    }
#endif
}

/* Load one ELF image.  forced_bias != 0 pins it (used for ld-linux); otherwise
   PIE images get Linux's usual 0x555555554000 and non-PIE images must sit above
   macOS's 4 GB floor. */
/*
 * A guest that re-execs itself (busybox does: /proc/self/exe) must not need the
 * disassembler again, and the file on disk may well be unmodified -- the user
 * handed us ./busybox and we rewrote it in memory only.  So remember what this
 * run has already rewritten; the table survives fork and exec because the loader
 * itself is never unmapped.
 */
#define ILX_MAX_REWRITTEN 16
static char g_rewritten[ILX_MAX_REWRITTEN][2048];
static int  g_rewritten_n;

static int already_rewritten(const char *path)
{
    for (int i = 0; i < g_rewritten_n; i++)
        if (strcmp(g_rewritten[i], path) == 0) return 1;
    return 0;
}
static void remember_rewritten(const char *path)
{
    if (g_rewritten_n < ILX_MAX_REWRITTEN) {
        size_t n = strlen(path);
        if (n >= sizeof g_rewritten[0]) n = sizeof g_rewritten[0] - 1;
        memcpy(g_rewritten[g_rewritten_n], path, n);
        g_rewritten[g_rewritten_n][n] = 0;
        g_rewritten_n++;
    }
}

/*
 * Recognising a file that has already been rewritten.
 *
 * The first attempt put a marker in e_ident[9..11] -- and glibc's ld.so rejects
 * that outright ("nonzero padding in e_ident"), so every marked library became
 * unloadable for the guest.  A sidecar list under the guest root keeps the ELF
 * bytes untouched:
 *
 *     $ILX_ROOT/.ilx-patched     one path per line, as the loader sees them
 *
 * The list is an optimisation now, not a requirement: the disassembler is our own
 * code (src/dis.c) and no longer something the guest can map over, so an image can
 * be rewritten whenever it is loaded.  It is still the difference between a
 * library working and a library executing raw Linux syscalls as Darwin ones.
 *
 * (It used to be a 256-entry array of 2048-byte paths -- half a megabyte of .bss
 * -- and that mattered: ilinux's image grows upward from 0x10000, dyld parked the
 * 6 MB libcapstone right after it, and the guest is mapped at 0x400000, so 512 KB
 * of .bss pushed the disassembler into the guest's range and it was overwritten
 * before it was needed.  libcapstone is not linked at all now; the list is
 * streamed anyway.)
 */

static int patched_list_path(char *out, size_t n)
{
    const char *root = ilx_fs_root();
    if (root && root[0]) return snprintf(out, n, "%s/.ilx-patched", root);
    return snprintf(out, n, ".ilx-patched");
}

static int in_patched_list(const char *path)
{
    char list[2048];
    patched_list_path(list, sizeof list);
    FILE *f = fopen(list, "r");
    if (!f) return 0;
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
        if (n && strcmp(line, path) == 0) { found = 1; break; }
    }
    fclose(f);
    return found;
}

static void add_to_patched_list(const char *path)
{
    if (in_patched_list(path)) return;
    char list[2048];
    patched_list_path(list, sizeof list);
    FILE *f = fopen(list, "a");
    if (!f) return;
    fprintf(f, "%s\n", path);
    fclose(f);
}

static int load_one(const char *path, uint64_t forced_bias, ilx_image *img)
{
    size_t size = 0;
    unsigned char *file = read_file(path, &size);
    if (size < sizeof(Elf64_Ehdr)) die("%s: too small to be an ELF", path);

    Elf64_Ehdr *eh = (Elf64_Ehdr *)file;
    if (memcmp(eh->e_ident, "\177ELF", 4) != 0) die("%s: not an ELF file", path);
    if (eh->e_ident[EI_CLASS] != ELFCLASS64) die("%s: not a 64-bit ELF", path);
    if (eh->e_ident[EI_DATA] != ELFDATA2LSB) die("%s: not little-endian", path);
    if (eh->e_machine != ILX_ELF_MACHINE) die("%s: unsupported ELF architecture (e_machine=%u, want %u)", path, eh->e_machine, ILX_ELF_MACHINE);
    if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN)
        die("%s: unsupported ELF type %u", path, eh->e_type);

    Elf64_Phdr *ph = (Elf64_Phdr *)(file + eh->e_phoff);
    img->is_dyn = (eh->e_type == ET_DYN);

    /* Decide the load bias. */
    uint64_t lo = ~0ULL, hi = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    if (hi == 0) die("%s: no PT_LOAD segments", path);

    uint64_t bias;
    uint64_t host_bias = 0;
    if (forced_bias) {
        bias = forced_bias;
    } else if (img->is_dyn) {
        bias = ILX_PIE_BASE;
    } else {
        /* A classic ET_EXEC linked at 0x400000: keep guest VA == p_vaddr.
           On arm64 Darwin/iOS (4 GB __PAGEZERO), activate the low-4GB-window
           DBT and back the image in the shadow window at host_bias + p_vaddr! */
        bias = 0;
#ifdef __aarch64__
        if (lo < 0x100000000ULL) {
            const char *dbt_env = getenv("ILX_NONPIE_DBT");
            if (dbt_env && dbt_env[0] == '0') {
                die("%s: non-PIE ET_EXEC linked at 0x%llx (%llu bytes) cannot be mapped natively "
                    "on arm64 Darwin/iOS (4 GB __PAGEZERO). Enable Non-PIE DBT Compatibility in "
                    "Settings (or unset ILX_NONPIE_DBT=0) to run it.",
                    path, (unsigned long long)lo, (unsigned long long)(hi - lo));
            }
            host_bias = ilx_dbt_enable();
        }
#else
        uint64_t slo, shi;
        ilx_self_extent(&slo, &shi);
        if (lo < shi && lo + hi > slo)
            die("%s: guest image 0x%llx..0x%llx would overlap ilinux itself "
                "(0x%llx..0x%llx)", path, (unsigned long long)lo,
                (unsigned long long)(lo + hi), (unsigned long long)slo,
                (unsigned long long)shi);
#endif
    }

    /*
     * Everything from here to the mapping below happens *before* the guest's own
     * span is taken, and the order is not cosmetic:
     *
     *  - Our copy of the file must not live where the guest is about to be
     *    mapped.  A non-PIE guest is mapped MAP_FIXED at 0x400000, and Darwin
     *    hands out large buffers in that same neighbourhood -- so the mapping was
     *    zeroing the very buffer the segments are copied from, and the guest ran
     *    with zeros where its code should be.  That is python3.13: e_phnum read
     *    back as 0, entry 0x0, and a jump into the guest at address 0, which
     *    looks like a crash inside python, not like the loader eating its own
     *    input.  busybox survived by luck -- its 2 MB span never reached us.
     *
     *  - libcapstone sits at 0xbc000, inside the span a non-PIE guest claims.
     *    So *every* rewrite that needs the disassembler has to happen now, while
     *    it is still alive: the main image, and the interpreter -- which is why
     *    the interpreter is loaded here instead of after load_one() returns.
     */
    {
        uint64_t g_lo = host_bias + bias + lo, g_hi = host_bias + bias + hi;
        uint64_t b_lo = (uint64_t)(uintptr_t)file, b_hi = b_lo + size;
        if (b_lo < g_hi && b_hi > g_lo) {
            size_t n = size;
            void *fresh = NULL;
            for (int i = 0; i < 8; i++) {
                void *cand = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                if (cand == MAP_FAILED) break;
                if ((uint64_t)(uintptr_t)cand + n <= g_lo || (uint64_t)(uintptr_t)cand >= g_hi) {
                    fresh = cand;
                    break;
                }
                munmap(cand, n);
            }
            if (!fresh) die("%s: cannot get the image out of the way of my own buffer", path);
            memcpy(fresh, file, n);
            munmap(file, n);
            file = fresh;
            eh = (Elf64_Ehdr *)file;
            ph = (Elf64_Phdr *)(file + eh->e_phoff);
            if (ilx_verbose)
                printf("  moved the file buffer to 0x%llx (the guest wants 0x%llx..0x%llx)\n",
                       (unsigned long long)(uintptr_t)fresh,
                       (unsigned long long)g_lo, (unsigned long long)g_hi);
        }
    }

    /* PT_INTERP is read here rather than in the copy loop below, because the
       interpreter has to be loaded before the guest is mapped. */
    for (int i = 0; i < eh->e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];
        if (p->p_type != PT_INTERP) continue;
        size_t n = p->p_filesz < sizeof img->interp - 1 ? (size_t)p->p_filesz : sizeof img->interp - 1;
        memcpy(img->interp, file + p->p_offset, n);
        img->interp[n] = 0;
    }

    /* ld-linux is just another ET_DYN image, placed far away at ILX_INTERP_BASE,
       so it cannot collide with the guest's span either. */
    if (img->interp[0] && forced_bias == 0) ilx_elf_load_interp(img);

    /* Reserve the whole span in one mapping so segments sharing a page do not
       clobber each other, then copy each segment's bytes in. */
    /* Rewrite the executable bytes in the *file buffer*, before the guest's
       address range is taken.  The order matters: a non-PIE guest claims
       0x400000, and dyld parks dylibs right above this loader (it put
       libcapstone at 0x18000), so mapping the guest first would clobber
       capstone's own code and the next call into it would crash.  Rewriting
       first means nothing needs capstone once the guest is mapped. */
    if (already_rewritten(path) || in_patched_list(path)) {
        if (ilx_verbose) printf("  %s is already rewritten\n", path);
    } else {
        for (int i = 0; i < eh->e_phnum; i++) {
            Elf64_Phdr *p = &ph[i];
            if (p->p_type != PT_LOAD || !(p->p_flags & PF_X) || !p->p_filesz) continue;
            if (ilx_verbose)
                printf("  rewriting file+0x%llx (vaddr 0x%llx, %llu bytes)\n",
                       (unsigned long long)p->p_offset,
                       (unsigned long long)(bias + p->p_vaddr),
                       (unsigned long long)p->p_filesz);
            rewrite_code(file + p->p_offset, (size_t)p->p_filesz, bias + p->p_vaddr, img);
        }
        remember_rewritten(path);
    }

    uint64_t span_start = ALIGN_DOWN(host_bias + bias + lo);
    uint64_t span_end   = ALIGN_UP(host_bias + bias + hi);
    /* MAP_FIXED destroys whatever is already there, and on this Mac that is not
       necessarily nothing: Darwin hands out its heap right above where a non-PIE
       guest is linked.  Say what is being thrown away before throwing it away. */
    if (ilx_verbose) {
        mach_vm_address_t a = span_start;
        while (a < span_end) {
            mach_vm_size_t sz = 0;
            vm_region_basic_info_data_64_t info;
            mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t obj = MACH_PORT_NULL;
            if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                               (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
                break;
            if (info.protection != VM_PROT_NONE)
                printf("  in the guest's span: 0x%llx..0x%llx prot=%d/%d shared=%d\n",
                       (unsigned long long)a, (unsigned long long)(a + sz),
                       (int)info.protection, (int)info.max_protection, (int)info.shared);
            a += sz;
        }
    }
    void *want = (void *)(uintptr_t)span_start;
#ifdef __aarch64__
    /* Apple Silicon enforces W^X: map RW first, copy segments, then mprotect
       PF_X segments to RX and flush the instruction cache. */
    void *got = mmap(want, span_end - span_start, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#else
    void *got = mmap(want, span_end - span_start, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#endif
    if (got == MAP_FAILED) {
#ifdef __aarch64__
        if (!img->is_dyn && span_start < 0x100000000ULL)
            die("%s: non-PIE ET_EXEC linked at 0x%llx (%zu bytes) cannot be mapped on arm64 Darwin/iOS "
                "(XNU enforces a 4 GB __PAGEZERO at 0x0..0x100000000). Use a PIE (ET_DYN) build or Node.js/npm package instead.",
                path, (unsigned long long)span_start, (size_t)(span_end - span_start));
#endif
        die("cannot map guest image at 0x%llx (%zu bytes): %s",
            (unsigned long long)span_start, (size_t)(span_end - span_start), strerror(errno));
    }
    if (ilx_verbose)
        printf("  image mapped at 0x%llx..0x%llx\n",
               (unsigned long long)span_start, (unsigned long long)span_end);

    /* AT_PHDR: the kernel finds the program headers through the PT_LOAD that
       contains them, not by assuming file offset 0 maps 1:1 (qemu's elfload.c
       documents this; the two agree for ordinary binaries). */
    img->phdr = bias + eh->e_phoff;

    for (int i = 0; i < eh->e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];
        if (p->p_type == PT_LOAD &&
            p->p_offset <= eh->e_phoff && eh->e_phoff < p->p_offset + p->p_filesz)
            img->phdr = bias + p->p_vaddr + (eh->e_phoff - p->p_offset);
        if (p->p_type != PT_LOAD) continue;   /* PT_INTERP was read above */
        if (p->p_filesz) memcpy((void *)(uintptr_t)(host_bias + bias + p->p_vaddr), file + p->p_offset, (size_t)p->p_filesz);
        if (p->p_memsz > p->p_filesz)
            memset((void *)(uintptr_t)(host_bias + bias + p->p_vaddr + p->p_filesz), 0,
                   (size_t)(p->p_memsz - p->p_filesz));
        if (ilx_verbose)
            printf("  LOAD 0x%09llx .. 0x%09llx  %c%c%c  (filesz %llu)\n",
                   (unsigned long long)(bias + p->p_vaddr),
                   (unsigned long long)(bias + p->p_vaddr + p->p_memsz),
                   p->p_flags & PF_R ? 'r' : '-', p->p_flags & PF_W ? 'w' : '-',
                   p->p_flags & PF_X ? 'x' : '-', (unsigned long long)p->p_filesz);
    }

#ifdef __aarch64__
    /* Apply per-segment W^X permissions and flush icache for executable segments
       (skipped for DBT shadow-backed non-PIE images: DBT reads code as data). */
    if (!host_bias) {
        for (int i = 0; i < eh->e_phnum; i++) {
            Elf64_Phdr *p = &ph[i];
            if (p->p_type != PT_LOAD || !p->p_memsz) continue;
            if (!(p->p_flags & PF_X)) continue;
            uint64_t s0 = ALIGN_DOWN(bias + p->p_vaddr);
            uint64_t s1 = ALIGN_UP(bias + p->p_vaddr + p->p_memsz);
            if (mprotect((void *)(uintptr_t)s0, (size_t)(s1 - s0), PROT_READ | PROT_EXEC) != 0)
                die("cannot mprotect RX 0x%llx..0x%llx: %s",
                    (unsigned long long)s0, (unsigned long long)s1, strerror(errno));
            __builtin___clear_cache((char *)(uintptr_t)s0, (char *)(uintptr_t)s1);
        }
    }
#endif

    /* Tell /proc/self/maps what the guest will see.  The syscall layer reports
       everything the guest maps later; these are the parts that exist before it
       runs. */
    {   char gname[512];
        ilx_fs_guest_path(path, gname, sizeof gname);
        for (int i = 0; i < eh->e_phnum; i++) {
            Elf64_Phdr *p = &ph[i];
            if (p->p_type != PT_LOAD || !p->p_memsz) continue;
            int prot = (p->p_flags & PF_R ? 1 : 0) | (p->p_flags & PF_W ? 2 : 0)
                     | (p->p_flags & PF_X ? 4 : 0);
            ilx_maps_add(bias + p->p_vaddr, bias + p->p_vaddr + p->p_memsz,
                         prot, p->p_offset, gname);
        }
    }

    img->base     = bias;
    img->entry    = bias + eh->e_entry;
    img->phnum    = eh->e_phnum;
    img->load_end = ALIGN_UP(bias + hi);      /* brk starts here, as on Linux */

    if (ilx_verbose) {
        printf("  entry 0x%llx  phdr 0x%llx (%llu)  %s\n",
               (unsigned long long)img->entry, (unsigned long long)img->phdr,
               (unsigned long long)img->phnum, img->is_dyn ? "PIE" : "non-PIE");
        printf("  rewrote %d syscall(s), %d %%fs prefix(es), %d guard fixup(s)\n",
               img->patches, img->prefixes, img->guard_fixups);
        if (img->interp[0]) printf("  interpreter: %s\n", img->interp);
    }
    return 0;
}

/* Rewrite the guest's path through the root first, so `ilinux /bin/echo` finds
   $ILX_ROOT/bin/echo, then map the interpreter it asks for (if any). */
/*
 * Loading a *host* path directly.  The exec path uses this: it re-executes
 * ilinux with the already-translated absolute path of the guest program, which
 * must not be translated a second time (doing so prefixed the root again and
 * looked for "root/Users/tom/.../busybox").  The path travels in ILX_EXECHOST.
 */
int ilx_elf_load_host(const char *host, ilx_image *img)
{
    memset(img, 0, sizeof *img);
    { char abs[4096];
      if (realpath(host, abs)) ilx_fs_set_exec(abs);
      else ilx_fs_set_exec(host); }
    load_one(host, 0, img);
    return 0;
}

int ilx_elf_load(const char *guest_path, ilx_image *img, int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    memset(img, 0, sizeof *img);

    char host[2048];
    int e = ilx_fs_path(guest_path, host, sizeof host);
    if (e) die("cannot translate path %s", guest_path);
    /* /proc/self/exe must be absolute and stable: busybox re-executes itself
       through it, and the string is also what the next instance is handed.  A
       relative "./busybox" would be resolved against whatever directory the
       process happens to be in by then. */
    { char abs[4096];
      if (realpath(host, abs)) ilx_fs_set_exec(abs);
      else ilx_fs_set_exec(host); }
    load_one(host, 0, img);
    return 0;
}

/* ld-linux itself is just another ET_DYN image; the guest's own dynamic linker
   then does all the real work (it opens libc.so.6 through the same translated
   paths), so we only have to place it and set AT_BASE. */
int ilx_elf_load_interp(ilx_image *img)
{
    if (!img->interp[0]) return 0;
    char host[2048];
    int e = ilx_fs_path(img->interp, host, sizeof host);
    if (e) die("cannot translate interpreter path %s", img->interp);

    ilx_image interp;
    memset(&interp, 0, sizeof interp);
    uint64_t interp_base = ILX_INTERP_BASE;
#if defined(__aarch64__) && defined(ILX_IOS)
    /* In DBT mode on iOS, shadow window sits at 0xe00000000..0xf00000000 and
       ld-linux + brk + stack live compactly in 0xde0000000..0xe00000000,
       leaving 0x2c0000000..0xde0000000 (44.5 GiB) contiguous for jumbo heaps. */
    if (ilx_dbt_active()) interp_base = 0xde0000000ULL;
#endif
    if (load_one(host, interp_base, &interp) != 0) return -1;

    img->interp_base = interp.base;
    img->interp_entry = interp.entry;
    if (ilx_verbose)
        printf("  interpreter %s -> 0x%llx (entry 0x%llx), %d syscalls, %d prefixes\n",
               img->interp, (unsigned long long)interp.base,
               (unsigned long long)interp.entry, interp.patches, interp.prefixes);
    return 0;
}

/* ------------------------------------------------------------------ patch */
/*
 * Shared libraries are mapped by the guest's own ld.so, so the loader never sees
 * them -- and an unpatched `syscall` in libc.so.6 executes as a *Darwin* syscall
 * with a Linux number, which is exactly the kind of silent corruption that is
 * impossible to debug.  So the same two rewrites are applied to the files in the
 * guest root, once, ahead of time:
 *
 *      ilinux --patch root/lib/x86_64-linux-gnu/*.so*
 *
 * (The in-memory rewrite stays for the main image and ld-linux, which the user
 * may hand us unpatched.)
 */
/*
 * What was changed, recorded in the file itself.
 *
 * The rewrite is destructive: `syscall` becomes `int3;nop` and the FS prefix
 * becomes the GS prefix, so a patched binary dies on real Linux with SIGTRAP at
 * its first syscall (measured: rc=133).  That is fine while the root is only
 * ever read by ilinux, but it means the userland we ship is no longer a Linux
 * userland -- and `--unpatch` has to be able to give it back.
 *
 * So the original bytes go into a trailer at the end of the file: magic, a
 * count, then (offset, byte) records.  An ELF is read through its program
 * headers, so trailing bytes are ignored by every loader on every system, and
 * unlike a list kept somewhere else (.ilx-patched, which has lied twice) this
 * cannot drift away from the file it describes: copy the file, copy its undo.
 */
#define ILX_UNDO_MAGIC "ILXUNDO1"
#define ILX_UNDO_TAIL  "ILXUNDO9"

typedef struct { uint64_t off; unsigned char orig; } undo_rec;

/* Offset the trailer starts at, or -1 when there is none. */
static long long undo_trailer_at(const unsigned char *f, size_t n)
{
    if (n < 32) return -1;
    if (memcmp(f + n - 8, ILX_UNDO_TAIL, 8) != 0) return -1;
    uint64_t off = 0;
    memcpy(&off, f + n - 16, 8);
    if (off + 32 > n) return -1;
    if (memcmp(f + off, ILX_UNDO_MAGIC, 8) != 0) return -1;
    return (long long)off;
}

/* How many bytes of a file are the real ELF (i.e. without a trailer). */
static size_t undo_strip(const unsigned char *f, size_t n)
{
    long long t = undo_trailer_at(f, n);
    return t < 0 ? n : (size_t)t;
}

/* Records already in the file, so a second patch adds to them instead of
   throwing away the original bytes of the first one. */
static undo_rec *undo_load(const unsigned char *f, size_t n, int *count)
{
    *count = 0;
    long long t = undo_trailer_at(f, n);
    if (t < 0) return NULL;
    uint32_t c = 0;
    memcpy(&c, f + t + 8, 4);
    if (c == 0 || t + 16 + (size_t)c * 16 + 16 > n) return NULL;
    undo_rec *r = malloc((size_t)c * sizeof *r + 64);
    if (!r) die("out of memory");
    for (uint32_t i = 0; i < c; i++) {
        memcpy(&r[i].off, f + t + 16 + (size_t)i * 16, 8);
        r[i].orig = f[t + 16 + (size_t)i * 16 + 8];
    }
    *count = (int)c;
    return r;
}

static void undo_append(undo_rec **recs, int *n, int *cap, uint64_t off, unsigned char orig)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 256;
        undo_rec *r = realloc(*recs, (size_t)*cap * sizeof *r);
        if (!r) die("out of memory");
        *recs = r;
    }
    (*recs)[*n].off = off;
    (*recs)[(*n)++].orig = orig;
}

static void undo_write(int fd, const undo_rec *recs, int n, uint64_t keep)
{
    /* 16 header + n records + (where the ELF ends, tail magic) */
    unsigned char *t = malloc(16 + (size_t)n * 16 + 16);
    if (!t) die("out of memory");
    memcpy(t, ILX_UNDO_MAGIC, 8);
    uint32_t c = (uint32_t)n;
    memcpy(t + 8, &c, 4);
    uint32_t ver = 1;
    memcpy(t + 12, &ver, 4);
    for (int i = 0; i < n; i++) {
        memcpy(t + 16 + (size_t)i * 16, &recs[i].off, 8);
        t[16 + (size_t)i * 16 + 8] = recs[i].orig;
        memset(t + 16 + (size_t)i * 16 + 9, 0, 7);
    }
    memcpy(t + 16 + (size_t)n * 16, &keep, 8);          /* where the ELF ends */
    memcpy(t + 16 + (size_t)n * 16 + 8, ILX_UNDO_TAIL, 8);
    size_t len = 16 + (size_t)n * 16 + 16;
    if (pwrite(fd, t, len, (off_t)keep) != (ssize_t)len) die("short write on the undo trailer");
    free(t);
}

/* Put every recorded byte back and drop the trailer: the file becomes exactly
   what it was before --patch, which is what makes it runnable on Linux again. */
int ilx_unpatch_file(const char *path)
{
    size_t size = 0;
    unsigned char *f = read_file(path, &size);
    long long t = undo_trailer_at(f, size);
    if (t < 0) { munmap(f, size); return -1; }
    uint32_t c = 0;
    memcpy(&c, f + t + 8, 4);
    uint64_t keep = 0;
    memcpy(&keep, f + t + 16 + (size_t)c * 16, 8);
    int restored = 0;
    for (uint32_t i = 0; i < c; i++) {
        uint64_t off = 0;
        memcpy(&off, f + t + 16 + (size_t)i * 16, 8);
        unsigned char orig = f[t + 16 + (size_t)i * 16 + 8];
        if (off < keep && f[off] != orig) { f[off] = orig; restored++; }
    }
    int fd = open(path, O_RDWR);
    if (fd < 0) die("cannot open %s for writing", path);
    if (pwrite(fd, f, (size_t)keep, 0) != (ssize_t)keep) die("short write on %s", path);
    if (ftruncate(fd, (off_t)keep) != 0) die("cannot truncate %s", path);
    close(fd);
    munmap(f, size);
    return restored;
}

/*
 * Rewrite a shared library at the moment the guest's own ld.so maps it.
 *
 * Everything else is already dynamic -- the main image and the interpreter are
 * rewritten in the file buffer before they are mapped -- but the libraries are
 * mapped by the *guest's* dynamic linker, which calls our mmap translation.  That
 * call is the last moment before any of their code can run, and it is where the
 * rewrite belongs: then the root can be a pristine Linux userland, nothing has to
 * be written to disk, and the `.ilx-patched` list stops being something a
 * forgotten re-patch can invalidate.
 *
 * Only the bytes this mapping actually covers are written: ld.so maps whole
 * segments, but a mapping that covers part of one still has to be decoded from
 * the segment's start, or the instruction boundaries would be guesswork.  So the
 * whole segment is read from the file, rewritten in the buffer, and the
 * intersection is copied into the mapping -- mprotecting first, because a
 * library's text is mapped read-only and execute-only.
 */
/* Rewrite the Linux-only instructions (svc, mrs/msr tpidr_el0) inside a Guest
 * range that has just been made executable -- typically mprotect(PROT_EXEC)
 * after the Guest wrote its own code. Idempotent: already-rewritten sentinels
 * do not match the patterns again. */
void ilx_patch_memory(uint64_t addr, uint64_t len)
{
    if (!len) return;
    ilx_image tmp;
    memset(&tmp, 0, sizeof tmp);
    rewrite_code((unsigned char *)(uintptr_t)addr, (size_t)len, 0, &tmp);
#ifdef __aarch64__
    __builtin___clear_cache((char *)(uintptr_t)addr, (char *)(uintptr_t)(addr + len));
#endif
}

long ilx_patch_mapped(int fd, uint64_t file_off, uint64_t vaddr, uint64_t len, int prot)
{
    if (fd < 0 || !len) return 0;

    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh) return 0;
    if (memcmp(eh.e_ident, "\177ELF", 4) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_machine != ILX_ELF_MACHINE ||
        (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 || eh.e_phnum > 128)
        return 0;

    Elf64_Phdr ph[128];
    if (pread(fd, ph, (size_t)eh.e_phnum * sizeof ph[0], (off_t)eh.e_phoff) !=
        (ssize_t)((size_t)eh.e_phnum * sizeof ph[0]))
        return 0;

    long done = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];
        if (p->p_type != PT_LOAD || !(p->p_flags & PF_X) || !p->p_filesz) continue;
        if (p->p_filesz > (512u << 20)) continue;         /* sanity cap */
        uint64_t lo = p->p_offset > file_off ? p->p_offset : file_off;
        uint64_t hi = p->p_offset + p->p_filesz < file_off + len
                    ? p->p_offset + p->p_filesz : file_off + len;
        if (lo >= hi) continue;

#ifdef __aarch64__
        /* ARM64 instructions are fixed 4-byte words and sys_mmap already mapped
           the private exec segment RW: rewrite directly in place (zero malloc,
           handles 100+ MB libraries like libLLVM-19.so / libgallium / libtorch). */
        unsigned char *dst = (unsigned char *)(uintptr_t)(vaddr + (lo - file_off));
        size_t n = (size_t)(hi - lo);
        ilx_image tmp;
        memset(&tmp, 0, sizeof tmp);
        rewrite_code(dst, n, vaddr + (lo - file_off), &tmp);
        if (tmp.patches || tmp.prefixes) {
            uintptr_t a = (uintptr_t)dst & ~(uintptr_t)ILX_PAGE_MASK;
            uintptr_t b = ((uintptr_t)dst + n + (uintptr_t)ILX_PAGE_MASK) & ~(uintptr_t)ILX_PAGE_MASK;
            __builtin___clear_cache((char *)a, (char *)b);
            done += tmp.patches + tmp.prefixes;
        }
#else
        unsigned char *seg = malloc((size_t)p->p_filesz);
        unsigned char *was = malloc((size_t)p->p_filesz);
        if (!seg || !was) { free(seg); free(was); continue; }
        if (pread(fd, seg, (size_t)p->p_filesz, (off_t)p->p_offset) != (ssize_t)p->p_filesz) {
            free(seg); free(was); continue;
        }
        memcpy(was, seg, (size_t)p->p_filesz);

        ilx_image tmp;
        memset(&tmp, 0, sizeof tmp);
        rewrite_code(seg, (size_t)p->p_filesz, 0, &tmp);

        size_t at = (size_t)(lo - p->p_offset), n = (size_t)(hi - lo);
        int changed = 0;
        for (size_t k = 0; k < n; k++) if (seg[at + k] != was[at + k]) { changed = 1; break; }
        if (changed) {
            unsigned char *dst = (unsigned char *)(uintptr_t)(vaddr + (lo - file_off));
            uintptr_t a = (uintptr_t)dst & ~(uintptr_t)ILX_PAGE_MASK;
            uintptr_t b = ((uintptr_t)dst + n + (uintptr_t)ILX_PAGE_MASK) & ~(uintptr_t)ILX_PAGE_MASK;
            ilx_raw3(ILX_CLASS_UNIX | 74 /* mprotect */, (long)a, (long)(b - a), 3 /* RW */);
            memcpy(dst, seg + at, n);
            ilx_raw3(ILX_CLASS_UNIX | 74, (long)a, (long)(b - a), (long)prot);
            done += tmp.patches + tmp.prefixes;
        }
        free(seg);
        free(was);
#endif
    }
    return done;
}

int ilx_patch_file(const char *path)
{
    size_t size = 0;
    unsigned char *file = read_file(path, &size);
    /* Anything already recorded stays: a second --patch must not overwrite the
       original bytes of the first one, or --unpatch would hand back a file that
       is still half rewritten. */
    int nrec = 0;
    undo_rec *recs = undo_load(file, size, &nrec);
    int cap = nrec;
    size_t elfsize = undo_strip(file, size);
    if (elfsize < sizeof(Elf64_Ehdr) || memcmp(file, "\177ELF", 4) != 0) {
        free(recs); munmap(file, size); return -1;
    }
    Elf64_Ehdr *eh = (Elf64_Ehdr *)file;
    if (eh->e_machine != ILX_ELF_MACHINE) { free(recs); munmap(file, size); return -1; }

    Elf64_Phdr *ph = (Elf64_Phdr *)(file + eh->e_phoff);
    ilx_image tmp;
    memset(&tmp, 0, sizeof tmp);

    int fd = open(path, O_RDWR);
    if (fd < 0) die("cannot open %s for writing", path);
    /* Always rewrite, never trust the list here: a file that was re-shipped
       (an unpatched copy dropped over a patched one) still sits on the list, and
       skipping it is how an unpatched library ends up running -- its %fs:0x28
       canary read then faults at address 0x28.  Rewriting is idempotent. */

    for (int i = 0; i < eh->e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];
        if (p->p_type != PT_LOAD || !(p->p_flags & PF_X) || !p->p_filesz) continue;
        unsigned char *seg = (unsigned char *)malloc((size_t)p->p_filesz);
        if (!seg) die("out of memory");
        memcpy(seg, file + p->p_offset, (size_t)p->p_filesz);
        rewrite_code(seg, (size_t)p->p_filesz, p->p_vaddr, &tmp);
        /* Record what changed, against the *file* copy, which is still the
           original -- the mapping is written through by pwrite below. */
        for (size_t k = 0; k < (size_t)p->p_filesz; k++)
            if (seg[k] != file[p->p_offset + k])
                undo_append(&recs, &nrec, &cap, p->p_offset + k, file[p->p_offset + k]);
        if (pwrite(fd, seg, (size_t)p->p_filesz, (off_t)p->p_offset) != (ssize_t)p->p_filesz)
            die("short write on %s", path);
        free(seg);
    }
    if (ftruncate(fd, (off_t)elfsize) != 0) die("cannot truncate %s", path);
    if (nrec) undo_write(fd, recs, nrec, elfsize);
    free(recs);
    close(fd);
    add_to_patched_list(path);          /* the loader needs no disassembler next time */
    if (tmp.patches || tmp.prefixes || tmp.guard_fixups)
        printf("%-46s %4d syscalls %5d %%fs prefixes %4d guard\n",
               path, tmp.patches, tmp.prefixes, tmp.guard_fixups);
    else
        printf("%-46s (nothing to do)\n", path);
    return 0;
}

/* ----------------------------------------------------------------- stack */

/* Auxiliary vector types (Linux) */
#define AT_NULL   0
#define AT_IGNORE 1
#define AT_EXECFD 2
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_BASE   7
#define AT_FLAGS  8
#define AT_ENTRY  9
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_HWCAP2 26
#define AT_HWCAP  16
#define AT_PLATFORM 15
#define AT_EXECFN 31
#define AT_SYSINFO_EHDR 33

/* The auxv the guest was started with, kept as (key,value) pairs. */
static uint64_t g_auxv[64];
static int g_auxv_n;

void ilx_guest_auxv(uint64_t **p, int *n)
{
    *p = g_auxv;
    *n = g_auxv_n;
}

void ilx_build_stack(ilx_image *img, int argc, char **argv, char **envp,
                     uint64_t *sp_out)
{
    /*
     * Linux randomizes the initial stack pointer per exec (ASLR); ours was
     * pinned at ILX_STACK_TOP forever.  The address matters to programs that
     * key hash tables on pointers -- gcc's alias pass is the one that showed
     * it -- and the argv/environ strings gcc reads live on this stack.  Shift
     * the whole mapping down by up to 64 MB, page-aligned.
     */
#ifdef __aarch64__
    uint64_t top = ILX_STACK_TOP - ((uint64_t)(arc4random() & 0xfffULL) << 14);
#ifdef ILX_IOS
    if (ilx_dbt_active())
        top = 0xe00000000ULL - ((uint64_t)(arc4random() & 0x3ffULL) << 14);
#endif
#else
    uint64_t top = ILX_STACK_TOP - ((uint64_t)(arc4random() & 0x3fffull) << 12);
#endif
    void *m = mmap((void *)(uintptr_t)(top - ILX_STACK_SIZE), ILX_STACK_SIZE,
                   PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (ilx_verbose) printf("[stack] mmap=%p\n", m);
    if (m == MAP_FAILED) die("cannot map guest stack: %s", strerror(errno));
    if (ilx_verbose) printf("[stack] mapped; filling\n");

    ilx_maps_add(top - ILX_STACK_SIZE, top, 3 /*rw*/, 0, "[stack]");
    /*
     * Leave a gap between the topmost string and the end of the mapping,
     * exactly as Linux does: bprm_mm_init() starts bprm->p at
     * `PAGE_SIZE * MAX_ARG_PAGES - sizeof(void *)` and setup_arg_pages()
     * preserves that distance below the final stack top (a real Linux process
     * shows the highest string ending ~28 bytes below vm_end).  The gap is
     * load-bearing.  glibc's getenv() and the environment scan make open-codes
     * read `entry[strlen(name)]` without first checking that the entry is that
     * long; with the strings flush against the top, such a read lands in the
     * unmapped page above the stack.  That is how `make defconfig` died:
     * `cmpb $'=', (%rbp,%r13)` against the topmost "TMPDIR=/tmp" (12 bytes)
     * while looking up the 13-byte MAKE_RESTARTS faulted at 0x7ffe00000001.
     */
    unsigned char *sp = (unsigned char *)(uintptr_t)(top - 32);

    /* Strings first, pushed downwards from the top of the stack. */
    int envc = 0; while (envp && envp[envc]) envc++;
    if (argc < 0) argc = 0;

    /*
     * One pointer per string, whatever the count.
     *
     * The old fixed arrays held 256 and quietly dropped the rest of a longer
     * argument list.  Linux does not truncate -- it runs out of stack and
     * execve fails with E2BIG -- and losing arguments silently broke real
     * builds: busybox's split-include runs `find * -maxdepth 0 -printf ...`
     * where `*` expands to 502 names, and the missing options made find fall
     * back to its default recursive -print, which put a directory in the list
     * of files it then tried to truncate ("split-include: add: Is a
     * directory").
     */
    uint64_t *argv_ptr = argc ? calloc((size_t)argc, sizeof *argv_ptr) : NULL;
    uint64_t *envp_ptr = envc ? calloc((size_t)envc, sizeof *envp_ptr) : NULL;
    if ((argc && !argv_ptr) || (envc && !envp_ptr))
        die("cannot build the guest stack: out of memory");

    for (int i = envc - 1; i >= 0; i--) {
        size_t n = strlen(envp[i]) + 1;
        sp -= n; memcpy(sp, envp[i], n); envp_ptr[i] = (uint64_t)(uintptr_t)sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        size_t n = strlen(argv[i]) + 1;
        sp -= n; memcpy(sp, argv[i], n); argv_ptr[i] = (uint64_t)(uintptr_t)sp;
    }
#ifdef __aarch64__
    const char *platform = "aarch64";
#else
    const char *platform = "x86_64";
#endif
    sp -= strlen(platform) + 1; memcpy(sp, platform, strlen(platform) + 1);
    uint64_t platform_ptr = (uint64_t)(uintptr_t)sp;

    sp = (unsigned char *)((uintptr_t)sp & ~15ULL);   /* align, then AT_RANDOM */
    sp -= 16;
    for (int i = 0; i < 16; i++) sp[i] = (unsigned char)(arc4random() & 0xff);
    uint64_t random_ptr = (uint64_t)(uintptr_t)sp;

    /* auxv: two words per entry, AT_NULL terminated */
    uint64_t execfn = argv_ptr ? argv_ptr[0] : 0;    /* argc may be 0 */
    uint64_t hwcap = 0, hwcap2 = 0;
#ifdef __aarch64__
    ilx_arm64_hwcaps(&hwcap, &hwcap2);
#endif
    struct { uint64_t k, v; } aux[] = {
        { AT_PHDR,          img->phdr },
        { AT_PHENT,         sizeof(Elf64_Phdr) },
        { AT_PHNUM,         img->phnum },
        { AT_PAGESZ,        PAGE },
        { AT_BASE,          img->interp_base }, /* ld-linux, when dynamic */
        { AT_FLAGS,         0 },
        { AT_ENTRY,         img->entry },
        { AT_UID,           getuid() },
        { AT_EUID,          geteuid() },
        { AT_GID,           getgid() },
        { AT_EGID,          getegid() },
        { AT_CLKTCK,        100 },
        { AT_HWCAP,         hwcap },
        { AT_HWCAP2,        hwcap2 },
        { AT_SECURE,        0 },
        { AT_RANDOM,        random_ptr },
        { AT_PLATFORM,      platform_ptr },
        { AT_EXECFN,        execfn },
        { AT_SYSINFO_EHDR,  ilx_vdso_init() },
        { AT_NULL,          0 },
    };
    size_t naux = sizeof aux / sizeof aux[0];

    /* Keep a copy: /proc/<pid>/auxv serves exactly this blob.  gdb reads it to
       compute the displacement of a PIE (AT_ENTRY minus e_entry) -- without it
       breakpoints are set at unrelocated addresses and never hit. */
    g_auxv_n = 0;
    for (size_t i = 0; i < naux && g_auxv_n + 2 <= (int)(sizeof g_auxv / 8); i++) {
        g_auxv[g_auxv_n++] = aux[i].k;
        g_auxv[g_auxv_n++] = aux[i].v;
    }

    /* Lay argc/argv/envp/auxv out in one go and align the whole thing once, so
       the guest starts with a 16-byte aligned %rsp (the ABI requires it). */
    size_t words = (naux * 2) + (size_t)(envc + 1) + (size_t)(argc + 1) + 1;
    sp = (unsigned char *)(((uintptr_t)sp - words * 8) & ~15ULL);

    /* The whole block lives in the guest's 8 MB stack mapping.  Linux caps an
       argument block at 2 MB; anything that does not fit here is an error, not
       a truncation. */
    if ((uintptr_t)sp < top - ILX_STACK_SIZE + 0x10000)
        die("argument list too big for the guest stack");

    uint64_t *slot = (uint64_t *)sp;
    *slot++ = (uint64_t)argc;
    for (int i = 0; i < argc; i++) *slot++ = argv_ptr[i];
    *slot++ = 0;
    for (int i = 0; i < envc; i++) *slot++ = envp_ptr[i];
    *slot++ = 0;
    for (size_t i = 0; i < naux; i++) { *slot++ = aux[i].k; *slot++ = aux[i].v; }

    *sp_out = (uint64_t)(uintptr_t)sp;
    free(argv_ptr);
    free(envp_ptr);
    if (ilx_verbose)
        printf("  guest stack: rsp=0x%llx (argc=%d envc=%d)\n",
               (unsigned long long)*sp_out, argc, envc);
}

/* ------------------------------------------------------------------ entry */

void ilx_jump(uint64_t entry, uint64_t rsp, uint64_t atexit_fn)
{
#ifdef __aarch64__
    if (ilx_dbt_active()) {
        ilx_dbt_run(entry, rsp, atexit_fn, ilx_guest_tp);
    }
    extern void ilx_hostcall_set_main_sp(uint64_t host_sp);
    uint64_t hsp = 0;
    __asm__ volatile("mov %0, sp" : "=r"(hsp));
    ilx_hostcall_set_main_sp((hsp - 256) & ~15ULL);
    __asm__ volatile(
        "mov sp, %1\n\t"
        "mov x29, #0\n\t"
        "mov x30, #0\n\t"
        "mov x0, %2\n\t"
        "br %0\n\t"
        : : "r"(entry), "r"(rsp), "r"(atexit_fn) : "x0", "x30", "memory");
#else
    __asm__ volatile(
        "movq %1, %%rsp\n\t"
        "xorl %%ebp, %%ebp\n\t"
        "jmpq *%0\n\t"
        : : "r"(entry), "r"(rsp), "d"(atexit_fn) : "memory");
#endif
    __builtin_unreachable();
}
