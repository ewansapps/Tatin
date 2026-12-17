#pragma once
#include <stdint.h>
/* nvrm.c : connexions NVRM transmises au pilote NVIDIA de l'hôte */
int nvrm_open(uint32_t node);
void nvrm_close(int hostfd);
int32_t nvrm_method(int hostfd, uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                    uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout);
int nvrm_map(int hostfd, int macfd, uint64_t *addr, uint64_t *len);
