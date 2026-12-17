/* Volume de la sortie par défaut, comme le curseur du Centre de contrôle :
 * lit, règle à 0,25, coupe puis rétablit le son (pilote son/OpenMacAudio). */
#include <stdint.h>
#include <dlfcn.h>
#include <stdio.h>
#define C4(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
typedef struct { uint32_t s, sc, el; } Adr;
typedef int (*Get)(uint32_t, const Adr *, uint32_t, const void *, uint32_t *, void *);
typedef int (*Set)(uint32_t, const Adr *, uint32_t, const void *, uint32_t, const void *);
typedef int (*Settable)(uint32_t, const Adr *, unsigned char *);
int main(int argc, char **argv)
{
    void *h = dlopen("/System/Library/Frameworks/CoreAudio.framework/CoreAudio", 2);
    Get get = (Get)dlsym(h, "AudioObjectGetPropertyData");
    Set set = (Set)dlsym(h, "AudioObjectSetPropertyData");
    Settable modif = (Settable)dlsym(h, "AudioObjectIsPropertySettable");
    if (!get || !set || !modif) { printf("volume : CoreAudio introuvable\n"); return 1; }
    Adr a = {C4('d', 'O', 'u', 't'), C4('g', 'l', 'o', 'b'), 0};
    uint32_t dev = 0, n = 4;
    int e = get(1, &a, 0, 0, &n, &dev);
    printf("sortie par défaut : %u (%d)\n", dev, e);
    Adr v = {C4('v', 'o', 'l', 'm'), C4('o', 'u', 't', 'p'), 0}, m = {C4('m', 'u', 't', 'e'), C4('o', 'u', 't', 'p'), 0};
    if (argc > 1 && argv[1][0] >= '0' && argv[1][0] <= '9') { /* volume X : règle seulement */
        float r = 0;
        for (const char *p = argv[1], *virg = 0; *p; p++) {
            if (*p == '.') virg = p; else if (!virg) r = r * 10 + (*p - '0'); else { float f = 1; for (const char *q = virg; q < p; q++) f /= 10; r += (*p - '0') * f; }
        }
        printf("réglage : %d\n", set(dev, &v, 0, 0, 4, &r));
        fflush(0);
        return 0;
    }
    unsigned char ok = 0;
    e = modif(dev, &v, &ok);
    float x = -1; n = 4;
    int e1 = get(dev, &v, 0, 0, &n, &x);
    printf("volume : %.3f (%d), réglable %d (%d)\n", x, e1, ok, e);
    float avant = x;
    float y = 0.25f;
    int e2 = set(dev, &v, 0, 0, 4, &y);
    x = -1; n = 4; get(dev, &v, 0, 0, &n, &x);
    printf("après réglage à 0,25 : %.3f (%d)\n", x, e2);
    uint32_t mu = 1, lu = 9; n = 4;
    int e3 = set(dev, &m, 0, 0, 4, &mu);
    get(dev, &m, 0, 0, &n, &lu);
    printf("muet : %u (%d)\n", lu, e3);
    mu = 0; set(dev, &m, 0, 0, 4, &mu);
    set(dev, &v, 0, 0, 4, &avant); /* état d'origine */
    if (e1 == 0 && ok && e2 == 0 && x > 0.24f && x < 0.26f && e3 == 0 && lu == 1) printf("volume : ok\n");
    fflush(0);
    return 0;
}
