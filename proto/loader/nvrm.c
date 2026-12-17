/*
 * Connexions NVRM du pilote NVIDIA NullMoth, transmises au pilote NVIDIA de
 * l'hôte Linux (module libre, même branche 620).
 *
 * Côté macOS, NVK passe les commandes du pilote Linux (NV_ESC_*) par une
 * couche mince (nvrm_xnu, nvk/nvk-macos.patch) : une connexion IOKit à
 * NVAccel de type 0x4E56000n tient lieu d'un descripteur /dev/nvidiactl
 * (n = 0) ou /dev/nvidia0 (n = 1) ;
 *   méthode 1 : commande (scalaire = numéro, structure = paramètres en
 *               entrée et en sortie) -> ioctl(_IOWR('F', numéro, taille))
 *   méthode 3 : liaison au descripteur macOS (-2 : déliaison)
 *   méthode 6 : attente d'événement (absente : NVK interroge)
 *   projection 0 : mmap du descripteur (longueur fixée par le RM_MAP_MEMORY
 *               qui le désignait).
 * Le processus macOS partage la mémoire du chargeur : les adresses dans les
 * paramètres sont valables telles quelles pour le noyau Linux. Le numéro de
 * descripteur choisi par NVK (un /dev/null ouvert par lui) reçoit une copie
 * du vrai descripteur NVIDIA (dup2), si bien que les numéros glissés dans les
 * paramètres (REGISTER_FD, MAP_MEMORY...) désignent le bon fichier.
 */
#include "common.h"
#include "nvrm.h"
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>

#define NV_ESC_RM_CONTROL 0x2a
#define NV_ESC_RM_ALLOC 0x2b
#define NV_ESC_RM_FREE 0x29
#define NV_ESC_RM_MAP_MEMORY 0x4e
#define NV_ESC_CARD_INFO 0xc8

#define kIOReturnUnsupported ((int32_t)0xe00002c7)
#define kIOReturnBadArgument ((int32_t)0xe00002c2)
#define kIOReturnError ((int32_t)0xe00002bc)

/* longueur à projeter, par numéro de descripteur (RM_MAP_MEMORY) */
static uint64_t map_len[4096];

int nvrm_open(uint32_t node)
{
    const char *path = node == 0 ? "/dev/nvidiactl" : "/dev/nvidia0";
    int fd = open(path, O_RDWR | O_CLOEXEC);
    LOG(1, "NVRM : ouverture de %s -> %d%s%s\n", path, fd, fd < 0 ? " : " : "", fd < 0 ? strerror(errno) : "");
    return fd;
}

void nvrm_close(int hostfd)
{
    if (hostfd >= 0) close(hostfd);
}

static const char *esc_name(uint32_t cmd)
{
    switch (cmd) {
    case 0x27: return "RM_ALLOC_MEMORY";
    case 0x29: return "RM_FREE";
    case 0x2a: return "RM_CONTROL";
    case 0x2b: return "RM_ALLOC";
    case 0x31: return "RM_DUP_OBJECT";
    case 0x4e: return "RM_MAP_MEMORY";
    case 0x4f: return "RM_UNMAP_MEMORY";
    case 0x57: return "RM_MAP_MEMORY_DMA";
    case 0x58: return "RM_UNMAP_MEMORY_DMA";
    case 0xc8: return "CARD_INFO";
    case 0xc9: return "REGISTER_FD";
    case 0xce: return "ALLOC_OS_EVENT";
    case 0xcf: return "FREE_OS_EVENT";
    case 0xd2: return "CHECK_VERSION_STR";
    default: return "?";
    }
}

int32_t nvrm_method(int hostfd, uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                    uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout)
{
    uint32_t cap_b = *noutb;
    *nout = 0;
    switch (sel) {
    case 3: { /* liaison au descripteur macOS */
        *noutb = 0;
        int64_t fd = nin ? (int64_t)in[0] : -1;
        if (fd >= 0 && fd < 4096 && fd != hostfd) {
            if (dup2(hostfd, (int)fd) < 0) return kIOReturnError;
            LOG(2, "NVRM : descripteur %d lié (%d)\n", (int)fd, hostfd);
        }
        return 0;
    }
    case 1: { /* commande NV_ESC_* */
        uint32_t cmd = nin ? (uint32_t)in[0] : 0;
        /* garde-fou : OPENMAC_NVRM_LIMITE=N ne transmet que les N premières
         * commandes au pilote de l'hôte (absente : aucune) */
        static long limit = -2, sent;
        if (limit == -2) { const char *e = getenv("OPENMAC_NVRM_LIMITE"); limit = e ? atol(e) : 0; }
        if (limit >= 0 && __atomic_fetch_add(&sent, 1, __ATOMIC_RELAXED) >= limit) {
            LOG(1, "NVRM : %s (%#x) non transmise (limite %ld)\n", esc_name(cmd), cmd, limit);
            *noutb = 0;
            return kIOReturnUnsupported;
        }
        uint8_t buf[4096];
        if (ninb > sizeof buf) return kIOReturnBadArgument;
        memcpy(buf, inb, ninb);
        unsigned long req = _IOC(_IOC_READ | _IOC_WRITE, 'F', cmd, ninb);
        int r = ioctl(hostfd, req, buf);
        int err = r < 0 ? errno : 0;
        uint32_t status = 0;
        if ((cmd == NV_ESC_RM_ALLOC || cmd == NV_ESC_RM_CONTROL) && ninb >= 32) memcpy(&status, buf + 28, 4);
        if (cmd == NV_ESC_RM_FREE && ninb >= 16) memcpy(&status, buf + 12, 4);
        if (cmd == 0x27 && ninb >= 48) memcpy(&status, buf + 40, 4); /* RM_ALLOC_MEMORY (NVOS02) */
        if (cmd == NV_ESC_RM_MAP_MEMORY && ninb >= 56) {
            /* nv_ioctl_nvos33_parameters_with_fd : {hClient, hDevice, hMemory, pad,
             * offset, length, pLinearAddress, status, flags} puis fd */
            uint64_t len;
            int32_t fd;
            memcpy(&len, buf + 24, 8);
            memcpy(&status, buf + 40, 4);
            memcpy(&fd, buf + 48, 4);
            if (fd >= 0 && fd < 4096) map_len[fd] = len;
        }
        if (cmd == NV_ESC_RM_ALLOC && ninb >= 32) {
            uint32_t parent, obj, cls;
            memcpy(&parent, buf + 4, 4);
            memcpy(&obj, buf + 8, 4);
            memcpy(&cls, buf + 12, 4);
            LOG(1, "NVRM : %s classe %#06x parent %#x -> %#x : ioctl %d, état %#x\n", esc_name(cmd), cls, parent, obj,
                err, status);
            uint64_t pp;
            memcpy(&pp, buf + 16, 8);
            if (status && pp) { /* refus : paramètres en clair pour le diagnostic */
                char hx[1200] = "";
                for (uint32_t i = 0; i < 368; i += 4) snprintf(hx + strlen(hx), sizeof hx - strlen(hx), " %x", *(const uint32_t *)(pp + i));
                LOG(1, "NVRM :   paramètres%s\n", hx);
            }
        } else if (cmd == NV_ESC_RM_CONTROL && ninb >= 32) {
            uint32_t obj, c;
            memcpy(&obj, buf + 4, 4);
            memcpy(&c, buf + 8, 4);
            LOG(1, "NVRM : %s objet %#x commande %#010x : ioctl %d, état %#x\n", esc_name(cmd), obj, c, err, status);
            uint64_t pp;
            uint32_t psz;
            memcpy(&pp, buf + 16, 8);
            memcpy(&psz, buf + 24, 4);
            if (g_verbose >= 2 && pp) {
                char hx[200] = "";
                for (uint32_t i = 0; i < psz && i < 32; i += 4)
                    snprintf(hx + strlen(hx), sizeof hx - strlen(hx), " %08x", *(const uint32_t *)(pp + i));
                LOG(2, "NVRM :   paramètres %u octets :%s\n", psz, hx);
            }
        } else {
            LOG(1, "NVRM : %s (%#x, %u octets) : ioctl %d, état %#x\n", esc_name(cmd), cmd, ninb, err, status);
        }
        if (r < 0) return kIOReturnError;
        uint32_t n = ninb < cap_b ? ninb : cap_b;
        memcpy(outb, buf, n);
        *noutb = n;
        return 0;
    }
    default:
        *noutb = 0;
        return kIOReturnUnsupported;
    }
}

int nvrm_map(int hostfd, int macfd, uint64_t *addr, uint64_t *len)
{
    uint64_t l = macfd >= 0 && macfd < 4096 ? map_len[macfd] : 0;
    if (!l) return -1;
    void *m = mmap(NULL, l, PROT_READ | PROT_WRITE, MAP_SHARED, hostfd, 0);
    LOG(1, "NVRM : projection de %lu octets (descripteur %d) -> %p\n", l, macfd, m);
    if (m == MAP_FAILED) return -1;
    *addr = (uint64_t)m;
    *len = l;
    return 0;
}
