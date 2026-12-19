/*
 * Point d'entrée : prépare l'espace d'adressage comme le ferait execve() de
 * XNU (cache partagé, commpage, exécutable, dyld, pile initiale) puis saute
 * dans dyld avec l'interception des appels système activée.
 *
 * Usage : openmac [-v N] -r RACINE [-x CRYPTEX] [-C CACHEDIR|-] [-s SYSTEME|-] [-U] [-c CACHE] [-d DYLD | -D] [-w DOSSIER]
 *                 [-e VAR=VAL]... PROGRAMME [ARGS...]
 *   RACINE  : dossier hôte servant de « / » au programme macOS (chroot)
 *   CRYPTEX : dossier hôte du cryptex OS monté (défaut : RACINE/../mnt/root)
 *   SYSTEME : volume Système de macOS (lecture seule) superposé sous RACINE
 *             (défaut : copie RACINE/../system, sinon premier /mnt/macos/volN/root
 *             contenant AppKit ; « - » : aucun)
 *   CACHEDIR: copie locale du dossier du cache dyld (défaut : RACINE/../dyld-cache
 *             s'il existe ; « - » pour lire le cache dans le cryptex)
 *   CACHE   : chemin macOS du cache (défaut : /System/Library/dyld/dyld_shared_cache_x86_64h)
 *   DYLD    : chemin macOS de dyld (défaut : /usr/lib/dyld ; -D : dyld du cache)
 *   DOSSIER : répertoire de travail (chemin macOS)
 *   PROGRAMME : chemin macOS de l'exécutable
 */
#include "common.h"
#include <sys/resource.h>
#include "accel.h"
#include "sysctl_tab.h"
#include "ipc.h"
#include <asm/prctl.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sys/prctl.h>

int g_verbose = 0;
const char *g_root;
char g_exe_path[1024];
uint64_t g_dsc_base;

#define STACK_TOP  0x7ff7c0000000ull
#define STACK_SIZE (8ull << 20)

/* Constructeur de la pile initiale, rempli de haut en bas. */
struct stk { uint64_t top, cur; };
static uint64_t push_str(struct stk *k, const char *s)
{
    size_t n = strlen(s) + 1;
    k->cur -= n;
    memcpy((void *)k->cur, s, n);
    return k->cur;
}

static uint64_t rnd64(void)
{
    uint64_t v;
    getrandom(&v, sizeof v, 0);
    return v;
}

static void file_id(const char *host, char *out, size_t len, const char *key)
{
    struct stat st = {0};
    stat(host, &st);
    char mac[1024];
    fsid_register(mac_ino(&st), path_to_mac(host, mac, sizeof mac));
    snprintf(out, len, "%s=0x%lx,0x%lx", key, (unsigned long)st.st_dev, (unsigned long)mac_ino(&st));
}

static __attribute__((noreturn)) void jump(uint64_t entry, uint64_t sp)
{
    block_apple();
    /* Opérandes imposés dans r10/r11 : ni l'un ni l'autre n'est réécrit
     * avant d'avoir été lu. */
    register uint64_t r_sp __asm__("r10") = sp, r_entry __asm__("r11") = entry;
    __asm__ volatile("mov %0, %%rsp\n\t"
                     "mov %1, %%r11\n\t"
                     "xor %%eax, %%eax\n\txor %%ebx, %%ebx\n\txor %%ecx, %%ecx\n\txor %%edx, %%edx\n\t"
                     "xor %%esi, %%esi\n\txor %%edi, %%edi\n\txor %%ebp, %%ebp\n\t"
                     "xor %%r8d, %%r8d\n\txor %%r9d, %%r9d\n\txor %%r10d, %%r10d\n\t"
                     "xor %%r12d, %%r12d\n\txor %%r13d, %%r13d\n\txor %%r14d, %%r14d\n\txor %%r15d, %%r15d\n\t"
                     "jmp *%%r11\n\t" ::"r"(r_sp), "r"(r_entry) : "memory");
    __builtin_unreachable();
}

static void usage(void)
{
    fprintf(stderr, "usage : openmac [-v N] -r RACINE [-x CRYPTEX] [-C CACHEDIR|-] [-s SYSTEME|-] [-U] [-c CACHE] [-d DYLD | -D] [-w DOSSIER] [-e VAR=VAL]... PROGRAMME [ARGS...]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    /* tools/piles.sh (gdb) doit pouvoir s'attacher même avec ptrace_scope=1 */
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
    /* Pas de pages géantes : le malloc d'Apple répartit ses petites allocations
     * sur une zone par cœur ; avec des pages de 2 Mo, chaque processus occupait
     * 32 Mo pour presque rien (macOS n'en utilise pas ici). OPENMAC_THP=1 : les garder. */
    if (!getenv("OPENMAC_THP")) prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
    /* Espace d'adressage déterministe : la commpage et le cache ont des
     * adresses fixes qui ne doivent pas croiser la pile ou les bibliothèques. */
    if (!(personality(0xffffffff) & ADDR_NO_RANDOMIZE)) {
        personality(ADDR_NO_RANDOMIZE);
        execv("/proc/thread-self/exe", argv);
    }

    const char *cache = NULL, *dyld_path = "/usr/lib/dyld", *cryptex = NULL, *workdir = NULL, *cachedir = NULL, *sysvol = NULL;
    bool as_root = false;
    const char *extra_env[32];
    int n_extra = 0, i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-v") && i + 1 < argc) g_verbose = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-r") && i + 1 < argc) g_root = argv[++i];
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) cache = argv[++i];
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) dyld_path = argv[++i];
        else if (!strcmp(argv[i], "-e") && i + 1 < argc && n_extra < 32) extra_env[n_extra++] = argv[++i];
        else if (!strcmp(argv[i], "-x") && i + 1 < argc) cryptex = argv[++i];
        else if (!strcmp(argv[i], "-C") && i + 1 < argc) cachedir = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) sysvol = argv[++i];
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) workdir = argv[++i];
        else if (!strcmp(argv[i], "-D")) dyld_path = NULL;
        else if (!strcmp(argv[i], "-U")) as_root = true;
        else if (!strcmp(argv[i], "-K")) g_enfant = true; /* execve macOS (proc.c) : déjà dans la racine */
        else usage();
    }
    /* Ubuntu et d'autres : 1024 fichiers ouverts par défaut ; SELF_FD (proc.c) est plus haut, et une application en ouvre beaucoup */
    struct rlimit rl;
    if (!getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < 1048576 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max < 1048576 ? rl.rlim_max : 1048576;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    proc_self_open();
    sigset_t ss; /* execve depuis le gestionnaire SIGSYS : il y était bloqué */
    sigemptyset(&ss);
    sigaddset(&ss, SIGSYS);
    sigprocmask(SIG_UNBLOCK, &ss, NULL);
    if (g_enfant) {
        if (i >= argc) usage();
        snprintf(g_exe_path, sizeof g_exe_path, "%s", argv[i++]); /* puis argv[0], argv[1]… */
        signal(SIGPIPE, SIG_IGN);
        goto dedans;
    }
    if (!g_root || i >= argc) usage();
    static char rootbuf[4096];
    g_root = realpath(g_root, rootbuf);
    if (!g_root) DIE("racine introuvable\n");
    snprintf(g_exe_path, sizeof g_exe_path, "%s", argv[i]);

    /* Cryptex OS (contient le dyld shared cache) : par défaut l'image montée
     * dans RACINE/../mnt/root. */
    static char cryptexbuf[4096], tmp[4096];
    if (!cryptex) {
        snprintf(tmp, sizeof tmp, "%s/../mnt/root", g_root);
        cryptex = realpath(tmp, cryptexbuf);
    } else {
        cryptex = realpath(cryptex, cryptexbuf);
    }
    /* Un point de montage vide (image non montée) ne compte pas. */
    if (cryptex) {
        snprintf(tmp, sizeof tmp, "%s/System/Library/dyld", cryptex);
        if (access(tmp, F_OK)) cryptex = NULL;
    }
    if (!cryptex) { /* copie locale sans le cache (ressources de WebKit, Safari) */
        snprintf(tmp, sizeof tmp, "%s/../cryptex/System/Library/dyld", g_root);
        if (access(tmp, F_OK) == 0) {
            snprintf(tmp, sizeof tmp, "%s/../cryptex", g_root);
            cryptex = realpath(tmp, cryptexbuf);
        }
    }
    static char cachedirbuf[4096];
    if (!cachedir) {
        snprintf(tmp, sizeof tmp, "%s/../dyld-cache/dyld_shared_cache_x86_64h", g_root);
        if (access(tmp, R_OK) == 0) {
            snprintf(tmp, sizeof tmp, "%s/../dyld-cache", g_root);
            cachedir = realpath(tmp, cachedirbuf);
        }
    } else if (!strcmp(cachedir, "-")) {
        cachedir = NULL;
    } else {
        cachedir = realpath(cachedir, cachedirbuf);
        if (!cachedir) DIE("dossier du cache dyld introuvable\n");
    }
    if (!cryptex && !cachedir) LOG(0, "attention : ni cryptex OS monté (option -x) ni copie du cache (option -C)\n");
    static char sysbuf[4096];
    if (!sysvol) {
        /* Copie locale (RACINE/../system) en priorité, sinon volume monté. */
        snprintf(tmp, sizeof tmp, "%s/../system/System/Library/Frameworks/AppKit.framework", g_root);
        if (access(tmp, F_OK) == 0) {
            snprintf(tmp, sizeof tmp, "%s/../system", g_root);
            sysvol = realpath(tmp, sysbuf);
        }
        for (int v = 0; v < 16 && !sysvol; v++) {
            snprintf(tmp, sizeof tmp, "/mnt/macos/vol%d/root/System/Library/Frameworks/AppKit.framework", v);
            if (access(tmp, F_OK) == 0) {
                snprintf(sysbuf, sizeof sysbuf, "/mnt/macos/vol%d/root", v);
                sysvol = sysbuf;
            }
        }
    } else if (!strcmp(sysvol, "-")) {
        sysvol = NULL;
    }
    /* Volume Données de macOS (/private/etc...) : détecté si le volume Système l'est. */
    static char databuf[4096];
    const char *datavol = NULL;
    snprintf(tmp, sizeof tmp, "%s/../system-data/private/etc/passwd", g_root);
    if (sysvol && access(tmp, R_OK) == 0) {
        snprintf(tmp, sizeof tmp, "%s/../system-data", g_root);
        datavol = realpath(tmp, databuf);
    }
    for (int v = 0; sysvol && v < 16 && !datavol; v++) {
        snprintf(tmp, sizeof tmp, "/mnt/macos/vol%d/root/private/etc/passwd", v);
        if (access(tmp, R_OK) == 0) {
            snprintf(databuf, sizeof databuf, "/mnt/macos/vol%d/root", v);
            datavol = databuf;
        }
    }
    signal(SIGPIPE, SIG_IGN); /* un correspondant mort ne doit pas tuer ce processus */
    ecran_init(getenv("OPENMAC_ECRAN")); /* avant le chroot : fichier de l'hôte */
    sandbox_enter(g_root, cryptex, cachedir, sysvol, datavol);
dedans:
    g_root = "";
    if (workdir && chdir(workdir)) DIE("répertoire de travail %s introuvable\n", workdir);
    if (!cache) cache = "/System/Library/dyld/dyld_shared_cache_x86_64h";

    path_aliases_init();
    ipc_init();
    pont_init();
    creds_init(as_root);
    proc_publier(); /* fiche lue par proc_info des autres processus */
    launchd_declare_services();
    trap_install();

    struct dsc_info dsc;
    dsc_map(cache, &dsc);
    oslog_install();
    g_dsc_base = dsc.base;
    commpage_init();

    /* Pile principale + page de garde. */
    uint64_t stack_lo = STACK_TOP - STACK_SIZE;
    if (mmap((void *)stack_lo, STACK_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)stack_lo)
        DIE("pile impossible à allouer\n");
    g_usrstack = STACK_TOP;

    char exe_host[4096], dyld_host[4096];
    path_to_host(g_exe_path, exe_host, sizeof exe_host);
    struct macho_image exe, dyld;
    macho_load(exe_host, 0, &exe);
    ent_publier();
    LOG(1, "exécutable %s chargé à %#lx\n", g_exe_path, exe.mh);

    uint64_t entry;
    if (dyld_path) {
        path_to_host(dyld_path, dyld_host, sizeof dyld_host);
        macho_load(dyld_host, 0x7ff000000000ull, &dyld);
        entry = dyld.entry;
        LOG(1, "dyld (disque) chargé à %#lx, entrée %#lx\n", dyld.mh, entry);
    } else {
        if (!dsc.dyld_entry) DIE("pas de dyld dans le cache : utiliser -d\n");
        entry = dsc.dyld_entry;
        dyld_host[0] = 0;
        LOG(1, "utilisation du dyld du cache, entrée %#lx\n", entry);
    }

    /* --- chaînes de la pile initiale --- */
    struct stk k = {STACK_TOP, STACK_TOP - 16};
    int pargc = argc - i;
    if (pargc > 8000) DIE("trop d'arguments\n");
    static uint64_t argv_p[8192], envp_p[4096];
    uint64_t apple_p[16];
    int nenv = 0, napple = 0;
    for (int j = pargc - 1; j >= 0; j--) argv_p[j] = push_str(&k, argv[i + j]);

    char lang[64];
    snprintf(lang, sizeof lang, "LANG=%s", getenv("MAC_LANG") ? getenv("MAC_LANG") : "en_US.UTF-8"); /* tools/langue.sh */
    const char *base_env[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", getenv("OPENMAC_MAISON") ? "HOME=/Users/mac" : "HOME=/tmp", "TMPDIR=/tmp/",
                              "USER=mac", "SHELL=/bin/zsh", lang};
    if (g_enfant) {
        for (char **q = environ; *q && nenv < 4000; q++) if (!strncmp(*q, "M:", 2)) envp_p[nenv++] = push_str(&k, *q + 2);
    } else
    for (size_t j = 0; j < sizeof base_env / sizeof *base_env; j++) envp_p[nenv++] = push_str(&k, base_env[j]);
    const char *term = g_enfant ? NULL : getenv("TERM");
    char tb[256];
    if (term) { snprintf(tb, sizeof tb, "TERM=%s", term); envp_p[nenv++] = push_str(&k, tb); }
    /* variables données par runningboardd (tools/lanceur.py), une par ligne */
    const char *ea = g_enfant ? NULL : getenv("OPENMAC_ENV_APP");
    while (ea && *ea && nenv < 4000) {
        size_t l = strcspn(ea, "\n");
        char v[512];
        snprintf(v, sizeof v, "%.*s", (int)l, ea);
        if (strchr(v, '=')) envp_p[nenv++] = push_str(&k, v);
        ea += l + (ea[l] == '\n');
    }
    for (int j = 0; j < n_extra; j++) envp_p[nenv++] = push_str(&k, extra_env[j]);

    char buf[512];
    snprintf(buf, sizeof buf, "executable_path=%s", g_exe_path);
    apple_p[napple++] = push_str(&k, buf);
    snprintf(buf, sizeof buf, "ptr_munge=0x%lx", rnd64());
    apple_p[napple++] = push_str(&k, buf);
    snprintf(buf, sizeof buf, "main_stack=0x%llx,0x%llx,0x%llx,0x%x", STACK_TOP, STACK_SIZE, (unsigned long long)stack_lo, 0x1000);
    apple_p[napple++] = push_str(&k, buf);
    file_id(exe_host, buf, sizeof buf, "executable_file");
    apple_p[napple++] = push_str(&k, buf);
    if (dyld_host[0]) { file_id(dyld_host, buf, sizeof buf, "dyld_file"); apple_p[napple++] = push_str(&k, buf); }
    snprintf(buf, sizeof buf, "stack_guard=0x%lx", (unsigned long)(rnd64() & ~0xfful));
    apple_p[napple++] = push_str(&k, buf);
    snprintf(buf, sizeof buf, "malloc_entropy=0x%lx,0x%lx", rnd64(), rnd64());
    apple_p[napple++] = push_str(&k, buf);
    snprintf(buf, sizeof buf, "th_port=0x%x", PORT_THREAD);
    apple_p[napple++] = push_str(&k, buf);

    /* --- tableaux de pointeurs : mh, argc, argv, 0, envp, 0, apple, 0 --- */
    size_t nwords = 2 + pargc + 1 + nenv + 1 + napple + 1;
    uint64_t sp = (k.cur - nwords * 8) & ~15ull;
    uint64_t *w = (uint64_t *)sp;
    *w++ = exe.mh;
    *w++ = (uint64_t)pargc;
    for (int j = 0; j < pargc; j++) *w++ = argv_p[j];
    *w++ = 0;
    for (int j = 0; j < nenv; j++) *w++ = envp_p[j];
    *w++ = 0;
    for (int j = 0; j < napple; j++) *w++ = apple_p[j];
    *w++ = 0;

    /* Zone TSD provisoire dans %gs tant que libpthread n'a pas installé la sienne. */
    void *tsd = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    syscall(SYS_arch_prctl, ARCH_SET_GS, (uint64_t)tsd);

    if (getenv("OPENMAC_PAUSE") && strstr(argv[i], getenv("OPENMAC_PAUSE"))) sleep(6); /* le temps d'attacher gdb */
    LOG(1, "saut vers dyld %#lx (pile %#lx)\n", entry, sp);
    fflush(stderr);
    signals_thread_init();
    sud_enable();
    jump(entry, sp);
}
