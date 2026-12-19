/*
 * Visionneuse de l'écran de WindowServer (programme Linux, SDL3).
 *
 * Le chargeur (OPENMAC_ECRAN=fichier) copie la surface d'écran dans un
 * fichier partagé : en-tête de 64 octets {u32 'OMSC', u32 version, u32
 * largeur, u32 hauteur, u32 pas, u32 position de l'image, u64 compteur d'images}, puis les
 * pixels (octets B G R A). La fenêtre est rafraîchie quand le compteur change.
 *
 * Entrées : souris, molette et clavier sont écrits dans le tube
 * /tmp/openmac-entrees (enregistrements {u32 type, i32 x, i32 y, u32 code},
 * lus par loader/hid.c). Les touches sont
 * F11 bascule le plein écran (non transmise à macOS). Touches
 * traduites par position physique en keycodes virtuels macOS (disposition
 * du Mac : ABC / QWERTY).
 *
 * Compilation : cc -O2 -o ecran ecran.c $(pkg-config --cflags --libs sdl3)
 * Utilisation : ./ecran /chemin/du/fichier
 */
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define TAILLE (64ull + 3ull * 2560u * 1440u * 4u > 64ull + 3840u * 2160u * 4u ? 64ull + 3ull * 2560u * 1440u * 4u : 64ull + 3840u * 2160u * 4u)
#define TUBE "/tmp/openmac-entrees"

struct rec { uint32_t type; int32_t x, y; uint32_t code; };
static int tube = -1;

static void envoyer(uint32_t type, float x, float y, uint32_t code)
{
    if (tube < 0) return;
    struct rec r = {type, (int32_t)x, (int32_t)y, code};
    if (write(tube, &r, sizeof r) < 0) { /* tube plein : événement perdu */ }
}

/* scancode SDL (position physique, USB HID) -> keycode virtuel macOS ; 0xffff = aucun */
static uint32_t touche_mac(SDL_Scancode sc)
{
    static const uint8_t lettres[26] = {0, 11, 8, 2, 14, 3, 5, 4, 34, 38, 40, 37, 46,
                                        45, 31, 35, 12, 15, 1, 17, 32, 9, 13, 7, 16, 6};
    static const uint8_t chiffres[10] = {18, 19, 20, 21, 23, 22, 26, 28, 25, 29};
    static const uint8_t fonctions[12] = {122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111};
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return lettres[sc - SDL_SCANCODE_A];
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) return chiffres[sc - SDL_SCANCODE_1];
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return fonctions[sc - SDL_SCANCODE_F1];
    static const uint8_t pave[10] = {83, 84, 85, 86, 87, 88, 89, 91, 92, 82}; /* 1 à 9, 0 */
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_0) return pave[sc - SDL_SCANCODE_KP_1];
    switch (sc) {
    case SDL_SCANCODE_RETURN: return 36;      case SDL_SCANCODE_ESCAPE: return 53;
    case SDL_SCANCODE_BACKSPACE: return 51;   case SDL_SCANCODE_TAB: return 48;
    case SDL_SCANCODE_SPACE: return 49;       case SDL_SCANCODE_MINUS: return 27;
    case SDL_SCANCODE_EQUALS: return 24;      case SDL_SCANCODE_LEFTBRACKET: return 33;
    case SDL_SCANCODE_RIGHTBRACKET: return 30; case SDL_SCANCODE_BACKSLASH: return 42;
    case SDL_SCANCODE_NONUSHASH: return 42;   case SDL_SCANCODE_SEMICOLON: return 41;
    case SDL_SCANCODE_APOSTROPHE: return 39;  case SDL_SCANCODE_GRAVE: return 10; /* clavier ISO */
    case SDL_SCANCODE_COMMA: return 43;       case SDL_SCANCODE_PERIOD: return 47;
    case SDL_SCANCODE_SLASH: return 44;       case SDL_SCANCODE_CAPSLOCK: return 57;
    case SDL_SCANCODE_NONUSBACKSLASH: return 50;
    case SDL_SCANCODE_INSERT: return 114;     case SDL_SCANCODE_HOME: return 115;
    case SDL_SCANCODE_PAGEUP: return 116;     case SDL_SCANCODE_DELETE: return 117;
    case SDL_SCANCODE_END: return 119;        case SDL_SCANCODE_PAGEDOWN: return 121;
    case SDL_SCANCODE_RIGHT: return 124;      case SDL_SCANCODE_LEFT: return 123;
    case SDL_SCANCODE_DOWN: return 125;       case SDL_SCANCODE_UP: return 126;
    case SDL_SCANCODE_KP_ENTER: return 76;    case SDL_SCANCODE_KP_PERIOD: return 65;
    case SDL_SCANCODE_KP_MULTIPLY: return 67; case SDL_SCANCODE_KP_PLUS: return 69;
    case SDL_SCANCODE_KP_DIVIDE: return 75;   case SDL_SCANCODE_KP_MINUS: return 78;
    case SDL_SCANCODE_KP_EQUALS: return 81;   case SDL_SCANCODE_NUMLOCKCLEAR: return 0xffff;
    case SDL_SCANCODE_LCTRL: return 59;       case SDL_SCANCODE_LSHIFT: return 56;
    case SDL_SCANCODE_LALT: return 58;        case SDL_SCANCODE_LGUI: return 55;
    case SDL_SCANCODE_RCTRL: return 62;       case SDL_SCANCODE_RSHIFT: return 60;
    case SDL_SCANCODE_RALT: return 61;        case SDL_SCANCODE_RGUI: return 54;
    default: return 0xffff;
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage : %s fichier-écran\n", argv[0]); return 2; }
    int fd = -1;
    for (int i = 0; i < 600 && fd < 0; i++) { /* attend la création par le chargeur */
        fd = open(argv[1], O_RDONLY);
        if (fd < 0) usleep(100000);
    }
    if (fd < 0) { perror(argv[1]); return 1; }
    struct stat st;
    while (fstat(fd, &st) == 0 && (uint64_t)st.st_size < TAILLE) usleep(100000);
    const uint8_t *m = mmap(NULL, TAILLE, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { perror("mmap"); return 1; }

    SDL_SetAppMetadata("Tatin", NULL, "org.openmac.Launcher"); /* icône du Launcher dans les docks */
    if (!SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "SDL : %s\n", SDL_GetError()); return 1; }
    SDL_Window *win = NULL;
    SDL_Renderer *ren = NULL;
    if (!SDL_CreateWindowAndRenderer("Tatin — WindowServer", 960, 540, SDL_WINDOW_RESIZABLE, &win, &ren)) {
        fprintf(stderr, "SDL : %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderLogicalPresentation(ren, 1920, 1080, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    /* tube des entrées (lecture-écriture : jamais bloquant, même sans injecteur) */
    if (mkfifo(TUBE, 0600) && errno != EEXIST) perror(TUBE);
    tube = open(TUBE, O_RDWR | O_NONBLOCK);
    if (tube < 0) perror(TUBE);
    SDL_HideCursor(); /* le pointeur affiché est celui de macOS */
    SDL_Texture *tex = NULL;
    uint32_t tw = 0, th = 0;
    uint64_t vu = (uint64_t)-1;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) goto fin;
            SDL_ConvertEventToRenderCoordinates(ren, &e); /* fenêtre -> pixels de l'écran macOS */
            switch (e.type) {
            case SDL_EVENT_MOUSE_MOTION:
                envoyer(1, e.motion.x, e.motion.y, 0);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
                uint32_t b = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_RIGHT ? 1 : 2;
                envoyer(e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? 2 : 3, e.button.x, e.button.y, b);
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL:
                envoyer(6, e.wheel.x, e.wheel.y, 0);
                break;
            case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: {
                if (e.key.scancode == SDL_SCANCODE_F11) { /* plein écran (touche gardée par la visionneuse) */
                    if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat)
                        SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
                    break;
                }
                uint32_t k = touche_mac(e.key.scancode);
                if (k != 0xffff && !(e.type == SDL_EVENT_KEY_DOWN && e.key.repeat && k >= 54 && k <= 63))
                    envoyer(e.type == SDL_EVENT_KEY_DOWN ? 4 : 5, 0, 0, k);
                break;
            }
            }
        }
        uint64_t n = __atomic_load_n((const uint64_t *)(m + 24), __ATOMIC_ACQUIRE);
        uint32_t h[6];
        memcpy(h, m, sizeof h);
        if (h[0] == 0x43534d4f && h[2] && h[3] && n != vu) {
            vu = n;
            if (!tex || tw != h[2] || th != h[3]) {
                if (tex) SDL_DestroyTexture(tex);
                tw = h[2]; th = h[3];
                tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, (int)tw, (int)th);
                SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE); /* alpha souvent nul */
                SDL_SetRenderLogicalPresentation(ren, (int)tw, (int)th, SDL_LOGICAL_PRESENTATION_LETTERBOX);
            }
            SDL_UpdateTexture(tex, NULL, m + (h[5] ? h[5] : 64), (int)h[4]);
            char titre[96];
            snprintf(titre, sizeof titre, "Tatin — WindowServer (%ux%u, image %llu)", tw, th,
                     (unsigned long long)n);
            SDL_SetWindowTitle(win, titre);
        }
        SDL_SetRenderDrawColor(ren, 20, 20, 20, 255);
        SDL_RenderClear(ren);
        if (tex) SDL_RenderTexture(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
        SDL_Delay(4);
    }
fin:
    SDL_Quit();
    return 0;
}
