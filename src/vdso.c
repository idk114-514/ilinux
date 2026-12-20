/*
 * vdso.c - synthetic 1-page Linux x86_64 vDSO (AT_SYSINFO_EHDR).
 *
 * Without a vDSO, every clock_gettime(), gettimeofday(), time(), and getcpu()
 * in glibc/Python/Node/Go/Rust traps via SIGTRAP (~13 us each).  This builds a
 * minimal, valid 4 KB ET_DYN ELF64 with DT_VERDEF ("LINUX_2.6") exporting:
 *
 *   __vdso_clock_gettime / clock_gettime
 *   __vdso_gettimeofday  / gettimeofday
 *   __vdso_time          / time
 *   __vdso_getcpu        / getcpu
 *
 * The machine code (from raw.S) reads invariant RDTSC and scales against
 * startup-calibrated monotonic and wall-clock bases in pure userland (~20 ns,
 * zero syscalls, zero %gs swaps, works identically on OS X 10.8 through 15+).
 * Non-standard clocks (e.g. CLOCK_PROCESS_CPUTIME_ID) fall back cleanly via
 * `int3; nop` into ilx_trap().
 */
#include "ilx.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <mach/mach_time.h>

extern unsigned char ilx_vdso_code_start[];
extern unsigned char ilx_vdso_code_end[];
extern unsigned char ilx_vdso_clock_gettime[];
extern unsigned char ilx_vdso_gettimeofday[];
#ifdef __aarch64__
extern unsigned char ilx_vdso_clock_getres[];
extern unsigned char ilx_vdso_rt_sigreturn[];
#else
extern unsigned char ilx_vdso_time[];
extern unsigned char ilx_vdso_getcpu[];
#endif

struct ilx_vdso_data {
    uint64_t tsc_base;
    uint64_t mono_ns_base;
    uint64_t real_ns_base;
    uint64_t mult;          /* (1000000000ULL << 32) / tsc_freq */
};

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} Elf64_Dyn;

typedef struct {
    uint32_t st_name;
    unsigned char st_info;
    unsigned char st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64_Sym;

typedef struct {
    uint16_t vd_version;
    uint16_t vd_flags;
    uint16_t vd_ndx;
    uint16_t vd_cnt;
    uint32_t vd_hash;
    uint32_t vd_aux;
    uint32_t vd_next;
} Elf64_Verdef;

typedef struct {
    uint32_t vda_name;
    uint32_t vda_next;
} Elf64_Verdaux;

static uint64_t g_vdso_addr;

static uint32_t elf_hash(const char *s)
{
    uint32_t h = 0, g;
    while (*s) {
        h = (h << 4) + (unsigned char)*s++;
        g = h & 0xf0000000U;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static inline uint64_t read_tsc(void)
{
#ifdef __aarch64__
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
#endif
}

static int has_invariant_tsc(void)
{
#ifdef __aarch64__
    return 1;
#else
    uint32_t eax = 0x80000000U, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (eax < 0x80000007U) return 0;
    eax = 0x80000007U; ecx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    return (edx & (1U << 8)) != 0;
#endif
}

static uint64_t host_tsc_freq(void)
{
#ifdef __aarch64__
    uint64_t freq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
#else
    uint64_t freq = 0;
    size_t sz = sizeof freq;
    if (sysctlbyname("machdep.tsc.frequency", &freq, &sz, NULL, 0) == 0 &&
        freq >= 100000000ULL && freq <= 20000000000ULL)
        return freq;

    /* Fallback: calibrate over ~2 ms against mach_absolute_time. */
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t m0 = mach_absolute_time();
    uint64_t t0 = read_tsc();
    uint64_t target_ns = 2000000ULL;
    uint64_t m1, t1, dns;
    do {
        m1 = mach_absolute_time();
        t1 = read_tsc();
        dns = ((m1 - m0) * tb.numer) / tb.denom;
    } while (dns < target_ns);
    if (t1 <= t0 || dns == 0) return 0;
    return ((t1 - t0) * 1000000000ULL) / dns;
#endif
}

uint64_t ilx_vdso_addr(void)
{
    return g_vdso_addr;
}

uint64_t ilx_vdso_init(void)
{
    if (g_vdso_addr) return g_vdso_addr;
    if (getenv("ILX_NO_VDSO")) return 0;
    if (!has_invariant_tsc()) return 0;

    uint64_t freq = host_tsc_freq();
    if (!freq) return 0;

    size_t code_len = (size_t)(ilx_vdso_code_end - ilx_vdso_code_start);
    if (code_len == 0 || code_len > 0x700) return 0;

    size_t pgsz = (size_t)ILX_PAGE_SIZE;
    unsigned char *page = mmap(NULL, pgsz, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANON, -1, 0);
    if (page == MAP_FAILED) return 0;
    memset(page, 0, pgsz);

    /* Offsets inside the 4 KB vDSO page. */
    const uint64_t OFF_PHDR   = 0x040;
    const uint64_t OFF_DYN    = 0x100;
    const uint64_t OFF_HASH   = 0x200;
    const uint64_t OFF_STRTAB = 0x300;
    const uint64_t OFF_SYMTAB = 0x400;
    const uint64_t OFF_VERSYM = 0x580;
    const uint64_t OFF_VERDEF = 0x5c0;
    const uint64_t OFF_CODE   = 0x700;
    const uint64_t OFF_DATA   = 0xf00;

    /* 1. Copy position-independent code and calibrate data block at 0xf00. */
    memcpy(page + OFF_CODE, ilx_vdso_code_start, code_len);

    struct timeval tv;
    int64_t msec = 0, mnsec = 0;
    uint64_t tsc = read_tsc();
    ilx_clock_monotonic(&msec, &mnsec);
    gettimeofday(&tv, NULL);

    struct ilx_vdso_data data;
    data.tsc_base = tsc;
    data.mono_ns_base = (uint64_t)msec * 1000000000ULL + (uint64_t)mnsec;
    data.real_ns_base = (uint64_t)tv.tv_sec * 1000000000ULL + (uint64_t)tv.tv_usec * 1000ULL;
    /* mult = (1e9 << 32) / freq using 128-bit arithmetic. */
    data.mult = (uint64_t)((((unsigned __int128)1000000000ULL) << 32) / freq);
    memcpy(page + OFF_DATA, &data, sizeof data);

    /* 2. ELF64 header (ET_DYN, EM_X86_64). */
    Elf64_Ehdr eh;
    memset(&eh, 0, sizeof eh);
    eh.e_ident[0] = 0x7f; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = ELFCLASS64;
    eh.e_ident[5] = ELFDATA2LSB;
    eh.e_ident[6] = 1;                  /* EV_CURRENT */
    eh.e_type     = ET_DYN;
    eh.e_machine  = ILX_ELF_MACHINE;
    eh.e_version  = 1;
    eh.e_phoff    = OFF_PHDR;
    eh.e_ehsize   = sizeof(Elf64_Ehdr);
    eh.e_phentsize = sizeof(Elf64_Phdr);
    eh.e_phnum    = 2;
    memcpy(page, &eh, sizeof eh);

    /* 3. Program headers: PT_LOAD (full page r-x) and PT_DYNAMIC. */
    Elf64_Phdr ph[2];
    memset(ph, 0, sizeof ph);
    ph[0].p_type   = PT_LOAD;
    ph[0].p_flags  = PF_R | PF_X;
    ph[0].p_offset = 0;
    ph[0].p_vaddr  = 0;
    ph[0].p_paddr  = 0;
    ph[0].p_filesz = pgsz;
    ph[0].p_memsz  = pgsz;
    ph[0].p_align  = pgsz;

    ph[1].p_type   = PT_DYNAMIC;
    ph[1].p_flags  = PF_R;
    ph[1].p_offset = OFF_DYN;
    ph[1].p_vaddr  = OFF_DYN;
    ph[1].p_paddr  = OFF_DYN;
    ph[1].p_filesz = 0x100;
    ph[1].p_memsz  = 0x100;
    ph[1].p_align  = 8;
    memcpy(page + OFF_PHDR, ph, sizeof ph);

    /* 4. String table at 0x300. */
    char *str = (char *)(page + OFF_STRTAB);
    uint32_t soff = 1;                  /* str[0] == '\0' */
    #define ADD_STR(dst, s) do { \
        (dst) = soff; \
        size_t _l = strlen(s) + 1; \
        memcpy(str + soff, (s), _l); \
        soff += (uint32_t)_l; \
    } while (0)

    uint32_t s_soname, s_ver;
    ADD_STR(s_soname, "linux-vdso.so.1");
#ifdef __aarch64__
    const char *ver_name = "LINUX_2.6.39";
    ADD_STR(s_ver, ver_name);

    uint64_t off_cgt  = OFF_CODE + (uint64_t)(ilx_vdso_clock_gettime - ilx_vdso_code_start);
    uint64_t off_gtod = OFF_CODE + (uint64_t)(ilx_vdso_gettimeofday  - ilx_vdso_code_start);
    uint64_t off_res  = OFF_CODE + (uint64_t)(ilx_vdso_clock_getres  - ilx_vdso_code_start);
    uint64_t off_sret = OFF_CODE + (uint64_t)(ilx_vdso_rt_sigreturn  - ilx_vdso_code_start);

    struct { const char *name; uint64_t val; } exports[4] = {
        { "__kernel_clock_gettime", off_cgt  },
        { "__kernel_gettimeofday",  off_gtod },
        { "__kernel_clock_getres",  off_res  },
        { "__kernel_rt_sigreturn",  off_sret },
    };
    int nexp = 4;
#else
    const char *ver_name = "LINUX_2.6";
    ADD_STR(s_ver, ver_name);

    uint64_t off_cgt  = OFF_CODE + (uint64_t)(ilx_vdso_clock_gettime - ilx_vdso_code_start);
    uint64_t off_gtod = OFF_CODE + (uint64_t)(ilx_vdso_gettimeofday  - ilx_vdso_code_start);
    uint64_t off_time = OFF_CODE + (uint64_t)(ilx_vdso_time          - ilx_vdso_code_start);
    uint64_t off_cpu  = OFF_CODE + (uint64_t)(ilx_vdso_getcpu        - ilx_vdso_code_start);

    struct { const char *name; uint64_t val; } exports[8] = {
        { "__vdso_clock_gettime", off_cgt  },
        { "clock_gettime",        off_cgt  },
        { "__vdso_gettimeofday",  off_gtod },
        { "gettimeofday",         off_gtod },
        { "__vdso_time",          off_time },
        { "time",                 off_time },
        { "__vdso_getcpu",        off_cpu  },
        { "getcpu",               off_cpu  },
    };
    int nexp = 8;
#endif

    /* 5. Symbol table at 0x400 (index 0 = STN_UNDEF, 1..nexp = exports). */
    Elf64_Sym *syms = (Elf64_Sym *)(page + OFF_SYMTAB);
    uint16_t *vsym = (uint16_t *)(page + OFF_VERSYM);
    vsym[0] = 0;
    for (int i = 0; i < nexp; i++) {
        uint32_t noff;
        ADD_STR(noff, exports[i].name);
        syms[i + 1].st_name  = noff;
        syms[i + 1].st_info  = (1 << 4) | 2; /* STB_GLOBAL | STT_FUNC */
        syms[i + 1].st_other = 0;
        syms[i + 1].st_shndx = 1;
        syms[i + 1].st_value = exports[i].val;
        syms[i + 1].st_size  = 64;
        vsym[i + 1] = 2;
    }
    #undef ADD_STR

    /* 6. SysV DT_HASH table at 0x200 (1 bucket chaining 1->2->...->nexp->0). */
    uint32_t *ht = (uint32_t *)(page + OFF_HASH);
    ht[0] = 1;                          /* nbucket */
    ht[1] = (uint32_t)(1 + nexp);       /* nchain */
    ht[2] = 1;                          /* bucket[0] -> sym 1 */
    ht[3] = 0;                          /* chain[0] = 0 */
    for (int i = 1; i < nexp; i++) ht[3 + i] = (uint32_t)(i + 1);
    ht[3 + nexp] = 0;

    /* 7. DT_VERDEF at 0x5c0: verdef #1 (BASE linux-vdso.so.1), #2 (ver_name). */
    Elf64_Verdef *vd1 = (Elf64_Verdef *)(page + OFF_VERDEF);
    vd1->vd_version = 1;
    vd1->vd_flags   = 1;                /* VER_FLG_BASE */
    vd1->vd_ndx     = 1;
    vd1->vd_cnt     = 1;
    vd1->vd_hash    = elf_hash("linux-vdso.so.1");
    vd1->vd_aux     = sizeof(Elf64_Verdef);
    vd1->vd_next    = sizeof(Elf64_Verdef) + sizeof(Elf64_Verdaux);

    Elf64_Verdaux *va1 = (Elf64_Verdaux *)((unsigned char *)vd1 + vd1->vd_aux);
    va1->vda_name = s_soname;
    va1->vda_next = 0;

    Elf64_Verdef *vd2 = (Elf64_Verdef *)((unsigned char *)vd1 + vd1->vd_next);
    vd2->vd_version = 1;
    vd2->vd_flags   = 0;
    vd2->vd_ndx     = 2;
    vd2->vd_cnt     = 1;
    vd2->vd_hash    = elf_hash(ver_name);
    vd2->vd_aux     = sizeof(Elf64_Verdef);
    vd2->vd_next    = 0;

    Elf64_Verdaux *va2 = (Elf64_Verdaux *)((unsigned char *)vd2 + vd2->vd_aux);
    va2->vda_name = s_ver;
    va2->vda_next = 0;

    /* 8. Dynamic section at 0x100. */
    Elf64_Dyn dyn[] = {
        { 4  /* DT_HASH */,      OFF_HASH   },
        { 5  /* DT_STRTAB */,    OFF_STRTAB },
        { 6  /* DT_SYMTAB */,    OFF_SYMTAB },
        { 10 /* DT_STRSZ */,     soff       },
        { 11 /* DT_SYMENT */,    sizeof(Elf64_Sym) },
        { 14 /* DT_SONAME */,    s_soname   },
        { 0x6ffffff0 /* DT_VERSYM */,    OFF_VERSYM },
        { 0x6ffffffc /* DT_VERDEF */,    OFF_VERDEF },
        { 0x6ffffffd /* DT_VERDEFNUM */, 2          },
        { 0  /* DT_NULL */,      0          },
    };
    memcpy(page + OFF_DYN, dyn, sizeof dyn);

    if (mprotect(page, pgsz, PROT_READ | PROT_EXEC) != 0) {
        munmap(page, pgsz);
        return 0;
    }
#ifdef __aarch64__
    __builtin___clear_cache((char *)page, (char *)page + pgsz);
#endif

    g_vdso_addr = (uint64_t)(uintptr_t)page;
    ilx_maps_add(g_vdso_addr, g_vdso_addr + pgsz, 5 /* r-x */, 0, "[vdso]");
    return g_vdso_addr;
}
