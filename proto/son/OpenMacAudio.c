/*
 * OpenMacAudio : pilote audio macOS (AudioServerPlugIn) d'openmac.
 *
 * Un périphérique de sortie stéréo 48 kHz (flottants 32 bits entrelacés).
 * Le mélange final que coreaudiod lui remet (opération « WriteMix ») est
 * écrit dans le tube /tmp/openmac-son, que la session Linux lit avec pw-cat
 * (PipeWire). Les définitions de l'interface sont écrites ici d'après la
 * documentation publique de Core Audio (pas d'en-tête du SDK d'Apple).
 */
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

typedef int32_t OSStatus;
typedef uint32_t AudioObjectID;
typedef unsigned char Boolean;
typedef const void *CFTypeRef;
typedef const void *CFStringRef;
typedef const void *CFUUIDRef;
typedef const void *CFAllocatorRef;
typedef struct { uint8_t b[16]; } CFUUIDBytes;

extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, uint32_t);
extern Boolean CFEqual(CFTypeRef, CFTypeRef);
extern void CFRelease(CFTypeRef);
extern CFUUIDRef CFUUIDGetConstantUUIDWithBytes(CFAllocatorRef, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                                                uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                                                uint8_t, uint8_t);
extern CFUUIDBytes CFUUIDGetUUIDBytes(CFUUIDRef);
extern CFTypeRef CFNumberCreate(CFAllocatorRef, long, const void *);
extern Boolean CFNumberGetValue(CFTypeRef, long, void *);
extern unsigned long CFGetTypeID(CFTypeRef);
extern unsigned long CFNumberGetTypeID(void);
#define kCFNumberFloat32Type 5
extern uint64_t mach_absolute_time(void);
struct mach_timebase_info { uint32_t numer, denom; };
extern int mach_timebase_info(struct mach_timebase_info *);
extern int snprintf(char *, unsigned long, const char *, ...);
/* messages sur la sortie d'erreur, sans tampon (journal du service) */
#define LOGF(...) do { char m_[200]; int n_ = snprintf(m_, sizeof m_, __VA_ARGS__); if (n_ > 0) { ssize_t w_ = write(2, m_, (size_t)(n_ < 200 ? n_ : 199)); (void)w_; } } while (0)

#define C4(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define UTF8 0x08000100u

typedef struct { uint32_t mSelector, mScope, mElement; } AudioObjectPropertyAddress;

/* Codes de Core Audio (quatre caractères) */
enum {
    ERR_UNKNOWN_PROP = C4('w', 'h', 'o', '?'), ERR_BAD_SIZE = C4('!', 's', 'i', 'z'),
    ERR_BAD_OBJECT = C4('!', 'o', 'b', 'j'), ERR_UNSUPPORTED = C4('u', 'n', 'o', 'p'),
    ERR_ILLEGAL = C4('n', 'o', 'p', 'e'),
    SCOPE_GLOBAL = C4('g', 'l', 'o', 'b'), SCOPE_INPUT = C4('i', 'n', 'p', 't'), SCOPE_OUTPUT = C4('o', 'u', 't', 'p'),
    CLASS_OBJECT = C4('a', 'o', 'b', 'j'), CLASS_PLUGIN = C4('a', 'p', 'l', 'g'), CLASS_DEVICE = C4('a', 'd', 'e', 'v'),
    CLASS_STREAM = C4('a', 's', 't', 'r'),
    P_BASECLASS = C4('b', 'c', 'l', 's'), P_CLASS = C4('c', 'l', 'a', 's'), P_OWNER = C4('s', 't', 'd', 'v'),
    P_NAME = C4('l', 'n', 'a', 'm'), P_MANUFACTURER = C4('l', 'm', 'a', 'k'), P_OWNED = C4('o', 'w', 'n', 'd'),
    P_CONTROLS = C4('c', 't', 'r', 'l'),
    P_BOXLIST = C4('b', 'o', 'x', '#'), P_UID2BOX = C4('u', 'i', 'd', 'b'), P_DEVLIST = C4('d', 'e', 'v', '#'),
    P_UID2DEV = C4('u', 'i', 'd', 'd'), P_RESOURCES = C4('r', 's', 'r', 'c'),
    P_UID = C4('u', 'i', 'd', ' '), P_MODELUID = C4('m', 'u', 'i', 'd'), P_TRANSPORT = C4('t', 'r', 'a', 'n'),
    P_RELATED = C4('a', 'k', 'i', 'n'), P_CLOCKDOMAIN = C4('c', 'l', 'k', 'd'), P_ALIVE = C4('l', 'i', 'v', 'n'),
    P_RUNNING = C4('g', 'o', 'i', 'n'), P_CANDEFAULT = C4('d', 'f', 'l', 't'), P_CANSYSDEFAULT = C4('s', 'f', 'l', 't'),
    P_LATENCY = C4('l', 't', 'n', 'c'), P_STREAMS = C4('s', 't', 'm', '#'), P_SAFETY = C4('s', 'a', 'f', 't'),
    P_RATE = C4('n', 's', 'r', 't'), P_RATES = C4('n', 's', 'r', '#'), P_HIDDEN = C4('h', 'i', 'd', 'n'),
    P_STEREO = C4('d', 'c', 'h', '2'), P_LAYOUT = C4('s', 'r', 'n', 'd'), P_ZTSPERIOD = C4('r', 'i', 'n', 'g'),
    P_CLOCKSTABLE = C4('c', 's', 't', 'b'),
    P_ACTIVE = C4('s', 'a', 'c', 't'), P_DIRECTION = C4('s', 'd', 'i', 'r'), P_TERMINAL = C4('t', 'e', 'r', 'm'),
    P_STARTCHAN = C4('s', 'c', 'h', 'n'), P_VFORMAT = C4('s', 'f', 'm', 't'), P_VFORMATS = C4('s', 'f', 'm', 'a'),
    P_PFORMAT = C4('p', 'f', 't', ' '), P_PFORMATS = C4('p', 'f', 't', 'a'),
    TRANSPORT_BUILTIN = C4('b', 'l', 't', 'n'), TERMINAL_SPEAKER = C4('s', 'p', 'k', 'r'),
    /* contrôles : volume (niveau) et muet (booléen) de la sortie */
    CLASS_LEVEL = C4('l', 'e', 'v', 'l'), CLASS_VOLUME = C4('v', 'l', 'm', 'e'),
    CLASS_BOOLEAN = C4('t', 'o', 'g', 'l'), CLASS_MUTE = C4('m', 'u', 't', 'e'),
    P_CSCOPE = C4('c', 's', 'c', 'p'), P_CELEMENT = C4('c', 'e', 'l', 'm'),
    P_SCALAR = C4('l', 'c', 's', 'v'), P_DB = C4('l', 'c', 'd', 'v'), P_DBRANGE = C4('l', 'c', 'd', 'r'),
    P_S2DB = C4('l', 'c', 's', 'd'), P_DB2S = C4('l', 'c', 'd', 's'), P_BOOLVAL = C4('b', 'c', 'v', 'l'),
    FORMAT_LPCM = C4('l', 'p', 'c', 'm'), IO_WRITEMIX = C4('r', 'i', 't', 'e'), /* « WriteMix » : le mélange final */
};

enum { OBJ_PLUGIN = 1, OBJ_DEVICE = 2, OBJ_STREAM = 3, OBJ_VOLUME = 4, OBJ_MUTE = 5, OBJ_LAST = OBJ_MUTE };
#define DB_MIN (-64.0f) /* volume : -64 dB à 0 dB ; curseur s -> 40·log10(s) dB, gain = s² */
#define RATE 48000.0
#define CHANNELS 2
#define PERIOD 16384 /* images entre deux horodatages « zéro » */
#define TUBE "/private/tmp/openmac-son"

typedef struct {
    double mSampleRate;
    uint32_t mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket, mBytesPerFrame, mChannelsPerFrame,
        mBitsPerChannel, mReserved;
} ASBD;
typedef struct { double mMinimum, mMaximum; } AudioValueRange;

typedef struct HostInterface {
    OSStatus (*PropertiesChanged)(const struct HostInterface *, AudioObjectID, uint32_t, const AudioObjectPropertyAddress *);
    /* stockage persistant offert par coreaudiod au pilote (clé -> liste de propriétés) */
    OSStatus (*CopyFromStorage)(const struct HostInterface *, CFStringRef, CFTypeRef *);
    OSStatus (*WriteToStorage)(const struct HostInterface *, CFStringRef, CFTypeRef);
} HostInterface;

typedef struct DriverInterface DriverInterface;
typedef DriverInterface **DriverRef;
struct DriverInterface {
    void *_reserved;
    int32_t (*QueryInterface)(void *, CFUUIDBytes, void **);
    uint32_t (*AddRef)(void *);
    uint32_t (*Release)(void *);
    OSStatus (*Initialize)(DriverRef, const HostInterface *);
    OSStatus (*CreateDevice)(DriverRef, const void *, const void *, AudioObjectID *);
    OSStatus (*DestroyDevice)(DriverRef, AudioObjectID);
    OSStatus (*AddDeviceClient)(DriverRef, AudioObjectID, const void *);
    OSStatus (*RemoveDeviceClient)(DriverRef, AudioObjectID, const void *);
    OSStatus (*PerformDeviceConfigurationChange)(DriverRef, AudioObjectID, uint64_t, void *);
    OSStatus (*AbortDeviceConfigurationChange)(DriverRef, AudioObjectID, uint64_t, void *);
    Boolean (*HasProperty)(DriverRef, AudioObjectID, int, const AudioObjectPropertyAddress *);
    OSStatus (*IsPropertySettable)(DriverRef, AudioObjectID, int, const AudioObjectPropertyAddress *, Boolean *);
    OSStatus (*GetPropertyDataSize)(DriverRef, AudioObjectID, int, const AudioObjectPropertyAddress *, uint32_t,
                                    const void *, uint32_t *);
    OSStatus (*GetPropertyData)(DriverRef, AudioObjectID, int, const AudioObjectPropertyAddress *, uint32_t,
                                const void *, uint32_t, uint32_t *, void *);
    OSStatus (*SetPropertyData)(DriverRef, AudioObjectID, int, const AudioObjectPropertyAddress *, uint32_t,
                                const void *, uint32_t, const void *);
    OSStatus (*StartIO)(DriverRef, AudioObjectID, uint32_t);
    OSStatus (*StopIO)(DriverRef, AudioObjectID, uint32_t);
    OSStatus (*GetZeroTimeStamp)(DriverRef, AudioObjectID, uint32_t, double *, uint64_t *, uint64_t *);
    OSStatus (*WillDoIOOperation)(DriverRef, AudioObjectID, uint32_t, uint32_t, Boolean *, Boolean *);
    OSStatus (*BeginIOOperation)(DriverRef, AudioObjectID, uint32_t, uint32_t, uint32_t, const void *);
    OSStatus (*DoIOOperation)(DriverRef, AudioObjectID, AudioObjectID, uint32_t, uint32_t, uint32_t, const void *,
                              void *, void *);
    OSStatus (*EndIOOperation)(DriverRef, AudioObjectID, uint32_t, uint32_t, uint32_t, const void *);
};

static const HostInterface *g_host;
static uint32_t g_refs = 1, g_running;
static uint64_t g_anchor, g_count;
static double g_ticks_per_frame;
static int g_fd = -1;
static float g_volume = 1.0f; /* position du curseur (0..1), restaurée ensuite par coreaudiod */
static uint32_t g_mute;
static float g_gain_prec = 1.0f;

/* volume et silence retenus dans le stockage du pilote */
static void stocker(const char *cle, float v)
{
    if (!g_host || !g_host->WriteToStorage) return;
    CFStringRef k = CFStringCreateWithCString(0, cle, UTF8);
    CFTypeRef n = CFNumberCreate(0, kCFNumberFloat32Type, &v);
    if (k && n) g_host->WriteToStorage(g_host, k, n);
    if (n) CFRelease(n);
    if (k) CFRelease(k);
}
static bool relire(const char *cle, float *v)
{
    if (!g_host || !g_host->CopyFromStorage) return false;
    CFStringRef k = CFStringCreateWithCString(0, cle, UTF8);
    CFTypeRef n = 0;
    bool ok = k && g_host->CopyFromStorage(g_host, k, &n) == 0 && n && CFGetTypeID(n) == CFNumberGetTypeID() &&
              CFNumberGetValue(n, kCFNumberFloat32Type, v);
    if (n) CFRelease(n);
    if (k) CFRelease(k);
    return ok;
}

static float scalar_to_db(float v) { return v <= 0.0f ? DB_MIN : fmaxf(DB_MIN, 40.0f * log10f(fminf(v, 1.0f))); }
static float db_to_scalar(float db) { return db <= DB_MIN ? 0.0f : powf(10.0f, fminf(db, 0.0f) / 40.0f); }
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const CFUUIDBytes IID_UNKNOWN = {{0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const CFUUIDBytes IID_DRIVER = {{0xEE, 0xA5, 0x77, 0x3D, 0xCC, 0x43, 0x49, 0xF1, 0x8E, 0x00, 0x8F, 0x96, 0xE7,
                                        0xD2, 0x3B, 0x17}};

static DriverInterface g_vtable;
static DriverInterface *g_vtable_ptr = &g_vtable;
#define DRIVER ((DriverRef)&g_vtable_ptr)

static int32_t QueryInterface(void *self, CFUUIDBytes iid, void **out)
{
    if (!out) return (int32_t)0x80000003; /* E_INVALIDARG */
    if (!memcmp(&iid, &IID_UNKNOWN, 16) || !memcmp(&iid, &IID_DRIVER, 16)) {
        __atomic_add_fetch(&g_refs, 1, __ATOMIC_SEQ_CST);
        *out = DRIVER;
        return 0;
    }
    *out = 0;
    (void)self;
    return (int32_t)0x80000004; /* E_NOINTERFACE */
}
static uint32_t AddRef(void *self) { (void)self; return __atomic_add_fetch(&g_refs, 1, __ATOMIC_SEQ_CST); }
static uint32_t Release(void *self) { (void)self; return g_refs > 1 ? __atomic_sub_fetch(&g_refs, 1, __ATOMIC_SEQ_CST) : 1; }

static OSStatus Initialize(DriverRef d, const HostInterface *host)
{
    (void)d;
    g_host = host;
    struct mach_timebase_info tb = {1, 1};
    mach_timebase_info(&tb);
    g_ticks_per_frame = 1e9 / RATE * (double)tb.denom / (double)tb.numer;
    float v;
    if (relire("volume", &v) && v >= 0.0f && v <= 1.0f) { g_volume = v; g_gain_prec = v * v; }
    if (relire("silence", &v)) g_mute = v != 0.0f;
    LOGF("OpenMacAudio : volume %.2f%s\n", (double)g_volume, g_mute ? " (silence)" : "");
    LOGF("OpenMacAudio : pilote initialisé\n");
    return 0;
}
static OSStatus CreateDevice(DriverRef d, const void *a, const void *b, AudioObjectID *o) { (void)d; (void)a; (void)b; (void)o; return ERR_UNSUPPORTED; }
static OSStatus DestroyDevice(DriverRef d, AudioObjectID o) { (void)d; (void)o; return ERR_UNSUPPORTED; }
static OSStatus AddDeviceClient(DriverRef d, AudioObjectID o, const void *c) { (void)d; (void)o; (void)c; LOGF("OpenMacAudio : nouveau client\n"); return 0; }
static OSStatus RemoveDeviceClient(DriverRef d, AudioObjectID o, const void *c) { (void)d; (void)o; (void)c; return 0; }
static OSStatus PerformConfig(DriverRef d, AudioObjectID o, uint64_t a, void *i) { (void)d; (void)o; (void)a; (void)i; return 0; }
static OSStatus AbortConfig(DriverRef d, AudioObjectID o, uint64_t a, void *i) { (void)d; (void)o; (void)a; (void)i; return 0; }

static void format(ASBD *f)
{
    memset(f, 0, sizeof *f);
    f->mSampleRate = RATE;
    f->mFormatID = FORMAT_LPCM;
    f->mFormatFlags = 1 | 8; /* flottant, compact */
    f->mBytesPerPacket = f->mBytesPerFrame = 4 * CHANNELS;
    f->mFramesPerPacket = 1;
    f->mChannelsPerFrame = CHANNELS;
    f->mBitsPerChannel = 32;
}

/* Taille de la valeur d'une propriété, 0 si absente. */
static uint32_t prop_size(AudioObjectID obj, const AudioObjectPropertyAddress *a)
{
    uint32_t s = a->mSelector;
    if (s == P_BASECLASS || s == P_CLASS || s == P_OWNER) return 4;
    if (s == P_NAME || s == P_MANUFACTURER) return obj >= OBJ_STREAM && s == P_MANUFACTURER ? 0 : sizeof(void *);
    switch (obj) {
    case OBJ_PLUGIN:
        if (s == P_OWNED || s == P_DEVLIST || s == P_UID2DEV) return 4;
        if (s == P_BOXLIST) return 0 + 1; /* liste vide : taille 0 (voir get) */
        if (s == P_UID2BOX) return 4;
        if (s == P_RESOURCES) return sizeof(void *);
        return 0;
    case OBJ_DEVICE:
        if (s == P_UID || s == P_MODELUID) return sizeof(void *);
        if (s == P_OWNED) return a->mScope == SCOPE_INPUT ? 0 + 1 : 12; /* flux, volume, muet */
        if (s == P_STREAMS) return a->mScope == SCOPE_INPUT ? 0 + 1 : 4;
        if (s == P_CONTROLS) return 8;
        if (s == P_TRANSPORT || s == P_CLOCKDOMAIN || s == P_ALIVE || s == P_RUNNING || s == P_CANDEFAULT ||
            s == P_CANSYSDEFAULT || s == P_LATENCY || s == P_SAFETY || s == P_HIDDEN || s == P_ZTSPERIOD ||
            s == P_CLOCKSTABLE || s == P_RELATED)
            return 4;
        if (s == P_RATE) return 8;
        if (s == P_RATES) return sizeof(AudioValueRange);
        if (s == P_STEREO) return 8;
        if (s == P_LAYOUT) return 12 + CHANNELS * 20;
        return 0;
    case OBJ_STREAM:
        if (s == P_OWNED) return 0 + 1;
        if (s == P_ACTIVE || s == P_DIRECTION || s == P_TERMINAL || s == P_STARTCHAN || s == P_LATENCY) return 4;
        if (s == P_VFORMAT || s == P_PFORMAT) return sizeof(ASBD);
        if (s == P_VFORMATS || s == P_PFORMATS) return sizeof(ASBD) + sizeof(AudioValueRange);
        return 0;
    case OBJ_VOLUME:
        if (s == P_OWNED) return 0 + 1;
        if (s == P_CSCOPE || s == P_CELEMENT || s == P_SCALAR || s == P_DB || s == P_S2DB || s == P_DB2S) return 4;
        if (s == P_DBRANGE) return sizeof(AudioValueRange);
        return 0;
    case OBJ_MUTE:
        if (s == P_OWNED) return 0 + 1;
        if (s == P_CSCOPE || s == P_CELEMENT || s == P_BOOLVAL) return 4;
        return 0;
    }
    return 0;
}
/* « 0 + 1 » ci-dessus : propriété présente dont la valeur est une liste vide */
static uint32_t real_size(AudioObjectID obj, const AudioObjectPropertyAddress *a)
{
    uint32_t n = prop_size(obj, a);
    return n == 1 ? 0 : n;
}

static Boolean HasProperty(DriverRef d, AudioObjectID obj, int pid, const AudioObjectPropertyAddress *a)
{
    (void)d; (void)pid;
    return obj >= OBJ_PLUGIN && obj <= OBJ_LAST && prop_size(obj, a) != 0;
}
static OSStatus IsPropertySettable(DriverRef d, AudioObjectID obj, int pid, const AudioObjectPropertyAddress *a, Boolean *out)
{
    if (!HasProperty(d, obj, pid, a)) return obj >= OBJ_PLUGIN && obj <= OBJ_LAST ? ERR_UNKNOWN_PROP : ERR_BAD_OBJECT;
    uint32_t s = a->mSelector;
    *out = (obj == OBJ_VOLUME && (s == P_SCALAR || s == P_DB)) || (obj == OBJ_MUTE && s == P_BOOLVAL);
    return 0;
}
static OSStatus GetPropertyDataSize(DriverRef d, AudioObjectID obj, int pid, const AudioObjectPropertyAddress *a,
                                    uint32_t qs, const void *q, uint32_t *out)
{
    (void)qs; (void)q;
    if (obj < OBJ_PLUGIN || obj > OBJ_LAST) return ERR_BAD_OBJECT;
    if (!HasProperty(d, obj, pid, a)) return ERR_UNKNOWN_PROP;
    *out = real_size(obj, a);
    return 0;
}

static void put_u32(void *out, uint32_t v) { memcpy(out, &v, 4); }
static void put_str(void *out, const char *s)
{
    CFStringRef r = CFStringCreateWithCString(0, s, UTF8);
    memcpy(out, &r, sizeof r);
}

static OSStatus GetPropertyData(DriverRef d, AudioObjectID obj, int pid, const AudioObjectPropertyAddress *a,
                                uint32_t qs, const void *q, uint32_t cap, uint32_t *outSize, void *out)
{
    if (obj < OBJ_PLUGIN || obj > OBJ_LAST) return ERR_BAD_OBJECT;
    if (!HasProperty(d, obj, pid, a)) return ERR_UNKNOWN_PROP;
    uint32_t n = real_size(obj, a), s = a->mSelector;
    if (cap < n) return ERR_BAD_SIZE;
    *outSize = n;
    if (!n) return 0;
    if (s == P_BASECLASS) { put_u32(out, obj == OBJ_VOLUME ? CLASS_LEVEL : obj == OBJ_MUTE ? CLASS_BOOLEAN : CLASS_OBJECT); return 0; }
    if (s == P_CLASS) {
        put_u32(out, obj == OBJ_PLUGIN ? CLASS_PLUGIN : obj == OBJ_DEVICE ? CLASS_DEVICE : obj == OBJ_STREAM ? CLASS_STREAM
                     : obj == OBJ_VOLUME ? CLASS_VOLUME : CLASS_MUTE);
        return 0;
    }
    if (s == P_OWNER) { put_u32(out, obj == OBJ_PLUGIN ? 0 : obj == OBJ_DEVICE ? OBJ_PLUGIN : OBJ_DEVICE); return 0; }
    if (s == P_MANUFACTURER) { put_str(out, "openmac"); return 0; }
    if (s == P_NAME) {
        put_str(out, obj == OBJ_PLUGIN ? "OpenMacAudio" : obj == OBJ_DEVICE ? "Haut-parleurs (Linux)" : obj == OBJ_STREAM ? "Sortie"
                     : obj == OBJ_VOLUME ? "Volume" : "Silence");
        return 0;
    }
    switch (obj) {
    case OBJ_PLUGIN:
        if (s == P_OWNED || s == P_DEVLIST) { put_u32(out, OBJ_DEVICE); return 0; }
        if (s == P_UID2BOX) { put_u32(out, 0); return 0; }
        if (s == P_UID2DEV) {
            uint32_t r = 0;
            if (qs == sizeof(void *) && q) {
                CFStringRef asked;
                memcpy(&asked, q, sizeof asked);
                CFStringRef mine = CFStringCreateWithCString(0, "OpenMacAudio:Sortie", UTF8);
                if (asked && CFEqual(asked, mine)) r = OBJ_DEVICE;
                CFRelease(mine);
            }
            put_u32(out, r);
            return 0;
        }
        if (s == P_RESOURCES) { put_str(out, ""); return 0; }
        break;
    case OBJ_DEVICE:
        if (s == P_UID) { put_str(out, "OpenMacAudio:Sortie"); return 0; }
        if (s == P_MODELUID) { put_str(out, "OpenMacAudio:Modele"); return 0; }
        if (s == P_STREAMS) { put_u32(out, OBJ_STREAM); return 0; }
        if (s == P_OWNED) { uint32_t l[3] = {OBJ_STREAM, OBJ_VOLUME, OBJ_MUTE}; memcpy(out, l, 12); return 0; }
        if (s == P_CONTROLS) { uint32_t l[2] = {OBJ_VOLUME, OBJ_MUTE}; memcpy(out, l, 8); return 0; }
        if (s == P_TRANSPORT) { put_u32(out, TRANSPORT_BUILTIN); return 0; }
        if (s == P_RELATED) { put_u32(out, OBJ_DEVICE); return 0; }
        if (s == P_RUNNING) { put_u32(out, g_running ? 1 : 0); return 0; }
        if (s == P_ALIVE || s == P_CANDEFAULT || s == P_CANSYSDEFAULT || s == P_CLOCKSTABLE) { put_u32(out, 1); return 0; }
        if (s == P_CLOCKDOMAIN || s == P_LATENCY || s == P_SAFETY || s == P_HIDDEN) { put_u32(out, 0); return 0; }
        if (s == P_ZTSPERIOD) { put_u32(out, PERIOD); return 0; }
        if (s == P_RATE) { double r = RATE; memcpy(out, &r, 8); return 0; }
        if (s == P_RATES) { AudioValueRange r = {RATE, RATE}; memcpy(out, &r, sizeof r); return 0; }
        if (s == P_STEREO) { uint32_t c[2] = {1, 2}; memcpy(out, c, 8); return 0; }
        if (s == P_LAYOUT) { /* AudioChannelLayout : descriptions gauche (1), droite (2) */
            uint8_t *o = out;
            memset(o, 0, n);
            put_u32(o + 8, CHANNELS);
            for (uint32_t i = 0; i < CHANNELS; i++) put_u32(o + 12 + 20 * i, i + 1);
            return 0;
        }
        break;
    case OBJ_STREAM:
        if (s == P_ACTIVE || s == P_STARTCHAN) { put_u32(out, 1); return 0; }
        if (s == P_DIRECTION || s == P_LATENCY) { put_u32(out, 0); return 0; }
        if (s == P_TERMINAL) { put_u32(out, TERMINAL_SPEAKER); return 0; }
        if (s == P_VFORMAT || s == P_PFORMAT) { format(out); return 0; }
        if (s == P_VFORMATS || s == P_PFORMATS) {
            format(out);
            AudioValueRange r = {RATE, RATE};
            memcpy((uint8_t *)out + sizeof(ASBD), &r, sizeof r);
            return 0;
        }
        break;
    case OBJ_VOLUME: case OBJ_MUTE: {
        if (s == P_CSCOPE) { put_u32(out, SCOPE_OUTPUT); return 0; }
        if (s == P_CELEMENT) { put_u32(out, 0); return 0; }
        if (s == P_BOOLVAL) { put_u32(out, __atomic_load_n(&g_mute, __ATOMIC_RELAXED)); return 0; }
        float v = 0;
        if (s == P_SCALAR) v = g_volume;
        else if (s == P_DB) v = scalar_to_db(g_volume);
        else if (s == P_S2DB) { memcpy(&v, out, 4); v = scalar_to_db(v); } /* valeur à convertir : dans out */
        else if (s == P_DB2S) { memcpy(&v, out, 4); v = db_to_scalar(v); }
        else if (s == P_DBRANGE) { AudioValueRange r = {DB_MIN, 0}; memcpy(out, &r, sizeof r); return 0; }
        else break;
        memcpy(out, &v, 4);
        return 0;
    }
    }
    return ERR_UNKNOWN_PROP;
}

static OSStatus SetPropertyData(DriverRef d, AudioObjectID obj, int pid, const AudioObjectPropertyAddress *a,
                                uint32_t qs, const void *q, uint32_t n, const void *v)
{
    (void)qs; (void)q; (void)n; (void)v;
    if (obj < OBJ_PLUGIN || obj > OBJ_LAST) return ERR_BAD_OBJECT;
    if (!HasProperty(d, obj, pid, a)) return ERR_UNKNOWN_PROP;
    if ((a->mSelector == P_VFORMAT || a->mSelector == P_PFORMAT) && n >= sizeof(ASBD)) {
        ASBD f;
        format(&f);
        return memcmp(&f, v, sizeof f) ? ERR_ILLEGAL : 0; /* seul notre format est accepté */
    }
    uint32_t s = a->mSelector;
    if (obj == OBJ_VOLUME && (s == P_SCALAR || s == P_DB) && n >= 4) {
        float x;
        memcpy(&x, v, 4);
        if (x != x) return ERR_ILLEGAL;
        float nv = s == P_SCALAR ? fminf(fmaxf(x, 0.0f), 1.0f) : db_to_scalar(x);
        if (nv != g_volume) {
            g_volume = nv;
            stocker("volume", nv);
            AudioObjectPropertyAddress ch[2] = {{P_SCALAR, SCOPE_GLOBAL, 0}, {P_DB, SCOPE_GLOBAL, 0}};
            if (g_host && g_host->PropertiesChanged) g_host->PropertiesChanged(g_host, OBJ_VOLUME, 2, ch);
        }
        return 0;
    }
    if (obj == OBJ_MUTE && s == P_BOOLVAL && n >= 4) {
        uint32_t x;
        memcpy(&x, v, 4);
        if (!x != !g_mute) {
            __atomic_store_n(&g_mute, x ? 1u : 0u, __ATOMIC_RELAXED);
            stocker("silence", x ? 1.0f : 0.0f);
            AudioObjectPropertyAddress ch = {P_BOOLVAL, SCOPE_GLOBAL, 0};
            if (g_host && g_host->PropertiesChanged) g_host->PropertiesChanged(g_host, OBJ_MUTE, 1, &ch);
        }
        return 0;
    }
    return ERR_ILLEGAL;
}

static void changed(uint32_t sel)
{
    AudioObjectPropertyAddress a = {sel, SCOPE_GLOBAL, 0};
    if (g_host && g_host->PropertiesChanged) g_host->PropertiesChanged(g_host, OBJ_DEVICE, 1, &a);
}

static OSStatus StartIO(DriverRef d, AudioObjectID dev, uint32_t client)
{
    (void)d; (void)client;
    if (dev != OBJ_DEVICE) return ERR_BAD_OBJECT;
    pthread_mutex_lock(&g_lock);
    if (g_running++ == 0) {
        g_anchor = mach_absolute_time();
        g_count = 0;
        if (g_fd < 0) g_fd = open(TUBE, O_RDWR | O_NONBLOCK); /* tube créé par la session Linux */
        LOGF("OpenMacAudio : lecture démarrée (tube %s)\n", g_fd >= 0 ? "ouvert" : "absent");
    }
    pthread_mutex_unlock(&g_lock);
    changed(P_RUNNING);
    return 0;
}
static OSStatus StopIO(DriverRef d, AudioObjectID dev, uint32_t client)
{
    (void)d; (void)client;
    if (dev != OBJ_DEVICE) return ERR_BAD_OBJECT;
    pthread_mutex_lock(&g_lock);
    if (g_running && --g_running == 0) LOGF("OpenMacAudio : lecture arrêtée\n");
    pthread_mutex_unlock(&g_lock);
    changed(P_RUNNING);
    return 0;
}

static OSStatus GetZeroTimeStamp(DriverRef d, AudioObjectID dev, uint32_t client, double *st, uint64_t *ht, uint64_t *seed)
{
    (void)d; (void)client;
    if (dev != OBJ_DEVICE) return ERR_BAD_OBJECT;
    double per = g_ticks_per_frame * PERIOD;
    uint64_t now = mach_absolute_time();
    while ((double)(now - g_anchor) >= per * (double)(g_count + 1)) g_count++;
    *st = (double)g_count * PERIOD;
    *ht = g_anchor + (uint64_t)(per * (double)g_count);
    *seed = 1;
    return 0;
}

static OSStatus WillDoIOOperation(DriverRef d, AudioObjectID dev, uint32_t client, uint32_t op, Boolean *will, Boolean *inplace)
{
    (void)d; (void)dev; (void)client;
    static uint32_t seen[16], n_seen;
    bool known = false;
    for (uint32_t i = 0; i < n_seen; i++) known |= seen[i] == op;
    if (!known && n_seen < 16) { seen[n_seen++] = op; LOGF("OpenMacAudio : opération proposée %c%c%c%c\n", (char)(op >> 24), (char)(op >> 16), (char)(op >> 8), (char)op); }
    *will = op == IO_WRITEMIX;
    *inplace = 1;
    return 0;
}
static OSStatus BeginIO(DriverRef d, AudioObjectID dev, uint32_t c, uint32_t op, uint32_t n, const void *ci)
{
    (void)d; (void)dev; (void)c; (void)op; (void)n; (void)ci;
    return 0;
}
static OSStatus DoIOOperation(DriverRef d, AudioObjectID dev, AudioObjectID stream, uint32_t client, uint32_t op,
                              uint32_t frames, const void *ci, void *buf, void *buf2)
{
    (void)d; (void)dev; (void)stream; (void)client; (void)ci; (void)buf2;
    if (op == IO_WRITEMIX && g_fd >= 0 && buf) {
        /* volume : gain = curseur², rampe sur le paquet pour éviter les clics */
        float vol = g_volume, cible = __atomic_load_n(&g_mute, __ATOMIC_RELAXED) ? 0.0f : vol * vol;
        float g = g_gain_prec, pas = frames ? (cible - g) / (float)frames : 0;
        if (g != 1.0f || cible != 1.0f) {
            float *x = buf;
            for (uint32_t i = 0; i < frames; i++, g += pas)
                for (uint32_t c = 0; c < CHANNELS; c++) x[i * CHANNELS + c] *= g;
        }
        g_gain_prec = cible;
        ssize_t r = write(g_fd, buf, (size_t)frames * 4 * CHANNELS); /* tube plein : images perdues */
        (void)r;
    }
    return 0;
}

static DriverInterface g_vtable = {
    0, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice, AddDeviceClient,
    RemoveDeviceClient, PerformConfig, AbortConfig, HasProperty, IsPropertySettable, GetPropertyDataSize,
    GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIO,
    DoIOOperation, BeginIO,
};

/* Fabrique déclarée dans Info.plist (CFPlugInFactories) */
void *OpenMacAudio_Create(CFAllocatorRef alloc, CFUUIDRef type)
{
    (void)alloc;
    CFUUIDRef asp = CFUUIDGetConstantUUIDWithBytes(0, 0x44, 0x3A, 0xBA, 0xB8, 0xE7, 0xB3, 0x49, 0x1A, 0xB9, 0x85, 0xBE,
                                                   0xB9, 0x18, 0x70, 0x30, 0xDB);
    return CFEqual(type, asp) ? DRIVER : 0;
}
