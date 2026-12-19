/*
 * Module chargé dans chaque application macOS en « mode fenêtres » (tools/app.sh).
 *
 * L'application décrit et capture ses propres fenêtres (macOS l'y autorise toujours, sans la permission
 * « enregistrement de l'écran » qu'il faudrait pour celles des autres) dans /opt/openmac/partage ; le pont
 * Wayland (pont.c) les montre. Il renvoie des ordres : passer devant, changer de taille, fermer.
 *
 * Un fil de service fait les captures ; tout ce qui touche AppKit passe par la file principale.
 */
#include <dispatch/dispatch.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "partage.h"

#define DOSSIER "/opt/openmac/partage"
typedef void *id; typedef void *SEL; typedef signed char B;
extern id objc_msgSend(id, SEL, ...); extern void objc_msgSend_stret(void *, id, SEL, ...);
extern id objc_getClass(const char *); extern SEL sel_registerName(const char *);
extern void *objc_autoreleasePoolPush(void); extern void objc_autoreleasePoolPop(void *);
#define M0(r, o, s) ((r (*)(id, SEL))objc_msgSend)((id)(o), sel_registerName(s))
#define M1(r, o, s, T, a) ((r (*)(id, SEL, T))objc_msgSend)((id)(o), sel_registerName(s), a)
static CGRect cadre(id w) { CGRect f; ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&f, w, sel_registerName("frame")); return f; }

static struct partage *P;
static int (*cid)(void);
static int (*pointeur_visible)(void), (*pointeur_cacher)(CGDirectDisplayID);
static CFArrayRef (*capturer)(int, uint32_t *, int, uint32_t);
static CFArrayRef (*lister)(uint32_t, uint32_t);
static dispatch_queue_t principale;
static unsigned retina, retina_h; /* écran Linux agrandi : macOS dessine deux fois plus fin ; taille voulue en pixels (OPENMAC_RETINA=LxH) */
static int auxiliaire; /* programme des panneaux Ouvrir et Enregistrer : leur contenu est déjà dans la fenêtre de
                        * l'application ; seuls ses menus, qui lui appartiennent, sont à montrer (fichier « .aux ») */

/* ce que seul AppKit sait d'une fenêtre, relevé sur le fil principal */
struct info { uint32_t id, parent, etat, titree, fermable; long niveau; int minw, minh, maxw, maxh; char titre[160]; };
static struct info infos[MAX_FEN];
static int n_infos;
static uint32_t a_actif, a_curseur;
static pthread_mutex_t verrou = PTHREAD_MUTEX_INITIALIZER;
static volatile int releve_en_cours;

/* côté fil de service : images */
struct img { uint32_t id, gen, w, h, pas, tampon, ech; uint64_t seq, vue; uint8_t *px; size_t taille; double date; int garde, cachee; };
static struct img imgs[MAX_FEN];

static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double num(CFDictionaryRef d, CFStringRef k) { double v = 0; CFNumberRef n = d ? CFDictionaryGetValue(d, k) : 0; if (n) CFNumberGetValue(n, kCFNumberDoubleType, &v); return v; }
static int borne(double v) { return v <= 1 || v > 16000 ? 0 : (int)v; }

static uint32_t forme_curseur(void)
{
    static const struct { const char *sel; uint32_t c; } t[] = {
        {"IBeamCursor", CUR_TEXTE}, {"pointingHandCursor", CUR_MAIN}, {"resizeLeftRightCursor", CUR_EO}, {"resizeLeftCursor", CUR_EO},
        {"resizeRightCursor", CUR_EO}, {"resizeUpDownCursor", CUR_NS}, {"resizeUpCursor", CUR_NS}, {"resizeDownCursor", CUR_NS},
        {"crosshairCursor", CUR_CROIX}, {"openHandCursor", CUR_PRISE}, {"closedHandCursor", CUR_TIENT}, {"operationNotAllowedCursor", CUR_INTERDIT}};
    id k = objc_getClass("NSCursor"), c = M0(id, k, "currentCursor");
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (c == M0(id, k, t[i].sel)) return t[i].c;
    return CUR_FLECHE;
}

static void presse_copier(void);
static long presse_vu;

/* Application à documents lancée sans rien ouvrir (Aperçu) : elle n'aurait que sa barre de menus, donc rien à l'écran
 * ici. Au bout de 3,5 s on déclenche son « Ouvrir… », une seule fois. Par un minuteur : un panneau modal lancé depuis la
 * file principale l'empêcherait d'avancer, et nos relevés avec. */
static void proposer_ouverture(id app, int fenetres)
{
    static double debut;
    static int fini;
    if (fini) return;
    if (fenetres) { fini = 1; return; }
    if (!debut) debut = ms();
    if (ms() - debut < 3500 || !M0(B, app, "isActive")) return;
    fini = 1;
    struct stat st; /* tools/app.sh --fichiers : un document arrive (un gros peut tarder) */
    if (!stat(DOSSIER "/ouvre", &st) && time(0) - st.st_mtime < 30) return;
    if (M0(long, app, "activationPolicy")) return; /* 0 : application ordinaire */
    SEL ouvrir = sel_registerName("openDocument:");
    /* la forme complète : elle cherche aussi dans le délégué et le contrôleur de documents */
    id cible = ((id (*)(id, SEL, SEL, id, id))objc_msgSend)(app, sel_registerName("targetForAction:to:from:"), ouvrir, 0, app);
    if (!cible) return;
    if (M1(B, cible, "respondsToSelector:", SEL, sel_registerName("documents")) && M0(long, M0(id, cible, "documents"), "count")) return;
    ((void (*)(id, SEL, SEL, id, double))objc_msgSend)(cible, sel_registerName("performSelector:withObject:afterDelay:"), ouvrir, 0, 0.);
}
/* Bouton jaune, Cmd+M : pas de Dock ici, c'est le bureau Linux qui réduit. macOS ne réduit donc rien : une fenêtre
 * réduite quitterait la liste des fenêtres visibles avant que le pont ne soit prévenu. */
static struct { uint32_t id; double date; } reduite;
static void reduire(id w, SEL s, id x) { reduite.id = (uint32_t)M0(long, w, "windowNumber"); reduite.date = ms(); }
static void relever(void *x)
{
    if (auxiliaire) { releve_en_cours = 0; return; }
    void *pool = objc_autoreleasePoolPush();
    id app = M0(id, objc_getClass("NSApplication"), "sharedApplication"), ws = M0(id, app, "windows");
    struct info t[MAX_FEN];
    int k = 0;
    long n = M0(long, ws, "count");
    for (long i = 0; i < n && k < MAX_FEN; i++) {
        id w = M1(id, ws, "objectAtIndex:", long, i);
        long num = M0(long, w, "windowNumber");
        B mini = M0(B, w, "isMiniaturized");
        if (num <= 0 || (!M0(B, w, "isVisible") && !mini)) continue;
        struct info *f = &t[k++];
        memset(f, 0, sizeof *f);
        f->id = (uint32_t)num;
        unsigned long style = M0(unsigned long, w, "styleMask");
        f->niveau = M0(long, w, "level");
        f->titree = (style & 1) != 0; f->fermable = (style & 2) != 0;
        if (style & 8) f->etat |= F_REDIM;
        if (style & (1 << 14)) f->etat |= F_PLEIN;
        if (M0(B, w, "isKeyWindow")) f->etat |= F_CLE;
        if (f->id == reduite.id && ms() - reduite.date < 700) f->etat |= F_REDUITE; /* le temps d'au moins un relevé */
        if (mini) M1(void, w, "deminiaturize:", id, 0); /* réduite par un autre chemin */
        id p = M0(id, w, "sheetParent");
        if (!p) p = M0(id, w, "parentWindow");
        if (p) f->parent = (uint32_t)M0(long, p, "windowNumber");
        if (M0(id, w, "sheetParent")) { f->titree = 0; f->etat |= F_FEUILLE; } /* posée sur sa fenêtre */
        CGRect c = cadre(w);
        /* toujours entière dans l'écran invisible : ce qui dépasse ne serait pas capturé */
        if (f->titree && !(f->etat & F_PLEIN) && !M0(unsigned long, objc_getClass("NSEvent"), "pressedMouseButtons")) {
            CGRect e = CGDisplayBounds(CGMainDisplayID());
            double x = c.origin.x, haut = e.size.height - c.origin.y - c.size.height;
            if (x + c.size.width > e.size.width) x = e.size.width - c.size.width;
            if (x < 0) x = 0;
            if (haut + c.size.height > e.size.height) haut = e.size.height - c.size.height;
            if (haut < 30) haut = 30;
            CGPoint o = {x, e.size.height - haut - c.size.height};
            if (o.x - c.origin.x > 1 || c.origin.x - o.x > 1 || o.y - c.origin.y > 1 || c.origin.y - o.y > 1)
                ((void (*)(id, SEL, CGPoint))objc_msgSend)(w, sel_registerName("setFrameOrigin:"), o);
        }
        CGSize mi = M0(CGSize, w, "minSize"), ma = M0(CGSize, w, "maxSize");
        f->minw = borne(mi.width); f->minh = borne(mi.height); f->maxw = borne(ma.width); f->maxh = borne(ma.height);
        if (!(style & 8)) { f->minw = f->maxw = (int)c.size.width; f->minh = f->maxh = (int)c.size.height; }
        const char *s = M0(const char *, M0(id, w, "title"), "UTF8String");
        if (s) strlcpy(f->titre, s, sizeof f->titre);
    }
    proposer_ouverture(app, k);
    uint32_t act = M0(B, app, "isActive") != 0, cur = act ? forme_curseur() : CUR_FLECHE;
    static double presse_date;
    double maintenant = ms();
    if ((act || presse_vu < 0) && maintenant - presse_date > 150) { presse_date = maintenant; presse_copier(); }
    pthread_mutex_lock(&verrou);
    memcpy(infos, t, sizeof(struct info) * (size_t)k);
    n_infos = k; a_actif = act; a_curseur = cur;
    pthread_mutex_unlock(&verrou);
    releve_en_cours = 0;
    objc_autoreleasePoolPop(pool);
}

static id fenetre(uint32_t n) { return M1(id, M0(id, objc_getClass("NSApplication"), "sharedApplication"), "windowWithWindowNumber:", long, (long)n); }

/* ---------------- presse-papiers ---------------- */

#define MARQUE "org.openmac.linux"      /* contenu venu de Linux : à ne pas lui renvoyer */
static const char *const types_pb[] = {"public.utf8-plain-text", "public.html", "public.rtf", "public.png"};
static long presse_vu = -1;
static id chaine(const char *c) { return M1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, c); }
static id presse_papiers(void) { return M0(id, objc_getClass("NSPasteboard"), "generalPasteboard"); }

static void presse_coller(uint32_t n) /* Linux -> macOS */
{
    id pb = presse_papiers();
    int vide = 1;
    for (int i = 0; i < 4; i++) {
        char c[200];
        snprintf(c, sizeof c, DOSSIER "/linux-%u.%c", n, PRESSE_LETTRES[i]);
        id d = M1(id, objc_getClass("NSData"), "dataWithContentsOfFile:", id, chaine(c));
        unlink(c);
        if (!d) continue;
        if (vide) M0(long, pb, "clearContents");
        vide = 0;
        ((B (*)(id, SEL, id, id))objc_msgSend)(pb, sel_registerName("setData:forType:"), d, chaine(types_pb[i]));
    }
    if (!vide) ((B (*)(id, SEL, id, id))objc_msgSend)(pb, sel_registerName("setString:forType:"), chaine("1"), chaine(MARQUE));
    presse_vu = M0(long, pb, "changeCount");
}

static void presse_copier(void) /* macOS -> Linux ; seulement l'application de devant */
{
    id pb = presse_papiers();
    long n = M0(long, pb, "changeCount");
    if (n == presse_vu) return;
    int premier = presse_vu < 0;
    presse_vu = n;
    if (premier) return; /* contenu d'avant le lancement */
    id types = M0(id, pb, "types");
    if (!types || M1(B, types, "containsObject:", id, chaine(MARQUE))) return;
    int ecrit = 0;
    for (int i = 0; i < 4; i++) {
        id d = 0;
        if (M1(B, types, "containsObject:", id, chaine(types_pb[i]))) d = M1(id, pb, "dataForType:", id, chaine(types_pb[i]));
        else if (i == 3 && M1(B, types, "containsObject:", id, chaine("public.tiff"))) {
            id t = M1(id, pb, "dataForType:", id, chaine("public.tiff")), r = t ? M1(id, objc_getClass("NSBitmapImageRep"), "imageRepWithData:", id, t) : 0;
            if (r) d = ((id (*)(id, SEL, unsigned long, id))objc_msgSend)(r, sel_registerName("representationUsingType:properties:"), 4, M0(id, objc_getClass("NSDictionary"), "dictionary"));
        }
        if (!d || !M0(unsigned long, d, "length") || M0(unsigned long, d, "length") > PRESSE_MAX) continue;
        char c[200];
        snprintf(c, sizeof c, DOSSIER "/mac-%u.%c", (uint32_t)n, PRESSE_LETTRES[i]);
        if (((B (*)(id, SEL, id, B))objc_msgSend)(d, sel_registerName("writeToFile:atomically:"), chaine(c), 0)) ecrit = 1;
    }
    if (ecrit) __atomic_store_n(&P->presse, (uint32_t)n, __ATOMIC_RELEASE);
}

static void executer(void *x)
{
    struct cmd c = *(struct cmd *)x;
    free(x);
    void *pool = objc_autoreleasePoolPush();
    id app = M0(id, objc_getClass("NSApplication"), "sharedApplication"), w = c.id ? fenetre(c.id) : 0;
    switch (c.op) {
    case C_ACTIVER:
        if (!M0(B, app, "isActive")) M1(void, app, "activateIgnoringOtherApps:", B, 1);
        if (w && !M0(id, w, "attachedSheet") && !M0(id, app, "modalWindow")) M1(void, w, "makeKeyAndOrderFront:", id, 0);
        break;
    case C_DEVANT:
        if (w) M0(void, w, "orderFrontRegardless");
        break;
    case C_TAILLE:
        if (w && c.a > 0 && c.b > 0) {
            /* coin supérieur gauche fixe, fenêtre entière à l'écran sous la barre des menus */
            CGRect f = cadre(w), e = CGDisplayBounds(CGMainDisplayID());
            CGSize mi = M0(CGSize, w, "minSize"), ma = M0(CGSize, w, "maxSize");
            double nw = c.a, nh = c.b, haut = e.size.height - f.origin.y - f.size.height;
            if (nw < mi.width) nw = mi.width;
            if (nh < mi.height) nh = mi.height;
            if (nw > ma.width) nw = ma.width;
            if (nh > ma.height) nh = ma.height;
            if (haut + nh > e.size.height) haut = e.size.height - nh;
            if (haut < 30) haut = 30;
            if (f.origin.x + nw > e.size.width) f.origin.x = e.size.width - nw;
            if (f.origin.x < 0) f.origin.x = 0;
            CGRect g = {{f.origin.x, e.size.height - haut - nh}, {nw, nh}};
            ((void (*)(id, SEL, CGRect, B))objc_msgSend)(w, sel_registerName("setFrame:display:"), g, 1);
        }
        break;
    case C_FERMER:
        if (!w) break;
        /* sans bouton de fermeture (choix de projet de GarageBand) : on quitte ; boîte modale : y répondre d'abord */
        if (M0(unsigned long, w, "styleMask") & 2) M1(void, w, "performClose:", id, 0);
        else if (!M0(id, app, "modalWindow")) M1(void, app, "terminate:", id, 0);
        break;
    case C_PRESSE:
        presse_coller((uint32_t)c.a);
        break;
    case C_QUITTER:
        M1(void, app, "terminate:", id, 0);
        break;
    }
    objc_autoreleasePoolPop(pool);
}

static void chemin_px(char *b, size_t n, uint32_t id, uint32_t gen) { snprintf(b, n, DOSSIER "/%d-%u-%u.px", getpid(), id, gen); }

static struct img *image(uint32_t id)
{
    struct img *libre = 0;
    for (int i = 0; i < MAX_FEN; i++) {
        if (imgs[i].id == id) return &imgs[i];
        if (!imgs[i].id && !libre) libre = &imgs[i];
    }
    if (libre) { memset(libre, 0, sizeof *libre); libre->id = id; }
    return libre;
}

static void oublier_px(struct img *m)
{
    char c[200];
    if (!m->px) return;
    munmap(m->px, m->taille * 3);
    chemin_px(c, sizeof c, m->id, m->gen);
    unlink(c);
    m->px = 0;
}

static void capture(struct img *m, int l) /* l : largeur de la fenêtre, en points */
{
    CFArrayRef im = capturer(cid(), &m->id, 1, (1 << 11) | (1 << 8));
    m->date = ms();
    if (!im) return;
    if (CFArrayGetCount(im)) {
        CGImageRef g = (CGImageRef)CFArrayGetValueAtIndex(im, 0);
        uint32_t w = (uint32_t)CGImageGetWidth(g), h = (uint32_t)CGImageGetHeight(g), rb = (uint32_t)CGImageGetBytesPerRow(g), pas = w * 4;
        CFDataRef d = CGImageGetBitsPerPixel(g) == 32 ? CGDataProviderCopyData(CGImageGetDataProvider(g)) : 0;
        if (d && w && h && (size_t)CFDataGetLength(d) >= (size_t)rb * (h - 1) + pas) {
            const uint8_t *s = CFDataGetBytePtr(d);
            m->ech = retina && (int)w * 2 > l * 3 ? 2 : 1; /* une application sans images Retina reste à 1 */
            if (!m->px || m->w != w || m->h != h) {
                oublier_px(m);
                m->gen++; m->w = w; m->h = h; m->pas = pas; m->taille = (size_t)pas * h; m->tampon = 2; m->seq++; m->vue = 0;
                char c[200];
                chemin_px(c, sizeof c, m->id, m->gen);
                int fd = open(c, O_RDWR | O_CREAT | O_TRUNC, 0600);
                if (fd >= 0) {
                    if (!ftruncate(fd, (off_t)(m->taille * 3))) m->px = mmap(0, m->taille * 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                    if (m->px == MAP_FAILED) m->px = 0;
                    close(fd);
                }
            }
            if (m->px) {
                int pareil = m->vue != 0;
                const uint8_t *o = m->px + m->taille * m->tampon;
                for (uint32_t y = 0; pareil && y < h; y++) pareil = !memcmp(o + (size_t)y * pas, s + (size_t)y * rb, pas);
                if (!pareil) {
                    uint32_t t = (m->tampon + 1) % 3;
                    for (uint32_t y = 0; y < h; y++) memcpy(m->px + m->taille * t + (size_t)y * pas, s + (size_t)y * rb, pas);
                    __sync_synchronize();
                    m->tampon = t; m->seq++; m->vue = 1;
                }
            }
        }
        if (d) CFRelease(d);
    }
    CFRelease(im);
}

static void publier(void)
{
    struct fen t[MAX_FEN];
    int k = 0, moi = getpid();
    CFArrayRef l = lister(1, 0);
    if (!l) return;
    struct info inf[MAX_FEN];
    pthread_mutex_lock(&verrou);
    int ni = n_infos;
    memcpy(inf, infos, sizeof(struct info) * (size_t)ni);
    uint32_t act = a_actif, cur = a_curseur;
    pthread_mutex_unlock(&verrou);
    for (int i = 0; i < MAX_FEN; i++) imgs[i].garde = 0;
    if (act && pointeur_visible && pointeur_cacher && pointeur_visible()) pointeur_cacher(CGMainDisplayID()); /* un menu qui s'ouvre le remontre */
    double t0 = ms();
    for (CFIndex q = 0; q < CFArrayGetCount(l) && k < MAX_FEN; q++) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(l, q), b = CFDictionaryGetValue(d, CFSTR("kCGWindowBounds"));
        if ((int)num(d, CFSTR("kCGWindowOwnerPID")) != moi) continue;
        int w = (int)num(b, CFSTR("Width")), h = (int)num(b, CFSTR("Height")), niv = (int)num(d, CFSTR("kCGWindowLayer"));
        if (w < 4 || h < 4 || num(d, CFSTR("kCGWindowAlpha")) < .02) continue;
        uint32_t id = (uint32_t)num(d, CFSTR("kCGWindowNumber"));
        struct info *f = 0;
        for (int i = 0; i < ni; i++) if (inf[i].id == id) f = &inf[i];
        if (!f && niv < 100) continue; /* pas encore décrite par AppKit */
        struct img *m = image(id);
        if (!m) continue;
        /* Fenêtre sans titre ni bouton de fermeture (écran de démarrage de GarageBand) passée entièrement derrière une
         * autre de la même application : invisible sur un Mac, on ne la montre plus. */
        if (f && f->titree && !f->titre[0] && !f->fermable && !(f->etat & (F_REDIM | F_CLE)) && !m->cachee) {
            int x = (int)num(b, CFSTR("X")), y = (int)num(b, CFSTR("Y"));
            for (int i = 0; i < k; i++)
                if (t[i].genre == G_FENETRE && t[i].x <= x && t[i].y <= y && t[i].x + t[i].w >= x + w && t[i].y + t[i].h >= y + h) m->cachee = 1;
        }
        if (m->cachee) { m->garde = 1; continue; }
        struct fen *o = &t[k];
        memset(o, 0, sizeof *o);
        o->id = id; o->x = (int)num(b, CFSTR("X")); o->y = (int)num(b, CFSTR("Y")); o->w = w; o->h = h;
        o->genre = f && f->titree && niv < 100 ? G_FENETRE : G_POPUP;
        if (niv >= 100 && niv < 200) o->etat |= F_MENU;
        if (f) {
            o->parent = f->parent; o->etat |= f->etat;
            o->minw = f->minw; o->minh = f->minh; o->maxw = f->maxw; o->maxh = f->maxh;
            memcpy(o->titre, f->titre, sizeof o->titre);
        }
        m->garde = 1;
        /* fenêtre active et menus : à chaque changement de l'écran ; les autres moins souvent */
        if (!m->px || m->w != (uint32_t)w * m->ech || m->h != (uint32_t)h * m->ech || (act && (o->etat & (F_CLE | F_MENU))) || o->genre == G_POPUP || t0 - m->date > 150) capture(m, w);
        o->gen = m->gen; o->pw = m->w; o->ph = m->h; o->pas = m->pas; o->tampon = m->tampon; o->ech = m->ech ? m->ech : 1; o->seq = m->px ? m->seq : 0;
        k++;
    }
    CFRelease(l);
    __atomic_add_fetch(&P->tour, 1, __ATOMIC_SEQ_CST);
    memcpy(P->f, t, sizeof(struct fen) * (size_t)k);
    P->n = (uint32_t)k; P->actif = act; P->curseur = cur;
    __atomic_add_fetch(&P->tour, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < MAX_FEN; i++) if (imgs[i].id && !imgs[i].garde) { oublier_px(&imgs[i]); imgs[i].id = 0; imgs[i].cachee = 0; }
}

static void *service(void *x)
{
    uint32_t vue = 0;
    double derniere = 0, releve = 0;
    for (;;) {
        double t = ms();
        int ordre = 0;
        while (P->cmd_lu != __atomic_load_n(&P->cmd_ecrit, __ATOMIC_ACQUIRE)) {
            struct cmd *c = malloc(sizeof *c);
            *c = P->cmds[P->cmd_lu % MAX_CMD];
            __atomic_add_fetch(&P->cmd_lu, 1, __ATOMIC_RELEASE);
            dispatch_async_f(principale, c, executer);
            ordre = 1;
        }
        uint32_t d = __atomic_load_n(&P->demande, __ATOMIC_ACQUIRE);
        if (ordre || d != vue || t - derniere > 250) {
            if (!releve_en_cours && t - releve > 12) { releve_en_cours = 1; releve = t; dispatch_async_f(principale, 0, relever); }
            vue = d; derniere = t;
            void *pool = objc_autoreleasePoolPush();
            publier();
            objc_autoreleasePoolPop(pool);
        } else usleep(3000);
    }
    return 0;
}

static void partir(void)
{
    char c[200];
    if (P) P->magic = 0;
    for (int i = 0; i < MAX_FEN; i++) if (imgs[i].id) oublier_px(&imgs[i]);
    snprintf(c, sizeof c, DOSSIER "/%d.%s", getpid(), auxiliaire ? "aux" : "app");
    unlink(c);
}

/* appelé quand la boucle principale tourne : l'application est prête */
/* Au-delà d'environ 3800 pixels de large, macOS choisit de lui-même le mode « Retina » : tout serait dessiné deux fois trop
 * grand. On lui demande le même mode à l'échelle 1, pour la durée de la session ; ou à l'échelle 2 si c'est voulu. */
extern CFArrayRef CGDisplayCopyAllDisplayModes(CGDirectDisplayID, CFDictionaryRef); extern CFTypeRef CGDisplayCopyDisplayMode(CGDirectDisplayID);
extern size_t CGDisplayModeGetWidth(CFTypeRef), CGDisplayModeGetPixelWidth(CFTypeRef), CGDisplayModeGetPixelHeight(CFTypeRef);
extern int CGBeginDisplayConfiguration(void **), CGConfigureDisplayWithDisplayMode(void *, CGDirectDisplayID, CFTypeRef, CFDictionaryRef),
    CGCompleteDisplayConfiguration(void *, uint32_t);
extern const CFStringRef kCGDisplayShowDuplicateLowResolutionModes; extern const CFTypeRef kCFBooleanTrue;
static void regler_echelle(void)
{
    CGDirectDisplayID d = CGMainDisplayID();
    CFTypeRef m = CGDisplayCopyDisplayMode(d);
    if (!m) return;
    size_t l = CGDisplayModeGetPixelWidth(m), h = CGDisplayModeGetPixelHeight(m);
    size_t voulu = l; /* en points */
    if (retina) { l = retina; h = retina_h; voulu = l / 2; }
    if (CGDisplayModeGetWidth(m) != voulu || CGDisplayModeGetPixelWidth(m) != l || CGDisplayModeGetPixelHeight(m) != h) {
        const void *c = kCGDisplayShowDuplicateLowResolutionModes, *v = kCFBooleanTrue;
        CFDictionaryRef o = CFDictionaryCreate(NULL, &c, &v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFArrayRef t = CGDisplayCopyAllDisplayModes(d, o);
        for (CFIndex i = 0; t && i < CFArrayGetCount(t); i++) {
            CFTypeRef x = CFArrayGetValueAtIndex(t, i);
            void *conf;
            if (CGDisplayModeGetWidth(x) != voulu || CGDisplayModeGetPixelWidth(x) != l || CGDisplayModeGetPixelHeight(x) != h) continue;
            int r = CGBeginDisplayConfiguration(&conf);
            if (!r && !(r = CGConfigureDisplayWithDisplayMode(conf, d, x, NULL))) r = CGCompleteDisplayConfiguration(conf, 1); /* 1 : la session */
            fprintf(stderr, "fenetres : écran %zux%zu mis à l'échelle %d (%d)\n", l, h, retina ? 2 : 1, r);
            break;
        }
        if (t) CFRelease(t);
        CFRelease(o);
    }
    CFRelease(m);
}

/* La barre des menus est découpée dans l'écran de macOS, où WindowServer dessine son pointeur : il doublerait celui de
 * Linux, avec un léger retard. On le cache, même quand l'application n'est pas devant. La forme voulue (texte, main…)
 * reste connue : forme_curseur. */
static void cacher_pointeur(void)
{
    int (*propriete)(int, int, CFStringRef, CFTypeRef) = dlsym(RTLD_DEFAULT, "CGSSetConnectionProperty");
    if (propriete) propriete(cid(), cid(), CFSTR("SetsCursorInBackground"), kCFBooleanTrue);
    pointeur_cacher = dlsym(RTLD_DEFAULT, "CGDisplayHideCursor");
    pointeur_visible = dlsym(RTLD_DEFAULT, "CGCursorIsVisible");
    if (pointeur_cacher) pointeur_cacher(CGMainDisplayID());
}

static void commencer(void *x)
{
    void *pool = objc_autoreleasePoolPush();
    char c[200], tmp[220];
    snprintf(c, sizeof c, DOSSIER "/%d.%s", getpid(), auxiliaire ? "aux" : "app");
    snprintf(tmp, sizeof tmp, "%s.tmp", c);
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, sizeof(struct partage))) { fprintf(stderr, "fenetres : %s inutilisable\n", tmp); return; }
    P = mmap(0, sizeof(struct partage), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (P == MAP_FAILED) { P = 0; return; }
    P->version = PARTAGE_VERSION; P->pid = (uint32_t)getpid();
    id ra = M0(id, objc_getClass("NSRunningApplication"), "currentApplication"), nom = M0(id, ra, "localizedName"), bi = M0(id, ra, "bundleIdentifier");
    if (nom) strlcpy(P->nom, M0(const char *, nom, "UTF8String"), sizeof P->nom);
    if (bi) strlcpy(P->ident, M0(const char *, bi, "UTF8String"), sizeof P->ident);
    void *(*methode)(id, SEL) = dlsym(RTLD_DEFAULT, "class_getInstanceMethod"), *(*poser)(void *, void *) = dlsym(RTLD_DEFAULT, "method_setImplementation");
    void *mini = methode && poser && !auxiliaire ? methode(objc_getClass("NSWindow"), sel_registerName("miniaturize:")) : 0;
    if (mini) poser(mini, (void *)reduire);
    P->magic = PARTAGE_MAGIC;
    rename(tmp, c);
    atexit(partir);
    if (!auxiliaire) regler_echelle();
    if (!auxiliaire) cacher_pointeur();
    relever(0);
    pthread_t t;
    pthread_create(&t, 0, service, 0);
    pthread_detach(t);
    objc_autoreleasePoolPop(pool);
}

__attribute__((constructor)) static void debut(void)
{
    const char *e = getenv("OPENMAC_RETINA");
    if (!e || sscanf(e, "%ux%u", &retina, &retina_h) != 2) retina = 0;
    auxiliaire = getenv("OPENMAC_AUXILIAIRE") != 0;
    unsetenv("DYLD_INSERT_LIBRARIES"); /* pas dans les programmes que lancera l'application */
    if (access(DOSSIER, W_OK)) return;
    cid = dlsym(RTLD_DEFAULT, "SLSMainConnectionID");
    capturer = dlsym(RTLD_DEFAULT, "SLSHWCaptureWindowList");
    lister = dlsym(RTLD_DEFAULT, "SLWindowListCopyWindowInfo");
    principale = dlsym(RTLD_DEFAULT, "_dispatch_main_q");
    if (!cid || !capturer || !lister || !principale || !objc_getClass("NSApplication")) return;
    dispatch_async_f(principale, 0, commencer);
}
