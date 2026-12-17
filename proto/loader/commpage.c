/*
 * Commpage x86_64 : page à adresse fixe que le noyau XNU partage avec tous
 * les processus (capacités CPU, nombre de CPU, données d'horloge pour
 * mach_absolute_time...). Disposition : osfmk/i386/cpu_capabilities.h (XNU).
 */
#include "common.h"
#include <cpuid.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define COMMPAGE_BASE 0x00007fffffe00000ull
#define CP(off, type) (*(volatile type *)(COMMPAGE_BASE + (off)))

/* Bits de capacités (cpu_capabilities.h). */
#define kHasMMX 0x1ull
#define kHasSSE 0x2ull
#define kHasSSE2 0x4ull
#define kHasSSE3 0x8ull
#define kCache64 0x20ull
#define kFastThreadLocalStorage 0x80ull
#define kHasSupplementalSSE3 0x100ull
#define k64Bit 0x200ull
#define kHasSSE4_1 0x400ull
#define kHasSSE4_2 0x800ull
#define kHasAES 0x1000ull
#define kHasAVX1_0 0x01000000ull
#define kHasRDRAND 0x02000000ull
#define kHasF16C 0x04000000ull
#define kHasENFSTRG 0x08000000ull
#define kHasFMA 0x10000000ull
#define kHasAVX2_0 0x20000000ull
#define kHasBMI1 0x40000000ull
#define kHasBMI2 0x80000000ull
#define kHasRDSEED 0x0000000800000000ull
#define kHasADX 0x0000000400000000ull

static uint64_t cpu_caps(unsigned ncpu)
{
    unsigned a, b, c, d;
    uint64_t caps = k64Bit | kCache64 | kFastThreadLocalStorage;
    __cpuid(1, a, b, c, d);
    if (d & bit_MMX) caps |= kHasMMX;
    if (d & bit_SSE) caps |= kHasSSE;
    if (d & bit_SSE2) caps |= kHasSSE2;
    if (c & bit_SSE3) caps |= kHasSSE3;
    if (c & bit_SSSE3) caps |= kHasSupplementalSSE3;
    if (c & bit_SSE4_1) caps |= kHasSSE4_1;
    if (c & bit_SSE4_2) caps |= kHasSSE4_2;
    if (c & bit_AES) caps |= kHasAES;
    if (c & bit_AVX) caps |= kHasAVX1_0;
    if (c & bit_RDRND) caps |= kHasRDRAND;
    if (c & bit_F16C) caps |= kHasF16C;
    if (c & bit_FMA) caps |= kHasFMA;
    __cpuid_count(7, 0, a, b, c, d);
    if (b & bit_AVX2) caps |= kHasAVX2_0;
    if (b & bit_BMI) caps |= kHasBMI1;
    if (b & bit_BMI2) caps |= kHasBMI2;
    if (b & bit_RDSEED) caps |= kHasRDSEED;
    if (b & bit_ADX) caps |= kHasADX;
    if (b & (1u << 9)) caps |= kHasENFSTRG; /* ERMS */
    caps |= (uint64_t)(ncpu > 255 ? 255 : ncpu) << 16;
    return caps;
}

/* Mesure la fréquence du TSC (le TSC est invariant sur les CPU récents). */
static uint64_t tsc_hz(void)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
    uint64_t c0 = __rdtsc();
    struct timespec d = {0, 50 * 1000 * 1000};
    nanosleep(&d, NULL);
    clock_gettime(CLOCK_MONOTONIC_RAW, &t1);
    uint64_t c1 = __rdtsc();
    uint64_t ns = (t1.tv_sec - t0.tv_sec) * 1000000000ull + (t1.tv_nsec - t0.tv_nsec);
    return (uint64_t)((double)(c1 - c0) * 1e9 / (double)ns);
}

void commpage_init(void)
{
    void *p = mmap((void *)COMMPAGE_BASE, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)COMMPAGE_BASE)
        DIE("impossible de mapper la commpage à %#llx\n", COMMPAGE_BASE);

    unsigned ncpu = (unsigned)get_nprocs();
    uint64_t caps = cpu_caps(ncpu);
    memcpy(p, "commpage 64-bit", 16);
    CP(0x010, uint64_t) = caps;
    CP(0x01e, uint16_t) = 14;               /* _COMM_PAGE_THIS_VERSION */
    CP(0x020, uint32_t) = (uint32_t)caps;
    CP(0x022, uint8_t) = (uint8_t)ncpu;
    CP(0x026, uint16_t) = 64;               /* taille de ligne de cache */
    CP(0x034, uint8_t) = (uint8_t)ncpu;     /* actifs */
    CP(0x035, uint8_t) = (uint8_t)ncpu;     /* physiques (approximation) */
    CP(0x036, uint8_t) = (uint8_t)ncpu;     /* logiques */
    CP(0x038, uint64_t) = (uint64_t)get_phys_pages() * (uint64_t)sysconf(_SC_PAGESIZE);
    CP(0x04d, uint8_t) = 12;                /* page noyau 4 Ko */
    CP(0x04e, uint8_t) = 12;                /* page utilisateur 4 Ko */

    /* nanotime : ns = ns_base + ((tsc - tsc_base) * scale) >> 32 */
    uint64_t hz = tsc_hz();
    uint64_t scale = (uint64_t)((1000000000.0 * 4294967296.0) / (double)hz);
    if (scale > 0xffffffffull)
        DIE("TSC trop lent (%lu Hz) pour l'échelle 32 bits\n", hz);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    CP(0x050, uint64_t) = __rdtsc();
    CP(0x058, uint32_t) = (uint32_t)scale;
    CP(0x05c, uint32_t) = 0;
    CP(0x060, uint64_t) = now.tv_sec * 1000000000ull + now.tv_nsec;
    CP(0x068, uint32_t) = 1;                /* génération ≠ 0 : données valides */
    CP(0x06c, uint32_t) = 0;                /* gettimeofday : passer par l'appel système */
    LOG(1, "commpage prête : %u CPU, TSC %lu Hz, caps %#lx\n", ncpu, hz, caps);

    mprotect(p, 4096, PROT_READ);
}
