/*
 * Mini serveur de messages Mach : répond aux requêtes MIG adressées au
 * « noyau » (ports de tâche, d'hôte, de thread) en écrivant la réponse dans
 * le tampon de réception, comme mach_msg() le ferait.
 *
 * Formats : en-têtes publics <mach/message.h>, <mach/ndr.h>,
 * <mach/host_info.h> et définitions MIG publiques (mach_host.defs : la
 * routine host_info porte le numéro 200, sa réponse 300).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include "common.h"
#include "activite.h"
#ifndef KERN_RESOURCE_SHORTAGE
#define KERN_RESOURCE_SHORTAGE 6
#endif
#include <sys/uio.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include "ipc.h"
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#define MACH_MSG_SUCCESS 0
#define MACH_SEND_INVALID_DEST 0x10000003
#define MACH_RCV_TOO_LARGE 0x10004004
#define KERN_INVALID_ARGUMENT 4
#define MIG_BAD_ID (-303)

struct msg_header {
    uint32_t bits, size, remote, local, voucher;
    int32_t id;
};
struct ndr { uint8_t b[8]; };
static const struct ndr ndr_record = {{0, 0, 0, 0, 1, 0, 0, 0}}; /* little-endian, ASCII, IEEE */

/* Prépare l'en-tête d'une réponse à `req` dans `out`. */
static void *reply_begin(const struct msg_header *req, void *out, uint32_t body_size)
{
    struct msg_header h = {
        .bits = 0x12u << 8, /* port local : droit « send-once » reçu */
        .size = (uint32_t)sizeof h + body_size,
        .remote = 0,
        .local = req->local,
        .voucher = 0,
        .id = req->id + 100,
    };
    memcpy(out, &h, sizeof h);
    return (uint8_t *)out + sizeof h;
}

static uint32_t reply_error(const struct msg_header *req, void *out, int32_t code)
{
    uint8_t *b = reply_begin(req, out, 12);
    memcpy(b, &ndr_record, 8);
    memcpy(b + 8, &code, 4);
    return sizeof(struct msg_header) + 12;
}

/* Réponse « complexe » ne contenant qu'un droit d'envoi sur un port
 * (mach_msg_body_t + mach_msg_port_descriptor_t), forme MIG des routines
 * qui renvoient un port. */
static uint32_t reply_port(const struct msg_header *req, void *out, uint32_t port)
{
    uint8_t *b = reply_begin(req, out, 16);
    ((struct msg_header *)out)->bits |= 0x80000000u; /* MACH_MSGH_BITS_COMPLEX */
    uint32_t count = 1, name = port, pad1 = 0;
    uint16_t pad2 = 0;
    uint8_t disposition = 17, type = 0; /* MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_PORT_DESCRIPTOR */
    memcpy(b, &count, 4);
    memcpy(b + 4, &name, 4);
    memcpy(b + 8, &pad1, 4);
    memcpy(b + 12, &pad2, 2);
    b[14] = disposition;
    b[15] = type;
    return sizeof(struct msg_header) + 16;
}

/* Entrées mémoire (mach_make_memory_entry) : zone [addr, addr+size) d'un
 * port. Projetées par mach_vm_map : alias réel (mremap) si la zone est une
 * projection partagée (memfd, MAP_SHARED), sinon la même adresse. */
static struct {
    uint32_t port;
    uint64_t addr, size;
    char shm[48];  /* partage entre processus : fichier de /dev/shm (vide sinon) */
    uint64_t off;  /* décalage de la zone dans ce fichier */
} mem_entries[8192]; /* port 0 : case libre */
static int n_mem_entries;
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

static int mem_slot_locked(void)
{
    for (int i = 0; i < n_mem_entries; i++)
        if (!mem_entries[i].port) return i;
    return n_mem_entries < (int)(sizeof mem_entries / sizeof mem_entries[0]) ? n_mem_entries++ : -1;
}

static uint32_t mem_entry_new(uint64_t addr, uint64_t size)
{
    uint32_t port = ipc_kobject_new(KOBJ_MEMENTRY);
    pthread_mutex_lock(&mem_lock);
    int i = mem_slot_locked();
    if (i >= 0) {
        memset(&mem_entries[i], 0, sizeof mem_entries[i]);
        mem_entries[i].addr = addr;
        mem_entries[i].size = size;
        mem_entries[i].port = port;
    } else LOG(0, "table des entrées mémoire pleine\n");
    pthread_mutex_unlock(&mem_lock);
    return port;
}

/* dernier droit sur l'entrée libéré (ipc.c) */
void mig_mem_entry_free(uint32_t port)
{
    pthread_mutex_lock(&mem_lock);
    for (int i = 0; i < n_mem_entries; i++)
        if (mem_entries[i].port == port) mem_entries[i].port = 0;
    pthread_mutex_unlock(&mem_lock);
}

/* [start, end) est-il déjà la projection partagée d'un de nos fichiers
 * (entrée précédente sur la même image) ? */
static bool shm_of_range(uint64_t start, uint64_t end, char name[48], uint64_t *off)
{
    FILE *f = fopen("/proc/thread-self/maps", "re");
    char line[512];
    bool ok = false;
    while (f && !ok && fgets(line, sizeof line, f)) {
        unsigned long a, b, o;
        char perm[8], path[256] = "";
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %255[^\n]", &a, &b, perm, &o, path) < 4) continue;
        if (a > start) break;
        char *n = strstr(path, "/openmac.");
        if (b < end || perm[3] != 's' || !n || strstr(path, "(deleted)") || strlen(n + 1) >= 48) continue;
        snprintf(name, 48, "%s", n + 1);
        *off = o + (start - a);
        ok = true;
    }
    if (f) fclose(f);
    return ok;
}

/* mach_vm_remap sans copie : dst devient un second accès à la MÊME mémoire
 * que [src, src+len) (AttributeGraph agrandit ainsi ses tables). Une zone
 * privée devient d'abord, sur place, une projection partagée d'un memfd ;
 * une zone déjà partagée est dupliquée par mremap. */
static bool remap_alias(uint64_t src, uint64_t dst, uint64_t len)
{
    struct { uint64_t lo, hi; bool shared; } v[64];
    int n = 0;
    uint64_t pos = src, end = src + len;
    FILE *f = fopen("/proc/thread-self/maps", "re");
    char line[512];
    while (f && pos < end && n < 64 && fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        char perm[8];
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) != 3 || hi <= pos) continue;
        if (lo > pos || perm[0] != 'r' || perm[1] != 'w' || perm[2] == 'x') break;
        v[n].lo = pos;
        v[n].hi = hi < end ? hi : end;
        v[n].shared = perm[3] == 's';
        pos = v[n++].hi;
    }
    if (f) fclose(f);
    if (pos < end) return false;
    for (int i = 0; i < n; i++) {
        uint64_t l = v[i].hi - v[i].lo, d = dst + (v[i].lo - src);
        if (!v[i].shared) {
            int fd = memfd_create("openmac-alias", MFD_CLOEXEC);
            bool ok = fd >= 0 && ftruncate(fd, (off_t)l) == 0 &&
                      pwrite(fd, (const void *)v[i].lo, l, 0) == (ssize_t)l &&
                      mmap((void *)v[i].lo, l, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
            if (fd >= 0) close(fd);
            if (!ok) return false;
        }
        if (mremap((void *)v[i].lo, 0, l, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)d) == MAP_FAILED) return false;
    }
    return true;
}

/* Fichiers de partage créés par ce processus : supprimés quand il ne les
 * projette plus depuis quelques secondes (les récepteurs les ont alors
 * projetés, ce qui suffit à garder la mémoire). */
static struct { char name[48]; time_t seen; } shm_files[4096];
static int n_shm_files;
static void shm_collect(void)
{
    static time_t last;
    time_t now = time(NULL);
    if (now == last) return;
    last = now;
    char *maps = NULL;
    size_t cap = 0;
    FILE *f = fopen("/proc/thread-self/maps", "re");
    if (!f) return;
    if (getdelim(&maps, &cap, 0, f) > 0)
        for (int i = 0; i < n_shm_files; i++) {
            bool vu = strstr(maps, shm_files[i].name) != NULL;
            for (int k = 0; !vu && k < n_mem_entries; k++) /* entrée encore nommée ici */
                vu = mem_entries[k].port && !strcmp(mem_entries[k].shm, shm_files[i].name);
            if (vu) { shm_files[i].seen = now; continue; }
            if (now - shm_files[i].seen < 5) continue;
            char path[80];
            snprintf(path, sizeof path, "/dev/shm/%s", shm_files[i].name);
            unlink(path);
            shm_files[i--] = shm_files[--n_shm_files];
        }
    free(maps);
    fclose(f);
}

static int mem_entry_find(uint32_t port)
{
    if (!port) return -1; /* 0 marque une case libre */
    for (int i = 0; i < n_mem_entries; i++)
        if (mem_entries[i].port == port) return i;
    return -1;
}

/* Entrée mémoire envoyée à un autre processus (ipc.c, pont) : la zone
 * devient une projection partagée d'un fichier de /dev/shm (contenu copié,
 * puis fichier projeté à la même adresse), dont le nom voyage avec le droit. */
bool mig_mem_entry_export(uint32_t port, char name[48], uint64_t *size, uint64_t *off)
{
    pthread_mutex_lock(&mem_lock);
    int i = mem_entry_find(port);
    bool ok = false;
    if (i >= 0 && mem_entries[i].shm[0]) {
        ok = true;
    } else if (i >= 0 && mem_entries[i].addr) {
        uint64_t start = mem_entries[i].addr & ~4095ull;
        uint64_t end = (mem_entries[i].addr + mem_entries[i].size + 4095) & ~4095ull;
        char path[80];
        uint64_t foff;
        shm_collect();
        if (shm_of_range(start, end, mem_entries[i].shm, &foff)) {
            mem_entries[i].off = foff + (mem_entries[i].addr - start);
            memcpy(name, mem_entries[i].shm, 48);
            *size = mem_entries[i].size;
            *off = mem_entries[i].off;
            pthread_mutex_unlock(&mem_lock);
            return true;
        }
        static unsigned serial;
        snprintf(mem_entries[i].shm, sizeof mem_entries[i].shm, "openmac.mem.%d.%u.", getpid(), ++serial);
        if (n_shm_files < (int)(sizeof shm_files / sizeof shm_files[0])) {
            memcpy(shm_files[n_shm_files].name, mem_entries[i].shm, 48);
            shm_files[n_shm_files++].seen = time(NULL);
        }
        snprintf(path, sizeof path, "/dev/shm/%s", mem_entries[i].shm);
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0 && ftruncate(fd, (off_t)(end - start)) == 0 &&
            pwrite(fd, (const void *)start, end - start, 0) == (ssize_t)(end - start) &&
            mmap((void *)start, end - start, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED) {
            mem_entries[i].off = mem_entries[i].addr - start;
            ok = true;
            LOG(1, "entrée mémoire %#x partagée : %#lx (%lu octets) -> /dev/shm/%s\n", port, mem_entries[i].addr,
                mem_entries[i].size, mem_entries[i].shm);
        } else {
            LOG(0, "entrée mémoire %#x : partage impossible\n", port);
            mem_entries[i].shm[0] = 0;
        }
        if (fd >= 0) close(fd);
    }
    if (ok) {
        memcpy(name, mem_entries[i].shm, 48);
        *size = mem_entries[i].size;
        *off = mem_entries[i].off;
    }
    pthread_mutex_unlock(&mem_lock);
    return ok;
}

/* Entrée mémoire reçue d'un autre processus : port déjà créé par ipc.c. */
void mig_mem_entry_import(uint32_t port, const char name[48], uint64_t size, uint64_t off)
{
    pthread_mutex_lock(&mem_lock);
    int i = mem_slot_locked();
    if (i >= 0) {
        mem_entries[i].port = port;
        mem_entries[i].addr = 0;
        mem_entries[i].size = size;
        memcpy(mem_entries[i].shm, name, 48);
        mem_entries[i].shm[47] = 0;
        mem_entries[i].off = off;
    }
    pthread_mutex_unlock(&mem_lock);
}

/* Réponse des routines « *_info » : (RetCode, count, data[count]). */
static uint32_t reply_info(const struct msg_header *req, void *out, const int32_t *data, int32_t n, int32_t max)
{
    if (n > max) n = max;
    uint8_t *b = reply_begin(req, out, 16 + 4 * n);
    int32_t ret = 0;
    memcpy(b, &ndr_record, 8);
    memcpy(b + 8, &ret, 4);
    memcpy(b + 12, &n, 4);
    memcpy(b + 16, data, 4 * n);
    return sizeof(struct msg_header) + 16 + 4 * n;
}

/* task_info(task, flavor, count) */
static uint32_t task_info(const struct msg_header *req, void *out)
{
    const int32_t *args = (const int32_t *)((const uint8_t *)req + sizeof *req + 8);
    int32_t flavor = args[0], max = args[1];
    int32_t data[128] = {0};
    int32_t n;
    switch (flavor) {
    case 15: /* TASK_AUDIT_TOKEN : auid, euid, egid, ruid, rgid, pid, asid, pidversion */
        data[0] = (int32_t)getuid(); data[1] = (int32_t)geteuid(); data[2] = (int32_t)getegid();
        data[3] = (int32_t)getuid(); data[4] = (int32_t)getgid(); data[5] = getpid();
        data[6] = 100000; data[7] = 1; /* asid, pidversion */
        n = 8;
        break;
    case 13: /* TASK_SECURITY_TOKEN : uid, gid */
        data[0] = (int32_t)geteuid(); data[1] = (int32_t)getegid();
        n = 2;
        break;
    case 17: n = 5; break;  /* TASK_DYLD_INFO : rien d'enregistré */
    case 20: activite_tache(data); n = 12; break; /* MACH_TASK_BASIC_INFO */
    case 22: case 23: activite_vm(data); n = max < 128 ? max : 128; break; /* TASK_VM_INFO(_PURGEABLE) */
    case 25: n = 8; break; /* TASK_WAIT_STATE_INFO : attentes imposées par l'ordonnanceur, aucune */
    case 26: activite_energie((uint64_t *)data); n = 24; break; /* TASK_POWER_INFO_V2 */
    case 28: data[0] = 0x3; n = 1; break; /* TASK_FLAGS_INFO : processus et données 64 bits */
    default:
        LOG(1, "task_info : variante %d non gérée\n", flavor);
        return reply_error(req, out, KERN_INVALID_ARGUMENT);
    }
    return reply_info(req, out, data, n, max);
}

/* host_info(host, flavor, count) -> (RetCode, count, data[count]) */
static uint32_t host_info(const struct msg_header *req, void *out)
{
    const int32_t *args = (const int32_t *)((const uint8_t *)req + sizeof *req + 8);
    int32_t flavor = args[0], max = args[1];
    int32_t data[16] = {0};
    int32_t n;
    int ncpu = get_nprocs();
    switch (flavor) {
    case 1: { /* HOST_BASIC_INFO */
        uint64_t mem = (uint64_t)get_phys_pages() * (uint64_t)sysconf(_SC_PAGESIZE);
        data[0] = ncpu; data[1] = ncpu;
        data[2] = (int32_t)(mem > 0x80000000ull ? 0x80000000u : mem);
        data[3] = CPU_TYPE_X86_64_VAL;
        data[4] = 8; /* CPU_SUBTYPE_X86_64_H : Haswell et plus récents */
        data[5] = 1; /* thread type */
        data[6] = ncpu; data[7] = ncpu; data[8] = ncpu; data[9] = ncpu;
        memcpy(&data[10], &mem, 8);
        n = 12;
        break;
    }
    case 12: /* HOST_PREFERRED_USER_ARCH : type et sous-type */
        data[0] = CPU_TYPE_X86_64_VAL;
        data[1] = 8;
        n = 2;
        break;
    case 3: /* HOST_SCHED_INFO : délai et quantum minimaux (ms) */
        data[0] = 10; data[1] = 10;
        n = 2;
        break;
    case 5: /* HOST_PRIORITY_INFO : niveaux de priorité du planificateur Mach */
        data[0] = 80; /* noyau */
        data[1] = 80; /* système */
        data[2] = 64; /* serveurs */
        data[3] = 31; /* utilisateur (BASEPRI_DEFAULT) */
        data[4] = 0;  /* dépression */
        data[5] = 0;  /* inactif */
        data[6] = 0;  /* minimum */
        data[7] = 127; /* maximum */
        n = 8;
        break;
    case 11: /* HOST_CAN_HAS_DEBUGGER */
        data[0] = 1;
        n = 1;
        break;
    default:
        LOG(1, "host_info : variante %d non gérée\n", flavor);
        return reply_error(req, out, KERN_INVALID_ARGUMENT);
    }
    return reply_info(req, out, data, n, max);
}

/* Réponse simple avec des valeurs après RetCode (NDR, RetCode, vals...). */
static uint32_t reply_values(const struct msg_header *req, void *out, const void *vals, uint32_t n)
{
    uint8_t *b = reply_begin(req, out, 12 + n);
    int32_t ret = 0;
    memcpy(b, &ndr_record, 8);
    memcpy(b + 8, &ret, 4);
    memcpy(b + 12, vals, n);
    return sizeof(struct msg_header) + 12 + n;
}

/* Arguments d'une requête simple : après l'en-tête et le NDR. */
static const uint8_t *simple_args(const struct msg_header *h) { return (const uint8_t *)h + sizeof *h + 8; }

/* Arguments d'une requête complexe : après en-tête, compte, n descripteurs et NDR. */
static const uint8_t *complex_args(const struct msg_header *h, const uint32_t **port_out)
{
    const uint8_t *b = (const uint8_t *)h + sizeof *h;
    uint32_t n;
    memcpy(&n, b, 4);
    if (port_out) *port_out = (const uint32_t *)(b + 4);
    return b + 4 + 12 * n + 8;
}

/* Sous-système mach_port (3200...) adressé au port de tâche. */
static uint32_t mach_port_routine(const struct msg_header *h, void *out)
{
    const uint8_t *a = simple_args(h);
    uint32_t name;
    memcpy(&name, a, 4);
    switch (h->id) {
    case 3201: { /* mach_port_type(name) -> ptype */
        uint32_t t = ipc_port_type(name);
        if (!t) return reply_error(h, out, 15); /* KERN_INVALID_NAME */
        return reply_values(h, out, &t, 4);
    }
    case 3204: { /* mach_port_allocate(right) -> name */
        uint32_t right = name, n2;
        int r = ipc_port_allocate((int)right, &n2);
        return r ? reply_error(h, out, r) : reply_values(h, out, &n2, 4);
    }
    case 3206: return reply_error(h, out, ipc_port_deallocate(name));
    case 3240: { /* mach_port_is_connection_for_service(connexion, service) -> politique de
                  * filtrage (u64) : XPC vérifie qu'une connexion vise bien son service ;
                  * acceptée, sans filtre */
        uint64_t policy = 0;
        return reply_values(h, out, &policy, 8);
    }
    case 3207: { /* mach_port_get_refs(name, right) -> refs */
        int32_t right;
        uint32_t refs;
        memcpy(&right, a + 4, 4);
        int r = ipc_port_get_refs(name, right, &refs);
        LOG(2, "mach_port_get_refs(%#x, %d) -> %u (%d)\n", name, right, refs, r);
        return r ? reply_error(h, out, r) : reply_values(h, out, &refs, 4);
    }
    case 3208: { /* mach_port_mod_refs(name, right, delta) */
        int32_t v[2];
        memcpy(v, a + 4, 8);
        return reply_error(h, out, ipc_port_mod_refs(name, v[0], v[1]));
    }
    case 3212: { /* mach_port_move_member(member, after) */
        uint32_t after;
        memcpy(&after, a + 4, 4);
        return reply_error(h, out, ipc_port_move_member(name, after));
    }
    case 3213: { /* mach_port_request_notification(name, msgid, sync ; notify) -> previous (port) */
        const uint32_t *notify;
        const uint8_t *c = complex_args(h, &notify);
        uint32_t v[3], prev = 0;
        memcpy(v, c, 12);
        int r = ipc_port_request_notification(v[0], v[1], v[2], notify[0], &prev);
        return r ? reply_error(h, out, r) : reply_port(h, out, prev);
    }
    case 3214: { /* mach_port_insert_right(name, poly) */
        const uint32_t *poly;
        const uint8_t *c = complex_args(h, &poly);
        uint32_t n2;
        memcpy(&n2, c, 4);
        return reply_error(h, out, ipc_port_insert_right(n2, poly[0], ((const uint8_t *)poly)[10]));
    }
    case 3215: { /* mach_port_extract_right(name, msgt_name) -> poly : même nom, un droit de plus */
        int32_t disp;
        memcpy(&disp, a + 4, 4);
        int r = ipc_port_insert_right(name, name, disp);
        if (r) return reply_error(h, out, r);
        uint32_t l = reply_port(h, out, name);
        /* type reçu : réception 16, envoi 17, envoi unique 18 */
        ((uint8_t *)out)[sizeof(struct msg_header) + 14] = disp == 16 ? 16 : disp == 18 || disp == 21 ? 18 : 17;
        return l;
    }
    case 3217: { /* mach_port_get_attributes(name, flavor, count) */
        int32_t flavor, max, data[10] = {0}, n;
        memcpy(&flavor, a + 4, 4);
        memcpy(&max, a + 8, 4);
        if (flavor == 1) { data[0] = 5; n = 1; }                       /* LIMITS_INFO : qlimit */
        else if (flavor == 2) { if (ipc_port_status(name, (uint32_t *)data)) return reply_error(h, out, 15); n = 10; }
        else if (flavor == 3) { data[0] = 0; data[1] = 0; n = 2; }     /* DNREQUESTS_SIZE */
        else return reply_error(h, out, KERN_INVALID_ARGUMENT);
        return reply_info(h, out, data, n, max);
    }
    case 3218: return reply_error(h, out, 0); /* mach_port_set_attributes : accepté */
    case 3226: case 3227: { /* insert_member / extract_member(name, pset) */
        uint32_t set;
        memcpy(&set, a + 4, 4);
        return reply_error(h, out, h->id == 3226 ? ipc_port_insert_member(name, set) : ipc_port_extract_member(name, set));
    }
    case 3228: { /* mach_port_get_context -> context */
        uint64_t ctx = 0;
        int r = ipc_port_context(name, &ctx, NULL);
        return r ? reply_error(h, out, r) : reply_values(h, out, &ctx, 8);
    }
    case 3229: { /* mach_port_set_context(name, context) */
        uint64_t ctx;
        memcpy(&ctx, a + 4, 8);
        return reply_error(h, out, ipc_port_context(name, NULL, &ctx));
    }
    default:
        LOG(1, "routine mach_port %d non gérée\n", h->id);
        return reply_error(h, out, MIG_BAD_ID);
    }
}

uint32_t mig_handle(const void *msg, uint32_t size, void *reply, uint32_t cap)
{
    const struct msg_header *h = msg;
    uint8_t *out = reply;
    uint32_t len;
    int kobj = ipc_kobject_type(h->remote);

    if (kobj == KOBJ_BOOTSTRAP) return launchd_handle(msg, size, reply, cap);
    if (kobj == KOBJ_WINDOWSERVER) return windowserver_handle(msg, size, reply, cap);
    if (kobj == KOBJ_DIRHELPER) return dirhelper_handle(msg, size, reply, cap);
    if (kobj == KOBJ_DISKARB) { /* DAServer.defs (Apple, code ouvert) */
        const struct msg_header *dh = msg;
        LOG(1, "DiskArbitration : routine %d\n", dh->id);
        if (!dh->local) return 0;                                                 /* simpleroutine */
        if (dh->id == 8) return reply_port(dh, reply, ipc_kobject_new(KOBJ_DISKARB)); /* SessionCreate */
        return reply_error(dh, reply, dh->id == 12 || dh->id == 17 ? 0 : (int32_t)0xf8da0001);
    }
    if (kobj == KOBJ_OPENDIR) return opendirectory_handle(msg, size, reply, cap);
    if (kobj == KOBJ_IOKIT) return iokit_handle(msg, size, reply, cap);

    if (kobj == KOBJ_HOST && h->id == 200) {
        len = host_info(h, out);
    } else if (kobj == KOBJ_HOST && h->id == 204) {
        /* host_processor_info(variante) -> nombre de processeurs, données en mémoire hors ligne */
        int32_t flavor = *(const int32_t *)simple_args(h);
        uint32_t charge[256][4], cnt = 0;
        int n = flavor == 1 ? get_nprocs() : flavor == 2 ? activite_cpus(charge, 256) : 0;
        uint32_t *m = n > 0 ? mmap(NULL, (size_t)(n > 256 ? 256 : n) * 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
        if (n > 256) n = 256;
        if (m == MAP_FAILED) {
            LOG(1, "host_processor_info : variante %d refusée\n", flavor);
            len = reply_error(h, out, KERN_INVALID_ARGUMENT);
        } else {
            for (int i = 0; i < n; i++) {
                if (flavor == 2) { memcpy(m + cnt, charge[i], 16); cnt += 4; continue; }
                uint32_t v[5] = {CPU_TYPE_X86_64_VAL, 8, 1 /* en marche */, (uint32_t)i, i == 0};
                memcpy(m + cnt, v, 20);
                cnt += 5;
            }
            uint8_t *b = reply_begin(h, out, 4 + 16 + 8 + 8);
            ((struct msg_header *)out)->bits |= 0x80000000u;
            uint32_t un = 1, octets = cnt * 4, np = (uint32_t)n;
            uint64_t adr = (uint64_t)m;
            memcpy(b, &un, 4);
            memset(b + 4, 0, 16);
            memcpy(b + 4, &adr, 8);
            b[12] = 1; b[15] = 1; /* deallocate, MACH_MSG_OOL_DESCRIPTOR */
            memcpy(b + 16, &octets, 4);
            memcpy(b + 20, &ndr_record, 8);
            memcpy(b + 28, &np, 4);
            memcpy(b + 32, &cnt, 4);
            len = sizeof(struct msg_header) + 36;
        }
    } else if (kobj == KOBJ_HOST && h->id == 419) {
        /* host_processor_sets -> un seul ensemble, représenté par le port d'hôte (routine 4000 ci-dessous) */
        uint32_t *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) len = reply_error(h, out, KERN_RESOURCE_SHORTAGE);
        else {
            m[0] = h->remote;
            ipc_port_insert_right(h->remote, h->remote, 20 /* MAKE_SEND */);
            uint8_t *b = reply_begin(h, out, 4 + 16 + 8 + 4);
            ((struct msg_header *)out)->bits |= 0x80000000u;
            uint32_t un = 1;
            uint64_t adr = (uint64_t)m;
            memcpy(b, &un, 4);
            memset(b + 4, 0, 16);
            memcpy(b + 4, &adr, 8);
            b[12] = 1; b[14] = 17; b[15] = 2; /* deallocate, MOVE_SEND, MACH_MSG_OOL_PORTS_DESCRIPTOR */
            memcpy(b + 16, &un, 4);
            memcpy(b + 20, &ndr_record, 8);
            memcpy(b + 28, &un, 4);
            len = sizeof(struct msg_header) + 32;
        }
    } else if (kobj == KOBJ_HOST && h->id == 4000) {
        /* processor_set_statistics(PROCESSOR_SET_LOAD_INFO) : programmes, fils, charge (millièmes) */
        double charge[3] = {0};
        int taches, fils = activite_fils(&taches);
        if (getloadavg(charge, 3)) {}
        uint32_t v[5] = {4, (uint32_t)taches, (uint32_t)fils, (uint32_t)(charge[0] * 1000), 0};
        len = reply_values(h, out, v, 20);
    } else if (kobj == KOBJ_HOST && h->id == 206) {
        /* host_get_clock_service(host, clock_id) -> port d'horloge */
        int32_t clock_id = *(const int32_t *)simple_args(h);
        len = reply_port(h, out, ipc_kobject_new(clock_id == 1 ? KOBJ_CLOCK_CAL : KOBJ_CLOCK));
    } else if (kobj == KOBJ_TASK && h->id == 3405) {
        len = task_info(h, out);
    } else if (kobj == KOBJ_TASK && h->id == 3409) {
        /* task_get_special_port(task, which) : TASK_BOOTSTRAP_PORT (4) est le
         * port de notre launchd ; les autres (exceptions...) n'existent pas. */
        int32_t which = ((const int32_t *)simple_args(h))[0];
        len = reply_port(h, out, which == 4 ? g_bootstrap_port : 0);
    } else if (kobj == KOBJ_TASK && (h->id == 3457 || h->id == 3458)) {
        /* task_create_identity_token / task_identity_token_get_task_port : le
         * jeton est le port de la tâche lui-même (un autre processus n'en
         * reçoit qu'un mandataire, qui meurt avec elle) */
        ipc_port_insert_right(h->remote, h->remote, 20 /* MAKE_SEND */);
        len = reply_port(h, out, h->remote);
    } else if (kobj == KOBJ_TASK && h->id == 4803) { /* mach_vm_inherit : sans objet (pas de fork) */
        len = reply_error(h, out, 0);
    } else if (kobj == KOBJ_TASK && h->id == 4807 && !t_distant) {
        /* mach_vm_copy(source, taille, destination), en passant par le noyau :
         * une adresse invalide donne une erreur, pas un plantage */
        uint64_t v[3];
        memcpy(v, simple_args(h), 24);
        int32_t ret = 0;
        while (v[1] && !ret) {
            size_t n = v[1] > (64u << 20) ? 64u << 20 : v[1];
            struct iovec l = {(void *)v[0], n}, r = {(void *)v[2], n};
            ssize_t k = process_vm_writev(gettid(), &l, 1, &r, 1, 0);
            if (k <= 0) ret = 1; /* KERN_INVALID_ADDRESS */
            else { v[0] += (uint64_t)k; v[2] += (uint64_t)k; v[1] -= (uint64_t)k; }
        }
        len = reply_error(h, out, ret);
    } else if (kobj == KOBJ_TASK && h->id == 4817) {
        /* mach_make_memory_entry(taille, décalage, droits ; parent) -> entrée, taille */
        const uint8_t *b = msg;
        uint64_t esize, off;
        uint32_t parent;
        memcpy(&parent, b + 28, 4);
        memcpy(&esize, b + 48, 8);
        memcpy(&off, b + 56, 8);
        int32_t perm;
        memcpy(&perm, b + 64, 4);
        int pi = parent ? mem_entry_find(parent) : -1;
        uint64_t addr = pi >= 0 ? mem_entries[pi].addr + off : off;
        uint32_t port;
        if (perm & 0x20000) { /* MAP_MEM_NAMED_CREATE : mémoire neuve, partageable (AudioQueue) */
            static unsigned serial_c;
            char name[48], path[80];
            snprintf(name, sizeof name, "openmac.mem.%d.c%u.", getpid(), ++serial_c);
            snprintf(path, sizeof path, "/dev/shm/%s", name);
            esize = (esize + 4095) & ~4095ull;
            int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            bool ok = fd >= 0 && ftruncate(fd, (off_t)esize) == 0;
            if (fd >= 0) close(fd);
            port = ok ? mem_entry_new(0, esize) : 0;
            pthread_mutex_lock(&mem_lock);
            int ni = port ? mem_entry_find(port) : -1;
            if (ni >= 0) { memcpy(mem_entries[ni].shm, name, 48); mem_entries[ni].off = 0; }
            pthread_mutex_unlock(&mem_lock);
            LOG(1, "entrée mémoire %#x créée : %lu octets (/dev/shm/%s)\n", port, esize, name);
        } else {
            port = mem_entry_new(addr, esize);
            LOG(1, "entrée mémoire %#x : %#lx (%lu octets)\n", port, addr, esize);
            /* L'entrée garde la mémoire en vie même si la zone est libérée juste
             * après (WebKit) : elle passe tout de suite dans un fichier partagé. */
            char nom[48];
            uint64_t t, o2;
            if (pi >= 0 && mem_entries[pi].shm[0]) { /* sous-partie d'une entrée déjà partagée */
                pthread_mutex_lock(&mem_lock);
                int ni = mem_entry_find(port);
                if (ni >= 0) {
                    memcpy(mem_entries[ni].shm, mem_entries[pi].shm, 48);
                    mem_entries[ni].off = mem_entries[pi].off + off;
                    mem_entries[ni].addr = 0;
                }
                pthread_mutex_unlock(&mem_lock);
            } else if (port && mig_mem_entry_export(port, nom, &t, &o2)) {
                pthread_mutex_lock(&mem_lock);
                int ni = mem_entry_find(port);
                if (ni >= 0) mem_entries[ni].addr = 0;
                pthread_mutex_unlock(&mem_lock);
            }
        }
        len = reply_port(h, out, port);
        uint8_t *o = out;
        static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(o + len, ndr, 8);
        memcpy(o + len + 8, &esize, 8);
        len += 16;
        ((struct msg_header *)out)->size = len;
    } else if (kobj == KOBJ_TASK && h->id == 4811) {
        /* mach_vm_map(adresse, taille, masque, drapeaux ; objet, décalage, copie...) */
        const uint8_t *b = msg;
        uint32_t obj, flags;
        uint64_t addr, msize, off;
        memcpy(&obj, b + 28, 4);
        memcpy(&addr, b + 48, 8);
        memcpy(&msize, b + 56, 8);
        memcpy(&flags, b + 72, 4);
        memcpy(&off, b + 76, 8);
        int ei = mem_entry_find(obj);
        int32_t code = 0;
        if (!obj) { /* MEMORY_OBJECT_NULL : mémoire neuve */
            uint64_t mask;
            uint32_t prot;
            memcpy(&mask, b + 64, 8);
            memcpy(&prot, b + 88, 4);
            code = (int32_t)vm_alloc(&addr, msize, mask, flags, (int)(prot & 7));
            LOG(1, "mach_vm_map anonyme : %#lx (%lu octets, masque %#lx, drapeaux %#x) = %d\n", addr, msize, mask, flags, code);
        } else if (ei < 0) {
            code = 4; /* KERN_INVALID_ARGUMENT */
        } else if (!mem_entries[ei].addr && mem_entries[ei].shm[0]) {
            /* entrée d'un autre processus : projection partagée du fichier */
            char path[80];
            snprintf(path, sizeof path, "/dev/shm/%s", mem_entries[ei].shm);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            uint64_t foff = mem_entries[ei].off + off, base = foff & ~4095ull, delta = foff - base;
            void *m = MAP_FAILED;
            if (fd >= 0) {
                m = mmap((flags & 1) ? NULL : (void *)(addr - delta), msize + delta,
                         PROT_READ | PROT_WRITE | (b[88] & 4 ? PROT_EXEC : 0), /* code compilé par un autre processus (OpenGL) */
                         MAP_SHARED | ((flags & 1) ? 0 : MAP_FIXED), fd, (off_t)base);
                close(fd);
            }
            if (m == MAP_FAILED) code = 3; /* KERN_NO_SPACE */
            else addr = (uint64_t)m + delta;
            LOG(1, "projection de l'entrée %#x (/dev/shm/%s) -> %#lx (%lu octets)\n", obj, mem_entries[ei].shm, addr,
                msize);
        } else {
            uint64_t src = mem_entries[ei].addr + off;
            void *m = mremap((void *)src, 0, msize, MREMAP_MAYMOVE);
            addr = m == MAP_FAILED ? src : (uint64_t)m;
            LOG(1, "projection de l'entrée %#x : %#lx -> %#lx (%lu octets%s)\n", obj, src, addr, msize,
                m == MAP_FAILED ? ", même adresse" : ", alias");
        }
        uint8_t *bb = reply_begin(h, out, 20);
        memcpy(bb, &ndr_record, 8);
        memcpy(bb + 8, &code, 4);
        memcpy(bb + 12, &addr, 8);
        len = sizeof(struct msg_header) + 20;
    } else if (kobj == KOBJ_TASK && h->id == 4813) {
        /* mach_vm_remap(adresse cible, taille, masque, drapeaux ; tâche source,
         * adresse source, copie, héritage) -> adresse, protections. Même tâche
         * seulement : nouvelle projection à l'adresse demandée (ou ailleurs si
         * VM_FLAGS_ANYWHERE), alias si modifiable, sinon contenu copié, protections de la source (lues dans
         * /proc/thread-self/maps). Sert au runtime Objective-C (trampolines). */
        const uint8_t *b = msg;
        uint64_t taddr, msize, src;
        uint32_t flags;
        memcpy(&taddr, b + 48, 8);
        memcpy(&msize, b + 56, 8);
        memcpy(&flags, b + 72, 4);
        memcpy(&src, b + 76, 8);
        int prot = PROT_READ;
        FILE *mp = fopen("/proc/thread-self/maps", "r");
        char line[512];
        while (mp && fgets(line, sizeof line, mp)) {
            unsigned long lo, hi;
            char perm[8];
            if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3 && src >= lo && src < hi) {
                prot = (perm[0] == 'r' ? PROT_READ : 0) | (perm[1] == 'w' ? PROT_WRITE : 0) |
                       (perm[2] == 'x' ? PROT_EXEC : 0);
                break;
            }
        }
        if (mp) fclose(mp);
        uint64_t maplen = (msize + 4095) & ~4095ull;
        void *m = mmap((flags & 1) ? NULL : (void *)taddr, maplen, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | ((flags & 1) ? 0 : MAP_FIXED), -1, 0);
        int32_t code = 0;
        if (m == MAP_FAILED) code = 3; /* KERN_NO_SPACE */
        uint32_t copie;
        memcpy(&copie, b + 84, 4);
        bool alias = !code && !copie && prot == (PROT_READ | PROT_WRITE) && !(src & 4095) &&
                     remap_alias(src, (uint64_t)m, maplen);
        if (!code) {
            if (!alias) {
                /* une partie a pu devenir un alias : repartir d'une zone neuve */
                mmap(m, maplen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
                memcpy(m, (const void *)src, msize);
                mprotect(m, maplen, prot);
            }
            taddr = (uint64_t)m;
        }
        LOG(1, "mach_vm_remap : %#lx -> %#lx (%lu octets, protection %d, %s)\n", src, taddr, msize, prot,
            alias ? "alias" : "copie");
        uint8_t *bb = reply_begin(h, out, 28);
        memcpy(bb, &ndr_record, 8);
        memcpy(bb + 8, &code, 4);
        memcpy(bb + 12, &taddr, 8);
        int32_t cur = prot, max = 7;
        memcpy(bb + 20, &cur, 4);
        memcpy(bb + 24, &max, 4);
        len = sizeof(struct msg_header) + 28;
    } else if (kobj == KOBJ_TASK && h->id == 4816) {
        /* mach_vm_region(adresse, flavor, nombre) -> adresse, taille, info[], objet :
         * première région de /proc/thread-self/maps contenant l'adresse ou au-delà.
         * Flavors : VM_REGION_BASIC_INFO_64 (9) et VM_REGION_EXTENDED_INFO (13). */
        const uint8_t *b = msg;
        uint64_t addr;
        int32_t flavor;
        uint32_t cnt;
        memcpy(&addr, b + 32, 8);
        memcpy(&flavor, b + 40, 4);
        memcpy(&cnt, b + 44, 4);
        unsigned long lo = 0, hi = 0, foff = 0;
        char perm[8] = "", path[256] = "";
        bool found = false;
        FILE *mp = fopen("/proc/thread-self/maps", "r");
        char line[512];
        while (mp && fgets(line, sizeof line, mp)) {
            path[0] = 0;
            if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %255s", &lo, &hi, perm, &foff, path) >= 4 && hi > addr) {
                found = true;
                break;
            }
        }
        if (mp) fclose(mp);
        if (!found || (flavor != 9 && flavor != 13)) {
            len = reply_error(h, out, found ? 4 /* KERN_INVALID_ARGUMENT */ : 1 /* KERN_INVALID_ADDRESS */);
        } else {
            int32_t prot = (perm[0] == 'r' ? 1 : 0) | (perm[1] == 'w' ? 2 : 0) | (perm[2] == 'x' ? 4 : 0);
            bool shared = perm[3] == 's';
            uint32_t info[12] = {0}, n = 9;
            if (flavor == 9) { /* protection, max, héritage, partagé, réservé, décalage (u64), comportement, câblage */
                info[0] = (uint32_t)prot; info[1] = 7; info[2] = shared ? 0 /* VM_INHERIT_SHARE */ : 1 /* COPY */;
                info[3] = shared; info[5] = (uint32_t)foff; info[6] = (uint32_t)(foff >> 32);
            } else { /* protection, étiquette, pages..., profondeur/pager/mode de partage, réutilisables */
                info[0] = (uint32_t)prot;
                info[2] = (uint32_t)((hi - lo) >> 12);
                info[6] = 1;
                info[7] = (uint32_t)(shared ? 5 /* SM_TRUESHARED */ : 2 /* SM_PRIVATE */) << 24;
            }
            if (cnt < n) n = cnt;
            uint8_t *o = out;
            uint8_t *bb = reply_begin(h, out, 16 + 8 + 8 + 8 + 4 + 4 * n);
            ((struct msg_header *)out)->bits |= 0x80000000u;
            uint32_t one = 1;
            memcpy(bb, &one, 4);
            memset(bb + 4, 0, 12);
            bb[14] = 17; /* objet : port nul (droit d'envoi) */
            memcpy(bb + 16, &ndr_record, 8);
            uint64_t start = lo, size = hi - lo;
            memcpy(bb + 24, &start, 8);
            memcpy(bb + 32, &size, 8);
            memcpy(bb + 40, &n, 4);
            memcpy(bb + 44, info, 4 * n);
            len = sizeof(struct msg_header) + 44 + 4 * n;
            (void)o;
            LOG(2, "mach_vm_region(%#lx, flavor %d) -> %#lx-%#lx %s\n", addr, flavor, lo, hi, perm);
        }
    } else if (kobj == KOBJ_HOST && (h->id == 216 || h->id == 219)) {
        /* host_statistics(64)(flavor, count max) : mémoire d'après /proc/meminfo
         * (pages de 4 Kio), charge processeur d'après /proc/stat. GarageBand
         * vérifie la mémoire libre avant de charger ses instruments. */
        const int32_t *a = (const int32_t *)simple_args(h);
        int32_t flavor = a[0];
        uint32_t max = (uint32_t)a[1];
        uint64_t kb_free = 0, kb_avail = 0, kb_active = 0, kb_inactive = 0, kb_total = 0, v;
        char line[256], key[64];
        FILE *f = fopen("/proc/meminfo", "r");
        while (f && fgets(line, sizeof line, f))
            if (sscanf(line, "%63[^:]: %lu", key, &v) == 2) {
                if (!strcmp(key, "MemFree")) kb_free = v;
                else if (!strcmp(key, "MemAvailable")) kb_avail = v;
                else if (!strcmp(key, "Active")) kb_active = v;
                else if (!strcmp(key, "Inactive")) kb_inactive = v;
                else if (!strcmp(key, "MemTotal")) kb_total = v;
            }
        if (f) fclose(f);
        (void)kb_free;
        uint32_t pfree = (uint32_t)(kb_avail / 4), pact = (uint32_t)(kb_active / 4), pin = (uint32_t)(kb_inactive / 4);
        uint32_t pwire = kb_total / 4 > (uint64_t)pfree + pact + pin ? (uint32_t)(kb_total / 4 - pfree - pact - pin) : 0;
        uint32_t out_v[40] = {0}, n = 0;
        if (h->id == 219 && flavor == 4 && max >= 38) {        /* HOST_VM_INFO64 */
            n = 38;
            activite_memoire(out_v);
            if (strncmp(g_exe_path, "/usr/", 5)) out_v[0] = pfree; /* « libre » vraie pour sysmond, top… ; GarageBand s'en sert pour savoir s'il peut charger ses instruments */
        } else if (h->id == 216 && flavor == 2 && max >= 15) { /* HOST_VM_INFO */
            n = 15;
            out_v[0] = pfree; out_v[1] = pact; out_v[2] = pin; out_v[3] = pwire;
        } else if (flavor == 3 && max >= 4) {                  /* HOST_CPU_LOAD_INFO : user, system, idle, nice */
            unsigned long u = 0, ni = 0, sy = 0, id = 0;
            FILE *st = fopen("/proc/stat", "r");
            if (st) { if (fscanf(st, "cpu %lu %lu %lu %lu", &u, &ni, &sy, &id) != 4) u = ni = sy = id = 0; fclose(st); }
            n = 4; out_v[0] = (uint32_t)u; out_v[1] = (uint32_t)sy; out_v[2] = (uint32_t)id; out_v[3] = (uint32_t)ni;
        } else if (flavor == 1 && max >= 6) {                  /* HOST_LOAD_INFO */
            n = 6;
        }
        LOG(2, "host_statistics%s(flavor %d) -> %u valeurs\n", h->id == 219 ? "64" : "", flavor, n);
        if (!n) len = reply_error(h, out, KERN_INVALID_ARGUMENT);
        else {
            uint32_t buf[41];
            buf[0] = n;
            memcpy(buf + 1, out_v, 4 * n);
            len = reply_values(h, out, buf, 4 * (1 + n));
        }
    } else if (kobj == KOBJ_HOST && h->id == 205) { /* host_get_io_master */
        len = reply_port(h, out, iokit_master_port());
    } else if (kobj == KOBJ_HOST && h->id == 412) {
        /* host_get_special_port(host, node, which) : HOST_PORT (1) est le port
         * d'hôte ordinaire ; les autres ports spéciaux n'existent pas. */
        int32_t which = ((const int32_t *)simple_args(h))[1];
        LOG(2, "host_get_special_port(%d)\n", which);
        len = reply_port(h, out, which == 1 ? PORT_HOST : 0);
    } else if (kobj == KOBJ_THREAD && h->id == 3618) {
        /* thread_policy_get(flavor, count max, get_default) : politique par
         * défaut (pas de temps réel ; coreaudiod s'en sert pour le vérifier). */
        const int32_t *a = (const int32_t *)simple_args(h);
        int32_t flavor = a[0];
        LOG(2, "thread_policy_get(flavor %d, max %d, défaut %d)\n", flavor, a[1], a[2]);
        uint32_t max = (uint32_t)a[1], n = flavor == 2 ? 4 : (flavor == 1 || flavor == 3 || flavor == 4 || flavor == 7 || flavor == 8) ? 1 : 0;
        if (!n || max < n) len = reply_error(h, out, KERN_INVALID_ARGUMENT);
        else {
            uint32_t v[6] = {n, 0, 0, 0, 0, 0};
            if (flavor == 1) v[1] = 1;                /* THREAD_EXTENDED_POLICY : timeshare */
            if (flavor == 2) v[4] = 1;                /* THREAD_TIME_CONSTRAINT_POLICY : préemptible */
            if (flavor == 7 || flavor == 8) v[1] = 0; /* QoS de latence / débit : non spécifiée */
            v[1 + n] = (uint32_t)a[2];                /* get_default rendu tel quel (comme XNU) */
            len = reply_values(h, out, v, 4 * (2 + n));
        }
    } else if (kobj == KOBJ_THREAD && h->id == 3612) {
        /* thread_info(flavor, count max) : THREAD_BASIC_INFO (3) et
         * THREAD_IDENTIFIER_INFO (4) */
        const int32_t *a = (const int32_t *)simple_args(h);
        uint32_t v[11] = {0};
        if (a[0] == 3 && (uint32_t)a[1] >= 10) {
            v[0] = 10; v[6] = 1 /* POLICY_TIMESHARE */; v[7] = 1 /* TH_STATE_RUNNING */;
            len = reply_values(h, out, v, 44);
        } else if (a[0] == 4 && (uint32_t)a[1] >= 6) {
            uint64_t id = h->remote;
            v[0] = 6; memcpy(&v[1], &id, 8);
            len = reply_values(h, out, v, 28);
        } else if (a[0] == 10 && (uint32_t)a[1] >= 5) { /* THREAD_SCHED_TIMESHARE_INFO (pthread_getschedparam) */
            v[0] = 5; v[1] = 63; v[2] = 31; v[3] = 31; /* priorités maximale, de base, courante */
            len = reply_values(h, out, v, 24);
        } else if (a[0] == 5 && (uint32_t)a[1] >= 28) { /* THREAD_EXTENDED_INFO */
            uint32_t x[29] = {28};
            x[6] = 1; x[7] = 1; /* policy, run_state */
            x[10] = 31; x[11] = 31; x[12] = 63;
            len = reply_values(h, out, x, sizeof x);
        } else {
            LOG(1, "thread_info : variante %d (%d) non gérée\n", a[0], a[1]);
            len = reply_error(h, out, KERN_INVALID_ARGUMENT);
        }
    } else if (kobj == KOBJ_THREAD && h->id == 3613) {
        /* thread_set_exception_ports : accepté (WebKit s'arrête en cas de refus),
         * mais les exceptions restent remises sous forme de signaux */
        len = reply_error(h, out, 0);
    } else if (kobj == KOBJ_THREAD && h->id == 3614) {
        /* thread_get_exception_ports : aucun gestionnaire posé, soit une seule ligne pour toutes les exceptions demandées
         * (corespotlightd l'exige avant de lire son index). Réponse : 32 descripteurs de ports, puis masques,
         * comportements et variantes. */
        uint32_t masque = (uint32_t)((const int32_t *)simple_args(h))[0], n = 1;
        uint8_t *b = reply_begin(h, out, 4 + 32 * 12 + 8 + 4 + 12);
        ((struct msg_header *)out)->bits |= 0x80000000u;
        memset(b, 0, 4 + 32 * 12 + 8 + 4 + 12);
        uint32_t desc = 32;
        memcpy(b, &desc, 4);
        for (int i = 0; i < 32; i++) b[4 + 12 * i + 10] = 17; /* MOVE_SEND */
        b += 4 + 32 * 12 + 8;
        memcpy(b, &n, 4);
        memcpy(b + 4, &masque, 4);
        len = sizeof(struct msg_header) + 4 + 32 * 12 + 8 + 4 + 12;
    } else if (kobj == KOBJ_THREAD && h->id == 3605) {
        /* thread_suspend sur soi-même : le thread s'arrête pour de bon (HIExceptions
         * s'en sert comme simple trace). Autre thread : non géré. */
        if (h->remote == t_thread_port) for (;;) pause();
        len = reply_error(h, out, KERN_INVALID_ARGUMENT);
    } else if ((kobj == KOBJ_TASK && (h->id == 8000 || h->id == 8001 || h->id == 3420)) ||
               (kobj == KOBJ_THREAD && (h->id == 3616 || h->id == 3617))) { /* + thread_policy(_set) : accepté */
        /* task_restartable_ranges_register/synchronize, task_policy_set :
         * acceptés sans effet (pas de préemption à redémarrer, pas de QoS). */
        len = reply_error(h, out, 0);
    } else if (kobj == KOBJ_HOST && h->id == 217) {
        /* host_request_notification(host, type, port) : changement d'heure ;
         * accepté (l'heure ne change pas brusquement ici) */
        len = reply_error(h, out, 0);
    } else if (kobj == KOBJ_TASK && h->id == 3410) {
        len = reply_error(h, out, 0); /* task_set_special_port : accepté */
    } else if (kobj == KOBJ_TASK && h->id == 716200) {
        /* mach_eventlink_create(tâche, option) -> paire de ports (2 descripteurs) */
        uint32_t pair[2] = {0, 0};
        if (!eventlink_create(pair)) len = reply_error(h, out, KERN_RESOURCE_SHORTAGE);
        else {
            uint8_t *b = reply_begin(h, out, 4 + 24);
            ((struct msg_header *)out)->bits |= 0x80000000u;
            uint32_t count = 2;
            memcpy(b, &count, 4);
            for (int i = 0; i < 2; i++) {
                uint8_t *d = b + 4 + 12 * i;
                memset(d, 0, 12);
                memcpy(d, &pair[i], 4);
                d[10] = 17; /* MOVE_SEND */
            }
            len = sizeof(struct msg_header) + 28;
        }
    } else if (kobj == KOBJ_EVENTLINK && h->id == 716201) { /* mach_eventlink_destroy */
        len = reply_error(h, out, eventlink_destroy(h->remote));
    } else if (kobj == KOBJ_EVENTLINK && (h->id == 716202 || h->id == 716203)) {
        /* associate / disassociate (fil, adresses de copie) : sans effet ici,
         * toute extrémité peut attendre et signaler */
        len = reply_error(h, out, 0);
    } else if (kobj == KOBJ_MEMENTRY && h->id == 4902) {
        /* mach_memory_entry_ownership(tâche, étiquette, drapeaux) : comptabilité
         * mémoire seulement (AudioQueue s'en sert) : acceptée */
        len = reply_error(h, out, 0);
    } else if (kobj == KOBJ_MEMENTRY && h->id == 4900) {
        /* mach_memory_entry_purgable_control(contrôle, état) -> état : jamais purgée */
        int32_t st = 0;
        len = reply_values(h, out, &st, 4);
    } else if (kobj == KOBJ_TASK && h->id == 3418) {
        /* semaphore_create(task, policy, value) -> port du sémaphore */
        const int32_t *args = (const int32_t *)simple_args(h);
        len = reply_port(h, out, sema_create(args[1]));
    } else if (kobj == KOBJ_TASK && h->id == 3419) { /* semaphore_destroy(task ; sémaphore) */
        uint32_t sem;
        memcpy(&sem, (const uint8_t *)msg + 28, 4);
        len = reply_error(h, out, sema_destroy(sem));
    } else if ((kobj == KOBJ_CLOCK || kobj == KOBJ_CLOCK_CAL) && h->id == 1000) {
        /* clock_get_time -> mach_timespec_t : temps depuis le démarrage
         * (SYSTEM_CLOCK) ou calendrier (CALENDAR_CLOCK). */
        struct timespec ts;
        clock_gettime(kobj == KOBJ_CLOCK_CAL ? CLOCK_REALTIME : CLOCK_MONOTONIC_RAW, &ts);
        uint32_t v[2] = {(uint32_t)ts.tv_sec, (uint32_t)ts.tv_nsec};
        len = reply_values(h, out, v, 8);
    } else if (kobj == KOBJ_TASK && h->id >= 3200 && h->id < 3300) {
        len = mach_port_routine(h, out);
    } else {
        LOG(1, "mach_msg : message id=%d vers l'objet noyau %#x (type %d) non géré\n", h->id, h->remote, kobj);
        len = reply_error(h, out, MIG_BAD_ID);
    }
    LOG(2, "      msg id=%d dest=%#x -> réponse id=%d taille=%u\n", h->id, h->remote,
        ((struct msg_header *)out)->id, len);
    return len;
}
