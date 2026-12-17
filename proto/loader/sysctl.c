/*
 * sysctl / sysctlbyname : table des valeurs que présente notre « Mac ».
 * Identifiants numériques des MIB : <sys/sysctl.h> public. Les noms sans
 * MIB officiel reçoivent un identifiant privé (100, n) que seul name2oid
 * renvoie, ce qui reste cohérent pour le programme appelant.
 */
#include "sysctl_tab.h"
#include "activite.h"
#include <cpuid.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

uint64_t g_usrstack;

enum { T_STR, T_I32, T_I64, T_BOOTTIME };
struct ent {
    const char *name;
    int mib[3], miblen;
    int type;
    const char *str;
    int64_t num;
};

static char brand[49], hostname[256];

/* identifiant du démarrage : celui de Linux, lu avant l'isolement */
static char bootsession[40] = "00000000-0000-4000-8000-000000000000";
static __attribute__((constructor)) void lire_bootsession(void)
{
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (!f) return;
    char b[40] = "";
    if (fscanf(f, "%36s", b) == 1 && strlen(b) == 36)
        for (int k = 0; k < 37; k++) bootsession[k] = b[k] >= 'a' && b[k] <= 'f' ? (char)(b[k] - 32) : b[k];
    fclose(f);
}

static struct ent tab[] = {
    {"kern.ostype", {1, 1}, 2, T_STR, "Darwin", 0},
    {"kern.osrelease", {1, 2}, 2, T_STR, "25.7.0", 0},
    {"kern.osrevision", {1, 3}, 2, T_I32, NULL, 199506},
    {"kern.version", {1, 4}, 2, T_STR, "Darwin Kernel Version 25.7.0 (openmac)", 0},
    {"kern.maxproc", {1, 6}, 2, T_I32, NULL, 4000},
    {"kern.argmax", {1, 8}, 2, T_I32, NULL, 1048576},
    {"kern.hostname", {1, 10}, 2, T_STR, hostname, 0},
    {"kern.hostid", {1, 11}, 2, T_I32, NULL, 0},
    {"kern.maxfilesperproc", {1, 29}, 2, T_I32, NULL, 10240},
    {"kern.usrstack64", {1, 59}, 2, T_I64, NULL, 0},
    {"kern.osversion", {1, 65}, 2, T_STR, "25G332", 0},
    {"kern.safeboot", {1, 66}, 2, T_I32, NULL, 0},
    {"kern.osproductversion", {100, 1}, 2, T_STR, "26.7.2", 0},
    /* calculé par launchd sur un vrai Mac (libdarwin/variant.c) : « non » (2) à chaque question, démarrage normal ;
     * à 0, os_variant_has_full_logging arrête le programme (coreaudiod) */
    {"kern.osvariant_status", {100, 2}, 2, T_I64, NULL, 0x70010000FAAAAAAALL},
    {"kern.secure_kernel", {100, 3}, 2, T_I32, NULL, 0},
    {"kern.osproductversioncompat", {100, 4}, 2, T_STR, "16.0", 0},
    {"kern.iossupportversion", {100, 6}, 2, T_STR, "26.7", 0},
    {"kern.bootargs", {100, 7}, 2, T_STR, "", 0},
    {"kern.bootsessionuuid", {100, 201}, 2, T_STR, bootsession, 0},
    {"kern.boottime", {1, 21}, 2, T_BOOTTIME, NULL, 0},
    {"sysctl.proc_translated", {100, 5}, 2, T_I32, NULL, 0},
    {"hw.machine", {6, 1}, 2, T_STR, "x86_64", 0},
    {"hw.model", {6, 2}, 2, T_STR, "MacPro7,1", 0},
    {"hw.product", {100, 240}, 2, T_STR, "MacPro7,1", 0}, /* CloudKit lève une exception sans lui (Bourse) */
    {"hw.targettype", {100, 241}, 2, T_STR, "J160", 0},
    {"hw.target", {100, 242}, 2, T_STR, "J160", 0}, /* CoreLocation (headingAvailable) : CFRelease(NULL) sans lui (Plans) */
    {"hw.cputype", {100, 90}, 2, T_I32, NULL, 7}, /* CPU_TYPE_X86, même en 64 bits */
    {"hw.cpusubtype", {100, 91}, 2, T_I32, NULL, 8},
    {"hw.cpu64bit_capable", {100, 92}, 2, T_I32, NULL, 1},
    {"security.mac.sandbox.sentinel", {100, 97}, 2, T_STR, "0penmac1", 0}, /* suffixe des fichiers temporaires .sb- */
    {"hw.ncpu", {6, 3}, 2, T_I32, NULL, 0},
    {"hw.byteorder", {6, 4}, 2, T_I32, NULL, 1234},
    {"hw.pagesize", {6, 7}, 2, T_I32, NULL, 4096},
    {"hw.cachelinesize", {6, 13}, 2, T_I32, NULL, 64},
    {"hw.l1icachesize", {6, 17}, 2, T_I32, NULL, 32768},
    {"hw.l1dcachesize", {6, 18}, 2, T_I32, NULL, 32768},
    {"hw.l2cachesize", {6, 20}, 2, T_I32, NULL, 524288},
    {"hw.l3cachesize", {6, 21}, 2, T_I32, NULL, 33554432},
    {"hw.memsize", {6, 24}, 2, T_I64, NULL, 0},
    {"hw.availcpu", {6, 25}, 2, T_I32, NULL, 0},
    {"hw.activecpu", {100, 10}, 2, T_I32, NULL, 0},
    {"hw.physicalcpu", {100, 11}, 2, T_I32, NULL, 0},
    {"hw.physicalcpu_max", {100, 12}, 2, T_I32, NULL, 0},
    {"hw.logicalcpu", {100, 13}, 2, T_I32, NULL, 0},
    {"hw.logicalcpu_max", {100, 14}, 2, T_I32, NULL, 0},
    {"hw.pagesize32", {100, 15}, 2, T_I32, NULL, 4096},
    {"machdep.cpu.brand_string", {100, 20}, 2, T_STR, brand, 0},
    {"hw.optional.avx2_0", {100, 30}, 2, T_I32, NULL, 1},
    {"hw.optional.avx1_0", {100, 31}, 2, T_I32, NULL, 1},
    {"hw.optional.sse4_2", {100, 32}, 2, T_I32, NULL, 1},
    {"hw.optional.arm64", {100, 33}, 2, T_I32, NULL, 0},
    {"hw.optional.x86_64", {100, 34}, 2, T_I32, NULL, 1},
    {"hw.cputhreadtype", {100, 210}, 2, T_I32, NULL, 1},
    {"hw.optional.f16c", {100, 211}, 2, T_I32, NULL, 1},
    {"hw.optional.bmi1", {100, 212}, 2, T_I32, NULL, 1},
    {"hw.optional.bmi2", {100, 213}, 2, T_I32, NULL, 1},
    {"hw.optional.fma", {100, 214}, 2, T_I32, NULL, 1},
    {"hw.optional.sse", {100, 215}, 2, T_I32, NULL, 1},
    {"hw.optional.sse2", {100, 216}, 2, T_I32, NULL, 1},
    {"hw.optional.sse3", {100, 217}, 2, T_I32, NULL, 1},
    {"hw.optional.supplementalsse3", {100, 218}, 2, T_I32, NULL, 1},
    {"hw.optional.sse4_1", {100, 219}, 2, T_I32, NULL, 1},
    {"hw.optional.aes", {100, 220}, 2, T_I32, NULL, 1},
    {"hw.optional.avx512f", {100, 221}, 2, T_I32, NULL, 0},
    {"hw.optional.avx512bw", {100, 222}, 2, T_I32, NULL, 0},
    {"hw.optional.avx512vl", {100, 223}, 2, T_I32, NULL, 0},
    {"hw.optional.avx512dq", {100, 224}, 2, T_I32, NULL, 0},
    {"sysctl.proc_cputype", {100, 230}, 2, T_I32, NULL, 0x01000007},
    {"kern.memorystatus_vm_pressure_level", {100, 226}, 2, T_I32, NULL, 1}, /* normal */
    {"kern.hv_vmm_present", {100, 225}, 2, T_I32, NULL, 0},
};
#define NTAB (sizeof tab / sizeof *tab)

static void init_once(void)
{
    static bool done;
    if (done) return;
    done = true;
    unsigned regs[12];
    for (unsigned i = 0; i < 3; i++)
        __cpuid(0x80000002 + i, regs[i * 4], regs[i * 4 + 1], regs[i * 4 + 2], regs[i * 4 + 3]);
    memcpy(brand, regs, 48);
    gethostname(hostname, sizeof hostname - 1);
    int64_t ncpu = get_nprocs();
    for (size_t i = 0; i < NTAB; i++) {
        const char *n = tab[i].name;
        if (!strcmp(n, "hw.memsize"))
            tab[i].num = (int64_t)get_phys_pages() * sysconf(_SC_PAGESIZE);
        else if (!strcmp(n, "kern.usrstack64"))
            tab[i].num = (int64_t)g_usrstack;
        else if (!strncmp(n, "hw.", 3) && strstr(n, "cpu") && !tab[i].num)
            tab[i].num = ncpu;
    }
}

/* Copie la valeur selon la sémantique sysctl (taille seule si oldp NULL). */
static void answer(struct sc *s, const struct ent *e, void *oldp, size_t *oldlenp, void *newp)
{
    if (newp) { s->err = 1; return; } /* EPERM : lecture seule */
    if (!oldlenp) return;
    int32_t i32 = (int32_t)e->num;
    const void *src = e->type == T_STR ? (const void *)e->str : e->type == T_I32 ? (const void *)&i32 : &e->num;
    size_t len = e->type == T_STR ? strlen(e->str) + 1 : e->type == T_I32 ? 4 : 8;
    int64_t tv[2];
    if (e->type == T_BOOTTIME) {
        /* struct timeval : heure réelle moins le temps écoulé depuis le démarrage */
        struct timespec rt, up;
        clock_gettime(CLOCK_REALTIME, &rt);
        clock_gettime(CLOCK_BOOTTIME, &up);
        int64_t us = ((int64_t)rt.tv_sec - up.tv_sec) * 1000000 + (rt.tv_nsec - up.tv_nsec) / 1000;
        tv[0] = us / 1000000;
        tv[1] = us % 1000000;
        src = tv;
        len = 16;
    }
    if (!oldp) { *oldlenp = len; return; }
    if (*oldlenp < len) {
        /* Un entier 64 bits peut être lu dans 4 octets (comportement BSD). */
        if (e->type == T_I64 && *oldlenp == 4) { memcpy(oldp, &e->num, 4); return; }
        s->err = 12; /* ENOMEM */
        return;
    }
    memcpy(oldp, src, len);
    *oldlenp = len;
}

static const struct ent *by_name(const char *n, size_t len)
{
    LOG(2, "sysctl : %.*s\n", (int)len, n);
    for (size_t i = 0; i < NTAB; i++)
        if (strlen(tab[i].name) == len && !strncmp(tab[i].name, n, len)) return &tab[i];
    return NULL;
}

void sysctl_mib(struct sc *s)
{
    init_once();
    const int *mib = (const int *)s->a[0];
    unsigned n = (unsigned)s->a[1];
    void *oldp = (void *)s->a[2];
    size_t *oldlenp = (size_t *)s->a[3];
    if (n == 2 && mib[0] == 0 && mib[1] == 3) { /* name2oid */
        const struct ent *e = by_name((const char *)s->a[4], strnlen((const char *)s->a[4], s->a[5]));
        if (!e) {
            LOG(1, "sysctl inconnu : %.*s\n", (int)s->a[5], (const char *)s->a[4]);
            s->err = 2;
            return;
        }
        if (*oldlenp < (size_t)e->miblen * 4) { s->err = 12; return; }
        memcpy(oldp, e->mib, e->miblen * 4);
        *oldlenp = e->miblen * 4;
        return;
    }
    if (n == 2 && mib[0] == 2 && mib[1] == 5) { /* vm.swapusage */
        if (!oldlenp) return;
        if (oldp && *oldlenp < 32) { s->err = 12; return; }
        if (oldp) activite_swap(oldp);
        *oldlenp = 32;
        return;
    }
    if (n == 3 && mib[0] == 100 && mib[1] == 230) { /* sysctl.proc_cputype.<pid> : Intel 64 bits */
        static const struct ent x = {"", {0}, 0, T_I32, NULL, 0x01000007};
        answer(s, &x, oldp, oldlenp, NULL);
        return;
    }
    if (n == 3 && mib[0] == 1 && mib[1] == 49) { /* kern.procargs2.<pid> */
        if (!oldlenp) return;
        if (!oldp) { *oldlenp = 1048576; return; }
        size_t t = activite_args(mib[2], oldp, *oldlenp);
        if (t) *oldlenp = t; else s->err = 22;
        return;
    }
    if (n == 4 && mib[0] == 1 && mib[1] == 14 && mib[2] == 1) {
        /* kern.proc.pid.<pid> -> struct kinfo_proc (648 octets) : seuls
         * p_stat (SRUN) et p_pid sont renseignés ; en particulier P_TRACED
         * n'est pas positionné (pas de débogueur). */
        if (!oldlenp) return;
        if (!oldp) { *oldlenp = 648; return; }
        if (*oldlenp < 648) { s->err = 12; return; }
        memset(oldp, 0, 648);
        ((uint8_t *)oldp)[36] = 2;
        int32_t pid = mib[3] == -1 ? getpid() : mib[3];
        memcpy((uint8_t *)oldp + 40, &pid, 4);
        *oldlenp = 648;
        return;
    }
    for (size_t i = 0; i < NTAB; i++) {
        if ((unsigned)tab[i].miblen == n && !memcmp(tab[i].mib, mib, n * 4)) {
            answer(s, &tab[i], oldp, oldlenp, (void *)s->a[4]);
            return;
        }
    }
    if (net_sysctl(mib, n, s)) return;
    LOG(1, "sysctl MIB inconnu {%d,%d,%d}\n", mib[0], n > 1 ? mib[1] : -1, n > 2 ? mib[2] : -1);
    s->err = 2; /* ENOENT */
}

void sysctl_byname(struct sc *s)
{
    init_once();
    const char *name = (const char *)s->a[0];
    if (s->a[1] == 12 && !memcmp(name, "kern.devname", 12) && s->a[2] && s->a[4] && s->a[5] >= 4) { /* devname(3) */
        uint32_t d = *(const uint32_t *)s->a[4];
        if (d >> 24 != 16) { s->err = 2; return; }
        *(uint64_t *)s->a[3] = (uint64_t)snprintf((char *)s->a[2], *(uint64_t *)s->a[3], "ttys%03u", d & 0xffffff) + 1;
        return;
    }
    if (s->a[1] == 12 && !memcmp(name, "vm.swapusage", 12) && s->a[3]) {
        size_t *l = (size_t *)s->a[3];
        if (s->a[2] && *l < 32) { s->err = 12; return; }
        if (s->a[2]) activite_swap((uint8_t *)s->a[2]);
        *l = 32;
        return;
    }
    const struct ent *e = by_name(name, s->a[1]);
    if (!e) {
        LOG(1, "sysctlbyname inconnu : %.*s\n", (int)s->a[1], name);
        s->err = 2;
        return;
    }
    answer(s, e, (void *)s->a[2], (size_t *)s->a[3], (void *)s->a[4]);
}
