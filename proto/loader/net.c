/*
 * Sockets BSD de Darwin au-dessus de ceux de Linux (même pile réseau, mêmes
 * cartes que l'hôte). Contrats : bsd/kern/syscalls.master, <sys/socket.h>,
 * <net/if.h>, <net/route.h>, <netinet/tcp.h> (XNU, source ouverte).
 *  - AF_INET, AF_INET6, AF_UNIX : traduits ;
 *  - chemins AF_UNIX : adresses abstraites « om<chemin macOS> » (la racine de
 *    chaque processus a sa propre couche d'écriture, un fichier ne serait pas
 *    vu des autres), avec un fichier socket local pour stat() ;
 *  - PF_ROUTE, PF_SYSTEM (événements du noyau) : acceptés, jamais d'événement.
 */
#include "common.h"
#include "activite.h"
#include "kqueue.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <linux/if_packet.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define A(i) (s->a[i])
#define PTR(i) ((void *)s->a[i])
#define RET(expr) do { long _r = (long)(expr); \
    if (_r == -1) s->err = errno_to_darwin(errno); else s->rv = _r; } while (0)

#define D_AF_INET6 30
#define D_AF_ROUTE 17
#define D_AF_LINK 18
#define D_AF_SYSTEM 32

/* SO_NOSIGPIPE par descripteur (Linux n'a que MSG_NOSIGNAL par appel) */
#define NFD 65536
static uint8_t sansbruit[NFD / 8];
static void bruit(int fd, bool sans)
{
    if (fd < 0 || fd >= NFD) return;
    if (sans) __atomic_or_fetch(&sansbruit[fd / 8], (uint8_t)(1 << (fd & 7)), __ATOMIC_RELAXED);
    else __atomic_and_fetch(&sansbruit[fd / 8], (uint8_t)~(1 << (fd & 7)), __ATOMIC_RELAXED);
}
bool net_sans_sigpipe(int fd) { return fd >= 0 && fd < NFD && (sansbruit[fd / 8] >> (fd & 7) & 1); }
static uint8_t tentee[NFD];  /* connect() appelé sur ce descripteur */
static uint8_t erreurs[NFD]; /* so_error lue chez Linux (qui l'efface) et pas encore par le programme */
bool net_tentee(int fd) { return fd >= 0 && fd < NFD && tentee[fd]; }
int net_erreur(int fd, bool prendre)
{
    int e = 0;
    socklen_t l = sizeof e;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l)) return 0;
    if (e) e = errno_to_darwin(e);
    if (fd < 0 || fd >= NFD) return e;
    if (e) erreurs[fd] = (uint8_t)e;
    e = erreurs[fd];
    if (prendre) erreurs[fd] = 0;
    return e;
}
void net_ferme(int fd)
{
    if (fd < 0 || fd >= NFD) return;
    bruit(fd, false);
    tentee[fd] = erreurs[fd] = 0;
    necp_ferme(fd);
}

/* ---- adresses ---------------------------------------------------------- */

static int af_lin(int d) { return d == D_AF_INET6 ? AF_INET6 : d; }
static int af_mac(int l) { return l == AF_INET6 ? D_AF_INET6 : l; }

static void chemin_abstrait(const char *mac, char out[108], socklen_t *len)
{
    const char *pre = !strncmp(mac, "/var/", 5) || !strncmp(mac, "/tmp/", 5) || !strncmp(mac, "/etc/", 5) ? "/private" : "";
    memset(out, 0, 108);
    int n = snprintf(out + 1, 107, "om%s%s", pre, mac);
    if (n > 106) n = 106;
    *len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
}

/* Darwin -> Linux. Renvoie 0 ou un errno Linux. */
int adr_lin(const uint8_t *d, uint32_t dl, struct sockaddr_storage *o, socklen_t *ol)
{
    memset(o, 0, sizeof *o);
    if (!d || dl < 2) return EINVAL;
    int fam = d[1];
    if (fam == AF_UNIX) {
        char p[256] = {0};
        uint32_t n = dl - 2 < 255 ? dl - 2 : 255;
        memcpy(p, d + 2, n);
        o->ss_family = AF_UNIX;
        if (!p[0]) { *ol = 2; return 0; }
        chemin_abstrait(p, ((struct sockaddr_un *)o)->sun_path, ol);
        return 0;
    }
    if (fam == AF_INET || fam == AF_UNSPEC) {
        if (dl < 16 && fam == AF_INET) return EINVAL;
        memcpy(o, d, dl < 16 ? dl : 16);
        o->ss_family = (sa_family_t)fam;
        *ol = 16;
        return 0;
    }
    if (fam == D_AF_INET6) {
        if (dl < 24) return EINVAL;
        memcpy(o, d, dl < 28 ? dl : 28);
        o->ss_family = AF_INET6;
        *ol = 28;
        return 0;
    }
    return EAFNOSUPPORT;
}

/* Linux -> Darwin, tronquée à *dl (qui reçoit la vraie longueur). */
void adr_mac(const struct sockaddr_storage *l, socklen_t ll, uint8_t *d, uint32_t *dl)
{
    uint8_t t[120] = {0};
    uint32_t n;
    if (ll < 2) { if (dl) *dl = 0; return; }
    if (l->ss_family == AF_UNIX) {
        const struct sockaddr_un *u = (const void *)l;
        size_t p = ll - offsetof(struct sockaddr_un, sun_path);
        n = 16; /* socket sans nom (comme XNU) */
        if (p > 3 && !u->sun_path[0] && !memcmp(u->sun_path + 1, "om", 2)) {
            size_t k = p - 3 < 104 ? p - 3 : 104;
            memcpy(t + 2, u->sun_path + 3, k);
            n = (uint32_t)(2 + k + 1);
        } else if (p && u->sun_path[0]) {
            size_t k = strnlen(u->sun_path, p < 104 ? p : 104);
            memcpy(t + 2, u->sun_path, k);
            n = (uint32_t)(2 + k + 1);
        }
    } else {
        n = l->ss_family == AF_INET6 ? 28 : 16;
        memcpy(t, l, n < ll ? n : ll);
    }
    t[0] = (uint8_t)n;
    t[1] = (uint8_t)af_mac(l->ss_family);
    if (d && dl) memcpy(d, t, *dl < n ? *dl : n);
    if (dl) *dl = n;
}

/* ---- options ------------------------------------------------------------ */

struct opt { int dl, dn, ll, ln; }; /* niveau et nom Darwin -> Linux ; ln = -1 : acceptée sans effet */
static const struct opt opts[] = {
    {0xffff, 0x0001, SOL_SOCKET, SO_DEBUG}, {0xffff, 0x0002, SOL_SOCKET, SO_ACCEPTCONN},
    {0xffff, 0x0004, SOL_SOCKET, SO_REUSEADDR}, {0xffff, 0x0008, SOL_SOCKET, SO_KEEPALIVE},
    {0xffff, 0x0010, SOL_SOCKET, SO_DONTROUTE}, {0xffff, 0x0020, SOL_SOCKET, SO_BROADCAST},
    {0xffff, 0x0080, SOL_SOCKET, SO_LINGER}, {0xffff, 0x1080, SOL_SOCKET, SO_LINGER},
    {0xffff, 0x0100, SOL_SOCKET, SO_OOBINLINE}, {0xffff, 0x0200, SOL_SOCKET, SO_REUSEPORT},
    {0xffff, 0x0400, SOL_SOCKET, SO_TIMESTAMP}, {0xffff, 0x1001, SOL_SOCKET, SO_SNDBUF},
    {0xffff, 0x1002, SOL_SOCKET, SO_RCVBUF}, {0xffff, 0x1004, SOL_SOCKET, SO_RCVLOWAT},
    {0xffff, 0x1005, SOL_SOCKET, SO_SNDTIMEO}, {0xffff, 0x1006, SOL_SOCKET, SO_RCVTIMEO},
    {0xffff, 0x1007, SOL_SOCKET, SO_ERROR}, {0xffff, 0x1008, SOL_SOCKET, SO_TYPE},
    {IPPROTO_TCP, 0x01, IPPROTO_TCP, TCP_NODELAY}, {IPPROTO_TCP, 0x02, IPPROTO_TCP, TCP_MAXSEG},
    {IPPROTO_TCP, 0x04, IPPROTO_TCP, TCP_CORK}, {IPPROTO_TCP, 0x10, IPPROTO_TCP, TCP_KEEPIDLE},
    {IPPROTO_TCP, 0x101, IPPROTO_TCP, TCP_KEEPINTVL}, {IPPROTO_TCP, 0x102, IPPROTO_TCP, TCP_KEEPCNT},
    {IPPROTO_TCP, 0x201, IPPROTO_TCP, TCP_NOTSENT_LOWAT},
    {IPPROTO_IP, 2, IPPROTO_IP, IP_HDRINCL}, {IPPROTO_IP, 3, IPPROTO_IP, IP_TOS}, {IPPROTO_IP, 4, IPPROTO_IP, IP_TTL},
    {IPPROTO_IP, 9, IPPROTO_IP, IP_MULTICAST_IF}, {IPPROTO_IP, 10, IPPROTO_IP, IP_MULTICAST_TTL},
    {IPPROTO_IP, 11, IPPROTO_IP, IP_MULTICAST_LOOP}, {IPPROTO_IP, 12, IPPROTO_IP, IP_ADD_MEMBERSHIP},
    {IPPROTO_IP, 13, IPPROTO_IP, IP_DROP_MEMBERSHIP}, {IPPROTO_IP, 24, IPPROTO_IP, IP_RECVTTL},
    {IPPROTO_IP, 26, IPPROTO_IP, IP_PKTINFO}, {IPPROTO_IP, 27, IPPROTO_IP, IP_RECVTOS},
    {IPPROTO_IPV6, 4, IPPROTO_IPV6, IPV6_UNICAST_HOPS}, {IPPROTO_IPV6, 9, IPPROTO_IPV6, IPV6_MULTICAST_IF},
    {IPPROTO_IPV6, 10, IPPROTO_IPV6, IPV6_MULTICAST_HOPS}, {IPPROTO_IPV6, 11, IPPROTO_IPV6, IPV6_MULTICAST_LOOP},
    {IPPROTO_IPV6, 12, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP}, {IPPROTO_IPV6, 13, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP},
    {IPPROTO_IPV6, 27, IPPROTO_IPV6, IPV6_V6ONLY}, {IPPROTO_IPV6, 35, IPPROTO_IPV6, IPV6_RECVTCLASS},
    {IPPROTO_IPV6, 36, IPPROTO_IPV6, IPV6_TCLASS}, {IPPROTO_IPV6, 37, IPPROTO_IPV6, IPV6_RECVHOPLIMIT},
    {IPPROTO_IPV6, 61, IPPROTO_IPV6, IPV6_RECVPKTINFO},
};
static const struct opt *trouve_opt(int level, int name)
{
    for (size_t i = 0; i < sizeof opts / sizeof *opts; i++)
        if (opts[i].dl == level && opts[i].dn == name) return &opts[i];
    return NULL;
}
static int domaine(int fd)
{
    int d = 0;
    socklen_t l = sizeof d;
    return getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &d, &l) ? -1 : d;
}

static void do_setsockopt(struct sc *s)
{
    int fd = (int)A(0), level = (int)A(1), name = (int)A(2);
    const void *v = PTR(3);
    uint32_t n = (uint32_t)A(4);
    int i = 0;
    if (v) memcpy(&i, v, n < 4 ? n : 4);
    int dom = domaine(fd);
    if (dom < 0) { s->err = errno_to_darwin(errno); return; }
    if (level == 0xffff && name == 0x1111 && n == 16) { s->err = necp_lie(fd, v); return; } /* SO_NECP_CLIENTUUID */
    if (level == 0xffff && name == 0x1022) { bruit(fd, i != 0); return; } /* SO_NOSIGPIPE */
    if ((level == 0 && name == 25) || (level == IPPROTO_IPV6 && name == 125)) { /* IP(V6)_BOUND_IF */
        if (dom != AF_UNIX) RET(setsockopt(fd, SOL_SOCKET, 62 /* SO_BINDTOIFINDEX */, &i, 4));
        return;
    }
    if (level == IPPROTO_TCP && name == 0x20) { /* TCP_CONNECTIONTIMEOUT (s) */
        unsigned ms = (unsigned)i * 1000;
        setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, 4);
        return;
    }
    const struct opt *o = trouve_opt(level, name);
    if (!o || dom == AF_UNIX) {
        if (o && level == 0xffff && name != 0x0400) { /* tampons, délais : valables aussi pour AF_UNIX */ }
        else { LOG(1, "setsockopt %#x/%#x (%d octets, %d) : accepté sans effet\n", level, name, n, i); return; }
    }
    if (level == 0xffff && (name == 0x1005 || name == 0x1006)) {
        if (n < 16) { s->err = 22; return; }
        struct timeval tv = {((const int64_t *)v)[0], ((const int32_t *)v)[2]};
        RET(setsockopt(fd, SOL_SOCKET, o->ln, &tv, sizeof tv));
        return;
    }
    if (name == 0x1002 || name == 0x1001 || (level == IPPROTO_TCP && name == 2)) { setsockopt(fd, o->ll, o->ln, v, n); return; }
    if (level == 0xffff && name == 4 && i) { /* BSD : SO_REUSEADDR seul suffit aux groupes multicast */ }
    RET(setsockopt(fd, o->ll, o->ln, v, n));
    LOG(2, "setsockopt %#x/%#x = %d -> %d\n", level, name, i, s->err);
}

static void rend(struct sc *s, const void *v, uint32_t n)
{
    uint32_t *lp = PTR(4);
    uint32_t c = lp ? *lp : 0;
    if (c > n) c = n;
    if (PTR(3)) memcpy(PTR(3), v, c);
    if (lp) *lp = c;
}

/* TCP_INFO (struct tcp_info, privée) et TCP_CONNECTION_INFO (publique). */
static void infos_tcp(struct sc *s, int fd, int name)
{
    static const uint8_t etats[13] = {0, 4, 2, 3, 6, 9, 10, 0, 5, 8, 1, 7, 3}; /* TCP_* Linux -> TCPS_* */
    struct tcp_info_complet { struct tcp_info b; uint8_t suite[256]; } li = {0};
    socklen_t l = sizeof li;
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &li, &l)) { s->err = errno_to_darwin(errno); return; }
    const struct tcp_info *t = &li.b;
    uint64_t long_[8] = {0}; /* après tcpi_total_retrans : pacing, max_pacing, bytes_acked, bytes_received, segs_out|in… */
    memcpy(long_, (uint8_t *)&li + 104, sizeof long_);
    uint32_t segs_out = (uint32_t)long_[4], segs_in = (uint32_t)(long_[4] >> 32), mss = t->tcpi_snd_mss;
    uint8_t d[512] = {0};
#define P32(o, v) do { uint32_t _v = (uint32_t)(v); memcpy(d + (o), &_v, 4); } while (0)
#define P64(o, v) do { uint64_t _v = (uint64_t)(v); memcpy(d + (o), &_v, 8); } while (0)
    d[0] = t->tcpi_state < 13 ? etats[t->tcpi_state] : 0;
    uint32_t opt = t->tcpi_options & 7;
    if (name == 0x106) {
        d[1] = t->tcpi_snd_wscale; d[2] = t->tcpi_rcv_wscale;
        P32(4, opt); P32(12, t->tcpi_rto / 1000); P32(16, mss); P32(20, t->tcpi_snd_ssthresh);
        P32(24, t->tcpi_snd_cwnd * mss); P32(28, t->tcpi_snd_cwnd * mss); P32(36, t->tcpi_rcv_space);
        P32(40, t->tcpi_rtt / 1000); P32(44, t->tcpi_rtt / 1000); P32(48, t->tcpi_rttvar / 1000);
        P64(56, segs_out); P64(64, long_[2]); P64(72, (uint64_t)t->tcpi_total_retrans * mss);
        P64(80, segs_in); P64(88, long_[3]); P64(104, t->tcpi_total_retrans);
        rend(s, d, 112);
        return;
    }
    d[1] = (uint8_t)opt; d[2] = t->tcpi_snd_wscale; d[3] = t->tcpi_rcv_wscale;
    P32(8, t->tcpi_rto / 1000); P32(12, mss); P32(16, t->tcpi_rcv_mss);
    P32(20, t->tcpi_rtt / 1000); P32(24, t->tcpi_rtt / 1000); P32(28, t->tcpi_rttvar / 1000); P32(32, t->tcpi_rtt / 1000);
    P32(36, t->tcpi_snd_ssthresh); P32(40, t->tcpi_snd_cwnd * mss); P32(44, t->tcpi_rcv_space); P32(48, t->tcpi_snd_cwnd * mss);
    P64(72, segs_out); P64(80, long_[2]); P64(88, (uint64_t)t->tcpi_total_retrans * mss); P64(96, t->tcpi_unacked * mss);
    P64(104, segs_in); P64(112, long_[3]);
    rend(s, d, 440);
#undef P32
#undef P64
}

static void do_getsockopt(struct sc *s)
{
    int fd = (int)A(0), level = (int)A(1), name = (int)A(2), i = 0;
    int dom = domaine(fd);
    if (dom < 0) { s->err = errno_to_darwin(errno); return; }
    if (dom == AF_UNIX && level == 0) { /* SOL_LOCAL */
        struct ucred u = {0};
        socklen_t l = sizeof u;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &l) || !u.pid) { s->err = 57; return; }
        struct procfiche pf;
        uint32_t uid = u.uid, gid = 20;
        if (proc_fiche(u.pid, &pf)) { uid = pf.euid; gid = pf.egid; }
        if (name == 1) { /* LOCAL_PEERCRED : struct xucred */
            uint32_t x[19] = {0, uid, 1, gid};
            rend(s, x, sizeof x);
        } else if (name == 2 || name == 3) { int p = u.pid; rend(s, &p, 4); }
        else if (name == 6) { uint32_t t[8] = {uid, uid, gid, uid, gid, (uint32_t)u.pid, 100000, 1}; rend(s, t, 32); }
        else { LOG(1, "getsockopt SOL_LOCAL/%d non géré\n", name); s->err = 42; }
        return;
    }
    if (level == 0xffff) {
        if (name == 0x1022) { i = net_sans_sigpipe(fd); rend(s, &i, 4); return; }
        if (name == 0x1101) { rend(s, &i, 4); return; } /* SO_ISDEFUNCT : non */
        if (name == 0x1007) { i = net_erreur(fd, true); rend(s, &i, 4); return; } /* SO_ERROR */
        if (name == 0x1020) { ioctl(fd, FIONREAD, &i); rend(s, &i, 4); return; }  /* SO_NREAD */
        if (name == 0x1024) { ioctl(fd, SIOCOUTQ, &i); rend(s, &i, 4); return; }  /* SO_NWRITE */
        if (name == 0x1005 || name == 0x1006) {
            struct timeval tv = {0};
            socklen_t l = sizeof tv;
            getsockopt(fd, SOL_SOCKET, name == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, &l);
            int64_t d[2] = {tv.tv_sec, tv.tv_usec};
            rend(s, d, 16);
            return;
        }
    }
    if (level == IPPROTO_TCP && (name == 0x200 || name == 0x106)) { infos_tcp(s, fd, name); return; }
    if ((level == 0 || level == IPPROTO_IPV6) && name == 9696) { i = (int)net_carte_de(fd); rend(s, &i, 4); return; } /* IP(V6)_OUT_IF */
    const struct opt *o = trouve_opt(level, name);
    if (!o) {
        LOG(1, "getsockopt %#x/%#x non géré\n", level, name);
        s->err = 42; /* ENOPROTOOPT */
        return;
    }
    uint8_t b[256] = {0};
    socklen_t l = sizeof b;
    if (getsockopt(fd, o->ll, o->ln, b, &l)) { s->err = errno_to_darwin(errno); return; }
    memcpy(&i, b, 4);
    if (level == 0xffff && (name == 0x1001 || name == 0x1002)) { i /= 2; memcpy(b, &i, 4); } /* Linux double la valeur */
    rend(s, b, l);
}

/* ---- messages --------------------------------------------------------------- */

static int msgflags_lin(int f)
{
    int l = f & 7; /* OOB, PEEK, DONTROUTE */
    if (f & 0x8) l |= MSG_EOR;
    if (f & 0x10) l |= MSG_TRUNC;
    if (f & 0x40) l |= MSG_WAITALL;
    if (f & 0x80) l |= MSG_DONTWAIT;
    if (f & 0x80000) l |= MSG_NOSIGNAL;
    return l;
}
static int msgflags_mac(int f)
{
    return (f & MSG_OOB ? 1 : 0) | (f & MSG_EOR ? 8 : 0) | (f & MSG_TRUNC ? 0x10 : 0) | (f & MSG_CTRUNC ? 0x20 : 0);
}

struct dmsghdr { uint64_t name; uint32_t namelen, pad; uint64_t iov; int32_t iovlen, pad2; uint64_t control; uint32_t controllen; int32_t flags; };
_Static_assert(sizeof(struct dmsghdr) == 48, "struct msghdr Darwin");

static ssize_t envoie(int fd, const struct dmsghdr *d, int flags)
{
    struct sockaddr_storage ss;
    struct msghdr m = {.msg_iov = (void *)d->iov, .msg_iovlen = (size_t)d->iovlen};
    uint64_t cb[256] = {0};
    if (d->name && d->namelen) {
        socklen_t l;
        int e = adr_lin((void *)d->name, d->namelen, &ss, &l);
        if (e) { errno = e; return -1; }
        m.msg_name = &ss; m.msg_namelen = l;
    }
    if (d->control && d->controllen >= 12) {
        const uint8_t *c = (void *)d->control;
        size_t o = 0, w = 0;
        while (o + 12 <= d->controllen) {
            uint32_t len; int32_t lv, ty;
            memcpy(&len, c + o, 4); memcpy(&lv, c + o + 4, 4); memcpy(&ty, c + o + 8, 4);
            if (len < 12 || o + len > d->controllen) break;
            size_t n = len - 12;
            const struct opt *op = lv == 0xffff ? NULL : trouve_opt(lv, ty);
            int ll = lv == 0xffff ? SOL_SOCKET : lv, lt = lv == 0xffff ? (ty == 1 ? SCM_RIGHTS : -1)
                   : lv == IPPROTO_IPV6 && ty == 46 ? IPV6_PKTINFO : lv == IPPROTO_IPV6 && ty == 47 ? IPV6_HOPLIMIT : op ? op->ln : -1;
            if (lt >= 0 && w + CMSG_SPACE(n) <= sizeof cb) {
                struct cmsghdr *h = (void *)((uint8_t *)cb + w);
                h->cmsg_len = CMSG_LEN(n); h->cmsg_level = ll; h->cmsg_type = lt;
                memcpy(CMSG_DATA(h), c + o + 12, n);
                w += CMSG_SPACE(n);
            } else LOG(1, "sendmsg : donnée auxiliaire %#x/%d ignorée\n", lv, ty);
            o += (len + 3) & ~3u;
        }
        if (w) { m.msg_control = cb; m.msg_controllen = w; }
    }
    return sendmsg(fd, &m, msgflags_lin(flags) | (net_sans_sigpipe(fd) ? MSG_NOSIGNAL : 0));
}

static ssize_t recoit(int fd, struct dmsghdr *d, int flags)
{
    struct sockaddr_storage ss;
    struct msghdr m = {.msg_iov = (void *)d->iov, .msg_iovlen = (size_t)d->iovlen};
    uint64_t cb[256];
    if (d->name) { m.msg_name = &ss; m.msg_namelen = sizeof ss; }
    if (d->control && d->controllen) { m.msg_control = cb; m.msg_controllen = sizeof cb; }
    ssize_t r = recvmsg(fd, &m, msgflags_lin(flags));
    if (r < 0) return r;
    d->flags = msgflags_mac(m.msg_flags);
    if (d->name) { if (m.msg_namelen) adr_mac(&ss, m.msg_namelen, (void *)d->name, &d->namelen); else d->namelen = 0; }
    if (d->control && d->controllen) {
        uint8_t *c = (void *)d->control;
        size_t w = 0;
        for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
            size_t n = h->cmsg_len - CMSG_LEN(0);
            int32_t lv = h->cmsg_level == SOL_SOCKET ? 0xffff : h->cmsg_level, ty = -1;
            uint8_t tv[16];
            const void *data = CMSG_DATA(h);
            if (h->cmsg_level == SOL_SOCKET) {
                if (h->cmsg_type == SCM_RIGHTS) ty = 1;
                if (h->cmsg_type == SCM_TIMESTAMP) { ty = 2; memcpy(tv, data, 16); data = tv; }
            } else if (h->cmsg_level == IPPROTO_IP) ty = h->cmsg_type == IP_PKTINFO ? 26 : h->cmsg_type == IP_TTL ? 24 : h->cmsg_type == IP_TOS ? 27 : -1;
            else if (h->cmsg_level == IPPROTO_IPV6) ty = h->cmsg_type == IPV6_PKTINFO ? 46 : h->cmsg_type == IPV6_HOPLIMIT ? 47 : h->cmsg_type == IPV6_TCLASS ? 36 : -1;
            if (ty < 0) continue;
            size_t lim = d->controllen;
            if (w + 12 + n > lim) {
                d->flags |= 0x20;
                if (ty == 1 && lv == 0xffff) for (size_t k = 0; k < n / 4; k++) close(((const int *)data)[k]);
                continue;
            }
            uint32_t len = (uint32_t)(12 + n);
            memcpy(c + w, &len, 4); memcpy(c + w + 4, &lv, 4); memcpy(c + w + 8, &ty, 4);
            memcpy(c + w + 12, data, n);
            w += (len + 3) & ~3u;
        }
        d->controllen = (uint32_t)(w < d->controllen ? w : d->controllen);
    }
    return r;
}

/* ---- cartes réseau ------------------------------------------------------------- */

/* Noms macOS : lo0 ; en0 pour la carte qui porte la route par défaut, puis en1… */
static char noms[64][2][IF_NAMESIZE];
static int n_noms;
static void noms_init(void)
{
    char defaut[IF_NAMESIZE] = "", l[256];
    FILE *f = fopen("/proc/net/route", "r");
    while (f && fgets(l, sizeof l, f)) {
        char n[64]; unsigned dst, gw, fl; int a, b, met; unsigned masque;
        if (sscanf(l, "%63s %x %x %x %d %d %d %x", n, &dst, &gw, &fl, &a, &b, &met, &masque) == 8 && !dst && !masque && !*defaut)
            snprintf(defaut, sizeof defaut, "%.15s", n);
    }
    if (f) fclose(f);
    struct if_nameindex *ni = if_nameindex();
    int en = *defaut ? 1 : 0;
    for (struct if_nameindex *i = ni; i && i->if_index && n_noms < 64; i++) {
        snprintf(noms[n_noms][0], IF_NAMESIZE, "%s", i->if_name);
        if (!strcmp(i->if_name, "lo")) snprintf(noms[n_noms][1], IF_NAMESIZE, "lo0");
        else snprintf(noms[n_noms][1], IF_NAMESIZE, "en%d", !strcmp(i->if_name, defaut) ? 0 : en++);
        n_noms++;
    }
    if (ni) if_freenameindex(ni);
}
static pthread_once_t noms_une = PTHREAD_ONCE_INIT;
const char *nom_if(const char *n, bool vers_mac)
{
    pthread_once(&noms_une, noms_init);
    for (int i = 0; i < n_noms; i++) if (!strncmp(noms[i][!vers_mac], n, IF_NAMESIZE - 1)) return noms[i][vers_mac];
    return n;
}
int net_type_if(const char *n)
{
    char p[64];
    if (!strcmp(n, "lo")) return 1;
    snprintf(p, sizeof p, "/sys/class/net/%.20s/wireless", n);
    return access(p, F_OK) ? 2 : 3;
}
static uint32_t ifflags_mac(unsigned f)
{
    uint32_t m = f & 0xf; /* UP, BROADCAST, DEBUG, LOOPBACK */
    if (f & IFF_POINTOPOINT) m |= 0x10;
    if (f & IFF_RUNNING) m |= 0x40;
    if (f & IFF_NOARP) m |= 0x80;
    if (f & IFF_PROMISC) m |= 0x100;
    if (f & IFF_MULTICAST) m |= 0x8000;
    return m | (f & IFF_LOOPBACK ? 0 : 0x800 /* SIMPLEX */);
}

static size_t sdl(uint8_t *o, const struct ifaddrs *i, unsigned idx)
{
    const struct sockaddr_ll *ll = (const void *)i->ifa_addr;
    const char *n = nom_if(i->ifa_name, true);
    size_t nl = strlen(n), al = i->ifa_flags & IFF_LOOPBACK ? 0 : ll->sll_halen < 8 ? ll->sll_halen : 8, t = 8 + nl + al;
    if (t < 20) t = 20;
    memset(o, 0, t);
    o[0] = (uint8_t)t; o[1] = D_AF_LINK;
    o[2] = (uint8_t)idx; o[3] = (uint8_t)(idx >> 8);
    o[4] = i->ifa_flags & IFF_LOOPBACK ? 24 : 6; /* IFT_LOOP, IFT_ETHER */
    o[5] = (uint8_t)nl; o[6] = (uint8_t)al;
    memcpy(o + 8, n, nl);
    memcpy(o + 8 + nl, ll->sll_addr, al);
    return (t + 3) & ~(size_t)3;
}
static size_t rta(uint8_t *o, const struct sockaddr *a)
{
    uint32_t n = 28;
    adr_mac((const void *)a, a->sa_family == AF_INET6 ? 28 : 16, o, &n);
    if (a->sa_family == AF_INET6) { /* KAME : portée recopiée dans l'adresse des liens locaux (fe80:N::) */
        uint32_t sc; memcpy(&sc, o + 24, 4);
        if (o[8] == 0xfe && (o[9] & 0xc0) == 0x80) { o[10] = (uint8_t)(sc >> 8); o[11] = (uint8_t)sc; }
    }
    return (n + 3) & ~3u;
}

/* sysctl {CTL_NET, PF_ROUTE, 0, famille, NET_RT_IFLIST(3)/IFLIST2(6), carte} */
static size_t iflist(uint8_t *o, size_t cap, int af, bool v2, unsigned seul)
{
    struct ifaddrs *tous = NULL;
    size_t w = 0;
    if (getifaddrs(&tous)) return 0;
    for (struct ifaddrs *i = tous; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_PACKET) continue;
        unsigned idx = if_nametoindex(i->ifa_name);
        if ((seul && idx != seul) || w + 512 > cap) continue;
        uint32_t fl = ifflags_mac(i->ifa_flags), addrs = 0x10, mtu = 1500, un = 1;
        struct ifreq r = {0};
        snprintf(r.ifr_name, IFNAMSIZ, "%s", i->ifa_name);
        int q = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (q >= 0) { if (!ioctl(q, SIOCGIFMTU, &r)) mtu = (uint32_t)r.ifr_mtu; close(q); }
        uint8_t *h = o + w;
        size_t hl = v2 ? 160 : 112, dat = v2 ? 32 : 16;
        memset(h, 0, hl);
        h[2] = 5; h[3] = v2 ? 0x12 : 0xe; /* RTM_VERSION ; RTM_IFINFO2, RTM_IFINFO */
        memcpy(h + 4, &addrs, 4); memcpy(h + 8, &fl, 4);
        h[12] = (uint8_t)idx; h[13] = (uint8_t)(idx >> 8);
        h[dat] = i->ifa_flags & IFF_LOOPBACK ? 24 : 6; /* ifi_type */
        h[dat + 3] = i->ifa_flags & IFF_LOOPBACK ? 0 : 6; h[dat + 4] = i->ifa_flags & IFF_LOOPBACK ? 4 : 14;
        memcpy(h + dat + 8, &mtu, 4);
        if (v2) { uint64_t b = 1000000000; memcpy(h + dat + 16, &b, 8); } else { uint32_t b = 1000000000; memcpy(h + dat + 16, &b, 4); }
        (void)un;
        uint64_t c[4];
        activite_reseau(i->ifa_name, c);
        if (v2) { memcpy(h + dat + 24, &c[0], 8); memcpy(h + dat + 40, &c[2], 8); memcpy(h + dat + 64, &c[1], 8); memcpy(h + dat + 72, &c[3], 8); }
        else { uint32_t x[4] = {(uint32_t)c[0], (uint32_t)c[2], (uint32_t)c[1], (uint32_t)c[3]}; memcpy(h + dat + 20, &x[0], 4); memcpy(h + dat + 28, &x[1], 4); memcpy(h + dat + 40, &x[2], 4); memcpy(h + dat + 44, &x[3], 4); }
        size_t l = hl + sdl(h + hl, i, idx);
        h[0] = (uint8_t)l; h[1] = (uint8_t)(l >> 8);
        w += l;
        for (struct ifaddrs *a = tous; a; a = a->ifa_next) {
            if (!a->ifa_addr || strcmp(a->ifa_name, i->ifa_name)) continue;
            int f = a->ifa_addr->sa_family;
            if ((f != AF_INET && f != AF_INET6) || (af && af_lin(af) != f) || w + 160 > cap) continue;
            uint8_t *m = o + w;
            memset(m, 0, 20);
            uint32_t ad = 0x20;
            size_t p = 20;
            if (a->ifa_netmask) { ad |= 4; p += rta(m + p, a->ifa_netmask); }
            p += rta(m + p, a->ifa_addr);
            if (f == AF_INET && (a->ifa_flags & IFF_BROADCAST) && a->ifa_broadaddr) { ad |= 0x80; p += rta(m + p, a->ifa_broadaddr); }
            m[0] = (uint8_t)p; m[1] = (uint8_t)(p >> 8); m[2] = 5; m[3] = 0xc; /* RTM_NEWADDR */
            memcpy(m + 4, &ad, 4);
            m[12] = (uint8_t)idx; m[13] = (uint8_t)(idx >> 8);
            w += p;
        }
    }
    freeifaddrs(tous);
    return w;
}

bool net_sysctl(const int *mib, unsigned n, struct sc *s)
{
    if (n < 5 || mib[0] != 4 || mib[1] != D_AF_ROUTE) return false;
    uint8_t *old = PTR(2);
    size_t *lp = PTR(3), cap = 65536, l = 0;
    if (!lp) return true;
    if (mib[4] != 3 && mib[4] != 6) {
        LOG(1, "sysctl route : opération %d -> vide\n", mib[4]);
        *lp = 0;
        return true;
    }
    uint8_t *b = malloc(cap);
    if (b) l = iflist(b, cap, mib[3], mib[4] == 6, n > 5 ? (unsigned)mib[5] : 0);
    if (!old) *lp = l + l / 8;
    else if (*lp < l) s->err = 12;
    else { memcpy(old, b, l); *lp = l; }
    free(b);
    return true;
}

bool net_ioctl(int fd, uint32_t req, void *arg, struct sc *s)
{
    uint8_t *a = arg;
    if ((req >> 8 & 0xff) != 'i') {
        if (req == 0x40047307) { RET(ioctl(fd, SIOCATMARK, arg)); return true; }
        if (req == 0xc0407398) { /* SIOCGCONNINFO (struct so_cinforeq) */
            struct { uint32_t cid, drap, carte; int32_t err; uint64_t src; uint32_t nsrc, p1; uint64_t dst; uint32_t ndst, aux; uint64_t auxd; uint32_t naux, p2; } *c = arg;
            struct sockaddr_storage ss;
            socklen_t n = sizeof ss;
            bool co = !getpeername(fd, (void *)&ss, &n);
            if (c->dst && c->ndst) { if (co) adr_mac(&ss, n, (void *)c->dst, &c->ndst); else c->ndst = 0; }
            n = sizeof ss;
            if (c->src && c->nsrc) { if (!getsockname(fd, (void *)&ss, &n)) adr_mac(&ss, n, (void *)c->src, &c->nsrc); else c->nsrc = 0; }
            c->drap = co ? 0x2 : 0; /* CIF_CONNECTED */
            c->carte = net_carte_de(fd);
            c->err = net_erreur(fd, false);
            c->aux = 0;
            c->naux = 0;
            return true;
        }
        if (req == 0x800c6502 || req == 0x400c6503) return true; /* SIOCSKEVFILT, SIOCGKEVFILT */
        if (req == 0xc0644e03) { s->err = 2; return true; }      /* CTLIOCGINFO : extension absente */
        return false;
    }
    struct ifreq r = {0};
    char nom[17] = {0};
    memcpy(nom, a, 16);
    snprintf(r.ifr_name, IFNAMSIZ, "%s", nom_if(nom, false));
    int q = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), rc = 0;
    unsigned long l = 0;
    switch (req & 0xff) {
    case 17: rc = ioctl(q, SIOCGIFFLAGS, &r); if (!rc) { uint16_t f = (uint16_t)ifflags_mac((unsigned short)r.ifr_flags); memcpy(a + 16, &f, 2); } break;
    case 51: rc = ioctl(q, SIOCGIFMTU, &r); if (!rc) memcpy(a + 16, &r.ifr_mtu, 4); break;
    case 33: l = SIOCGIFADDR; break;
    case 34: l = SIOCGIFDSTADDR; break;
    case 35: l = SIOCGIFBRDADDR; break;
    case 37: l = SIOCGIFNETMASK; break;
    case 23: rc = ioctl(q, SIOCGIFMETRIC, &r); if (!rc) memset(a + 16, 0, 4); break;
    case 56: case 64: /* SIOCGIFMEDIA : {nom, current, mask, status, active, count, liste} : Ethernet actif */
        rc = ioctl(q, SIOCGIFFLAGS, &r);
        if (!rc) { uint32_t m[5] = {0x20, 0, r.ifr_flags & IFF_RUNNING ? 3 : 1, 0x100030, 0}; memcpy(a + 16, m, 20); }
        break;
    case 173: { /* SIOCGIFFUNCTIONALTYPE : 1 boucle, 2 filaire */
        uint32_t t = (uint32_t)net_type_if(r.ifr_name);
        memcpy(a + 16, &t, 4);
        break;
    }
    default:
        LOG(1, "ioctl réseau %#x (%s) non géré\n", req, nom);
        close(q);
        s->err = 45;
        return true;
    }
    if (l && !(rc = ioctl(q, l, &r))) { uint32_t n = 16; adr_mac((const void *)&r.ifr_addr, 16, a + 16, &n); }
    if (rc) s->err = errno_to_darwin(errno);
    if (q >= 0) close(q);
    return true;
}

/* ---- appels ------------------------------------------------------------------------ */

static int connecte(int fd, const uint8_t *d, uint32_t dl)
{
    struct sockaddr_storage ss;
    socklen_t l;
    int e = adr_lin(d, dl, &ss, &l);
    if (e) { errno = e; return -1; }
    int r = connect(fd, (void *)&ss, l);
    if (ss.ss_family != AF_UNIX && fd >= 0 && fd < NFD) {
        int g = errno;
        tentee[fd] = 1;
        kq_fd_connecte(fd);
        errno = g;
    }
    if (r && ss.ss_family == AF_UNIX && errno == ECONNREFUSED) errno = ENOENT; /* personne n'écoute : fichier absent */
    if (r && ss.ss_family == AF_UNIX && d[2]) LOG(1, "connexion à %.100s : %s\n", (const char *)d + 2, strerror(errno));
    if (ss.ss_family != AF_UNIX && (!r || errno == EINPROGRESS)) { int g = errno; necp_connecte(fd); errno = g; }
    if (ss.ss_family != AF_UNIX) LOG(2, "connect fd %d famille %d -> %d (%s)\n", fd, d[1], r, r ? strerror(errno) : "ok");
    return r;
}

static void accepte(struct sc *s)
{
    struct sockaddr_storage ss;
    socklen_t l = sizeof ss;
    int r = accept((int)A(0), (void *)&ss, &l);
    if (r < 0) { s->err = errno_to_darwin(errno); return; }
    bruit(r, net_sans_sigpipe((int)A(0)));
    int fl = fcntl((int)A(0), F_GETFL); /* BSD : le mode non bloquant est hérité */
    if (fl >= 0 && (fl & O_NONBLOCK)) fcntl(r, F_SETFL, fcntl(r, F_GETFL) | O_NONBLOCK);
    if (PTR(2)) adr_mac(&ss, l, PTR(1), PTR(2));
    s->rv = r;
}

bool net_syscall(int num, struct sc *s)
{
    switch (num) {
    case 97: { /* socket */
        int d = (int)A(0), t = (int)A(1), p = (int)A(2);
        if (d == D_AF_ROUTE || (d == D_AF_SYSTEM && p == 1)) { RET(socket(AF_UNIX, SOCK_DGRAM, 0)); return true; }
        if (d == D_AF_SYSTEM) { RET(socket(AF_UNIX, SOCK_DGRAM, 0)); return true; } /* CTLIOCGINFO répondra ENOENT */
        if (d != AF_UNIX && d != AF_INET && d != D_AF_INET6) { LOG(1, "socket : famille %d non gérée\n", d); s->err = 47; return true; }
        RET(socket(af_lin(d), t, p));
        if (!s->err) bruit((int)s->rv, false);
        return true;
    }
    case 135: { int f[2]; RET(socketpair(af_lin((int)A(0)), (int)A(1), (int)A(2), f)); if (!s->err) { bruit(f[0], false); bruit(f[1], false); memcpy(PTR(3), f, 8); } return true; }
    case 98: case 409: RET(connecte((int)A(0), PTR(1), (uint32_t)A(2))); return true;
    case 447: { /* connectx(fd, sa_endpoints_t *, associd, flags, iov, iovcnt, size_t *len, connid *) */
        const uint8_t *e = PTR(1);
        uint32_t srcif, sl, dl;
        const uint8_t *src, *dst;
        memcpy(&srcif, e, 4); memcpy(&src, e + 8, 8); memcpy(&sl, e + 16, 4); memcpy(&dst, e + 24, 8); memcpy(&dl, e + 32, 4);
        int fd = (int)A(0);
        if (srcif) { int i = (int)srcif; setsockopt(fd, SOL_SOCKET, 62, &i, 4); }
        if (src && sl) {
            struct sockaddr_storage ss; socklen_t l;
            if (!adr_lin(src, sl, &ss, &l) && bind(fd, (void *)&ss, l)) { s->err = errno_to_darwin(errno); return true; }
        }
        RET(connecte(fd, dst, dl));
        if (A(6)) *(uint64_t *)PTR(6) = 0;
        if (!s->err && A(4) && A(5)) {
            struct dmsghdr m = {.iov = A(4), .iovlen = (int)A(5)};
            ssize_t n = envoie(fd, &m, 0);
            if (n > 0 && A(6)) *(uint64_t *)PTR(6) = (uint64_t)n;
        }
        if (A(7)) *(uint32_t *)PTR(7) = 1;
        return true;
    }
    case 448: RET(shutdown((int)A(0), SHUT_RDWR)); return true; /* disconnectx */
    case 104: { /* bind */
        struct sockaddr_storage ss;
        socklen_t l;
        int e = adr_lin(PTR(1), (uint32_t)A(2), &ss, &l);
        if (e) { s->err = errno_to_darwin(e); return true; }
        RET(bind((int)A(0), (void *)&ss, l));
        if (ss.ss_family == AF_UNIX && !s->err && l > 2) {
            char mac[110] = {0}, hb[PATH_MAX];
            uint32_t n = (uint32_t)A(2) - 2;
            memcpy(mac, (uint8_t *)PTR(1) + 2, n < 104 ? n : 104);
            mknod(path_to_host(mac, hb, sizeof hb), S_IFSOCK | 0777, 0);
            LOG(1, "socket locale %s\n", mac);
        }
        return true;
    }
    case 106: RET(listen((int)A(0), (int)A(1))); return true;
    case 30: case 404: accepte(s); return true;
    case 32: case 31: {
        struct sockaddr_storage ss;
        socklen_t l = sizeof ss;
        int r = num == 32 ? getsockname((int)A(0), (void *)&ss, &l) : getpeername((int)A(0), (void *)&ss, &l);
        if (r) s->err = errno_to_darwin(errno);
        else adr_mac(&ss, l, PTR(1), PTR(2));
        return true;
    }
    case 105: do_setsockopt(s); return true;
    case 118: do_getsockopt(s); return true;
    case 134: RET(shutdown((int)A(0), (int)A(1))); return true;
    case 133: case 413: { /* sendto */
        struct iovec v = {PTR(1), A(2)};
        struct dmsghdr m = {.name = A(4), .namelen = (uint32_t)A(5), .iov = (uint64_t)&v, .iovlen = 1};
        RET(envoie((int)A(0), &m, (int)A(3)));
        return true;
    }
    case 29: case 403: { /* recvfrom */
        struct iovec v = {PTR(1), A(2)};
        struct dmsghdr m = {.name = A(4), .namelen = A(5) ? *(uint32_t *)PTR(5) : 0, .iov = (uint64_t)&v, .iovlen = 1};
        RET(recoit((int)A(0), &m, (int)A(3)));
        if (!s->err && A(5)) *(uint32_t *)PTR(5) = m.namelen;
        return true;
    }
    case 28: case 402: RET(envoie((int)A(0), PTR(1), (int)A(2))); return true;
    case 27: case 401: RET(recoit((int)A(0), PTR(1), (int)A(2))); return true;
    case 480: case 481: { /* recvmsg_x, sendmsg_x(fd, struct msghdr_x[], nombre, drapeaux) : msghdr + size_t datalen */
        uint8_t *t = PTR(1);
        unsigned k = 0, n = (unsigned)A(2);
        for (; k < n; k++) {
            struct dmsghdr *m = (void *)(t + k * 56);
            ssize_t r = num == 481 ? envoie((int)A(0), m, (int)A(3)) : recoit((int)A(0), m, (int)A(3) | (k ? 0x80 : 0));
            if (r < 0) { if (!k) s->err = errno_to_darwin(errno); break; }
            if (num == 480) memcpy(t + k * 56 + 48, &(uint64_t){(uint64_t)r}, 8);
        }
        if (!s->err) s->rv = k;
        return true;
    }
    case 230: case 417: { /* poll : POLLWRBAND 0x100 (0x200 sous Linux) ; POLLWRNORM = POLLOUT */
        struct pollfd *f = PTR(0);
        unsigned n = (unsigned)A(1);
        if (n > NFD) { s->err = 22; return true; }
        short petit[64], *av = n <= 64 ? petit : malloc(n * sizeof *av);
        for (unsigned i = 0; i < n; i++) { av[i] = f[i].events; f[i].events = (short)((av[i] & 0xff) | (av[i] & 0x100 ? POLLWRBAND : 0)); }
        int r = poll(f, n, (int)A(2)), e = errno;
        for (unsigned i = 0; i < n; i++) { f[i].events = av[i]; f[i].revents = (short)((f[i].revents & 0xff) | (f[i].revents & POLLWRBAND ? 0x100 : 0)); }
        if (av != petit) free(av);
        if (r < 0) s->err = errno_to_darwin(e); else s->rv = r;
        return true;
    }
    case 444: { /* change_fdguard_np(fd, garde, drapeaux, nouvelle garde, drapeaux, int *drapeaux fd) : gardes ignorées */
        int f = fcntl((int)A(0), F_GETFD);
        if (f < 0) { s->err = 9; return true; }
        if (A(5)) { *(int *)PTR(5) = f & FD_CLOEXEC ? 1 : 0; }
        return true;
    }
    default: return necp_syscall(num, s);
    }
}
