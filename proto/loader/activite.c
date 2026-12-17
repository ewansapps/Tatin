/*
 * Activité du système et des programmes macOS, pour sysmond (Moniteur d'activité), top, ps… : charge des processeurs,
 * mémoire, liste des processus et leur consommation, lues dans /proc.
 *
 * Les totaux (processeurs, mémoire) sont ceux de l'ordinateur ; la liste ne contient que les programmes d'openmac,
 * reconnus à leur fiche /dev/shm/openmac.proc.<pid>. Structures : <sys/proc_info.h>, <sys/resource.h>,
 * <mach/processor_info.h> et <mach/vm_statistics.h> publics.
 */
#include "common.h"
#include "activite.h"
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

/* ---- programmes ---- */

struct conso {
    uint64_t user, sys;                 /* ns */
    uint64_t demarrage;                 /* ns depuis le démarrage de l'ordinateur */
    uint64_t virtuel, resident, empreinte, lus, ecrits, reveils, fautes_majeures, fautes;
    int fils, actifs, nice;
    bool mort;                          /* terminé, pas encore ramassé par son parent */
};

static uint64_t ligne(const char *texte, const char *cle)
{
    const char *p = strstr(texte, cle);
    return p ? strtoull(p + strlen(cle), NULL, 10) : 0;
}

static size_t lire(pid_t pid, const char *nom, char *b, size_t n)
{
    char f[64];
    snprintf(f, sizeof f, "/proc/%d/%s", pid, nom);
    FILE *i = fopen(f, "r");
    size_t k = i ? fread(b, 1, n - 1, i) : 0;
    if (i) fclose(i);
    b[k] = 0;
    return k;
}

/* Un démon passé par dispatch_main() n'a plus de fil principal : Linux ne rend alors ni sa mémoire ni sa ligne de
 * commande dans /proc/<pid>, mais bien dans le dossier d'un autre de ses fils. */
static size_t lire_vivant(pid_t pid, const char *nom, const char *temoin, char *b, size_t n)
{
    size_t k = lire(pid, nom, b, n);
    if (k && (!temoin || strstr(b, temoin))) return k;
    char f[64];
    snprintf(f, sizeof f, "/proc/%d/task", pid);
    DIR *d = opendir(f);
    for (struct dirent *e; d && (e = readdir(d));) {
        int t = atoi(e->d_name);
        if (t <= 0 || t == pid) continue;
        snprintf(f, sizeof f, "task/%d/%s", t, nom);
        k = lire(pid, f, b, n);
        if (k && (!temoin || strstr(b, temoin))) break;
    }
    if (d) closedir(d);
    return k;
}

static bool consommation(pid_t pid, struct conso *c)
{
    char b[4096];
    memset(c, 0, sizeof *c);
    if (!lire(pid, "stat", b, sizeof b)) return false;
    char *p = strrchr(b, ')'); /* le nom peut contenir des espaces et des parenthèses */
    if (!p) return false;
    char etat;
    unsigned long minflt, majflt, u, s, debut, vsize;
    long nice, fils;
    if (sscanf(p + 2, "%c %*d %*d %*d %*d %*d %*u %lu %*u %lu %*u %lu %lu %*d %*d %*d %ld %ld %*d %lu %lu", &etat, &minflt,
               &majflt, &u, &s, &nice, &fils, &debut, &vsize) != 9) return false;
    uint64_t tic = 1000000000ull / (uint64_t)sysconf(_SC_CLK_TCK);
    c->user = u * tic; c->sys = s * tic; c->demarrage = debut * tic;
    c->nice = (int)nice; c->fils = (int)fils; c->actifs = etat == 'R';
    c->mort = etat == 'Z' && fils <= 1; /* un démon dont seul le fil principal est fini a d'autres fils */
    c->virtuel = vsize; c->fautes = minflt + majflt; c->fautes_majeures = majflt;
    if (lire_vivant(pid, "status", "VmRSS:", b, sizeof b)) {
        if (!c->virtuel) c->virtuel = ligne(b, "VmSize:") * 1024;
        c->resident = ligne(b, "VmRSS:") * 1024;
        c->empreinte = (ligne(b, "RssAnon:") + ligne(b, "VmSwap:")) * 1024; /* ce que le programme ajoute vraiment */
        c->reveils = ligne(b, "\nvoluntary_ctxt_switches:");
    }
    if (lire(pid, "io", b, sizeof b)) { c->lus = ligne(b, "read_bytes: "); c->ecrits = ligne(b, "\nwrite_bytes: "); }
    return true;
}

int activite_pids(pid_t *v, int max) /* renvoie le nombre de programmes macOS, même au-delà de max */
{
    DIR *d = opendir("/dev/shm");
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d));) {
        int pid;
        if (sscanf(e->d_name, "openmac.proc.%d", &pid) != 1 || (kill(pid, 0) && errno != EPERM)) continue;
        struct conso c;
        if (!consommation(pid, &c) || c.mort) continue;
        if (n < max) v[n] = pid;
        n++;
    }
    if (d) closedir(d);
    return n;
}

/* struct proc_taskinfo (96 octets) */
bool activite_taskinfo(pid_t pid, uint8_t *o)
{
    struct conso c;
    if (!consommation(pid, &c)) return false;
    uint64_t v[6] = {c.virtuel, c.resident, c.user, c.sys, c.user, c.sys};
    int32_t w[12] = {1 /* POLICY_TIMESHARE */, (int32_t)c.fautes, (int32_t)c.fautes_majeures, 0, 0, 0, 0, 0, (int32_t)c.reveils,
                     c.fils, c.actifs, 31};
    memcpy(o, v, 48);
    memcpy(o + 48, w, 48);
    return true;
}

static void heure_demarrage(uint64_t depuis_boot, uint64_t tv[2])
{
    struct timespec rt, up;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_BOOTTIME, &up);
    int64_t t = ((int64_t)rt.tv_sec - up.tv_sec) * 1000000000 + rt.tv_nsec - up.tv_nsec + (int64_t)depuis_boot;
    tv[0] = (uint64_t)(t / 1000000000);
    tv[1] = (uint64_t)(t % 1000000000 / 1000);
}

/* fin de struct proc_bsdinfo (à partir de +116) : priorité et heure de lancement */
void activite_bsdinfo(pid_t pid, uint8_t *o)
{
    struct conso c;
    if (!consommation(pid, &c)) return;
    int32_t nice = c.nice;
    uint64_t tv[2];
    heure_demarrage(c.demarrage, tv);
    memcpy(o + 116, &nice, 4);
    memcpy(o + 120, tv, 16);
}

/* struct rusage_info_v0 à v6 ; taille selon la variante, 0 si inconnue */
size_t activite_rusage(pid_t pid, int variante, uint8_t *o)
{
    static const uint16_t tailles[] = {96, 144, 160, 232, 296, 304, 464};
    if (variante < 0 || variante > 6) return 0;
    struct conso c;
    if (!consommation(pid, &c)) return 0;
    uint64_t v[58] = {0};
    v[2] = c.user; v[3] = c.sys;
    v[4] = 0; v[5] = c.reveils;                      /* réveils : inactivité, interruptions */
    v[6] = c.fautes_majeures; v[7] = 0;
    v[8] = c.resident; v[9] = c.empreinte; v[10] = c.demarrage;
    v[18] = c.lus; v[19] = c.ecrits;                 /* v2 */
    v[20] = c.user + c.sys;                          /* v3 : temps par QoS, tout en « défaut » */
    v[29] = c.ecrits; v[30] = c.empreinte; v[35] = c.empreinte; /* v4 : écritures, empreintes maximales */
    uint8_t *uuid = (uint8_t *)v;
    memcpy(uuid, &pid, sizeof pid);
    memcpy(o, v, tailles[variante]);
    return tailles[variante];
}

/* ---- ordinateur ---- */

/* PROCESSOR_CPU_LOAD_INFO : user, system, idle, nice par processeur, en centièmes de seconde */
int activite_cpus(uint32_t (*v)[4], int max)
{
    FILE *f = fopen("/proc/stat", "r");
    char l[512];
    int n = 0;
    while (f && fgets(l, sizeof l, f)) {
        int i;
        unsigned long long u = 0, ni = 0, sy = 0, id = 0, io = 0, irq = 0, soft = 0;
        if (sscanf(l, "cpu%d %llu %llu %llu %llu %llu %llu %llu", &i, &u, &ni, &sy, &id, &io, &irq, &soft) < 5 || n >= max) continue;
        v[n][0] = (uint32_t)u; v[n][1] = (uint32_t)(sy + irq + soft); v[n][2] = (uint32_t)(id + io); v[n][3] = (uint32_t)ni;
        n++;
    }
    if (f) fclose(f);
    return n;
}

/* struct vm_statistics64 (152 octets) : pages de 4 Kio */
void activite_memoire(uint32_t o[38])
{
    char b[8192] = "";
    FILE *f = fopen("/proc/meminfo", "r");
    size_t k = f ? fread(b, 1, sizeof b - 1, f) : 0;
    if (f) fclose(f);
    b[k] = 0;
    uint64_t total = ligne(b, "MemTotal:"), libre = ligne(b, "MemFree:"), anon = ligne(b, "\nAnonPages:"), shmem = ligne(b, "\nShmem:"),
             cache = ligne(b, "\nCached:") + ligne(b, "\nBuffers:"), actif = ligne(b, "\nActive:"), inactif = ligne(b, "\nInactive:"),
             recup = ligne(b, "\nSReclaimable:"), zram = ligne(b, "\nZswap:");
    /* macOS : « mémoire des apps » = pages anonymes, « fichiers en cache » = pages de fichiers, « résidente » = le reste.
     * La mémoire partagée (nos surfaces) compte avec les applications, comme sous macOS. */
    uint64_t interne = anon + shmem, externe = (cache > shmem ? cache - shmem : 0) + recup;
    uint64_t cablee = total > libre + interne + externe ? total - libre - interne - externe : 0;
    memset(o, 0, 152);
    o[0] = (uint32_t)(libre / 4); o[1] = (uint32_t)(actif / 4); o[2] = (uint32_t)(inactif / 4); o[3] = (uint32_t)(cablee / 4);
    o[32] = (uint32_t)(zram / 4);       /* compressor_page_count */
    o[34] = (uint32_t)(externe / 4);    /* external_page_count */
    o[35] = (uint32_t)(interne / 4);    /* internal_page_count */
    char s[8192] = "";
    f = fopen("/proc/vmstat", "r");
    k = f ? fread(s, 1, sizeof s - 1, f) : 0;
    if (f) fclose(f);
    s[k] = 0;
    uint64_t v[4] = {ligne(s, "\npgpgin ") / 4, ligne(s, "\npgpgout ") / 4, ligne(s, "\npswpin "), ligne(s, "\npswpout ")};
    memcpy(o + 8, v, 16);               /* pageins, pageouts */
    memcpy(o + 28, v + 2, 16);          /* swapins, swapouts */
}

/* vm.swapusage : struct xsw_usage {u64 total, libre, utilisé ; u32 page ; bool chiffré} (32 octets) */
void activite_swap(uint8_t o[32])
{
    struct sysinfo i;
    memset(o, 0, 32);
    if (sysinfo(&i)) return;
    uint64_t v[3] = {(uint64_t)i.totalswap * i.mem_unit, (uint64_t)i.freeswap * i.mem_unit, 0};
    v[2] = v[0] - v[1];
    uint32_t page = 4096;
    memcpy(o, v, 24);
    memcpy(o + 24, &page, 4);
}

uint32_t activite_memoire_libre(void)
{
    char b[2048] = "";
    FILE *f = fopen("/proc/meminfo", "r");
    size_t k = f ? fread(b, 1, sizeof b - 1, f) : 0;
    if (f) fclose(f);
    b[k] = 0;
    uint64_t t = ligne(b, "MemTotal:");
    return t ? (uint32_t)(ligne(b, "\nMemAvailable:") * 100 / t) : 50;
}

/* fils d'exécution et nombre de programmes macOS */
int activite_fils(int *taches)
{
    pid_t v[2048];
    int n = activite_pids(v, 2048), t = 0;
    if (n > 2048) n = 2048;
    struct conso c;
    for (int i = 0; i < n; i++) if (consommation(v[i], &c)) t += c.fils;
    *taches = n;
    return t;
}

/* struct task_power_info_v2 de ce processus : temps utilisateur et système, réveils ; carte graphique inconnue */
void activite_energie(uint64_t v[12])
{
    struct conso c;
    memset(v, 0, 96);
    if (!consommation(getpid(), &c)) return;
    v[0] = c.user; v[1] = c.sys; v[2] = c.reveils; v[10] = c.user + c.sys;
}

/* kern.procargs2 : argc, chemin du programme, remplissage, arguments ; sans les variables d'environnement. Les arguments
 * sont ceux qui suivent le programme macOS dans la ligne de commande du chargeur. */
size_t activite_args(pid_t pid, uint8_t *o, size_t cap)
{
    struct procfiche p;
    if (!proc_fiche(pid, &p)) return 0;
    static __thread char b[65536];
    size_t n = lire_vivant((pid_t)p.pid, "cmdline", NULL, b, sizeof b), l = strlen(p.path) + 1, d = (4 + l + 7) & ~(size_t)7;
    if (cap < d + l) return 0;
    memset(o, 0, d);
    memcpy(o + 4, p.path, l);
    memcpy(o + d, p.path, l); /* argv[0] */
    size_t t = d + l;
    int32_t argc = 1;
    bool vu = false;
    for (char *a = b; a < b + n; a += strlen(a) + 1) {
        size_t k = strlen(a) + 1;
        if (!vu) { vu = !strcmp(a, p.path); continue; }
        if (t + k > cap) break;
        memcpy(o + t, a, k);
        t += k;
        argc++;
    }
    memcpy(o, &argc, 4);
    return t;
}

/* lectures et écritures de tous les disques : {opérations lues, octets lus, opérations écrites, octets écrits} */
void activite_disques(uint64_t v[4])
{
    memset(v, 0, 32);
    FILE *f = fopen("/proc/diskstats", "r");
    char l[512], nom[64];
    while (f && fgets(l, sizeof l, f)) {
        unsigned long long r, rs, w, ws;
        if (sscanf(l, "%*d %*d %63s %llu %*u %llu %*u %llu %*u %llu", nom, &r, &rs, &w, &ws) != 5) continue;
        int a, b, n = 0;
        bool entier = (sscanf(nom, "nvme%dn%d%n", &a, &b, &n) == 2 || sscanf(nom, "mmcblk%d%n", &a, &n) == 1 ||
                       sscanf(nom, "sd%*[a-z]%n", &n) == 0 || sscanf(nom, "vd%*[a-z]%n", &n) == 0) && n && !nom[n];
        if (!entier) continue; /* partitions, zram, chiffrement : déjà comptés ou sans disque */
        v[0] += r; v[1] += rs * 512; v[2] += w; v[3] += ws * 512;
    }
    if (f) fclose(f);
}

/* compteurs d'une carte réseau : {paquets reçus, octets reçus, paquets envoyés, octets envoyés} ; seulement les vraies
 * cartes : ponts, conteneurs et VPN compteraient deux fois le même trafic */
void activite_reseau(const char *carte, uint64_t v[4])
{
    memset(v, 0, 32);
    if (strncmp(carte, "en", 2) && strncmp(carte, "eth", 3) && strncmp(carte, "wl", 2) && strncmp(carte, "ww", 2) && strncmp(carte, "usb", 3)) return;
    FILE *f = fopen("/proc/self/net/dev", "r");
    char l[512];
    while (f && fgets(l, sizeof l, f)) {
        char *p = l + strspn(l, " "), *d = strchr(p, ':');
        if (!d) continue;
        *d = 0;
        unsigned long long ro, rp, eo, ep;
        if (strcmp(p, carte) || sscanf(d + 1, "%llu %llu %*u %*u %*u %*u %*u %*u %llu %llu", &ro, &rp, &eo, &ep) != 4) continue;
        v[0] = rp; v[1] = ro; v[2] = ep; v[3] = eo;
        break;
    }
    if (f) fclose(f);
}

/* struct mach_task_basic_info de ce processus */
void activite_tache(int32_t o[12])
{
    struct conso c;
    memset(o, 0, 48);
    if (!consommation(getpid(), &c)) return;
    uint64_t v[3] = {c.virtuel, c.resident, c.resident};
    int32_t t[4] = {(int32_t)(c.user / 1000000000), (int32_t)(c.user % 1000000000 / 1000), (int32_t)(c.sys / 1000000000),
                    (int32_t)(c.sys % 1000000000 / 1000)};
    memcpy(o, v, 24);
    memcpy(o + 6, t, 16);
    o[10] = 1; /* POLICY_TIMESHARE */
}

/* struct task_vm_info de ce processus (mach/task_info.h) : tailles ; le reste à zéro */
void activite_vm(int32_t o[128])
{
    struct conso c;
    memset(o, 0, 512);
    if (!consommation(getpid(), &c)) return;
    uint64_t *q = (uint64_t *)o;
    q[0] = c.virtuel;
    o[3] = 4096;                                  /* page_size */
    q[2] = q[3] = c.resident;
    q[6] = q[7] = c.empreinte;                    /* internal : mémoire propre */
    q[8] = q[9] = c.resident > c.empreinte ? c.resident - c.empreinte : 0; /* external */
    q[18] = c.empreinte;                          /* phys_footprint */
}
