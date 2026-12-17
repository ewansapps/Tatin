/*
 * NECP (necp_open 501, necp_client_action 502) : par là, Network.framework et
 * NSURLSession demandent au noyau si une destination est joignable, par quelle
 * carte, et suivent l'état de leurs connexions. Contrat : bsd/net/necp.h et
 * necp_client.c (XNU, source ouverte). Ici : pas de politique (VPN, filtres,
 * agents), les routes sont celles de Linux. Sans pile réseau « utilisateur »
 * (nexus), les clients se servent de sockets BSD (net.c).
 *
 * Un descripteur NECP est un eventfd, lisible tant qu'un client a un résultat
 * non lu. Un thread hôte suit les changements de réseau (rtnetlink).
 */
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#define A(i) (s->a[i])
#define PTR(i) ((void *)s->a[i])

/* drapeaux de résultat (NECP_CLIENT_RESULT_FLAG_*) */
enum { LOCAL = 1, DIRECT = 2, IPV4 = 4, IPV6 = 8, SATISFAIT = 0x20, ASSIGNE = 0x40, VIABLE = 0x80, INTERNET = 0x100000 };
/* drapeaux de demande (NECP_CLIENT_PARAMETER_FLAG_*) */
enum { P_MULTIPATH = 1, P_ECOUTE = 8 };

struct flux { struct flux *suiv; uint8_t id[16]; int fd; bool assigne; uint32_t carte; uint8_t local[28], distant[28]; };
struct client {
    struct client *suiv;
    uint8_t id[16], *par, res[512];
    uint32_t npar, nres;
    bool lu;
    struct flux *flux;
};
struct necp { struct necp *suiv; int fd; struct client *clients; };
static struct necp *tous;
static pthread_mutex_t verrou = PTHREAD_MUTEX_INITIALIZER;

static bool nul(const uint8_t *u) { for (int i = 0; i < 16; i++) if (u[i]) return false; return true; }
static void uuid_neuf(uint8_t u[16])
{
    if (getrandom(u, 16, 0) != 16) u[0] = 1;
    u[6] = (u[6] & 0xf) | 0x40;
    u[8] = (u[8] & 0x3f) | 0x80;
}
static uint8_t *tlv(uint8_t *o, uint8_t type, uint32_t n, const void *v)
{
    o[0] = type;
    memcpy(o + 1, &n, 4);
    if (n) memcpy(o + 5, v, n);
    return o + 5 + n;
}

/* ---- routes ------------------------------------------------------------- */

static uint32_t carte_de(const struct sockaddr_storage *l)
{
    struct ifaddrs *t, *i;
    uint32_t r = 0;
    if (getifaddrs(&t)) return 0;
    for (i = t; i && !r; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != l->ss_family) continue;
        bool eg = l->ss_family == AF_INET
            ? ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == ((const struct sockaddr_in *)l)->sin_addr.s_addr
            : !memcmp(&((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr, &((const struct sockaddr_in6 *)l)->sin6_addr, 16);
        if (eg) r = if_nametoindex(i->ifa_name);
    }
    if (!r && l->ss_family == AF_INET && (ntohl(((const struct sockaddr_in *)l)->sin_addr.s_addr) >> 24) == 127) r = if_nametoindex("lo");
    freeifaddrs(t);
    return r;
}

uint32_t net_carte_de(int fd)
{
    struct sockaddr_storage l;
    socklen_t n = sizeof l;
    return getsockname(fd, (void *)&l, &n) || (l.ss_family != AF_INET && l.ss_family != AF_INET6) ? 0 : carte_de(&l);
}

/* Carte et adresse locale choisies par Linux pour cette destination (connect
 * d'une socket UDP : rien n'est envoyé). 0 : pas de route. */
static uint32_t route(const struct sockaddr_storage *dist, socklen_t dl, uint32_t carte, struct sockaddr_storage *local, socklen_t *ll)
{
    struct sockaddr_storage d = *dist, l;
    socklen_t n = sizeof l;
    if (d.ss_family == AF_INET && !((struct sockaddr_in *)&d)->sin_port) ((struct sockaddr_in *)&d)->sin_port = htons(9);
    if (d.ss_family == AF_INET6 && !((struct sockaddr_in6 *)&d)->sin6_port) ((struct sockaddr_in6 *)&d)->sin6_port = htons(9);
    int q = socket(d.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (q < 0) return 0;
    uint32_t r = 0;
    if (carte) setsockopt(q, SOL_SOCKET, 62 /* SO_BINDTOIFINDEX */, &carte, 4);
    if (!connect(q, (void *)&d, dl) && !getsockname(q, (void *)&l, &n)) {
        r = carte_de(&l);
        if (local) { *local = l; *ll = n; }
    }
    close(q);
    return r;
}
static uint32_t route_defaut(int fam, uint32_t carte)
{
    struct sockaddr_storage d = {.ss_family = (sa_family_t)fam};
    if (fam == AF_INET) ((struct sockaddr_in *)&d)->sin_addr.s_addr = htonl(0x08080808);
    else memcpy(&((struct sockaddr_in6 *)&d)->sin6_addr, "\x20\x01\x48\x60\x48\x60\0\0\0\0\0\0\0\0\x88\x88", 16);
    return route(&d, fam == AF_INET ? 16 : 28, carte, NULL, NULL);
}

static uint32_t carte_du_type(int type)
{
    struct ifaddrs *t, *i;
    uint32_t r = 0;
    if (getifaddrs(&t)) return 0;
    for (i = t; i && !r; i = i->ifa_next)
        if (i->ifa_addr && (i->ifa_addr->sa_family == AF_INET || i->ifa_addr->sa_family == AF_INET6) &&
            (i->ifa_flags & IFF_RUNNING) && net_type_if(i->ifa_name) == type) r = if_nametoindex(i->ifa_name);
    freeifaddrs(t);
    return r;
}

/* Calcule le résultat d'un client (necp_update_client_result) ; vrai s'il a changé. */
static bool calcule(struct client *c)
{
    struct sockaddr_storage dist;
    socklen_t dl = 0;
    uint32_t carte = 0, par = 0, voulue = 0;
    bool impossible = false;
    char nom[64];
    uint8_t interdits[16];
    int ni = 0, type = -1;
    for (uint32_t p = 0; p + 5 <= c->npar;) {
        uint8_t ty = c->par[p];
        uint32_t n;
        memcpy(&n, c->par + p + 1, 4);
        const uint8_t *v = c->par + p + 5;
        if (n > c->npar - p - 5) break;
        if (ty == 13 && n >= 17) { if (adr_lin(v + 1, n - 1 < v[1] ? n - 1 : v[1], &dist, &dl)) dl = 0; }  /* REMOTE_ADDRESS : préfixe, adresse */
        else if (ty == 201 && n >= 16 && !dl && (v[1] == 2 || v[1] == 30)) { if (adr_lin(v, n < v[0] ? n : v[0], &dist, &dl)) dl = 0; }
        else if (ty == 9 && n && n < sizeof nom) { /* BOUND_INTERFACE */
            memcpy(nom, v, n); nom[n] = 0;
            voulue = if_nametoindex(nom_if(nom, false));
            if (!voulue) impossible = true;
        } else if (ty == 111 && n == 1) type = v[0];               /* REQUIRE_IF_TYPE */
        else if (ty == 101 && n == 1 && ni < 16) interdits[ni++] = v[0]; /* PROHIBIT_IF_TYPE */
        else if (ty == 112 || ty == 113) impossible = true;         /* agent exigé : il n'y en a pas */
        else if (ty == 250 && n == 4) memcpy(&par, v, 4);
        p += 5 + n;
    }
    if (type > 0 && !voulue) { voulue = carte_du_type(type); if (!voulue) impossible = true; }
    /* destination « quelconque » (0.0.0.0, ::) : comme sans destination */
    if (dl && ((dist.ss_family == AF_INET && !((struct sockaddr_in *)&dist)->sin_addr.s_addr) ||
               (dist.ss_family == AF_INET6 && IN6_IS_ADDR_UNSPECIFIED(&((struct sockaddr_in6 *)&dist)->sin6_addr)))) dl = 0;
    uint32_t d4 = impossible ? 0 : route_defaut(AF_INET, voulue), d6 = impossible ? 0 : route_defaut(AF_INET6, voulue), fl = 0;
    if (d4) fl |= IPV4;
    if (d6) fl |= IPV6;
    if (!impossible) {
        struct sockaddr_storage l;
        socklen_t ll;
        if (dl) {
            carte = route(&dist, dl, voulue, &l, &ll);
            if (carte) {
                fl |= dist.ss_family == AF_INET ? IPV4 : IPV6;
                if (carte_de(&dist)) fl |= LOCAL | DIRECT;
                else if (dist.ss_family == AF_INET) {
                    uint32_t a = ntohl(((struct sockaddr_in *)&dist)->sin_addr.s_addr);
                    bool prive = a >> 24 == 10 || a >> 20 == 0xac1 || a >> 16 == 0xc0a8 || a >> 16 == 0xa9fe;
                    fl |= prive ? DIRECT : INTERNET;
                } else fl |= (((struct sockaddr_in6 *)&dist)->sin6_addr.s6_addr[0] & 0xe0) == 0x20 ? INTERNET : DIRECT;
            }
        } else {
            carte = d4 ? d4 : d6;
            if (carte) fl |= INTERNET;
        }
    }
    char ln[IF_NAMESIZE] = "";
    if (carte && if_indextoname(carte, ln))
        for (int i = 0; i < ni; i++) if (net_type_if(ln) == interdits[i]) { carte = 0; fl = 0; }
    if (par & P_ECOUTE ? !impossible : carte != 0) fl |= SATISFAIT;
    if (par & P_ECOUTE) fl &= ~(uint32_t)(LOCAL | DIRECT | INTERNET);

    uint8_t r[512], *o = r;
    uint32_t pol[1] = {voulue && carte == voulue ? 8u /* SOCKET_SCOPED */ : 0};
    o = tlv(o, 7, 4, &fl);
    o = tlv(o, 1, 16, c->id);
    o = tlv(o, 2, 4, pol);
    if (pol[0]) o = tlv(o, 3, 4, &carte);
    if (carte) {
        uint32_t mtu = 1500, itf[2] = {1, carte}, opt[6] = {carte, 1};
        int8_t qual = 100; /* IFNET_LQM_THRESH_GOOD */
        struct ifreq q = {0};
        snprintf(q.ifr_name, IFNAMSIZ, "%s", ln);
        int f = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (f >= 0) { if (!ioctl(f, SIOCGIFMTU, &q)) mtu = (uint32_t)q.ifr_mtu; close(f); }
        o = tlv(o, 5, 4, &carte);
        o = tlv(o, 10, 4, &mtu);
        o = tlv(o, 218, 1, &qual);
        o = tlv(o, 8, 8, itf); /* generation, index */
        if (par & P_MULTIPATH) o = tlv(o, 9, 24, opt);
    }
    uint32_t n = (uint32_t)(o - r);
    if (n == c->nres && !memcmp(r, c->res, n)) return false;
    memcpy(c->res, r, n);
    c->nres = n;
    c->lu = false;
    LOG(2, "necp : client %02x%02x, destination %s, carte %u, drapeaux %#x\n", c->id[0], c->id[1], dl ? (dist.ss_family == AF_INET ? "IPv4" : "IPv6") : "-", carte, fl);
    return true;
}

/* ---- descripteurs ---------------------------------------------------------- */

static void signale(struct necp *n) /* verrou tenu */
{
    bool non_lu = false;
    for (struct client *c = n->clients; c; c = c->suiv) if (!c->lu) non_lu = true;
    uint64_t v = 1;
    if (non_lu) { if (write(n->fd, &v, 8) != 8) { /* compteur plein : déjà lisible */ } }
    else if (read(n->fd, &v, 8) != 8) { /* déjà vide */ }
}
static struct necp *trouve(int fd) { for (struct necp *n = tous; n; n = n->suiv) if (n->fd == fd) return n; return NULL; }
static struct client *cherche(struct necp *n, const uint8_t *id, struct flux **f)
{
    if (f) *f = NULL;
    for (struct client *c = n->clients; c; c = c->suiv) {
        if (!memcmp(c->id, id, 16)) return c;
        for (struct flux *x = c->flux; x; x = x->suiv) if (!memcmp(x->id, id, 16)) { if (f) *f = x; return c; }
    }
    return NULL;
}
static void libere(struct client *c)
{
    for (struct flux *f = c->flux, *s; f; f = s) { s = f->suiv; free(f); }
    free(c->par);
    free(c);
}

void necp_ferme(int fd)
{
    if (!__atomic_load_n(&tous, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&verrou);
    for (struct necp **p = &tous; *p; p = &(*p)->suiv)
        if ((*p)->fd == fd) {
            struct necp *n = *p;
            *p = n->suiv;
            for (struct client *c = n->clients, *s; c; c = s) { s = c->suiv; libere(c); }
            free(n);
            break;
        }
    for (struct necp *n = tous; n; n = n->suiv)
        for (struct client *c = n->clients; c; c = c->suiv) for (struct flux *f = c->flux; f; f = f->suiv) if (f->fd == fd) f->fd = -1;
    pthread_mutex_unlock(&verrou);
}

/* setsockopt(SO_NECP_CLIENTUUID) : la socket porte le flux de ce client */
int necp_lie(int fd, const uint8_t *id)
{
    int r = 2; /* ENOENT */
    pthread_mutex_lock(&verrou);
    for (struct necp *n = tous; n && r; n = n->suiv) {
        struct flux *f;
        struct client *c = cherche(n, id, &f);
        if (!c) continue;
        if (!f) {
            f = calloc(1, sizeof *f);
            uuid_neuf(f->id);
            f->suiv = c->flux;
            c->flux = f;
        }
        f->fd = fd;
        r = 0;
    }
    pthread_mutex_unlock(&verrou);
    return r;
}

/* Après connect() : le flux est établi (adresses, carte), le client est prévenu. */
void necp_connecte(int fd)
{
    if (!__atomic_load_n(&tous, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&verrou);
    for (struct necp *n = tous; n; n = n->suiv)
        for (struct client *c = n->clients; c; c = c->suiv)
            for (struct flux *f = c->flux; f; f = f->suiv) {
                if (f->fd != fd) continue;
                struct sockaddr_storage l, d;
                socklen_t ll = sizeof l, dl = sizeof d;
                uint32_t k = 28;
                if (getsockname(fd, (void *)&l, &ll)) continue;
                adr_mac(&l, ll, f->local, &k);
                f->carte = carte_de(&l);
                k = 28;
                if (!getpeername(fd, (void *)&d, &dl)) adr_mac(&d, dl, f->distant, &k);
                f->assigne = true;
                c->lu = false;
                signale(n);
            }
    pthread_mutex_unlock(&verrou);
}

static void *veille(void *arg)
{
    int q = (int)(intptr_t)arg;
    char b[8192];
    for (;;) {
        ssize_t r = recv(q, b, sizeof b, 0);
        if (r <= 0 && errno != EINTR && errno != ENOBUFS) return NULL;
        usleep(200000); /* les changements arrivent par rafales */
        while (recv(q, b, sizeof b, MSG_DONTWAIT) > 0) { }
        pthread_mutex_lock(&verrou);
        for (struct necp *n = tous; n; n = n->suiv) {
            bool ch = false;
            for (struct client *c = n->clients; c; c = c->suiv) ch |= calcule(c);
            if (ch) { LOG(1, "necp : le réseau a changé\n"); signale(n); }
        }
        pthread_mutex_unlock(&verrou);
    }
}
static pthread_once_t une = PTHREAD_ONCE_INIT;
static void demarre(void)
{
    struct sockaddr_nl a = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE};
    int q = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (q < 0) return;
    int haut = fcntl(q, F_DUPFD_CLOEXEC, 900); /* loin des numéros attendus par macOS */
    if (haut >= 0) { close(q); q = haut; }
    if (bind(q, (void *)&a, sizeof a)) { close(q); return; }
    pthread_t t;
    if (!pthread_create(&t, NULL, veille, (void *)(intptr_t)q)) pthread_detach(t);
}

/* struct necp_interface_details */
struct details {
    char nom[24];
    uint32_t index, generation, type, delegue, drapeaux, mtu;
    uint8_t sig4[21], sig6[21];
    uint32_t masque4, diffusion4, tso4, tso6, somme;
    uint8_t radio, canal, l4s;
};

static int interface(uint32_t idx, uint8_t *o, size_t n)
{
    struct details d = {0};
    char ln[IF_NAMESIZE];
    if (!idx) return 2;
    if (if_indextoname(idx, ln)) {
        snprintf(d.nom, sizeof d.nom, "%s", nom_if(ln, true));
        d.index = idx; d.generation = 1; d.mtu = 1500;
        d.type = (uint32_t)net_type_if(ln);
        struct ifreq q = {0};
        snprintf(q.ifr_name, IFNAMSIZ, "%s", ln);
        int f = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (f >= 0) { if (!ioctl(f, SIOCGIFMTU, &q)) d.mtu = (uint32_t)q.ifr_mtu; close(f); }
        struct ifaddrs *t = NULL;
        if (!getifaddrs(&t))
            for (struct ifaddrs *i = t; i; i = i->ifa_next) {
                if (strcmp(i->ifa_name, ln) || !i->ifa_addr) continue;
                if (i->ifa_flags & IFF_MULTICAST) d.drapeaux |= 0x200;
                if (i->ifa_addr->sa_family != AF_INET) continue;
                if (i->ifa_netmask) { d.drapeaux |= 0x80; d.masque4 = ((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr; }
                if ((i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr) { d.drapeaux |= 0x100; d.diffusion4 = ((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr.s_addr; }
            }
        if (t) freeifaddrs(t);
        if (route_defaut(AF_INET, idx)) d.drapeaux |= 0x1000 | 0x400;
        if (route_defaut(AF_INET6, idx)) d.drapeaux |= 0x2000 | 0x400;
    }
    memcpy(o, &d, n < sizeof d ? n : sizeof d);
    return 0;
}

/* ---- appels ------------------------------------------------------------------ */

static void copie(struct necp *n, struct sc *s, uint32_t action, const uint8_t *id, uint8_t *b, size_t nb)
{
    struct client *c = NULL;
    struct flux *seul = NULL;
    if (nul(id)) { if (action != 3) for (c = n->clients; c && c->lu; c = c->suiv) { } }
    else c = cherche(n, id, &seul);
    if (!c) { s->err = 2; return; }
    if (action == 3) {
        if (nb < c->npar) { s->err = 22; return; }
        memcpy(b, c->par, c->npar);
        s->rv = c->npar;
        return;
    }
    if (action != 4 && c->lu) return; /* rien de neuf : 0 octet */
    uint8_t *o = b;
    size_t besoin = c->nres;
    for (struct flux *f = c->flux; f; f = f->suiv) if (f->assigne && (!seul || f == seul)) besoin += 5 + 21 + 9 + 13 + 33 + 33;
    if (nb < besoin) { if (action == 26) c->lu = true; s->err = 22; signale(n); return; }
    memcpy(o, c->res, c->nres);
    o += c->nres;
    for (struct flux *f = c->flux; f; f = f->suiv) {
        if (!f->assigne || (seul && f != seul)) continue;
        uint32_t fl = ASSIGNE | VIABLE, itf[2] = {0, f->carte}, lg = 21 + 9 + 13 + 33 + 33;
        o[0] = 11; /* FLOW : contient les suivants */
        memcpy(o + 1, &lg, 4);
        o = tlv(o + 5, 16, 16, f->id);
        o = tlv(o, 7, 4, &fl);
        o = tlv(o, 8, 8, itf);
        o = tlv(o, 200, 28, f->local);
        o = tlv(o, 201, 28, f->distant);
    }
    c->lu = true;
    s->rv = o - b;
    signale(n);
}

bool necp_syscall(int num, struct sc *s)
{
    if (num == 501) {
        pthread_once(&une, demarre);
        int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (fd < 0) { s->err = errno_to_darwin(errno); return true; }
        struct necp *n = calloc(1, sizeof *n);
        n->fd = fd;
        pthread_mutex_lock(&verrou);
        n->suiv = tous;
        __atomic_store_n(&tous, n, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&verrou);
        s->rv = fd;
        return true;
    }
    if (num != 502) return false;
    /* necp_client_action(fd, action, client_id, taille, tampon, taille) */
    uint32_t action = (uint32_t)A(1);
    uint8_t *id = PTR(2), *b = PTR(4);
    size_t nid = A(3), nb = A(5);
    static const uint8_t zero[16];
    pthread_mutex_lock(&verrou);
    struct necp *n = trouve((int)A(0));
    struct client *c;
    if (!n) { s->err = 9; goto fin; }
    switch (action) {
    case 1: /* ADD */
        if (!id || nid != 16 || !b || !nb || nb > 4096) { s->err = 22; break; }
        c = calloc(1, sizeof *c);
        c->par = malloc(nb);
        memcpy(c->par, b, nb);
        c->npar = (uint32_t)nb;
        uuid_neuf(c->id);
        memcpy(id, c->id, 16);
        calcule(c);
        c->suiv = n->clients;
        n->clients = c;
        signale(n);
        break;
    case 19: /* CLAIM : client ajouté par un autre descripteur du processus */
        s->err = 2;
        if (!id || nid != 16) { s->err = 22; break; }
        for (struct necp *m = tous; m && s->err; m = m->suiv)
            for (struct client **p = &m->clients; *p; p = &(*p)->suiv)
                if (!memcmp((*p)->id, id, 16)) {
                    c = *p;
                    *p = c->suiv;
                    c->suiv = n->clients;
                    n->clients = c;
                    s->err = 0;
                    signale(m);
                    signale(n);
                    break;
                }
        break;
    case 2: /* REMOVE */
        if (!id || nid != 16) { s->err = 22; break; }
        s->err = 2;
        for (struct client **p = &n->clients; *p; p = &(*p)->suiv)
            if (!memcmp((*p)->id, id, 16)) { c = *p; *p = c->suiv; libere(c); s->err = 0; signale(n); break; }
        break;
    case 3: case 4: case 16: case 26: /* COPY_PARAMETERS, COPY_RESULT, COPY_UPDATED_RESULT(_FINAL) */
        if (!b || !nb) s->err = 22;
        else copie(n, s, action, id ? id : zero, b, nb);
        break;
    case 5: { /* COPY_LIST */
        uint32_t k = 0;
        if (nb < 4) { s->err = 22; break; }
        for (c = n->clients; c; c = c->suiv, k++) if (4 + 16 * (size_t)(k + 1) <= nb) memcpy(b + 4 + 16 * k, c->id, 16);
        memcpy(b, &k, 4);
        break;
    }
    case 17: { /* ADD_FLOW : agent, identifiant rendu, drapeaux */
        if (!id || nid != 16 || !b || nb < 36) { s->err = 22; break; }
        c = cherche(n, id, NULL);
        if (!c) { s->err = 2; break; }
        struct flux *f = calloc(1, sizeof *f);
        uuid_neuf(f->id);
        f->fd = -1;
        f->suiv = c->flux;
        c->flux = f;
        memcpy(b + 16, f->id, 16);
        break;
    }
    case 18: /* REMOVE_FLOW */
        s->err = 2;
        if (!id || nid != 16) { s->err = 22; break; }
        for (c = n->clients; c && s->err; c = c->suiv)
            for (struct flux **p = &c->flux; *p; p = &(*p)->suiv)
                if (!memcmp((*p)->id, id, 16)) { struct flux *f = *p; *p = f->suiv; free(f); s->err = 0; break; }
        break;
    case 9: /* COPY_INTERFACE */
        if (!id || nid != 4 || !b) s->err = 22;
        else { uint32_t i; memcpy(&i, id, 4); s->err = interface(i, b, nb); }
        break;
    case 21: { /* GET_INTERFACE_ADDRESS */
        struct sockaddr_storage d, l;
        socklen_t dl, ll = 0;
        uint32_t i, k = (uint32_t)nb;
        if (!id || nid != 4 || !b || nb < 16) { s->err = 22; break; }
        memcpy(&i, id, 4);
        if (adr_lin(b, (uint32_t)nb, &d, &dl) || !route(&d, dl, i, &l, &ll)) { s->err = 22; break; }
        if (l.ss_family == AF_INET) ((struct sockaddr_in *)&l)->sin_port = 0; else ((struct sockaddr_in6 *)&l)->sin6_port = 0;
        adr_mac(&l, ll, b, &k);
        break;
    }
    case 11: /* COPY_ROUTE_STATISTICS : pas de mesures */
        if (!b) { s->err = 22; break; }
        memset(b, 0, nb < 72 ? nb : 72);
        break;
    case 14: case 23: break;  /* UPDATE_CACHE, VALIDATE */
    case 7: case 8: case 12: case 22: case 24: s->err = 2; break; /* agents, identifiant signé : aucun */
    default:
        LOG(1, "necp : action %u non gérée\n", action);
        s->err = 45; /* ENOTSUP */
    }
fin:
    pthread_mutex_unlock(&verrou);
    LOG(2, "necp_client_action %u -> %ld, erreur %d\n", action, (long)s->rv, s->err);
    return true;
}
