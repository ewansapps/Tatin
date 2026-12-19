/*
 * Écran virtuel : imitation d'un IOFramebuffer (IOGraphics d'Apple, source
 * ouverte : IOFramebuffer.cpp, IOFramebufferUserClient.cpp).
 *
 * Retina : OPENMAC_ECHELLE=2, OPENMAC_RESOLUTION étant en pixels. macOS ne propose ses modes Retina que pour un écran
 * de classe 4K au démarrage : on en annonce un, qui a aussi le mode voulu.
 * Modes : la résolution de démarrage (OPENMAC_RESOLUTION, défaut 1920x1080,
 * mode 1, natif) et les tailles standard plus petites ; setDisplayMode en change.
 * 32 bits par pixel (« --------RRRRRRRRGGGGGGGGBBBBBBBB »),
 * 60 Hz. La mémoire d'image est un memfd (partageable plus tard avec une
 * fenêtre Wayland) ; la mémoire du curseur partagé (StdFBShmem_t, 5360
 * octets + images) est construite comme dans IOFramebuffer::createSharedCursor.
 */
#define _GNU_SOURCE
#include "common.h"
#include <pthread.h>
#include <time.h>
#include "fb.h"
#include "accel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FB_W ((int)ecran_mode()->w)
#define FB_H ((int)ecran_mode()->h)
#define FB_MODE ((int)mode_cour + 1)
#define SHMEM_SIZE 5360          /* sizeof(StdFBShmem_t) */
#define SHMEM_VERSION_OFF 56
#define SHMEM_STRUCTSIZE_OFF 60
#define SHMEM_CURSORSHOW_OFF 8
#define SHMEM_HWCURSOR_OFF 200
#define SHMEM_SCREENBOUNDS_OFF 48 /* IOGBounds {minx, maxx, miny, maxy} (16 bits) */
#define SHMEM_VBLTIME_OFF 64      /* AbsoluteTime vblTime, vblDelta, u64 vblCount */

#define kIOReturnSuccess 0
#define kIOReturnUnsupported ((int32_t)0xe00002c7)
#define kIOReturnBadArgument ((int32_t)0xe00002c2)
#define kIOReturnNoMemory ((int32_t)0xe00002bd)

static uint8_t *vram, *shmem;

/* Mode d'affichage : 1920x1080 = timings CEA (ceux d'avant) ; autre taille =
 * CVT à blancs réduits (VESA), 60 Hz. Taille physique : 0,3125 mm par pixel. */
#define MODES_MAX 12
#define CHOIX "/Library/Preferences/org.openmac.ecran" /* persistant (OPENMAC_LIER) */
static struct ecran_mode modes[MODES_MAX];
static unsigned n_modes, mode_cour, mode_natif; /* indices (identifiant = indice + 1) ; le mode 1 est celui
                                                * du démarrage (WindowServer prend le premier) */
static uint8_t edid[128];

static void timings(struct ecran_mode *m, unsigned w, unsigned h)
{
    m->w = w; m->h = h;
    if (w == 1920 && h == 1080) {
        m->hblank = 280; m->hfp = 88; m->hsw = 44; m->vblank = 45; m->vfp = 4; m->vsw = 5; m->clk = 148500000;
    } else {
        m->hblank = 160; m->hfp = 48; m->hsw = 32; m->vfp = 3; m->vsw = 5;
        m->vblank = (uint32_t)(h * 0.02838 + 1.5); /* ≥ 460 µs de blanc vertical */
        if (m->vblank < m->vfp + m->vsw + 6) m->vblank = m->vfp + m->vsw + 6;
        uint64_t c = (uint64_t)(w + m->hblank) * (h + m->vblank) * 60;
        m->clk = (c + 125000) / 250000 * 250000; /* pas de 0,25 MHz */
    }
    m->mm_w = w * 5 / 16; m->mm_h = h * 5 / 16;
}

/* descripteur de timing détaillé (18 octets) d'un mode */
static void dtd(uint8_t *d, const struct ecran_mode *m)
{
    uint32_t pc = (uint32_t)(m->clk / 10000), hf = m->hfp, hs = m->hsw, vf = m->vfp, vs = m->vsw, w = m->w, h = m->h;
    memset(d, 0, 18);
    d[0] = pc & 0xff; d[1] = pc >> 8;
    d[2] = w & 0xff; d[3] = m->hblank & 0xff; d[4] = (uint8_t)(((w >> 8) << 4) | (m->hblank >> 8));
    d[5] = h & 0xff; d[6] = m->vblank & 0xff; d[7] = (uint8_t)(((h >> 8) << 4) | (m->vblank >> 8));
    d[8] = hf & 0xff; d[9] = hs & 0xff; d[10] = (uint8_t)(((vf & 15) << 4) | (vs & 15));
    d[11] = (uint8_t)(((hf >> 8) << 6) | ((hs >> 8) << 4) | ((vf >> 4) << 2) | (vs >> 4));
    d[12] = m->mm_w & 0xff; d[13] = m->mm_h & 0xff; d[14] = (uint8_t)(((m->mm_w >> 8) << 4) | (m->mm_h >> 8));
    d[17] = 0x1e; /* synchros séparées, positives */
}

static void mode_calculer(void)
{
    unsigned w = 1920, h = 1080;
    const char *e = getenv("OPENMAC_RESOLUTION"), *r = getenv("OPENMAC_ECHELLE");
    const bool retina = r && *r == '2';
    if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 640 && h >= 480 && w <= (retina ? 6144 : 3840) && h <= (retina ? 3456 : 2160)) {
        w &= ~7u; h &= ~1u;
    } else { w = 1920; h = 1080; }
    struct ecran_mode *m = &modes[0];
    timings(m, w, h);
    n_modes = 1;
    if (retina && (w < 3840 || h < 2160)) { /* fenetres/module.c passe ensuite au mode 2 */
        modes[1] = modes[0];
        timings(m, w < 3840 ? 3840 : w, h < 2160 ? 2160 : h);
        modes[1].mm_w = m->mm_w; modes[1].mm_h = m->mm_h;
        n_modes = 2;
    }
    /* tailles standard plus petites (le moniteur garde sa taille physique) */
    static const uint16_t std[][2] = {{3840, 2160}, {3200, 1800}, {2560, 1600}, {2560, 1440}, {2048, 1152}, {1920, 1200},
                                      {1920, 1080}, {1680, 1050}, {1600, 900}, {1440, 900}, {1280, 800}, {1280, 720},
                                      {1024, 768}};
    for (unsigned k = 0; k < sizeof std / sizeof std[0] && n_modes < MODES_MAX; k++) {
        if (std[k][0] > w || std[k][1] > h || (std[k][0] == w && std[k][1] == h)) continue;
        timings(&modes[n_modes], std[k][0], std[k][1]);
        modes[n_modes].mm_w = m->mm_w; modes[n_modes].mm_h = m->mm_h;
        n_modes++;
    }
    /* mode choisi lors d'une session précédente (Réglages Système > Moniteurs) */
    FILE *f = getenv("OPENMAC_RESOLUTION_IMPOSEE") ? NULL : fopen(CHOIX, "r"); /* imposée : mode fenêtres */
    unsigned cw, ch;
    if (f && fscanf(f, "%ux%u", &cw, &ch) == 2)
        for (unsigned k = 0; k < n_modes; k++)
            if (modes[k].w == cw && modes[k].h == ch && k) { /* en tête de liste */
                struct ecran_mode t = modes[0];
                modes[0] = modes[k];
                modes[k] = t;
                mode_natif = k;
            }
    if (f) fclose(f);
    /* EDID : en-tête, fabricant « OMC », produit 1, série 1, version 1.3, numérique ;
     * timing préféré = mode de démarrage (WindowServer le prend), 2e = natif */
    m = &modes[0];
    static const uint8_t tete[20] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x3d, 0xa3, 0x01, 0x00,
                                     0x01, 0x00, 0x00, 0x00, 0x01, 0x23, 0x01, 0x03};
    memcpy(edid, tete, 20);
    edid[20] = 0x80;
    edid[21] = (uint8_t)((m->mm_w + 5) / 10); edid[22] = (uint8_t)((m->mm_h + 5) / 10);
    edid[23] = 0x78; edid[24] = 0x0a;
    static const uint8_t couleurs[10] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    memcpy(edid + 25, couleurs, 10);
    for (int k = 38; k < 54; k++) edid[k] = 0x01; /* pas de timings standard */
    /* un descripteur s'arrête à 4095 pixels et 655 MHz : au-delà, on y met la 4K */
    struct ecran_mode petit = modes[0];
    if (petit.w > 4095 || petit.h > 4095 || petit.clk > 655000000) { timings(&petit, 3840, 2160); petit.mm_w = m->mm_w; petit.mm_h = m->mm_h; }
    dtd(edid + 54, &petit);
    static const uint8_t nom[18] = {0, 0, 0, 0xfc, 0, 'O', 'p', 'e', 'n', 'M', 'a', 'c', '\n', ' ', ' ', ' ', ' ', ' '};
    memcpy(edid + 72, nom, 18);
    const struct ecran_mode *nat = mode_natif ? &modes[mode_natif] : &petit;
    uint32_t hk = (uint32_t)(nat->clk / (nat->w + nat->hblank) / 1000); /* fréquence ligne (kHz) */
    uint8_t lim[18] = {0, 0, 0, 0xfd, 0, 50, 75, 15, (uint8_t)(hk + 10), (uint8_t)(nat->clk / 10000000 + 2), 0, 0x0a,
                       ' ', ' ', ' ', ' ', ' ', ' '};
    memcpy(edid + 90, lim, 18);
    if (nat != &petit) dtd(edid + 108, nat);
    else edid[108 + 3] = 0x10; /* descripteur vide */
    uint8_t sum = 0;
    for (int k = 0; k < 127; k++) sum += edid[k];
    edid[127] = (uint8_t)(0x100 - sum);
    LOG(1, "écran : %ux%u demandé, %u modes, %ux%u au départ\n", w, h, n_modes, modes[0].w, modes[0].h);
}

static pthread_once_t modes_once = PTHREAD_ONCE_INIT;
const struct ecran_mode *ecran_mode(void)
{
    pthread_once(&modes_once, mode_calculer);
    return &modes[__atomic_load_n(&mode_cour, __ATOMIC_RELAXED)];
}
static const struct ecran_mode *mode_par_id(uint64_t id)
{
    pthread_once(&modes_once, mode_calculer);
    return id >= 1 && id <= n_modes ? &modes[id - 1] : NULL;
}
const uint8_t *ecran_edid(void) { ecran_mode(); return edid; }


/* Balayage vertical simulé (60 Hz) : comme IOFramebuffer à chaque
 * interruption VBL, mise à jour de vblTime / vblDelta / vblCount dans la
 * mémoire du curseur partagé ; WindowServer s'en sert pour cadencer ses
 * images. Base de temps : celle de mach_absolute_time (ns, MONOTONIC_RAW). */
#define VBL_NS 16666667ull
static void *vbl_thread(void *arg)
{
    (void)arg;
    uint64_t count = 0;
    for (;;) {
        struct timespec now, d = {0, (long)VBL_NS};
        clock_gettime(CLOCK_MONOTONIC_RAW, &now);
        uint64_t t = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec, delta = VBL_NS;
        count++;
        if (shmem) {
            memcpy(shmem + SHMEM_VBLTIME_OFF, &t, 8);
            memcpy(shmem + SHMEM_VBLTIME_OFF + 8, &delta, 8);
            memcpy(shmem + SHMEM_VBLTIME_OFF + 16, &count, 8);
        }
        nanosleep(&d, NULL);
    }
    return NULL;
}

static void vbl_start(void)
{
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &at, vbl_thread, NULL);
    pthread_attr_destroy(&at);
}
static size_t vram_size, shmem_size;
static int vram_fd = -1;

static void vram_init(void)
{
    if (vram) return;
    ecran_mode();
    const struct ecran_mode *nat = &modes[mode_natif]; /* la plus grande : tous les modes y tiennent */
    vram_size = ((size_t)nat->w * nat->h * 4 + 0xfff) & ~(size_t)0xfff;
    vram_fd = memfd_create("openmac-framebuffer", MFD_CLOEXEC);
    if (vram_fd < 0 || ftruncate(vram_fd, (off_t)vram_size)) DIE("mémoire d'image impossible\n");
    vram = mmap(NULL, vram_size, PROT_READ | PROT_WRITE, MAP_SHARED, vram_fd, 0);
    if (vram == MAP_FAILED) DIE("projection de la mémoire d'image impossible\n");
    LOG(1, "écran virtuel : %dx%d, mémoire d'image %zu octets (memfd %d)\n", FB_W, FB_H, vram_size, vram_fd);
}

int fb_vram_fd(void) { vram_init(); return vram_fd; }

/* mémoire d'image si elle a été projetée par le programme, sinon NULL */
const uint8_t *fb_vram(int *w, int *h, uint32_t *rowbytes)
{
    *w = FB_W; *h = FB_H; *rowbytes = FB_W * 4;
    return vram;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* IOPixelInformation (172 octets) */
static uint32_t pixel_info(uint8_t *o, const struct ecran_mode *m)
{
    memset(o, 0, 172);
    put32(o + 0, m->w * 4);           /* bytesPerRow */
    put32(o + 4, 0);                  /* bytesPerPlane */
    put32(o + 8, 32);                 /* bitsPerPixel */
    put32(o + 12, 2);                 /* pixelType : kIORGBDirectPixels */
    put32(o + 16, 3);                 /* componentCount */
    put32(o + 20, 8);                 /* bitsPerComponent */
    put32(o + 24, 0x00ff0000);        /* componentMasks : R, G, B */
    put32(o + 28, 0x0000ff00);
    put32(o + 32, 0x000000ff);
    memcpy(o + 88, "--------RRRRRRRRGGGGGGGGBBBBBBBB", 32); /* pixelFormat */
    put32(o + 152, 0);                /* flags */
    put32(o + 156, m->w);             /* activeWidth */
    put32(o + 160, m->h);             /* activeHeight */
    return 172;
}

/* IODisplayModeInformation (36 octets) */
static uint32_t mode_info(uint8_t *o, const struct ecran_mode *m)
{
    memset(o, 0, 36);
    put32(o + 0, m->w);
    put32(o + 4, m->h);
    put32(o + 8, 60u << 16);           /* refreshRate (16.16) */
    put32(o + 12, 0);                  /* maxDepthIndex */
    /* kDisplayModeValidFlag | SafeFlag ; NativeFlag pour le mode 1 ; DefaultFlag pour le
     * mode retenu (WindowServer le choisit au démarrage) */
    put32(o + 16, 0x1 | 0x2 | (m == &modes[mode_natif] ? 0x02000000 : 0) | (m == &modes[0] ? 0x4 : 0));
    uint16_t w = (uint16_t)m->mm_w, h = (uint16_t)m->mm_h; /* taille physique (mm) */
    memcpy(o + 20, &w, 2);
    memcpy(o + 22, &h, 2);
    return 36;
}

int32_t fb_method(uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                  uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout)
{
    uint32_t cap_b = *noutb;
    *noutb = 0;
    *nout = 0;
    switch (sel) {
    case 0: { /* createSharedCursor(version, maxWidth, maxWaitWidth) */
        uint32_t version = (uint32_t)in[0] & 0xff, frames = 4;
        uint64_t mw = in[1], mww = in[2];
        if (version == 3) frames = ((uint32_t)in[0] & 0xff0000) >> 16;
        else if (version != 2) return kIOReturnUnsupported;
        if (!frames) frames = 1;
        size_t img = mw * mw * 4, wimg = mww * mww * 4;
        shmem_size = SHMEM_SIZE + img + (img > wimg ? img : wimg) + (frames - 1) * wimg;
        shmem_size = (shmem_size + 0xfff) & ~(size_t)0xfff;
        shmem = mmap(NULL, shmem_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (shmem == MAP_FAILED) { shmem = NULL; return kIOReturnNoMemory; }
        put32(shmem + SHMEM_VERSION_OFF, version);
        put32(shmem + SHMEM_STRUCTSIZE_OFF, (uint32_t)shmem_size);
        put32(shmem + SHMEM_CURSORSHOW_OFF, 1);
        put32(shmem + SHMEM_HWCURSOR_OFF, 0);
        LOG(1, "écran virtuel : curseur partagé v%u, %u images, %zu octets\n", version, frames, shmem_size);
        int16_t sb[4] = {0, FB_W, 0, FB_H};
        memcpy(shmem + SHMEM_SCREENBOUNDS_OFF, sb, 8);
        static pthread_once_t vbl_once = PTHREAD_ONCE_INIT;
        pthread_once(&vbl_once, vbl_start);
        return kIOReturnSuccess;
    }
    case 1: /* getPixelInformation(mode, profondeur, ouverture) -> IOPixelInformation */
        if (cap_b < 172) return kIOReturnBadArgument;
        if (!mode_par_id(nin ? in[0] : (uint64_t)FB_MODE)) return kIOReturnBadArgument;
        *noutb = pixel_info(outb, mode_par_id(nin ? in[0] : (uint64_t)FB_MODE));
        return kIOReturnSuccess;
    case 2: /* getCurrentDisplayMode -> mode, profondeur */
        out[0] = FB_MODE;
        out[1] = 0;
        *nout = 2;
        return kIOReturnSuccess;
    case 5: /* getInformationForDisplayMode(mode) -> IODisplayModeInformation */
        if (cap_b < 36) return kIOReturnBadArgument;
        const struct ecran_mode *em = mode_par_id(nin ? in[0] : (uint64_t)FB_MODE);
        if (!em) return kIOReturnBadArgument;
        *noutb = mode_info(outb, em);
        if (cap_b >= 36 + 168) { /* + IOTimingInformation : timing détaillé */
            uint8_t *t = outb + 36;
            uint64_t clk = em->clk;
            memset(t, 0, 168);
            put32(t + 4, 0x80000000u);            /* flags : kIODetailedTimingValid */
            /* décalages dans IOTimingInformation (en-tête de 8 octets compris) */
            memcpy(t + 48, &clk, 8);               /* pixelClock, min, max */
            memcpy(t + 56, &clk, 8);
            memcpy(t + 64, &clk, 8);
            put32(t + 72, em->w); put32(t + 76, em->hblank); put32(t + 80, em->hfp); put32(t + 84, em->hsw);
            put32(t + 88, em->h); put32(t + 92, em->vblank); put32(t + 96, em->vfp); put32(t + 100, em->vsw);
            put32(t + 120, 1); put32(t + 128, 1);  /* synchros positives */
            put32(t + 136, 1);                     /* numLinks */
            *noutb = 36 + 168;
        }
        return kIOReturnSuccess;
    case 6: /* getDisplayModeCount */
        ecran_mode();
        out[0] = n_modes;
        *nout = 1;
        return kIOReturnSuccess;
    case 7: { /* getDisplayModes -> IODisplayModeID[] */
        ecran_mode();
        uint32_t n = cap_b / 4 < n_modes ? cap_b / 4 : n_modes;
        if (!n) return kIOReturnBadArgument;
        for (uint32_t k = 0; k < n; k++) put32(outb + 4 * k, k + 1);
        *noutb = 4 * n;
        return kIOReturnSuccess;
    }
    case 8: /* getVRAMMapOffset(ouverture) */
        out[0] = 0;
        *nout = 1;
        return kIOReturnSuccess;
    case 17: /* validateDetailedTiming : accepté tel quel */
        if (ninb > cap_b) ninb = cap_b;
        memcpy(outb, inb, ninb);
        *noutb = ninb;
        return kIOReturnSuccess;
    case 18: /* getAttribute(attribut) -> valeur */
        switch ((uint32_t)in[0]) {
        case 0x77737570: /* 'wsup' : WindowServer prêt */
        case 0x77736368: /* 'wsch' : traiter le changement de connexion */
        case 0x77736564: /* 'wsed' : fin du changement de connexion */
        case 0x77736d63: /* 'wsmc' */
            LOG(1, "écran virtuel : attribut %.4s\n", (const char *)&(uint32_t){__builtin_bswap32((uint32_t)in[0])});
            out[0] = 0;
            *nout = 1;
            return kIOReturnSuccess;
        }
        LOG(1, "écran virtuel : attribut %.4s demandé -> non pris en charge\n", (const char *)&(uint32_t){__builtin_bswap32((uint32_t)in[0])});
        return kIOReturnUnsupported;
    case 21: /* (macOS récents) IOFBRestoreCoreDisplayBlob(?, ?, tampon, taille) : rien à restaurer */
        return kIOReturnSuccess;
    case 4: { /* setDisplayMode(mode, profondeur) */
        const struct ecran_mode *m = mode_par_id(nin ? in[0] : 0);
        if (!m) return kIOReturnBadArgument;
        if (__atomic_exchange_n(&mode_cour, (unsigned)(in[0] - 1), __ATOMIC_RELAXED) != in[0] - 1) {
            FILE *f = getenv("OPENMAC_RESOLUTION_IMPOSEE") ? NULL : fopen(CHOIX, "w"); /* mode fenêtres : rien à retenir */
            if (f) { fprintf(f, "%ux%u\n", m->w, m->h); fclose(f); }
        }
        if (shmem) { int16_t sb[4] = {0, (int16_t)m->w, 0, (int16_t)m->h}; memcpy(shmem + SHMEM_SCREENBOUNDS_OFF, sb, 8); }
        LOG(0, "écran virtuel : mode %llu (%ux%u)\n", (unsigned long long)in[0], m->w, m->h);
        return kIOReturnSuccess;
    }
    case 3: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 19: case 20:
        /* setStartupDisplayMode, setDisplayMode, setBounds, setNewCursor,
         * gamma, curseur visible/position, acquittement, tables de couleurs,
         * setAttribute : acceptés */
        return kIOReturnSuccess;
    default:
        return kIOReturnBadArgument;
    }
}

int fb_map(uint32_t type, uint64_t *addr, uint64_t *len)
{
    if (type == 100) { /* kIOFBCursorMemory */
        if (!shmem) return -1;
        *addr = (uint64_t)shmem;
        *len = shmem_size;
        return 0;
    }
    if (type == 110 || type == 0) { /* kIOFBVRAMMemory, kIOFBSystemAperture */
        vram_init();
        *addr = (uint64_t)vram;
        *len = vram_size;
        ecran_demarrer(); /* WindowServer peut y dessiner directement (sans accélérateur) */
        return 0;
    }
    return -1;
}
