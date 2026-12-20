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
static id tire_presse(void) { return M1(id, objc_getClass("NSPasteboard"), "pasteboardWithName:", id, chaine("Apple CFPasteboard drag")); }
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

static int ecrire_types(id pb, const char *pre) /* texte, HTML, RTF, image : un fichier par type */
{
    id types = M0(id, pb, "types");
    if (!types) return 0;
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
        snprintf(c, sizeof c, DOSSIER "/%s.%c", pre, PRESSE_LETTRES[i]);
        if (((B (*)(id, SEL, id, B))objc_msgSend)(d, sel_registerName("writeToFile:atomically:"), chaine(c), 0)) ecrit = 1;
    }
    return ecrit;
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
    char pre[40];
    snprintf(pre, sizeof pre, "mac-%u", (uint32_t)n);
    int ecrit = ecrire_types(pb, pre);
    if (ecrit) __atomic_store_n(&P->presse, (uint32_t)n, __ATOMIC_RELEASE);
}

/* ---------------- glisser-déposer de Linux vers macOS ----------------
 * Un vrai glissement macOS, dont la source est ici : une petite fenêtre transparente posée sous le pointeur reçoit l'appui
 * que le pont envoie, et commence le glissement. macOS choisit ensuite lui-même la vue visée, comme pour le Finder. */

extern size_t strnlen(const char *, size_t);
static id gl_fen, gl_vue, gl_objets;
/* Prête seulement quand macOS l'affiche, au bon endroit (publier) : l'appui envoyé trop tôt irait à l'application. */
static volatile int gl_attend, gl_x, gl_y, acc_attend, acc_x, acc_y;
static volatile uint32_t gl_id;         /* numéro de cette fenêtre : jamais montrée */
static volatile double gl_jusqua;       /* jusque-là, ne pas montrer l'image du glissement (niveau 500) : elle couvrirait la vue visée */
static void gl_dire(uint32_t etat) { P->glisse_etat = etat; __atomic_store_n(&P->glisse_vu, P->glisse, __ATOMIC_RELEASE); }
static void gl_cacher(void) { if (gl_fen) { M1(void, gl_fen, "setIgnoresMouseEvents:", B, 1); M1(void, gl_fen, "orderOut:", id, 0); } }
static void gl_lacher(void) { if (gl_objets) M0(void, gl_objets, "release"); gl_objets = 0; }

static void gl_appui(id v, SEL s, id ev)
{
    if (!gl_objets) return;
    gl_jusqua = ms() + 3600e3;
    id se = ((id (*)(id, SEL, id, id, id))objc_msgSend)(v, sel_registerName("beginDraggingSessionWithItems:event:source:"), gl_objets, ev, v);
    if (se) M1(void, se, "setAnimatesToStartingPositionsOnCancelOrFail:", B, 0);
    M1(void, gl_fen, "setIgnoresMouseEvents:", B, 1); /* sinon elle masquerait la vue visée */
    if (!se) gl_jusqua = 0;
    gl_dire(se ? GL_PARTI : GL_FINI);
}
static B gl_oui(id v, SEL s, id x) { return 1; }
static unsigned long gl_operations(id v, SEL s, id se, long contexte) { return 1 | 2 | 4; } /* copier, lier, au choix ; jamais déplacer ni effacer l'original */
static void gl_fin(id v, SEL s, id se, CGPoint p, unsigned long op)
{
    P->glisse_op = (uint32_t)op;
    gl_jusqua = ms() + 1500;
    gl_cacher(); gl_lacher();
    gl_dire(GL_FINI);
}

static id panneau(id vue, CGRect r, long niveau) /* transparent, sans bord, n'active pas l'application (1 << 7) */
{
    id f = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long, B))objc_msgSend)(M0(id, objc_getClass("NSPanel"), "alloc"),
        sel_registerName("initWithContentRect:styleMask:backing:defer:"), r, 1 << 7, 2, 0);
    if (!f) return 0;
    M1(void, f, "setReleasedWhenClosed:", B, 0);
    M1(void, f, "setOpaque:", B, 0);
    M1(void, f, "setHasShadow:", B, 0);
    M1(void, f, "setHidesOnDeactivate:", B, 0);
    M1(void, f, "setExcludedFromWindowsMenu:", B, 1);
    M1(void, f, "setBackgroundColor:", id, M0(id, objc_getClass("NSColor"), "clearColor"));
    M1(void, f, "setContentView:", id, vue);
    M1(void, f, "setLevel:", long, niveau);
    return f;
}

/* La vue visée demande d'où vient le glissement : « de cette application » lui ferait croire à un déplacement interne
 * (Aperçu insérait la dernière page glissée au lieu du fichier déposé). Nous répondons « d'ailleurs ». */
static id (*gl_source_avant)(id, SEL);
static id gl_source(id o, SEL s) { id r = gl_source_avant(o, s); return r && r == gl_vue ? 0 : r; }
static void gl_anonyme(void)
{
    int (*liste)(id *, int) = dlsym(RTLD_DEFAULT, "objc_getClassList");
    void *(*propres)(id, unsigned *) = dlsym(RTLD_DEFAULT, "class_copyMethodList"), *(*nom)(void *) = dlsym(RTLD_DEFAULT, "method_getName"),
        *(*poser)(void *, void *) = dlsym(RTLD_DEFAULT, "method_setImplementation");
    if (!liste || !propres || !nom || !poser) return;
    int n = liste(0, 0), faites = 0;
    id *k = malloc(sizeof *k * (size_t)(n + 100));
    n = liste(k, n + 100);
    SEL a = sel_registerName("draggingSource"), b = sel_registerName("draggingSequenceNumber");
    for (int i = 0; i < n && !faites; i++) {
        unsigned m = 0;
        void **l = propres(k[i], &m), *s = 0;
        int info = 0;
        for (unsigned j = 0; j < m; j++) { SEL x = nom(l[j]); if (x == a) s = l[j]; if (x == b) info = 1; }
        if (s && info) { /* la classe d'AppKit qui décrit un glissement reçu */
            gl_source_avant = (id (*)(id, SEL))poser(s, (void *)gl_source); faites = 1;
        }
        free(l);
    }
    free(k);
}

static int gl_fenetre(void)
{
    if (gl_fen) return 1;
    gl_anonyme();
    id (*creer)(id, const char *, size_t) = dlsym(RTLD_DEFAULT, "objc_allocateClassPair");
    void (*declarer)(id) = dlsym(RTLD_DEFAULT, "objc_registerClassPair");
    B (*methode)(id, SEL, void *, const char *) = dlsym(RTLD_DEFAULT, "class_addMethod");
    if (!creer || !declarer || !methode) return 0;
    id k = creer(objc_getClass("NSView"), "OpenmacGlisse", 0);
    if (!k) return 0;
    methode(k, sel_registerName("mouseDown:"), (void *)gl_appui, "v@:@");
    methode(k, sel_registerName("acceptsFirstMouse:"), (void *)gl_oui, "c@:@");
    methode(k, sel_registerName("draggingSession:sourceOperationMaskForDraggingContext:"), (void *)gl_operations, "Q@:@q");
    methode(k, sel_registerName("draggingSession:endedAtPoint:operation:"), (void *)gl_fin, "v@:@{CGPoint=dd}Q");
    declarer(k);
    CGRect r = {{0, 0}, {8, 8}};
    gl_vue = ((id (*)(id, SEL, CGRect))objc_msgSend)(M0(id, k, "alloc"), sel_registerName("initWithFrame:"), r);
    gl_fen = gl_vue ? panneau(gl_vue, r, 1000) : 0;
    if (!gl_fen) return 0;
    gl_id = (uint32_t)M0(long, gl_fen, "windowNumber");
    return 1;
}

static void gl_objet(id ecrivain)
{
    if (!ecrivain) return;
    id o = M1(id, M0(id, objc_getClass("NSDraggingItem"), "alloc"), "initWithPasteboardWriter:", id, ecrivain);
    if (!o) return;
    CGRect r = {{4, 4}, {1, 1}}; /* sans image : Linux montre déjà la sienne */
    ((void (*)(id, SEL, CGRect, id))objc_msgSend)(o, sel_registerName("setDraggingFrame:contents:"), r, 0);
    M1(void, gl_objets, "addObject:", id, o);
    M0(void, o, "release");
}

static void gl_preparer(uint32_t n, int x, int y) /* n = 0 : abandon avant l'appui */
{
    gl_attend = 0; gl_cacher(); gl_lacher();
    if (!n) return;
    gl_objets = M0(id, M0(id, objc_getClass("NSMutableArray"), "alloc"), "init");
    char c[200];
    snprintf(c, sizeof c, DOSSIER "/glisse-%u.l", n);
    id l = M1(id, objc_getClass("NSData"), "dataWithContentsOfFile:", id, chaine(c));
    unlink(c);
    if (l) {
        const char *q = M0(const char *, l, "bytes"), *fin = q + M0(unsigned long, l, "length");
        while (q && q < fin) {
            size_t t = strnlen(q, (size_t)(fin - q));
            if (q + t >= fin) break;
            id s = chaine(q + 1);
            if (s) gl_objet(M1(id, objc_getClass("NSURL"), *q == 'F' ? "fileURLWithPath:" : "URLWithString:", id, s));
            q += t + 1;
        }
    } else {
        id o = M0(id, M0(id, M0(id, objc_getClass("NSPasteboardItem"), "alloc"), "init"), "autorelease");
        int vide = 1;
        for (int i = 0; i < 4; i++) {
            snprintf(c, sizeof c, DOSSIER "/glisse-%u.%c", n, PRESSE_LETTRES[i]);
            id d = M1(id, objc_getClass("NSData"), "dataWithContentsOfFile:", id, chaine(c));
            unlink(c);
            if (d && ((B (*)(id, SEL, id, id))objc_msgSend)(o, sel_registerName("setData:forType:"), d, chaine(types_pb[i]))) vide = 0;
            if (d && i == 3) { /* les vues de texte préfèrent TIFF */
                id im = M1(id, objc_getClass("NSBitmapImageRep"), "imageRepWithData:", id, d), tiff = im ? M0(id, im, "TIFFRepresentation") : 0;
                if (tiff) ((B (*)(id, SEL, id, id))objc_msgSend)(o, sel_registerName("setData:forType:"), tiff, chaine("public.tiff"));
            }
        }
        if (!vide) gl_objet(o);
    }
    /* Aperçu accroche les pages qu'on en sort à l'objet presse-papiers du glissement, qui sert encore au suivant : il les
     * insérerait à la place du fichier déposé. */
    void (*decrocher)(id) = dlsym(RTLD_DEFAULT, "objc_removeAssociatedObjects");
    if (decrocher && !strcmp(P->ident, "com.apple.Preview")) decrocher(tire_presse());
    P->glisse_op = 0;
    if (!M0(long, gl_objets, "count") || !gl_fenetre()) { gl_lacher(); gl_dire(GL_FINI); return; }
    CGPoint o = {x - 4, CGDisplayBounds(CGMainDisplayID()).size.height - y - 4};
    M1(void, gl_fen, "setFrameOrigin:", CGPoint, o);
    M1(void, gl_fen, "setIgnoresMouseEvents:", B, 0); /* explicitement : reçoit les clics bien que transparente */
    gl_x = x; gl_y = y; gl_attend = 1;
    M0(void, gl_fen, "orderFrontRegardless");
}

/* ---------------- glisser-déposer de macOS vers Linux ----------------
 * macOS montre l'image d'un glissement dans une fenêtre de niveau 500 : c'est à elle qu'on reconnaît qu'un glissement a
 * commencé, quelle que soit la façon dont l'application s'y prend (suivre_tirage, fil de service). */

#define PROMESSES "/Users/mac/Library/Caches/org.openmac.glisse"
static id texte_de(id o, const char *type) { return M1(id, o, "stringForType:", id, chaine(type)); }
extern int fputc(int, FILE *);
static void noter(FILE *f, char lettre, id s) { const char *c = s ? M0(const char *, s, "UTF8String") : 0; if (c) { fputc(lettre, f); fputs(c, f); fputc(0, f); } }
static void noter_url(FILE *f, id u)
{
    if (!u) return;
    if (!M0(B, u, "isFileURL")) { noter(f, 'U', M0(id, u, "absoluteString")); return; }
    id p = M0(id, u, "filePathURL"); /* « file:///.file/id=… » -> chemin */
    noter(f, 'F', M0(id, p ? p : u, "path"));
}

static void tirer(void *x)
{
    uint32_t n = (uint32_t)(uintptr_t)x;
    void *pool = objc_autoreleasePoolPush();
    /* jamais pasteboardItems ici : dans l'application d'où part le glissement, Aperçu ne sait plus déplacer ses pages */
    id pb = tire_presse(), t = M0(id, pb, "types"), U = objc_getClass("NSURL"), v;
    char pre[60], c[200];
    snprintf(pre, sizeof pre, "tire-%d-%u", getpid(), n);
    snprintf(c, sizeof c, DOSSIER "/%s.l", pre);
    FILE *f = t ? fopen(c, "w") : 0;
#define A_TYPE(x) M1(B, t, "containsObject:", id, chaine(x))
    if (f) {
        if (A_TYPE("NSFilenamesPboardType") && (v = M1(id, pb, "propertyListForType:", id, chaine("NSFilenamesPboardType"))) && M1(B, v, "isKindOfClass:", id, objc_getClass("NSArray")))
            for (long i = 0; i < M0(long, v, "count"); i++) noter(f, 'F', M1(id, v, "objectAtIndex:", long, i));
        else if (A_TYPE("public.file-url") && (v = texte_de(pb, "public.file-url"))) noter_url(f, M1(id, U, "URLWithString:", id, v));
        else if (A_TYPE("com.apple.pasteboard.promised-file-content-type") || A_TYPE("com.apple.pasteboard.promised-file-url")) noter(f, 'P', chaine(""));
        else if (A_TYPE("public.url") && (v = texte_de(pb, "public.url"))) noter_url(f, M1(id, U, "URLWithString:", id, v));
    }
    if (f) fclose(f);
    ecrire_types(pb, pre);
    __atomic_store_n(&P->tire, n, __ATOMIC_RELEASE);
    objc_autoreleasePoolPop(pool);
}

/* fichiers promis : l'application les écrit maintenant, dans un dossier vu de Linux */
static volatile int promis;
static uint32_t promis_n;
static double promis_fin;
static id promis_dossier;
static void promesses_finies(void *x)
{
    if (promis > 0 && ms() < promis_fin) { dispatch_after_f(dispatch_time(0, 50000000), principale, 0, promesses_finies); return; }
    void *pool = objc_autoreleasePoolPush();
    char c[200];
    snprintf(c, sizeof c, DOSSIER "/tire-%d-%u.q", getpid(), promis_n);
    FILE *f = fopen(c, "w");
    id l = ((id (*)(id, SEL, id, void *))objc_msgSend)(M0(id, objc_getClass("NSFileManager"), "defaultManager"), sel_registerName("contentsOfDirectoryAtPath:error:"), promis_dossier, 0);
    for (long i = 0; f && l && i < M0(long, l, "count"); i++) noter(f, 'F', M1(id, promis_dossier, "stringByAppendingPathComponent:", id, M1(id, l, "objectAtIndex:", long, i)));
    if (f) fclose(f);
    M0(void, promis_dossier, "release"); promis_dossier = 0;
    __atomic_store_n(&P->tire_servi, promis_n, __ATOMIC_RELEASE);
    objc_autoreleasePoolPop(pool);
}
static void tenir_promesses(uint32_t n)
{
    char c[300];
    if (promis_dossier) return;
    snprintf(c, sizeof c, PROMESSES "/%d-%u-%ld", getpid(), n, (long)time(0));
    promis_dossier = M0(id, chaine(c), "retain"); promis_n = n; promis = 0; promis_fin = ms() + 30000;
    ((B (*)(id, SEL, id, B, id, void *))objc_msgSend)(M0(id, objc_getClass("NSFileManager"), "defaultManager"),
        sel_registerName("createDirectoryAtPath:withIntermediateDirectories:attributes:error:"), promis_dossier, 1, 0, 0);
    id k = M1(id, objc_getClass("NSArray"), "arrayWithObject:", id, objc_getClass("NSFilePromiseReceiver")), vide = M0(id, objc_getClass("NSDictionary"), "dictionary");
    id r = ((id (*)(id, SEL, id, id))objc_msgSend)(tire_presse(), sel_registerName("readObjectsForClasses:options:"), k, vide);
    id file = M0(id, M0(id, M0(id, objc_getClass("NSOperationQueue"), "alloc"), "init"), "autorelease"), u = M1(id, objc_getClass("NSURL"), "fileURLWithPath:", id, promis_dossier);
    void (^recu)(id, id) = ^(id url, id err) {
        if (err) fprintf(stderr, "fenetres : fichier promis non écrit : %s\n", M0(const char *, M0(id, err, "description"), "UTF8String"));
        __sync_fetch_and_sub(&promis, 1);
    };
    for (long i = 0; r && i < M0(long, r, "count"); i++) {
        __sync_fetch_and_add(&promis, 1);
        ((void (*)(id, SEL, id, id, id, void *))objc_msgSend)(M1(id, r, "objectAtIndex:", long, i),
            sel_registerName("receivePromisedFilesAtDestination:options:operationQueue:reader:"), u, vide, file, (void *)recu);
    }
    promesses_finies(0);
}

/* Lâché côté Linux : l'application d'où part le glissement doit apprendre que la copie a eu lieu. Une zone transparente
 * l'accepte donc à la place de Linux. C'est aussi là que se demandent les fichiers promis, comme le ferait le Finder. */
static id acc_fen, acc_vue;
static volatile uint32_t acc_id;
static uint32_t acc_n;
static void acc_cacher(void *x) { if (acc_fen && (uint32_t)(uintptr_t)x == acc_n) M1(void, acc_fen, "orderOut:", id, 0); }
static unsigned long acc_operation(id v, SEL s, id i)
{
    unsigned long m = M0(unsigned long, i, "draggingSourceOperationMask");
    return m & 1 ? 1 : m & 4; /* copier ; jamais déplacer */
}
static B acc_deposer(id v, SEL s, id i)
{
    id t = M0(id, M0(id, i, "draggingPasteboard"), "types");
    if (M1(B, t, "containsObject:", id, chaine("com.apple.pasteboard.promised-file-content-type")) ||
        M1(B, t, "containsObject:", id, chaine("com.apple.pasteboard.promised-file-url"))) tenir_promesses(acc_n);
    return 1;
}
static int acc_creer(void)
{
    CGRect r = {{0, 0}, {40, 40}};
    if (!acc_fen) {
        id (*creer)(id, const char *, size_t) = dlsym(RTLD_DEFAULT, "objc_allocateClassPair");
        void (*declarer)(id) = dlsym(RTLD_DEFAULT, "objc_registerClassPair");
        B (*methode)(id, SEL, void *, const char *) = dlsym(RTLD_DEFAULT, "class_addMethod");
        id k = creer && declarer && methode ? creer(objc_getClass("NSView"), "OpenmacAccueil", 0) : 0;
        if (!k) return 0;
        methode(k, sel_registerName("draggingEntered:"), (void *)acc_operation, "Q@:@");
        methode(k, sel_registerName("draggingUpdated:"), (void *)acc_operation, "Q@:@");
        methode(k, sel_registerName("prepareForDragOperation:"), (void *)gl_oui, "c@:@");
        methode(k, sel_registerName("performDragOperation:"), (void *)acc_deposer, "c@:@");
        declarer(k);
        acc_vue = ((id (*)(id, SEL, CGRect))objc_msgSend)(M0(id, k, "alloc"), sel_registerName("initWithFrame:"), r);
        acc_fen = panneau(acc_vue, r, 450); /* sous la fenêtre du glissement (500), où macOS cherche la vue visée */
        if (!acc_fen) return 0;
        acc_id = (uint32_t)M0(long, acc_fen, "windowNumber");
    }
    return 1;
}
static void accueillir(uint32_t n, int x, int y)
{
    if (!acc_creer()) return;
    acc_n = n;
    id t = M0(id, tire_presse(), "types");
    M0(void, acc_vue, "unregisterDraggedTypes");
    if (t && M0(long, t, "count")) M1(void, acc_vue, "registerForDraggedTypes:", id, t);
    CGPoint o = {x - 20, CGDisplayBounds(CGMainDisplayID()).size.height - y - 20};
    M1(void, acc_fen, "setFrameOrigin:", CGPoint, o);
    M1(void, acc_fen, "setIgnoresMouseEvents:", B, 0);
    acc_x = x; acc_y = y; acc_attend = 1;
    M0(void, acc_fen, "orderFrontRegardless");
    dispatch_after_f(dispatch_time(0, 3000000000ll), principale, (void *)(uintptr_t)n, acc_cacher);
}

/* Fermer et quitter peuvent poser une question (« Voulez-vous enregistrer ? ») qui attend la réponse sur place : depuis la
 * file principale, nos relevés ne passeraient plus et la question resterait invisible. Par un minuteur, donc ; aussi
 * pendant une boîte modale. */
static void plus_tard(id o, const char *s)
{
    id m[] = {chaine("kCFRunLoopDefaultMode"), chaine("NSModalPanelRunLoopMode")};
    id modes = ((id (*)(id, SEL, id *, unsigned long))objc_msgSend)(objc_getClass("NSArray"), sel_registerName("arrayWithObjects:count:"), m, 2);
    ((void (*)(id, SEL, SEL, id, double, id))objc_msgSend)(o, sel_registerName("performSelector:withObject:afterDelay:inModes:"), sel_registerName(s), 0, 0., modes);
}

static int a_une_fenetre(id app)
{
    id ws = M0(id, app, "windows");
    for (long i = 0; i < M0(long, ws, "count"); i++) {
        id w = M1(id, ws, "objectAtIndex:", long, i);
        if (M0(B, w, "isVisible") && (M0(unsigned long, w, "styleMask") & 1)) return 1;
    }
    return 0;
}

static void executer(void *x)
{
    struct cmd c = *(struct cmd *)x;
    free(x);
    void *pool = objc_autoreleasePoolPush();
    id app = M0(id, objc_getClass("NSApplication"), "sharedApplication"), w = c.id && c.op != C_ACCUEIL ? fenetre(c.id) : 0;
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
        if (M0(unsigned long, w, "styleMask") & 2) plus_tard(w, "performClose:");
        else if (!M0(id, app, "modalWindow")) plus_tard(app, "terminate:");
        break;
    case C_PRESSE:
        presse_coller((uint32_t)c.a);
        break;
    case C_GLISSE:
        gl_preparer(P->glisse, c.a, c.b);
        break;
    case C_ACCUEIL:
        accueillir(c.id, c.a, c.b);
        break;
    case C_QUITTER: /* plus aucune fenêtre, croit le pont : un projet long à charger a pu ouvrir la sienne entre-temps */
        if (a_une_fenetre(app)) break;
        plus_tard(app, "terminate:");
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

/* Début d'un glissement : son image (le rectangle non vide de la fenêtre de niveau 500, parfois grande comme l'écran), puis
 * ses données. La fenêtre elle-même n'est jamais montrée : Linux promène l'image, et elle prendrait la place de la vue visée. */
extern CFTypeRef CGEventCreate(CFTypeRef); extern CGPoint CGEventGetLocation(CFTypeRef);
static uint32_t tire_vue, tire_n; static int tire_fait; static double tire_debut;
static void suivre_tirage(uint32_t id, CFDictionaryRef b)
{
    if (id != tire_vue) { tire_vue = id; tire_fait = 0; tire_debut = ms(); }
    if (tire_fait) return;
    int trouve = 0;
    CFArrayRef im = capturer(cid(), &id, 1, (1 << 11) | (1 << 8));
    if (im && CFArrayGetCount(im)) {
        CGImageRef g = (CGImageRef)CFArrayGetValueAtIndex(im, 0);
        int w = (int)CGImageGetWidth(g), h = (int)CGImageGetHeight(g), rb = (int)CGImageGetBytesPerRow(g), x0 = w, x1 = -1, y0 = h, y1 = -1;
        CFDataRef d = CGImageGetBitsPerPixel(g) == 32 ? CGDataProviderCopyData(CGImageGetDataProvider(g)) : 0;
        const uint8_t *s = d ? CFDataGetBytePtr(d) : 0;
        for (int y = 0; s && y < h; y++) for (int x = 0; x < w; x++) if (s[(size_t)y * rb + x * 4 + 3] > 8) {
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            y1 = y;
        }
        if (x1 >= x0) {
            CFTypeRef e = CGEventCreate(0);
            CGPoint p = CGEventGetLocation(e);
            CFRelease(e);
            double l = num(b, CFSTR("Width"));
            struct icone ic = {0, 0, l > 0 && w * 2 > l * 3 ? 2 : 1, 0, 0};
            if (ic.ech == 2) { x0 &= ~1; y0 &= ~1; }
            ic.w = (uint32_t)(x1 + 1 - x0); ic.h = (uint32_t)(y1 + 1 - y0);
            if (ic.ech == 2) { if ((ic.w & 1) && x0 + (int)ic.w < w) ic.w++; else ic.w &= ~1u; if ((ic.h & 1) && y0 + (int)ic.h < h) ic.h++; else ic.h &= ~1u; }
            ic.x = (int)(p.x - num(b, CFSTR("X"))) - x0 / (int)ic.ech; ic.y = (int)(p.y - num(b, CFSTR("Y"))) - y0 / (int)ic.ech;
            char c[200];
            snprintf(c, sizeof c, DOSSIER "/tire-%d-%u.i", getpid(), tire_n + 1);
            FILE *f = ic.w && ic.h ? fopen(c, "w") : 0;
            if (f) {
                fwrite(&ic, sizeof ic, 1, f);
                for (uint32_t y = 0; y < ic.h; y++) fwrite(s + (size_t)(y0 + (int)y) * rb + x0 * 4, 4, ic.w, f);
                fclose(f);
            }
            trouve = 1;
        }
        if (d) CFRelease(d);
    }
    if (im) CFRelease(im);
    if (!trouve && ms() - tire_debut < 150) return; /* pas encore dessinée */
    tire_fait = 1;
    dispatch_async_f(principale, (void *)(uintptr_t)++tire_n, tirer);
}

static void publier(void)
{
    struct fen t[MAX_FEN];
    int k = 0, moi = getpid(), tirage = 0;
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
        if (id == gl_id || id == acc_id) {
            int x = (int)num(b, CFSTR("X")) + w / 2, y = (int)num(b, CFSTR("Y")) + h / 2;
            if (id == gl_id && gl_attend && __builtin_abs(x - gl_x) < 2 && __builtin_abs(y - gl_y) < 2) { gl_attend = 0; gl_dire(GL_PRET); }
            if (id == acc_id && acc_attend && __builtin_abs(x - acc_x) < 2 && __builtin_abs(y - acc_y) < 2) { acc_attend = 0; __atomic_store_n(&P->tire_accueil, acc_n, __ATOMIC_RELEASE); }
            continue;
        }
        if (niv == 500) { if (ms() >= gl_jusqua) { tirage = 1; suivre_tirage(id, b); } continue; }
        struct info *f = 0;
        for (int i = 0; i < ni; i++) if (inf[i].id == id) f = &inf[i];
        if (!f && niv < 100) continue; /* pas encore décrite par AppKit */
        struct img *m = image(id);
        if (!m) continue;
        /* Fenêtre sans titre ni bouton de fermeture (écran de démarrage de GarageBand) passée derrière une
         * autre de la même application : invisible sur un Mac, on ne la montre plus. Un projet (redimensionnable) suffit,
         * même s'il ne la recouvre pas : sous Linux, il n'occupe parfois qu'une moitié de l'écran. */
        if (f && f->titree && !f->titre[0] && !f->fermable && !(f->etat & (F_REDIM | F_CLE)) && !m->cachee) {
            int x = (int)num(b, CFSTR("X")), y = (int)num(b, CFSTR("Y"));
            for (int i = 0; i < k; i++)
                if (t[i].genre == G_FENETRE && ((t[i].etat & F_REDIM) || (t[i].x <= x && t[i].y <= y && t[i].x + t[i].w >= x + w && t[i].y + t[i].h >= y + h))) m->cachee = 1;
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
    if (!tirage) tire_vue = 0;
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
        P->occupe = releve_en_cours && t - releve > 300;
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
