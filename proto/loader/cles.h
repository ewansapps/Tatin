#pragma once
#include <stdbool.h>
#include <stdint.h>
bool cles_utilisable(void);
int32_t cles_methode(uint32_t sel, const uint64_t *sc, uint32_t ns, const uint8_t *inb, uint32_t ninb, uint8_t *outb, uint32_t *noutb, uint64_t *outs, uint32_t *nouts);
