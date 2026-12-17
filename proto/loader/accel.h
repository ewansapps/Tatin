#pragma once
#include <stdint.h>
/* accel.c : méthodes IOAccelerator (types de connexion 5 et 6) */
int32_t accel_method(uint32_t conn, uint32_t type, uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                     uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout);

const void *accel_surface_pixels(uint32_t id, int *w, int *h, uint32_t *rowbytes);
/* écran partagé avec la visionneuse (tools/ecran.c) : fichier OPENMAC_ECRAN */
void ecran_init(const char *path);
void ecran_demarrer(void);
