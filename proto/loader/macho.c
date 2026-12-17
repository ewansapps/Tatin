#define _GNU_SOURCE
/*
 * Chargement d'un fichier Mach-O x86_64 (éventuellement « fat ») en mémoire,
 * comme le fait le noyau pour l'exécutable principal et pour dyld.
 */
#include "common.h"
#include "mach-o-mini.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE 4096ull
#define TRUNC(x) ((x) & ~(PAGE - 1))
#define ROUND(x) (((x) + PAGE - 1) & ~(PAGE - 1))

/* Renvoie l'offset de la tranche x86_64 dans le fichier. */
uint64_t tranche_x86(int fd) /* (uint64_t)-1 si absente */
{
    struct fat_header fh;
    if (pread(fd, &fh, sizeof fh, 0) != sizeof fh)
        DIE("fichier Mach-O trop court\n");
    if (fh.magic == MH_MAGIC_64)
        return 0;
    if (ntohl(fh.magic) != FAT_MAGIC)
        DIE("format non reconnu (magic %#x)\n", fh.magic);
    uint32_t n = ntohl(fh.nfat_arch);
    for (uint32_t i = 0; i < n; i++) {
        struct fat_arch fa;
        pread(fd, &fa, sizeof fa, sizeof fh + i * sizeof fa);
        if ((int32_t)ntohl(fa.cputype) == CPU_TYPE_X86_64)
            return ntohl(fa.offset);
    }
    return (uint64_t)-1;
}

static uint64_t find_slice(int fd)
{
    uint64_t r = tranche_x86(fd);
    if (r == (uint64_t)-1) DIE("pas de tranche x86_64 dans ce binaire universel\n");
    return r;
}

static int to_prot(int p)
{
    return (p & 1 ? PROT_READ : 0) | (p & 2 ? PROT_WRITE : 0) | (p & 4 ? PROT_EXEC : 0);
}

/* entitlements de l'exécutable principal (blobs de la signature, en-tête compris) */
uint8_t *g_ent_xml, *g_ent_der;
uint32_t g_ent_xml_len, g_ent_der_len;
uint8_t *g_cs_id, *g_cs_team, *g_cdhash;
uint32_t g_cs_id_len, g_cs_team_len, g_cdhash_len;

/* chaîne au format de csops(IDENTITY, TEAMID) : 4 octets nuls, longueur totale (gros-boutiste), texte */
static uint8_t *cs_chaine(const uint8_t *cd, uint32_t len, uint32_t off, uint32_t *n)
{
    if (!off || off >= len) return NULL;
    uint32_t t = (uint32_t)strnlen((const char *)cd + off, len - off);
    if (off + t >= len) return NULL;
    uint8_t *b = calloc(1, t + 9);
    *n = t + 9;
    uint32_t be = __builtin_bswap32(*n);
    memcpy(b + 4, &be, 4);
    memcpy(b + 8, cd + off, t);
    return b;
}
/* CodeDirectory en SHA-256 : identité, équipe et cdhash (20 premiers octets) */
static void lire_codedirectory(const uint8_t *cd, uint32_t len)
{
    if (len < 52 || __builtin_bswap32(*(const uint32_t *)cd) != 0xfade0c02u || cd[37] != 2) return;
    uint8_t h[32];
    sha256(cd, len, h);
    g_cdhash = malloc(20);
    memcpy(g_cdhash, h, g_cdhash_len = 20);
    g_cs_id = cs_chaine(cd, len, __builtin_bswap32(*(const uint32_t *)(cd + 20)), &g_cs_id_len);
    if (__builtin_bswap32(*(const uint32_t *)(cd + 8)) >= 0x20200)
        g_cs_team = cs_chaine(cd, len, __builtin_bswap32(*(const uint32_t *)(cd + 48)), &g_cs_team_len);
}

void macho_load(const char *host_path, uint64_t slide, struct macho_image *out)
{
    memset(out, 0, sizeof *out);
    int fd = open(host_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        DIE("ouverture de %s impossible\n", host_path);
    uint64_t base = find_slice(fd);

    struct mach_header_64 mh;
    pread(fd, &mh, sizeof mh, base);
    if (mh.magic != MH_MAGIC_64 || mh.cputype != CPU_TYPE_X86_64)
        DIE("%s : pas un Mach-O x86_64\n", host_path);
    uint8_t *cmds = malloc(mh.sizeofcmds);
    pread(fd, cmds, mh.sizeofcmds, base + sizeof mh);
    out->is_dylinker = mh.filetype == MH_DYLINKER;
    out->slide = slide;

    uint8_t *p = cmds;
    for (uint32_t i = 0; i < mh.ncmds; i++, p += ((struct load_command *)p)->cmdsize) {
        struct load_command *lc = (void *)p;
        if (lc->cmd == LC_SEGMENT_64) {
            struct segment_command_64 *sg = (void *)p;
            if (sg->vmsize == 0 || (sg->initprot == 0 && sg->filesize == 0))
                continue; /* __PAGEZERO : laissé non mappé */
            uint64_t addr = sg->vmaddr + slide;
            int prot = to_prot(sg->initprot);
            uint64_t map_end = addr + ROUND(sg->filesize);
            if (sg->filesize) {
                void *r = mmap((void *)addr, ROUND(sg->filesize), prot | PROT_WRITE,
                               MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, base + sg->fileoff);
                if (r != (void *)addr)
                    DIE("mmap du segment %.16s à %#lx impossible\n", sg->segname, addr);
                /* Zéro après la fin des données du fichier dans la dernière page. */
                if (sg->filesize < sg->vmsize && (sg->filesize & (PAGE - 1)))
                    memset((void *)(addr + sg->filesize), 0, PAGE - (sg->filesize & (PAGE - 1)));
                mprotect(r, ROUND(sg->filesize), prot);
            }
            uint64_t end = addr + ROUND(sg->vmsize);
            if (end > map_end) {
                void *r = mmap((void *)map_end, end - map_end, prot,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
                if (r != (void *)map_end)
                    DIE("mmap bss de %.16s impossible\n", sg->segname);
            }
            if (sg->fileoff == 0 && sg->filesize)
                out->mh = addr;
            LOG(2, "segment %-16.16s %#lx-%#lx prot=%d\n", sg->segname, addr, end, prot);
        } else if (lc->cmd == 0x1d && !out->is_dylinker) { /* LC_CODE_SIGNATURE : entitlements */
            uint32_t off = ((uint32_t *)p)[2], len = ((uint32_t *)p)[3];
            uint8_t *sb = len >= 12 && len < (64u << 20) ? malloc(len) : NULL;
            if (sb && pread(fd, sb, len, base + off) == (ssize_t)len && __builtin_bswap32(*(uint32_t *)sb) == 0xfade0cc0u) {
                uint32_t count = __builtin_bswap32(((uint32_t *)sb)[2]);
                for (uint32_t k = 0; k < count && 12 + 8 * k + 8 <= len; k++) {
                    uint32_t type = __builtin_bswap32(*(uint32_t *)(sb + 12 + 8 * k));
                    uint32_t bo = __builtin_bswap32(*(uint32_t *)(sb + 16 + 8 * k));
                    bool cd = type == 0 || (type >= 0x1000 && type < 0x1005);
                    if ((type != 5 && type != 7 && !cd) || bo + 8 > len) continue;
                    uint32_t bl = __builtin_bswap32(*(uint32_t *)(sb + bo + 4));
                    if (bl < 8 || bo + bl > len) continue;
                    if (cd) { lire_codedirectory(sb + bo, bl); continue; }
                    uint8_t *copy = malloc(bl);
                    memcpy(copy, sb + bo, bl);
                    /* Le bac à sable d'Apple (secinitd, containermanagerd, Seatbelt)
                     * n'existe pas ici : l'option n'est pas déclarée, le programme
                     * garde l'isolation du chargeur (sandbox.c). */
                    static const char sbx[] = "com.apple.security.app-sandbox";
                    char *hit = memmem(copy, bl, sbx, sizeof sbx - 1);
                    if (hit && !getenv("OPENMAC_BAC_A_SABLE")) hit[sizeof sbx - 2] = '-';
                    if (type == 5) { g_ent_xml = copy; g_ent_xml_len = bl; }
                    else { g_ent_der = copy; g_ent_der_len = bl; }
                }
                LOG(1, "signature : entitlements %u octets (XML), %u octets (DER)\n", g_ent_xml_len, g_ent_der_len);
            }
            free(sb);
        } else if (lc->cmd == LC_UNIXTHREAD) {
            /* cmd, cmdsize, flavor, count, puis l'état des registres */
            struct x86_thread_state64 *ts = (void *)(p + 16);
            out->entry = ts->rip + slide;
        }
    }
    free(cmds);
    close(fd);
    if (!out->mh)
        DIE("%s : en-tête Mach-O non mappé\n", host_path);
}
