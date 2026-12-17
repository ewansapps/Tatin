/* dispatch_after à une heure murale (dispatch_walltime) : doit se déclencher (horloge de la barre de menus). */
typedef unsigned long long u64;
extern void *dlsym(void *, const char *); extern int printf(const char *, ...);
#define F(t, n) t (*n)() = (t (*)())dlsym((void *)-2, #n)
static void fini(void *s) { F(long, dispatch_semaphore_signal); dispatch_semaphore_signal(s); }
int main(void)
{
    F(u64, dispatch_walltime); F(u64, dispatch_time); F(void *, dispatch_semaphore_create); F(void, dispatch_after_f); F(long, dispatch_semaphore_wait); F(void *, dispatch_get_global_queue);
    void *s = dispatch_semaphore_create(0L);
    dispatch_after_f(dispatch_walltime((void *)0, 500000000LL), dispatch_get_global_queue(0L, 0L), s, fini);
    if (!dispatch_semaphore_wait(s, dispatch_time(0ULL, 5000000000LL))) printf("minuteurmural : ok\n");
    return 0;
}
