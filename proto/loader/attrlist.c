/*
 * getattrlist / getattrlistbulk : renvoi d'attributs de fichiers au format
 * « attribute list » de Darwin. Format public : <sys/attr.h>, page de manuel
 * getattrlist(2) :
 *  - chaque enregistrement commence par sa longueur (uint32) ;
 *  - puis, si demandé, l'attribute_set_t des attributs renvoyés ;
 *  - puis les attributs dans l'ordre de leurs bits : communs, volume,
 *    répertoire, fichier ; chacun aligné sur 4 octets ;
 *  - les attributs de taille variable (nom) sont des attrreference_t
 *    (décalage relatif, longueur) pointant après la partie fixe ;
 *  - getattrlistbulk aligne chaque enregistrement sur 8 octets.
 */
#include "common.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define ATTR_CMN_NAME 0x00000001u
#define ATTR_CMN_DEVID 0x00000002u
#define ATTR_CMN_FSID 0x00000004u
#define ATTR_CMN_OBJTYPE 0x00000008u
#define ATTR_CMN_OBJTAG 0x00000010u
#define ATTR_CMN_OBJID 0x00000020u
#define ATTR_CMN_OBJPERMANENTID 0x00000040u
#define ATTR_CMN_PAROBJID 0x00000080u
#define ATTR_CMN_SCRIPT 0x00000100u
#define ATTR_CMN_CRTIME 0x00000200u
#define ATTR_CMN_MODTIME 0x00000400u
#define ATTR_CMN_CHGTIME 0x00000800u
#define ATTR_CMN_ACCTIME 0x00001000u
#define ATTR_CMN_BKUPTIME 0x00002000u
#define ATTR_CMN_FNDRINFO 0x00004000u
#define ATTR_CMN_OWNERID 0x00008000u
#define ATTR_CMN_GRPID 0x00010000u
#define ATTR_CMN_ACCESSMASK 0x00020000u
#define ATTR_CMN_FLAGS 0x00040000u
#define ATTR_CMN_GEN_COUNT 0x00080000u
#define ATTR_CMN_DOCUMENT_ID 0x00100000u
#define ATTR_CMN_USERACCESS 0x00200000u
#define ATTR_CMN_EXTENDED_SECURITY 0x00400000u
#define ATTR_CMN_UUID 0x00800000u
#define ATTR_CMN_GRPUUID 0x01000000u
#define ATTR_CMN_FILEID 0x02000000u
#define ATTR_CMN_PARENTID 0x04000000u
#define ATTR_CMN_FULLPATH 0x08000000u
#define ATTR_CMN_ADDEDTIME 0x10000000u
#define ATTR_CMN_ERROR 0x20000000u
#define ATTR_CMN_DATA_PROTECT 0x40000000u
#define ATTR_CMN_RETURNED_ATTRS 0x80000000u

#define ATTR_FILE_LINKCOUNT 0x001u
#define ATTR_FILE_TOTALSIZE 0x002u
#define ATTR_FILE_ALLOCSIZE 0x004u
#define ATTR_FILE_IOBLOCKSIZE 0x008u
#define ATTR_FILE_DEVTYPE 0x020u
#define ATTR_FILE_DATALENGTH 0x200u
#define ATTR_FILE_DATAALLOCSIZE 0x400u

#define ATTR_FILE_RSRCLENGTH 0x1000u
#define ATTR_FILE_RSRCALLOCSIZE 0x2000u

/* « forkattr » quand FSOPT_ATTR_CMN_EXTENDED est donné */
#define ATTR_CMNEXT_RELPATH 0x4u
#define ATTR_CMNEXT_NOFIRMLINKPATH 0x20u
#define EXT_PATHS (ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_NOFIRMLINKPATH)
#define EXT_U64 0x718u /* PRIVATESIZE, LINKID, CLONEID, EXT_FLAGS, RECURSIVE_GENCOUNT */
#define EXT_DEVID 0x40u
#define EXT_FSID 0x80u

/* Attributs de volume : chaînes (attrreference_t), 4 et 8 octets, autres */
#define VOL_INFO 0x80000000u
#define VOL_STR 0x0010b000u /* MOUNTPOINT, NAME, MOUNTEDDEVICE, FSTYPENAME */
#define VOL_U64 0x3081007cu
#define VOL_U32 0x00684f83u
#define VOL_CAPABILITIES 0x00020000u
#define VOL_UUID 0x00040000u
#define VOL_ATTRIBUTES 0x40000000u

#define ATTR_DIR_LINKCOUNT 0x1u
#define ATTR_DIR_ENTRYCOUNT 0x2u
#define ATTR_DIR_MOUNTSTATUS 0x4u

#define FSOPT_NOFOLLOW 0x1u
#define FSOPT_PACK_INVAL_ATTRS 0x8u

struct attrlist {
    uint16_t bitmapcount, reserved;
    uint32_t commonattr, volattr, dirattr, fileattr, forkattr;
};

/* Attributs gérés, par groupe ; les autres sont refusés (EINVAL). */
#define CMN_SUPPORTED (ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE | \
    ATTR_CMN_OBJTAG | ATTR_CMN_OBJID | ATTR_CMN_OBJPERMANENTID | ATTR_CMN_PAROBJID | ATTR_CMN_SCRIPT | \
    ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_BKUPTIME | \
    ATTR_CMN_FNDRINFO | ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | \
    ATTR_CMN_GEN_COUNT | ATTR_CMN_DOCUMENT_ID | ATTR_CMN_USERACCESS | \
    ATTR_CMN_EXTENDED_SECURITY | ATTR_CMN_UUID | ATTR_CMN_GRPUUID | ATTR_CMN_FILEID | \
    ATTR_CMN_PARENTID | ATTR_CMN_FULLPATH | ATTR_CMN_ADDEDTIME | ATTR_CMN_ERROR | ATTR_CMN_DATA_PROTECT | \
    ATTR_CMN_RETURNED_ATTRS)
#define FILE_SUPPORTED (ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE | \
    ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DEVTYPE | ATTR_FILE_DATALENGTH | ATTR_FILE_DATAALLOCSIZE | \
    ATTR_FILE_RSRCLENGTH | ATTR_FILE_RSRCALLOCSIZE)
#define DIR_SUPPORTED (ATTR_DIR_LINKCOUNT | ATTR_DIR_ENTRYCOUNT | ATTR_DIR_MOUNTSTATUS)

static uint32_t objtype(mode_t m)
{
    switch (m & S_IFMT) {
    case S_IFREG: return 1;
    case S_IFDIR: return 2;
    case S_IFBLK: return 3;
    case S_IFCHR: return 4;
    case S_IFLNK: return 5;
    case S_IFSOCK: return 6;
    case S_IFIFO: return 7;
    default: return 0;
    }
}

struct packer { uint8_t *fixed, *var, *end; bool overflow; };

static void put(struct packer *p, const void *data, size_t n)
{
    size_t padded = (n + 3) & ~3ul;
    if (p->fixed + padded > p->end) { p->overflow = true; return; }
    memset(p->fixed, 0, padded);
    memcpy(p->fixed, data, n);
    p->fixed += padded;
}
static void put32(struct packer *p, uint32_t v) { put(p, &v, 4); }
static void put64(struct packer *p, uint64_t v) { put(p, &v, 8); }
static void put_ts(struct packer *p, struct timespec t)
{
    int64_t v[2] = {t.tv_sec, t.tv_nsec};
    put(p, v, 16);
}

/* Taille de la partie fixe pour une liste d'attributs donnée. */
static size_t fixed_size(const struct attrlist *al, bool is_dir, bool pack_inval)
{
    static const struct { uint32_t bit; uint8_t size; } cmn[] = {
        {ATTR_CMN_RETURNED_ATTRS, 20}, {ATTR_CMN_NAME, 8}, {ATTR_CMN_DEVID, 4}, {ATTR_CMN_FSID, 8},
        {ATTR_CMN_OBJTYPE, 4}, {ATTR_CMN_OBJTAG, 4}, {ATTR_CMN_OBJID, 8}, {ATTR_CMN_OBJPERMANENTID, 8},
        {ATTR_CMN_PAROBJID, 8}, {ATTR_CMN_SCRIPT, 4}, {ATTR_CMN_CRTIME, 16}, {ATTR_CMN_MODTIME, 16},
        {ATTR_CMN_CHGTIME, 16}, {ATTR_CMN_ACCTIME, 16}, {ATTR_CMN_BKUPTIME, 16}, {ATTR_CMN_FNDRINFO, 32},
        {ATTR_CMN_OWNERID, 4}, {ATTR_CMN_GRPID, 4}, {ATTR_CMN_ACCESSMASK, 4}, {ATTR_CMN_FLAGS, 4},
        {ATTR_CMN_GEN_COUNT, 4}, {ATTR_CMN_DOCUMENT_ID, 4}, {ATTR_CMN_USERACCESS, 4},
        {ATTR_CMN_FILEID, 8}, {ATTR_CMN_PARENTID, 8}, {ATTR_CMN_FULLPATH, 8}, {ATTR_CMN_ADDEDTIME, 16}, {ATTR_CMN_ERROR, 4},
        {ATTR_CMN_DATA_PROTECT, 4}, {ATTR_CMN_EXTENDED_SECURITY, 8}, {ATTR_CMN_UUID, 16}, {ATTR_CMN_GRPUUID, 16},
    };
    size_t n = 4;
    for (size_t i = 0; i < sizeof cmn / sizeof *cmn; i++)
        if (al->commonattr & cmn[i].bit) n += cmn[i].size;
    n += 8 * __builtin_popcount(al->forkattr & (EXT_PATHS | EXT_U64 | EXT_FSID)) + ((al->forkattr & EXT_DEVID) ? 4 : 0);
    if (al->volattr) {
        uint32_t v = al->volattr;
        return n + 8 * __builtin_popcount(v & (VOL_STR | VOL_U64)) + 4 * __builtin_popcount(v & VOL_U32) +
               ((v & VOL_CAPABILITIES) ? 32 : 0) + ((v & VOL_UUID) ? 16 : 0) + ((v & VOL_ATTRIBUTES) ? 40 : 0);
    }
    if (is_dir || pack_inval)
        n += 4 * __builtin_popcount(al->dirattr);
    if (!is_dir || pack_inval) {
        uint32_t f = al->fileattr;
        n += (f & ATTR_FILE_LINKCOUNT ? 4 : 0) + (f & ATTR_FILE_TOTALSIZE ? 8 : 0) +
             (f & ATTR_FILE_ALLOCSIZE ? 8 : 0) + (f & ATTR_FILE_IOBLOCKSIZE ? 4 : 0) +
             (f & ATTR_FILE_DEVTYPE ? 4 : 0) + (f & ATTR_FILE_DATALENGTH ? 8 : 0) +
             (f & ATTR_FILE_DATAALLOCSIZE ? 8 : 0) + (f & ATTR_FILE_RSRCLENGTH ? 8 : 0) +
             (f & ATTR_FILE_RSRCALLOCSIZE ? 8 : 0);
    }
    return n;
}

static void put_str(struct packer *p, const char *t)
{
    size_t n = strlen(t) + 1;
    int32_t ref[2] = {(int32_t)(p->var - p->fixed), (int32_t)n};
    memcpy(p->var, t, n);
    p->var += (n + 3) & ~3ul;
    put(p, ref, 8);
}

/* Volume unique « Macintosh HD » monté sur / (même identité que statfs). */
static const char *vol_str(uint32_t bit)
{
    return bit == 0x1000 ? "/" : bit == 0x2000 ? "Macintosh HD" : bit == 0x8000 ? "/dev/disk1s1" : "apfs";
}
static void put_vol(struct packer *p, uint32_t v)
{
    struct statfs f = {0};
    statfs("/", &f);
    uint64_t bs = (uint64_t)f.f_bsize;
    /* ordre des bits, sauf (observé avec TimeMachine) SPACEUSED (23) après
     * SPACEAVAIL et les attributs récents (19 à 22) après quota, réserve et ATTRIBUTES */
    static const uint8_t ordre[] = {0, 1, 2, 3, 4, 23, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 28, 29, 30, 19, 20, 21, 22};
    for (size_t k = 0; k < sizeof ordre; k++) {
        int i = ordre[k];
        uint32_t b = 1u << i;
        if (!(v & b)) continue;
        if (b & VOL_STR) put_str(p, vol_str(b));
        else if (b & VOL_U64)
            put64(p, b == 0x4 ? f.f_blocks * bs : b == 0x8 ? f.f_bfree * bs : b == 0x10 ? f.f_bavail * bs
                   : b == 0x20 || b == 0x40 ? 4096 : b == 0x800000 ? (f.f_blocks - f.f_bfree) * bs : 0);
        else if (b & VOL_U32)
            put32(p, b == 0x1 ? 0x1a : b == 0x2 ? 0x482b : b == 0x80 ? 4096 : b == 0x100 || b == 0x200 ? (uint32_t)(f.f_files - f.f_ffree)
                   : b == 0x800 ? 0xffffffffu : b == 0x4000 ? 0x1000 /* MNT_LOCAL */ : 0);
        else if (b == VOL_CAPABILITIES) {
            /* liens, fichiers creux, casse distinguée et conservée, 2 To,
             * identifiants 64 bits, chemin depuis un identifiant ; attrlist, verrous, xattr, échange */
            uint32_t c[8] = {0x00026f47, 0x000c4302, 0, 0, 0x03ffffff, 0x001fffff, 0, 0};
            put(p, c, 32);
        } else if (b == VOL_UUID) put(p, "Openmac-volume-1", 16);
        else if (b == VOL_ATTRIBUTES) {
            uint32_t a[10] = {CMN_SUPPORTED, 0xf0ffffff, DIR_SUPPORTED, FILE_SUPPORTED, 0,
                              CMN_SUPPORTED, 0xf0ffffff, DIR_SUPPORTED, FILE_SUPPORTED, 0};
            put(p, a, 40);
        }
    }
}
static void put_ext(struct packer *p, uint32_t x, const char *full, uint64_t ino)
{
    for (int i = 0; i < 12; i++) {
        uint32_t b = 1u << i;
        if (!(x & b)) continue;
        if (b & EXT_PATHS) put_str(p, b == ATTR_CMNEXT_RELPATH && full[0] == '/' ? full + 1 : full);
        else if (b == EXT_DEVID) put32(p, VOL_DEV);
        else if (b == EXT_FSID) { int32_t f[2] = {VOL_DEV, 0x1a}; put(p, f, 8); }
        else put64(p, b == 0x10 || b == 0x100 ? ino : 0); /* LINKID et CLONEID : le fichier lui-même */
    }
}

static __thread int t_dirfd; /* dossier en cours de listage (getattrlistbulk) */

/* Dossiers Unix de la racine, cachés par macOS dans le Finder (UF_HIDDEN). */
static uint32_t hidden_root(uint64_t parent, const char *name)
{
    static const char *const l[] = {"bin", "sbin", "usr", "etc", "var", "tmp", "private", "dev", "opt", "proc", "cores", "home"};
    for (size_t i = 0; parent == 2 && i < sizeof l / sizeof *l; i++)
        if (!strcmp(name, l[i])) return 0x8000;
    return 0;
}

/* Écrit un enregistrement dans [out, out+cap). Renvoie sa longueur, 0 si
 * pas assez de place. `bulk` : longueur alignée sur 8 octets. */
static size_t pack_entry(const struct attrlist *al, uint32_t options, const char *name, const char *full,
                         const struct stat *st, uint64_t parent_ino, uint8_t *out, size_t cap, bool bulk)
{
    bool is_dir = S_ISDIR(st->st_mode);
    bool inval = options & FSOPT_PACK_INVAL_ATTRS;
    struct attrlist sans_acl = *al;
    if ((al->commonattr & ATTR_CMN_RETURNED_ATTRS) && !inval) { /* aucune ACL : attribut omis, comme XNU */
        sans_acl.commonattr &= ~(ATTR_CMN_EXTENDED_SECURITY | ATTR_CMN_ERROR); /* et aucune erreur */
        al = &sans_acl;
    }
    /* racine du disque : dates fixes. La superposition est neuve dans chaque
     * processus ; or l'identifiant de volume de LaunchServices en dépend. */
    struct stat racine;
    if (mac_ino(st) == 2) {
        racine = *st;
        racine.st_ctim = racine.st_mtim = racine.st_atim = (struct timespec){1792665496, 0};
        st = &racine;
    }
    size_t fixed = fixed_size(al, is_dir, inval);
    size_t namelen = strlen(name) + 1;
    if (!full) full = name;
    size_t fulllen = strlen(full) + 1;
    size_t total = fixed + ((al->commonattr & ATTR_CMN_NAME) ? ((namelen + 3) & ~3ul) : 0) +
                   ((al->commonattr & ATTR_CMN_FULLPATH) ? ((fulllen + 3) & ~3ul) : 0);
    total += (size_t)__builtin_popcount(al->forkattr & EXT_PATHS) * ((fulllen + 3) & ~3ul);
    for (int i = 0; i < 31; i++)
        if (al->volattr & VOL_STR & (1u << i)) total += (strlen(vol_str(1u << i)) + 4) & ~3ul;
    if (bulk) total = (total + 7) & ~7ul;
    if (total > cap) return 0;
    memset(out, 0, total);
    struct packer p = {out, out + fixed, out + fixed, false};
    put32(&p, (uint32_t)total);

    uint32_t c = al->commonattr;
    if (c & ATTR_CMN_RETURNED_ATTRS) {
        uint32_t ret[5] = {c, al->volattr, is_dir ? al->dirattr : 0, is_dir ? 0 : al->fileattr, al->forkattr};
        put(&p, ret, 20);
    }
    if (c & ATTR_CMN_ERROR) put32(&p, 0); /* XNU le place avant tous les autres */
    if (c & ATTR_CMN_NAME) {
        int32_t off = (int32_t)(p.var - p.fixed);
        uint32_t len = (uint32_t)namelen;
        memcpy(p.var, name, namelen);
        p.var += (namelen + 3) & ~3ul;
        int32_t ref[2] = {off, (int32_t)len};
        put(&p, ref, 8);
    }
    int32_t dev = VOL_DEV;
    if (c & ATTR_CMN_DEVID) put32(&p, (uint32_t)dev);
    if (c & ATTR_CMN_FSID) { int32_t f[2] = {dev, 0x1a}; put(&p, f, 8); }
    if (c & ATTR_CMN_OBJTYPE) put32(&p, objtype(st->st_mode));
    if (c & ATTR_CMN_OBJTAG) put32(&p, 0);
    if (c & ATTR_CMN_OBJID) { uint32_t o[2] = {(uint32_t)mac_ino(st), 0}; put(&p, o, 8); }
    if (c & ATTR_CMN_OBJPERMANENTID) { uint32_t o[2] = {(uint32_t)mac_ino(st), 0}; put(&p, o, 8); }
    if (c & ATTR_CMN_PAROBJID) { uint32_t o[2] = {(uint32_t)parent_ino, 0}; put(&p, o, 8); }
    if (c & ATTR_CMN_SCRIPT) put32(&p, 0);
    if (c & ATTR_CMN_CRTIME) put_ts(&p, st->st_ctim);
    if (c & ATTR_CMN_MODTIME) put_ts(&p, st->st_mtim);
    if (c & ATTR_CMN_CHGTIME) put_ts(&p, st->st_ctim);
    if (c & ATTR_CMN_ACCTIME) put_ts(&p, st->st_atim);
    if (c & ATTR_CMN_BKUPTIME) put_ts(&p, (struct timespec){0, 0});
    if (c & ATTR_CMN_FNDRINFO) { uint8_t z[32] = {0}; put(&p, z, 32); }
    if (c & ATTR_CMN_OWNERID) put32(&p, st->st_uid);
    if (c & ATTR_CMN_GRPID) put32(&p, st->st_gid);
    if (c & ATTR_CMN_ACCESSMASK) put32(&p, st->st_mode & 07777);
    if (c & ATTR_CMN_FLAGS && bulk) put32(&p, hidden_root(parent_ino, name) | mac_flags(t_dirfd, name));
    else if (c & ATTR_CMN_FLAGS) {
        char fb[4096];
        put32(&p, hidden_root(parent_ino, name) | (full[0] != '/' ? 0 : mac_flags(AT_FDCWD, path_to_host(full, fb, sizeof fb))));
    }
    if (c & ATTR_CMN_GEN_COUNT) put32(&p, 0);
    if (c & ATTR_CMN_DOCUMENT_ID) put32(&p, 0);
    if (c & ATTR_CMN_USERACCESS) put32(&p, 7); /* R_OK|W_OK|X_OK, approximation */
    if (c & ATTR_CMN_EXTENDED_SECURITY) { int32_t ref[2] = {(int32_t)(p.var - p.fixed), 0}; put(&p, ref, 8); } /* sans ACL */
    if (c & (ATTR_CMN_UUID | ATTR_CMN_GRPUUID)) { /* mêmes UUID que opendirectoryd (launchd.c) */
        uint8_t u[16] = {0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa};
        uint8_t g[16] = {0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef};
        uint32_t bu = __builtin_bswap32(st->st_uid), bg = __builtin_bswap32(st->st_gid);
        memcpy(u + 12, &bu, 4);
        memcpy(g + 12, &bg, 4);
        if (c & ATTR_CMN_UUID) put(&p, u, 16);
        if (c & ATTR_CMN_GRPUUID) put(&p, g, 16);
    }
    if (c & ATTR_CMN_FILEID) put64(&p, mac_ino(st));
    if (c & ATTR_CMN_PARENTID) put64(&p, parent_ino);
    if (c & ATTR_CMN_FULLPATH) { /* chemin complet (realpath de la libc) */
        int32_t off = (int32_t)(p.var - p.fixed);
        memcpy(p.var, full, fulllen);
        p.var += (fulllen + 3) & ~3ul;
        int32_t ref[2] = {off, (int32_t)fulllen};
        put(&p, ref, 8);
    }
    if (c & ATTR_CMN_ADDEDTIME) put_ts(&p, st->st_ctim);
    if (c & ATTR_CMN_DATA_PROTECT) put32(&p, 0);
    if (al->volattr) {
        put_vol(&p, al->volattr);
        put_ext(&p, al->forkattr, full, mac_ino(st));
        return total;
    }

    if (is_dir || inval) {
        uint32_t d = al->dirattr;
        if (d & ATTR_DIR_LINKCOUNT) put32(&p, (uint32_t)st->st_nlink);
        if (d & ATTR_DIR_ENTRYCOUNT) { /* compte réel pour un fichier isolé, pas pour les listes */
            uint32_t n = 0;
            char hb[4096];
            DIR *dp = bulk || full[0] != '/' ? NULL : opendir(path_to_host(full, hb, sizeof hb));
            while (dp && readdir(dp)) n++;
            if (dp) closedir(dp);
            put32(&p, n > 2 ? n - 2 : 0);
        }
        if (d & ATTR_DIR_MOUNTSTATUS) put32(&p, mac_ino(st) == 2 ? 1 : 0); /* DIR_MNTSTATUS_MNTPOINT */
    }
    if (!is_dir || inval) {
        uint32_t f = al->fileattr;
        if (f & ATTR_FILE_LINKCOUNT) put32(&p, (uint32_t)st->st_nlink);
        if (f & ATTR_FILE_TOTALSIZE) put64(&p, (uint64_t)st->st_size);
        if (f & ATTR_FILE_ALLOCSIZE) put64(&p, (uint64_t)st->st_blocks * 512);
        if (f & ATTR_FILE_IOBLOCKSIZE) put32(&p, (uint32_t)st->st_blksize);
        if (f & ATTR_FILE_DEVTYPE) put32(&p, (uint32_t)((major(st->st_rdev) << 24) | minor(st->st_rdev)));
        if (f & ATTR_FILE_DATALENGTH) put64(&p, (uint64_t)st->st_size);
        if (f & ATTR_FILE_DATAALLOCSIZE) put64(&p, (uint64_t)st->st_blocks * 512);
        if (f & ATTR_FILE_RSRCLENGTH) put64(&p, 0);
        if (f & ATTR_FILE_RSRCALLOCSIZE) put64(&p, 0);
    }
    put_ext(&p, al->forkattr, full, mac_ino(st));
    return total;
}

static bool supported(const struct attrlist *al)
{
    return al->bitmapcount == 5 && !(al->commonattr & ~CMN_SUPPORTED) && !(al->volattr & 0x0f000000u) &&
           !(al->fileattr & ~FILE_SUPPORTED) && !(al->dirattr & ~DIR_SUPPORTED) &&
           !(al->forkattr & ~(EXT_PATHS | EXT_U64 | EXT_DEVID | EXT_FSID));
}

/* getattrlist(path, attrlist, buf, size, options) et fgetattrlist(fd, ...) */
void do_getattrlist(struct sc *s, int fd, const char *path)
{
    const struct attrlist *al = (const void *)s->a[1];
    uint32_t options = (uint32_t)s->a[4];
    if (!supported(al)) {
        LOG(1, "getattrlist : attributs non gérés (cmn %#x vol %#x dir %#x file %#x ext %#x)\n", al->commonattr,
            al->volattr, al->dirattr, al->fileattr, al->forkattr);
        s->err = 45; /* ENOTSUP */
        return;
    }
    LOG(2, "getattrlist : cmn %#x vol %#x dir %#x file %#x ext %#x options %#x\n", al->commonattr, al->volattr, al->dirattr,
        al->fileattr, al->forkattr, options);
    if (al->commonattr & ATTR_CMN_EXTENDED_SECURITY) log_apple_backtrace("getattrlist"); /* niveau 2 */
    struct stat st, pst = {0};
    int r = path ? fstatat(AT_FDCWD, path, &st, (options & FSOPT_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0)
                 : fstat(fd, &st);
    if (r) { s->err = errno_to_darwin(errno); return; }
    char name[1024] = "/";
    if (path) {
        const char *b = strrchr(path, '/');
        snprintf(name, sizeof name, "%s", b && b[1] ? b + 1 : path);
    }
    uint8_t tmp[8192];
    /* chemin complet résolu (liens suivis), vu de macOS */
    char full[1024] = "/", host[4096];
    if (path ? realpath(path, host) != NULL : false) path_to_mac(host, full, sizeof full);
    else if (!path) {
        char lk[64];
        snprintf(lk, sizeof lk, "/proc/thread-self/fd/%d", fd);
        ssize_t k = readlink(lk, host, sizeof host - 1);
        if (k > 0) { host[k] = 0; path_to_mac(host, full, sizeof full); }
    }
    /* dossier parent (1 pour celui de la racine, comme sur un Mac) */
    uint64_t parent = 1;
    char dir[4096];
    bool nofollow = path && (options & FSOPT_NOFOLLOW) && S_ISLNK(st.st_mode);
    if (nofollow) snprintf(dir, sizeof dir, "%s", path);
    else path_to_host(full, dir, sizeof dir);
    char *slash = strrchr(dir, '/');
    if (mac_ino(&st) != 2 && slash) {
        slash[slash == dir] = 0;
        if (!stat(dir, &pst)) parent = mac_ino(&pst);
    }
    if (!nofollow && full[0] == '/') {
        fsid_seen(mac_ino(&st), full);
        if (parent > 2) {
            char up[1024];
            snprintf(up, sizeof up, "%s", full);
            char *u = strrchr(up, '/');
            if (u && u != up) { *u = 0; fsid_seen(parent, up); }
        }
        const char *b = strrchr(full, '/'); /* nom réel, même pour /.vol/… */
        if (b && b[1]) snprintf(name, sizeof name, "%s", b + 1);
    }
    size_t n = pack_entry(al, options, name, full, &st, parent, tmp, sizeof tmp, false);
    size_t cap = s->a[3];
    /* Le tampon de l'appelant peut être plus petit : on tronque, et la
     * longueur en tête indique la taille complète. */
    memcpy((void *)s->a[2], tmp, n < cap ? n : cap);
}

/* getattrlistbulk(dirfd, attrlist, buf, size, options) */
struct linux_dirent64 { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; };

void do_getattrlistbulk(struct sc *s)
{
    int dirfd = (int)s->a[0];
    const struct attrlist *al = (const void *)s->a[1];
    uint8_t *out = (uint8_t *)s->a[2];
    size_t cap = s->a[3];
    uint32_t options = (uint32_t)s->a[4];
    if (!supported(al)) {
        LOG(1, "getattrlistbulk : attributs non gérés (cmn %#x dir %#x file %#x)\n", al->commonattr,
            al->dirattr, al->fileattr);
        s->err = 22; /* EINVAL */
        return;
    }
    struct stat dst;
    fstat(dirfd, &dst);
    t_dirfd = dirfd;
    char lk[64], dhost[4096], dmac[1024] = "";
    snprintf(lk, sizeof lk, "/proc/thread-self/fd/%d", dirfd);
    ssize_t dk = readlink(lk, dhost, sizeof dhost - 1);
    if (dk > 0) { dhost[dk] = 0; path_to_mac(dhost, dmac, sizeof dmac); }
    uint8_t buf[8192];
    size_t used = 0;
    int count = 0;
    for (;;) {
        off_t before = lseek(dirfd, 0, SEEK_CUR);
        long n = syscall(SYS_getdents64, dirfd, buf, sizeof buf);
        if (n < 0) { s->err = errno_to_darwin(errno); return; }
        if (n == 0) break;
        for (long off = 0; off < n;) {
            struct linux_dirent64 *d = (void *)(buf + off);
            off += d->reclen;
            if (!strcmp(d->name, ".") || !strcmp(d->name, "..") || nom_cache(d->name)) continue;
            struct stat st;
            if (fstatat(dirfd, d->name, &st, AT_SYMLINK_NOFOLLOW)) continue;
            char pm[1300];
            snprintf(pm, sizeof pm, "%s/%s", dmac[1] ? dmac : "", d->name);
            if (dmac[0] == '/') fsid_seen(mac_ino(&st), pm);
            size_t len = pack_entry(al, options, d->name, NULL, &st, mac_ino(&dst), out + used, cap - used, true);
            if (len == 0) {
                /* Plus de place : reprendre à cette entrée au prochain appel. */
                long back = 0;
                for (long o = 0; o < off - d->reclen;) { /* d_off de l'entrée précédente */
                    struct linux_dirent64 *e = (void *)(buf + o);
                    back = e->off;
                    o += e->reclen;
                }
                lseek(dirfd, off - d->reclen == 0 ? before : back, SEEK_SET);
                s->rv = count;
                return;
            }
            used += len;
            count++;
        }
    }
    s->rv = count;
}
