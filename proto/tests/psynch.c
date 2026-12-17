/* Contention sur un mutex récursif (chemin psynch du noyau) : 8 threads,
 * 100000 verrouillages chacun, prises récursives imbriquées. */
#include <pthread.h>
#include <stdio.h>

static pthread_mutex_t m;
static long counter;

static void *worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        pthread_mutex_lock(&m);
        pthread_mutex_lock(&m); /* récursif */
        counter++;
        pthread_mutex_unlock(&m);
        pthread_mutex_unlock(&m);
    }
    return NULL;
}

int main(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m, &a);
    pthread_t t[8];
    for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    printf("mutex récursif : compteur = %ld -> %s\n", counter, counter == 800000 ? "ok" : "ÉCHEC");
    return counter != 800000;
}
