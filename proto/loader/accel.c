/*
 * Accélérateur graphique : méthodes de la famille IOAccelerator d'Apple
 * (IOAcceleratorFamily2, fermée) pour les connexions qu'ouvre Metal
 * (MTLIOAccelDevice) :
 *   type 5 : IOAccelDevice2            type 6 : IOAccelSharedUserClient2
 * Numéros et tailles lus dans les tables du kext (notes/ioaccel-methods.txt) ;
 * le contenu des réponses est reconstitué en observant leurs utilisateurs
 * (IOAccelerator.framework, Metal.framework).
 */
#include "common.h"
#include "accel.h"
#include "fb.h"
#include "iosurface.h"
void iokit_pipe_notify(int32_t result, const uint64_t *args, uint32_t n);
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define kIOReturnUnsupported ((int32_t)0xe00002c7)

static void *shared_zone(size_t len)
{
    void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    return m == MAP_FAILED ? NULL : m;
}

static uint64_t maintenant_ns(void) /* même horloge que mach_absolute_time */
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static const char *device_name(uint32_t sel)
{
    static const char *n[] = {"get_config", "get_name", "get_event_machine", "get_surface_info", "set_stereo",
                              "get_next_global_object_id", "get_current_trace_filter", "get_device_info",
                              "get_next_gid_group", "set_api_property"};
    return sel < 10 ? n[sel] : "?";
}

static const char *shared_name(uint32_t sel)
{
    static const char *n[] = {"new_resource", "delete_resource", "page_off_resource", "finish_object_event",
                              "set_resource_purgeable", "get_surface_info", "get_resource_info", "create_shmem",
                              "destroy_shmem", "get_shared_info", "setup_dirty_ring", "process_dirty_commands",
                              "allocate_fence_memory", "create_mtlevent", "destroy_mtlevent", "get_memory_data",
                              "disconnect_peer", "set_resources_purgeable", "get_resource_offset",
                              "get_allocated_size", "set_resource_owner_identity"};
    return sel < 21 ? n[sel] : "?";
}

static const char *surface_name(uint32_t sel)
{
    /* IOAccelSurfaceConnect.h (IOGraphics) ; même ordre dans IOAccelSurfaceMTL */
    static const char *n[] = {"ReadLockOptions", "ReadUnlockOptions", "GetState", "WriteLockOptions",
                              "WriteUnlockOptions", "Read", "SetShapeBacking", "SetIDMode", "SetScale", "SetShape",
                              "Flush", "QueryLock", "ReadLock", "ReadUnlock", "WriteLock", "WriteUnlock", "Control",
                              "SetShapeBackingAndLength", "SignalSharedEvent"};
    return sel < 19 ? n[sel] : "?";
}

/* Surfaces IOAccelSurface (connexions de type 0) : WindowServer y dessine
 * (rendu logiciel de QuartzCore) après les avoir verrouillées. État par
 * connexion : identifiant et mode (SetIDMode), forme (SetShape : région
 * IOAccelDeviceRegion {u32 nombre, IOAccelBounds limites, rectangles}),
 * mémoire fournie par le client (SetShapeBackingAndLength) ou allouée ici. */
struct surface {
    uint32_t conn, id, mode;
    int32_t x, y, w, h;
    uint64_t backing, rowbytes, length;
    void *mem;
    size_t memlen;
};
static struct surface surfaces[256];
static int n_surfaces;

static struct surface *surface_of(uint32_t conn)
{
    for (int i = 0; i < n_surfaces; i++)
        if (surfaces[i].conn == conn) return &surfaces[i];
    if (n_surfaces >= 256) return NULL;
    struct surface *f = &surfaces[n_surfaces++];
    memset(f, 0, sizeof *f);
    f->conn = conn;
    return f;
}

/* adresse, pas et taille de la mémoire de la surface (allouée si besoin) */
static uint64_t surface_memory(struct surface *f, uint32_t *rowbytes)
{
    if (f->backing) { *rowbytes = (uint32_t)f->rowbytes; return f->backing; }
    uint32_t rb = (uint32_t)((f->w > 0 ? f->w : 1) * 4 + 63) & ~63u;
    size_t len = (size_t)rb * (size_t)(f->h > 0 ? f->h : 1);
    if (!f->mem || f->memlen < len) {
        if (f->mem) munmap(f->mem, f->memlen);
        f->mem = shared_zone(len);
        f->memlen = f->mem ? len : 0;
    }
    *rowbytes = rb;
    return (uint64_t)f->mem;
}

/* surface d'identifiant donné (affichage futur dans une fenêtre Wayland) */
const void *accel_surface_pixels(uint32_t id, int *w, int *h, uint32_t *rowbytes)
{
    for (int i = 0; i < n_surfaces; i++) {
        struct surface *f = &surfaces[i];
        if (f->id != id || !(f->mem || f->backing)) continue;
        *w = f->w; *h = f->h;
        return (const void *)surface_memory(f, rowbytes);
    }
    return NULL;
}

/* Écran partagé : fichier de l'hôte projeté en mémoire avant le chroot (le
 * descripteur est refermé : les numéros de fichier appartiennent au programme
 * macOS). En-tête de 64 octets {u32 'OMSC', u32 version 1, u32 largeur,
 * u32 hauteur, u32 pas, u32 position de l'image courante, u64 compteur
 * d'images}, puis les pixels BGRA : trois tampons employés à tour de rôle,
 * pour que le lecteur ne voie jamais une image en cours de copie. */
/* trois images d'avance jusqu'en 2560x1440, une seule en 4K */
static size_t ecran_taille = 64ull + 3ull * 2560u * 1440u * 4u;
static uint8_t *ecran;

void ecran_init(const char *path)
{
    if (!path || !*path) return;
    unsigned l, h_; /* Retina : plus grand que la 4K */
    const char *res = getenv("OPENMAC_RESOLUTION");
    if (res && sscanf(res, "%ux%u", &l, &h_) == 2 && l <= 6144 && h_ <= 3456 && 64 + (size_t)l * h_ * 4 > ecran_taille) ecran_taille = 64 + (size_t)l * h_ * 4;
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, ecran_taille)) { LOG(0, "écran : %s inutilisable\n", path); if (fd >= 0) close(fd); return; }
    void *m = mmap(NULL, ecran_taille, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return;
    ecran = m;
    memset(ecran, 0, 64);
    uint32_t h[2] = {0x43534d4f, 1};
    memcpy(ecran, h, 8);
    LOG(1, "écran : partagé dans %s\n", path);
}

/* Voie accélérée : WindowServer règle la forme de la surface d'écran sur la
 * zone modifiée (position et taille à l'écran), la verrouille, la dessine et la
 * libère. On recolle ce rectangle dans une image complète, puis on la publie. */
static uint8_t *toile;
static bool pipe_actif; /* IOPresentment affiche par le display pipe */
static int toile_w, toile_h;
static void ecran_publier(struct surface *f)
{
    if (!ecran || f->w <= 1 || f->h <= 1) return;
    int w, h;
    uint32_t vrb, rb = 0;
    if (!fb_vram(&w, &h, &vrb)) return;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    size_t orb = (size_t)w * 4, n = orb * (size_t)h;
    if (!toile || toile_w != w || toile_h != h) {
        if (toile) munmap(toile, (size_t)toile_w * 4 * (size_t)toile_h);
        toile = shared_zone(n);
        toile_w = w; toile_h = h;
    }
    const uint8_t *px = (const uint8_t *)surface_memory(f, &rb);
    if (toile && px && 64 + n <= ecran_taille) {
        int x0 = f->x < 0 ? 0 : f->x, x1 = f->x + f->w > w ? w : f->x + f->w;
        for (int y = 0; y < f->h; y++)
            if (f->y + y >= 0 && f->y + y < h && x1 > x0)
                memcpy(toile + (size_t)(f->y + y) * orb + (size_t)x0 * 4, px + (size_t)y * rb + (size_t)(x0 - f->x) * 4,
                       (size_t)(x1 - x0) * 4);
        static uint32_t tampon;
        uint32_t nt = 64 + 3 * n <= ecran_taille ? 3 : 1;
        tampon = (tampon + 1) % nt;
        memcpy(ecran + 64 + tampon * n, toile, n);
        uint32_t d[4] = {(uint32_t)w, (uint32_t)h, (uint32_t)orb, (uint32_t)(64 + tampon * n)};
        memcpy(ecran + 8, d, 16);
        __atomic_add_fetch((uint64_t *)(ecran + 24), 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&m);
}

/* Copie de la mémoire d'image de l'IOFramebuffer (dessin sans accélérateur).
 * WindowServer y dessine à tout moment : l'image n'est publiée que si elle
 * n'a pas changé pendant une milliseconde (sinon on verrait des images
 * déchirées) ; au bout de quelques essais, on la publie quand même. */
static void ecran_publier_vram(void)
{
    int w, h;
    uint32_t rb;
    const uint8_t *px = fb_vram(&w, &h, &rb);
    size_t n = px ? (size_t)rb * (size_t)h : 0;
    if (!ecran || !px || 64 + n > ecran_taille) return;
    static uint32_t tampon;
    static size_t vu;
    uint32_t nt = 64 + 3 * n <= ecran_taille ? 3 : 1;
    if (vu == n && !memcmp(ecran + 64 + tampon * n, px, n)) return; /* rien de neuf */
    uint32_t t = vu == n ? (tampon + 1) % nt : 0;
    uint8_t *dst = ecran + 64 + t * n;
    for (int essai = 0; essai < 12; essai++) {
        memcpy(dst, px, n);
        struct timespec d = {0, 1000000};
        nanosleep(&d, NULL);
        if (!memcmp(dst, px, n)) break;
    }
    tampon = t;
    vu = n;
    uint32_t e[4] = {(uint32_t)w, (uint32_t)h, rb, (uint32_t)(64 + t * n)};
    memcpy(ecran + 8, e, 16);
    __atomic_add_fetch((uint64_t *)(ecran + 24), 1, __ATOMIC_RELEASE);
}

/* Publication périodique (environ 100 Hz, si l'image a changé) : WindowServer garde la surface d'écran
 * verrouillée et y dessine directement ; on recopie donc la surface
 * d'identifiant 1 à intervalles réguliers, ou à défaut la mémoire d'image. */
static void *ecran_thread(void *arg)
{
    (void)arg;
    LOG(1, "écran : publication périodique démarrée\n");
    for (;;) {
        struct timespec d = {0, 8000000};
        nanosleep(&d, NULL);
        static int tour;
        if (++tour % 600 == 1)
            for (int i = 0; i < n_surfaces; i++)
                LOG(2, "écran : tour %d, surface[%d] conn %#x id %u %dx%d mem %p backing %#lx\n", tour, i,
                    surfaces[i].conn, surfaces[i].id, surfaces[i].w, surfaces[i].h, surfaces[i].mem, surfaces[i].backing);
        if (!toile && !pipe_actif) ecran_publier_vram(); /* voie accélérée : publication à chaque déverrouillage */
    }
    return NULL;
}

/* Display pipe : chaque transaction désigne une IOSurface à montrer. Un thread
 * joue l'écran à 60 Hz : il attend que le pilote ait recopié l'image en
 * mémoire (la graine change), la publie, puis annonce « affichée ». La réponse
 * doit venir après le retour de transaction_end : CoreDisplay n'a enregistré
 * la transaction qu'à ce moment-là. */
static struct flip { uint32_t surf; uint64_t ctx, tx; } flips[64];
static unsigned flips_e, flips_l;
static pthread_mutex_t flips_m = PTHREAD_MUTEX_INITIALIZER;

static void montre_surface(uint32_t id)
{
    static struct { uint32_t id, graine; } vues[16];
    uint32_t w, h, bpr, g;
    const uint8_t *px = iosurface_pixels(id, &w, &h, &bpr, &g);
    if (!px || !ecran) return;
    int k = -1;
    for (int i = 0; i < 16 && k < 0; i++) if (vues[i].id == id) k = i;
    if (k >= 0)
        for (int i = 0; i < 40 && px && g == vues[k].graine; i++) {
            struct timespec d = {0, 500000};
            nanosleep(&d, NULL);
            px = iosurface_pixels(id, &w, &h, &bpr, &g);
        }
    else { static int n; k = n++ % 16; vues[k].id = id; }
    vues[k].graine = g;
    size_t orb = (size_t)w * 4, n = orb * h;
    if (!px || 64 + n > ecran_taille) return;
    static uint32_t tampon;
    tampon = (tampon + 1) % (64 + 3 * n <= ecran_taille ? 3 : 1);
    uint8_t *dst = ecran + 64 + tampon * n;
    for (uint32_t y = 0; y < h; y++) memcpy(dst + y * orb, px + (size_t)y * bpr, orb);
    uint32_t e[4] = {w, h, (uint32_t)orb, (uint32_t)(64 + tampon * n)};
    memcpy(ecran + 8, e, 16);
    __atomic_add_fetch((uint64_t *)(ecran + 24), 1, __ATOMIC_RELEASE);
}

static void *pipe_thread(void *arg)
{
    (void)arg;
    const uint64_t periode = 16666667;
    uint64_t t = maintenant_ns();
    for (;;) {
        uint64_t n = maintenant_ns();
        t += periode;
        if (t <= n) t = n + periode;
        struct timespec d = {0, (long)(t - n)};
        nanosleep(&d, NULL);
        pthread_mutex_lock(&flips_m);
        bool y = flips_l != flips_e;
        struct flip f = flips[flips_l % 64];
        if (y) flips_l++;
        pthread_mutex_unlock(&flips_m);
        if (!y) continue;
        if (f.surf) { montre_surface(f.surf); iosurface_rend(f.surf); }
        if (!f.ctx) continue;
        /* sIOAccelDisplayPipeTransactionNotifyArgs (11 mots) : contexte, identifiant,
         * ?, date d'affichage, quatre autres identifiants, événement (1 : effectuée) */
        uint64_t a[16] = {f.ctx, f.tx, 0, t, 0, 0, 0, 0, 1};
        const char *e = getenv("OPENMAC_PIPE_ARGS"); /* observation */
        if (e) {
            int na = 0;
            for (const char *p = e; *p && na < 11;) {
                a[na++] = *p == 't' ? f.tx : *p == 'p' ? f.tx - 1 : *p == 'm' ? t : *p == 'b' ? f.ctx : strtoull(p, NULL, 0);
                p += strcspn(p, ",");
                if (*p == ',') p++;
            }
        }
        iokit_pipe_notify(0, a, 11);
    }
    return NULL;
}

static void pipe_ajoute(uint32_t surf, uint64_t ctx, uint64_t tx)
{
    if (surf) iosurface_garde(surf);
    pthread_mutex_lock(&flips_m);
    flips[flips_e++ % 64] = (struct flip){surf, ctx, tx};
    bool d = !pipe_actif;
    pipe_actif = true;
    pthread_mutex_unlock(&flips_m);
    pthread_t th;
    if (d && !pthread_create(&th, NULL, pipe_thread, NULL)) pthread_detach(th);
}

/* démarre la publication (une fois ; après la sandbox : pas de thread avant unshare) */
void ecran_demarrer(void)
{
    static bool publie;
    if (!ecran || __atomic_exchange_n(&publie, true, __ATOMIC_ACQ_REL)) return;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int e = pthread_create(&th, &at, ecran_thread, NULL);
    pthread_attr_destroy(&at);
    if (e) LOG(0, "écran : thread de publication impossible (%d)\n", e);
}

static int32_t surface_method(uint32_t conn, uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb,
                              uint32_t ninb, uint8_t *outb, uint32_t *noutb)
{
    struct surface *f = surface_of(conn);
    if (!f) return (int32_t)0xe00002bd;
    switch (sel) {
    case 7: /* SetIDMode(id, mode) */
        if (nin >= 2) { f->id = (uint32_t)in[0]; f->mode = (uint32_t)in[1]; }
        break;
    case 9: /* SetShape(options, ?) + région */
        if (ninb >= 12) {
            int16_t b[4];
            memcpy(b, inb + 4, 8);
            f->x = b[0]; f->y = b[1]; f->w = b[2]; f->h = b[3];
            char r[200] = "";
            for (uint32_t i = 4; i + 8 <= ninb && i < 60; i += 8) {
                memcpy(b, inb + i, 8);
                snprintf(r + strlen(r), sizeof r - strlen(r), " [%d,%d %dx%d]", b[0], b[1], b[2], b[3]);
            }
            LOG(1, "accélérateur :   forme, options %#lx, %u rectangle(s) :%s\n", in[0], *(const uint32_t *)inb, r);
        }
        break;
    case 6:  /* SetShapeBacking(options, ?, adresse, pas) + région */
    case 17: /* SetShapeBackingAndLength(options, ?, adresse, pas, taille) + région */
        if (ninb >= 12) {
            int16_t b[4];
            memcpy(b, inb + 4, 8);
            f->x = b[0]; f->y = b[1]; f->w = b[2]; f->h = b[3];
        }
        if (nin >= 4) { f->backing = in[2]; f->rowbytes = in[3]; }
        f->length = nin >= 5 ? in[4] : f->rowbytes * (uint64_t)(f->h > 0 ? f->h : 0);
        break;
    case 0: case 3: case 12: case 14: { /* verrous : IOAccelSurfaceInformation (88 octets) */
        if (*noutb < 84) break;
        uint32_t rb = 0;
        uint64_t a = surface_memory(f, &rb);
        if (!a) return (int32_t)0xe00002bd;
        memset(outb, 0, *noutb);
        memcpy(outb, &a, 8);                     /* address[0] */
        uint32_t v[5] = {rb, (uint32_t)f->w, (uint32_t)f->h,
                         (f->mode & 0xf) == 3 ? 0x10u : 0x20u, /* k16BE555 / k32ARGB */
                         0};
        memcpy(outb + 32, v, sizeof v);
        LOG(1, "accélérateur : surface %u (%dx%d en %d,%d) verrouillée -> %#lx, pas %u\n", f->id, f->w, f->h, f->x, f->y, a, rb);
        if (getenv("OPENMAC_PILE_SURF")) log_apple_backtrace("verrou");
        if (f->id == 1) ecran_demarrer();
        *noutb = 88 <= *noutb ? 88 : *noutb;
        return 0;
    }
    }
    if ((sel == 4 || sel == 15) && f->id == 1) ecran_publier(f);
    if ((sel == 4 || sel == 15) && getenv("OPENMAC_SURFACE_PPM") && f->w > 0 && f->h > 0) {
        /* diagnostic : image de la surface après écriture (PPM) */
        uint32_t rb = 0;
        const uint8_t *px = (const uint8_t *)surface_memory(f, &rb);
        char path[512];
        snprintf(path, sizeof path, "%s-%u.ppm", getenv("OPENMAC_SURFACE_PPM"), f->id);
        FILE *o = fopen(path, "wb");
        if (o && px) {
            fprintf(o, "P6 %d %d 255\n", f->w, f->h);
            for (int y = 0; y < f->h; y++)
                for (int x = 0; x < f->w; x++) {
                    const uint8_t *q = px + (size_t)y * rb + (size_t)x * 4; /* octets B G R A */
                    fputc(q[2], o); fputc(q[1], o); fputc(q[0], o);
                }
            LOG(1, "accélérateur : surface %u enregistrée dans %s\n", f->id, path);
        }
        if (o) fclose(o);
    }
    *noutb = 0;
    return 0;
}

int32_t accel_method(uint32_t conn, uint32_t type, uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb,
                     uint32_t ninb, uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout)
{
    uint32_t cap_b = *noutb;
    memset(outb, 0, cap_b);
    memset(out, 0, 8 * *nout);
    if (type == 0) {
        char args[160] = "";
        for (uint32_t i = 0; i < nin && i < 8; i++)
            snprintf(args + strlen(args), sizeof args - strlen(args), "%s%#lx", i ? ", " : "", in[i]);
        LOG(1, "accélérateur : IOAccelSurface::%s [%s] entrée %u octets, sortie %u+%u\n", surface_name(sel), args, ninb,
            cap_b, *nout);
        return surface_method(conn, sel, in, nin, inb, ninb, outb, noutb);
    }
    if (type == 4) { /* IOAccelDisplayPipeUserClient (table dans notes/ioaccel-methods.txt) */
        static const char *n[] = {"set_pipe_index", "get_display_mode_scaler", "get_capabilities_data",
                                  "request_notify", "transaction_begin", "set_plane_gamma_table",
                                  "set_pipe_pregamma_table", "set_pipe_postgamma_table", "transaction_end",
                                  "transaction_wait", "set_pipe_precsclinearization_vid",
                                  "set_pipe_postcscgamma_vid", "copy_surface", "triage"};
        static uint64_t next_tx = 1;
        char args[160] = "";
        for (uint32_t i = 0; i < nin && i < 8; i++)
            snprintf(args + strlen(args), sizeof args - strlen(args), "%s%#lx", i ? ", " : "", in[i]);
        LOG(1, "accélérateur : DisplayPipe::%s [%s] entrée %u octets, sortie %u+%u\n", sel < 14 ? n[sel] : "?", args,
            ninb, cap_b, *nout);
        switch (sel) {
        case 0: /* set_pipe_index(index) -> 1 scalaire */
            if (*nout) out[0] = 0;
            *noutb = 0;
            return 0;
        case 1: /* get_display_mode_scaler -> 24 octets */
            *noutb = cap_b < 24 ? cap_b : 24;
            *nout = 0;
            return 0;
        case 2: /* get_capabilities_data -> rien de particulier */
            *noutb = 0;
            *nout = 0;
            return 0;
        case 3: /* request_notify({u64 contexte, u32 1, u32 1, u32 1, u32 0x7fff}) (asynchrone) */
            *noutb = 0;
            *nout = 0;
            return 0;
        case 4: /* transaction_begin -> identifiant */
            if (*nout) out[0] = next_tx++;
            *noutb = 0;
            return 0;
        case 8: /* transaction_end(280 octets) : description de l'image à afficher */
            /* +0 options, +8 date, +16 identifiant, +24 nombre de plans, +32 IOSurface,
             * +48 rectangles source et destination (float), +256 contexte du rappel */
            if (ninb >= 264) {
                uint32_t plans, surf;
                uint64_t ctx;
                memcpy(&plans, inb + 24, 4);
                memcpy(&surf, inb + 32, 4);
                memcpy(&ctx, inb + 256, 8);
                pipe_ajoute(plans ? surf : 0, ctx, *(const uint32_t *)(inb + 16));
            }
            static int vus;
            if (g_verbose >= 2 || vus++ < 6)
                for (uint32_t i = 0; i < ninb; i += 32) {
                    char hx[100] = "";
                    for (uint32_t j = i; j < i + 32 && j < ninb; j += 4)
                        snprintf(hx + strlen(hx), sizeof hx - strlen(hx), " %08x", *(const uint32_t *)(inb + j));
                    LOG(1, "  +%3u :%s\n", i, hx);
                }
            /* fall through */
        default: /* transactions, gamma, notifications, triage : acceptés */
            *noutb = 0;
            *nout = 0;
            return 0;
        }
    }
    if (type == 5) {
        LOG(1, "accélérateur : IOAccelDevice2::%s (sortie %u octets)\n", device_name(sel), cap_b);
        switch (sel) {
        case 0: case 2: case 7: case 1: case 3: case 5: case 6: case 8:
            return 0; /* réponses à zéro pour l'instant (sortie de la taille demandée) */
        case 4: case 9:
            *noutb = 0;
            return 0;
        }
    } else if (type == 6) {
        LOG(1, "accélérateur : IOAccelSharedUserClient2::%s (sortie %u octets)\n", shared_name(sel), cap_b);
        switch (sel) {
        case 10: { /* setup_dirty_ring -> {adresse, taille...} d'une zone partagée */
            size_t len = 64 * 1024;
            void *ring = shared_zone(len);
            if (!ring) return (int32_t)0xe00002bd;
            uint64_t a = (uint64_t)ring;
            uint32_t l = (uint32_t)len;
            memcpy(outb, &a, 8);
            memcpy(outb + 8, &l, 4);
            LOG(1, "accélérateur :   anneau %p (%zu octets)\n", ring, len);
            return 0;
        }
        case 9:
            return 0;
        }
    }
    LOG(1, "accélérateur : type %u méthode %u non gérée\n", type, sel);
    return kIOReturnUnsupported;
}
