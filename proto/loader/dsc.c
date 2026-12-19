/*
 * Mappage du dyld shared cache à son adresse préférée (sans glissement ASLR)
 * puis application des « slide infos » v2, comme le ferait le noyau XNU.
 * Format : dyld_cache_format.h (source ouverte de dyld).
 */
#include "common.h"
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include "mach-o-mini.h"

struct mapping_slide {
    uint64_t address, size, file_offset, slide_info_offset, slide_info_size, flags;
    uint32_t max_prot, init_prot;
};

struct slide_info2 {
    uint32_t version, page_size, page_starts_offset, page_starts_count;
    uint32_t page_extras_offset, page_extras_count;
    uint64_t delta_mask, value_add;
};

#define PAGE_ATTR_EXTRA     0x8000
#define PAGE_ATTR_NO_REBASE 0x4000
#define PAGE_ATTR_END       0x8000

/* Parcourt une chaîne de pointeurs à reloger dans une page (slide = 0). */
static void rebase_chain(uint8_t *page, uint32_t offset, const struct slide_info2 *si)
{
    uint64_t delta_mask = si->delta_mask;
    uint64_t value_mask = ~delta_mask;
    unsigned delta_shift = __builtin_ctzll(delta_mask) - 2;
    uint32_t delta = 1;
    while (delta != 0) {
        uint64_t *loc = (uint64_t *)(page + offset);
        uint64_t raw = *loc;
        delta = (uint32_t)((raw & delta_mask) >> delta_shift);
        uint64_t v = raw & value_mask;
        if (v != 0)
            v += si->value_add; /* + glissement, ici 0 */
        *loc = v;
        offset += delta;
    }
}

static void apply_slide_v2(int fd, const struct mapping_slide *m)
{
    uint8_t *buf = malloc(m->slide_info_size);
    if (!buf || pread(fd, buf, m->slide_info_size, m->slide_info_offset) != (ssize_t)m->slide_info_size)
        DIE("lecture des slide infos impossible\n");
    const struct slide_info2 *si = (const void *)buf;
    if (si->version != 2)
        DIE("slide info v%u non gérée\n", si->version);
    const uint16_t *starts = (const void *)(buf + si->page_starts_offset);
    const uint16_t *extras = (const void *)(buf + si->page_extras_offset);
    for (uint32_t i = 0; i < si->page_starts_count; i++) {
        uint16_t start = starts[i];
        uint8_t *page = (uint8_t *)(m->address + (uint64_t)i * si->page_size);
        if (start == PAGE_ATTR_NO_REBASE)
            continue;
        if (start & PAGE_ATTR_EXTRA) {
            uint16_t j = start & 0x3fff;
            uint16_t e;
            do {
                e = extras[j++];
                rebase_chain(page, (uint32_t)(e & 0x3fff) * 4, si);
            } while (!(e & PAGE_ATTR_END));
        } else {
            rebase_chain(page, (uint32_t)start * 4, si);
        }
    }
    free(buf);
}

/* Zones déjà recalées, gardées sur disque à côté du cache : le résultat est le
 * même pour tous les processus (pas d'ASLR). Projetées depuis un fichier, elles
 * sont partagées ; seules les pages réellement modifiées sont copiées. Sans
 * cela, chaque processus garde environ 360 Mo à lui. Le nom porte la taille et
 * la date du cache : un autre cache donne d'autres fichiers. */
static void nom_recale(char *out, size_t n, const char *path, int fd, uint32_t i)
{
    struct stat st;
    const char *base = strrchr(path, '/');
    if (!base || fstat(fd, &st)) { *out = 0; return; }
    int k = snprintf(out, n, "%.*s/.recale1-%s-%u-%llx-%llx.%lx", (int)(base - path), path, base + 1, i,
                     (unsigned long long)st.st_size, (unsigned long long)st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    if (k < 0 || (size_t)k >= n) *out = 0;
}

static bool projeter_recale(const char *nom, const struct mapping_slide *m, int prot, bool remplacer)
{
    int fd = *nom ? open(nom, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return false;
    struct stat st;
    void *p = MAP_FAILED;
    if (fstat(fd, &st) == 0 && (uint64_t)st.st_size == m->size)
        p = mmap((void *)m->address, m->size, prot, MAP_PRIVATE | (remplacer ? MAP_FIXED : MAP_FIXED_NOREPLACE), fd, 0);
    close(fd);
    if (p != MAP_FAILED && p != (void *)m->address) { munmap(p, m->size); return false; }
    return p != MAP_FAILED;
}

/* Enregistre la zone recalée en mémoire ; renommage final : jamais de fichier incomplet. */
static bool garder_recale(const char *nom, const struct mapping_slide *m)
{
    if (!*nom) return false;
    char tmp[1400];
    if (snprintf(tmp, sizeof tmp, "%s.%d", nom, (int)getpid()) >= (int)sizeof tmp) return false;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    uint64_t f = 0;
    while (f < m->size) {
        ssize_t w = write(fd, (const void *)(m->address + f), m->size - f);
        if (w <= 0) break;
        f += (uint64_t)w;
    }
    bool ok = f == m->size && fdatasync(fd) == 0;
    if (close(fd)) ok = false;
    if (ok && rename(tmp, nom) == 0) return true;
    unlink(tmp);
    return false;
}

/* Zones inscriptibles du cache (pour retrouver les messages __crash_info). */
uint64_t g_rw_regions[64][2];
int g_n_rw_regions;

/* Trous entre les morceaux du cache : dyld considère que toute adresse de cette zone appartient au cache. Une bibliothèque
 * que Linux y placerait (quand l'espace du dessus est plein) serait introuvable : WindowServer en mourait. On les réserve. */
static uint64_t morceaux[512][2];
static int n_morceaux;
static void noter_morceau(uint64_t debut, uint64_t taille)
{
    if (n_morceaux >= 512) return;
    int i = n_morceaux++;
    for (; i && morceaux[i - 1][0] > debut; i--) memcpy(morceaux[i], morceaux[i - 1], sizeof morceaux[i]);
    morceaux[i][0] = debut;
    morceaux[i][1] = (debut + taille + 0xfff) & ~0xfffull;
}
static void boucher_trous(void)
{
    for (int i = 1; i < n_morceaux && n_morceaux < 512; i++) {
        uint64_t a = morceaux[i - 1][1], b = morceaux[i][0];
        if (b > a && mmap((void *)a, b - a, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != (void *)a)
            LOG(1, "cache : trou %#lx-%#lx non réservé\n", a, b);
    }
}

static void map_one(const char *path, struct dsc_info *out, bool is_main)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        DIE("ouverture de %s impossible\n", path);
    uint8_t hdr[0x400];
    if (pread(fd, hdr, sizeof hdr, 0) != sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0)
        DIE("%s n'est pas un dyld shared cache\n", path);
    uint32_t mws_off, mws_cnt;
    memcpy(&mws_off, hdr + 312, 4);
    memcpy(&mws_cnt, hdr + 316, 4);
    if (is_main)
        memcpy(&out->base, hdr + 224, 8);

    for (uint32_t i = 0; i < mws_cnt; i++) {
        struct mapping_slide m;
        if (pread(fd, &m, sizeof m, mws_off + i * sizeof m) != sizeof m)
            DIE("mapping illisible dans %s\n", path);
        int prot = (m.init_prot & 1 ? PROT_READ : 0) | (m.init_prot & 2 ? PROT_WRITE : 0) |
                   (m.init_prot & 4 ? PROT_EXEC : 0);
        char recale[1300] = "";
        if (m.slide_info_size && !getenv("OPENMAC_SANS_RECALE")) nom_recale(recale, sizeof recale, path, fd, i);
        if (*recale && projeter_recale(recale, &m, prot, false)) goto projetee;
        /* Privé + écriture temporaire pour appliquer les slide infos. */
        int map_prot = m.slide_info_size ? (PROT_READ | PROT_WRITE) : prot;
        void *p = mmap((void *)m.address, m.size, map_prot, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd,
                       m.file_offset);
        if (p != (void *)m.address)
            DIE("mmap %#lx (+%#lx) de %s a échoué\n", m.address, m.size, path);
        if (m.slide_info_size) {
            apply_slide_v2(fd, &m);
            mprotect(p, m.size, prot);
            if (garder_recale(recale, &m)) projeter_recale(recale, &m, prot, true);
        }
projetee:
        noter_morceau(m.address, m.size);
        if ((prot & PROT_WRITE) && g_n_rw_regions < 64) {
            g_rw_regions[g_n_rw_regions][0] = m.address;
            g_rw_regions[g_n_rw_regions][1] = m.size;
            g_n_rw_regions++;
        }
        LOG(2, "cache %#lx-%#lx prot=%d\n", m.address, m.address + m.size, prot);
    }
    close(fd);
}

/* Cherche dyld dans le cache. Les caches récents rangent l'adresse de
 * l'en-tête Mach-O de dyld et celle de son point d'entrée aux offsets 0x78
 * et 0x80 de l'en-tête (anciens champs progClosures réaffectés) ; on vérifie
 * qu'il s'agit bien d'un Mach-O de type MH_DYLINKER. */
static void find_dyld(struct dsc_info *out)
{
    const uint8_t *hdr = (const void *)out->base;
    uint64_t v, e;
    memcpy(&v, hdr + 0x78, 8);
    memcpy(&e, hdr + 0x80, 8);
    if (v < out->base || v >= out->base + 0x40000000ull || (v & 0xfff))
        return;
    const struct mach_header_64 *mh = (const void *)v;
    if (mh->magic == MH_MAGIC_64 && mh->filetype == MH_DYLINKER && e > v && e < v + 0x1000000) {
        out->dyld_mh = v;
        out->dyld_entry = e;
    }
}

/* Zone « dynamic data » : le noyau y écrit une signature et l'identité du
 * fichier de cache (système de fichiers + inode) pour que dyld vérifie quel
 * cache est mappé. Offset et taille : champs 0x1f0/0x1f8 de l'en-tête. */
static void map_dynamic_data(const char *path, struct dsc_info *out)
{
    const uint8_t *hdr = (const void *)out->base;
    uint64_t off, size;
    memcpy(&off, hdr + 0x1f0, 8);
    memcpy(&size, hdr + 0x1f8, 8);
    if (!off || !size || size > (1 << 20))
        return;
    void *p = mmap((void *)(out->base + off), size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)(out->base + off))
        DIE("mmap des données dynamiques du cache impossible\n");
    noter_morceau(out->base + off, size);
    struct stat st;
    stat(path, &st);
    /* Disposition v3 (DyldSharedCache::DynamicRegion, dyld open source) :
     * signature, FileIdTuple (fsid_t + fsobj_id_t), décalages des chemins du
     * cryptex OS et du cache, puis deux drapeaux 128 bits de « function
     * variants ». Les chaînes suivent la structure (80 octets). */
    struct dynamic_region {
        char magic[16];
        int32_t fsid[2];
        uint32_t objno, generation;
        uint32_t cryptex_path_off, cache_path_off;
        uint64_t pad;
        __uint128_t system_flags, processor_flags;
    } *dd = p;
    _Static_assert(sizeof(struct dynamic_region) == 80, "DynamicRegion v3");
    memcpy(dd->magic, "dyld_data    v3", 16);
    dd->fsid[0] = (int32_t)st.st_dev;
    dd->fsid[1] = 0;
    dd->objno = (uint32_t)mac_ino(&st);
    dd->generation = (uint32_t)(mac_ino(&st) >> 32);
    static const char cryptex[] = "/System/Volumes/Preboot/Cryptexes/OS";
    static const char cache_mac[] =
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h";
    dd->cryptex_path_off = sizeof *dd;
    memcpy((char *)p + dd->cryptex_path_off, cryptex, sizeof cryptex);
    dd->cache_path_off = dd->cryptex_path_off + sizeof cryptex;
    memcpy((char *)p + dd->cache_path_off, cache_mac, sizeof cache_mac);
    fsid_register(mac_ino(&st), cache_mac);
    mprotect(p, size, PROT_READ);
    LOG(2, "données dynamiques du cache à %p\n", p);
}

void dsc_map(const char *main_cache_path, struct dsc_info *out)
{
    memset(out, 0, sizeof *out);
    map_one(main_cache_path, out, true);
    map_dynamic_data(main_cache_path, out);
    char sub[1100];
    for (int i = 1; i < 100; i++) {
        snprintf(sub, sizeof sub, "%s.%02d", main_cache_path, i);
        if (access(sub, R_OK) != 0)
            break;
        map_one(sub, out, false);
    }
    boucher_trous();
    find_dyld(out);
    LOG(1, "cache mappé à %#lx, dyld %#lx entrée %#lx\n", out->base, out->dyld_mh, out->dyld_entry);
}
