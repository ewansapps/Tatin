/* Test de kqueue : minuterie, tube (lecture), événement utilisateur, puis
 * dispatch_after (minuterie libdispatch, qui passe par le kqueue de la
 * workqueue). */
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

static void later(void *ctx)
{
    printf("  dispatch_after exécuté\n");
    dispatch_semaphore_signal((dispatch_semaphore_t)ctx);
}

int main(void)
{
    int kq = kqueue();
    int fds[2];
    pipe(fds);
    struct kevent64_s ch[3];
    EV_SET64(&ch[0], 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 50, 0, 0, 0);   /* 50 ms */
    EV_SET64(&ch[1], fds[0], EVFILT_READ, EV_ADD, 0, 0, 0, 0, 0);
    EV_SET64(&ch[2], 7, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    kevent64(kq, ch, 3, NULL, 0, 0, NULL);
    write(fds[1], "abc", 3);
    struct kevent64_s trig;
    EV_SET64(&trig, 7, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
    kevent64(kq, &trig, 1, NULL, 0, 0, NULL);

    int seen_timer = 0, seen_read = 0, seen_user = 0;
    for (int round = 0; round < 5 && !(seen_timer && seen_read && seen_user); round++) {
        struct kevent64_s ev[4];
        struct timespec to = {1, 0};
        int n = kevent64(kq, NULL, 0, ev, 4, 0, &to);
        for (int i = 0; i < n; i++) {
            if (ev[i].filter == EVFILT_TIMER) { seen_timer = 1; printf("  minuterie (data=%lld)\n", ev[i].data); }
            if (ev[i].filter == EVFILT_READ) {
                seen_read = 1;
                printf("  lecture possible (%lld octets)\n", ev[i].data);
                char b[8];
                read(fds[0], b, sizeof b);
            }
            if (ev[i].filter == EVFILT_USER) { seen_user = 1; printf("  événement utilisateur\n"); }
        }
    }
    printf("kqueue : %s\n", seen_timer && seen_read && seen_user ? "ok" : "incomplet");

    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 100 * 1000000ll), dispatch_get_global_queue(0, 0), s, later);
    long r = dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 3ll * 1000000000));
    printf("dispatch_after : %s\n", r == 0 ? "ok" : "délai dépassé");
    return seen_timer && seen_read && seen_user && r == 0 ? 0 : 1;
}
