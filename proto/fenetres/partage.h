/* Mémoire partagée entre une application macOS (module.c) et le pont Wayland (pont.c).
 * Un fichier « <pid>.app » par application, un fichier « <pid>-<fenêtre>-<génération>.px » par taille d'image
 * (trois images BGRA prémultipliées de pas*h octets, utilisées à tour de rôle). */
#ifndef PARTAGE_H
#define PARTAGE_H
#include <stdint.h>
#define PARTAGE_MAGIC 0x4e45464fu /* « OFEN » */
#define PARTAGE_VERSION 5u
#define MAX_FEN 48
#define MAX_CMD 64

enum { G_FENETRE = 1, G_POPUP = 2 };
enum { F_CLE = 1, F_REDIM = 2, F_REDUITE = 4, F_PLEIN = 8, F_MENU = 16, F_FEUILLE = 32 };
enum { CUR_FLECHE, CUR_TEXTE, CUR_MAIN, CUR_EO, CUR_NS, CUR_CROIX, CUR_PRISE, CUR_TIENT, CUR_INTERDIT };
enum { C_ACTIVER = 1, C_DEVANT, C_TAILLE, C_FERMER, C_QUITTER, C_PRESSE, C_GLISSE, C_ACCUEIL };
/* Presse-papiers, une lettre par type : texte, html, rtf, png. « linux-<n>.<lettre> » : de Linux vers macOS (C_PRESSE,
 * a = n) ; « mac-<n>.<lettre> » : de macOS vers Linux (n = champ presse). Le lecteur efface le fichier. */
/* Glisser-déposer de Linux vers macOS : « glisse-<n>.l » (suite de « F<chemin macOS> » ou « U<adresse> », chacun fini par un
 * octet nul) ou « glisse-<n>.<lettre> », puis C_GLISSE (a, b : point de l'écran macOS). */
enum { GL_PRET = 1, GL_PARTI, GL_FINI }; /* source posée sous le pointeur ; glissement macOS en cours ; terminé */
/* Dans l'autre sens, quand l'application commence un glissement : « tire-<pid>-<n>.l » (« F<chemin> », « U<adresse> », « P » :
 * fichier que l'application n'écrira qu'à la demande), « .<lettre> » comme plus haut, « .i » (struct icone, puis BGRA), et
 * tire = n. C_ACCUEIL (id = n ; a, b : point de l'écran) pose une zone qui accepte le dépôt, puis tire_accueil = n ; un dépôt
 * y fait écrire les fichiers promis : « .q » (« F<chemin> »), tire_servi = n. */
struct icone { uint32_t w, h, ech; int32_t x, y; }; /* pixels ; point du pointeur, en points */
#define PRESSE_LETTRES "thrp"
#define PRESSE_MAX (64u << 20)

struct fen {
    uint32_t id, genre, parent, etat;
    int32_t x, y, w, h;                 /* points macOS, origine en haut à gauche */
    int32_t minw, minh, maxw, maxh;     /* 0 : pas de limite */
    uint32_t gen, pw, ph, pas;          /* image : génération du fichier, taille, octets par ligne */
    uint32_t tampon;                    /* image courante (0 à 2) */
    uint32_t ech;                       /* pixels par point de l'image (2 : Retina) */
    uint64_t seq;                       /* augmente à chaque nouvelle image (0 : aucune) */
    char titre[160];
};
struct cmd { uint32_t op, id; int32_t a, b; };
struct partage {
    uint32_t magic, version, pid, n;
    uint64_t tour;                      /* verrou de séquence : impair pendant l'écriture de f[] */
    uint32_t actif, curseur;
    uint32_t demande;                   /* Linux : « l'écran a changé, recapture » */
    uint32_t cmd_ecrit, cmd_lu;
    uint32_t presse;                    /* numéro (changeCount) du contenu copié dans macOS, prêt à lire */
    uint32_t glisse;                    /* numéro du glissement demandé par le pont */
    uint32_t glisse_vu, glisse_etat;    /* réponse de l'application : numéro, GL_* */
    uint32_t glisse_op;                 /* à la fin : opération choisie par la vue qui a reçu le dépôt, 0 : refusé */
    uint32_t tire, tire_accueil, tire_servi;
    uint32_t occupe;                    /* l'application ne répond pas en ce moment (elle charge un projet…) */
    char nom[64], ident[128];
    struct cmd cmds[MAX_CMD];
    struct fen f[MAX_FEN];
};
#endif
