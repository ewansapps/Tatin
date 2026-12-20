/* Réserve de threads : 200 travaux ordinaires bloqués, qu'une file série doit débloquer. Attend « réserve : ok ».
 * Avec 64 threads en tout, la file n'en trouvait plus aucun (Mail figé par 1500 notifications). */
#include <dispatch/dispatch.h>
#include <stdio.h>
unsigned sleep(unsigned);
dispatch_queue_t dispatch_queue_create(const char *, void *);
int main(void)
{
    dispatch_queue_t serie = dispatch_queue_create("serie", 0);
    dispatch_semaphore_t s = dispatch_semaphore_create(0), fin = dispatch_semaphore_create(0);
    for (int i = 0; i < 200; i++)
        dispatch_async(dispatch_get_global_queue(0, 0), ^{ dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER); dispatch_semaphore_signal(fin); });
    sleep(1);
    dispatch_async(serie, ^{ for (int i = 0; i < 200; i++) dispatch_semaphore_signal(s); });
    int n = 0;
    while (n < 200 && !dispatch_semaphore_wait(fin, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) n++;
    printf("réserve : %s (%d sur 200)\n", n == 200 ? "ok" : "bloquée", n);
    return n != 200;
}
