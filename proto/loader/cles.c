/*
 * AppleKeyStore en logiciel : sur un Mac, ce pilote fait chiffrer par la puce de sécurité les clés du trousseau
 * moderne (secd). Ici, elles sont emballées (AES-256, RFC 3394) avec une clé maîtresse tirée au hasard, gardée dans
 * ~/Library/Keychains/openmac-materiel.cle et lisible par l'utilisateur seul. Protection : celle de ce fichier, pas
 * celle d'une puce.
 *
 * Méthodes relevées en observant les demandes de secd (noms publics des fonctions aks_* dans ses journaux) :
 *   0 ouvrir ; 14 sac système(sac) -> sac ; 7 état(sac) -> état ; 10 emballer(sac, classe ; clé) -> clé emballée, classe ;
 *   11 déballer(sac, classe ; clé emballée) -> clé
 */
#include "common.h"
#include "cles.h"
#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <pthread.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define DOSSIER_CLE "/Users/mac/Library/Keychains"
#define NON_GERE ((int32_t)0xe00002c7)
#define MAUVAIS ((int32_t)0xe00002c2)
#define ECHEC ((int32_t)0xe00002bc)
#define AESNI __attribute__((target("aes,sse2")))

/* seul secd le voit : les autres programmes se passent de puce et marchent déjà ainsi */
bool cles_utilisable(void) { return !strcmp(g_exe_path, "/usr/libexec/secd"); }

AESNI static void cles_aes(const uint8_t k[32], __m128i e[15])
{
    __m128i a = _mm_loadu_si128((const __m128i *)k), b = _mm_loadu_si128((const __m128i *)(k + 16)), t;
    e[0] = a; e[1] = b;
#define PAIRE(i, rc) \
    t = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(b, rc), 0xff); \
    a = _mm_xor_si128(a, _mm_slli_si128(a, 4)); a = _mm_xor_si128(a, _mm_slli_si128(a, 8)); e[i] = a = _mm_xor_si128(a, t);
#define IMPAIRE(i) \
    t = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(a, 0), 0xaa); \
    b = _mm_xor_si128(b, _mm_slli_si128(b, 4)); b = _mm_xor_si128(b, _mm_slli_si128(b, 8)); e[i] = b = _mm_xor_si128(b, t);
    PAIRE(2, 1) IMPAIRE(3) PAIRE(4, 2) IMPAIRE(5) PAIRE(6, 4) IMPAIRE(7) PAIRE(8, 8) IMPAIRE(9)
    PAIRE(10, 16) IMPAIRE(11) PAIRE(12, 32) IMPAIRE(13) PAIRE(14, 64)
}

AESNI static void bloc(const __m128i e[15], uint8_t b[16], bool dechiffrer)
{
    __m128i x = _mm_loadu_si128((const __m128i *)b);
    if (!dechiffrer) {
        x = _mm_xor_si128(x, e[0]);
        for (int i = 1; i < 14; i++) x = _mm_aesenc_si128(x, e[i]);
        x = _mm_aesenclast_si128(x, e[14]);
    } else {
        x = _mm_xor_si128(x, e[14]);
        for (int i = 13; i > 0; i--) x = _mm_aesdec_si128(x, _mm_aesimc_si128(e[i]));
        x = _mm_aesdeclast_si128(x, e[0]);
    }
    _mm_storeu_si128((__m128i *)b, x);
}

/* RFC 3394 ; n octets (multiple de 8, au moins 16) -> n + 8 */
AESNI void cles_emballer(const uint8_t k[32], const uint8_t *clair, uint32_t n, uint8_t *o)
{
    __m128i e[15];
    uint8_t b[16];
    cles_aes(k, e);
    memset(b, 0xa6, 8);
    memmove(o + 8, clair, n);
    for (uint64_t j = 0, t = 1; j < 6; j++)
        for (uint32_t i = 8; i <= n; i += 8, t++) {
            memcpy(b + 8, o + i, 8);
            bloc(e, b, false);
            for (int z = 0; z < 8; z++) b[7 - z] ^= (uint8_t)(t >> (8 * z));
            memcpy(o + i, b + 8, 8);
        }
    memcpy(o, b, 8);
}

AESNI bool cles_deballer(const uint8_t k[32], const uint8_t *c, uint32_t n, uint8_t *o) /* n octets -> n - 8 ; faux si altéré */
{
    __m128i e[15];
    uint8_t b[16], diff = 0;
    cles_aes(k, e);
    memcpy(b, c, 8);
    n -= 8;
    memmove(o, c + 8, n);
    for (uint64_t t = 6ull * (n / 8); t;)
        for (uint32_t i = n; i >= 8; i -= 8, t--) {
            for (int z = 0; z < 8; z++) b[7 - z] ^= (uint8_t)(t >> (8 * z));
            memcpy(b + 8, o + i - 8, 8);
            bloc(e, b, true);
            memcpy(o + i - 8, b + 8, 8);
        }
    for (int z = 0; z < 8; z++) diff |= b[z] ^ 0xa6;
    if (diff) memset(o, 0, n);
    return !diff;
}

#ifndef CLES_ESSAI
static uint8_t maitresse[32];
static bool prete;

/* Lit la clé maîtresse, ou la crée. Jamais remplacée si elle est illisible : tout ce qu'elle protège serait perdu. */
static bool charger(void)
{
    static pthread_mutex_t v = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&v);
    for (int essai = 0; essai < 2 && !prete; essai++) {
        int fd = open(DOSSIER_CLE "/openmac-materiel.cle", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) {
            prete = read(fd, maitresse, 32) == 32;
            close(fd);
            break;
        }
        if (errno != ENOENT) break;
        char n[128];
        uint8_t c[32];
        snprintf(n, sizeof n, DOSSIER_CLE "/.openmac-materiel.%d", getpid());
        if (getrandom(c, 32, 0) != 32 || (fd = open(n, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) break;
        bool ok = write(fd, c, 32) == 32 && !fsync(fd);
        close(fd);
        if (ok && link(n, DOSSIER_CLE "/openmac-materiel.cle") && errno != EEXIST) ok = false;
        unlink(n);
        explicit_bzero(c, 32);
        if (!ok) break;
    }
    if (!prete) LOG(0, "trousseau : clé maîtresse illisible (" DOSSIER_CLE "/openmac-materiel.cle)\n");
    pthread_mutex_unlock(&v);
    return prete;
}

int32_t cles_methode(uint32_t sel, const uint64_t *sc, uint32_t ns, const uint8_t *inb, uint32_t ninb, uint8_t *outb,
                     uint32_t *noutb, uint64_t *outs, uint32_t *nouts)
{
    uint32_t place = *noutb, places = *nouts;
    *noutb = *nouts = 0;
    switch (sel) {
    case 0: return 0;
    case 14: /* aks_get_system : un seul sac */
        if (ns < 1 || places < 1) return MAUVAIS;
        outs[0] = sc[0]; *nouts = 1;
        return 0;
    case 7: /* aks_get_lock_state : 1 verrouillé, 2 sans code, 4 déjà déverrouillé depuis le démarrage (SecAKSWrappers.h) */
        if (places < 1) return MAUVAIS;
        outs[0] = 4; *nouts = 1;
        return 0;
    case 10: /* aks_wrap_key */
        if (ns < 2 || ninb < 16 || ninb > 1024 || ninb % 8 || place < ninb + 8) return MAUVAIS;
        if (!charger()) return ECHEC;
        cles_emballer(maitresse, inb, ninb, outb);
        *noutb = ninb + 8;
        if (places) { outs[0] = sc[1]; *nouts = 1; }
        return 0;
    case 11: /* aks_unwrap_key */
        if (ninb < 24 || ninb > 1032 || ninb % 8 || place < ninb - 8) return MAUVAIS;
        if (!charger() || !cles_deballer(maitresse, inb, ninb, outb)) return ECHEC;
        *noutb = ninb - 8;
        return 0;
    }
    LOG(1, "AppleKeyStore : méthode %u non gérée (%u scalaires, %u octets, réponse %u + %u)\n", sel, ns, ninb, place, places);
    return NON_GERE;
}
#endif
