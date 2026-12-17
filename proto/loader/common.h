/*
 * openmac-loader : exécute des binaires macOS x86_64 (et le vrai dyld /
 * dyld shared cache d'Apple) sur Linux, en interceptant les appels système
 * XNU grâce au Syscall User Dispatch de Linux.
 */
#pragma once
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/types.h>

/* ---- journalisation ---------------------------------------------------- */
extern int g_verbose;
extern __thread uint32_t t_thread_port;
void log_apple_backtrace(const char *why);
uint64_t call_apple(uint64_t fn, uint64_t a0, uint64_t a1); /* 0 = erreurs, 1 = appels non gérés, 2 = tous les appels */
/* Au niveau 1, un même message n'est plus écrit qu'une fois sur 1000 après 3000 fois : les journaux sont en mémoire
 * vive (/tmp) et grossiraient de plusieurs Go par heure. Niveau 2 (VERBOSITE=2) : tout est écrit. */
#define LOG(lvl, ...) do { static unsigned vus_; unsigned n_; if (g_verbose >= (lvl) && ((lvl) != 1 || g_verbose > 1 || \
    (n_ = __atomic_fetch_add(&vus_, 1, __ATOMIC_RELAXED)) < 3000 || n_ % 1000 == 0)) { \
    fprintf(stderr, "[openmac %x] ", t_thread_port); fprintf(stderr, __VA_ARGS__); } } while (0)
#define DIE(...) do { fprintf(stderr, "[openmac] FATAL: " __VA_ARGS__); _exit(127); } while (0)

/* ---- configuration globale --------------------------------------------- */
extern const char *g_root;        /* racine du système de fichiers macOS émulé */
extern char g_exe_path[1024];     /* chemin macOS de l'exécutable principal */

/* ---- dyld shared cache (dsc.c) ------------------------------------------ */
struct dsc_info {
    uint64_t base;          /* adresse de la région partagée (non décalée) */
    uint64_t dyld_mh;       /* en-tête Mach-O de dyld dans le cache, 0 si absent */
    uint64_t dyld_entry;    /* point d'entrée de dyld dans le cache */
};
void dsc_map(const char *main_cache_path, struct dsc_info *out);

/* ---- Mach-O (macho.c) ---------------------------------------------------- */
struct macho_image {
    uint64_t mh;            /* adresse de l'en-tête Mach-O en mémoire */
    uint64_t slide;
    uint64_t entry;         /* LC_UNIXTHREAD rip (dyld) ou 0 */
    bool     is_dylinker;
};
void macho_load(const char *host_path, uint64_t slide, struct macho_image *out);
extern uint8_t *g_ent_xml, *g_ent_der;
extern uint32_t g_ent_xml_len, g_ent_der_len;
extern uint8_t *g_cs_id, *g_cs_team, *g_cdhash; /* identité et équipe (au format de csops), empreinte (20 octets) */
extern uint32_t g_cs_id_len, g_cs_team_len, g_cdhash_len;
void sha256(const void *data, size_t n, uint8_t out[32]);

/* ---- isolement (sandbox.c) ---- */
void sandbox_enter(const char *root, const char *cryptex_host, const char *dyld_cache_host, const char *system_host,
                   const char *data_host);

/* ---- commpage (commpage.c) ---------------------------------------------- */
void commpage_init(void);

/* ---- interception (trap.c) ---------------------------------------------- */
extern __thread volatile char g_sud_selector;
/* Port Mach du thread courant (thread_self_trap). */
extern __thread uint32_t t_thread_port;
void log_apple_backtrace(const char *why);
uint64_t call_apple(uint64_t fn, uint64_t a0, uint64_t a1);
void thread_altstack(void);
void trap_install(void);
void sud_enable(void);
void block_apple(void);
void allow_host(void);

/* Arguments et résultat d'un appel système émulé. */
struct sc {
    uint64_t a[8];          /* arguments (6 en registres + pile) */
    int64_t  rv;            /* valeur de retour principale (rax) */
    int64_t  rv2;           /* seconde valeur (rdx) pour certains appels BSD */
    int      err;           /* errno Darwin, 0 si succès */
    bool     set_rdx;
};

/* ---- émulation (bsd.c, mach.c) ------------------------------------------ */
void bsd_syscall(int num, struct sc *s);
int64_t mach_trap(int num, struct sc *s);
int64_t mdep_call(int num, struct sc *s);

/* ---- traductions (xlate.c) ---------------------------------------------- */
int errno_to_darwin(int linux_errno);
int oflags_to_linux(int darwin_flags);
int oflags_to_darwin(int linux_flags);
/* Traduit un chemin macOS en chemin hôte. Renvoie buf. */
const char *path_to_host(const char *mac_path, char *buf, size_t len);
bool nom_cache(const char *name);
/* Fait l'inverse si possible (pour F_GETPATH, readlink...). */
const char *path_to_mac(const char *host_path, char *buf, size_t len);
int atfd_to_linux(int dfd);
void path_aliases_init(void);
/* Correspondance inode -> chemin macOS, pour fsgetpath(). */
void fsid_register(uint64_t ino, const char *mac_path);
const char *fsid_lookup(uint64_t ino);
void fsid_seen(uint64_t ino, const char *mac_path);
struct stat;
int64_t vm_alloc(uint64_t *addrp, uint64_t size, uint64_t mask, uint64_t flags, int prot);
uint64_t mac_ino(const struct stat *st);
uint64_t mac_ino2(uint64_t dev, uint64_t ino);
uint32_t mac_flags(int fd, const char *path);

/* ---- ports Mach (mach.c) ------------------------------------------------- */
#define PORT_TASK   0x103u
#define PORT_HOST   0x203u
#define PORT_THREAD 0x307u
#define CPU_TYPE_X86_64_VAL 0x01000007
/* mig.c : réponses du « noyau » aux messages MIG */
/* threads.c */
void bsdthread_register(struct sc *s);
void bsdthread_create(struct sc *s);
void bsdthread_terminate(struct sc *s);
void workq_kernreturn(struct sc *s);
/* sema.c */
uint32_t sema_create(int32_t value);
int sema_destroy(uint32_t port);
bool sema_export(uint32_t port, char shm[48]);
bool sema_import(uint32_t port, const char shm[48]);
int64_t sema_trap(int num, struct sc *s);
int semwait_signal(struct sc *s);
void psynch_syscall(int num, struct sc *s);
void creds_init(bool as_root);
void creds_export(char *out, size_t len); /* « OPENMAC_CREDS=… » pour execve */
/* proc.c : processus, signaux, terminaux */
extern bool g_enfant;
void proc_self_open(void);
bool proc_syscall(int num, struct sc *s);
void proc_sigmask(struct sc *s, void *uc);
void signal_return(void *uc);
void signals_flush(void *uc, uint64_t nr, int err);
void signals_thread_init(void);
bool tty_ioctl(int fd, uint32_t req, void *arg, struct sc *s);
void ipc_after_fork(void);
void pont_after_fork(void);
void proc_publier(void);
void ent_publier(void);
/* Un seul volume vu de macOS (« / », disk1s1) : même numéro de périphérique
 * pour tous les fichiers (stat, getattrlist) et le même fsid (statfs). */
#define VOL_DEV 0x01000012
void oslog_install(void);
#include <signal.h>
void trap_fault(int sig, siginfo_t *si, void *ucv);
bool creds_syscall(int num, struct sc *s);
struct procfiche { char path[1024]; uint32_t uid, euid, gid, egid, ppid, pid; };
bool proc_fiche(pid_t pid, struct procfiche *p); /* bsd.c : fiche publiée d'un processus openmac */
/* net.c */
bool net_syscall(int num, struct sc *s);
bool net_ioctl(int fd, uint32_t req, void *arg, struct sc *s);
bool net_sysctl(const int *mib, unsigned n, struct sc *s);
bool net_sans_sigpipe(int fd);
void net_ferme(int fd);
bool net_tentee(int fd);       /* connect() déjà appelé */
int net_erreur(int fd, bool prendre); /* so_error (errno Darwin), gardée jusqu'à sa lecture par le programme */
struct sockaddr_storage;
int adr_lin(const uint8_t *d, uint32_t dl, struct sockaddr_storage *o, unsigned *ol);          /* adresse Darwin -> Linux */
void adr_mac(const struct sockaddr_storage *l, unsigned ll, uint8_t *d, uint32_t *dl);         /* Linux -> Darwin */
const char *nom_if(const char *n, bool vers_mac);  /* eno1 <-> en0 */
int net_type_if(const char *nom_linux);            /* 1 boucle, 2 filaire, 3 Wi-Fi */
/* necp.c */
bool necp_syscall(int num, struct sc *s);
int necp_lie(int fd, const uint8_t *id);
void necp_connecte(int fd);
uint32_t net_carte_de(int fd);                     /* index de la carte qui porte cette connexion */
void necp_ferme(int fd);
uint32_t cred_uid(void), cred_euid(void), cred_gid(void), cred_egid(void);


/* eventlink.c */
bool eventlink_create(uint32_t out[2]);
bool eventlink_export(uint32_t port, char shm[48], uint64_t *end);
bool eventlink_import(uint32_t port, const char shm[48], uint64_t end);
int eventlink_destroy(uint32_t port);
uint64_t eventlink_signal(uint32_t port, uint64_t n);
uint64_t eventlink_wait_until(uint32_t port, uint64_t count, uint64_t option, uint64_t clock, uint64_t deadline);
uint64_t eventlink_signal_wait_until(uint32_t port, uint64_t count, uint64_t n, uint64_t option, uint64_t clock, uint64_t deadline);
uint64_t tranche_x86(int fd); /* macho.c : décalage du code x86_64 dans un fichier Mach-O, -1 si absent */
