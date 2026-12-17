/* Test de libdispatch : 8 tâches sur une file globale concurrente, attente
 * par groupe, puis un sémaphore signalé depuis une tâche asynchrone. */
#include <dispatch/dispatch.h>
#include <stdio.h>

static long results[8];

static void work(void *ctx)
{
    long i = (long)ctx;
    long acc = 0;
    for (long k = 0; k <= 1000000; k++) acc += k % (i + 2);
    results[i] = acc;
}

static void ping(void *ctx)
{
    printf("  tâche asynchrone exécutée\n");
    dispatch_semaphore_signal((dispatch_semaphore_t)ctx);
}

int main(void)
{
    dispatch_queue_t q = dispatch_get_global_queue(0, 0);
    dispatch_group_t g = dispatch_group_create();
    for (long i = 0; i < 8; i++)
        dispatch_group_async_f(g, q, (void *)i, work);
    long r = dispatch_group_wait(g, dispatch_time(0, 10ll * 1000000000));
    printf("groupe terminé (%s)\n", r == 0 ? "ok" : "délai dépassé");
    for (int i = 0; i < 8; i++) printf("  résultat[%d] = %ld\n", i, results[i]);

    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    dispatch_async_f(q, s, ping);
    r = dispatch_semaphore_wait(s, dispatch_time(0, 5ll * 1000000000));
    printf("sémaphore : %s\n", r == 0 ? "ok" : "délai dépassé");
    return 0;
}
