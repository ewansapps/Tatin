#pragma once
#include <stdbool.h>
#include <stdint.h>
/* iosurface.c : surfaces d'IOSurfaceRootUserClient. *handled = false si le
 * sélecteur n'est pas traité ici. */
int32_t iosurface_method(uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                         uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout, bool *handled);
/* pièges rapides (iokit_user_client_trap) : 2 = verrou, 3 = déverrou */
const uint8_t *iosurface_pixels(uint32_t id, uint32_t *w, uint32_t *h, uint32_t *bpr, uint32_t *graine);
void iosurface_garde(uint32_t id);
void iosurface_rend(uint32_t id);
int64_t iosurface_trap(uint32_t index, const uint64_t p[6]);
