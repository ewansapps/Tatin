/* EventLink : signaler une extrémité réveille l'autre (compteur 1), attente
 * sans blocage sur la première : délai dépassé (49). */
extern void *dlsym(void *, const char *); extern int printf(const char *, ...);
#define F(t, n, ...) t (*n)(__VA_ARGS__) = (t (*)(__VA_ARGS__))dlsym((void *)-2, #n)
int main(void)
{
    F(unsigned, mach_task_self);
    F(int, mach_eventlink_create, unsigned, int, unsigned *);
    F(int, mach_eventlink_signal, unsigned, unsigned long);
    F(int, mach_eventlink_wait_until, unsigned, unsigned long *, int, int, unsigned long);
    F(int, mach_eventlink_destroy, unsigned);
    unsigned pair[2] = {0, 0};
    int r = mach_eventlink_create(mach_task_self(), 0, pair);
    int s = mach_eventlink_signal(pair[0], 0);
    unsigned long c = 0, c2 = 0;
    int w = mach_eventlink_wait_until(pair[1], &c, 0, 1, 0);
    int w2 = mach_eventlink_wait_until(pair[0], &c2, 1 /* sans attente */, 1, 0);
    int d = mach_eventlink_destroy(pair[0]);
    printf("eventlink : création %d, signal %d, attente %d (compteur %lu), sans attente %d, destruction %d\n", r, s, w, c, w2, d);
    if (r == 0 && s == 0 && w == 0 && c == 1 && w2 == 49 && d == 0) printf("eventlink : ok\n");
    return 0;
}
