/*
 * Petits démons système émulés, servis par le chargeur.
 *
 * dirhelper (com.apple.bsd.dirhelper) : crée les dossiers par utilisateur
 * de /var/folders (confstr _CS_DARWIN_USER_DIR, _TEMP_DIR, _CACHE_DIR).
 * Sous-système MIG 47213 :
 *   47213 create_user_local()          crée /var/folders/SS/NOM/{0,C,T}
 *   47218 create_relative(which, nom)  crée un sous-dossier de T (1) ou C (2)
 * NOM encode UUID de l'utilisateur + uid (20 octets, gros-boutiste) par
 * paquets de 5 bits dans l'alphabet sans voyelles ci-dessous ; les deux
 * premiers caractères forment le dossier SS. Reconstitué à partir des noms
 * produits par libsystem (ex. uid 88 -> zz/zyxvpxvq6csfxvn_n00000b000002r).
 */
#include "common.h"
#include "ipc.h"
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>

static uint32_t mig_reply(const uint32_t *req, void *out, int32_t code)
{
    uint32_t r[6] = {18u << 8, 36, 0, req[3], 0, req[5] + 100};
    memcpy(out, r, 24);
    static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy((uint8_t *)out + 24, ndr, 8);
    memcpy((uint8_t *)out + 32, &code, 4);
    return 36;
}

/* /var/folders/SS/NOM de l'utilisateur uid (UUID de compatibilité, comme
 * le opendirectoryd émulé de launchd.c). */
static void user_dir(uint32_t uid, char *out, size_t cap)
{
    static const char alpha[] = "0123456789_bcdfghjklmnpqrstvwxyz";
    uint8_t b[20] = {0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa};
    for (int i = 0; i < 4; i++) {
        b[12 + i] = (uint8_t)(uid >> (24 - 8 * i));
        b[16 + i] = (uint8_t)(uid >> (24 - 8 * i));
    }
    char enc[33];
    for (int i = 0; i < 32; i++) {
        int v = 0;
        for (int k = 0; k < 5; k++) {
            int bit = i * 5 + k;
            v = (v << 1) | ((b[bit / 8] >> (7 - bit % 8)) & 1);
        }
        enc[i] = alpha[v];
    }
    enc[32] = 0;
    snprintf(out, cap, "/var/folders/%.2s/%s", enc, enc + 2);
}

static int mkdirs(const char *path, mode_t mode)
{
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(buf, 0755);
            *p = '/';
        }
    return mkdir(buf, mode) == 0 || errno == EEXIST ? 0 : -1;
}

uint32_t dirhelper_handle(const void *msgv, uint32_t size, void *reply, uint32_t cap)
{
    const uint32_t *h = msgv;
    if (!h[3] || cap < 36) return 0;
    char dir[512], sub[700];
    user_dir(cred_euid(), dir, sizeof dir);
    int32_t id = (int32_t)h[5], code = 0;
    if (id == 47213) {
        static const char *const subs[] = {"0", "C", "T"};
        for (int i = 0; i < 3 && !code; i++) {
            snprintf(sub, sizeof sub, "%s/%s", dir, subs[i]);
            if (mkdirs(sub, 0700)) code = 5; /* KERN_FAILURE */
        }
        LOG(1, "dirhelper : dossiers de l'utilisateur %u : %s (%d)\n", cred_euid(), dir, code);
    } else if (id == 47218 && size >= 48) {
        /* NDR, which, un entier, chaîne MIG (décalage, longueur, caractères) */
        uint32_t which = h[8], n = h[11];
        const char *name = (const char *)&h[12];
        if (48 + n > size) n = size - 48;
        snprintf(sub, sizeof sub, "%s/%s/%.*s", dir, which == 2 ? "C" : "T", (int)strnlen(name, n), name);
        int err = mkdirs(sub, 0700) ? errno : 0;
        LOG(1, "dirhelper : dossier relatif %s (%d)\n", sub, err);
        /* Réponse : code, chemin (chaîne MIG : décalage, longueur, octets
         * arrondis à 4), erreur errno. */
        strcat(sub, "/");
        uint32_t len = (uint32_t)strlen(sub) + 1, pad = (len + 3) & ~3u;
        if (cap < 48 + pad) return 0;
        mig_reply(h, reply, 0);
        uint8_t *o = (uint8_t *)reply + 36;
        uint32_t zero = 0;
        memcpy(o, &zero, 4);
        memcpy(o + 4, &len, 4);
        memset(o + 8, 0, pad);
        memcpy(o + 8, sub, len);
        memcpy(o + 8 + pad, &err, 4);
        uint32_t total = 48 + pad;
        ((uint32_t *)reply)[1] = total;
        return total;
    } else {
        LOG(1, "dirhelper : message id %d non géré (%u octets)\n", id, size);
        code = -303; /* MIG_BAD_ID */
    }
    return mig_reply(h, reply, code);
}
