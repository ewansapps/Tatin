#pragma once
#include "common.h"

/* struct kevent_qos_s : 72 octets */
#define KEVQ_SIZE 72

/* Forme interne d'un événement (champs de kevent_qos_s). */
struct kevq {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
    /* Interne : message Mach à recevoir dans le thread qui traitera l'événement. */
    bool rcv_pending;
};

void do_kqueue(struct sc *s);
void kq_fd_connecte(int fd); /* après connect() : la socket devient surveillable */
void kq_fd_ferme(int fd); /* avant close(fd) : retire les knotes du descripteur, comme XNU */
void do_kevent(int num, struct sc *s);
void kevq_to_qos_bytes(const struct kevq *e, void *out72);
/* workq.c : remettre des événements à libdispatch via un thread de workqueue */
void workq_deliver_kevents(const struct kevq *evs, int n);
/* kqueue.c : appliquer les changements renvoyés par un thread de workqueue */
void workq_kevent_return(const void *changes, int n);

/* Réception différée d'un événement EVFILT_MACHPORT dans la zone de données
 * [base, base+*resid) d'un thread de workqueue (remplie du haut vers le bas).
 * Renvoie false si le message n'est plus disponible. */
bool kevq_machport_receive(struct kevq *e, uint64_t base, uint32_t total, uint32_t *resid, bool stack);

/* Workloops (kevent_id) */
void do_kevent_id(struct sc *s);
void do_workloop_ctl(struct sc *s);
uint64_t kq_wl_id(void *wl);
/* Lie le thread courant au workloop et récupère ses événements ; 0 : rien à
 * faire (le thread est alors délié). */
int kq_wl_bind(void *wl, struct kevq *evs, int max);
/* Applique les changements rendus par le thread lié puis récupère les
 * événements suivants ; 0 : le thread est délié. */
int kq_wl_return(void *wl, const void *changes, int n, struct kevq *evs, int max);
/* workq.c : demander un thread pour servir un workloop */
void workq_request_workloop(void *wl, uint64_t pp);
