/*
 * Mode fenêtres : montre chaque fenêtre d'application macOS comme une fenêtre Wayland ordinaire.
 *
 * Les applications (module.c) décrivent et capturent leurs fenêtres dans un dossier partagé ; ici, chacune devient
 * un xdg_toplevel (ou un xdg_popup : menus, bulles, feuilles). La barre des menus de l'application, découpée dans
 * l'écran de WindowServer, est posée en haut de la fenêtre. Souris et clavier repartent vers macOS par le tube de
 * loader/hid.c, en coordonnées de l'écran macOS (invisible).
 *
 * Usage : fenetres dossier_partagé fichier_écran [secondes sans application avant de finir]
 * GARDER=1 : ne pas quitter une application dont la dernière fenêtre est fermée. CTRL=control : Ctrl reste Contrôle
 * (par défaut Ctrl gauche fait Commande, sauf dans Terminal ; Ctrl droit fait toujours Contrôle).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include "xdg-shell.h"
#include "cursor-shape-v1.h"
#include "xdg-activation-v1.h"
#include "xdg-decoration-unstable-v1.h"
#include "xdg-output-unstable-v1.h"
#include "partage.h"

#define TUBE "/tmp/openmac-entrees"
#define BARRE 30          /* hauteur de la barre des menus */
#define LARGEUR_MAX 6144  /* pixels de l'écran macOS */
#define MAX_APP 32
#define MAX_VUE 128

struct app {
    uint32_t pid;
    struct partage *p;
    struct fen f[MAX_FEN];
    uint32_t n, actif, curseur, tire;
    uint64_t tour;
    bool aux;                        /* programme des panneaux Ouvrir et Enregistrer : seulement des menus */
    bool eu_fenetre, mode_barre, a_barre; /* mode_barre : les menus ouverts viennent de la barre */
    double barre_jusqua;
    double vide_depuis;
    uint32_t barre[LARGEUR_MAX * BARRE * 2];     /* en pixels de l'écran macOS (ech_ecran par point) */
    uint32_t barre_l;
    uint64_t barre_seq;
};

struct tampon { struct wl_buffer *b; uint32_t *px; bool pris; };
struct vue {
    struct app *a;
    uint32_t id, genre;
    struct fen f;
    struct vue *parent;
    struct wl_subsurface *sub;       /* feuille : partie de la fenêtre parente, au lieu d'un popup */
    struct wl_surface *s;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    struct xdg_popup *pop;
    struct zxdg_toplevel_decoration_v1 *deco;
    struct wl_callback *rappel;
    bool configuree, vivante, a_dessiner, plein, reduite;
    int l, h;                        /* taille des tampons */
    struct tampon t[3];
    void *zone; size_t zone_t;
    uint8_t *px; uint32_t px_gen; size_t px_t; /* images du module */
    uint64_t seq; uint64_t barre_seq;
    int px_x, px_y;                  /* popup : décalage demandé */
    int cfg_l, cfg_h;                /* dernière taille imposée par Wayland */
    int env_l, env_h;                /* dernière taille demandée à macOS, qui met parfois plus d'une seconde à obéir */
    bool cfg_a_envoyer; double cfg_date;
    int defil;                       /* défilement de la barre des menus */
    int minl, minh, maxl, maxh;
    char titre[160];
};

/* Retina (OPENMAC_ECHELLE=2, écran Linux agrandi) : l'écran et les images de macOS ont 2 pixels par point. Positions et
 * tailles restent en points, qui sont les pixels logiques de Wayland. */
static int ech_ecran = 1;
static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_subcompositor *souscomp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_pointer *ptr;
static struct wl_keyboard *clv;
static struct wp_cursor_shape_manager_v1 *csm;
static struct wp_cursor_shape_device_v1 *csd;
static struct zxdg_decoration_manager_v1 *decos;
static struct wl_data_device_manager *ddm;
static struct wl_data_device *dd;
static struct app *apps[MAX_APP];
static struct vue *vues[MAX_VUE];
static const char *dossier;
static const uint8_t *ecran;
static size_t ecran_t;
static uint64_t ecran_vu;
static int tube = -1;
static volatile sig_atomic_t finir;

/* pointeur et clavier */
static struct vue *sous, *focus;
static double mx, my;
static uint32_t serie_entree, serie_appui, serie_clavier;
static int boutons;
static double agite, agite_barre;    /* derniers changements : application de devant, barre des menus */
static double sorti = 1; /* le pointeur a quitté nos fenêtres à cet instant (0 : déjà rangé) */
static struct { struct vue *v; int x, y, w, h; bool actif; } tirage;
static uint32_t curseur_mis = 999;
static double acc_x, acc_y, acc_barre;
static bool appuyee[256];
static int rep_debit = 25, rep_delai = 600;
static uint32_t rep_touche; static double rep_prochaine;
static bool ctrl_cmd = true;

static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static bool bavard;
#define DIRE(...) do { if (bavard) { fprintf(stderr, "%.0f ", ms()); fprintf(stderr, __VA_ARGS__); } } while (0)

/* ---------------- entrées vers macOS ---------------- */

struct rec { uint32_t type; int32_t x, y; uint32_t code; };
static struct rec attente[256];
static int n_attente;
static double attente_fin, attente_min;
static struct app *attente_app;

static void tuyau(struct rec r) { if (tube >= 0 && write(tube, &r, sizeof r) < 0) { } }

/* Un clic n'est transmis que quand l'application est devant : sinon il irait à une autre fenêtre macOS,
 * ou au menu d'une autre application. */
static void vider_attente(bool force)
{
    if (!n_attente) return;
    double t = ms();
    bool prete = attente_app && attente_app->actif && t > attente_min;
    if (prete) {
        prete = false;
        for (uint32_t i = 0; i < attente_app->n; i++) if (attente_app->f[i].etat & F_CLE) prete = true;
    }
    if (!force && !prete && t < attente_fin) return;
    for (int i = 0; i < n_attente; i++) tuyau(attente[i]);
    n_attente = 0;
}
static void envoyer(uint32_t type, int x, int y, uint32_t code)
{
    struct rec r = {type, x, y, code};
    if (n_attente && n_attente < 256) { attente[n_attente++] = r; return; }
    tuyau(r);
}
static void ordre(struct app *a, uint32_t op, uint32_t id, int x, int y)
{
    uint32_t e = a->p->cmd_ecrit;
    if (op == C_ACTIVER && !a->actif) agite = ms();
    if (e - __atomic_load_n(&a->p->cmd_lu, __ATOMIC_ACQUIRE) >= MAX_CMD) return;
    a->p->cmds[e % MAX_CMD] = (struct cmd){op, id, x, y};
    __atomic_store_n(&a->p->cmd_ecrit, e + 1, __ATOMIC_RELEASE);
    DIRE("ordre %u fenêtre %u (%d, %d)\n", op, id, x, y);
}

static int hb(const struct vue *v) { return v->genre == G_FENETRE && !(v->f.etat & F_PLEIN) ? BARRE : 0; }
static struct vue *racine(struct vue *v) { while (v && v->parent) v = v->parent; return v; }
static struct vue *vue_de(struct wl_surface *s) { return s ? wl_surface_get_user_data(s) : NULL; }

/* glisser-déposer de Linux vers macOS (voir glisse_avancer) */
enum { G_RIEN, G_LECTURE, G_CHEMINS, G_SOURCE, G_POSEE, G_APPUI, G_COURS, G_ANNULE, G_LACHE, G_REFUS };
static struct {
    int etat;
    double limite, date;
    struct wl_data_offer *o;         /* offre en cours de survol ou de dépôt */
    struct vue *v;                   /* surface survolée */
    struct app *a; uint32_t num;
    double x, y; int X, Y;
    bool pose, perdue;               /* lâché par l'utilisateur ; sorti de la fenêtre, ou la fenêtre a disparu */
    double quitte;                   /* depuis cet instant */
    int aide, tube;                  /* tools/fichiers.py */
    char *d; size_t n, cap;          /* sa réponse */
} G;
#define G_TIENT (G.etat >= G_APPUI && G.etat <= G_ANNULE) /* la souris de macOS est prise */

/* glisser-déposer de macOS vers Linux (voir tire_avancer) */
enum { T_RIEN, T_DEMANDE, T_COURS, T_LACHE };
static struct {
    int etat;                        /* T_DEMANDE : le compositeur n'a pas encore pris la souris */
    struct app *a; uint32_t num;
    struct wl_data_source *src;
    struct wl_surface *icone; struct wl_buffer *image;
    struct wl_data_offer *o;         /* notre propre glissement, revenu sur une fenêtre macOS */
    struct vue *v;
    double x, y, date, fin, dehors;  /* dehors : hors de nos fenêtres depuis cet instant */
    int X, Y;
    bool pose, promesses;
    bool recu;                       /* lâché sur une fenêtre de Linux, qui l'a pris */
    int accueil; double accueil_t;   /* dépôt accepté côté macOS : demandé, souris dessus, lâché */
    bool detache;                    /* macOS a fini son glissement ; reste celui de Linux */
    char *l; size_t n;               /* liste des fichiers */
    struct { char *d; size_t n; } copie[4];
    int fds[8], n_fds;               /* lecteurs qui attendent les fichiers promis */
} T;
#define T_INTERNE (T.src && !T.detache && !T.accueil && !G.o) /* revenu sur une fenêtre macOS, il y continue */
static double barre_figee, bulle_fermee;

/* point de la surface -> écran macOS */
static void vers_mac(const struct vue *v, double x, double y, int *X, int *Y)
{
    int b = hb(v);
    if (b && y < b && !(boutons && tirage.v == v)) { *X = (int)x + v->defil; *Y = (int)(y < 0 ? 0 : y); }
    else { *X = v->f.x + (int)x; *Y = v->f.y + (int)y - b; }
}
static bool sur_barre(const struct vue *v, double y) { return hb(v) && y >= 0 && y < BARRE; }

/* ---------------- images ---------------- */

static void tampon_rendu(void *d, struct wl_buffer *b) { ((struct tampon *)d)->pris = false; }
static const struct wl_buffer_listener ecoute_tampon = {tampon_rendu};

static void jeter_tampons(struct vue *v)
{
    for (int i = 0; i < 3; i++) if (v->t[i].b) { wl_buffer_destroy(v->t[i].b); v->t[i].b = NULL; }
    if (v->zone) munmap(v->zone, v->zone_t);
    v->zone = NULL;
}
static bool tampons(struct vue *v, int l, int h)
{
    if (v->zone && v->l == l && v->h == h) return true;
    jeter_tampons(v);
    size_t n = (size_t)l * 4 * (size_t)h;
    int fd = memfd_create("openmac-fenetre", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)(3 * n))) { if (fd >= 0) close(fd); return false; }
    v->zone_t = 3 * n;
    v->zone = mmap(NULL, v->zone_t, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (v->zone == MAP_FAILED) { v->zone = NULL; close(fd); return false; }
    struct wl_shm_pool *p = wl_shm_create_pool(shm, fd, (int32_t)(3 * n));
    for (int i = 0; i < 3; i++) {
        v->t[i].px = (uint32_t *)((uint8_t *)v->zone + (size_t)i * n);
        v->t[i].b = wl_shm_pool_create_buffer(p, (int32_t)((size_t)i * n), l, h, l * 4, WL_SHM_FORMAT_ARGB8888);
        v->t[i].pris = false;
        wl_buffer_add_listener(v->t[i].b, &ecoute_tampon, &v->t[i]);
    }
    wl_shm_pool_destroy(p);
    close(fd);
    v->l = l; v->h = h;
    return true;
}

static bool ouvrir_px(struct vue *v)
{
    if (v->px && v->px_gen == v->f.gen) return true;
    char c[400];
    snprintf(c, sizeof c, "%s/%u-%u-%u.px", dossier, v->a->pid, v->id, v->f.gen);
    int fd = open(c, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t n = (size_t)v->f.pas * v->f.ph * 3;
    struct stat st;
    void *m = fstat(fd, &st) == 0 && (size_t)st.st_size >= n ? mmap(NULL, n, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    if (m == MAP_FAILED) return false;
    if (v->px) munmap(v->px, v->px_t);
    v->px = m; v->px_t = n; v->px_gen = v->f.gen;
    return true;
}

static void image_passee(void *d, struct wl_callback *c, uint32_t t)
{
    struct vue *v = d;
    wl_callback_destroy(c);
    v->rappel = NULL;
}
static const struct wl_callback_listener ecoute_image = {image_passee};

static void dessiner(struct vue *v)
{
    if (!v->configuree || v->rappel || !v->f.seq) return;
    const int k = v->f.ech == 2 ? 2 : 1, b = hb(v) * k;
    if (v->seq == v->f.seq && (!b || v->barre_seq == v->a->barre_seq) && !v->a_dessiner) return;
    if (!ouvrir_px(v) || !tampons(v, (int)v->f.pw & -k, ((int)v->f.ph & -k) + b)) return;
    struct tampon *t = NULL;
    for (int i = 0; i < 3 && !t; i++) if (!v->t[i].pris) t = &v->t[i];
    if (!t) return;
    const uint8_t *src = v->px + (size_t)v->f.pas * v->f.ph * v->f.tampon;
    if (b) {
        struct app *a = v->a;
        for (int y = 0; y < b; y++) {
            uint32_t *o = t->px + y * v->l, yb = (uint32_t)(y * ech_ecran / k);
            for (int x = 0; x < v->l; x++) {
                uint32_t sx = (uint32_t)((x + v->defil * k) * ech_ecran / k);
                o[x] = 0xff000000u | (a->a_barre && sx < a->barre_l ? a->barre[yb * LARGEUR_MAX + sx] : 0x00303438u);
            }
        }
        /* coins arrondis du haut : sous la barre, on prolonge sa couleur */
        const size_t ligne = (size_t)v->l * 4;
        for (uint32_t y = 0; (int)y + b < v->h; y++) {
            uint32_t *o = t->px + ((int)y + b) * v->l;
            memcpy(o, src + (size_t)y * v->f.pas, ligne);
            if (y < 30u * (uint32_t)k) {
                const uint32_t *fond = t->px + (b - 1) * v->l;
                for (int cote = 0; cote < 2; cote++)
                    for (int i = 0; i < 30 * k && i < v->l; i++) {
                        int x = cote ? v->l - 1 - i : i;
                        uint32_t p = o[x], al = p >> 24;
                        if (al == 255) break;
                        uint32_t q = fond[x], r = 0xff000000u;
                        for (int s = 0; s < 24; s += 8) {
                            uint32_t c = ((p >> s) & 255) + ((q >> s) & 255) * (255 - al) / 255;
                            r |= (c > 255 ? 255 : c) << s;
                        }
                        o[x] = r;
                    }
            }
        }
    } else
        for (int y = 0; y < v->h; y++) memcpy(t->px + y * v->l, src + (size_t)y * v->f.pas, (size_t)v->l * 4);
    if (bavard) { static double d0; static int n; n++; double q = ms(); if (q - d0 > 1000) { if (n > 5) DIRE("%d images/s\n", n); n = 0; d0 = q; } }
    v->seq = v->f.seq; v->barre_seq = v->a->barre_seq; v->a_dessiner = false;
    v->rappel = wl_surface_frame(v->s);
    wl_callback_add_listener(v->rappel, &ecoute_image, v);
    if (v->xs) xdg_surface_set_window_geometry(v->xs, 0, 0, v->l / k, v->h / k);
    wl_surface_set_buffer_scale(v->s, k);
    wl_surface_attach(v->s, t->b, 0, 0);
    wl_surface_damage_buffer(v->s, 0, 0, v->l, v->h);
    wl_surface_commit(v->s);
    t->pris = true;
}

/* ---------------- fenêtres Wayland ---------------- */

static void surface_configure(void *d, struct xdg_surface *xs, uint32_t serie)
{
    struct vue *v = d;
    xdg_surface_ack_configure(xs, serie);
    v->configuree = true;
    v->a_dessiner = true;
}
static const struct xdg_surface_listener ecoute_surface = {surface_configure};

static void tl_configure(void *d, struct xdg_toplevel *tl, int32_t l, int32_t h, struct wl_array *etats)
{
    struct vue *v = d;
    if (l <= 0 || h <= BARRE || (l == v->cfg_l && h == v->cfg_h)) return;
    v->cfg_l = l; v->cfg_h = h;
    v->cfg_a_envoyer = l != v->f.w || h != v->f.h + hb(v) || (v->env_l && (l != v->env_l || h != v->env_h));
    DIRE("configure fenêtre %u : %dx%d\n", v->id, l, h);
}
static void tl_close(void *d, struct xdg_toplevel *tl) { struct vue *v = d; ordre(v->a, C_FERMER, v->id, 0, 0); }
static void tl_bornes(void *d, struct xdg_toplevel *tl, int32_t l, int32_t h) { }
static void tl_capacites(void *d, struct xdg_toplevel *tl, struct wl_array *c) { }
static const struct xdg_toplevel_listener ecoute_tl = {tl_configure, tl_close, tl_bornes, tl_capacites};

static void pop_configure(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t l, int32_t h) { }
static void pop_fini(void *d, struct xdg_popup *p) { }
static void pop_replace(void *d, struct xdg_popup *p, uint32_t j) { }
static const struct xdg_popup_listener ecoute_pop = {pop_configure, pop_fini, pop_replace};

static void fermer_vue(struct vue *v)
{
    if (!v) return;
    for (int i = 0; i < MAX_VUE; i++) if (vues[i] && vues[i]->parent == v) fermer_vue(vues[i]);
    DIRE("fin de la vue %u\n", v->id);
    if (sous == v) sous = NULL;
    if (focus == v) focus = NULL;
    if (tirage.v == v) { tirage.v = NULL; }
    if (G.v == v) { G.v = NULL; G.perdue = true; G.quitte = ms(); }
    if (T.v == v) {
        struct vue *p = racine(v);
        if (p != v) { T.x += v->f.x - p->f.x; T.y += v->f.y - p->f.y + hb(p); T.v = p; } else T.v = NULL; /* bulle : même point, dans sa fenêtre */
    }
    if (v->genre == G_POPUP) bulle_fermee = ms();
    if (v->rappel) wl_callback_destroy(v->rappel);
    if (v->deco) zxdg_toplevel_decoration_v1_destroy(v->deco);
    if (v->pop) xdg_popup_destroy(v->pop);
    if (v->tl) xdg_toplevel_destroy(v->tl);
    if (v->xs) xdg_surface_destroy(v->xs);
    if (v->sub) wl_subsurface_destroy(v->sub);
    wl_surface_destroy(v->s);
    jeter_tampons(v);
    if (v->px) munmap(v->px, v->px_t);
    for (int i = 0; i < MAX_VUE; i++) if (vues[i] == v) vues[i] = NULL;
    free(v);
}

static struct vue *trouver(struct app *a, uint32_t id)
{
    for (int i = 0; i < MAX_VUE; i++) if (vues[i] && vues[i]->a == a && vues[i]->id == id) return vues[i];
    return NULL;
}

/* fenêtre Wayland à laquelle accrocher un popup */
static struct vue *porteuse(struct app *a, const struct fen *f)
{
    uint32_t p = f->parent;
    for (int tours = 0; p && tours < 8; tours++) {
        struct vue *v = trouver(a, p);
        if (v && v->genre == G_FENETRE) return v;
        uint32_t suite = 0;
        for (uint32_t i = 0; i < a->n; i++) if (a->f[i].id == p) suite = a->f[i].parent;
        p = suite;
    }
    if (a->aux) return racine(sous) ? racine(sous) : racine(focus); /* le menu s'ouvre là où l'on clique */
    if (racine(sous) && racine(sous)->a == a) return racine(sous);
    if (racine(focus) && racine(focus)->a == a) return racine(focus);
    struct vue *r = NULL;
    for (int i = 0; i < MAX_VUE; i++)
        if (vues[i] && vues[i]->a == a && vues[i]->genre == G_FENETRE && (!r || (vues[i]->f.etat & F_CLE))) r = vues[i];
    return r;
}

static void place_popup(struct app *a, const struct vue *p, const struct fen *f, int *x, int *y)
{
    if ((f->etat & F_MENU) && a->mode_barre) { *x = f->x - p->defil; *y = f->y; } /* menu de la barre */
    else { *x = f->x - p->f.x; *y = f->y - p->f.y + hb(p); }
}

/* Feuille (« Enregistrer ? ») tenant dans sa fenêtre : KDE garde les popups au-dessus de toutes les fenêtres, même
 * d'autres applications ; une sous-surface reste avec la sienne. Trop grande, elle reste un popup (elle serait coupée). */
static bool tient(const struct vue *p, const struct fen *f, int x, int y)
{
    return souscomp && (f->etat & F_FEUILLE) && p->configuree && x >= 0 && y >= 0 && x + f->w <= p->f.w && y + f->h <= p->f.h + hb(p);
}

static void sans_souris(struct vue *v)
{
    struct wl_region *vide = wl_compositor_create_region(comp);
    wl_surface_set_input_region(v->s, vide);
    wl_region_destroy(vide);
}
static struct vue *creer_vue(struct app *a, const struct fen *f)
{
    int place = -1;
    for (int i = 0; i < MAX_VUE && place < 0; i++) if (!vues[i]) place = i;
    if (place < 0) return NULL;
    uint32_t genre = f->genre;
    struct vue *par = NULL;
    if (genre == G_POPUP) {
        par = porteuse(a, f);
        if (!par || !par->zone) return NULL; /* pas encore affichée */
    }
    struct vue *v = calloc(1, sizeof *v);
    v->a = a; v->id = f->id; v->genre = genre; v->f = *f; v->parent = par;
    v->s = wl_compositor_create_surface(comp);
    wl_surface_set_user_data(v->s, v);
    if (par && !(f->etat & F_FEUILLE) && ((T.etat && T.etat < T_LACHE && !T.pose) || (G_TIENT && !G.pose))) {
        /* bulle qui suit un glissement (position d'une région de GarageBand) : elle ne doit pas prendre la place de la vue visée */
        sans_souris(v);
    }
    if (par) {
        place_popup(a, par, f, &v->px_x, &v->px_y);
        if (tient(par, f, v->px_x, v->px_y)) {
            v->sub = wl_subcompositor_get_subsurface(souscomp, v->s, par->s);
            wl_subsurface_set_position(v->sub, v->px_x, v->px_y);
            wl_subsurface_set_desync(v->sub);
            wl_surface_commit(par->s); /* la position suit l'état du parent */
            v->configuree = v->a_dessiner = true;
            vues[place] = v;
            DIRE("feuille %u dans %u : %d,%d %dx%d\n", v->id, par->id, v->px_x, v->px_y, f->w, f->h);
            return v;
        }
    }
    v->xs = xdg_wm_base_get_xdg_surface(wm, v->s);
    xdg_surface_add_listener(v->xs, &ecoute_surface, v);
    if (genre == G_FENETRE) {
        v->tl = xdg_surface_get_toplevel(v->xs);
        xdg_toplevel_add_listener(v->tl, &ecoute_tl, v);
        /* le nom du fichier .desktop (launcher/catalogue.py) : certains bureaux, dont KDE, ne cherchent l'icône que par lui */
        char ident[160];
        snprintf(ident, sizeof ident, "openmac%s%s", a->p->ident[0] ? "-" : "", a->p->ident);
        xdg_toplevel_set_app_id(v->tl, ident);
        if (decos) {
            v->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(decos, v->tl);
            zxdg_toplevel_decoration_v1_set_mode(v->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
        }
        v->minl = -1;
    } else {
        struct xdg_positioner *q = xdg_wm_base_create_positioner(wm);
        xdg_positioner_set_size(q, f->w, f->h);
        xdg_positioner_set_anchor_rect(q, 0, 0, 1, 1);
        xdg_positioner_set_anchor(q, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(q, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        xdg_positioner_set_offset(q, v->px_x, v->px_y);
        xdg_positioner_set_constraint_adjustment(q, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
        v->pop = xdg_surface_get_popup(v->xs, par->xs, q);
        xdg_popup_add_listener(v->pop, &ecoute_pop, v);
        xdg_positioner_destroy(q);
    }
    vues[place] = v;
    DIRE("vue %u genre %u « %s » %d,%d %dx%d parent %u\n", v->id, genre, f->titre, f->x, f->y, f->w, f->h, par ? par->id : 0);
    return v;
}

static void maj_toplevel(struct vue *v)
{
    const struct fen *f = &v->f;
    const char *t = f->titre[0] ? f->titre : v->a->p->nom;
    if (strcmp(t, v->titre)) { snprintf(v->titre, sizeof v->titre, "%s", t); xdg_toplevel_set_title(v->tl, v->titre); }
    int b = hb(v), ml = f->minw, mh = f->minh ? f->minh + b : 0, Ml = f->maxw, Mh = f->maxh ? f->maxh + b : 0;
    if (ml != v->minl || mh != v->minh || Ml != v->maxl || Mh != v->maxh) {
        xdg_toplevel_set_min_size(v->tl, ml, mh);
        xdg_toplevel_set_max_size(v->tl, Ml, Mh);
        v->minl = ml; v->minh = mh; v->maxl = Ml; v->maxh = Mh;
    }
    bool plein = f->etat & F_PLEIN;
    if (plein != v->plein) {
        v->plein = plein;
        if (plein) xdg_toplevel_set_fullscreen(v->tl, NULL); else xdg_toplevel_unset_fullscreen(v->tl);
    }
    bool reduite = f->etat & F_REDUITE; /* une seule demande : la fenêtre peut être rouverte aussitôt */
    if (reduite && !v->reduite) xdg_toplevel_set_minimized(v->tl);
    v->reduite = reduite;
}

/* ---------------- applications ---------------- */

static void oublier_app(int i)
{
    struct app *a = apps[i];
    for (int k = 0; k < MAX_VUE; k++) if (vues[k] && vues[k]->a == a) fermer_vue(vues[k]);
    if (attente_app == a) { attente_app = NULL; n_attente = 0; }
    if (G.a == a) G.a = NULL;
    if (T.a == a) T.a = NULL;
    DIRE("application %u finie\n", a->pid);
    munmap(a->p, sizeof *a->p);
    /* fichiers laissés par une application tuée */
    DIR *d = opendir(dossier);
    struct dirent *e;
    char pre[32], c[700];
    snprintf(pre, sizeof pre, "%u", a->pid);
    while (d && (e = readdir(d)))
        if (!strncmp(e->d_name, pre, strlen(pre)) && (e->d_name[strlen(pre)] == '-' || e->d_name[strlen(pre)] == '.')) {
            snprintf(c, sizeof c, "%s/%s", dossier, e->d_name);
            unlink(c);
        }
    if (d) closedir(d);
    free(a);
    apps[i] = NULL;
}

static bool vivant(uint32_t pid)
{
    char c[300];
    snprintf(c, sizeof c, "/proc/%u/stat", pid);
    int fd = open(c, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, c, sizeof c - 1);
    close(fd);
    if (n <= 0) return false;
    c[n] = 0;
    const char *etat = strrchr(c, ')'); /* « pid (nom) état … » ; Z, X : fini, mais pas encore ramassé par son parent */
    return etat && etat[1] && etat[2] != 'Z' && etat[2] != 'X';
}

static int chercher_apps(void)
{
    DIR *d = opendir(dossier);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char *fin;
        unsigned long pid = strtoul(e->d_name, &fin, 10);
        bool aux = !strcmp(fin, ".aux");
        if (!pid || (strcmp(fin, ".app") && !aux)) continue;
        int libre = -1;
        bool connu = false;
        for (int i = 0; i < MAX_APP; i++) { if (!apps[i]) { if (libre < 0) libre = i; } else if (apps[i]->pid == pid) connu = true; }
        if (connu || libre < 0) continue;
        char c[700];
        snprintf(c, sizeof c, "%s/%s", dossier, e->d_name);
        if (!vivant((uint32_t)pid)) { unlink(c); continue; }
        int fd = open(c, O_RDWR | O_CLOEXEC);
        struct stat st;
        struct partage *p = fd >= 0 && fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof *p
            ? mmap(NULL, sizeof *p, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        if (fd >= 0) close(fd);
        if (p == MAP_FAILED) continue;
        if (p->magic != PARTAGE_MAGIC || p->version != PARTAGE_VERSION) { munmap(p, sizeof *p); continue; }
        struct app *a = calloc(1, sizeof *a);
        a->pid = (uint32_t)pid; a->p = p; a->aux = aux; a->tour = (uint64_t)-1;
        apps[libre] = a;
        DIRE("application %lu : %s (%s)\n", pid, p->nom, p->ident);
    }
    if (d) closedir(d);
    int n = 0;
    for (int i = 0; i < MAX_APP; i++) if (apps[i]) { if (!vivant(apps[i]->pid) || apps[i]->p->magic != PARTAGE_MAGIC) oublier_app(i); else n += !apps[i]->aux; }
    return n;
}

/* résumé de la partie gauche de la barre des menus affichée par macOS (nom de l'application, menus) */
static uint64_t empreinte_ecran(void)
{
    uint32_t h[6];
    if (!ecran) return 0;
    memcpy(h, ecran, sizeof h);
    if (h[0] != 0x43534d4f || h[2] < 500 || h[2] > LARGEUR_MAX || h[3] < BARRE * 2 || (size_t)h[5] + (size_t)h[4] * BARRE * 2 > ecran_t) return 0;
    uint64_t e = 1469598103934665603u;
    const uint32_t k = (uint32_t)ech_ecran;
    for (uint32_t y = 4 * k; y < (BARRE - 4) * k; y++) {
        const uint32_t *l = (const uint32_t *)(ecran + (h[5] ? h[5] : 64) + (size_t)y * h[4]);
        for (uint32_t x = 60 * k; x < 500 * k && x < h[2]; x++) e = (e ^ (l[x] & 0xffffffu)) * 1099511628211u;
    }
    return e;
}

static bool lire(struct app *a)
{
    for (int e = 0; e < 5; e++) {
        uint64_t t = __atomic_load_n(&a->p->tour, __ATOMIC_ACQUIRE);
        if (t & 1) { usleep(50); continue; }
        if (t == a->tour) return false;
        uint32_t n = a->p->n;
        if (n > MAX_FEN) return false;
        struct fen f[MAX_FEN];
        memcpy(f, a->p->f, sizeof f);
        uint32_t act = a->p->actif, cur = a->p->curseur;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&a->p->tour, __ATOMIC_ACQUIRE) != t) continue;
        memcpy(a->f, f, sizeof f);
        if (act != a->actif) DIRE("%s : devant %u\n", a->p->nom, act);
        if (act != a->actif) agite = ms();
        a->n = n; a->actif = act; a->curseur = cur; a->tour = t;
        for (uint32_t i = 0; i < n; i++) {
            a->f[i].titre[sizeof a->f[i].titre - 1] = 0;
            if (a->f[i].tampon > 2 || a->f[i].pas != a->f[i].pw * 4 || a->f[i].pw > 8192 || a->f[i].ph > 8192) a->f[i].seq = 0;
        }
        return true;
    }
    return false;
}

static void maj_app(struct app *a)
{
    for (int i = 0; i < MAX_VUE; i++) if (vues[i] && vues[i]->a == a) vues[i]->vivante = false;
    bool menus = false;
    int nf = 0;
    for (uint32_t i = 0; i < a->n; i++) if (a->f[i].etat & F_MENU) menus = true;
    if (!menus && !boutons && ms() > a->barre_jusqua) a->mode_barre = false;
    for (int passe = G_FENETRE; passe <= G_POPUP; passe++)
        for (uint32_t i = 0; i < a->n; i++) {
            struct fen *f = &a->f[i];
            if ((int)f->genre != passe) continue;
            if (passe == G_FENETRE) nf++;
            struct vue *v = trouver(a, f->id);
            if (v && v->genre != f->genre) { fermer_vue(v); v = NULL; }
            if (v && v->genre == G_POPUP) {
                int x, y;
                place_popup(a, v->parent, f, &x, &y);
                if (v->sub && tient(v->parent, f, x, y)) {
                    if (x != v->px_x || y != v->px_y) {
                        wl_subsurface_set_position(v->sub, x, y);
                        wl_surface_commit(v->parent->s);
                        v->px_x = x; v->px_y = y;
                    }
                } else if (x != v->px_x || y != v->px_y || (int)f->w != v->f.w || f->h != v->f.h) { fermer_vue(v); v = NULL; }
            }
            if (!f->seq) { if (v) v->vivante = true; continue; } /* pas encore d'image */
            if (!v) {
                if (!(v = creer_vue(a, f))) continue;
                if (v->tl) maj_toplevel(v);
                wl_surface_commit(v->s); /* demande la première configuration */
            }
            v->vivante = true;
            v->f = *f;
            if (v->tl) maj_toplevel(v);
            /* glisser la barre de titre : la fenêtre macOS bouge -> c'est Wayland qui déplace la sienne */
            if (tirage.v == v && tirage.actif && v->tl && f->w == tirage.w && f->h == tirage.h && (f->x != tirage.x || f->y != tirage.y)) {
                DIRE("déplacement confié à Wayland\n");
                tirage.actif = false;
                xdg_toplevel_move(v->tl, seat, serie_appui);
                int X, Y;
                vers_mac(v, mx, my, &X, &Y); /* relâcher où est le pointeur macOS, sinon la fenêtre bougerait encore */
                X += tirage.x - f->x; Y += tirage.y - f->y;
                envoyer(3, X, Y, 0);
                boutons = 0;
            }
        }
    for (int i = 0; i < MAX_VUE; i++) if (vues[i] && vues[i]->a == a && !vues[i]->vivante) fermer_vue(vues[i]);
    if (nf) a->eu_fenetre = true;
    if (nf || !a->eu_fenetre) a->vide_depuis = 0;
    else if (!a->vide_depuis) a->vide_depuis = ms();
}

/* Barre des menus : relevée dans l'écran tant que l'application est devant. Au changement d'application, la barre
 * change avant que la nouvelle ne se dise devant, et une application qui démarre se croit parfois devant à tort :
 * on n'attribue la barre que si une seule se dit devant et que rien n'a bougé depuis CALME ms. Menu en cours
 * d'utilisation : aussitôt (surbrillance du titre). */
#define CALME 900.0
static void maj_barre(double t)
{
    static uint64_t vue_e, vue_n;
    static struct app *vue_a;
    struct app *a = NULL;
    uint64_t e = empreinte_ecran();
    if (!e) return;
    if (e != vue_e) { vue_e = e; vue_a = NULL; agite_barre = t; DIRE("barre %08x\n", (unsigned)e); }
    for (int i = 0; i < MAX_APP; i++) if (apps[i] && apps[i]->actif) { if (a) return; a = apps[i]; }
    if (!a || (a == vue_a && vue_n == ecran_vu)) return;
    if (a->mode_barre ? t - agite < CALME : t - agite < CALME || t - agite_barre < CALME) return;
    uint32_t h[6];
    memcpy(h, ecran, sizeof h);
    const uint8_t *px = ecran + (h[5] ? h[5] : 64);
    bool change = !a->a_barre || a->barre_l != h[2];
    for (uint32_t y = 0; y < (uint32_t)(BARRE * ech_ecran); y++) {
        const uint32_t *l = (const uint32_t *)(px + (size_t)y * h[4]);
        uint32_t *o = a->barre + y * LARGEUR_MAX;
        for (uint32_t x = 0; x < h[2]; x++) { uint32_t c = l[x] & 0xffffffu; if (o[x] != c) { o[x] = c; change = true; } }
    }
    a->barre_l = h[2]; a->a_barre = true;
    vue_a = a; vue_n = ecran_vu;
    if (change) { a->barre_seq++; DIRE("%s adopte la barre %08x\n", a->p->nom, (unsigned)e); }
}

/* ---------------- souris ---------------- */

static void mettre_curseur(void)
{
    static const uint32_t t[] = {WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR,
        WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED};
    uint32_t c = sous && !sur_barre(sous, my) && sous->a->curseur < sizeof t / sizeof *t ? sous->a->curseur : CUR_FLECHE;
    if (!sous || !csd || c == curseur_mis) return;
    curseur_mis = c;
    wp_cursor_shape_device_v1_set_shape(csd, serie_entree, t[c]);
}

static void mouvement(void)
{
    if (!sous || G_TIENT || T.etat >= T_COURS) return; /* un glissement de Linux tient la souris de macOS */
    int X, Y;
    vers_mac(sous, mx, my, &X, &Y);
    envoyer(1, X, Y, 0);
    mettre_curseur();
}
static void p_entre(void *d, struct wl_pointer *p, uint32_t serie, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
    sous = vue_de(s);
    serie_entree = serie; curseur_mis = 999;
    mx = wl_fixed_to_double(x); my = wl_fixed_to_double(y);
    if (!sous) return;
    if (sous->genre == G_FENETRE) {
        bool menus = false;
        for (uint32_t i = 0; i < sous->a->n; i++) if (sous->a->f[i].genre == G_POPUP) menus = true;
        if (!menus) ordre(sous->a, C_DEVANT, sous->id, 0, 0);
    }
    mouvement();
}
static void p_sort(void *d, struct wl_pointer *p, uint32_t serie, struct wl_surface *s) { sous = NULL; sorti = ms(); }
static void p_bouge(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
    mx = wl_fixed_to_double(x); my = wl_fixed_to_double(y);
    mouvement();
}
static void p_bouton(void *d, struct wl_pointer *p, uint32_t serie, uint32_t t, uint32_t bouton, uint32_t etat)
{
    uint32_t b = bouton == BTN_LEFT ? 0 : bouton == BTN_RIGHT ? 1 : 2;
    if (!sous || G_TIENT || T.etat >= T_COURS) return;
    int X, Y;
    if (etat) {
        struct app *a = sous->a;
        serie_appui = serie;
        if (sous->genre == G_FENETRE) {
            a->mode_barre = sur_barre(sous, my);
            a->barre_jusqua = a->mode_barre ? ms() + 1500 : 0; /* le menu met un instant à s'ouvrir */
            bool cle = false;
            for (uint32_t i = 0; i < a->n; i++) if (a->f[i].etat & F_CLE && (a->f[i].id == sous->id || a->f[i].genre == G_POPUP)) cle = true;
            if (!n_attente && (!a->actif || !cle)) { /* d'abord passer devant */
                ordre(a, C_ACTIVER, sous->id, 0, 0);
                attente_app = a; attente_min = ms() + 40; attente_fin = ms() + 600;
                vers_mac(sous, mx, my, &X, &Y);
                attente[n_attente++] = (struct rec){1, X, Y, 0};
            }
        }
        vers_mac(sous, mx, my, &X, &Y);
        if (b == 0 && sous->tl && !sur_barre(sous, my)) {
            tirage.v = sous; tirage.x = sous->f.x; tirage.y = sous->f.y; tirage.w = sous->f.w; tirage.h = sous->f.h; tirage.actif = true;
        }
        boutons |= 1 << b;
        envoyer(2, X, Y, b);
    } else {
        if (!(boutons & (1 << b))) return; /* relâchement déjà envoyé (déplacement confié à Wayland) */
        vers_mac(sous, mx, my, &X, &Y);
        boutons &= ~(1 << b);
        if (b == 0) { tirage.v = NULL; tirage.actif = false; }
        envoyer(3, X, Y, b);
    }
}
static void p_axe(void *d, struct wl_pointer *p, uint32_t t, uint32_t axe, wl_fixed_t valeur)
{
    if (!sous) return;
    double q = wl_fixed_to_double(valeur) / 15.0;
    if (sur_barre(sous, my)) { /* barre plus large que la fenêtre : la molette la fait défiler */
        acc_barre = sous->defil + q * 60;
        int max = (int)sous->a->barre_l / ech_ecran - sous->f.w;
        sous->defil = acc_barre < 0 ? 0 : acc_barre > max ? (max > 0 ? max : 0) : (int)acc_barre;
        sous->a_dessiner = true;
        return;
    }
    if (axe == WL_POINTER_AXIS_VERTICAL_SCROLL) acc_y -= q; else acc_x += q;
    int x = (int)acc_x, y = (int)acc_y;
    acc_x -= x; acc_y -= y;
    if (x || y) envoyer(6, x, y, 0);
}
static void p_trame(void *d, struct wl_pointer *p) { }
static void p_axe_source(void *d, struct wl_pointer *p, uint32_t s) { }
static void p_axe_fin(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { acc_x = acc_y = 0; }
static void p_axe_cran(void *d, struct wl_pointer *p, uint32_t a, int32_t n) { }
static const struct wl_pointer_listener ecoute_ptr = {.enter = p_entre, .leave = p_sort, .motion = p_bouge, .button = p_bouton, .axis = p_axe,
    .frame = p_trame, .axis_source = p_axe_source, .axis_stop = p_axe_fin, .axis_discrete = p_axe_cran};

/* ---------------- clavier ---------------- */

/* code evdev (position physique) -> touche virtuelle macOS ; 255 = aucune */
static uint32_t touche_mac(uint32_t k)
{
    static uint8_t t[256];
    static bool pret;
    if (!pret) {
        memset(t, 255, sizeof t);
        static const uint8_t c[][2] = {
            {KEY_A, 0}, {KEY_S, 1}, {KEY_D, 2}, {KEY_F, 3}, {KEY_H, 4}, {KEY_G, 5}, {KEY_Z, 6}, {KEY_X, 7}, {KEY_C, 8}, {KEY_V, 9}, {KEY_GRAVE, 10},
            {KEY_B, 11}, {KEY_Q, 12}, {KEY_W, 13}, {KEY_E, 14}, {KEY_R, 15}, {KEY_Y, 16}, {KEY_T, 17}, {KEY_1, 18}, {KEY_2, 19}, {KEY_3, 20},
            {KEY_4, 21}, {KEY_6, 22}, {KEY_5, 23}, {KEY_EQUAL, 24}, {KEY_9, 25}, {KEY_7, 26}, {KEY_MINUS, 27}, {KEY_8, 28}, {KEY_0, 29},
            {KEY_RIGHTBRACE, 30}, {KEY_O, 31}, {KEY_U, 32}, {KEY_LEFTBRACE, 33}, {KEY_I, 34}, {KEY_P, 35}, {KEY_ENTER, 36}, {KEY_L, 37}, {KEY_J, 38},
            {KEY_APOSTROPHE, 39}, {KEY_K, 40}, {KEY_SEMICOLON, 41}, {KEY_BACKSLASH, 42}, {KEY_COMMA, 43}, {KEY_SLASH, 44}, {KEY_N, 45}, {KEY_M, 46},
            {KEY_DOT, 47}, {KEY_TAB, 48}, {KEY_SPACE, 49}, {KEY_102ND, 50}, {KEY_BACKSPACE, 51}, {KEY_ESC, 53}, {KEY_RIGHTMETA, 54}, {KEY_LEFTMETA, 55},
            {KEY_LEFTSHIFT, 56}, {KEY_CAPSLOCK, 57}, {KEY_LEFTALT, 58}, {KEY_LEFTCTRL, 59}, {KEY_RIGHTSHIFT, 60}, {KEY_RIGHTALT, 61}, {KEY_RIGHTCTRL, 62},
            {KEY_KPDOT, 65}, {KEY_KPASTERISK, 67}, {KEY_KPPLUS, 69}, {KEY_KPSLASH, 75}, {KEY_KPENTER, 76}, {KEY_KPMINUS, 78}, {KEY_KPEQUAL, 81},
            {KEY_KP0, 82}, {KEY_KP1, 83}, {KEY_KP2, 84}, {KEY_KP3, 85}, {KEY_KP4, 86}, {KEY_KP5, 87}, {KEY_KP6, 88}, {KEY_KP7, 89}, {KEY_KP8, 91},
            {KEY_KP9, 92}, {KEY_F5, 96}, {KEY_F6, 97}, {KEY_F7, 98}, {KEY_F3, 99}, {KEY_F8, 100}, {KEY_F9, 101}, {KEY_F11, 103}, {KEY_F10, 109},
            {KEY_F12, 111}, {KEY_INSERT, 114}, {KEY_HOME, 115}, {KEY_PAGEUP, 116}, {KEY_DELETE, 117}, {KEY_F4, 118}, {KEY_END, 119}, {KEY_F2, 120},
            {KEY_PAGEDOWN, 121}, {KEY_F1, 122}, {KEY_LEFT, 123}, {KEY_RIGHT, 124}, {KEY_DOWN, 125}, {KEY_UP, 126}};
        for (size_t i = 0; i < sizeof c / sizeof *c; i++) t[c[i][0]] = c[i][1];
        pret = true;
    }
    uint32_t m = k < 256 ? t[k] : 255;
    if (ctrl_cmd && focus && strcmp(focus->a->p->ident, "com.apple.Terminal")) { /* Ctrl+C, Ctrl+V… comme sous Linux */
        if (m == 59) m = 55; else if (m == 55) m = 59;
    }
    return m;
}
static void offre_lire(void);
static void relacher_tout(void)
{
    for (uint32_t i = 0; i < 256; i++) if (appuyee[i]) { envoyer(5, 0, 0, i); appuyee[i] = false; }
    rep_touche = 0;
}
static void k_plan(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t n) { close(fd); }
/* Clic sur une notification (tools/notifications.py) : fichier « active », une ligne pour l'application, une pour le jeton
 * que le bureau Linux a donné avec le clic ; il autorise la fenêtre à passer devant. */
static struct xdg_activation_v1 *activation;
static void activer_demande(void)
{
    char c[512], ident[160] = "", jeton[256] = "";
    snprintf(c, sizeof c, "%s/active", dossier);
    FILE *f = fopen(c, "r");
    if (!f) return;
    if (!fgets(ident, sizeof ident, f) || !fgets(jeton, sizeof jeton, f)) jeton[0] = 0;
    fclose(f);
    unlink(c);
    ident[strcspn(ident, "\n")] = jeton[strcspn(jeton, "\n")] = 0;
    struct vue *v = NULL;
    for (int i = 0; i < MAX_VUE; i++)
        if (vues[i] && vues[i]->tl && vues[i]->s && !strcmp(vues[i]->a->p->ident, ident) && (!v || vues[i]->id == vues[i]->a->actif)) v = vues[i];
    if (activation && v && jeton[0]) xdg_activation_v1_activate(activation, jeton, v->s);
}
/* Application dont une fenêtre a le clavier, pour les notifications (notifications/service.m) */
static void devant(const char *ident)
{
    char c[512];
    snprintf(c, sizeof c, "%s/devant", dossier);
    FILE *f = fopen(c, "w");
    if (f) { fputs(ident, f); fclose(f); }
}
static void k_entre(void *d, struct wl_keyboard *k, uint32_t serie, struct wl_surface *s, struct wl_array *t)
{
    focus = vue_de(s);
    serie_clavier = serie;
    if (focus) { ordre(focus->a, C_ACTIVER, racine(focus)->id, 0, 0); offre_lire(); devant(focus->a->p->ident); }
}
static void k_sort(void *d, struct wl_keyboard *k, uint32_t serie, struct wl_surface *s) { relacher_tout(); focus = NULL; devant(""); }
static void k_touche(void *d, struct wl_keyboard *k, uint32_t serie, uint32_t t, uint32_t code, uint32_t etat)
{
    uint32_t m = touche_mac(code);
    serie_clavier = serie;
    if (m == 255) return;
    if (etat) {
        appuyee[m] = true;
        envoyer(4, 0, 0, m);
        if ((m < 54 || m > 63) && rep_debit > 0) { rep_touche = code + 1; rep_prochaine = ms() + rep_delai; }
    } else {
        if (rep_touche == code + 1) rep_touche = 0;
        if (!appuyee[m]) return;
        appuyee[m] = false;
        envoyer(5, 0, 0, m);
    }
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) { }
static void k_rep(void *d, struct wl_keyboard *k, int32_t debit, int32_t delai) { rep_debit = debit; rep_delai = delai; }
static const struct wl_keyboard_listener ecoute_clv = {k_plan, k_entre, k_sort, k_touche, k_mods, k_rep};

static void s_capacites(void *d, struct wl_seat *s, uint32_t c)
{
    if ((c & WL_SEAT_CAPABILITY_POINTER) && !ptr) {
        ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(ptr, &ecoute_ptr, NULL);
        if (csm) csd = wp_cursor_shape_manager_v1_get_pointer(csm, ptr);
    }
    if ((c & WL_SEAT_CAPABILITY_KEYBOARD) && !clv) { clv = wl_seat_get_keyboard(s); wl_keyboard_add_listener(clv, &ecoute_clv, NULL); }
}
static void s_nom(void *d, struct wl_seat *s, const char *n) { }
static const struct wl_seat_listener ecoute_seat = {s_capacites, s_nom};

/* ---------------- presse-papiers ---------------- */

#define N_TYPES 4
static const char uris[] = "text/uri-list", interne[] = "application/x-openmac-glissement";
static const char *const noms_mime[N_TYPES][4] = {
    {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING"}, {"text/html"}, {"text/rtf", "application/rtf"}, {"image/png"}};
struct offre { struct wl_data_offer *o; int rang[N_TYPES]; bool uris; }; /* rang du meilleur nom proposé, -1 : absent */
struct lecture { int fd; char *d; size_t n, cap; };
static struct lecture lect[N_TYPES];
static bool lect_cours; static double lect_fin;
static struct app *lect_app;
static uint64_t presse_linux;              /* résumé du dernier contenu donné à macOS */
static uint32_t presse_mac, presse_num;    /* dernier contenu reçu de macOS ; numéro d'envoi */
static struct wl_data_source *ma_source;
static struct { char *d; size_t n; } copie[N_TYPES];

static void o_type(void *d, struct wl_data_offer *o, const char *m)
{
    struct offre *f = d;
    if (!strcmp(m, uris)) f->uris = true;
    for (int i = 0; i < N_TYPES; i++) for (int k = 0; k < 4 && noms_mime[i][k]; k++)
        if (!strcmp(m, noms_mime[i][k]) && (f->rang[i] < 0 || k < f->rang[i])) f->rang[i] = k;
}
static void o_actions(void *d, struct wl_data_offer *o, uint32_t a) { }
static void o_action(void *d, struct wl_data_offer *o, uint32_t a) { }
static const struct wl_data_offer_listener ecoute_offre = {o_type, o_actions, o_action};

static void d_offre(void *d, struct wl_data_device *x, struct wl_data_offer *o)
{
    struct offre *f = calloc(1, sizeof *f);
    f->o = o;
    for (int i = 0; i < N_TYPES; i++) f->rang[i] = -1;
    wl_data_offer_add_listener(o, &ecoute_offre, f);
}
static void offre_finie(struct wl_data_offer *o) { if (o) { free(wl_data_offer_get_user_data(o)); wl_data_offer_destroy(o); } }

/* Survol par un glissement de Linux : les données sont lues dès l'entrée (glisse_avancer), car macOS les veut au départ
 * du sien. Passer d'une fenêtre à sa feuille donne une sortie et une nouvelle offre : le glissement macOS ne s'arrête
 * donc qu'après RETOUR ms dehors, ou pour une autre application. */
#define RETOUR 150
static void d_entre(void *d, struct wl_data_device *x, uint32_t serie, struct wl_surface *f, wl_fixed_t a, wl_fixed_t b, struct wl_data_offer *o)
{
    struct vue *v = vue_de(f);
    /* le nôtre : le glissement macOS continue dans cette fenêtre ; fichiers promis à une autre application : on les fait
     * écrire, puis on les lui donne comme s'ils venaient de Linux (bien plus sûr) */
    if (T_INTERNE && !(T.promesses && v && v->a != T.a)) {
        offre_finie(T.o); T.o = o; T.v = v;
        T.x = wl_fixed_to_double(a); T.y = wl_fixed_to_double(b);
        if (T.etat == T_DEMANDE) T.etat = T_COURS;
        if (v && v->a != T.a) ordre(v->a, C_DEVANT, racine(v)->id, 0, 0);
        if (o && v) {
            wl_data_offer_accept(o, serie, interne);
            if (wl_data_offer_get_version(o) >= 3) wl_data_offer_set_actions(o, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        }
        return;
    }
    if (T.src && !T.detache) { offre_finie(T.o); T.o = NULL; T.v = NULL; }
    if (!o) return;
    if (G.pose) { offre_finie(o); return; } /* le dépôt précédent n'est pas fini */
    offre_finie(G.o);
    G.o = o; G.v = vue_de(f);
    G.x = wl_fixed_to_double(a); G.y = wl_fixed_to_double(b);
    struct offre *q = wl_data_offer_get_user_data(o);
    const char *m = q->uris ? uris : NULL;
    for (int i = 0; i < N_TYPES && !m; i++) if (q->rang[i] >= 0) m = noms_mime[i][q->rang[i]];
    DIRE("glissement de Linux : %s\n", m ? m : "rien d'utilisable");
    if (!m || !G.v) { wl_data_offer_accept(o, serie, NULL); offre_finie(o); G.o = NULL; return; }
    wl_data_offer_accept(o, serie, m);
    if (wl_data_offer_get_version(o) >= 3) wl_data_offer_set_actions(o, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    if (!G.etat) return;
    if (!G.perdue) { G.perdue = true; G.quitte = ms(); }
    if (G.etat != G_ANNULE && G.etat != G_LACHE && G.v->a == G.a && ms() - G.quitte < RETOUR) G.perdue = false; /* le même, qui revient */
}
static void d_sort(void *d, struct wl_data_device *x)
{
    if (T_INTERNE) {
        if (T.pose) return;
        DIRE("glissement vers Linux : sortie, bulle fermée il y a %.0f ms\n", ms() - bulle_fermee);
        offre_finie(T.o); T.o = NULL;
        /* bulle qui se ferme (position d'une région dans GarageBand) : Hyprland annonce une sortie, sans nouvelle entrée avant
         * le prochain mouvement. On reste donc où l'on était ; un vrai départ se verra au dépôt (ts_lache). */
        if (ms() - bulle_fermee > 100) T.v = NULL;
        return;
    }
    DIRE("glissement : sortie%s\n", G.pose ? " après dépôt" : "");
    if (G.pose) return; /* certains compositeurs annoncent aussi la sortie après le dépôt */
    offre_finie(G.o); G.o = NULL; G.v = NULL;
    if (!G.perdue) { G.perdue = true; G.quitte = ms(); }
}
static void d_bouge(void *d, struct wl_data_device *x, uint32_t t, wl_fixed_t a, wl_fixed_t b)
{
    if (T_INTERNE) { if (!T.pose) { T.x = wl_fixed_to_double(a); T.y = wl_fixed_to_double(b); } return; }
    if (!G.pose) { G.x = wl_fixed_to_double(a); G.y = wl_fixed_to_double(b); }
}
static void d_pose(void *d, struct wl_data_device *x) { DIRE("glissement : lâché\n"); if (T_INTERNE) { if (T.v) T.pose = true; return; } if (G.o) G.pose = true; }

static void lectures_abandonner(void)
{
    for (int i = 0; i < N_TYPES; i++) { if (lect[i].fd > 0) close(lect[i].fd); free(lect[i].d); memset(&lect[i], 0, sizeof lect[i]); }
    lect_cours = false;
}
static struct wl_data_offer *offre;
static void offre_lire(void)
{
    if (!offre || ma_source || !focus) return;
    struct offre *f = wl_data_offer_get_user_data(offre);
    lectures_abandonner();
    for (int i = 0; i < N_TYPES; i++) {
        int p[2];
        if (f->rang[i] < 0 || pipe2(p, O_CLOEXEC)) continue;
        wl_data_offer_receive(offre, noms_mime[i][f->rang[i]], p[1]);
        close(p[1]);
        fcntl(p[0], F_SETFL, O_NONBLOCK);
        lect[i].fd = p[0];
        lect_cours = true;
    }
    lect_app = focus->a; lect_fin = ms() + 5000;
}
/* le presse-papiers de Linux : annoncé juste avant que nous recevions le clavier, ou quand il change ensuite */
static void d_selection(void *d, struct wl_data_device *x, struct wl_data_offer *o) { offre_finie(offre); offre = o; offre_lire(); }
static const struct wl_data_device_listener ecoute_dd = {d_offre, d_entre, d_sort, d_bouge, d_pose, d_selection};

static bool ecrire_fichier(const char *nom, const char *d, size_t n)
{
    int fd = open(nom, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    while (n) { ssize_t k = write(fd, d, n); if (k <= 0) break; d += k; n -= (size_t)k; }
    close(fd);
    return !n;
}
static bool lecture_suite(struct lecture *l) /* vrai : la suite n'est pas encore là */
{
    while (l->fd > 0) {
        if (l->cap - l->n < 65536) { l->cap = l->cap ? l->cap * 2 : 131072; l->d = realloc(l->d, l->cap); }
        ssize_t k = read(l->fd, l->d + l->n, l->cap - l->n);
        if (k > 0) { l->n += (size_t)k; if (l->n <= PRESSE_MAX) continue; l->n = 0; }
        else if (k < 0 && errno == EAGAIN) return true;
        close(l->fd); l->fd = 0;
    }
    return false;
}
static void html_utf8(struct lecture *l) /* sans cela macOS lit le HTML en latin-1 */
{
    static const char m[] = "<meta charset=\"utf-8\">";
    if (memmem(l->d, l->n, "charset", 7)) return;
    char *q = malloc(l->n + sizeof m);
    memcpy(q, m, sizeof m - 1); memcpy(q + sizeof m - 1, l->d, l->n);
    free(l->d); l->d = q; l->n += sizeof m - 1; l->cap = l->n;
}
static void lectures_avancer(double t)
{
    if (!lect_cours) return;
    bool attend = false;
    for (int i = 0; i < N_TYPES; i++) attend |= lecture_suite(&lect[i]);
    if (attend && t < lect_fin) return;
    uint64_t e = 1469598103934665603u;
    bool rien = true;
    for (int i = 0; i < N_TYPES; i++) {
        if (lect[i].fd > 0) lect[i].n = 0; /* incomplet */
        if (lect[i].n) rien = false;
        e = (e ^ lect[i].n) * 1099511628211u;
        for (size_t k = 0; k < lect[i].n; k++) e = (e ^ (uint8_t)lect[i].d[k]) * 1099511628211u;
    }
    bool la = false;
    for (int i = 0; i < MAX_APP; i++) if (apps[i] && apps[i] == lect_app) la = true;
    if (!rien && la && e != presse_linux) {
        presse_linux = e;
        presse_num++;
        for (int i = 0; i < N_TYPES; i++) if (lect[i].n) {
            char c[700];
            snprintf(c, sizeof c, "%s/linux-%u.%c", dossier, presse_num, PRESSE_LETTRES[i]);
            if (i == 1) html_utf8(&lect[i]);
            ecrire_fichier(c, lect[i].d, lect[i].n);
        }
        ordre(lect_app, C_PRESSE, 0, (int)presse_num, 0);
        DIRE("presse-papiers Linux -> macOS : texte %zu, html %zu, rtf %zu, png %zu\n", lect[0].n, lect[1].n, lect[2].n, lect[3].n);
    }
    lectures_abandonner();
}

/* ---------------- glisser-déposer de Linux vers macOS ---------------- */

static struct lecture gl[N_TYPES + 1]; /* la dernière : text/uri-list */
static int gl_x, gl_y; /* dernier point envoyé à macOS */

static void glisse_lire(void)
{
    struct offre *f = wl_data_offer_get_user_data(G.o);
    for (int i = 0; i <= N_TYPES; i++) {
        int p[2];
        if ((i < N_TYPES ? f->uris || f->rang[i] < 0 : !f->uris) || pipe2(p, O_CLOEXEC)) continue;
        wl_data_offer_receive(G.o, i < N_TYPES ? noms_mime[i][f->rang[i]] : uris, p[1]);
        close(p[1]);
        fcntl(p[0], F_SETFL, O_NONBLOCK);
        gl[i].fd = p[0];
    }
}
static void glisse_jeter(void) { for (int i = 0; i <= N_TYPES; i++) { if (gl[i].fd > 0) close(gl[i].fd); free(gl[i].d); memset(&gl[i], 0, sizeof gl[i]); } }

/* tools/fichiers.py, avec d[0..n] sur son entrée ; -1 : échec */
static int fichiers_py(const char *option, const char *d, size_t n, int sortie)
{
    char c[700];
    ssize_t k = readlink("/proc/self/exe", c, sizeof c - 20);
    if (k <= 0) return -1;
    c[k] = 0;
    strcpy(strrchr(c, '/') + 1, "fichiers.py");
    int e = memfd_create("uris", MFD_CLOEXEC);
    if (e < 0) return -1;
    if (write(e, d, n) != (ssize_t)n || lseek(e, 0, SEEK_SET)) { close(e); return -1; }
    int f = fork();
    if (!f) {
        signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
        dup2(e, 0); dup2(sortie, 1);
        execlp("python3", "python3", "-I", c, option, (char *)NULL);
        _exit(127);
    }
    close(e);
    return f;
}
/* chemins macOS des fichiers ; ceux que macOS ne voit pas sont copiés au besoin */
static bool glisse_aide(void)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return false;
    int f = fichiers_py("--glisser", gl[N_TYPES].d, gl[N_TYPES].n, p[1]);
    close(p[1]);
    if (f < 0) { close(p[0]); return false; }
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    G.aide = f; G.tube = p[0];
    return true;
}
/* ses éléments : lettre, valeur, octet nul */
static void glisse_elements(char lettre, void (*faire)(const char *))
{
    for (char *q = G.d, *fin = G.d + G.n, *z; q && q < fin && (z = memchr(q, 0, (size_t)(fin - q))); q = z + 1) if (*q == lettre) faire(q + 1);
}
static void effacer_copie(const char *c) { unlink(c); }
static void prevenir(const char *m)
{
    if (!fork()) { execlp("notify-send", "notify-send", "-a", "Tatin", "-i", "computer", "macOS", m, (char *)NULL); _exit(127); }
}
static bool glisse_ecrire(void) /* « glisse-<n>.* » pour le module ; faux : rien à donner */
{
    char c[700];
    bool rien = true;
    G.num++;
    if (G.n) {
        char *l = malloc(G.n);
        size_t n = 0;
        for (char *q = G.d, *fin = G.d + G.n, *z; q < fin && (z = memchr(q, 0, (size_t)(fin - q))); q = z + 1)
            if (*q == 'F' || *q == 'U') { memcpy(l + n, q, (size_t)(z + 1 - q)); n += (size_t)(z + 1 - q); }
        snprintf(c, sizeof c, "%s/glisse-%u.l", dossier, G.num);
        if (n && ecrire_fichier(c, l, n)) rien = false;
        free(l);
    } else for (int i = 0; i < N_TYPES; i++) if (gl[i].n) {
        if (i == 1) html_utf8(&gl[i]);
        snprintf(c, sizeof c, "%s/glisse-%u.%c", dossier, G.num, PRESSE_LETTRES[i]);
        if (ecrire_fichier(c, gl[i].d, gl[i].n)) rien = false;
    }
    return !rien;
}
static void glisse_fin(bool pris, bool effacer) /* effacer : les copies de fichiers n'ont pas servi */
{
    DIRE("glissement fini : %s\n", pris ? "déposé" : "sans dépôt");
    if (effacer) glisse_elements('C', effacer_copie);
    if (G.pose) {
        glisse_elements('M', prevenir);
        if (pris && G.o && wl_data_offer_get_version(G.o) >= 3) wl_data_offer_finish(G.o);
        offre_finie(G.o); G.o = NULL; G.v = NULL;
    }
    glisse_jeter();
    free(G.d); G.d = NULL; G.n = G.cap = 0;
    G.a = NULL; G.pose = false; G.etat = G_RIEN;
    sorti = ms();
}
static void glisse_passer(int etat, double t, double delai) { G.etat = etat; G.date = t; G.limite = t + delai; DIRE("glissement : étape %d\n", etat); }
static bool glisse_dit(uint32_t etat) { return G.a && __atomic_load_n(&G.a->p->glisse_vu, __ATOMIC_ACQUIRE) == G.num && G.a->p->glisse_etat >= etat; }
static void glisse_lacher(double t) { tuyau((struct rec){3, G.X, G.Y, 0}); glisse_passer(G_LACHE, t, 60000); }

static void glisse_avancer(double t)
{
    if (G.etat == G_RIEN) {
        if (!G.o || !G.v) return;
        if (boutons || n_attente || (T.etat && !T.detache)) return;
        G.perdue = false; G.a = G.v->a;
        glisse_lire();
        ordre(G.a, C_DEVANT, racine(G.v)->id, 0, 0);
        glisse_passer(G_LECTURE, t, 5000);
        return;
    }
    if (G.v && !G.perdue) { /* position dans macOS ; sur la barre des menus, rien à déposer : au bord de la fenêtre */
        int b = hb(G.v);
        G.X = G.v->f.x + (int)G.x; G.Y = G.v->f.y + (G.y < b ? 0 : (int)G.y - b);
    }
    if (G.perdue && G.a && !G.pose && t - G.quitte < RETOUR && (!G.v || G.v->a == G.a) && G.etat < G_ANNULE) return;
    bool fin = G.perdue || !G.a;
    switch (G.etat) {
    case G_LECTURE: {
        bool attend = false;
        for (int i = 0; i <= N_TYPES; i++) attend |= lecture_suite(&gl[i]);
        if (fin) { glisse_fin(false, true); return; }
        if (attend && t < G.limite) return;
        for (int i = 0; i <= N_TYPES; i++) if (gl[i].fd > 0) gl[i].n = 0; /* incomplet */
        if (gl[N_TYPES].n) { if (glisse_aide()) glisse_passer(G_CHEMINS, t, 0); else glisse_passer(G_REFUS, t, 0); return; }
        break;
    }
    case G_CHEMINS: {
        if (fin && G.aide) { kill(G.aide, SIGTERM); G.aide = 0; } /* puis lire jusqu'au bout : les copies sont à effacer */
        for (;;) {
            if (G.cap - G.n < 4096) { G.cap = G.cap ? G.cap * 2 : 16384; G.d = realloc(G.d, G.cap); }
            ssize_t k = read(G.tube, G.d + G.n, G.cap - G.n);
            if (k > 0) { G.n += (size_t)k; continue; }
            if (k < 0 && errno == EAGAIN) return;
            break;
        }
        close(G.tube); G.tube = 0; G.aide = 0;
        if (fin) { glisse_fin(false, true); return; }
        break;
    }
    case G_SOURCE: /* la source se pose sous le pointeur */
        if (fin) { if (G.a) { G.a->p->glisse = 0; ordre(G.a, C_GLISSE, 0, 0, 0); } glisse_fin(false, true); return; }
        if (glisse_dit(GL_FINI) || t > G.limite) { glisse_passer(G_REFUS, t, 0); return; }
        if (!glisse_dit(GL_PRET)) return;
        tuyau((struct rec){1, gl_x, gl_y, 0});
        glisse_passer(G_POSEE, t, 0);
        return;
    case G_POSEE: /* le temps que WindowServer l'affiche */
        if (t - G.date < 40) return;
        tuyau((struct rec){2, gl_x, gl_y, 0});
        glisse_passer(G_APPUI, t, 15000);
        return;
    case G_APPUI:
        if (!G.a || glisse_dit(GL_FINI) || t > G.limite) { /* le glissement n'a pas commencé */
            tuyau((struct rec){3, gl_x, gl_y, 0});
            if (G.a) { G.a->p->glisse = 0; ordre(G.a, C_GLISSE, 0, 0, 0); }
            glisse_passer(G_REFUS, t, 0);
            return;
        }
        if (glisse_dit(GL_PARTI)) { glisse_passer(G_COURS, t, 0); gl_x = gl_y = -1; }
        return;
    case G_COURS:
        if (!G.a || glisse_dit(GL_FINI)) { glisse_lacher(t); return; }
        if (G.perdue) { /* abandon : lâcher sur la barre des menus, qui n'accepte rien (Échap ne suffit pas) */
            G.Y = 2;
            tuyau((struct rec){1, G.X, G.Y, 0});
            glisse_passer(G_ANNULE, t, 0);
            return;
        }
        if (G.X != gl_x || G.Y != gl_y) { gl_x = G.X; gl_y = G.Y; G.date = t; tuyau((struct rec){1, gl_x, gl_y, 0}); }
        else if (G.pose && t - G.date > 120) glisse_lacher(t); /* la vue visée a vu passer le dernier mouvement */
        return;
    case G_ANNULE:
        if (t - G.date > 120) glisse_lacher(t);
        return;
    case G_LACHE: /* le dépôt peut être long (gros fichier) */
        if (!G.a || t > G.limite) glisse_fin(false, false);
        else if (glisse_dit(GL_FINI)) glisse_fin(G.pose && G.a->p->glisse_op, !G.a->p->glisse_op);
        return;
    case G_REFUS: /* rien à déposer : le dire si l'utilisateur lâche */
        if (G.pose || fin) glisse_fin(false, true);
        return;
    }
    /* données prêtes */
    if (!glisse_ecrire()) { glisse_passer(G_REFUS, t, 0); return; }
    gl_x = G.X; gl_y = G.Y;
    G.a->p->glisse = G.num;
    ordre(G.a, C_GLISSE, 0, gl_x, gl_y);
    glisse_passer(G_SOURCE, t, 15000);
}

static void src_cible(void *d, struct wl_data_source *s, const char *m) { }
static void src_envoyer(void *d, struct wl_data_source *s, const char *m, int32_t fd)
{
    for (int i = 0; i < N_TYPES; i++) for (int k = 0; k < 4 && noms_mime[i][k]; k++)
        if (!strcmp(m, noms_mime[i][k]) && copie[i].n) {
            if (fork() == 0) { /* le lecteur peut être lent : ne pas bloquer les fenêtres */
                const char *q = copie[i].d; size_t n = copie[i].n;
                while (n) { ssize_t w = write(fd, q, n); if (w <= 0) break; q += w; n -= (size_t)w; }
                _exit(0);
            }
            close(fd);
            return;
        }
    close(fd);
}
static void src_annulee(void *d, struct wl_data_source *s) { if (s == ma_source) ma_source = NULL; wl_data_source_destroy(s); }
static void src_rien(void *d, struct wl_data_source *s) { }
static void src_action(void *d, struct wl_data_source *s, uint32_t a) { }
static const struct wl_data_source_listener ecoute_src = {src_cible, src_envoyer, src_annulee, src_rien, src_rien, src_action};

static void presse_de_mac(struct app *a)
{
    uint32_t n = __atomic_load_n(&a->p->presse, __ATOMIC_ACQUIRE);
    if (!n || n <= presse_mac) return;
    presse_mac = n;
    bool rien = true;
    for (int i = 0; i < N_TYPES; i++) {
        char c[700];
        free(copie[i].d); copie[i].d = NULL; copie[i].n = 0;
        snprintf(c, sizeof c, "%s/mac-%u.%c", dossier, n, PRESSE_LETTRES[i]);
        int fd = open(c, O_RDONLY | O_CLOEXEC);
        struct stat st;
        if (fd < 0) continue;
        unlink(c);
        if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= (off_t)PRESSE_MAX && (copie[i].d = malloc((size_t)st.st_size))) {
            ssize_t k = read(fd, copie[i].d, (size_t)st.st_size);
            if (k > 0) { copie[i].n = (size_t)k; rien = false; }
        }
        close(fd);
    }
    if (rien || !dd) return;
    presse_linux = 0;
    struct wl_data_source *s = wl_data_device_manager_create_data_source(ddm);
    wl_data_source_add_listener(s, &ecoute_src, NULL);
    for (int i = 0; i < N_TYPES; i++) for (int k = 0; copie[i].n && k < 4 && noms_mime[i][k]; k++) wl_data_source_offer(s, noms_mime[i][k]);
    wl_data_device_set_selection(dd, s, serie_clavier > serie_appui ? serie_clavier : serie_appui);
    ma_source = s; /* l'ancienne reçoit « annulée » */
    DIRE("presse-papiers macOS -> Linux : texte %zu, html %zu, rtf %zu, png %zu\n", copie[0].n, copie[1].n, copie[2].n, copie[3].n);
}

/* ---------------- glisser-déposer de macOS vers Linux ----------------
 * L'application commence son glissement ; le bouton est encore enfoncé dans sa fenêtre, ce qui nous permet de commencer le
 * nôtre avec le même appui. Tant qu'il passe sur une fenêtre macOS, le glissement macOS est conduit comme d'habitude ;
 * ailleurs, la souris de macOS attend sur sa barre des menus, qui n'accepte rien.
 *
 * Fichiers promis (page d'un PDF dans Aperçu) : l'application ne les écrit qu'une fois son glissement terminé. Dès que la
 * souris a quitté les fenêtres macOS, on le termine donc (C_ACCUEIL), sans attendre le dépôt (Qt n'attend pas les
 * données plus d'une seconde). S'il revient sur une fenêtre macOS, c'est comme un glissement venu de Linux. */

static char *lire_tire(struct app *a, uint32_t n, char lettre, size_t *t) /* lit et efface tire-<pid>-<n>.<lettre> */
{
    char c[700], *d = NULL;
    struct stat st;
    snprintf(c, sizeof c, "%s/tire-%u-%u.%c", dossier, a->pid, n, lettre);
    int fd = open(c, O_RDONLY | O_CLOEXEC);
    *t = 0;
    if (fd < 0) return NULL;
    if (lettre != 'p') unlink(c);
    if (!fstat(fd, &st) && st.st_size > 0 && st.st_size <= (off_t)PRESSE_MAX && (d = malloc((size_t)st.st_size))) {
        ssize_t k;
        while (*t < (size_t)st.st_size && (k = read(fd, d + *t, (size_t)st.st_size - *t)) > 0) *t += (size_t)k;
    }
    close(fd);
    return d;
}
static void effacer_image(struct app *a, uint32_t n)
{
    char c[700];
    snprintf(c, sizeof c, "%s/tire-%u-%u.p", dossier, a->pid, n);
    unlink(c);
}
static void ecrire_a_part(const char *d, size_t n, int fd) /* le lecteur peut être lent : ne pas bloquer les fenêtres */
{
    if (fork() == 0) {
        signal(SIGPIPE, SIG_DFL);
        while (n) { ssize_t w = write(fd, d, n); if (w <= 0) break; d += w; n -= (size_t)w; }
        _exit(0);
    }
}

static void ts_cible(void *d, struct wl_data_source *s, const char *m) { }
static void ts_envoyer(void *d, struct wl_data_source *s, const char *m, int32_t fd)
{
    if (s != T.src) { close(fd); return; }
    DIRE("glissement vers Linux : %s demandé\n", m);
    if (!strcmp(m, uris)) {
        if (T.promesses) { /* fichiers pas encore écrits */
            if (T.n_fds >= 8 || !T.a) { close(fd); return; }
            T.fds[T.n_fds++] = fd;
            return;
        }
        fichiers_py("--sortir", T.l, T.n, fd);
    } else for (int i = 0; i < N_TYPES; i++) for (int k = 0; k < 4 && noms_mime[i][k]; k++)
        if (T.copie[i].n && !strcmp(m, noms_mime[i][k])) { ecrire_a_part(T.copie[i].d, T.copie[i].n, fd); i = N_TYPES - 1; break; }
    close(fd);
}
static void ts_lache(void *d, struct wl_data_source *s) { if (s == T.src) { DIRE("glissement vers Linux : lâché\n"); if (!T.pose && !T.o) T.v = NULL; if (T.etat < T_LACHE) T.etat = T_LACHE; T.date = ms(); T.fin = T.date + 60000; } }
static void ts_fini(void *d, struct wl_data_source *s) { if (s == T.src) { DIRE("glissement vers Linux : reçu\n"); T.recu = !T.pose; T.etat = T_LACHE; T.fin = 0; } }
static void ts_annulee(void *d, struct wl_data_source *s) { if (s == T.src) { DIRE("glissement vers Linux : annulé\n"); T.etat = T_LACHE; T.fin = 0; } }
static void ts_action(void *d, struct wl_data_source *s, uint32_t a) { }
static const struct wl_data_source_listener ecoute_ts = {ts_cible, ts_envoyer, ts_annulee, ts_lache, ts_fini, ts_action};

static void tire_icone(char *d, size_t n)
{
    struct icone ic;
    if (!d || n < sizeof ic) return;
    memcpy(&ic, d, sizeof ic);
    if (!ic.w || !ic.h || ic.w > 8192 || ic.h > 8192 || (ic.ech != 1 && ic.ech != 2) || n - sizeof ic < (size_t)ic.w * ic.h * 4) return;
    size_t t = (size_t)ic.w * ic.h * 4;
    int fd = memfd_create("openmac-glisse", MFD_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, d + sizeof ic, t) == (ssize_t)t) {
        struct wl_shm_pool *p = wl_shm_create_pool(shm, fd, (int32_t)t);
        T.image = wl_shm_pool_create_buffer(p, 0, (int)ic.w, (int)ic.h, (int)ic.w * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(p);
        T.icone = wl_compositor_create_surface(comp);
        wl_surface_set_buffer_scale(T.icone, (int)ic.ech);
        T.X = -ic.x; T.Y = -ic.y;
    }
    close(fd);
}

static void tire_fin(void)
{
    DIRE("glissement vers Linux : fini\n");
    if (T.o && T.pose && T.v && wl_data_offer_get_version(T.o) >= 3) wl_data_offer_finish(T.o);
    offre_finie(T.o);
    for (int i = 0; i < T.n_fds; i++) close(T.fds[i]);
    if (T.src) wl_data_source_destroy(T.src);
    if (T.icone) wl_surface_destroy(T.icone);
    if (T.image) wl_buffer_destroy(T.image);
    if (T.a) effacer_image(T.a, T.num);
    free(T.l);
    for (int i = 0; i < N_TYPES; i++) free(T.copie[i].d);
    memset(&T, 0, sizeof T);
    barre_figee = ms() + 600; /* elle revient parfois à son point de départ */
    if (!sous) sorti = ms();
}

static void tire_debut(struct app *a, uint32_t n)
{
    char *q, *fin;
    size_t t;
    bool liste = false;
    if (T.etat || G.etat || !(boutons & 1) || !sous || sous->a != a || !dd || wl_data_device_manager_get_version(ddm) < 3) { /* trop tard, ou autre chose en cours */
        DIRE("glissement vers Linux impossible : étapes %d %d, boutons %d\n", T.etat, G.etat, boutons);
        for (const char *l = "lithr"; *l; l++) free(lire_tire(a, n, *l, &t));
        effacer_image(a, n);
        return;
    }
    T.a = a; T.num = n;
    for (int i = 0; i < MAX_VUE; i++) if (vues[i] && vues[i]->pop && !(vues[i]->f.etat & F_FEUILLE)) { sans_souris(vues[i]); vues[i]->a_dessiner = true; }
    T.l = lire_tire(a, n, 'l', &T.n);
    for (q = T.l, fin = T.l + T.n; q && q < fin; q += strnlen(q, (size_t)(fin - q)) + 1) { liste = true; if (*q == 'P') T.promesses = true; }
    for (int i = 0; i < N_TYPES; i++) T.copie[i].d = lire_tire(a, n, PRESSE_LETTRES[i], &T.copie[i].n);
    if (!liste && T.copie[3].n) { /* image sans fichier : les gestionnaires de fichiers n'acceptent que des fichiers */
        T.l = realloc(T.l, 700);
        T.n = (size_t)snprintf(T.l, 700, "I%s/tire-%u-%u.p", dossier, a->pid, n) + 1;
        liste = true;
    }
    T.src = wl_data_device_manager_create_data_source(ddm);
    wl_data_source_add_listener(T.src, &ecoute_ts, NULL);
    wl_data_source_offer(T.src, interne);
    if (liste) wl_data_source_offer(T.src, uris);
    for (int i = 0; i < N_TYPES; i++) for (int k = 0; T.copie[i].n && k < 4 && noms_mime[i][k]; k++) wl_data_source_offer(T.src, noms_mime[i][k]);
    wl_data_source_set_actions(T.src, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    char *ic = lire_tire(a, n, 'i', &t);
    tire_icone(ic, t);
    free(ic);
    wl_data_device_start_drag(dd, T.src, sous->s, T.icone, serie_appui);
    if (T.icone) { wl_surface_attach(T.icone, T.image, T.X, T.Y); wl_surface_damage(T.icone, 0, 0, INT32_MAX, INT32_MAX); wl_surface_commit(T.icone); }
    T.etat = T_DEMANDE; T.X = T.Y = -1;
    DIRE("glissement vers Linux : liste %zu%s, texte %zu, html %zu, rtf %zu, png %zu%s\n", T.n, T.promesses ? " (promis)" : "",
        T.copie[0].n, T.copie[1].n, T.copie[2].n, T.copie[3].n, T.icone ? ", image" : "");
}

static void tire_bouger(int X, int Y, double t) { if (X != T.X || Y != T.Y) { T.X = X; T.Y = Y; T.date = t; tuyau((struct rec){1, X, Y, 0}); } }
static void tire_avancer(double t)
{
    for (int i = 0; i < MAX_APP; i++) if (apps[i]) {
        uint32_t n = __atomic_load_n(&apps[i]->p->tire, __ATOMIC_ACQUIRE);
        if (n != apps[i]->tire) { apps[i]->tire = n; tire_debut(apps[i], n); }
    }
    if (T.etat == T_RIEN) return;
    if (T.etat == T_DEMANDE) { /* bouton relâché avant que le compositeur ne prenne la main : macOS a fini seul */
        if (!(boutons & 1)) { tire_fin(); return; }
        if (sous) return;
        T.etat = T_COURS;
    }
    if (T.promesses && (!T.a || __atomic_load_n(&T.a->p->tire_servi, __ATOMIC_ACQUIRE) == T.num || (T.detache && t - T.accueil_t > 30000))) {
        free(T.l); T.l = NULL; T.n = 0;
        if (T.a) T.l = lire_tire(T.a, T.num, 'q', &T.n);
        T.promesses = false;
        for (int i = 0; i < T.n_fds; i++) { if (T.n) fichiers_py("--sortir", T.l, T.n, T.fds[i]); close(T.fds[i]); }
        T.n_fds = 0;
        DIRE("glissement vers Linux : fichiers promis écrits (%zu)\n", T.n);
    }
    if (T.v || T.detache) T.dehors = 0; else if (!T.dehors) T.dehors = t;
    if (T.detache || T.accueil || (!T.v && T.etat < T_LACHE && t - T.dehors < 80)) { }
    else if (T.v && T.etat == T_COURS && !T.pose) {
        int b = hb(T.v);
        tire_bouger(T.v->f.x + (int)T.x, T.y < b ? 2 : T.v->f.y + (int)T.y - b, t);
    } else if (!T.v) tire_bouger(T.X < 0 ? 0 : T.X, 2, t);
    if (T.detache) { if (T.etat == T_LACHE && t > T.fin && !T.n_fds) tire_fin(); return; }
    if (T.a && ((T.promesses && !T.v && !T.pose && t - T.date > 150 && T.Y == 2) || T.recu || T.accueil)) {
        if (!T.accueil) { ordre(T.a, C_ACCUEIL, T.num, T.X < 20 ? 20 : T.X, 100); T.accueil = 1; T.accueil_t = t; return; }
        if (T.accueil == 1) { /* pas de réponse : fin sans accueil, sur la barre des menus */
            if (__atomic_load_n(&T.a->p->tire_accueil, __ATOMIC_ACQUIRE) == T.num) { T.X = T.X < 20 ? 20 : T.X; T.Y = 96; tuyau((struct rec){1, T.X, T.Y, 0}); }
            else if (t - T.accueil_t < 1500) return;
            T.accueil = 2; T.accueil_t = t;
            return;
        }
        if (t - T.accueil_t < 80) return;
        if (T.accueil == 2) { if (T.Y != 2) { T.Y = 100; tuyau((struct rec){1, T.X, T.Y, 0}); } T.accueil = 3; T.accueil_t = t; return; }
        if (t - T.accueil_t < 150) return;
        tuyau((struct rec){3, T.X, T.Y, 0});
        boutons &= ~1; tirage.v = NULL; tirage.actif = false;
        DIRE("glissement vers Linux : accepté côté macOS%s\n", T.promesses ? ", fichiers promis demandés" : "");
        T.detache = true;
        return;
    }
    if ((T.pose && t - T.date > 120) || (T.etat == T_LACHE && !T.pose && t > T.fin && t - T.date > 120)) {
        /* sans T.pose, la souris de macOS est sur la barre des menus : rien ne reçoit le dépôt */
        tuyau((struct rec){3, T.X, T.Y, 0});
        boutons &= ~1; tirage.v = NULL; tirage.actif = false;
        tire_fin();
    }
}

static void ping(void *d, struct xdg_wm_base *w, uint32_t s) { xdg_wm_base_pong(w, s); }
static const struct xdg_wm_base_listener ecoute_wm = {ping};
static uint32_t mini(uint32_t a, uint32_t b) { return a < b ? a : b; }
static void objet(void *d, struct wl_registry *r, uint32_t nom, const char *i, uint32_t v)
{
    if (!strcmp(i, "wl_subcompositor")) souscomp = wl_registry_bind(r, nom, &wl_subcompositor_interface, 1);
    if (!strcmp(i, "wl_compositor")) comp = wl_registry_bind(r, nom, &wl_compositor_interface, mini(v, 4));
    else if (!strcmp(i, "wl_shm")) shm = wl_registry_bind(r, nom, &wl_shm_interface, 1);
    else if (!strcmp(i, "xdg_wm_base")) { wm = wl_registry_bind(r, nom, &xdg_wm_base_interface, mini(v, 3)); xdg_wm_base_add_listener(wm, &ecoute_wm, NULL); }
    else if (!strcmp(i, "wl_data_device_manager")) ddm = wl_registry_bind(r, nom, &wl_data_device_manager_interface, mini(v, 3));
    else if (!strcmp(i, "wl_seat") && !seat) seat = wl_registry_bind(r, nom, &wl_seat_interface, mini(v, 5));
    else if (!strcmp(i, "xdg_activation_v1")) activation = wl_registry_bind(r, nom, &xdg_activation_v1_interface, 1);
    else if (!strcmp(i, "wp_cursor_shape_manager_v1")) csm = wl_registry_bind(r, nom, &wp_cursor_shape_manager_v1_interface, 1);
    else if (!strcmp(i, "zxdg_decoration_manager_v1")) decos = wl_registry_bind(r, nom, &zxdg_decoration_manager_v1_interface, 1);
}
static void objet_fini(void *d, struct wl_registry *r, uint32_t nom) { }
static const struct wl_registry_listener ecoute_reg = {objet, objet_fini};

/* « fenetres --ecran » : taille à donner à l'écran macOS. Une fenêtre macOS ne peut pas être plus grande que lui : il faut
 * donc la plus grande largeur et la plus grande hauteur des écrans de Linux, en pixels logiques (après mise à l'échelle).
 * Si l'un d'eux est agrandi (125 %, 200 %…) : deux fois plus de pixels, suivis de l'échelle de macOS (2 : Retina), pour que
 * ses fenêtres soient nettes ; Linux les réduit à la bonne taille. */
struct sortie { struct wl_output *o; int l, h, echelle, tourne, ll, lh; };
static struct sortie sorties[16];
static int n_sorties;
static struct zxdg_output_manager_v1 *xom;
static void so_geometrie(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pl, int32_t ph, int32_t sp, const char *m, const char *n, int32_t t) { ((struct sortie *)d)->tourne = t & 1; }
static void so_mode(void *d, struct wl_output *o, uint32_t f, int32_t l, int32_t h, int32_t r) { struct sortie *s = d; if (f & WL_OUTPUT_MODE_CURRENT) { s->l = l; s->h = h; } }
static void so_fini(void *d, struct wl_output *o) { }
static void so_echelle(void *d, struct wl_output *o, int32_t e) { ((struct sortie *)d)->echelle = e; }
static const struct wl_output_listener ecoute_so = {.geometry = so_geometrie, .mode = so_mode, .done = so_fini, .scale = so_echelle};
static void xo_position(void *d, struct zxdg_output_v1 *o, int32_t x, int32_t y) { }
static void xo_taille(void *d, struct zxdg_output_v1 *o, int32_t l, int32_t h) { struct sortie *s = d; s->ll = l; s->lh = h; }
static void xo_fini(void *d, struct zxdg_output_v1 *o) { }
static void xo_texte(void *d, struct zxdg_output_v1 *o, const char *t) { }
static const struct zxdg_output_v1_listener ecoute_xo = {xo_position, xo_taille, xo_fini, xo_texte, xo_texte};
static void objet_ecran(void *d, struct wl_registry *r, uint32_t nom, const char *i, uint32_t v)
{
    if (!strcmp(i, "wl_output") && n_sorties < 16) {
        struct sortie *s = &sorties[n_sorties++];
        s->echelle = 1;
        s->o = wl_registry_bind(r, nom, &wl_output_interface, mini(v, 2));
        wl_output_add_listener(s->o, &ecoute_so, s);
    } else if (!strcmp(i, "zxdg_output_manager_v1")) xom = wl_registry_bind(r, nom, &zxdg_output_manager_v1_interface, mini(v, 2));
}
static const struct wl_registry_listener ecoute_reg_ecran = {objet_ecran, objet_fini};
static int taille_ecran(bool retina)
{
    if (!(dpy = wl_display_connect(NULL))) return 1;
    wl_registry_add_listener(wl_display_get_registry(dpy), &ecoute_reg_ecran, NULL);
    wl_display_roundtrip(dpy);
    for (int i = 0; xom && i < n_sorties; i++) zxdg_output_v1_add_listener(zxdg_output_manager_v1_get_xdg_output(xom, sorties[i].o), &ecoute_xo, &sorties[i]);
    wl_display_roundtrip(dpy);
    int l = 0, h = 0;
    bool agrandi = false;
    for (int i = 0; i < n_sorties; i++) {
        struct sortie *s = &sorties[i];
        if (s->ll <= 0 || s->lh <= 0) { /* compositeur sans xdg-output */
            int e = s->echelle > 0 ? s->echelle : 1;
            s->ll = (s->tourne ? s->h : s->l) / e; s->lh = (s->tourne ? s->l : s->h) / e;
        }
        if ((s->tourne ? s->h : s->l) * 20 > s->ll * 21) agrandi = true; /* plus de 105 % */
        if (s->ll > l) l = s->ll;
        if (s->lh > h) h = s->lh;
    }
    if (!l || !h) return 1;
    /* limites et multiples de l'écran virtuel (loader/fb.c) */
    l = (l + 7) & ~7; h = (h + 1) & ~1;
    if (l < 1024) l = 1024;
    if (h < 768) h = 768;
    if (retina && agrandi && l * 2 <= LARGEUR_MAX && h * 2 <= 3456) { printf("%dx%d 2\n", l * 2, h * 2); return 0; }
    if (l > 3840) l = 3840;
    if (h > 2160) h = 2160;
    printf("%dx%d 1\n", l, h);
    return 0;
}

/* « fenetres --clavier » : écrit la disposition du clavier de Linux (texte xkb), pour tools/clavier.py */
static void kc_plan(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t n)
{
    char *p = f == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ? mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    if (p != MAP_FAILED) { fwrite(p, 1, strnlen(p, n), stdout); munmap(p, n); }
    close(fd);
}
static void kc_entre(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *f, struct wl_array *t) { }
static void kc_sort(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *f) { }
static void kc_touche(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t c, uint32_t e) { }
static const struct wl_keyboard_listener ecoute_kc = {.keymap = kc_plan, .enter = kc_entre, .leave = kc_sort, .key = kc_touche, .modifiers = k_mods, .repeat_info = k_rep};
static uint32_t kc_capacites;
static void kc_seat(void *d, struct wl_seat *s, uint32_t c) { kc_capacites = c; }
static const struct wl_seat_listener ecoute_kc_seat = {kc_seat, s_nom};
static int plan_clavier(void)
{
    if (!(dpy = wl_display_connect(NULL))) return 1;
    wl_registry_add_listener(wl_display_get_registry(dpy), &ecoute_reg, NULL);
    wl_display_roundtrip(dpy);
    if (!seat) return 1;
    wl_seat_add_listener(seat, &ecoute_kc_seat, NULL);
    wl_display_roundtrip(dpy);
    if (!(kc_capacites & WL_SEAT_CAPABILITY_KEYBOARD)) return 1; /* demande interdite sans clavier : Mutter 46 en meurt */
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &ecoute_kc, NULL);
    return wl_display_roundtrip(dpy) < 0;
}

static void arret(int s) { finir = 1; }

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "--ecran")) return taille_ecran(argc < 3 || strcmp(argv[2], "0"));
    if (argc == 2 && !strcmp(argv[1], "--clavier")) return plan_clavier();
    if (argc < 3) { fprintf(stderr, "usage : %s dossier écran [secondes]\n", argv[0]); return 2; }
    dossier = argv[1];
    double delai = argc > 3 ? atof(argv[3]) * 1e3 : 0;
    bavard = getenv("BAVARD") != NULL;
    const char *ech = getenv("OPENMAC_ECHELLE");
    if (ech && *ech == '2') ech_ecran = 2;
    bool garder = getenv("GARDER") != NULL;
    if (getenv("CTRL") && !strcmp(getenv("CTRL"), "control")) ctrl_cmd = false;
    signal(SIGINT, arret); signal(SIGTERM, arret); signal(SIGPIPE, SIG_IGN);
    if (!(dpy = wl_display_connect(NULL))) { fprintf(stderr, "fenetres : pas de session Wayland\n"); return 1; }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &ecoute_reg, NULL);
    wl_display_roundtrip(dpy);
    if (!comp || !shm || !wm || !seat) { fprintf(stderr, "fenetres : compositeur Wayland incomplet\n"); return 1; }
    wl_seat_add_listener(seat, &ecoute_seat, NULL);
    if (ddm) { dd = wl_data_device_manager_get_data_device(ddm, seat); wl_data_device_add_listener(dd, &ecoute_dd, NULL); }
    signal(SIGCHLD, SIG_IGN);
    wl_display_roundtrip(dpy);
    if (mkfifo(TUBE, 0600) && errno != EEXIST) perror(TUBE);
    tube = open(TUBE, O_RDWR | O_NONBLOCK | O_CLOEXEC);

    double scan = 0, sans_app = 0;
    bool eu_app = false;
    double barre_t = 0;
    while (!finir) {
        double t = ms();
        if (t - scan > 100) {
            scan = t;
            int n = chercher_apps();
            activer_demande();
            if (n) { eu_app = true; sans_app = 0; } else if (!sans_app) sans_app = t;
            if (!n && eu_app && delai > 0 && t - sans_app > delai) break;
            if (!ecran) {
                int fd = open(argv[2], O_RDONLY | O_CLOEXEC);
                struct stat st;
                if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 4096) {
                    ecran_t = (size_t)st.st_size;
                    void *m = mmap(NULL, ecran_t, PROT_READ, MAP_SHARED, fd, 0);
                    if (m != MAP_FAILED) ecran = m;
                }
                if (fd >= 0) close(fd);
            }
        }
        if (ecran) {
            uint64_t n = __atomic_load_n((const uint64_t *)(ecran + 24), __ATOMIC_ACQUIRE);
            uint32_t h[6];
            memcpy(h, ecran, sizeof h);
            if (n != ecran_vu && h[0] == 0x43534d4f && h[2] && h[2] <= LARGEUR_MAX && h[3] >= BARRE * 2 && (size_t)h[5] + (size_t)h[4] * BARRE * 2 <= ecran_t) {
                ecran_vu = n;
                for (int i = 0; i < MAX_APP; i++) if (apps[i]) __atomic_add_fetch(&apps[i]->p->demande, 1, __ATOMIC_RELEASE);
            }
            if (n == ecran_vu && t - barre_t > 15 && !T.etat && t > barre_figee) /* l'image d'un glissement peut traverser la barre */ { barre_t = t; maj_barre(t); }
        }
        for (int i = 0; i < MAX_APP; i++) if (apps[i]) {
            if (lire(apps[i])) maj_app(apps[i]);
            presse_de_mac(apps[i]);
            /* dernière fenêtre fermée : comme sous Linux, on quitte. Mais GarageBand reste sans fenêtre le temps de charger un
             * projet, parfois plusieurs secondes : cette attente ne compte pas. */
            if (apps[i]->vide_depuis && apps[i]->p->occupe) apps[i]->vide_depuis = t;
            if (!garder && apps[i]->vide_depuis && t - apps[i]->vide_depuis > 6000) {
                ordre(apps[i], C_QUITTER, 0, 0, 0);
                apps[i]->vide_depuis = t + 5000;
            }
        }
        for (int i = 0; i < MAX_VUE; i++) if (vues[i]) {
            struct vue *v = vues[i];
            if (v->cfg_a_envoyer && t - v->cfg_date > 40) {
                v->cfg_a_envoyer = false; v->cfg_date = t; v->env_l = v->cfg_l; v->env_h = v->cfg_h;
                ordre(v->a, C_TAILLE, v->id, v->cfg_l, v->cfg_h - hb(v));
            }
            dessiner(v);
        }
        if (sorti > 0 && !sous && !boutons && G.etat < G_SOURCE && !T.etat && ecran_vu && t - sorti > 200) { /* ranger le pointeur macOS hors de la barre des menus (il y serait photographié) */
            uint32_t e[2];
            memcpy(e, ecran + 8, 8);
            envoyer(1, (int)e[0] / ech_ecran - 1, (int)e[1] / 2 / ech_ecran, 0);
            sorti = 0;
        }
        lectures_avancer(t);
        tire_avancer(t);
        glisse_avancer(t);
        vider_attente(false);
        mettre_curseur();
        if (rep_touche && t >= rep_prochaine && focus) {
            uint32_t m = touche_mac(rep_touche - 1);
            if (m != 255) envoyer(4, 0, 0, m);
            rep_prochaine = t + 1000.0 / rep_debit;
        }
        while (wl_display_prepare_read(dpy)) wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
        struct pollfd pf = {wl_display_get_fd(dpy), POLLIN, 0};
        int actifs = 0;
        for (int i = 0; i < MAX_APP; i++) if (apps[i]) actifs++;
        if (poll(&pf, 1, actifs ? 3 : 50) > 0) wl_display_read_events(dpy); else wl_display_cancel_read(dpy);
        if (wl_display_dispatch_pending(dpy) < 0 || wl_display_get_error(dpy)) {
            fprintf(stderr, "fenetres : connexion Wayland perdue (%s)\n", strerror(wl_display_get_error(dpy)));
            return 1;
        }
    }
    relacher_tout();
    wl_display_flush(dpy);
    return 0;
}
