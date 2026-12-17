/*
 * WindowServer : port du service com.apple.windowserver.active.
 *
 * Sous-système MIG 29000-29040 (« session » ; noms des routines lus dans la
 * table MIG de SkyLight : 29000 GetCoreGraphicsServerVersion, 29001
 * CreateSession, 29010 GetSessionPort...). Le client (SLSServerPort) demande
 * le port de session (29010), puis la version du serveur (29000).
 *
 * Étape d'observation : le protocole entre SkyLight (bibliothèque cliente,
 * dans le cache dyld) et WindowServer n'est pas public. Chaque message reçu
 * est décrit (identifiant, taille, descripteurs, octets) pour le reconstituer
 * à partir des échanges réels, sans désassembler les binaires Apple. Les
 * requêtes qui attendent une réponse reçoivent pour l'instant MIG_BAD_ID.
 */
#include "common.h"
#include "ipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIG_BAD_ID (-303)

static void hexdump(const char *what, const uint8_t *p, uint32_t n)
{
    char line[200];
    for (uint32_t off = 0; off < n; off += 32) {
        int len = 0;
        for (uint32_t i = off; i < n && i < off + 32; i++)
            len += snprintf(line + len, sizeof line - (size_t)len, "%02x%s", p[i], (i & 3) == 3 ? " " : "");
        LOG(1, "      %s +%03x : %s\n", what, off, line);
    }
}

static uint32_t session_port;

/* Réponse MIG simple : en-tête + NDR + RetCode. */
static uint32_t reply_code(const uint32_t *req, void *out, int32_t code)
{
    uint32_t r[6] = {18u << 8, 36, 0, req[3], 0, req[5] + 100};
    memcpy(out, r, 24);
    static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy((uint8_t *)out + 24, ndr, 8);
    memcpy((uint8_t *)out + 32, &code, 4);
    return 36;
}

/* Réponse MIG complexe renvoyant un droit d'envoi. */
static uint32_t reply_port(const uint32_t *req, void *out, uint32_t port)
{
    uint32_t r[6] = {0x80000000u | (18u << 8), 40, 0, req[3], 0, req[5] + 100};
    memcpy(out, r, 24);
    uint8_t *b = (uint8_t *)out + 24;
    uint32_t one = 1;
    memcpy(b, &one, 4);
    memset(b + 4, 0, 12);
    memcpy(b + 4, &port, 4);
    b[14] = 17; /* PORT_SEND */
    b[15] = 0;  /* MACH_MSG_PORT_DESCRIPTOR */
    return 40;
}

uint32_t windowserver_handle(const void *msgv, uint32_t size, void *reply, uint32_t cap)
{
    const uint8_t *msg = msgv;
    uint32_t h[6];
    memcpy(h, msg, 24);
    LOG(1, "WindowServer : message id %d (%#x), %u octets, bits %#x, réponse %#x\n", (int32_t)h[5], h[5], size,
        h[0], h[3]);
    uint32_t off = 24;
    if (h[0] & 0x80000000u) {
        uint32_t nd;
        memcpy(&nd, msg + 24, 4);
        off = 28;
        for (uint32_t i = 0; i < nd && off + 12 <= size; i++) {
            uint8_t type = msg[off + 11];
            uint32_t a, b;
            memcpy(&a, msg + off, 4);
            memcpy(&b, msg + off + (type == 0 ? 4 : 12), 4);
            LOG(1, "      descripteur %u : type %u, %s %#x, disposition %u\n", i, type,
                type == 0 ? "port" : "taille", type == 0 ? a : b, msg[off + 10]);
            off += type == 0 ? 12 : 16;
        }
    }
    hexdump("corps", msg + off, size - off > 256 ? 256 : size - off);
    log_apple_backtrace("WindowServer appelant");
    if (!h[3] || cap < 40) return 0; /* pas de port de réponse */
    switch ((int32_t)h[5]) {
    case 29010: /* get_session_port : port de la session WindowServer */
        if (!session_port) session_port = ipc_kobject_new(KOBJ_WINDOWSERVER);
        LOG(1, "WindowServer : port de session %#x\n", session_port);
        return reply_port(h, reply, session_port);
    case 29000:
        /* GetCoreGraphicsServerVersion : réponse simple de 60 octets (code +
         * 24 octets). Le contenu (version du protocole, comparée par le
         * client à une valeur fixée dans son code) reste inconnu : avec des
         * zéros, SkyLight recommence indéfiniment. */
        reply_code(h, reply, 0);
        memset((uint8_t *)reply + 36, 0, 24);
        ((uint32_t *)reply)[1] = 60;
        return 60;
    default:
        return reply_code(h, reply, MIG_BAD_ID);
    }
}
