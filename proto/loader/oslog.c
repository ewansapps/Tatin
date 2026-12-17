/*
 * Diagnostic : messages os_log des bibliothèques Apple affichés sur la sortie
 * d'erreur (sans logd, ils sont perdus).
 *
 * OPENMAC_OSLOG=adresse,adresse... (fonctions _os_log_impl, _os_log_error_impl,
 * _os_log_debug_impl, _os_log_fault_impl du cache ; tools/oslog-addrs.sh les
 * calcule d'après les symboles) : un point d'arrêt (int3) est posé au début
 * de chacune ; à l'arrêt, le message est décodé et affiché, puis la fonction
 * est sautée (retour immédiat). Signature commune :
 *   (dso, log, type, format, tampon, taille)
 * Tampon : résumé (1 octet), nombre d'arguments (1), puis par argument un
 * descripteur (type dans les 4 bits hauts : 0 scalaire, 2 chaîne, 3 pointeur,
 * 4 objet...), une taille (1) et la valeur.
 */
#include "common.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <pthread.h>

static uint64_t hooks[8];
static int n_hooks;
static uint64_t tous_niveaux; /* OPENMAC_OSLOG_TOUT=adresse d'os_log_type_enabled : messages de débogage compris */

/* Points de trace (OPENMAC_TRACE=adresse,...) : à l'entrée de la fonction, ses
 * six premiers arguments sont affichés, puis l'instruction d'origine est
 * exécutée en pas à pas (drapeau TF) et le point d'arrêt reposé. */
static uint64_t traces[16];
static uint8_t trace_orig[16];
static int n_traces;
static __thread int rearm = -1;
static __thread uint64_t rearm_ret;
static __thread int steps_left;  /* OPENMAC_TRACE_PAS : instructions suivies après l'entrée */  /* point de retour à retirer après pas à pas */
/* retours attendus : adresse, octet d'origine, fonction, pointeur de pile */
static struct { uint64_t at, fn, sp, arg1; uint8_t orig; bool used; } rets[64];
static pthread_mutex_t rets_lock = PTHREAD_MUTEX_INITIALIZER;

static void poke(uint64_t a, uint8_t v)
{
    uint64_t page = a & ~0xfffull;
    mprotect((void *)page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC);
    *(volatile uint8_t *)a = v;
    mprotect((void *)page, 8192, PROT_READ | PROT_EXEC);
}

static bool readable(uint64_t a) { return a >= 0x1000 && a < 0x800000000000ull; }

static bool peek(uint64_t a, void *out, size_t n)
{
    struct iovec l = {out, n}, r = {(void *)a, n};
    return readable(a) && process_vm_readv(gettid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}

/* Texte d'une CFString (disposition publique de CFString.c : drapeaux à +8,
 * type 7 dans les bits 8 à 17 ; contenu en ligne ou pointé). */
static bool cfstring(uint64_t a, char *out, size_t cap)
{
    uint64_t w[4];
    if ((a & 7) || !peek(a, w, 32) || ((w[1] >> 8) & 0x3ff) != 7) return false;
    uint32_t fl = w[1] & 0xff;
    uint64_t data, len;
    uint8_t lb = 0;
    if (!(fl & 0x60)) { /* contenu en ligne */
        data = a + 16;
        if (fl & 0x04) { if (!peek(data, &lb, 1)) return false; len = lb; data++; }
        else { len = w[2]; data += 8; }
    } else {
        data = w[2];
        if (fl & 0x04) { if (!peek(data, &lb, 1)) return false; len = lb; data++; }
        else len = w[3];
    }
    size_t o = 0;
    for (uint64_t i = 0; i < len && o + 4 < cap; i++) {
        uint16_t c = 0;
        if (!peek(data + i * ((fl & 0x10) ? 2 : 1), &c, (fl & 0x10) ? 2 : 1)) return false;
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xc0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xe0 | c >> 12); out[o++] = (char)(0x80 | ((c >> 6) & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
    return true;
}

/* Objet : texte si c'est une chaîne ; sinon les chaînes de ses premiers
 * champs (NSException : nom, raison ; NSError : domaine). */
static void describe(uint64_t a, char *out, size_t cap)
{
    if (cfstring(a, out, cap)) return;
    /* chaîne native Swift (__StringStorage) : longueur à +24, UTF-8 à +32 */
    uint64_t sw[4];
    if (!(a & 7) && peek(a, sw, 32) && (sw[3] >> 60) && (sw[3] & 0xffffffffffffull) > 0 && (sw[3] & 0xffffffffffffull) < 8192) {
        size_t n = sw[3] & 0xffffffffffffull, k = 0;
        if (n > cap - 1) n = cap - 1;
        if (peek(a + 32, out, n)) {
            while (k < n && ((unsigned char)out[k] >= 32 || out[k] == '\n' || out[k] == '\t')) k++;
            out[n] = 0;
            if (k == n) return;
        }
    }
    size_t o = (size_t)snprintf(out, cap, "<objet %#lx", a);
    uint64_t essai;
    if (a && !(a & 7) && !peek(a, &essai, 8)) o += (size_t)snprintf(out + o, cap - o, " illisible : %s", strerror(errno));
    uint64_t f[5];
    char t[400];
    if (!(a & 7) && peek(a, f, sizeof f))
        for (int i = 1; i < 5; i++)
            if (cfstring(f[i], t, sizeof t) && o < cap) o += (size_t)snprintf(out + o, cap - o, " \"%s\"", t);
            else if (f[i] && (int64_t)f[i] > -100000 && (int64_t)f[i] < 100000 && o < cap)
                o += (size_t)snprintf(out + o, cap - o, " %ld", (long)f[i]); /* ex. code d'un NSError */
    uint64_t b[12]; /* OPENMAC_OBJ_BRUT : premiers mots, et mots de l'objet pointé par chacun */
    if (getenv("OPENMAC_OBJ_BRUT") && !(a & 7) && peek(a, b, 64))
        for (int i = 0; i < 8 && o < cap; i++) {
            char q[65] = "";
            if (peek(b[i], q, 64)) for (int j = 0; j < 64; j++) if (q[j] < 32) q[j] = '.';
            q[64] = 0;
            o += (size_t)snprintf(out + o, cap - o, "\n   +%d %#lx %s", i * 8, b[i], q);
        }
    if (o < cap) snprintf(out + o, cap - o, ">");
}

static void decode(const char *fmt, const uint8_t *buf, uint32_t size, char *out, size_t cap)
{
    size_t o = 0;
    uint32_t pos = 2, nargs = size >= 2 ? buf[1] : 0, used = 0;
#define PUT(...) do { int n_ = snprintf(out + o, o < cap ? cap - o : 0, __VA_ARGS__); if (n_ > 0) o += (size_t)n_; } while (0)
    for (const char *p = fmt; *p && o + 1 < cap; p++) {
        if (*p != '%') { out[o++] = *p; continue; }
        if (p[1] == '%') { out[o++] = '%'; p++; continue; }
        p++;
        if (*p == '{') { while (*p && *p != '}') p++; if (*p) p++; }
        while (*p && strchr("-+ #0123456789.*hlqjztL", *p)) p++; /* drapeaux, largeur, taille */
        char conv = *p;
        if (!conv) break;
        if (used >= nargs || pos + 2 > size) { PUT("<?>"); continue; }
        uint8_t desc = buf[pos], len = buf[pos + 1];
        const uint8_t *v = buf + pos + 2;
        pos += 2u + len;
        used++;
        if (pos > size) { PUT("<?>"); break; }
        uint64_t x = 0;
        memcpy(&x, v, len < 8 ? len : 8);
        int kind = desc >> 4;
        if (kind == 2 && (conv == 's' || conv == 'S')) {
            if (readable(x)) PUT("%.200s", (const char *)x); else PUT("(null)");
        } else if (kind == 4 || conv == '@') {
            char t[1200];
            describe(x, t, sizeof t);
            PUT("%s", t);
        } else if (desc & 0x1 && kind != 0) {
            PUT("<privé>");
        } else if (conv == 'd' || conv == 'i') {
            PUT("%ld", len == 4 ? (long)(int32_t)x : (long)x);
        } else if (conv == 'c') {
            PUT("%c", (int)x);
        } else if (conv == 'f' || conv == 'g' || conv == 'e') {
            double d;
            memcpy(&d, &x, 8);
            PUT("%g", d);
        } else if (conv == 'x' || conv == 'X' || conv == 'p') {
            PUT("%#lx", x);
        } else {
            PUT("%lu", x);
        }
    }
    out[o < cap ? o : cap - 1] = 0;
#undef PUT
}

static void on_trap(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    greg_t *r = uc->uc_mcontext.gregs;
    uint64_t at = (uint64_t)r[REG_RIP] - 1;
    for (int i = 0; i < n_hooks; i++) {
        if (hooks[i] != at) continue;
        if (at == tous_niveaux) { /* os_log_type_enabled -> oui */
            r[REG_RAX] = 1;
            r[REG_RIP] = (greg_t) * (uint64_t *)r[REG_RSP];
            r[REG_RSP] += 8;
            return;
        }
        allow_host();
        static const char *types[] = {"défaut", "info", "?", "?", "?", "?", "?", "?", "?", "?", "?", "?", "?", "?",
                                      "?", "?", "erreur", "faute"};
        uint64_t type = (uint64_t)r[REG_RDX], fmt = (uint64_t)r[REG_RCX], buf = (uint64_t)r[REG_R8];
        uint32_t size = (uint32_t)r[REG_R9];
        char msg[1024] = "";
        if (readable(fmt)) decode((const char *)fmt, readable(buf) ? (const uint8_t *)buf : (const uint8_t *)"", readable(buf) ? size : 0, msg, sizeof msg);
        fprintf(stderr, "[os_log %s] %s\n", type == 2 ? "débogage" : type < 18 ? types[type] : "?", msg);
        /* retour immédiat de la fonction */
        uint64_t ret = *(uint64_t *)r[REG_RSP];
        r[REG_RSP] += 8;
        r[REG_RIP] = (greg_t)ret;
        r[REG_RAX] = 0;
        block_apple();
        return;
    }
    if (rearm != -1 && (r[REG_EFL] & 0x100)) { /* fin du pas à pas : point de trace reposé */
        allow_host();
        if (steps_left > 0) {
            steps_left--;
            fprintf(stderr, "    pas rip=%#llx rax=%#llx rbx=%#llx rcx=%#llx rdx=%#llx rdi=%#llx rsi=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx\n",
                    (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RBX],
                    (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_RDI],
                    (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_R12], (unsigned long long)r[REG_R13],
                    (unsigned long long)r[REG_R14], (unsigned long long)r[REG_R15]);
            if (rearm != -2) { poke(traces[rearm], 0xcc); rearm = -2; }
            block_apple();
            return;
        }
        if (rearm >= 0) poke(traces[rearm], 0xcc);
        rearm = -1;
        rearm_ret = 0;
        r[REG_EFL] &= ~0x100;
        block_apple();
        return;
    }
    /* retour d'une fonction tracée : valeur affichée, octet d'origine remis */
    pthread_mutex_lock(&rets_lock);
    for (int i = 0; i < 64; i++) {
        if (!rets[i].used || rets[i].at != at || rets[i].sp != (uint64_t)r[REG_RSP]) continue;
        allow_host();
        fprintf(stderr, "[openmac %x] trace %#lx(%#lx...) -> %#llx\n", t_thread_port, rets[i].fn, rets[i].arg1,
                (unsigned long long)r[REG_RAX]);
        if (getenv("OPENMAC_TRACE_OBJ")) { /* valeur rendue par référence (rdx) */
            uint64_t v = 0, w[12] = {0};
            char t[300] = "";
            if (peek(rets[i].arg1, &v, 8)) describe(v, t, sizeof t);
            fprintf(stderr, "    *rdx = %#lx %s\n", v, t);
            if (peek(v, w, sizeof w)) for (int k = 0; k < 12; k += 4) fprintf(stderr, "      %#18lx %#18lx %#18lx %#18lx\n", w[k], w[k + 1], w[k + 2], w[k + 3]);
        }
        if (getenv("OPENMAC_TRACE_DUMPRET") && readable((uint64_t)r[REG_RAX] & ~0xfull)) { /* objet renvoyé */
            const uint64_t *q = (const uint64_t *)((uint64_t)r[REG_RAX] & ~0x7ull);
            int n = (int)strtol(getenv("OPENMAC_TRACE_DUMPRET"), NULL, 0) / 8;
            for (int k = 0; k < n; k += 4)
                fprintf(stderr, "    +%#05x : %#18lx %#18lx %#18lx %#18lx\n", k * 8, q[k], q[k + 1], q[k + 2], q[k + 3]);
        }
        uint8_t orig = rets[i].orig;
        rets[i].used = false;
        bool other = false;
        for (int j = 0; j < 64; j++) if (rets[j].used && rets[j].at == at) other = true;
        if (!other) poke(at, orig);
        pthread_mutex_unlock(&rets_lock);
        r[REG_RIP] = (greg_t)at;
        block_apple();
        return;
    }
    pthread_mutex_unlock(&rets_lock);
    for (int i = 0; i < n_traces; i++) {
        if (traces[i] != at) continue;
        allow_host();
        fprintf(stderr, "[openmac %x] trace %#lx (%#llx, %#llx, %#llx, %#llx, %#llx, %#llx) retour %#lx\n", t_thread_port, at,
                (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDX],
                (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9],
                *(uint64_t *)r[REG_RSP]);
        if (getenv("OPENMAC_TRACE_OBJ")) { /* objet en rdx (ex. domaine d'une NSError) et pile */
            char t[300];
            describe((uint64_t)r[REG_RDX], t, sizeof t);
            char t2[300];
            describe((uint64_t)r[REG_RCX], t2, sizeof t2);
            fprintf(stderr, "    objet %s ; rcx %s ; pile", t, t2);
            uint64_t fp = (uint64_t)r[REG_RBP], f2[2];
            for (int k = 0; k < 14 && peek(fp, f2, 16) && f2[1]; k++, fp = f2[0]) fprintf(stderr, " %#lx", f2[1]);
            fprintf(stderr, "\n");
        }
        if (getenv("OPENMAC_TRACE_PILE")) { /* arguments passés sur la pile (7e et suivants) et r8, r9 */
            char t[300];
            describe((uint64_t)r[REG_R8], t, sizeof t);
            fprintf(stderr, "    r8 %s", t);
            describe((uint64_t)r[REG_R9], t, sizeof t);
            fprintf(stderr, " ; r9 %s\n", t);
            const uint64_t *sp = (const uint64_t *)r[REG_RSP];
            for (int k = 1; k <= atoi(getenv("OPENMAC_TRACE_PILE")) && k < 12; k++) {
                describe(sp[k], t, sizeof t);
                fprintf(stderr, "    pile[%d] %#lx %s\n", k, sp[k], t);
            }
        }
        if (getenv("OPENMAC_TRACE_STR")) { /* arguments chaînes (rdi, rsi, rdx) */
            const greg_t regs3[3] = {r[REG_RDI], r[REG_RSI], r[REG_RDX]};
            for (int k = 0; k < 3; k++)
                if (readable((uint64_t)regs3[k]) && peek((uint64_t)regs3[k], (char[1]){0}, 1) &&
                    ((const char *)regs3[k])[0] >= 0x20 && ((const char *)regs3[k])[0] < 0x7f)
                    fprintf(stderr, "    arg%d « %.60s »\n", k, (const char *)regs3[k]);
        }
        greg_t cible = getenv("OPENMAC_TRACE_RDX") ? r[REG_RDX] : r[REG_RDI];
        if (getenv("OPENMAC_TRACE_DUMP") && readable((uint64_t)cible)) { /* objet pointé par rdi (ou rdx) */
            const uint64_t *q = (const uint64_t *)cible;
            int n = (int)strtol(getenv("OPENMAC_TRACE_DUMP"), NULL, 0) / 8;
            for (int k = 0; k < n; k += 4)
                fprintf(stderr, "    +%#05x : %#18lx %#18lx %#18lx %#18lx\n", k * 8, q[k], q[k + 1], q[k + 2], q[k + 3]);
        }
        uint64_t ret = *(uint64_t *)r[REG_RSP];
        pthread_mutex_lock(&rets_lock);
        for (int k = 0; k < 64; k++) if (!rets[k].used) {
            bool have = false;
            uint8_t o = *(uint8_t *)ret;
            for (int j = 0; j < 64; j++) if (rets[j].used && rets[j].at == ret) { have = true; o = rets[j].orig; }
            rets[k] = (typeof(rets[k])){ret, at, (uint64_t)r[REG_RSP] + 8, (uint64_t)(getenv("OPENMAC_TRACE_OBJ") ? r[REG_RDX] : r[REG_RDI]), o, true};
            if (!have) poke(ret, 0xcc);
            break;
        }
        pthread_mutex_unlock(&rets_lock);
        poke(at, trace_orig[i]);
        r[REG_RIP] = (greg_t)at;
        r[REG_EFL] |= 0x100;
        rearm = i;
        if (getenv("OPENMAC_TRACE_MEM")) { /* mémoire désignée par le troisième argument (N mots de 64 bits) */
            const uint64_t *m = (const uint64_t *)r[REG_RDX];
            char b[900] = "";
            for (int k = 0; k < atoi(getenv("OPENMAC_TRACE_MEM")) && k < 40; k++) snprintf(b + strlen(b), sizeof b - strlen(b), " %#lx", m[k]);
            LOG(0, "    mémoire :%s\n", b);
        }
        if (getenv("OPENMAC_TRACE_PAS")) steps_left = (int)strtol(getenv("OPENMAC_TRACE_PAS"), NULL, 0);
        block_apple();
        return;
    }
    trap_fault(sig, si, ucv);
}

void oslog_install(void)
{
    const char *tr = getenv("OPENMAC_TRACE");
    for (const char *p = tr; p && *p && n_traces < 16;) {
        uint64_t a = strtoull(p, (char **)&p, 0);
        if (a) { traces[n_traces] = a; trace_orig[n_traces] = *(uint8_t *)a; poke(a, 0xcc); n_traces++; }
        while (*p == ',' || *p == ' ') p++;
    }
    const char *e = getenv("OPENMAC_OSLOG");
    if (!e && n_traces) {
        struct sigaction sa = {0};
        sa.sa_sigaction = on_trap;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTRAP, &sa, NULL);
    }
    if (!e) return;
    for (const char *p = e; *p && n_hooks < 8;) {
        uint64_t a = strtoull(p, (char **)&p, 0);
        if (a) hooks[n_hooks++] = a;
        while (*p == ',' || *p == ' ') p++;
    }
    const char *t = getenv("OPENMAC_OSLOG_TOUT");
    if (t && n_hooks < 8) hooks[n_hooks++] = tous_niveaux = strtoull(t, NULL, 0);
    for (int i = 0; i < n_hooks; i++) {
        uint8_t *a = (uint8_t *)hooks[i];
        uint64_t page = hooks[i] & ~0xfffull;
        if (mprotect((void *)page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC)) { LOG(0, "os_log : point d'arrêt impossible en %p\n", a); continue; }
        *a = 0xcc;
        mprotect((void *)page, 8192, PROT_READ | PROT_EXEC);
    }
    struct sigaction sa = {0};
    sa.sa_sigaction = on_trap;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTRAP, &sa, NULL);
    LOG(1, "os_log : %d point(s) d'arrêt\n", n_hooks);
}
