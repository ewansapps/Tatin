/*
 * « launchd » minimal : le port bootstrap de la tâche.
 *
 * Sur macOS 26, libxpc parle à launchd par des messages XPC (« tuyau » XPC,
 * msgh_id 0x10000000 / réponse 0x20000000) dont le corps est un dictionnaire
 * sérialisé : magie "@XPC", version, puis objets typés (format décrit dans
 * darling/src/external/libxpc/internal-include/xpc/serialization.h, d'après
 * des publications tierces). Les ports Mach du message voyagent dans ses
 * descripteurs, dans l'ordre de leur apparition dans le dictionnaire.
 *
 * Pour l'instant aucun service n'existe : chaque requête est décodée et
 * journalisée, puis reçoit l'erreur 113 de launchd (« service introuvable »).
 */
#include "common.h"
#include "ipc.h"
#include <sys/syscall.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/random.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

#define XPC_MAGIC 0x40585043u
#define T_NULL 0x1000
#define T_BOOL 0x2000
#define T_INT64 0x3000
#define T_UINT64 0x4000
#define T_DOUBLE 0x5000
#define T_DATE 0x7000
#define T_DATA 0x8000
#define T_STRING 0x9000
#define T_UUID 0xa000
#define T_FD 0xb000
#define T_SHMEM 0xc000
#define T_MACH_SEND 0xd000
#define T_ARRAY 0xe000
#define T_DICT 0xf000
#define T_MACH_RECV 0x15000
#define T_ENDPOINT 0x12000 /* + droit d'envoi (descripteur) */

struct rd { const uint8_t *p, *end; char *out; size_t cap, len; int depth; };

static void put(struct rd *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(struct rd *r, const char *fmt, ...)
{
    if (r->len >= r->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(r->out + r->len, r->cap - r->len, fmt, ap);
    va_end(ap);
    if (n > 0) r->len += (size_t)n;
}

static bool u32(struct rd *r, uint32_t *v)
{
    if (r->p + 4 > r->end) return false;
    memcpy(v, r->p, 4);
    r->p += 4;
    return true;
}

static uint32_t pad4(uint32_t n) { return (n + 3) & ~3u; }

static bool value(struct rd *r);

static bool container(struct rd *r, bool dict)
{
    uint32_t size, count;
    if (!u32(r, &size) || !u32(r, &count)) return false;
    put(r, dict ? "{" : "[");
    r->depth++;
    for (uint32_t i = 0; i < count && r->p < r->end; i++) {
        if (i) put(r, ", ");
        if (dict) {
            size_t klen = strnlen((const char *)r->p, (size_t)(r->end - r->p));
            put(r, "%.*s: ", (int)klen, (const char *)r->p);
            r->p += pad4((uint32_t)klen + 1);
        }
        if (!value(r)) return false;
    }
    r->depth--;
    put(r, dict ? "}" : "]");
    return true;
}

static bool value(struct rd *r)
{
    uint32_t type, n;
    if (!u32(r, &type)) return false;
    switch (type) {
    case T_NULL: put(r, "null"); return true;
    case T_BOOL: if (!u32(r, &n)) return false; put(r, n ? "true" : "false"); return true;
    case T_INT64: case T_UINT64: case T_DATE: {
        int64_t v;
        if (r->p + 8 > r->end) return false;
        memcpy(&v, r->p, 8);
        r->p += 8;
        put(r, type == T_UINT64 ? "%luu" : "%ld", v);
        return true;
    }
    case T_DOUBLE: {
        double d;
        if (r->p + 8 > r->end) return false;
        memcpy(&d, r->p, 8);
        r->p += 8;
        put(r, "%g", d);
        return true;
    }
    case T_STRING:
        if (!u32(r, &n) || r->p + n > r->end) return false;
        put(r, "\"%.*s\"", n ? (int)n - 1 : 0, (const char *)r->p);
        r->p += pad4(n);
        return true;
    case T_DATA:
        if (!u32(r, &n) || r->p + n > r->end) return false;
        put(r, "<%u octets>", n);
        r->p += pad4(n);
        return true;
    case T_UUID:
        if (r->p + 16 > r->end) return false;
        put(r, "uuid");
        r->p += 16;
        return true;
    case T_MACH_SEND: put(r, "port"); return true;
    case T_MACH_RECV: put(r, "port-réception"); return true;
    case T_ENDPOINT: put(r, "endpoint"); return true;
    case T_FD: put(r, "fd"); return true;
    case T_SHMEM:
        if (!u32(r, &n) || r->p + 4 > r->end) return false; /* taille (64 bits) ; la mémoire voyage en descripteur */
        r->p += 4;
        put(r, "mémoire(%u)", n);
        return true;
    case T_ARRAY: return container(r, false);
    case T_DICT: return container(r, true);
    default:
        put(r, "?type %#x [", type);
        for (int i = 0; i < 12 && r->p + 4 <= r->end; i++) { uint32_t w; memcpy(&w, r->p + 4 * i, 4); put(r, " %08x", w); }
        put(r, " ]");
        return false;
    }
}

/* Décrit le message XPC (après en-tête et descripteurs). */
/* Corps XPC d'un message : après les descripteurs, ou dans le premier
 * descripteur hors ligne (OOL) si le message n'en contient pas en ligne. */
static void xpc_body(const uint8_t *msg, uint32_t size, const uint8_t **p, const uint8_t **end)
{
    uint32_t bits, off = 24;
    const uint8_t *ool = NULL;
    uint32_t ool_size = 0;
    memcpy(&bits, msg, 4);
    if (bits & 0x80000000u) {
        uint32_t nd;
        memcpy(&nd, msg + 24, 4);
        off = 28;
        for (uint32_t i = 0; i < nd && off + 12 <= size; i++) {
            if (msg[off + 11] == 1 && !ool) { /* MACH_MSG_OOL_DESCRIPTOR */
                uint64_t a;
                memcpy(&a, msg + off, 8);
                memcpy(&ool_size, msg + off + 12, 4);
                ool = (const uint8_t *)a;
            }
            off += msg[off + 11] == 0 ? 12 : 16;
        }
    }
    uint32_t magic = 0;
    if (off + 4 <= size) memcpy(&magic, msg + off, 4);
    if (magic != XPC_MAGIC && ool && ool_size >= 8) {
        *p = ool;
        *end = ool + ool_size;
        return;
    }
    *p = msg + off;
    *end = msg + size;
}

static void describe(const uint8_t *msg, uint32_t size, char *out, size_t cap)
{
    const uint8_t *bp, *be;
    xpc_body(msg, size, &bp, &be);
    struct rd r = {bp, be, out, cap, 0, 0};
    out[0] = 0;
    uint32_t magic, version;
    if (!u32(&r, &magic) || magic != XPC_MAGIC || !u32(&r, &version)) {
        put(&r, "(pas un message XPC)");
        return;
    }
    if (!value(&r)) put(&r, " …");
}

void launchd_describe(const void *msg, uint32_t size, char *out, size_t cap) { describe(msg, size, out, cap); }

/* Écriture du dictionnaire de réponse {error: code}. */
static uint32_t reply_error_dict(const uint8_t *req, uint8_t *out, int64_t code)
{
    uint32_t local;
    memcpy(&local, req + 12, 4);
    uint8_t *b = out + 24;
    uint32_t w[5] = {XPC_MAGIC, 5, T_DICT, 0 /* taille */, 1 /* entrées */};
    memcpy(b, w, sizeof w);
    uint8_t *d = b + 20;
    memcpy(d, "error\0\0\0", 8);
    uint32_t t = T_INT64;
    memcpy(d + 8, &t, 4);
    memcpy(d + 12, &code, 8);
    uint32_t dict_size = 4 + 8 + 4 + 8; /* entrées + clé + type + valeur */
    memcpy(b + 12, &dict_size, 4);
    uint32_t total = 24 + 20 + 20;
    uint32_t h[6] = {18u << 8 /* local : PORT_SEND_ONCE */, total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

/* Saute une valeur sérialisée (même grammaire que value()). */
static bool skip(struct rd *r)
{
    char tmp[1];
    struct rd q = *r;
    q.out = tmp;
    q.cap = 0;
    q.len = 0;
    if (!value(&q)) return false;
    r->p = q.p;
    return true;
}

/* Valeur associée à `key` dans le dictionnaire racine : renvoie un pointeur
 * juste après le type (écrit dans *type), ou NULL. */
static const uint8_t *dict_find(const uint8_t *msg, uint32_t size, const char *key, uint32_t *type,
                                const uint8_t **end)
{
    const uint8_t *bp, *be;
    xpc_body(msg, size, &bp, &be);
    struct rd r = {bp, be, NULL, 0, 0, 0};
    *end = be;
    uint32_t magic, version, t, dsize, count;
    if (!u32(&r, &magic) || magic != XPC_MAGIC || !u32(&r, &version) || !u32(&r, &t) || t != T_DICT ||
        !u32(&r, &dsize) || !u32(&r, &count))
        return NULL;
    for (uint32_t i = 0; i < count && r.p < r.end; i++) {
        const char *k = (const char *)r.p;
        size_t klen = strnlen(k, (size_t)(r.end - r.p));
        r.p += pad4((uint32_t)klen + 1);
        if (!strcmp(k, key)) {
            if (!u32(&r, type)) return NULL;
            return r.p;
        }
        if (!skip(&r)) return NULL;
    }
    return NULL;
}

/* Chaîne associée à `key`, ou NULL. */
static const char *dict_string(const uint8_t *msg, uint32_t size, const char *key)
{
    uint32_t t, n;
    const uint8_t *end, *p = dict_find(msg, size, key, &t, &end);
    if (!p || t != T_STRING || p + 4 > end) return NULL;
    memcpy(&n, p, 4);
    return p + 4 + n <= end ? (const char *)p + 4 : NULL;
}

/* Entier (signé ou non) associé à `key`, ou `def`. */
static int64_t dict_int(const uint8_t *msg, uint32_t size, const char *key, int64_t def)
{
    uint32_t t;
    int64_t v;
    const uint8_t *end, *p = dict_find(msg, size, key, &t, &end);
    if (!p || (t != T_INT64 && t != T_UINT64) || p + 8 > end) return def;
    memcpy(&v, p, 8);
    return v;
}

/* Données associées à `key` (taille dans *len), ou NULL. */
static const uint8_t *dict_data(const uint8_t *msg, uint32_t size, const char *key, uint32_t *len)
{
    uint32_t t;
    const uint8_t *end, *p = dict_find(msg, size, key, &t, &end);
    if (!p || t != T_DATA || p + 4 > end) return NULL;
    memcpy(len, p, 4);
    return p + 4 + *len <= end ? p + 4 : NULL;
}

/* Écriture d'un dictionnaire XPC. */
struct wr { uint8_t *p; uint32_t n; };
static void w_key(struct wr *w, const char *k)
{
    size_t len = strlen(k) + 1;
    memset(w->p, 0, pad4((uint32_t)len));
    memcpy(w->p, k, len);
    w->p += pad4((uint32_t)len);
    w->n++;
}
static void w_u32(struct wr *w, uint32_t v) { memcpy(w->p, &v, 4); w->p += 4; }
static void w_int64(struct wr *w, const char *k, int64_t v)
{
    w_key(w, k);
    w_u32(w, T_UINT64); /* entiers non signés : sinon « Bad response » (118) */
    memcpy(w->p, &v, 8);
    w->p += 8;
}

static void w_i64(struct wr *w, const char *k, int64_t v)
{
    w_key(w, k);
    w_u32(w, T_INT64);
    memcpy(w->p, &v, 8);
    w->p += 8;
}
static void w_data(struct wr *w, const char *k, const void *d, uint32_t n)
{
    w_key(w, k);
    w_u32(w, T_DATA);
    w_u32(w, n);
    memset(w->p, 0, pad4(n));
    memcpy(w->p, d, n);
    w->p += pad4(n);
}

/* Réponse de recherche réussie : {req_pid, rec_execcnt, port}. Le droit
 * voyage dans l'unique descripteur. req_pid / rec_execcnt (pid et compteur
 * d'exec du demandeur) sont comparés par libxpc à son propre jeton d'audit
 * (pid, pidversion = 1) ; sans eux : « Bad response from server » (118). */
static uint32_t reply_port_dict(const uint8_t *req, uint8_t *out, uint32_t port, bool recv)
{
    uint32_t local;
    memcpy(&local, req + 12, 4);
    uint32_t one = 1;
    memcpy(out + 24, &one, 4);
    uint8_t *d = out + 28; /* mach_msg_port_descriptor_t */
    memset(d, 0, 12);
    memcpy(d, &port, 4);
    d[10] = recv ? 16 : 17; /* MACH_MSG_TYPE_PORT_RECEIVE / PORT_SEND (vus par le récepteur) */
    uint8_t *b = out + 40;
    struct wr w = {b + 20, 0};
    w_int64(&w, "req_pid", getpid());
    w_int64(&w, "rec_execcnt", 1);
    w_key(&w, "port");
    w_u32(&w, recv ? T_MACH_RECV : T_MACH_SEND);
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - out);
    uint32_t h[6] = {0x80000000u | (18u << 8), total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

/* Propriétés d'un service XPC demandées par xpc_main (clés observées) :
 * {error: 0, identifier: nom, xpcservice-dict: dictionnaire XPCService de son
 * Info.plist}. Description donnée par tools/lanceur.py dans OPENMAC_XPC :
 * « nom;clé=s<texte>;clé=b1;... » (chaînes et booléens). */
static void w_string(struct wr *w, const char *key, const char *v, size_t n)
{
    w_key(w, key);
    w_u32(w, T_STRING);
    w_u32(w, (uint32_t)n + 1);
    memset(w->p, 0, (n + 4) & ~3ul);
    memcpy(w->p, v, n);
    w->p += (n + 4) & ~3ul;
}
/* Dictionnaire XPCService d'une extension (OPENMAC_XPC_BRUT, lu avant l'isolement
 * par launchd_declare_services) : octets sérialisés, remis tels quels. */
static uint8_t *brut;
static uint32_t brut_len;
static uint32_t reply_xpc_properties(const uint8_t *req, uint8_t *out, const char *d)
{
    uint32_t local;
    memcpy(&local, req + 12, 4);
    uint8_t *b = out + 24;
    struct wr w = {b + 20, 0};
    size_t n = strcspn(d, ";");
    w_int64(&w, "error", 0);
    w_string(&w, "identifier", d, n);
    w_key(&w, "xpcservice-dict");
    w_u32(&w, T_DICT);
    uint8_t *sz = w.p;
    struct wr in = {w.p + 8, 0};
    if (brut) {
        memcpy(sz, brut, brut_len);
        w.p = sz + brut_len;
        goto fin;
    }
    for (d += n; *d == ';'; d += n) {
        n = strcspn(++d, ";");
        const char *e = memchr(d, '=', n);
        char key[128];
        if (!e || (size_t)(e - d) >= sizeof key) continue;
        memcpy(key, d, (size_t)(e - d));
        key[e - d] = 0;
        if (e[1] == 's') w_string(&in, key, e + 2, n - (size_t)(e + 2 - d));
        else { w_key(&in, key); w_u32(&in, T_BOOL); w_u32(&in, e[2] == '1'); }
    }
    uint32_t v[2] = {(uint32_t)(in.p - (sz + 4)), in.n};
    memcpy(sz, v, 8);
    w.p = in.p;
fin:;
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - out);
    uint32_t h[6] = {18u << 8, total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

/* Réponses à l'éditeur d'événements de libxpc (PublishesEvents ; rôle des
 * routines d'après le launchd de Darling, clés observées) :
 *  - 0x40000193 : enregistrement de l'éditeur -> {error: 0, port: droit
 *    d'envoi vers un canal tenu par « launchd » (aucun événement n'y passe),
 *    events: [] (abonnements)} ;
 *  - 0x10000196 : message sans réponse (préfixe 0x1...) : rien n'est renvoyé,
 *    sinon la réponse serait prise pour un événement et relancerait tout. */
static uint32_t reply_stream_dict(const uint8_t *req, uint8_t *out, bool with_port)
{
    static uint32_t channel;
    uint32_t local;
    memcpy(&local, req + 12, 4);
    uint8_t *b = out + 24;
    if (with_port) {
        if (!channel) ipc_port_allocate(1 /* MACH_PORT_RIGHT_RECEIVE */, &channel);
        ipc_port_insert_right(channel, channel, 20 /* MAKE_SEND */);
        uint32_t one = 1;
        memcpy(out + 24, &one, 4);
        uint8_t *d = out + 28; /* mach_msg_port_descriptor_t */
        memset(d, 0, 12);
        memcpy(d, &channel, 4);
        d[10] = 17; /* MACH_MSG_TYPE_PORT_SEND */
        b = out + 40;
    }
    struct wr w = {b + 20, 0};
    w_int64(&w, "error", 0);
    if (with_port) {
        w_key(&w, "port");
        w_u32(&w, T_MACH_SEND);
    }
    w_key(&w, "events");
    w_u32(&w, T_ARRAY);
    w_u32(&w, 4); /* taille : le seul compte */
    w_u32(&w, 0); /* aucun élément */
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - out);
    uint32_t h[6] = {(with_port ? 0x80000000u : 0) | (18u << 8), total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

/* Tâches créées par runningboardd (OSLaunchdJob submitAndStart, requête 1000) :
 * l'application est lancée sur l'hôte par tools/lanceur.py. Clés de la réponse
 * lues dans les chaînes d'AppServerSupport. */
static struct { uint8_t uuid[16]; uint32_t pid, hote; char label[160], prog[512]; } taches[256];
static unsigned n_taches;

/* chaîne `key` du sous-dictionnaire dont les octets commencent en p (après le type) */
static const char *sous_chaine(const uint8_t *p, const uint8_t *end, const char *key)
{
    struct rd r = {p, end, NULL, 0, 0, 0};
    uint32_t dsize, count, t, n;
    if (!u32(&r, &dsize) || !u32(&r, &count)) return NULL;
    for (uint32_t i = 0; i < count && r.p < r.end; i++) {
        const char *k = (const char *)r.p;
        r.p += pad4((uint32_t)strnlen(k, (size_t)(r.end - r.p)) + 1);
        if (!strcmp(k, key)) {
            if (!u32(&r, &t) || t != T_STRING || !u32(&r, &n) || n > (size_t)(r.end - r.p) || !n || r.p[n - 1]) return NULL;
            return (const char *)r.p;
        }
        if (!skip(&r)) return NULL;
    }
    return NULL;
}

static unsigned tache_ajoute(uint32_t pid, const char *label, const char *prog)
{
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    unsigned k = n_taches++ % 256;
    memset(&taches[k], 0, sizeof taches[k]);
    if (getrandom(taches[k].uuid, 16, 0) != 16) memcpy(taches[k].uuid, &pid, 4);
    taches[k].pid = pid;
    snprintf(taches[k].label, sizeof taches[k].label, "%s", label);
    snprintf(taches[k].prog, sizeof taches[k].prog, "%s", prog);
    pthread_mutex_unlock(&m);
    return k;
}

/* Extension (OSLaunchdJob submitExtension, requête 0x3ef) : {handle: pid de
 * l'hôte, path: programme, overlay: {XPCService: {…}}}. Le dictionnaire
 * XPCService (arguments, environnement, services) passe par un fichier. */
static int extension_lance(const uint8_t *msg, uint32_t size)
{
    uint32_t t, len;
    const uint8_t *end, *p = dict_find(msg, size, "overlay", &t, &end);
    const char *prog = dict_string(msg, size, "path");
    if (!p || t != T_DICT || !prog) return -1;
    struct rd r = {p + 8, end, NULL, 0, 0, 0};
    if (p + 8 > end) return -1;
    uint32_t n;
    memcpy(&n, p + 4, 4);
    for (; n && r.p < r.end; n--) {
        const char *k = (const char *)r.p;
        r.p += pad4((uint32_t)strnlen(k, (size_t)(r.end - r.p)) + 1);
        if (!strcmp(k, "XPCService")) break;
        if (!skip(&r)) return -1;
    }
    if (!n || !u32(&r, &t) || t != T_DICT || r.p + 4 > r.end) return -1;
    memcpy(&len, r.p, 4);
    len += 4;
    if (len > (size_t)(r.end - r.p) || len > 12000) return -1;
    /* sans les clés du bac à sable d'Apple (Seatbelt n'existe pas ici, l'extension
     * s'arrêterait) : elle garde l'isolation du chargeur (sandbox.c) */
    uint8_t *copie = malloc(len);
    uint32_t pos = 8, nb = 0;
    struct rd q = {r.p + 8, r.p + len, NULL, 0, 0, 0};
    memcpy(&n, r.p + 4, 4);
    for (; n && q.p < q.end; n--) {
        const uint8_t *debut = q.p;
        q.p += pad4((uint32_t)strnlen((const char *)q.p, (size_t)(q.end - q.p)) + 1);
        if (q.p >= q.end || !skip(&q)) break;
        if (!strcmp((const char *)debut, "_SandboxProfile") || !strcmp((const char *)debut, "_OmitSandboxParameters")) continue;
        memcpy(copie + pos, debut, (size_t)(q.p - debut));
        pos += (uint32_t)(q.p - debut);
        nb++;
    }
    uint32_t tete[2] = {pos - 4, nb};
    memcpy(copie, tete, 8);
    static unsigned num;
    char f[64];
    snprintf(f, sizeof f, "/dev/shm/openmac.ext.%d.%u", getpid(), __atomic_add_fetch(&num, 1, __ATOMIC_RELAXED));
    int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) { free(copie); return -1; }
    bool ok = write(fd, copie, pos) == (ssize_t)pos;
    close(fd);
    free(copie);
    uint32_t pid = ok ? pont_lancer_app(prog, f, "/extension") : 0;
    unlink(f);
    if (!pid) return -1;
    unsigned k = tache_ajoute(pid, prog, prog);
    taches[k].hote = (uint32_t)dict_int(msg, size, "handle", 0);
    return (int)k;
}

static uint32_t reply_tache(const uint8_t *req, uint8_t *out, unsigned k, uint32_t moniteur)
{
    uint32_t local;
    memcpy(&local, req + 12, 4);
    uint8_t *b = out + 24;
    if (moniteur) { /* droit de réception du port de surveillance */
        uint32_t one = 1;
        memcpy(out + 24, &one, 4);
        memset(out + 28, 0, 12);
        memcpy(out + 28, &moniteur, 4);
        out[38] = 16; /* MACH_MSG_TYPE_PORT_RECEIVE */
        b = out + 40;
    }
    struct wr w = {b + 20, 0};
    w_key(&w, "job-handle"); w_u32(&w, T_UUID); memcpy(w.p, taches[k].uuid, 16); w.p += 16;
    w_key(&w, "instance"); w_u32(&w, T_UUID); memcpy(w.p, taches[k].uuid, 16); w.p += 16;
    w_int64(&w, "job-state", 1); /* en marche (observé) ; non signé, sinon lu 0 */
    w_i64(&w, "pid", taches[k].pid);
    w_string(&w, "program", taches[k].prog, strlen(taches[k].prog));
    if (moniteur) {
        w_key(&w, "monitor");
        w_u32(&w, T_MACH_RECV);
    }
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - out);
    uint32_t h[6] = {(moniteur ? 0x80000000u : 0) | (18u << 8), total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

/* Fin de l'application : message XPC sur le port de surveillance, avec un port de
 * réponse valide (le client s'en sert pour redemander la suite). */
struct guet { unsigned k; uint32_t pid, port; };
static void *guetteur(void *arg)
{
    struct guet g = *(struct guet *)arg;
    free(arg);
    int fd = (int)syscall(SYS_pidfd_open, g.pid, 0);
    if (fd >= 0) {
        int hi = fcntl(fd, F_DUPFD_CLOEXEC, 3000);
        if (hi >= 0) { close(fd); fd = hi; }
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        while (poll(&pf, 1, -1) < 0 && errno == EINTR) {}
        close(fd);
    }
    uint32_t rep = 0;
    ipc_port_allocate(1 /* MACH_PORT_RIGHT_RECEIVE */, &rep);
    ipc_port_insert_right(rep, rep, 21 /* MAKE_SEND_ONCE */);
    uint8_t m[1024] = {0}, *b = m + 24;
    struct wr w = {b + 20, 0};
    w_key(&w, "job-handle"); w_u32(&w, T_UUID); memcpy(w.p, taches[g.k].uuid, 16); w.p += 16;
    w_key(&w, "instance"); w_u32(&w, T_UUID); memcpy(w.p, taches[g.k].uuid, 16); w.p += 16;
    w_int64(&w, "job-state", 3); /* terminée */
    w_i64(&w, "pid", 0);
    w_i64(&w, "wait4-status", 0);
    w_int64(&w, "os-reason-ns", 0); /* aucune raison particulière, mais clés exigées */
    w_int64(&w, "os-reason-code", 0);
    w_int64(&w, "os-reason-flags", 0);
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - m);
    uint32_t h[6] = {18u | (17u << 8), total, rep, g.port, 0, 0x10000000};
    memcpy(m, h, 24);
    LOG(1, "launchd : processus %u terminé, annoncé sur %#x\n", g.pid, g.port);
    ipc_post_kernel_msg(g.port, m, total);
    return NULL;
}

static int tache_lance(const uint8_t *msg, uint32_t size)
{
    uint32_t t;
    const uint8_t *end, *p = dict_find(msg, size, "plist", &t, &end);
    if (!p || t != T_DICT) return -1;
    const char *label = sous_chaine(p, end, "Label"), *prog = sous_chaine(p, end, "Program"),
               *bid = sous_chaine(p, end, "CFBundleIdentifier");
    if (!label || !prog) return -1;
    uint32_t pid = pont_lancer_app(prog, label, bid ? bid : "");
    if (!pid) return -1;
    unsigned k = tache_ajoute(pid, label, prog);
    return (int)k;
}

/* Valeur `key` (type compris) d'un dictionnaire sérialisé [taille][nombre]… */
static const uint8_t *brut_valeur(const uint8_t *b, uint32_t len, const char *key, uint32_t *n)
{
    struct rd r = {b + 8, b + len, NULL, 0, 0, 0};
    uint32_t c;
    memcpy(&c, b + 4, 4);
    for (; c && r.p < r.end; c--) {
        const char *k = (const char *)r.p;
        r.p += pad4((uint32_t)strnlen(k, (size_t)(r.end - r.p)) + 1);
        const uint8_t *v = r.p;
        if (v >= r.end || !skip(&r)) return NULL;
        if (!strcmp(k, key)) { *n = (uint32_t)(r.p - v); return v; }
    }
    return NULL;
}

/* Propriétés d'une extension d'après son pid (OSLaunchdJob propertiesForPid,
 * requête 0x2c8) ; clés lues dans les chaînes d'AppServerSupport. */
static uint32_t reply_proprietes(const uint8_t *req, uint8_t *out, uint32_t pid)
{
    char f[64];
    snprintf(f, sizeof f, "/dev/shm/openmac.xpc.%u", pid);
    int fd = pid && pont_alive(pid) ? open(f, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return 0;
    uint8_t *x = malloc(12004);
    ssize_t len = read(fd, x, 12004);
    close(fd);
    if (len < 8 || *(uint32_t *)x + 4 != (uint32_t)len) { free(x); return 0; }
    uint32_t local, n;
    memcpy(&local, req + 12, 4);
    /* adresses des services de l'extension (_ManagedBy_Services) : droits d'envoi */
    char noms[8][160];
    uint32_t ports[8], np = 0, na;
    const uint8_t *arr = brut_valeur(x, (uint32_t)len, "_ManagedBy_Services", &na);
    if (arr && na >= 12 && *(const uint32_t *)arr == T_ARRAY) {
        uint32_t cnt = *(const uint32_t *)(arr + 8), off = 12;
        for (uint32_t i = 0; i < cnt && np < 8 && off + 8 <= na; i++) {
            uint32_t t = *(const uint32_t *)(arr + off), l = *(const uint32_t *)(arr + off + 4);
            if (t != T_STRING || !l || off + 8 + l > na) break;
            snprintf(noms[np], sizeof noms[np], "%.*s", (int)l - 1, (const char *)arr + off + 8);
            off += 8 + pad4(l);
            uint32_t rpid, rname;
            if (pont_lookup(noms[np], &rpid, &rname) == 0 && (ports[np] = ipc_pont_proxy(rpid, rname))) np++;
        }
    }
    uint8_t *b = out + 24;
    if (np) {
        memcpy(out + 24, &np, 4);
        for (uint32_t i = 0; i < np; i++) {
            uint8_t *d = out + 28 + 12 * i;
            memset(d, 0, 12);
            memcpy(d, &ports[i], 4);
            d[10] = 17; /* PORT_SEND */
        }
        b = out + 28 + 12 * np;
    }
    struct wr w = {b + 20, 0};
    w_int64(&w, "error", 0);
    w_key(&w, "attrs");
    w_u32(&w, T_DICT);
    uint8_t *sz = w.p;
    struct wr in = {w.p + 8, 0};
    const uint8_t *v = brut_valeur(x, (uint32_t)len, "_AdditionalProperties", &n);
    if (v) { w_key(&in, "additional-properties"); memcpy(in.p, v, n); in.p += n; }
    const char *pt = getenv("OPENMAC_PT"), *st = getenv("OPENMAC_ST");
    w_int64(&in, "process-type", pt ? atoi(pt) : 1);
    w_int64(&in, "service-type", st ? atoi(st) : 5); /* 5 : service XPC (1-2 démon, 3 ange, 4 application) */
    w_key(&in, "XPCExtensionXPCBundle"); w_u32(&in, T_BOOL); w_u32(&in, 1);
    for (unsigned t = 0; t < 256; t++) {
        if (taches[t].pid != pid) continue;
        const char *nom = strrchr(taches[t].prog, '/');
        nom = nom ? nom + 1 : taches[t].prog;
        w_string(&in, "Label", nom, strlen(nom)); /* exigée */
        w_string(&in, "label", nom, strlen(nom));
        w_string(&in, "program", taches[t].prog, strlen(taches[t].prog));
        w_string(&in, "path", taches[t].prog, strlen(taches[t].prog));
        if (taches[t].hote) w_i64(&in, "XPCExtensionHostPID", taches[t].hote);
        w_key(&in, "instance"); w_u32(&in, T_UUID); memcpy(in.p, taches[t].uuid, 16); in.p += 16;
        break;
    }
    if (np) {
        w_key(&in, "XPCServiceEndpoints");
        w_u32(&in, T_ARRAY); /* [{XPCServiceEndpointName, XPCServiceEndpointPort}] (clés de RunningBoard) */
        uint8_t *esz = in.p;
        struct wr e = {in.p + 8, 0};
        bool tableau = true;
        for (uint32_t i = 0; i < np; i++) {
            if (!tableau) w_key(&e, noms[i]);
            else e.n++;
            w_u32(&e, T_DICT); /* {XPCServiceEndpointName, endpoint, XPCServiceEndpointActive} */
            uint8_t *dsz = e.p;
            struct wr f = {e.p + 8, 0};
            w_string(&f, "XPCServiceEndpointName", noms[i], strlen(noms[i]));
            w_key(&f, "XPCServiceEndpointPort"); w_u32(&f, T_MACH_SEND);
            w_key(&f, "XPCServiceEndpointActive"); w_u32(&f, T_BOOL); w_u32(&f, 1);
            uint32_t ft[2] = {(uint32_t)(f.p - (dsz + 4)), f.n};
            memcpy(dsz, ft, 8);
            e.p = f.p;
        }
        uint32_t et[2] = {(uint32_t)(e.p - (esz + 4)), e.n};
        memcpy(esz, et, 8);
        in.p = e.p;
    }
    uint32_t tete[2] = {(uint32_t)(in.p - (sz + 4)), in.n};
    memcpy(sz, tete, 8);
    w.p = in.p;
    free(x);
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - out);
    uint32_t h[6] = {(np ? 0x80000000u : 0) | (18u << 8), total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

/* Services connus : nom -> port (créé à la première demande). WindowServer
 * n'est annoncé que si OPENMAC_WINDOWSERVER est défini (dialogue en cours de
 * reconstitution : sans lui, AppKit fonctionne sans serveur graphique).
 * org.openmac.test est un service inerte pour les tests. */
static struct { const char *name; int kobj; const char *env; uint32_t port; } services[] = {
    {"com.apple.windowserver.active", KOBJ_WINDOWSERVER, "OPENMAC_WINDOWSERVER", 0},
    {"org.openmac.test", KOBJ_VOUCHER, NULL, 0},
    {"com.apple.bsd.dirhelper", KOBJ_DIRHELPER, NULL, 0},
    {"com.apple.system.opendirectoryd.membership", KOBJ_OPENDIR, NULL, 0},
    /* sessions DiskArbitration sans aucun disque (filecoordinationd en exige une) */
    {"com.apple.DiskArbitration.diskarbitrationd", KOBJ_DISKARB, "OPENMAC_DISKARB", 0},
};

/* Services du processus (enregistrés ou déclarés), publiés par le pont. */
static struct { char name[128]; uint32_t port; bool given; } own[64];
static int n_own;

static int own_create(const char *name)
{
    uint32_t port = 0;
    if (n_own >= 64 || ipc_port_allocate(1 /* MACH_PORT_RIGHT_RECEIVE */, &port)) return -1;
    int k = n_own++;
    snprintf(own[k].name, sizeof own[k].name, "%s", name);
    own[k].port = port;
    ipc_port_set_service(port);
    pont_publish(name, port);
    return k;
}

/* Services déclarés d'avance (OPENMAC_SERVICES) : créés et publiés dès le
 * démarrage, pour que les autres processus les trouvent. */
void launchd_declare_services(void)
{
    const char *decl = getenv("OPENMAC_SERVICES"), *fb = getenv("OPENMAC_XPC_BRUT");
    int fd = fb ? open(fb, O_RDONLY | O_CLOEXEC) : -1;
    if (fd >= 0) {
        uint8_t *b = malloc(12004);
        ssize_t n = read(fd, b, 12004);
        close(fd);
        if (n >= 8 && *(uint32_t *)b + 4 == (uint32_t)n) {
            brut = b;
            brut_len = (uint32_t)n;
            /* gardé pour les demandes de propriétés (0x2c8) des autres processus */
            char f[64];
            snprintf(f, sizeof f, "/dev/shm/openmac.xpc.%d", getpid());
            unlink(f);
            if ((fd = open(f, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) >= 0) {
                if (write(fd, b, (size_t)n) < 0) {}
                close(fd);
            }
        }
    }
    for (const char *p = decl; p && *p;) {
        size_t l = strcspn(p, ",");
        char name[128];
        snprintf(name, sizeof name, "%.*s", (int)l, p);
        if (l) own_create(name);
        p += l + (p[l] == ',');
    }
}

uint32_t launchd_handle(const void *msgv, uint32_t size, void *reply, uint32_t cap)
{
    const uint8_t *msg = msgv;
    int32_t id;
    memcpy(&id, msg + 20, 4);
    char desc[2048];
    describe(msg, size, desc, sizeof desc);
    if (cap < 128) return 0;
    const char *name = dict_string(msg, size, "name");
    for (size_t i = 0; name && i < sizeof services / sizeof services[0]; i++) {
        if (strcmp(name, services[i].name) || (services[i].env && !getenv(services[i].env))) continue;
        if (!services[i].port) services[i].port = ipc_kobject_new(services[i].kobj);
        LOG(1, "launchd : requête %#x %s -> port %#x\n", id, desc, services[i].port);
        return reply_port_dict(msg, reply, services[i].port, false);
    }
    /* Services du processus lui-même : bootstrap_check_in (206) et
     * activation d'un point d'écoute XPC (805) remettent le droit de
     * réception ; les recherches suivantes du même nom donnent un droit
     * d'envoi vers ce port. */
    int k = -1;
    for (int i = 0; name && i < n_own; i++)
        if (!strcmp(own[i].name, name)) k = i;
    /* Services déclarés d'avance (MachServices du plist launchd du démon,
     * liste séparée par des virgules dans OPENMAC_SERVICES) : leur port
     * existe dès la première recherche, avant l'enregistrement. */
    bool declared = false;
    const char *decl = getenv("OPENMAC_SERVICES");
    if (name && decl) {
        size_t nl = strlen(name);
        for (const char *p = decl; *p;) {
            size_t l = strcspn(p, ",");
            if (l == nl && !strncmp(p, name, l)) declared = true;
            p += l + (p[l] == ',');
        }
    }
    if (name && (id == 0x400000ce || id == 0x40000325 || (declared && k < 0))) {
        if (k < 0) k = own_create(name);
        if (k >= 0 && id != 0x400000ce && id != 0x40000325) {
            /* première recherche d'un service déclaré : droit d'envoi */
        } else if (k >= 0) {
            own[k].given = true;
            LOG(1, "launchd : enregistrement du service %s -> port de réception %#x\n", name, own[k].port);
            return reply_port_dict(msg, reply, own[k].port, true);
        }
    }
    if (k >= 0 && !own[k].given && !strcmp(name, "com.apple.dock.server")) {
        /* Le Dock cherche son propre service avant de l'avoir pris : il s'attendrait
         * lui-même (60 s). Réponse « introuvable ». */
        return reply_error_dict(msg, reply, 113);
    }
    if (k >= 0) {
        ipc_port_insert_right(own[k].port, own[k].port, 20 /* MAKE_SEND */);
        LOG(1, "launchd : requête %#x %s -> service du processus %#x\n", id, desc, own[k].port);
        return reply_port_dict(msg, reply, own[k].port, false);
    }
    if (id == 0x400003e8) {
        int t = tache_lance(msg, size);
        LOG(1, "launchd : requête %#x (création de tâche) %s -> %s %u\n", id, desc, t < 0 ? "échec" : "processus", t < 0 ? 0 : taches[t].pid);
        return t < 0 ? reply_error_dict(msg, reply, 111) : reply_tache(msg, reply, (unsigned)t, 0);
    }
    if (id == 0x400003ef) {
        int t = extension_lance(msg, size);
        LOG(1, "launchd : requête %#x (extension) %s -> %s %u\n", id, desc, t < 0 ? "échec" : "processus", t < 0 ? 0 : taches[t].pid);
        return t < 0 ? reply_error_dict(msg, reply, 111) : reply_tache(msg, reply, (unsigned)t, 0);
    }
    if (id == 0x400002c8) {
        uint32_t n = reply_proprietes(msg, reply, (uint32_t)dict_int(msg, size, "pid", 0));
        if (n) {
            LOG(1, "launchd : requête %#x %s -> propriétés de l'extension (%u adresse(s))\n", id, desc, (((uint8_t *)reply)[3] & 0x80) ? *(uint32_t *)((uint8_t *)reply + 24) : 0);
            return n;
        }
    }
    if (id == 0x400003ee) { /* démarrage : la tâche tourne déjà */
        uint32_t ty;
        const uint8_t *e, *u = dict_find(msg, size, "job-handle", &ty, &e);
        for (unsigned t = 0; u && ty == T_UUID && u + 16 <= e && t < 256; t++)
            if (taches[t].pid && !memcmp(taches[t].uuid, u, 16) && pont_alive(taches[t].pid)) return reply_tache(msg, reply, t, 0);
    }
    if (id == 0x400003eb) { /* suppression d'une tâche terminée */
        uint32_t ty;
        const uint8_t *e, *u = dict_find(msg, size, "job-handle", &ty, &e);
        for (unsigned t = 0; u && ty == T_UUID && u + 16 <= e && t < 256; t++)
            if (taches[t].pid && !memcmp(taches[t].uuid, u, 16) && !pont_alive(taches[t].pid)) {
                taches[t].pid = 0;
                return reply_error_dict(msg, reply, 0);
            }
    }
    if (id == 0x400003e9) { /* surveillance d'une tâche */
        uint32_t ty, port = 0;
        const uint8_t *e, *u = dict_find(msg, size, "job-handle", &ty, &e);
        for (unsigned t = 0; u && ty == T_UUID && u + 16 <= e && t < 256; t++) {
            if (!taches[t].pid || memcmp(taches[t].uuid, u, 16) || !pont_alive(taches[t].pid)) continue;
            ipc_port_allocate(1 /* MACH_PORT_RIGHT_RECEIVE */, &port);
            ipc_port_insert_right(port, port, 20 /* MAKE_SEND */);
            LOG(1, "launchd : requête %#x %s -> surveillance du processus %u (port %#x)\n", id, desc, taches[t].pid, port);
            struct guet *g = malloc(sizeof *g);
            *g = (struct guet){t, taches[t].pid, port};
            pthread_t th;
            if (pthread_create(&th, NULL, guetteur, g) == 0) pthread_detach(th);
            return reply_tache(msg, reply, t, port);
        }
    }
    if (id == 0x400003f0) /* copyJobWithPid */
        for (unsigned t = 0; t < 256; t++)
            if (taches[t].pid && taches[t].pid == (uint32_t)dict_int(msg, size, "pid", 0) && pont_alive(taches[t].pid)) return reply_tache(msg, reply, t, 0);
    if (dict_string(msg, size, "stream")) {
        /* flux d'événements launchd (PublishesEvents, xpc_set_event_stream_handler) :
         * acceptés, aucun événement n'est émis */
        LOG(1, "launchd : requête %#x %s -> flux accepté\n", id, desc);
        if ((uint32_t)id >> 28 == 1) return 0;
        return reply_stream_dict(msg, reply, true);
    }
    if (id == 0x40000320 || id == 0x40000322 || id == 0x40000323) {
        /* Domaine XPC du processus (services XPC embarqués dans les
         * frameworks) : init (802), recherche des services (800), activation
         * (803). Acceptés ; aucun service embarqué n'est fourni. */
        LOG(1, "launchd : requête %#x (domaine du processus) -> accepté\n", id);
        return reply_error_dict(msg, reply, 0);
    }
    if (id == 0x400002c6 && name && !strncmp(name, "com.apple.WebKit.", 17)) {
        /* réglages d'un service à exemplaires multiples : l'exemplaire sera
         * demandé ensuite (0x324) ; n'en lancer aucun ici */
        LOG(1, "launchd : requête %#x %s -> acceptée\n", id, desc);
        return reply_error_dict(msg, reply, 0);
    }
    if (id == 0x400002ce && getenv("OPENMAC_XPC")) {
        LOG(1, "launchd : requête %#x %s -> propriétés du service XPC\n", id, desc);
        return reply_xpc_properties(msg, reply, getenv("OPENMAC_XPC"));
    }
    uint32_t rpid, rname;
    /* Alias : cfprefsd ne prend ici que le rôle d'agent (le choix du rôle
     * « démon système » dépend du contexte launchd réel) ; l'agent sert aussi
     * les demandes adressées au démon. */
    static const char *alias[][2] = {{"com.apple.cfprefsd.daemon", "com.apple.cfprefsd.agent"}};
    for (size_t i = 0; name && i < sizeof alias / sizeof alias[0]; i++)
        if (!strcmp(name, alias[i][0]) && pont_lookup(name, &rpid, &rname) != 0 &&
            pont_lookup(alias[i][1], &rpid, &rname) == 0) {
            uint32_t proxy = ipc_pont_proxy(rpid, rname);
            LOG(1, "launchd : %s servi par %s (processus %u)\n", name, alias[i][1], rpid);
            if (proxy) return reply_port_dict(msg, reply, proxy, false);
        }
    /* Service XPC à exemplaires multiples (_MultipleInstances) : chaque
     * « instance » (UUID non nul) est un processus distinct, publié sous
     * « nom#uuid » ; tools/lanceur.py refuse si le service n'en a pas. */
    uint32_t ut;
    const uint8_t *ue, *uv = name && id == 0x40000324 ? dict_find(msg, size, "instance", &ut, &ue) : NULL;
    if (uv && ut == T_UUID && uv + 16 <= ue) {
        static const uint8_t zero[16];
        char inst[200];
        int o = snprintf(inst, sizeof inst, "%.150s#", name);
        for (int i = 0; i < 16; i++) o += snprintf(inst + o, sizeof inst - (size_t)o, "%02x", uv[i]);
        if (memcmp(uv, zero, 16) && (pont_lookup(inst, &rpid, &rname) == 0 ||
                                      (pont_lancer(inst) && pont_lookup(inst, &rpid, &rname) == 0))) {
            uint32_t proxy = ipc_pont_proxy(rpid, rname);
            LOG(1, "launchd : requête %#x %s -> exemplaire %s du processus %u\n", id, desc, inst + strlen(name) + 1, rpid);
            if (proxy) return reply_port_dict(msg, reply, proxy, false);
        }
    }
    if (name && (pont_lookup(name, &rpid, &rname) == 0 ||
                 (pont_lancer(name) && pont_lookup(name, &rpid, &rname) == 0))) { /* service d'un autre processus openmac */
        uint32_t proxy = ipc_pont_proxy(rpid, rname);
        LOG(1, "launchd : requête %#x %s -> service du processus %u (port %#x, mandataire %#x)\n", id, desc, rpid,
            rname, proxy);
        if (proxy) return reply_port_dict(msg, reply, proxy, false);
    }
    /* Pas de Bluetooth ici : un port muet (messages jamais lus) plutôt qu'un
     * refus, que le client (audiomxd) redemanderait en boucle sans pause. */
    if (name && id == 0x40000324 && !strcmp(name, "com.apple.BluetoothServices")) {
        static uint32_t muet;
        if (!muet && ipc_port_allocate(1 /* RECEIVE */, &muet) == 0) ipc_port_insert_right(muet, muet, 20 /* MAKE_SEND */);
        if (muet) {
            LOG(1, "launchd : requête %#x %s -> port muet\n", id, desc);
            return reply_port_dict(msg, reply, muet, false);
        }
    }
    LOG(1, "launchd : requête %#x %s -> service introuvable\n", id, desc);
    return reply_error_dict(msg, reply, 113);
}

/*
 * opendirectoryd (com.apple.system.opendirectoryd.membership) : traduction
 * d'identités pour Libinfo (mbr_uid_to_uuid...). Comme le opendirectoryd de
 * Darling : UUID « de compatibilité » = préfixe fixe + identifiant (gros
 * boutiste) dans les 4 derniers octets ; comptes lus dans /etc/passwd et
 * /etc/group (ceux du volume Données de macOS).
 */
#define ID_UID 0
#define ID_GID 1
#define ID_USERNAME 4
#define ID_GROUPNAME 5
#define ID_UUID 6
#define ID_UID_OR_GID 7
static const uint8_t user_prefix[12] = {0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa};
static const uint8_t group_prefix[12] = {0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef};
static const uint8_t unknown_gid_prefix[12] = {0xaa, 0xaa, 0xbb, 0xbb, 0xcc, 0xcc, 0xdd, 0xdd, 0xee, 0xee, 0xff, 0xff};

/* Cherche `name` (ou l'identifiant `id` si name == NULL) dans un fichier de
 * comptes au format nom:mdp:id:... ; renvoie l'identifiant ou -1. */
static int64_t account_lookup(const char *file, const char *name, int64_t id)
{
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    char line[1024];
    int64_t found = -1;
    while (found < 0 && fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        char *c1 = strchr(line, ':'), *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c2) continue;
        *c1 = 0;
        long v = strtol(c2 + 1, NULL, 10);
        if (name ? !strcmp(line, name) : v == id) found = v;
    }
    fclose(f);
    return found;
}

static uint32_t od_reply(const uint8_t *req, uint8_t *out, const void *ident, uint32_t n, int rectype)
{
    uint32_t local;
    memcpy(&local, req + 12, 4);
    uint8_t *b = out + 24;
    struct wr w = {b + 20, 0};
    w_data(&w, "identifier", ident, n);
    w_i64(&w, "rectype", rectype);
    w_i64(&w, "error", 0);
    uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
    memcpy(b, hdr, sizeof hdr);
    uint32_t total = (uint32_t)(w.p - out);
    uint32_t h[6] = {18u << 8, total, 0, local, 0, 0x20000000};
    memcpy(out, h, 24);
    return total;
}

uint32_t opendirectory_handle(const void *msgv, uint32_t size, void *reply, uint32_t cap)
{
    const uint8_t *msg = msgv;
    char desc[2048];
    describe(msg, size, desc, sizeof desc);
    if (cap < 256) return 0;
    const char *rpc = dict_string(msg, size, "rpc_name");
    uint32_t ilen = 0;
    const uint8_t *ident = dict_data(msg, size, "identifier", &ilen);
    int64_t type = dict_int(msg, size, "type", -1), want = dict_int(msg, size, "requesting", -1);
    uint32_t r = 0;
    if (rpc && !strcmp(rpc, "mbr_identifier_translate") && ident) {
        uint8_t uu[16];
        if ((type == ID_UID || type == ID_GID) && want == ID_UUID && ilen == 4) {
            uint32_t id, be;
            memcpy(&id, ident, 4);
            be = __builtin_bswap32(id);
            bool known = type == ID_UID || account_lookup("/etc/group", NULL, id) >= 0;
            memcpy(uu, type == ID_UID ? user_prefix : known ? group_prefix : unknown_gid_prefix, 12);
            memcpy(uu + 12, &be, 4);
            r = od_reply(msg, reply, uu, 16, type == ID_UID ? 1 : 2);
        } else if ((type == ID_USERNAME || type == ID_GROUPNAME) && want == ID_UUID) {
            char name[256];
            snprintf(name, sizeof name, "%.*s", (int)ilen, (const char *)ident);
            int64_t id = account_lookup(type == ID_USERNAME ? "/etc/passwd" : "/etc/group", name, 0);
            if (id >= 0) {
                uint32_t be = __builtin_bswap32((uint32_t)id);
                memcpy(uu, type == ID_USERNAME ? user_prefix : group_prefix, 12);
                memcpy(uu + 12, &be, 4);
                r = od_reply(msg, reply, uu, 16, type == ID_USERNAME ? 1 : 2);
            } else {
                r = reply_error_dict(msg, reply, 2 /* ENOENT */);
            }
        } else if (type == ID_UUID && ilen == 16 &&
                   (want == ID_UID || want == ID_GID || want == ID_UID_OR_GID)) {
            uint32_t be, id;
            memcpy(&be, ident + 12, 4);
            id = __builtin_bswap32(be);
            int rec = !memcmp(ident, user_prefix, 12) ? 1
                    : (!memcmp(ident, group_prefix, 12) || !memcmp(ident, unknown_gid_prefix, 12)) ? 2 : 0;
            if (!rec || (want == ID_UID && rec != 1) || (want == ID_GID && rec != 2))
                r = reply_error_dict(msg, reply, 2);
            else
                r = od_reply(msg, reply, &id, 4, rec);
        }
    } else if (rpc && !strcmp(rpc, "mbr_check_membership")) {
        /* Comme Darling : appartenance toujours accordée. */
        uint32_t local;
        memcpy(&local, msg + 12, 4);
        uint8_t *b = (uint8_t *)reply + 24;
        struct wr w = {b + 20, 0};
        w_key(&w, "ismember");
        w_u32(&w, T_BOOL);
        w_u32(&w, 1);
        w_i64(&w, "error", 0);
        uint32_t hdr[5] = {XPC_MAGIC, 5, T_DICT, (uint32_t)(w.p - (b + 16)), w.n};
        memcpy(b, hdr, sizeof hdr);
        r = (uint32_t)(w.p - (uint8_t *)reply);
        uint32_t h[6] = {18u << 8, r, 0, local, 0, 0x20000000};
        memcpy(reply, h, 24);
    }
    if (!r) r = reply_error_dict(msg, reply, 78 /* ENOSYS */);
    LOG(1, "opendirectoryd : %s -> %s\n", desc, r > 64 ? "réponse" : "erreur");
    return r;
}
