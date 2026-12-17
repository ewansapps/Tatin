/* Variables de condition et verrous lecteurs-rédacteurs sous contention
 * (chemin psynch du noyau : cvwait/cvsignal/cvbroad, rw_rdlock/wrlock/unlock). */
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#define N 20000
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER, not_full = PTHREAD_COND_INITIALIZER;
static int queue, produced, consumed;

static void *producer(void *a)
{
    (void)a;
    for (int i = 0; i < N; i++) {
        pthread_mutex_lock(&m);
        while (queue >= 4) pthread_cond_wait(&not_full, &m);
        queue++;
        produced++;
        pthread_cond_signal(&not_empty);
        pthread_mutex_unlock(&m);
    }
    return NULL;
}

static void *consumer(void *a)
{
    (void)a;
    for (int i = 0; i < N; i++) {
        pthread_mutex_lock(&m);
        while (queue == 0) pthread_cond_wait(&not_empty, &m);
        queue--;
        consumed++;
        pthread_cond_broadcast(&not_full);
        pthread_mutex_unlock(&m);
    }
    return NULL;
}

static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static long shared_a, shared_b, bad;

static void *reader(void *a)
{
    (void)a;
    for (int i = 0; i < N; i++) {
        pthread_rwlock_rdlock(&rw);
        if (shared_a != shared_b) bad++;
        pthread_rwlock_unlock(&rw);
    }
    return NULL;
}

static void *writer(void *a)
{
    (void)a;
    for (int i = 0; i < N / 4; i++) {
        pthread_rwlock_wrlock(&rw);
        shared_a++;
        shared_b++;
        pthread_rwlock_unlock(&rw);
    }
    return NULL;
}

int main(void)
{
    pthread_t t[12];
    for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, producer, NULL);
    for (int i = 3; i < 6; i++) pthread_create(&t[i], NULL, consumer, NULL);
    for (int i = 0; i < 6; i++) pthread_join(t[i], NULL);
    printf("conditions : produits %d consommés %d\n", produced, consumed);

    for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, reader, NULL);
    for (int i = 8; i < 12; i++) pthread_create(&t[i], NULL, writer, NULL);
    for (int i = 0; i < 12; i++) pthread_join(t[i], NULL);
    printf("rwlock : écritures %ld incohérences %ld\n", shared_a, bad);

    /* attente avec délai : doit expirer */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&m);
    int r = pthread_cond_timedwait(&not_empty, &m, &ts);
    pthread_mutex_unlock(&m);
    printf("attente limitée : %s\n", r == 60 ? "expirée" : "?");

    int ok = produced == 3 * N && consumed == 3 * N && shared_a == N && bad == 0 && r == 60;
    printf("psynch2 -> %s\n", ok ? "ok" : "ÉCHEC");
    return !ok;
}
