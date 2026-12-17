/*
 * Pont entre processus openmac : transport des messages Mach d'un processus
 * à l'autre et annuaire des services.
 *
 * Chaque processus écoute sur un socket Unix abstrait « openmac/p/<pid> » ;
 * une trame (format dans ipc.c : en-tête, message, table d'identités de
 * ports, données hors ligne) commence par sa longueur. Un thread lit chaque
 * connexion entrante et remet les trames à ipc_pont_receive. Les connexions
 * sortantes sont gardées par processus destinataire.
 *
 * Annuaire : un service enregistré (bootstrap_check_in, MachServices
 * déclarés) est publié par un socket abstrait « openmac/s/<nom> » ; s'y
 * connecter renvoie {pid, nom du port}. Les sockets abstraits ne dépendent
 * pas du système de fichiers : ils traversent le chroot de la sandbox (pas
 * d'espace de noms réseau séparé).
 */
#include "common.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static socklen_t abstract_addr(struct sockaddr_un *a, const char *kind, const char *name)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "openmac/%s/%s", kind, name);
    if (n < 0 || n >= (int)sizeof a->sun_path - 1) n = (int)sizeof a->sun_path - 2;
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
}

static bool read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t r = read(fd, p, len);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        len -= (size_t)r;
    }
    return true;
}

static bool write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t r = write(fd, p, len);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        len -= (size_t)r;
    }
    return true;
}

static void start_thread(void *(*fn)(void *), void *arg)
{
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, fn, arg);
    pthread_attr_destroy(&at);
}

/* ---- réception ---- */

static void *reader(void *arg)
{
    int fd = (int)(intptr_t)arg;
    struct ucred cr;
    socklen_t cl = sizeof cr;
    uint32_t peer = getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) == 0 ? (uint32_t)cr.pid : 0;
    bool frames = false;
    for (;;) {
        uint32_t len;
        if (!read_all(fd, &len, 4) || len < 8 || len > (512u << 20)) break;
        uint8_t *f = malloc(len);
        if (!f) break;
        memcpy(f, &len, 4);
        if (!read_all(fd, f + 4, len - 4)) { free(f); break; }
        ipc_pont_receive(f, len);
        free(f);
        frames = true;
    }
    close(fd);
    /* connexion fermée : le processus est-il mort ? ses ports deviennent des noms morts.
     * Pas pour une connexion vide : c'est une sonde pont_alive, et y répondre
     * par une sonde relancerait l'autre côté sans fin. */
    /* Un processus en train de finir peut écouter encore un instant : on insiste. */
    for (int i = 0; frames && peer && i < 40; i++, usleep(50000))
        if (!pont_alive(peer)) { ipc_pont_process_died(peer); break; }
    return NULL;
}

static void *listener(void *arg)
{
    int ls = (int)(intptr_t)arg;
    for (;;) {
        int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) { if (errno == EINTR) continue; break; }
        start_thread(reader, (void *)(intptr_t)c);
    }
    return NULL;
}

static int listen_on(const char *kind, const char *name)
{
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un a;
    socklen_t l = abstract_addr(&a, kind, name);
    if (bind(s, (struct sockaddr *)&a, l) || listen(s, 64)) { close(s); return -1; }
    return s;
}

static int listen_fd = -1;
void pont_init(void)
{
    char me[16];
    snprintf(me, sizeof me, "%d", getpid());
    int s = listen_on("p", me);
    if (s < 0) { LOG(0, "pont : écoute impossible (%s)\n", strerror(errno)); return; }
    /* hors de la plage des descripteurs du programme macOS */
    int hi = fcntl(s, F_DUPFD_CLOEXEC, 3000);
    if (hi >= 0) { close(s); s = hi; }
    listen_fd = s;
    start_thread(listener, (void *)(intptr_t)s);
    LOG(1, "pont : processus %s à l'écoute\n", me);
}

/* ---- envoi ---- */

#define MAX_CONNS 1024
static struct { uint32_t pid; int fd; } conns[MAX_CONNS];
static int n_conns;
static pthread_mutex_t conns_lock = PTHREAD_MUTEX_INITIALIZER;

void pont_after_fork(void)
{
    conns_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    for (int i = 0; i < n_conns; i++) if (conns[i].fd >= 0) close(conns[i].fd);
    n_conns = 0;
    if (listen_fd >= 0) close(listen_fd); /* celui du parent */
    pont_init();
}

static int connect_to(const char *kind, const char *name)
{
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un a;
    socklen_t l = abstract_addr(&a, kind, name);
    if (connect(s, (struct sockaddr *)&a, l)) { close(s); return -1; }
    int hi = fcntl(s, F_DUPFD_CLOEXEC, 3000);
    if (hi >= 0) { close(s); s = hi; }
    return s;
}

/* Rend les places des processus terminés (connexion fermée de l'autre côté).
 * Sans cela, un service ne pouvait plus répondre à personne après 64
 * correspondants : notifyd muet, plus aucune application ne s'ouvrait. */
static void menage_locked(void)
{
    int j = 0;
    for (int i = 0; i < n_conns; i++) {
        struct pollfd pf = {.fd = conns[i].fd, .events = POLLRDHUP};
        if (conns[i].fd >= 0 && poll(&pf, 1, 0) > 0 && (pf.revents & (POLLHUP | POLLRDHUP | POLLERR | POLLNVAL))) {
            close(conns[i].fd);
            conns[i].fd = -1;
        }
        if (conns[i].fd >= 0) conns[j++] = conns[i];
    }
    n_conns = j;
}

int pont_send(uint32_t pid, const void *frame, uint32_t len)
{
    pthread_mutex_lock(&conns_lock);
    int k = -1;
    for (int i = 0; i < n_conns; i++)
        if (conns[i].pid == pid) k = i;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (k < 0 || conns[k].fd < 0) {
            char p[16];
            snprintf(p, sizeof p, "%u", pid);
            int fd = connect_to("p", p);
            if (fd < 0) break;
            if (k < 0) {
                menage_locked();
                if (n_conns >= MAX_CONNS) { close(fd); LOG(0, "pont : trop de correspondants\n"); break; }
                k = n_conns++;
                conns[k].pid = pid;
            }
            conns[k].fd = fd;
        }
        if (write_all(conns[k].fd, frame, len)) { pthread_mutex_unlock(&conns_lock); return 0; }
        close(conns[k].fd);
        conns[k].fd = -1;
    }
    pthread_mutex_unlock(&conns_lock);
    return -1;
}

/* Le processus `pid` est-il un processus openmac vivant (à l'écoute) ? */
bool pont_alive(uint32_t pid)
{
    char p[16];
    snprintf(p, sizeof p, "%u", pid);
    int fd = connect_to("p", p);
    if (fd < 0) return false;
    close(fd);
    return true;
}

/* ---- annuaire ---- */

struct svc { int fd; uint32_t port; };

static void *svc_listener(void *arg)
{
    struct svc *v = arg;
    uint32_t ans[2] = {(uint32_t)getpid(), v->port};
    for (;;) {
        int c = accept4(v->fd, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) { if (errno == EINTR) continue; break; }
        if (!write_all(c, ans, sizeof ans)) { /* client parti */ }
        close(c);
    }
    return NULL;
}

void pont_publish(const char *service, uint32_t port)
{
    char inst[256]; /* exemplaire d'un service XPC multiple : « nom#uuid » */
    const char *e = getenv("OPENMAC_XPC_INSTANCE");
    if (e && *e) { snprintf(inst, sizeof inst, "%.200s#%.40s", service, e); service = inst; }
    int s = listen_on("s", service);
    if (s < 0) { LOG(1, "pont : service %s déjà publié ailleurs\n", service); return; }
    int hi = fcntl(s, F_DUPFD_CLOEXEC, 3000);
    if (hi >= 0) { close(s); s = hi; }
    struct svc *v = malloc(sizeof *v);
    v->fd = s;
    v->port = port;
    start_thread(svc_listener, v);
    LOG(1, "pont : service %s publié (port %#x)\n", service, port);
}

/* service absent : tools/lanceur.py peut-il le démarrer ? */
bool pont_lancer(const char *service)
{
    int s = connect_to("l", "lanceur");
    if (s < 0) return false;
    char r = '0';
    size_t n = strlen(service);
    bool ok = write(s, service, n) == (ssize_t)n && read_all(s, &r, 1) && r == '1';
    close(s);
    return ok;
}

/* application à lancer pour runningboardd : pid, ou 0 */
uint32_t pont_lancer_app(const char *prog, const char *label, const char *bundle)
{
    char b[1024], r[16] = "";
    /* bundle commençant par « / » : extension, label = fichier décrivant son service XPC */
    int n = snprintf(b, sizeof b, "%s\n%s\n%s\n%s\n", bundle[0] == '/' ? "ext" : "app", prog, label, bundle), s = connect_to("l", "lanceur");
    if (s < 0) return 0;
    ssize_t k = n > 0 && n < (int)sizeof b && write(s, b, (size_t)n) == n ? read(s, r, sizeof r - 1) : 0;
    close(s);
    return k > 0 ? (uint32_t)strtoul(r, NULL, 10) : 0;
}

int pont_lookup(const char *service, uint32_t *pid, uint32_t *name)
{
    int s = connect_to("s", service);
    if (s < 0) return -1;
    uint32_t ans[2];
    bool ok = read_all(s, ans, sizeof ans);
    close(s);
    if (!ok || ans[0] == (uint32_t)getpid()) return -1;
    *pid = ans[0];
    *name = ans[1];
    return 0;
}
