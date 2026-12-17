/*
 * Pont audio entre le pilote macOS OpenMacAudio (son/) et PipeWire.
 *
 * Le pilote écrit le mélange de coreaudiod (stéréo, flottants 32 bits,
 * 48 kHz) dans le tube /tmp/openmac-son, par paquets, au rythme de l'horloge
 * du système. Ici :
 *  - un fil lecteur vide le tube dans une réserve circulaire ;
 *  - le fil temps réel de PipeWire y puise exactement ce que la carte son
 *    demande. S'il manque du son, il complète par du silence (compté dans
 *    le journal), puis attend que la réserve soit de nouveau remplie ;
 *  - la dérive entre les deux horloges est corrigée en retirant ou en
 *    doublant une image de temps en temps (inaudible).
 *
 * Usage : son [volume 0..1]
 * Variables : SON_RESERVE (ms d'avance visées, défaut 30), SON_CIBLE (sortie
 * PipeWire), SON_TRACE=1 (état chaque seconde), SON_COPIE=fichier (copie de
 * ce qui est joué, pour les essais).
 * Compilation : cc -O2 -o tools/son tools/son.c $(pkg-config --cflags --libs libpipewire-0.3)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#define TUBE "/tmp/openmac-son"
#define TAUX 48000
#define VOIES 2
#define CAPACITE (TAUX * 2) /* images : 2 s */

static float anneau[CAPACITE * VOIES];
static _Atomic uint64_t ecrites, lues; /* compteurs d'images (producteur / consommateur) */
static uint32_t cible;                  /* réserve visée (images) */
static float volume = 1.0f;
static FILE *copie;
static volatile sig_atomic_t fin;

/* statistiques (fil temps réel -> fil principal) */
static _Atomic uint64_t st_manque, st_retirees, st_doublees, st_jetees, st_trous, st_coupures;
static uint64_t attente_images; /* silence donné depuis le dernier manque */
static double moyenne;
static int en_attente = 1; /* attend que la réserve soit pleine avant de jouer */

static struct pw_thread_loop *boucle;
static struct pw_stream *flux;

static uint64_t remplissage(void) { return atomic_load(&ecrites) - atomic_load(&lues); }

static void lire_tube(int fd)
{
    static uint8_t reste[VOIES * 4];
    static size_t nreste;
    uint8_t tampon[16384];
    for (;;) {
        ssize_t n = read(fd, tampon, sizeof tampon);
        if (n <= 0) return;
        size_t i = 0;
        while (i < (size_t)n) {
            size_t k = sizeof reste - nreste;
            if (k > (size_t)n - i) k = (size_t)n - i;
            memcpy(reste + nreste, tampon + i, k);
            nreste += k;
            i += k;
            if (nreste < sizeof reste) break;
            nreste = 0;
            uint64_t w = atomic_load(&ecrites);
            if (w - atomic_load(&lues) >= CAPACITE) { atomic_fetch_add(&st_jetees, 1); continue; } /* réserve pleine */
            memcpy(&anneau[(w % CAPACITE) * VOIES], reste, sizeof reste);
            atomic_store(&ecrites, w + 1);
        }
    }
}

static void *lecteur(void *arg)
{
    int fd = *(int *)arg;
    struct pollfd p = {fd, POLLIN, 0};
    while (!fin) {
        if (poll(&p, 1, 100) > 0) lire_tube(fd);
        /* retard accumulé (ex. le son a continué pendant une pause) : rattraper d'un coup */
        uint64_t r = remplissage();
        if (r > 4ull * cible + TAUX / 10) {
            atomic_fetch_add(&st_jetees, r - cible);
            atomic_fetch_add(&lues, r - cible);
        }
    }
    return NULL;
}

static void a_traiter(void *data)
{
    (void)data;
    struct pw_buffer *b = pw_stream_dequeue_buffer(flux);
    if (!b) return;
    struct spa_buffer *buf = b->buffer;
    float *dst = buf->datas[0].data;
    if (!dst) { pw_stream_queue_buffer(flux, b); return; }
    uint32_t max = buf->datas[0].maxsize / (VOIES * 4);
    uint32_t n = b->requested ? (uint32_t)b->requested : 1024;
    if (n > max) n = max;

    uint64_t r = remplissage();
    if (en_attente && r >= cible) {
        en_attente = 0;
        /* son revenu moins de 0,2 s après un manque : vraie coupure (audible), pas une fin de lecture */
        if (atomic_load(&st_trous) && attente_images < TAUX / 5) atomic_fetch_add(&st_coupures, 1);
        moyenne = (double)r; /* la moyenne repart de la réserve pleine */
    }
    if (en_attente) attente_images += n;
    else moyenne += ((double)r - moyenne) * 0.001; /* ~ moyenne sur 10 s */
    uint64_t pos = atomic_load(&lues);
    uint32_t i = 0;
    if (!en_attente) {
        /* correction de dérive : une image retirée ou doublée par paquet au plus */
        int64_t ajust = 0;
        if (moyenne > 1.5 * cible && r > n + 1) { pos++; ajust = 1; atomic_fetch_add(&st_retirees, 1); moyenne -= 1; }
        uint64_t dispo = atomic_load(&ecrites) - pos;
        bool doubler = !ajust && moyenne < 0.5 * cible && dispo >= 1;
        for (; i < n && dispo > 0; i++) {
            const float *s = &anneau[(pos % CAPACITE) * VOIES];
            for (int c = 0; c < VOIES; c++) dst[i * VOIES + c] = s[c] * volume;
            if (doubler && i == 0) { doubler = false; atomic_fetch_add(&st_doublees, 1); moyenne += 1; continue; }
            pos++;
            dispo--;
        }
        atomic_store(&lues, pos);
        if (i < n) { /* manque : silence, puis on attend de refaire la réserve */
            atomic_fetch_add(&st_manque, n - i);
            atomic_fetch_add(&st_trous, 1);
            en_attente = 1;
            attente_images = n - i;
        }
    }
    if (i < n) memset(dst + i * VOIES, 0, (size_t)(n - i) * VOIES * 4);
    if (copie) fwrite(dst, VOIES * 4, n, copie);
    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = VOIES * 4;
    buf->datas[0].chunk->size = n * VOIES * 4;
    pw_stream_queue_buffer(flux, b);
}

static const struct pw_stream_events evenements = {
    PW_VERSION_STREAM_EVENTS,
    .process = a_traiter,
};

static void arreter(int s) { (void)s; fin = 1; }

int main(int argc, char **argv)
{
    if (argc > 1) volume = strtof(argv[1], NULL);
    if (!(volume >= 0.0f && volume <= 1.0f)) volume = 1.0f;
    const char *e = getenv("SON_RESERVE");
    int ms = e ? atoi(e) : 30;
    if (ms < 5 || ms > 500) ms = 30;
    cible = (uint32_t)(TAUX * ms / 1000);
    moyenne = cible;
    if ((e = getenv("SON_COPIE")) && *e) copie = fopen(e, "wb");

    if (mkfifo(TUBE, 0600) && errno != EEXIST) { perror(TUBE); return 1; }
    int fd = open(TUBE, O_RDWR | O_NONBLOCK | O_CLOEXEC); /* jamais de fin de fichier, même sans pilote */
    if (fd < 0) { perror(TUBE); return 1; }
    fcntl(fd, F_SETPIPE_SZ, 65536);

    signal(SIGTERM, arreter);
    signal(SIGINT, arreter);
    pw_init(&argc, &argv);
    boucle = pw_thread_loop_new("openmac-son", NULL);
    char latence[32];
    snprintf(latence, sizeof latence, "%u/%u", cible / 2 < 256 ? 256 : cible / 2, TAUX);
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_APP_NAME, "openmac", PW_KEY_NODE_NAME, "openmac", PW_KEY_NODE_DESCRIPTION, "macOS (openmac)",
        PW_KEY_NODE_LATENCY, latence, NULL);
    if ((e = getenv("SON_CIBLE")) && *e) pw_properties_set(props, PW_KEY_TARGET_OBJECT, e);
    flux = pw_stream_new_simple(pw_thread_loop_get_loop(boucle), "macOS", props, &evenements, NULL);

    uint8_t tampon[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(tampon, sizeof tampon);
    struct spa_audio_info_raw info = {.format = SPA_AUDIO_FORMAT_F32, .rate = TAUX, .channels = VOIES,
                                      .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR}};
    const struct spa_pod *params[1] = {spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &info)};
    if (pw_stream_connect(flux, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
                          params, 1) < 0) {
        fprintf(stderr, "son : connexion à PipeWire impossible\n");
        return 1;
    }
    pw_thread_loop_start(boucle);
    pthread_t th;
    pthread_create(&th, NULL, lecteur, &fd);
    fprintf(stderr, "son : réserve %d ms, volume %.2f\n", ms, volume);

    bool trace = getenv("SON_TRACE") != NULL;
    uint64_t coupures_vues = 0;
    while (!fin) {
        struct timespec t = {1, 0};
        nanosleep(&t, NULL);
        uint64_t co = atomic_load(&st_coupures);
        if (trace || co != coupures_vues)
            fprintf(stderr, "son : réserve %llu images ; coupures %llu, manques %llu (%llu images), retirées %llu, doublées %llu, jetées %llu\n",
                    (unsigned long long)remplissage(), (unsigned long long)co, (unsigned long long)atomic_load(&st_trous),
                    (unsigned long long)atomic_load(&st_manque),
                    (unsigned long long)atomic_load(&st_retirees), (unsigned long long)atomic_load(&st_doublees),
                    (unsigned long long)atomic_load(&st_jetees));
        coupures_vues = co;
    }
    pw_thread_loop_stop(boucle);
    pw_stream_destroy(flux);
    pw_thread_loop_destroy(boucle);
    if (copie) fclose(copie);
    pw_deinit();
    return 0;
}
