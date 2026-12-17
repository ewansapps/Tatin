#pragma once
#include <stdint.h>
/* fb.c : écran virtuel (IOFramebuffer) */
int32_t fb_method(uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                  uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout);
int fb_map(uint32_t type, uint64_t *addr, uint64_t *len);
int fb_vram_fd(void);
const uint8_t *fb_vram(int *w, int *h, uint32_t *rowbytes);

/* Géométrie de l'écran virtuel : OPENMAC_RESOLUTION=LxH (défaut 1920x1080). */
struct ecran_mode {
    uint32_t w, h;           /* pixels actifs */
    uint32_t hblank, hfp, hsw, vblank, vfp, vsw; /* IODetailedTimingInformation */
    uint64_t clk;            /* horloge pixel (Hz), 60 images/s */
    uint32_t mm_w, mm_h;     /* taille physique annoncée */
};
const struct ecran_mode *ecran_mode(void);
const uint8_t *ecran_edid(void); /* EDID 1.3 (128 octets) décrivant ce mode */
