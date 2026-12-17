#pragma once
#include <time.h>
#define EVFILT_READ (-1)
#define EVFILT_WRITE (-2)
#define EVFILT_TIMER (-7)
#define EVFILT_MACHPORT (-8)
#define EVFILT_USER (-10)
#define EV_ADD 1
#define EV_DELETE 2
#define EV_ENABLE 4
#define EV_DISABLE 8
#define EV_ONESHOT 0x10
#define EV_CLEAR 0x20
#define EV_ERROR 0x4000
#define EV_EOF 0x8000
#define NOTE_TRIGGER 0x01000000
#define NOTE_USECONDS 2
#define NOTE_NSECONDS 4
#pragma pack(4)
struct kevent { uintptr_t ident; int16_t filter; uint16_t flags; uint32_t fflags; intptr_t data; void *udata; };
#pragma pack()
struct kevent64_s { uint64_t ident; int16_t filter; uint16_t flags; uint32_t fflags; int64_t data; uint64_t udata, ext[2]; };
#define EV_SET(k, a, b, c, d, e, f) do { struct kevent *_k = (k); _k->ident = (a); _k->filter = (b); _k->flags = (c); _k->fflags = (d); _k->data = (e); _k->udata = (f); } while (0)
#define EV_SET64(k, a, b, c, d, e, f, g, h) do { struct kevent64_s *_k = (k); _k->ident = (a); _k->filter = (b); _k->flags = (c); _k->fflags = (d); _k->data = (e); _k->udata = (f); _k->ext[0] = (g); _k->ext[1] = (h); } while (0)
int kqueue(void); int kevent(int, const struct kevent *, int, struct kevent *, int, const struct timespec *);
int kevent64(int, const struct kevent64_s *, int, struct kevent64_s *, int, unsigned, const struct timespec *);
