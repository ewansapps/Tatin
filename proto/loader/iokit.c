/*
 * IOKit émulé : port maître (host_get_io_master), objets du registre,
 * itérateurs et connexions, servis comme objets noyau (sous-système MIG
 * 2800, osfmk/device/device.defs de XNU).
 *
 * Les dictionnaires (recherche de services, propriétés) voyagent au format
 * binaire d'OSSerialize (libkern/OSSerializeBinary.h) : signature
 * 0xd3 0 0 0, puis des mots clé = type | longueur, bit 31 = dernier élément
 * de la collection.
 */
#include "common.h"
#include "activite.h"
#include "cles.h"
#include "iosurface.h"
#include "hid.h"
#include "ipc.h"
#include "fb.h"
#include "accel.h"
#include "nvrm.h"
#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/mman.h>

/* ---- décodage OSSerialize binaire (pour le journal et la recherche) ---- */

#define OSS_DICT 0x01000000u
#define OSS_ARRAY 0x02000000u
#define OSS_SET 0x03000000u
#define OSS_NUMBER 0x04000000u
#define OSS_SYMBOL 0x08000000u
#define OSS_STRING 0x09000000u
#define OSS_DATA 0x0a000000u
#define OSS_BOOL 0x0b000000u
#define OSS_OBJECT 0x0c000000u
#define OSS_TYPE 0x7f000000u
#define OSS_LEN 0x00ffffffu
#define OSS_END 0x80000000u

struct ossr { const uint32_t *p, *end; char *out; size_t cap, len; };

static void oput(struct ossr *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void oput(struct ossr *r, const char *fmt, ...)
{
    if (r->len >= r->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(r->out + r->len, r->cap - r->len, fmt, ap);
    va_end(ap);
    if (n > 0) r->len += (size_t)n;
    if (r->len > r->cap) r->len = r->cap;
}

/* Décrit un objet ; renvoie false en fin de données. *last : bit de fin. */
static bool oss_value(struct ossr *r, bool *last)
{
    if (r->p >= r->end) return false;
    uint32_t key = *r->p++, len = key & OSS_LEN, words = (len + 3) / 4;
    *last = key & OSS_END;
    switch (key & OSS_TYPE) {
    case OSS_DICT: case OSS_ARRAY: case OSS_SET: {
        bool dict = (key & OSS_TYPE) == OSS_DICT;
        oput(r, dict ? "{" : "[");
        for (uint32_t i = 0; i < len; i++) {
            bool l = false;
            if (i) oput(r, ", ");
            if (dict) {
                if (!oss_value(r, &l)) return false;
                oput(r, ": ");
            }
            if (!oss_value(r, &l)) return false;
            if (l) break;
        }
        oput(r, dict ? "}" : "]");
        return true;
    }
    case OSS_NUMBER: {
        if (r->p + 2 > r->end) return false;
        uint64_t v = r->p[0] | (uint64_t)r->p[1] << 32;
        r->p += 2;
        oput(r, "%lu", v);
        return true;
    }
    case OSS_SYMBOL: case OSS_STRING:
        if (r->p + words > r->end) return false;
        oput(r, "\"%.*s\"", (int)strnlen((const char *)r->p, len), (const char *)r->p);
        r->p += words;
        return true;
    case OSS_DATA:
        if (r->p + words > r->end) return false;
        oput(r, "<%u octets>", len);
        r->p += words;
        return true;
    case OSS_BOOL: oput(r, len ? "true" : "false"); return true;
    case OSS_OBJECT: oput(r, "@%u", len); return true;
    default: oput(r, "?%#x", key); return false;
    }
}

static void oss_describe(const uint8_t *buf, uint32_t n, char *out, size_t cap)
{
    out[0] = 0;
    if (n >= 1 && buf[0] == '<') { snprintf(out, cap, "%.*s", (int)n, (const char *)buf); return; }
    if (n < 4 || buf[0] != 0xd3) { snprintf(out, cap, "(%u octets non décodés)", n); return; }
    struct ossr r = {(const uint32_t *)(buf + 4), (const uint32_t *)(buf + (n & ~3u)), out, cap, 0};
    bool last;
    if (!oss_value(&r, &last)) oput(&r, " …");
}

/* ---- registre ---- */

/* Classes connues et leur superclasse (pour io_object_conforms_to). */
static const struct { const char *cls, *super; } classes[] = {
    {"OSObject", NULL},
    {"IORegistryEntry", "OSObject"},
    {"IOService", "IORegistryEntry"},
    {"IOPlatformExpertDevice", "IOService"},
    {"IOResources", "IOService"},
    {"IOHIDSystem", "IOService"},
    {"AppleGPUWrangler", "IOService"},
    {"IOSurfaceRoot", "IOService"},
    {"IOGraphicsDevice", "IOService"},
    {"IOFramebuffer", "IOGraphicsDevice"},
    {"IONDRVFramebuffer", "IOFramebuffer"},
    {"NVRMNVDAFramebuffer", "IOFramebuffer"}, /* nom du pilote NullMoth : CoreDisplay y reconnaît « NVDA » */
    {"IODisplayWrangler", "IOService"},
    {"IOPCIDevice", "IOService"},
    {"IOAccelerator", "IOService"},
    {"IOGraphicsAccelerator2", "IOAccelerator"},
    {"NVAccel", "IOGraphicsAccelerator2"},
    {"IODisplayConnect", "IOService"},
    {"IODisplay", "IOService"},
    {"AppleDisplay", "IODisplay"},
    {"AppleGraphicsDeviceControl", "IOService"},
    {"NVDADeviceControl", "AppleGraphicsDeviceControl"},
    {"IOPresentmentClient", "IOService"},
    {"AppleKeyStore", "IOService"},
    {"IOStorage", "IOService"},
    {"IOBlockStorageDriver", "IOStorage"},
};

/* Propriétés : arbre de valeurs (fin de liste : key == NULL). */
struct prop { const char *key; char type; uint64_t num; const char *str; const struct prop *sub; };
#define P_NUM(k, v) {k, 'n', v, NULL, NULL}
#define P_BOOL(k, v) {k, 'b', v, NULL, NULL}
#define P_STR(k, v) {k, 's', 0, v, NULL}
#define P_DICT(k, d) {k, 'd', 0, NULL, d}
#define P_DATA(k, s, n) {k, 'x', n, s, NULL} /* n octets de s */
#define P_ARRAY1(k, d) {k, 'a', 0, NULL, d} /* tableau d'un seul dictionnaire */

/* Réglages HID par défaut (valeurs usuelles de macOS, en nanosecondes). */
static const struct prop hid_params[] = {
    P_NUM("HIDClickTime", 500000000),
    P_DATA("HIDClickSpace", "\4\0\0\0\4\0\0\0", 8),
    P_NUM("HIDKeyRepeat", 83333333),
    P_NUM("HIDInitialKeyRepeat", 500000000),
    P_NUM("HIDPointerAcceleration", 45056),
    P_NUM("HIDScrollAcceleration", 20480),
    P_NUM("HIDMouseAcceleration", 45056),
    P_NUM("HIDTrackpadAcceleration", 45056),
    P_NUM("HIDF12EjectDelay", 250),
    P_NUM("HIDSlowKeysDelay", 0),
    P_NUM("HIDStickyKeysDisabled", 0),
    P_NUM("HIDWaitCursorFrameInterval", 16666667),
    P_NUM("HIDAutoDimThreshold", 300000000000ull),
    {NULL, 0, 0, NULL, NULL},
};
/* source d'événements HID (personnalité IOHIDSystem d'IOHIDFamily.kext) */
static const struct prop hid_plugins[] = {
    P_STR("0516B563-B15B-11DA-96EB-0014519758EF", "IOHIDFamily.kext/Contents/PlugIns/IOHIDNXEventRouter.plugin"),
    {NULL, 0, 0, NULL, NULL},
};
static const struct prop props_hidsystem[] = {
    P_BOOL("HIDServiceSupport", 1),
    P_DICT("IOCFPlugInTypes", hid_plugins),
    P_NUM("HIDServiceGlobalModifiersUsage", 1),
    P_NUM("PrimaryUsagePage", 0xff00),
    P_NUM("PrimaryUsage", 23),
    P_NUM("VendorID", 1452),
    P_DICT("HIDParameters", hid_params),
    P_DATA("HIDClickSpace", "\4\0\0\0\4\0\0\0", 8), /* largeur, hauteur (pixels) */
    P_NUM("HIDClickTime", 500000000),
    P_NUM("HIDKeyRepeat", 83333333),
    P_NUM("HIDInitialKeyRepeat", 500000000),
    P_NUM("HIDPointerAcceleration", 45056),
    P_NUM("HIDScrollAcceleration", 20480),
    {NULL, 0, 0, NULL, NULL},
};
static const struct prop props_none[] = {{NULL, 0, 0, NULL, NULL}};
/* Utilisateur connecté à l'écran (posé par loginwindow sur un vrai Mac) :
 * coreaudiod & co attendent une session console avant de servir. */
static struct prop props_console_user[] = {
    P_NUM("kCGSSessionUserIDKey", 0), /* en premier : rempli par utilisateur_console() */
    P_NUM("kCGSSessionGroupIDKey", 20),
    P_STR("kCGSSessionUserNameKey", "mac"),
    P_STR("kCGSessionLongUserNameKey", "mac"),
    P_BOOL("kCGSSessionOnConsoleKey", 1),
    P_BOOL("kCGSSessionLoginDoneKey", 1),
    P_NUM("kCGSSessionIDKey", 257),
    P_NUM("kCGSSessionAuditIDKey", 100000),
    P_NUM("kSCSecuritySessionID", 100000),
    P_NUM("kCGSSessionConsoleSetKey", 0),
    P_BOOL("kCGSessionLoginwindowSafeLogin", 0),
    {NULL, 0, 0, NULL, NULL},
};
__attribute__((constructor)) static void utilisateur_console(void) { props_console_user[0].num = getuid(); }
static const struct prop props_root[] = {
    P_ARRAY1("IOConsoleUsers", props_console_user),
    P_BOOL("IOConsoleLocked", 0),
    {NULL, 0, 0, NULL, NULL},
};

/* Carte graphique : celle de l'hôte (RTX 2070 SUPER, TU104, 10de:1e84) et
 * l'accélérateur du pilote NullMoth (kexts/NVRM/accel/Info.plist), dont
 * Metal charge le module /Library/GPUBundles/NVMTLDriver.bundle. */
static const struct prop props_gpu_pci[] = {
    P_DATA("vendor-id", "\xde\x10\0\0", 4),
    P_DATA("device-id", "\x84\x1e\0\0", 4),
    P_DATA("class-code", "\0\0\3\0", 4),
    P_STR("model", "NVIDIA GeForce RTX 2070 SUPER"),
    P_STR("IOName", "display"),
    {NULL, 0, 0, NULL, NULL},
};
/* Écran virtuel : lien vers son accélérateur (publié par IOAcceleratorFamily
 * dans un vrai système ; lu par IOAccelFindAccelerator / CoreDisplay). */
static const struct prop props_fb[] = {
    P_STR("IOAccelTypes", "IOService:/OpenMac1,1/GFX0/NVAccel"),
    P_NUM("IOAccelIndex", 0),
    P_NUM("IOAccelRevision", 2),
    P_NUM("IOFBDependentID", 0x4E56524D00000001ull),
    P_NUM("IOFBDependentIndex", 0),
    {NULL, 0, 0, NULL, NULL},
};
#define REGID(node) (0x100000000ull + (node))

/* AppleGPUWrangler (AppleGraphicsControl) : liste des GPU lue par le framework
 * GPUWrangler puis CoreDisplay. Diagnostic : OPENMAC_GPUW_MOTIF=N remplit la
 * réponse d'un motif (u32 à l'offset o = 0x10000 + o ; N dans les 4 premiers
 * octets) pour relier les champs aux accesseurs publics de GPUWrangler. */
static int32_t gpuw_method(uint32_t sel, const uint8_t *inb, uint32_t ninb, uint8_t *outb, uint32_t *noutb,
                           uint64_t ool, uint64_t *oolsize)
{
    uint32_t cap = *noutb;
    *noutb = 0;
    if (sel == 0xa0000001) { /* poignée de main : version */
        if (cap >= 4 && ninb >= 4) { memcpy(outb, inb, 4); *noutb = 4; }
        *oolsize = 0;
        return 0;
    }
    if (sel == 0xc0000001 && cap >= 38 && ninb >= 38) { /* attribut d'un GPU {u16 id, u16 commande, ...} */
        memcpy(outb, inb, 38);
        /* commande 0x0c : drapeaux du GPU (octet 6 : 0x20 discret, 0x10 intégré,
         * 0x02 amovible ; observation via GPUWranglerGPUIsDiscrete & co) */
        if (inb[2] == 0x0c) outb[6] = 0x20;
        const char *m = getenv("OPENMAC_GPUW_ATTR"); /* diagnostic : octet de remplissage à partir de l'offset 4 */
        if (m) memset(outb + 4, (int)strtol(m, NULL, 0), 34);
        const char *o = getenv("OPENMAC_GPUW_ATTR_OCTET"); /* diagnostic : « offset:valeur » */
        if (o) outb[strtol(o, NULL, 0)] = (uint8_t)strtol(strchr(o, ':') + 1, NULL, 0);
        *noutb = 38;
        return 0;
    }
    if (sel == 0xa0000002 && ool && *oolsize) {
        uint8_t *o = (uint8_t *)ool;
        const char *m = getenv("OPENMAC_GPUW_MOTIF");
        memset(o, 0, *oolsize);
        if (m) {
            for (uint64_t k = 0; k + 4 <= *oolsize; k += 4) { uint32_t v = 0x10000u + (uint32_t)k; memcpy(o + k, &v, 4); }
            uint32_t n = (uint32_t)atoi(m);
            memcpy(o, &n, 4);
            return 0;
        }
        /* En-tête de 60 octets (nombre de GPU en tête), puis 16 blocs de 568
         * octets {u16 id, u16, u32, u64 id AGDC, u64 id de registre du GPU (IOPCIDevice :
         * vendor-id/device-id y sont lus), u64 nombre de framebuffers,
         * [32] {u64 id de registre du framebuffer, u64 IOAccelIndex}, 3 x u64}
         * (encodage de type du framework GPUWrangler + observation). */
        if (*oolsize < 60 + 568) return 0;
        uint32_t n = 1;
        memcpy(o, &n, 4);
        uint8_t *g = o + 60;
        uint16_t id = 1;
        uint64_t pci = REGID(8), nfb = 1, fb = REGID(6), idx = 0;
        uint64_t agdc = REGID(12);
        memcpy(g, &id, 2);
        memcpy(g + 8, &agdc, 8); /* AGDC (AppleGraphicsDeviceControl) */
        if (getenv("OPENMAC_GPUW_FIN")) { uint64_t v[3] = {0x111, 0x222, 0x333}; memcpy(g + 544, v, 24); }
        else { uint64_t v[2] = {REGID(9), REGID(13)}; memcpy(g + 544, v, 16); }
        memcpy(g + 16, &pci, 8);
        memcpy(g + 24, &nfb, 8);
        memcpy(g + 32, &fb, 8);
        memcpy(g + 40, &idx, 8);
        return 0;
    }
    *oolsize = 0;
    return 0;
}

/* AGDC (AppleGraphicsDeviceControl) : sélecteur = commande
 * vendor_doDeviceAttribute (structures d'après NullMoth, NVRMAGDC). */
static int32_t agdc_method(uint32_t sel, const uint8_t *inb, uint32_t ninb, uint8_t *outb, uint32_t *noutb)
{
    uint32_t cap = *noutb;
    (void)inb; (void)ninb;
    *noutb = 0;
    if (sel == 1) { /* AGDCVendorInfo_t (0x2c) */
        if (cap < 0x2c) return (int32_t)0xe00002c2;
        memset(outb, 0, 0x2c);
        uint32_t v = 0x30000, vid = 0x10de, cls = 2;
        memcpy(outb, &v, 4);
        memcpy(outb + 4, "NVIDIA", 6);
        memcpy(outb + 0x24, &vid, 4);
        memcpy(outb + 0x28, &cls, 4);
        *noutb = 0x2c;
        return 0;
    }
    if (sel == 0x980) { /* AGDCGPUCapability_t (0xdc) : ports, compteurs, carte, framebuffers */
        if (cap < 0xdc) return (int32_t)0xe00002c2;
        memset(outb, 0, 0xdc);
        uint64_t ports = 1ull << 1, pci = REGID(8), fb = REGID(6);
        uint32_t one = 1;
        memcpy(outb, &ports, 8);
        for (int k = 0; k < 5; k++) memcpy(outb + 32 + 4 * k, &one, 4); /* countA..D, maxFramebuffers */
        memcpy(outb + 52, &pci, 8);
        memcpy(outb + 60, &fb, 8);
        *noutb = 0xdc;
        return 0;
    }
    if (sel == 0x10) return 0; /* (?, entrée 8 octets) : accepté */
    if (sel == 0x921) { /* AGDCLinkConfig_t (0xb0) : timing de la sortie (agencement : NullMoth, nvrm-agdc-k5.h) */
        if (cap < 0xb0 || ninb < 0xb0) return (int32_t)0xe00002c2;
        int32_t id;
        memcpy(&id, inb, 4);
        if (id != 0) return (int32_t)0xe00002c2;
        memset(outb, 0, 0xb0);
        int32_t gid = -1;
        const struct ecran_mode *em = ecran_mode();
        uint64_t flags = 0xb, clk = em->clk;
        uint32_t t[] = {em->w, em->hblank, em->hfp, em->hsw, em->h, em->vblank, em->vfp, em->vsw};
        uint16_t enc[] = {1, 2, 1, 1};
        uint32_t one = 1;
        memcpy(outb, &id, 4);
        memcpy(outb + 4, &gid, 4);
        memcpy(outb + 8, &flags, 8);
        for (int k = 0; k < 3; k++) memcpy(outb + 44 + 8 * k, &clk, 8);
        memcpy(outb + 68, t, sizeof t);
        memcpy(outb + 116, &one, 4); /* synchros positives */
        memcpy(outb + 124, &one, 4);
        memcpy(outb + 132, &one, 4); /* numLinks */
        memcpy(outb + 140, enc, sizeof enc);
        memcpy(outb + 0xa4, &one, 4); /* port 1, flux 0 */
        memcpy(outb + 0xac, &one, 4); /* état */
        *noutb = 0xb0;
        return 0;
    }
    LOG(1, "AGDC : commande %#x non gérée (sortie %u octets)\n", sel, cap);
    return (int32_t)0xe00002c7;
}

static const struct prop props_iopclient[] = {
    P_NUM("IOAccelIndex", 0),
    {NULL, 0, 0, NULL, NULL},
};

/* IOSurfaceRootUserClient (table : notes/iosurface-methods.txt). Diagnostic :
 * OPENMAC_IOSURF_MOTIF=1 remplit get_limits d'un motif (u32 à l'offset o =
 * 0x10000 + o). */
static int32_t iosurf_method(uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                             uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout)
{
    uint32_t cap = *noutb;
    if (!(sel == 0 && getenv("OPENMAC_IOSURF_CREER_MOTIF"))) {
        bool handled;
        int32_t r = iosurface_method(sel, in, nin, inb, ninb, outb, noutb, out, nout, &handled);
        if (handled) return r;
    }
    *noutb = 0;
    *nout = 0;
    if (sel == 13) { /* get_limits -> 40 octets */
        if (cap < 40) return (int32_t)0xe00002c2;
        /* {u32 masque d'alignement des décalages, u32 masque d'alignement des
         * lignes, u64 octets par ligne max, u64 largeur max, u64 hauteur max,
         * u32 version (16 bits hauts = 1 exigés par le framework), u32 ?}
         * (observation : tests/iosurf.c) */
        memset(outb, 0, 40);
        uint32_t offmask = 0xfff, bprmask = 0x3f, version = 0x10000;
        uint64_t bprmax = 0x80000000ull, wmax = 32768, hmax = 32768;
        memcpy(outb, &offmask, 4);
        memcpy(outb + 4, &bprmask, 4);
        memcpy(outb + 8, &bprmax, 8);
        memcpy(outb + 16, &wmax, 8);
        memcpy(outb + 24, &hmax, 8);
        memcpy(outb + 32, &version, 4);
        const char *m = getenv("OPENMAC_IOSURF_MOTIF");
        uint32_t from = m ? (uint32_t)strtoul(m, NULL, 0) : 40; /* motif à partir de cet offset */
        if (m && from == 1) from = 0;
        for (uint32_t k = from; k < 40; k += 4) { uint32_t v = 0x10000u + k; memcpy(outb + k, &v, 4); }
        if (getenv("OPENMAC_IOSURF_VERSION")) { uint32_t v = (uint32_t)strtoul(getenv("OPENMAC_IOSURF_VERSION"), NULL, 0); memcpy(outb + 32, &v, 4); }
        *noutb = 40;
        return 0;
    }
    if (sel == 0 && getenv("OPENMAC_IOSURF_CREER_MOTIF")) { /* observation : résultat rempli d'un motif */
        uint32_t n = cap < 3176 ? cap : 3176;
        const char *m = getenv("OPENMAC_IOSURF_CREER_MOTIF"); /* « motif » ou liste « offset:valeur,... » */
        memset(outb, 0, n);
        if (!strncmp(m, "motif", 5)) { /* « motif » ou « motif:début-fin » */
            uint32_t a0 = 0, a1 = n;
            if (m[5] == ':') { a0 = (uint32_t)strtoul(m + 6, NULL, 0); const char *t = strchr(m, '-'); if (t) a1 = (uint32_t)strtoul(t + 1, NULL, 0); }
            for (uint32_t k = a0; k + 4 <= n && k < a1; k += 4) { uint32_t v = 0x10000u + k; memcpy(outb + k, &v, 4); }
            m = strchr(m, ','); /* puis des valeurs « offset:valeur » éventuelles */
            m = m ? m + 1 : "";
        }
        for (const char *q = m; q && *q;) {
                char *e;
                unsigned long off = strtoul(q, &e, 0);
                if (*e != ':') break;
                uint64_t v = strtoull(e + 1, &e, 0);
                if (off + 8 <= n) memcpy(outb + off, &v, v >> 32 ? 8 : 4);
                q = *e == ',' ? e + 1 : e;
                if (*e != ',') break;
            }
        *noutb = n;
        LOG(1, "IOSurface : création (motif), %u scalaire(s) [%#lx], %u octets de propriétés, sortie %u\n",
            nin, nin ? (unsigned long)in[0] : 0ul, ninb, cap);
        return 0;
    }
    if (sel == 19) { /* s_log(texte) */
        LOG(1, "IOSurface : journal « %.*s »\n", (int)(ninb && inb[ninb - 1] == 0 ? ninb - 1 : ninb), (const char *)inb);
        return 0;
    }
    LOG(1, "IOSurface : méthode %u non gérée\n", sel);
    return (int32_t)0xe00002c7;
}

/* Moniteur virtuel (IODisplayConnect -> AppleDisplay) : IOGraphicsLib ne
 * considère un écran en ligne que si un IODisplay est sous le framebuffer
 * (IODisplayForFramebuffer). EDID 1.3 généré pour le mode de fb.c (OPENMAC_RESOLUTION),
 * fabricant « OMC », nom « OpenMac ». */
static uint8_t edid_tampon[128];
static const struct prop props_monitor[] = {
    P_DATA("IODisplayEDID", (const char *)edid_tampon, 128), /* rempli par ecran_edid() */
    P_NUM("DisplayVendorID", 15779),
    P_NUM("DisplayProductID", 1),
    P_NUM("DisplaySerialNumber", 1),
    P_NUM("IODisplayConnectFlags", 0),
    {NULL, 0, 0, NULL, NULL},
};
static const struct prop props_nvaccel[] = {
    P_STR("IOClass", "NVAccel"),
    P_STR("IOProviderClass", "IOPCIDevice"),
    P_STR("IOMatchCategory", "IOAccelerator"),
    P_STR("MetalPluginName", "../../../Library/GPUBundles/NVMTLDriver"),
    P_STR("MetalPluginClassName", "NVMTLDevice"),
    P_STR("CFBundleIdentifier", "com.nullmoth.NVAccel"),
    /* publiées par IOAcceleratorFamily2 / NVAccel (valeurs de populateAccelConfig) */
    P_NUM("AccelCaps", 15),
    P_NUM("IOAccelIndex", 0),
    P_NUM("IOAccelRevision", 2),
    P_NUM("IOVARendererID", 0x01020001),
    P_NUM("NVAccelSurfaceWait", 1),
    {NULL, 0, 0, NULL, NULL},
};

/* Activité des disques (Moniteur d'activité) : un pilote unique pour tous, compteurs relus à chaque demande */
static struct prop stats_disque[] = {
    P_NUM("Operations (Read)", 0),
    P_NUM("Bytes (Read)", 0),
    P_NUM("Operations (Write)", 0),
    P_NUM("Bytes (Write)", 0),
    {NULL, 0, 0, NULL, NULL},
};
static const struct prop props_disque[] = {
    P_DICT("Statistics", stats_disque),
    {NULL, 0, 0, NULL, NULL},
};
#define NOEUD_DISQUE 16
static void disque_relire(int node)
{
    uint64_t v[4];
    if (node != NOEUD_DISQUE) return;
    activite_disques(v);
    for (int i = 0; i < 4; i++) stats_disque[i].num = v[i];
}

struct ionode { const char *cls, *name; int parent; const struct prop *props; };
static struct ionode nodes[] = {
    {"IORegistryEntry", "Root", -1, props_root},
    {"IOPlatformExpertDevice", "OpenMac1,1", 0, props_none},
    {"IOResources", "IOResources", 0, props_none},
    {"IOHIDSystem", "IOHIDSystem", 2, props_hidsystem},
    {"AppleGPUWrangler", "AppleGPUWrangler", 2, props_none},
    {"IOSurfaceRoot", "IOSurfaceRoot", 2, props_none},
    {"NVRMNVDAFramebuffer", "display", 8, props_fb}, /* enfant de la carte, comme NVRMFB */
    {"IODisplayWrangler", "IODisplayWrangler", 2, props_none},
    {"IOPCIDevice", "GFX0", 1, props_gpu_pci},
    {"NVAccel", "NVAccel", 8, props_nvaccel},
    {"IODisplayConnect", "display0", 6, props_none},
    {"AppleDisplay", "AppleDisplay", 10, props_monitor},
    {"NVDADeviceControl", "AGDC", 8, props_none},
    {"IOPresentmentClient", "IOPresentmentClient", 9, props_iopclient},
    {"IOPowerConnection", "IOPowerConnection", 0, props_none},   /* 14 : plan IOPower */
    {"IOPMrootDomain", "IOPMrootDomain", 14, props_none},        /* 15 : gestion d'énergie */
    {"IOBlockStorageDriver", "IOBlockStorageDriver", 1, props_disque}, /* NOEUD_DISQUE */
    {"AppleKeyStore", "AppleKeyStore", 2, props_none},           /* puce de sécurité : cles.c, pour secd seulement */
};
#define N_NODES ((int)(sizeof nodes / sizeof nodes[0]))

static bool conforms(const char *cls, const char *want)
{
    while (cls) {
        if (!strcmp(cls, want)) return true;
        const char *up = NULL;
        for (size_t i = 0; i < sizeof classes / sizeof classes[0]; i++)
            if (!strcmp(classes[i].cls, cls)) up = classes[i].super;
        cls = up;
    }
    return false;
}

/* Nœud désigné par un chemin « Plan:/a/b » (seul le plan IOService est
 * présenté) ; -1 si absent. */
static int node_from_path(const char *path)
{
    const char *p = strchr(path, ':');
    if (!p) return -1;
    p++;
    int cur = 0;
    while (*p == '/') p++;
    while (*p) {
        size_t n = strcspn(p, "/");
        int next = -1;
        for (int i = 0; i < N_NODES && next < 0; i++)
            if (nodes[i].parent == cur && strlen(nodes[i].name) == n && !strncmp(nodes[i].name, p, n) &&
                (strcmp(nodes[i].cls, "AppleKeyStore") || cles_utilisable())) next = i;
        if (next < 0) return -1;
        cur = next;
        p += n;
        while (*p == '/') p++;
    }
    return cur;
}

/* Critères de recherche : seules les clés usuelles sont comprises ; une clé
 * inconnue fait échouer la recherche (et est signalée). */
/* pkey/pval : IOPropertyMatch à une seule propriété booléenne ou numérique */
struct match { char cls[128], name[128], other[128], pkey[128]; uint64_t id, pval; char ptype; bool has_id; };

/* Valeur de <key>k</key><string>v</string> dans un dictionnaire XML. */
static void xml_get(const char *x, const char *k, char *out, size_t cap)
{
    char pat[160];
    snprintf(pat, sizeof pat, "<key>%s</key>", k);
    const char *p = strstr(x, pat);
    out[0] = 0;
    if (!p) return;
    p += strlen(pat);
    while (*p == ' ' || *p == '\n' || *p == '\t') p++;
    const char *open = strchr(p, '>'), *close = open ? strchr(open, '<') : NULL;
    if (open && close && !strncmp(p, "<string", 7)) snprintf(out, cap, "%.*s", (int)(close - open - 1), open + 1);
}

static void match_parse(const uint8_t *buf, uint32_t n, struct match *m)
{
    memset(m, 0, sizeof *m);
    if (n && buf[0] == '<') {
        char x[4096];
        snprintf(x, sizeof x, "%.*s", (int)n, (const char *)buf);
        xml_get(x, "IOProviderClass", m->cls, sizeof m->cls);
        xml_get(x, "IONameMatch", m->name, sizeof m->name);
        for (const char *p = x; (p = strstr(p, "<key>")); p += 5) {
            char k[128];
            sscanf(p + 5, "%127[^<]", k);
            if (strcmp(k, "IOProviderClass") && strcmp(k, "IONameMatch") && !m->other[0])
                snprintf(m->other, sizeof m->other, "%s", k);
        }
        return;
    }
    /* binaire : dictionnaire racine de paires symbole -> chaîne */
    if (n < 8 || buf[0] != 0xd3) return;
    const uint32_t *p = (const uint32_t *)(buf + 4), *end = (const uint32_t *)(buf + (n & ~3u));
    uint32_t key = *p++;
    if ((key & OSS_TYPE) != OSS_DICT) return;
    uint32_t count = key & OSS_LEN;
    for (uint32_t i = 0; i < count && p < end; i++) {
        uint32_t kk = *p++, kl = kk & OSS_LEN;
        const char *k = (const char *)p;
        p += (kl + 3) / 4;
        if (p >= end) return;
        uint32_t vk = *p++, vl = vk & OSS_LEN, t = vk & OSS_TYPE;
        const char *v = (const char *)p;
        if (!strcmp(k, "IOPropertyMatch") && t == OSS_DICT && vl == 1 && p + 2 < end) {
            uint32_t l = *p++ & OSS_LEN;
            const char *pk = (const char *)p;
            p += (l + 3) / 4;
            if (p >= end) return;
            uint32_t pv = *p++;
            snprintf(m->pkey, sizeof m->pkey, "%.*s", (int)strnlen(pk, l), pk);
            if ((pv & OSS_TYPE) == OSS_BOOL) { m->ptype = 'b'; m->pval = pv & OSS_LEN; continue; }
            if ((pv & OSS_TYPE) == OSS_NUMBER && p + 2 <= end) { m->ptype = 'n'; memcpy(&m->pval, p, 8); p += 2; continue; }
            snprintf(m->other, sizeof m->other, "%s", k);
            return;
        }
        if (t == OSS_NUMBER) p += 2;
        else if (t == OSS_SYMBOL || t == OSS_STRING || t == OSS_DATA) p += (vl + 3) / 4;
        else if (t != OSS_BOOL && !m->other[0]) { snprintf(m->other, sizeof m->other, "%s", k); return; }
        if (!strcmp(k, "IORegistryEntryID") && t == OSS_NUMBER) {
            m->has_id = true;
            memcpy(&m->id, v, 8);
            continue;
        }
        if (!strcmp(k, "IOProviderClass") && (t == OSS_STRING || t == OSS_SYMBOL))
            snprintf(m->cls, sizeof m->cls, "%.*s", (int)strnlen(v, vl), v);
        else if (!strcmp(k, "IONameMatch") && (t == OSS_STRING || t == OSS_SYMBOL))
            snprintf(m->name, sizeof m->name, "%.*s", (int)strnlen(v, vl), v);
        else if (!m->other[0])
            snprintf(m->other, sizeof m->other, "%s", k);
    }
}

/* Nœuds correspondant aux critères (au plus cap). */
static int match_nodes(const struct match *m, int *out, int cap)
{
    int n = 0;
    if (m->other[0]) return 0;
    for (int i = 1; i < N_NODES && n < cap; i++) {
        if (m->cls[0] && !conforms(nodes[i].cls, m->cls)) continue;
        if (m->name[0] && strcmp(nodes[i].name, m->name)) continue;
        if (m->has_id && 0x100000000ull + (uint64_t)i != m->id) continue;
        if (!m->cls[0] && !m->name[0] && !m->has_id) continue;
        if (m->ptype) {
            const struct prop *pp = nodes[i].props;
            while (pp->key && strcmp(pp->key, m->pkey)) pp++;
            if (!pp->key || pp->type != m->ptype || pp->num != m->pval) continue;
        }
        /* expérience : machine sans accélérateur graphique (rendu logiciel) */
        const char *sa = getenv("OPENMAC_SANS_ACCEL");
        if (sa && *sa && strcmp(sa, "0") &&
            (conforms(nodes[i].cls, "IOAccelerator") || !strcmp(nodes[i].cls, "IOPresentmentClient"))) continue;
        if (!strcmp(nodes[i].cls, "AppleKeyStore") && !cles_utilisable()) continue;
        out[n++] = i;
    }
    return n;
}

static int do_match(const uint8_t *buf, uint32_t n, int *out, int cap)
{
    struct match m;
    match_parse(buf, n, &m);
    int k = match_nodes(&m, out, cap);
    char desc[1024];
    oss_describe(buf, n, desc, sizeof desc);
    LOG(1, "IOKit : recherche %s -> %d%s%s\n", desc, k, m.other[0] ? " (clé non gérée : " : "",
        m.other[0] ? m.other : "");
    if (m.other[0]) LOG(1, ")\n");
    return k;
}

/* ---- écriture OSSerialize binaire ---- */

struct ossw { uint8_t *p; size_t n, cap; };

static void w32(struct ossw *w, uint32_t v)
{
    if (w->n + 4 <= w->cap) memcpy(w->p + w->n, &v, 4);
    w->n += 4;
}
static void wbytes(struct ossw *w, const void *d, uint32_t len)
{
    if (w->n + ((len + 3) & ~3u) <= w->cap) {
        memset(w->p + w->n, 0, (len + 3) & ~3u);
        memcpy(w->p + w->n, d, len);
    }
    w->n += (len + 3) & ~3u;
}

static void oss_dict(struct ossw *w, const struct prop *d, bool last);

static void oss_val(struct ossw *w, const struct prop *v, bool last)
{
    uint32_t end = last ? OSS_END : 0;
    switch (v->type) {
    case 'n': w32(w, OSS_NUMBER | end | 64); w32(w, (uint32_t)v->num); w32(w, (uint32_t)(v->num >> 32)); break;
    case 'b': w32(w, OSS_BOOL | end | (v->num ? 1 : 0)); break;
    case 's': { uint32_t l = (uint32_t)strlen(v->str); w32(w, OSS_STRING | end | l); wbytes(w, v->str, l); break; }
    case 'd': oss_dict(w, v->sub, last); break;
    case 'x': w32(w, OSS_DATA | end | (uint32_t)v->num); wbytes(w, v->str, (uint32_t)v->num); break;
    case 'a': w32(w, OSS_ARRAY | end | 1); oss_dict(w, v->sub, true); break;
    }
}

static void oss_dict(struct ossw *w, const struct prop *d, bool last)
{
    uint32_t n = 0;
    while (d[n].key) n++;
    w32(w, OSS_DICT | (last ? OSS_END : 0) | n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t l = (uint32_t)strlen(d[i].key) + 1;
        w32(w, OSS_SYMBOL | l);
        wbytes(w, d[i].key, l);
        oss_val(w, &d[i], i + 1 == n);
    }
}

/* Sérialise une valeur (ou tout le dictionnaire si v == NULL). */
static size_t oss_serialize(int node, const struct prop *v, uint8_t *buf, size_t cap)
{
    struct ossw w = {buf, 0, cap};
    disque_relire(node);
    w32(&w, 0x000000d3);
    if (v) oss_val(&w, v, true);
    else oss_dict(&w, nodes[node].props, true);
    return w.n;
}

static const struct prop *prop_find(int node, const char *key)
{
    for (const struct prop *p = nodes[node].props; p->key; p++)
        if (!strcmp(p->key, key)) return p;
    return NULL;
}

/* ---- objets ---- */

enum { IO_MASTER = 1, IO_ENTRY, IO_ITER, IO_CONNECT };
struct ioobj { uint32_t port; int kind; int node; int items[64]; int n, pos; uint32_t type; int hostfd, macfd; };
static struct ioobj objs[1024];
static int n_objs;
static uint32_t master_port;

static struct ioobj *obj_of(uint32_t port)
{
    for (int i = 0; i < n_objs; i++)
        if (objs[i].port == port) return &objs[i];
    return NULL;
}

static struct ioobj *obj_new(int kind, int node)
{
    if (n_objs >= (int)(sizeof objs / sizeof objs[0])) return NULL;
    struct ioobj *o = &objs[n_objs++];
    memset(o, 0, sizeof *o);
    o->kind = kind;
    o->node = node;
    o->port = ipc_kobject_new(KOBJ_IOKIT);
    o->hostfd = o->macfd = -1;
    return o;
}

int64_t iokit_trap(uint32_t conn, uint32_t index, const uint64_t p[6])
{
    struct ioobj *o = obj_of(conn);
    if (o && o->kind == IO_CONNECT && o->node >= 0 && !strcmp(nodes[o->node].cls, "IOSurfaceRoot"))
        return iosurface_trap(index, p);
    LOG(1, "IOKit : piège %u sur %#x non géré (%#lx, %#lx, %#lx)\n", index, conn, p[0], p[1], p[2]);
    return 0xe00002c7;
}

/* Un même objet du registre garde le même nom de port dans la tâche, comme
 * sous XNU (ipc_kobject) : les bibliothèques s'en servent comme clé (CoreDisplay
 * range ses écrans dans un dictionnaire indexé par io_service_t). */
static struct ioobj *entry_obj(int node)
{
    for (int i = 0; i < n_objs; i++)
        if (objs[i].kind == IO_ENTRY && objs[i].node == node) return &objs[i];
    return obj_new(IO_ENTRY, node);
}

/* Passage d'un objet du registre d'un processus à l'autre (pont) : comme XNU
 * réunit les droits d'envoi vers un même ipc_kobject sous un seul nom, le
 * récepteur retrouve son propre nom pour ce nœud (SkyLight compare ainsi le
 * port de l'accélérateur d'un écran, reçu de WindowServer, à celui de Metal). */
int iokit_entry_node(uint32_t port)
{
    struct ioobj *o = obj_of(port);
    return o && o->kind == IO_ENTRY ? o->node : -1;
}
uint32_t iokit_entry_port(int node)
{
    for (int i = 0; i < n_objs; i++)
        if (objs[i].kind == IO_ENTRY && objs[i].node == node) return objs[i].port;
    return 0;
}
void iokit_entry_set_port(int node, uint32_t port)
{
    if (node < 0 || node >= N_NODES) return;
    for (int i = 0; i < n_objs; i++)
        if (objs[i].kind == IO_ENTRY && objs[i].node == node) { objs[i].port = port; return; }
    if (n_objs >= (int)(sizeof objs / sizeof objs[0])) return;
    struct ioobj *o = &objs[n_objs++];
    memset(o, 0, sizeof *o);
    o->kind = IO_ENTRY;
    o->node = node;
    o->port = port;
    o->hostfd = o->macfd = -1;
}

uint32_t iokit_master_port(void)
{
    if (!master_port) {
        struct ioobj *o = obj_new(IO_MASTER, -1);
        master_port = o ? o->port : 0;
    }
    return master_port;
}

/* ---- réponses MIG ---- */

struct hdr { uint32_t bits, size, remote, local, voucher; int32_t id; };

static uint32_t r_code(const struct hdr *h, void *out, int32_t code)
{
    struct hdr r = {18u << 8, 36, 0, h->local, 0, h->id + 100};
    memcpy(out, &r, 24);
    static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy((uint8_t *)out + 24, ndr, 8);
    memcpy((uint8_t *)out + 32, &code, 4);
    return 36;
}

/* Réponse complexe : un port (droit d'envoi), suivi de NDR + extra. */
static uint32_t r_port(const struct hdr *h, void *out, uint32_t port, const void *extra, uint32_t n)
{
    struct hdr r = {0x80000000u | (18u << 8), 40 + (n ? 8 + n : 0), 0, h->local, 0, h->id + 100};
    memcpy(out, &r, 24);
    uint8_t *b = out;
    uint32_t one = 1;
    memcpy(b + 24, &one, 4);
    memset(b + 28, 0, 12);
    memcpy(b + 28, &port, 4);
    b[38] = 17; /* MACH_MSG_TYPE_PORT_SEND */
    if (n) {
        static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(b + 40, ndr, 8);
        memcpy(b + 48, extra, n);
    }
    return r.size;
}

/* Réponse : code + entier 32 ou 64 bits. */
static uint32_t r_int(const struct hdr *h, void *out, uint64_t v, int bytes)
{
    r_code(h, out, 0);
    memcpy((uint8_t *)out + 36, &v, (size_t)bytes);
    ((uint32_t *)out)[1] = 36 + (uint32_t)bytes;
    return 36 + (uint32_t)bytes;
}

/* Réponse : code + chaîne MIG (décalage, longueur avec NUL, octets). */
static uint32_t r_str(const struct hdr *h, void *out, const char *str)
{
    uint32_t len = (uint32_t)strlen(str) + 1, pad = (len + 3) & ~3u, zero = 0;
    r_code(h, out, 0);
    uint8_t *o = (uint8_t *)out + 36;
    memcpy(o, &zero, 4);
    memcpy(o + 4, &len, 4);
    memset(o + 8, 0, pad);
    memcpy(o + 8, str, len);
    ((uint32_t *)out)[1] = 44 + pad;
    return 44 + pad;
}

/* Chaîne MIG d'une requête à partir de l'octet off (décalage, longueur, octets). */
static void req_str(const uint8_t *b, uint32_t size, uint32_t off, char *out, size_t cap)
{
    uint32_t n = 0;
    if (off + 8 <= size) memcpy(&n, b + off + 4, 4);
    if (off + 8 + n > size) n = size > off + 8 ? size - off - 8 : 0;
    snprintf(out, cap, "%.*s", (int)strnlen((const char *)b + off + 8, n), (const char *)b + off + 8);
}

static void node_path(int node, char *out, size_t cap)
{
    if (node <= 0) { snprintf(out, cap, "IOService:"); return; }
    node_path(nodes[node].parent, out, cap);
    size_t l = strlen(out);
    snprintf(out + l, cap - l, "/%s", nodes[node].name);
}

static bool is_fb(int node) { return conforms(nodes[node].cls, "IOFramebuffer"); }
/* connexion « système d'événements » d'IOHIDSystem (kIOHIDEventSystemConnectType) */
static bool is_hid_events(const struct ioobj *o)
{
    return o && o->kind == IO_CONNECT && o->type == 3 && o->node >= 0 && !strcmp(nodes[o->node].cls, "IOHIDSystem");
}

/* Projections de la mémoire de la carte (io_connect_map_memory), pour pouvoir les retirer. */
static struct { uint64_t a, l; } projections[8192];
static pthread_mutex_t projections_m = PTHREAD_MUTEX_INITIALIZER;
static void projection_notee(uint64_t a, uint64_t l)
{
    pthread_mutex_lock(&projections_m);
    /* une ancienne projection au même endroit a forcément disparu : l'oublier,
     * sinon on retirerait plus tard une taille périmée (et la mémoire voisine) */
    for (int i = 0; i < 8192; i++)
        if (projections[i].a && projections[i].a < a + l && a < projections[i].a + projections[i].l) projections[i].a = 0;
    for (int i = 0; i < 8192; i++)
        if (!projections[i].a) { projections[i].a = a; projections[i].l = l; break; }
    pthread_mutex_unlock(&projections_m);
}
static uint64_t projection_oubliee(uint64_t a)
{
    uint64_t l = 0;
    pthread_mutex_lock(&projections_m);
    for (int i = 0; i < 8192 && !l; i++)
        if (a && projections[i].a == a) { l = (projections[i].l + 4095) & ~4095ull; projections[i].a = 0; }
    pthread_mutex_unlock(&projections_m);
    return l;
}

/* Notifications du display pipe (request_notify, appel asynchrone) : message
 * « fin d'opération asynchrone » de XNU (IOUserClient::_sendAsyncResult64) :
 * en-tête, OSNotificationHeader64 {taille, type 150, références[8] (la
 * première à zéro)}, résultat, arguments 64 bits. */
static uint32_t pipe_wake;
static uint64_t pipe_ref[8];

void iokit_pipe_notify(int32_t result, const uint64_t *args, uint32_t n)
{
    if (!pipe_wake || n > 16) return;
    uint8_t m[24 + 8 + 64 + 4 + 8 * 16];
    uint32_t total = 24 + 8 + 64 + 4 + 8 * n;
    memset(m, 0, sizeof m);
    uint32_t hdr[6] = {17u << 8, total, 0, pipe_wake, 0, 53};
    memcpy(m, hdr, 24);
    uint32_t nh[2] = {4 + 8 * n, 150};
    memcpy(m + 24, nh, 8);
    memcpy(m + 32 + 8, pipe_ref + 1, 56);
    memcpy(m + 96, &result, 4);
    memcpy(m + 100, args, 8 * n);
    LOG(2, "display pipe : notification (%u argument(s), premier %#lx)\n", n, n ? args[0] : 0);
    ipc_post_kernel_msg(pipe_wake, m, total);
}

/* Notification d'intérêt, au format de IOServiceMessageUserNotification::handler
 * (XNU, IOUserClient.cpp) : en-tête complexe d'identifiant 53, descripteur du
 * service, OSNotificationHeader64 {taille, type 160, référence}, puis
 * IOServiceInterestContent64 {type de message, arguments}. */
static void interest_send(uint32_t wake, uint32_t notif, int node, const uint8_t *ref, uint32_t nref,
                          uint32_t msgtype, const void *args, uint32_t argsize)
{
    uint8_t m[256];
    memset(m, 0, sizeof m);
    struct ioobj *svc = entry_obj(node);
    /* référence toujours complétée à 8 entrées (zreference de XNU) */
    uint32_t refsz = 64, total = 40 + 8 + refsz + 4 + ((argsize + 3) & ~3u);
    uint32_t bits = 0x80000000u | (17u << 8) | 17u; /* complexe ; local : PORT_SEND ; distant : MOVE_SEND */
    uint32_t id = 53, one = 1, extra = 64, type = 160u | ((argsize & 3u) << 30);
    memcpy(m, &bits, 4);
    memcpy(m + 4, &total, 4);
    memcpy(m + 8, &notif, 4);
    memcpy(m + 12, &wake, 4);
    memcpy(m + 20, &id, 4);
    memcpy(m + 24, &one, 4);
    uint32_t sp = svc ? svc->port : 0;
    memcpy(m + 28, &sp, 4);
    m[38] = 17; /* MOVE_SEND */
    m[39] = 0;  /* MACH_MSG_PORT_DESCRIPTOR */
    memcpy(m + 40, &extra, 4);
    memcpy(m + 44, &type, 4);
    memcpy(m + 48, ref, 8 * (nref < 8 ? nref : 8));
    memcpy(m + 48 + refsz, &msgtype, 4);
    memcpy(m + 52 + refsz, args, argsize);
    LOG(1, "IOKit : notification %#x à %s (port %#x, %u références, rappel %#lx)\n", msgtype, nodes[node].name, wake, nref, nref > 1 ? ((const uint64_t *)ref)[1] : 0);
    ipc_port_mod_refs(notif, 0, 1); /* le message porte une référence d'envoi de l'objet de notification */
    ipc_post_kernel_msg(wake, m, total);
}

/* Propriétés posées par les clients (set_properties) : valeur sérialisée
 * (sans signature) par nœud et clé. */
struct dynprop { int node; char key[96]; uint8_t val[4096]; size_t len; };
static struct dynprop dyn[128];
static int n_dyn;

/* Fin d'une valeur sérialisée (NULL si tronquée). */
static const uint32_t *oss_skip(const uint32_t *p, const uint32_t *end)
{
    if (p >= end) return NULL;
    uint32_t key = *p++, len = key & OSS_LEN;
    switch (key & OSS_TYPE) {
    case OSS_DICT: case OSS_ARRAY: case OSS_SET: {
        uint32_t n = (key & OSS_TYPE) == OSS_DICT ? 2 * len : len;
        for (uint32_t i = 0; i < n && p; i++) p = oss_skip(p, end);
        return p;
    }
    case OSS_NUMBER: return p + 2 <= end ? p + 2 : NULL;
    case OSS_SYMBOL: case OSS_STRING: case OSS_DATA: return p + (len + 3) / 4 <= end ? p + (len + 3) / 4 : NULL;
    default: return p;
    }
}

static void dyn_set_all(int node, const uint8_t *buf, uint32_t n)
{
    if (n < 8 || buf[0] != 0xd3) return;
    const uint32_t *p = (const uint32_t *)(buf + 4), *end = (const uint32_t *)(buf + (n & ~3u));
    uint32_t key = *p++;
    if ((key & OSS_TYPE) != OSS_DICT) return;
    for (uint32_t i = 0; i < (key & OSS_LEN) && p < end; i++) {
        uint32_t kk = *p++, kl = kk & OSS_LEN;
        char k[96];
        snprintf(k, sizeof k, "%.*s", (int)strnlen((const char *)p, kl), (const char *)p);
        p += (kl + 3) / 4;
        const uint32_t *v = p;
        p = oss_skip(p, end);
        if (!p) return;
        size_t vl = (size_t)((const uint8_t *)p - (const uint8_t *)v);
        struct dynprop *d = NULL;
        for (int j = 0; j < n_dyn && !d; j++)
            if (dyn[j].node == node && !strcmp(dyn[j].key, k)) d = &dyn[j];
        if (!d && n_dyn < 128) d = &dyn[n_dyn++];
        if (!d || vl > sizeof d->val) continue;
        d->node = node;
        snprintf(d->key, sizeof d->key, "%s", k);
        memcpy(d->val, v, vl);
        d->len = vl;
        ((uint32_t *)d->val)[0] |= OSS_END; /* valeur seule : dernier élément */
    }
}

static const struct dynprop *dyn_get(int node, const char *key)
{
    for (int j = 0; j < n_dyn; j++)
        if (dyn[j].node == node && !strcmp(dyn[j].key, key)) return &dyn[j];
    return NULL;
}

/* Réponse des routines *_bin(_buf) : données copiées dans le tampon du client
 * s'il suffit (même espace mémoire), sinon envoyées en mémoire hors ligne. */
static uint32_t r_props(const struct hdr *h, void *out, const uint8_t *data, size_t len, uint64_t buf, uint64_t bufsize,
                        bool with_size)
{
    uint64_t addr = 0;
    uint32_t cnt = 0;
    if (buf && len <= bufsize && !t_distant) {
        memcpy((void *)buf, data, len);
    } else {
        void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return r_code(h, out, (int32_t)0xe00002bd);
        memcpy(m, data, len);
        addr = (uint64_t)m;
        cnt = (uint32_t)len;
    }
    uint8_t *b = out;
    uint32_t total = 24 + 4 + 16 + 8 + (with_size ? 8 : 0) + 4;
    struct hdr r = {0x80000000u | (18u << 8), total, 0, h->local, 0, h->id + 100};
    memcpy(b, &r, 24);
    uint32_t one = 1;
    memcpy(b + 24, &one, 4);
    memset(b + 28, 0, 16);
    memcpy(b + 28, &addr, 8);
    b[36] = 1;  /* deallocate */
    b[37] = 0;  /* MACH_MSG_PHYSICAL_COPY */
    b[39] = 1;  /* MACH_MSG_OOL_DESCRIPTOR */
    memcpy(b + 40, &cnt, 4);
    static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy(b + 44, ndr, 8);
    uint8_t *o = b + 52;
    if (with_size) {
        uint64_t sz = len;
        memcpy(o, &sz, 8);
        o += 8;
    }
    memcpy(o, &cnt, 4);
    return total;
}

/* ---- routines ---- */

static uint32_t new_iterator(const struct hdr *h, void *out, const int *items, int n)
{
    struct ioobj *it = obj_new(IO_ITER, -1);
    if (!it) return r_code(h, out, 5);
    for (int i = 0; i < n && i < 64; i++) it->items[it->n++] = items[i];
    return r_port(h, out, it->port, NULL, 0);
}

uint32_t iokit_handle(const void *msg, uint32_t size, void *reply, uint32_t cap)
{
    const struct hdr *h = msg;
    const uint8_t *b = msg;
    struct ioobj *self = obj_of(h->remote);
    if (!h->local || cap < 64) return 0;
    if (!edid_tampon[1]) memcpy(edid_tampon, ecran_edid(), 128);
    switch (h->id) {
    case 2877: { /* io_server_version -> uint64 : 20190926 (formes binaires) */
        uint8_t r[44];
        r_code(h, r, 0);
        uint64_t v = 20190926;
        memcpy(r + 36, &v, 8);
        ((uint32_t *)r)[1] = 44;
        memcpy(reply, r, 44);
        return 44;
    }
    case 2809: { /* io_registry_entry_from_path(chaîne) -> entrée */
        uint32_t n;
        memcpy(&n, b + 36, 4);
        char path[600];
        snprintf(path, sizeof path, "%.*s", (int)(n < size - 40 ? n : size - 40), (const char *)b + 40);
        int node = node_from_path(path);
        LOG(1, "IOKit : chemin %s -> %s\n", path, node >= 0 ? nodes[node].name : "absent");
        struct ioobj *o = node >= 0 ? entry_obj(node) : NULL;
        return r_port(h, reply, o ? o->port : 0, NULL, 0);
    }
    case 2804: case 2873: case 2880: case 2881: {
        /* io_service_get_matching_service(s) : forme texte XML (2804,
         * 2873) ou binaire OSSerialize (2880, 2881) -> service ou itérateur */
        uint32_t n, off = h->id == 2804 || h->id == 2873 ? 40 : 36;
        memcpy(&n, b + off - 4, 4);
        if (off + n > size) n = size - off;
        int found[64];
        int k = do_match(b + off, n, found, 64);
        if (h->id == 2873 || h->id == 2880) {
            struct ioobj *o = k ? entry_obj(found[0]) : NULL;
            return r_port(h, reply, o ? o->port : 0, NULL, 0);
        }
        return new_iterator(h, reply, found, k);
    }
    case 2810: /* io_registry_entry_get_name */
        if (!self || self->node < 0) return r_code(h, reply, 0xe00002c2);
        return r_str(h, reply, nodes[self->node].name);
    case 2800: /* io_object_get_class */
        if (!self || self->node < 0) return r_code(h, reply, 0xe00002c2);
        return r_str(h, reply, nodes[self->node].cls);
    case 2801: { /* io_object_conforms_to(classe) -> booléen */
        char c[256];
        req_str(b, size, 32, c, sizeof c);
        bool ok = self && self->node >= 0 && conforms(nodes[self->node].cls, c);
        LOG(1, "IOKit : %s conforme à %s ? %s\n", self && self->node >= 0 ? nodes[self->node].name : "?", c, ok ? "oui" : "non");
        return r_int(h, reply, ok, 4);
    }
    case 2827: { /* io_registry_get_root_entry */
        struct ioobj *o = entry_obj(0);
        return r_port(h, reply, o ? o->port : 0, NULL, 0);
    }
    case 2871: /* io_registry_entry_get_registry_entry_id -> uint64 */
        return r_int(h, reply, self && self->node >= 0 ? 0x100000000ull + (uint64_t)self->node : 0, 8);
    case 2826: { /* io_registry_entry_get_path(plan) */
        char path[512];
        if (!self || self->node < 0) return r_code(h, reply, 0xe00002c2);
        node_path(self->node, path, sizeof path);
        return r_str(h, reply, path);
    }
    case 2813: case 2814: { /* get_child_iterator / get_parent_iterator(plan) */
        int items[64], n = 0;
        if (self && self->node >= 0) {
            if (h->id == 2814) {
                if (nodes[self->node].parent >= 0) items[n++] = nodes[self->node].parent;
            } else {
                for (int i = 0; i < N_NODES && n < 64; i++)
                    if (nodes[i].parent == self->node) items[n++] = i;
            }
        }
        return new_iterator(h, reply, items, n);
    }
    case 2856: { /* io_service_get_state -> état, occupation, temps d'occupation */
        uint8_t r[56];
        r_code(h, r, 0);
        uint64_t state = 0x1e; /* enregistré, apparié, publié */
        uint32_t busy = 0;
        uint64_t t = 0;
        memcpy(r + 36, &state, 8);
        memcpy(r + 44, &busy, 4);
        memcpy(r + 48, &t, 8);
        ((uint32_t *)r)[1] = 56;
        memcpy(reply, r, 56);
        return 56;
    }
    case 2862: { /* io_service_open_extended(tâche, type ; propriétés) -> résultat, connexion */
        uint32_t type = 0;
        /* corps, descripteurs (tâche : port 12 octets ; propriétés : OOL 16), NDR, type */
        if (size >= 68) memcpy(&type, b + 24 + 4 + 12 + 16 + 8, 4);
        struct ioobj *c = self && self->node >= 0 ? obj_new(IO_CONNECT, self->node) : NULL;
        if (c) c->type = type;
        if (c && (type >> 16) == 0x4e56) { /* connexion NVRM du pilote NullMoth */
            c->hostfd = nvrm_open(type & 0xffff);
            if (c->hostfd < 0) { c->kind = 0; c = NULL; }
        }
        LOG(1, "IOKit : ouverture de %s (type %u) -> connexion %#x\n", self && self->node >= 0 ? nodes[self->node].name : "?",
            type, c ? c->port : 0);
        int32_t result = c ? 0 : (int32_t)0xe00002c2;
        return r_port(h, reply, c ? c->port : 0, &result, 4);
    }
    case 2864: { /* io_connect_unmap_memory_from_task(type, tâche, adresse) : seulement nos projections NVRM */
        uint64_t a;
        memcpy(&a, b + 52, 8);
        uint64_t l = projection_oubliee(a);
        if (l) munmap((void *)a, l);
        return r_code(h, reply, 0);
    }
    case 2863: { /* io_connect_map_memory_into_task(type, tâche, adresse, taille, options) */
        /* corps (1 descripteur : tâche), NDR, puis type, adresse, taille, options ;
         * la taille est fixée par le pilote selon le type de mémoire. */
        if (t_distant) return r_code(h, reply, (int32_t)0xe00002c7);
        uint32_t mtype, flags;
        uint64_t addr = 0, len = 0;
        const uint8_t *q = b + 48;
        memcpy(&mtype, q, 4);
        memcpy(&flags, q + 20, 4);
        int ok = self && self->hostfd >= 0 ? nvrm_map(self->hostfd, self->macfd, &addr, &len)
               : self && self->node >= 0 && is_fb(self->node) ? fb_map(mtype, &addr, &len)
               : is_hid_events(self) ? hid_map(mtype, &addr, &len) : -1;
        LOG(1, "IOKit : projection mémoire type %u de %s -> %#lx (%lu octets)\n", mtype,
            self && self->node >= 0 ? nodes[self->node].name : "?", addr, len);
        if (ok) return r_code(h, reply, (int32_t)0xe00002c2);
        if (self && self->hostfd >= 0) projection_notee(addr, len);
        uint8_t r[52];
        r_code(h, r, 0);
        memcpy(r + 36, &addr, 8);
        memcpy(r + 44, &len, 8);
        ((uint32_t *)r)[1] = 52;
        memcpy(reply, r, 52);
        return 52;
    }
    case 2865:   /* io_connect_method(sélecteur, scalaires, inband, ool...) */
    case 2866: { /* io_connect_async_method(port de réveil ; référence[n] ; puis comme 2865) :
                  * traité de façon synchrone (aucune notification envoyée pour l'instant) */
        const uint8_t *q = b + 32;
        if (h->id == 2866) {
            uint32_t rc, wake;
            memcpy(&rc, b + 48, 4);
            memcpy(&wake, b + 28, 4);
            q = b + 52 + 8 * (rc < 16 ? rc : 16);
            uint64_t ref[8] = {0};
            memcpy(ref, b + 52, 8 * (rc < 8 ? rc : 8));
            if (self && self->type == 4 && *(const uint32_t *)q == 3) { /* DisplayPipe::request_notify */
                pipe_wake = wake;
                memset(pipe_ref, 0, sizeof pipe_ref);
                memcpy(pipe_ref, b + 52, 8 * (rc < 8 ? rc : 8));
            }
            LOG(1, "IOKit : méthode asynchrone %u de %s (type %u), port de réveil %#x, %u référence(s) [%#lx %#lx %#lx %#lx]\n",
                *(const uint32_t *)q, self && self->node >= 0 ? nodes[self->node].name : "?", self ? self->type : 0,
                wake, rc, ref[0], ref[1], ref[2], ref[3]);
        }
        uint32_t sel, ns, ni, no_in, ns_out;
        memcpy(&sel, q, 4);
        memcpy(&ns, q + 4, 4);
        uint64_t sc[16] = {0};
        memcpy(sc, q + 8, 8 * (ns < 16 ? ns : 16));
        q += 8 + 8 * ns;
        memcpy(&ni, q, 4);
        const uint8_t *inband = q + 4;
        q += 4 + ((ni + 3) & ~3u);
        uint64_t ool_in, ool_in_size, ool_out, ool_out_size, ool_written = 0;
        memcpy(&ool_in, q, 8);
        memcpy(&ool_in_size, q + 8, 8);
        memcpy(&no_in, q + 16, 4);
        memcpy(&ns_out, q + 20, 4);
        memcpy(&ool_out, q + 24, 8);
        memcpy(&ool_out_size, q + 32, 8);
        if (t_distant && (ool_in || ool_out || (self && self->hostfd >= 0))) {
            LOG(0, "IOKit : méthode %#x demandée par un autre processus avec ses adresses : refusée\n", sel);
            return r_code(h, reply, (int32_t)0xe00002c7);
        }
        char args[256] = "";
        for (uint32_t i = 0; i < ns && i < 16; i++) {
            size_t l = strlen(args);
            snprintf(args + l, sizeof args - l, "%s%#lx", i ? ", " : "", sc[i]);
        }
        {
            size_t l = strlen(args);
            bool secret = self && self->node >= 0 && !strcmp(nodes[self->node].cls, "AppleKeyStore"); /* des clés : jamais au journal */
            for (uint32_t i = 0; !secret && i < ni && i < 48 && l + 4 < sizeof args; i++, l = strlen(args))
                snprintf(args + l, sizeof args - l, "%s%02x", i ? "" : "] données [", inband[i]);
        }
        LOG(1, "IOKit : méthode %#x de %s (type %u) scalaires [%s] inband %u ool %lu -> sorties %u+%u ool %lu\n", sel,
            self && self->node >= 0 ? nodes[self->node].name : "?", self ? self->type : 0, args, ni, ool_in_size, no_in,
            ns_out, ool_out_size);
        if (no_in > 4096) no_in = 4096;
        if (ns_out > 16) ns_out = 16;
        uint8_t outb[4096] = {0};
        uint64_t outs[16] = {0};
        int32_t ret = 0;
        if (self && self->node >= 0 && is_fb(self->node)) {
            ret = fb_method(sel, sc, ns, inband, ni, outb, &no_in, outs, &ns_out);
            if (ret) LOG(1, "IOKit :   -> erreur %#x\n", ret);
        } else if (is_hid_events(self)) {
            no_in = 0;
            ret = hid_method(sel, sc, ns, outs, &ns_out);
        } else if (self && self->hostfd >= 0) {
            ret = nvrm_method(self->hostfd, sel, sc, ns, inband, ni, outb, &no_in, outs, &ns_out);
            if (sel == 3 && ns) self->macfd = (int)(int64_t)sc[0];
        }
        else if (self && self->node >= 0 && self->type == 4 && sel == 2 && ool_out &&
                 conforms(nodes[self->node].cls, "IOAccelerator")) {
            /* DisplayPipe::get_capabilities_data : IOAccelDisplayPipeCapabilities sérialisé */
            static const char caps[] = "<dict><key>DisplayPipeSupported</key><true/>"
                                       "<key>TransactionsSupported</key><true/></dict>";
            if (ool_out_size >= sizeof caps) {
                memcpy((void *)ool_out, caps, sizeof caps);
                ool_written = sizeof caps;
            }
            no_in = 0;
            ns_out = 0;
            LOG(1, "accélérateur : DisplayPipe::get_capabilities_data -> %lu octets\n", ool_written);
        }
        else if (self && self->node >= 0 && conforms(nodes[self->node].cls, "IOAccelerator")) {
            ret = accel_method(self->port, self->type, sel, sc, ns, inband, ni, outb, &no_in, outs, &ns_out);
        }
        else if (self && self->node >= 0 && !strcmp(nodes[self->node].cls, "IODisplayWrangler") && self->type == 0) {
            /* IOAccelCreateAccelID (0 : allocation, 1 : libération) -> identifiant unique */
            static uint64_t next_id = 1;
            if (sel == 0 && ns_out >= 1) { outs[0] = sc[1] ? sc[1] : __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED); ns_out = 1; }
            else ns_out = 0;
            no_in = 0;
        }
        else if (self && self->node >= 0 && !strcmp(nodes[self->node].cls, "IOSurfaceRoot")) {
            ret = iosurf_method(sel, sc, ns, inband, ni, outb, &no_in, outs, &ns_out);
        }
        else if (self && self->node >= 0 && !strcmp(nodes[self->node].cls, "NVDADeviceControl")) {
            if (sel == 0x711 && ool_in && ool_out && ool_in_size == 0x196c && ool_out_size >= 0x196c) {
                /* AGDCFBGetExtendedCapability_t (0x196c) : seul le « plane scaler » (type 0x10)
                 * est décrit, d'après NullMoth (nvk5_fill_planescaler) */
                uint8_t *c = (uint8_t *)ool_out;
                uint32_t idx, typ;
                memcpy(&idx, (const void *)ool_in, 4);
                memcpy(&typ, (const uint8_t *)ool_in + 4, 4);
                if (typ != 0x10 || idx != 0) ret = (int32_t)0xe00002c7;
                else {
                    const uint32_t EW = ecran_mode()->w, EH = ecran_mode()->h;
                    const struct { uint16_t off; uint32_t v; } e[] = {
                        {0x000, 0x80004}, {0x01c, 1}, {0x024, EH}, {0x028, EW}, {0x02c, EH}, {0x030, EW},
                        {0x034, 0x70007}, {0x1a4, 1}, {0x1ac, EH}, {0x1b0, EW}, {0x1b4, EH}, {0x1b8, EW},
                        {0x1bc, 0x70007}};
                    memset(c, 0, 0x196c);
                    uint32_t one = 1;
                    memcpy(c, &idx, 4);
                    memcpy(c + 4, &typ, 4);
                    memcpy(c + 8, &one, 4);
                    for (size_t k = 0; k < sizeof e / sizeof e[0]; k++) memcpy(c + 12 + e[k].off, &e[k].v, 4);
                    ool_written = 0x196c;
                }
                no_in = 0;
                ns_out = 0;
            } else
                ret = agdc_method(sel, inband, ni, outb, &no_in);
        }
        else if (self && self->node >= 0 && !strcmp(nodes[self->node].cls, "AppleKeyStore")) {
            ret = cles_methode(sel, sc, ns, inband, ni, outb, &no_in, outs, &ns_out);
        }
        else if (self && self->node >= 0 && !strcmp(nodes[self->node].cls, "AppleGPUWrangler")) {
            ret = gpuw_method(sel, inband, ni, outb, &no_in, ool_out, &ool_out_size);
            ool_written = ool_out_size;
        }
        uint32_t pad = (no_in + 3) & ~3u, total = 36 + 4 + pad + 4 + 8 * ns_out + 8;
        if (ret) return r_code(h, reply, ret);
        if (total > cap) return r_code(h, reply, 0xe00002bc);
        r_code(h, reply, 0);
        uint8_t *o = (uint8_t *)reply + 36;
        memcpy(o, &no_in, 4);
        memset(o + 4, 0, pad);
        memcpy(o + 4, outb, no_in);
        o += 4 + pad;
        memcpy(o, &ns_out, 4);
        memcpy(o + 4, outs, 8 * ns_out);
        o += 4 + 8 * ns_out;
        memcpy(o, &ool_written, 8);
        ((uint32_t *)reply)[1] = total;
        return total;
    }
    case 2879: case 2889: { /* get_property_bin(_buf)(plan, nom, options[, buf, taille]) */
        char plane[160], prop[160];
        req_str(b, size, 32, plane, sizeof plane);
        uint32_t pn;
        memcpy(&pn, b + 36, 4);
        uint32_t off2 = 40 + ((pn + 3) & ~3u), qn;
        req_str(b, size, off2, prop, sizeof prop);
        memcpy(&qn, b + off2 + 4, 4);
        const uint8_t *q = b + off2 + 8 + ((qn + 3) & ~3u) + 4; /* après options */
        uint64_t ubuf = 0, ubufsize = 0;
        if (h->id == 2889) { memcpy(&ubuf, q, 8); memcpy(&ubufsize, q + 8, 8); }
        const struct prop *v = self && self->node >= 0 ? prop_find(self->node, prop) : NULL;
        const struct dynprop *dv = self && self->node >= 0 ? dyn_get(self->node, prop) : NULL;
        LOG(1, "IOKit : propriété %s de %s -> %s\n", prop, self && self->node >= 0 ? nodes[self->node].name : "?",
            dv ? "trouvée (posée)" : v ? "trouvée" : "absente");
        if (dv) {
            uint8_t data[4100] = {0xd3, 0, 0, 0};
            memcpy(data + 4, dv->val, dv->len);
            return r_props(h, reply, data, 4 + dv->len, ubuf, ubufsize, h->id == 2889);
        }
        if (!v) return r_code(h, reply, (int32_t)0xe00002f0); /* kIOReturnNotFound */
        uint8_t data[8192];
        size_t len = oss_serialize(self->node, v, data, sizeof data);
        return r_props(h, reply, data, len, ubuf, ubufsize, h->id == 2889);
    }
    case 2878: case 2888: { /* get_properties_bin(_buf)([buf, taille]) */
        uint64_t ubuf = 0, ubufsize = 0;
        if (h->id == 2888) { memcpy(&ubuf, b + 32, 8); memcpy(&ubufsize, b + 40, 8); }
        if (!self || self->node < 0) return r_code(h, reply, (int32_t)0xe00002c2);
        uint8_t data[8192];
        size_t len = oss_serialize(self->node, NULL, data, sizeof data);
        LOG(1, "IOKit : toutes les propriétés de %s (%zu octets)\n", nodes[self->node].name, len);
        return r_props(h, reply, data, len, ubuf, ubufsize, h->id == 2888);
    }
    case 2812: { /* io_registry_entry_get_property_bytes(nom ; capacité) -> octets bruts */
        char prop[160];
        req_str(b, size, 32, prop, sizeof prop);
        uint32_t pn, cap_out = 0;
        memcpy(&pn, b + 36, 4);
        memcpy(&cap_out, b + 40 + ((pn + 3) & ~3u), 4);
        const struct prop *v = self && self->node >= 0 ? prop_find(self->node, prop) : NULL;
        LOG(1, "IOKit : octets de %s de %s -> %s\n", prop, self && self->node >= 0 ? nodes[self->node].name : "?",
            v ? "trouvés" : "absents");
        if (!v || v->type == 'd') return r_code(h, reply, (int32_t)0xe00002f0);
        uint8_t tmp[4096];
        uint32_t n = 0;
        if (v->type == 'x') { n = (uint32_t)v->num; memcpy(tmp, v->str, n); }
        else if (v->type == 's') { n = (uint32_t)strlen(v->str) + 1; memcpy(tmp, v->str, n); }
        else if (v->type == 'n') { n = v->num > 0xffffffffull ? 8 : 4; memcpy(tmp, &v->num, n); }
        else if (v->type == 'b') { n = 1; tmp[0] = (uint8_t)v->num; }
        if (n > cap_out) return r_code(h, reply, (int32_t)0xe00002bc); /* kIOReturnError : trop petit */
        uint32_t pad = (n + 3) & ~3u;
        r_code(h, reply, 0);
        uint8_t *o = (uint8_t *)reply + 36;
        memcpy(o, &n, 4);
        memset(o + 4, 0, pad);
        memcpy(o + 4, tmp, n);
        ((uint32_t *)reply)[1] = 40 + pad;
        return 40 + pad;
    }
    case 2817: { /* io_connect_get_service -> service */
        struct ioobj *o = self && self->node >= 0 ? entry_obj(self->node) : NULL;
        return r_port(h, reply, o ? o->port : 0, NULL, 0);
    }
    case 2821: /* io_connect_set_properties(OOL) -> résultat */
    case 2828: { /* io_registry_entry_set_properties(OOL) -> résultat : mémorisées */
        uint64_t addr = 0;
        uint32_t n = 0;
        if (size >= 44) { memcpy(&addr, b + 28, 8); memcpy(&n, b + 40, 4); }
        char d[1024] = "";
        if (addr && n) oss_describe((const uint8_t *)addr, n, d, sizeof d);
        LOG(1, "IOKit : propriétés pour %s : %s\n", self && self->node >= 0 ? nodes[self->node].name : "?", d);
        if (addr && n && self && self->node >= 0) dyn_set_all(self->node, (const uint8_t *)addr, n);
        return r_int(h, reply, 0, 4);
    }
    case 2867: { /* io_connect_set_notification_port(type, port, réf.) : accepté */
        uint32_t port, type;
        memcpy(&port, b + 28, 4);
        memcpy(&type, b + 48, 4);
        LOG(1, "IOKit : port de notification %#x (type %u) pour %s\n", port, type,
            self && self->node >= 0 ? nodes[self->node].name : "?");
        if (is_hid_events(self)) hid_notify_port(port);
        if (self && self->node >= 0 && is_fb(self->node) && port) {
            /* IOFramebuffer::extRegisterNotificationPort (IOGraphics) : rendez-vous
             * (0x87654321), révision négative d'IOGraphics (-76), puis état
             * d'alimentation du serveur : réveil (kIOFBNS_Wake = 1). Messages
             * réduits à l'en-tête. */
            static const int32_t ids[] = {(int32_t)0x87654321, -76, 1};
            for (int i = 0; i < 3; i++) {
                uint32_t m[6] = {17u << 8 /* local : droit d'envoi */, 24, 0, port, 0, (uint32_t)ids[i]};
                ipc_post_kernel_msg(port, m, 24);
            }
        }
        return r_code(h, reply, 0);
    }
    case 2833: { /* io_registry_entry_create_iterator(plan, options) : descendants
                  * (récursif si options & 1) ou enfants directs ; ancêtres si options & 2 */
        uint32_t pn, opts = 0;
        memcpy(&pn, b + 36, 4);
        memcpy(&opts, b + 40 + ((pn + 3) & ~3u), 4);
        int items[64], n = 0, root = self && self->node >= 0 ? self->node : 0;
        if (opts & 2) { /* kIORegistryIterateParents : ancêtres (parent seul sans option 1) */
            for (int p = nodes[root].parent; p >= 0 && n < 64; p = nodes[p].parent) {
                items[n++] = p;
                if (!(opts & 1)) break;
            }
        } else {
            for (int i = 1; i < N_NODES && n < 64; i++) {
                int p = nodes[i].parent;
                while ((opts & 1) && p >= 0 && p != root) p = nodes[p].parent;
                if (p == root) items[n++] = i;
            }
        }
        LOG(1, "IOKit : parcours sous %s (options %u) -> %d entrées\n", nodes[root].name, opts, n);
        return new_iterator(h, reply, items, n);
    }
    case 2885: { /* io_registry_entry_get_path_ool(plan) -> chemin en ligne (+ OOL vide) */
        char path[512];
        if (!self || self->node < 0) return r_code(h, reply, 0xe00002c2);
        node_path(self->node, path, sizeof path);
        uint32_t len = (uint32_t)strlen(path) + 1, pad = (len + 3) & ~3u, zero = 0;
        uint8_t *o = reply;
        uint32_t total = 24 + 4 + 16 + 8 + 8 + pad + 4;
        struct hdr r = {0x80000000u | (18u << 8), total, 0, h->local, 0, h->id + 100};
        memcpy(o, &r, 24);
        uint32_t one = 1;
        memcpy(o + 24, &one, 4);
        memset(o + 28, 0, 16);
        o[39] = 1; /* descripteur OOL vide */
        static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(o + 44, ndr, 8);
        memcpy(o + 52, &zero, 4);
        memcpy(o + 56, &len, 4);
        memset(o + 60, 0, pad);
        memcpy(o + 60, path, len);
        memcpy(o + 60 + pad, &zero, 4);
        return total;
    }
    case 2816: /* io_service_close */
        if (self && self->hostfd >= 0) { nvrm_close(self->hostfd); self->hostfd = -1; }
        return r_code(h, reply, 0);
    case 2830: /* io_object_get_retain_count */
        return r_int(h, reply, 1, 4);
    case 2831: /* io_service_get_busy_state */
        return r_int(h, reply, 0, 4);
    case 2832: /* io_service_wait_quiet : tout est déjà prêt */
        return r_code(h, reply, 0);
    case 2884: { /* io_service_add_notification_bin(type, critères, port de réveil, référence)
                  * -> itérateur des services déjà présents ; aucune notification
                  * ultérieure (le matériel émulé ne change pas). */
        char type[160];
        /* en-tête, corps (1 descripteur de port : 28-39), NDR (40-47), puis
         * la chaîne type (décalage 48, longueur 52, octets 56...) */
        req_str(b, size, 48, type, sizeof type);
        uint32_t tn, mn;
        memcpy(&tn, b + 52, 4);
        uint32_t off = 56 + ((tn + 3) & ~3u);
        memcpy(&mn, b + off, 4);
        if (off + 4 + mn > size) mn = size - off - 4;
        int found[64], k = 0;
        bool publish = strstr(type, "Publish") || strstr(type, "Match");
        if (publish) {
            k = do_match(b + off + 4, mn, found, 64);
        } else {
            char d[1024];
            oss_describe(b + off + 4, mn, d, sizeof d);
            LOG(1, "IOKit : notification %s %s\n", type, d);
        }
        if (publish) LOG(1, "IOKit :   (notification %s)\n", type);
        return new_iterator(h, reply, found, k);
    }
    case 2869: { /* io_service_add_interest_notification(type, port de réveil, réf.)
                  * -> objet de notification. Framebuffer : message de changement
                  * de connexion envoyé aussitôt (IOFramebuffer, à l'arrivée de
                  * WindowServer : kIOMessageServiceIsSuspended (0xe0000020) {regID, compteur}). */
        char type[160];
        req_str(b, size, 48, type, sizeof type);
        LOG(1, "IOKit : intérêt %s pour %s\n", type, self && self->node >= 0 ? nodes[self->node].name : "?");
        struct ioobj *o = obj_new(IO_ITER, -1);
        uint32_t tn = 0, wake = 0, rc = 0;
        memcpy(&wake, b + 28, 4);
        memcpy(&tn, b + 52, 4);
        uint32_t off = 56 + ((tn + 3) & ~3u);
        if (off + 4 <= size) memcpy(&rc, b + off, 4);
        if (rc > 8 || off + 4 + 8 * rc > size) rc = 0;
        if (o && self && self->node >= 0 && is_fb(self->node) && !strcmp(type, "IOGeneralInterest")) {
            uint64_t args[2] = {REGID(self->node), 1};
            if (getenv("OPENMAC_FB_MSG_BOOL")) { /* forme historique : argument « true » */
                uint64_t t = 1;
                interest_send(wake, o->port, self->node, b + off + 4, rc, 0xe0000020u, &t, 8);
            } else
                interest_send(wake, o->port, self->node, b + off + 4, rc, 0xe0000020u, args, sizeof args);
        }
        return r_port(h, reply, o ? o->port : 0, NULL, 0);
    }
    case 2802: /* io_iterator_next -> objet (0 en fin) */
        if (self && self->kind == IO_ITER && self->pos < self->n) {
            struct ioobj *o = entry_obj(self->items[self->pos++]);
            return r_port(h, reply, o ? o->port : 0, NULL, 0);
        }
        return r_port(h, reply, 0, NULL, 0);
    case 2803: /* io_iterator_reset */
        if (self) self->pos = 0;
        return r_code(h, reply, 0);
    case 2834: { /* io_iterator_is_valid -> is_valid */
        uint32_t r[10];
        r_code(h, r, 0);
        r[9] = 1;
        r[1] = 40;
        memcpy(reply, r, 40);
        return 40;
    }
    default:
        LOG(1, "IOKit : routine %d (%u octets) sur %#x (type %d) non gérée\n", h->id, size, h->remote,
            self ? self->kind : 0);
        return r_code(h, reply, -303); /* MIG_BAD_ID */
    }
}
