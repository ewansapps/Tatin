/*
 * Isolement du processus macOS dans sa racine, sans privilèges : espace de
 * noms utilisateur + espace de noms de montage, montages « bind » des
 * dossiers système de l'hôte nécessaires, puis chroot. À l'intérieur, chemins
 * macOS et chemins hôtes coïncident.
 */
#include "common.h"
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <errno.h>
#include <unistd.h>

static void write_file(const char *path, const char *data)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, data, strlen(data)) != (ssize_t)strlen(data))
        DIE("écriture de %s impossible\n", path);
    close(fd);
}

/* Ubuntu accepte unshare mais refuse ensuite l'écriture de uid_map */
static void refus_ubuntu(void)
{
    char c = 0;
    int fd = open("/proc/sys/kernel/apparmor_restrict_unprivileged_userns", O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && read(fd, &c, 1) == 1 && c == '1')
        fprintf(stderr, "[openmac] Ubuntu : sudo bash scripts/ubuntu-apparmor.sh\n");
    if (fd >= 0) close(fd);
}

static void bind(const char *src, const char *root, const char *dst)
{
    char target[4096];
    snprintf(target, sizeof target, "%s%s", root, dst);
    if (mount(src, target, NULL, MS_BIND | MS_REC, NULL))
        DIE("montage de %s sur %s impossible\n", src, target);
}

/* Crée les dossiers intermédiaires de path (dans un tmpfs). */
static void mkdirs(const char *path);

/* Dossier personnel de Linux, montré à macOS sans ses éléments cachés (clés SSH, profils de navigateur…), recouverts un
 * à un. Ce n'est pas une barrière contre un programme hostile : il tourne avec les droits de l'utilisateur. */
static void lier_linux(const char *src, const char *target, const char *stage)
{
    struct stat st;
    if (stat(src, &st) || !S_ISDIR(st.st_mode)) return;
    char vide[300], rien[300], p[4096];
    snprintf(vide, sizeof vide, "%s/vide", stage);
    snprintf(rien, sizeof rien, "%s/rien", stage);
    mkdir(vide, 0555);
    close(open(rien, O_WRONLY | O_CREAT | O_CLOEXEC, 0444));
    mkdirs(target);
    if (mount(src, target, NULL, MS_BIND | MS_REC, NULL)) { LOG(0, "attention : dossier Linux %s inaccessible\n", src); return; }
    int n = 0;
    bool sur = true;
    DIR *d = opendir(target);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] != '.' || !strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(p, sizeof p, "%s/%s", target, e->d_name);
        if (lstat(p, &st) || S_ISLNK(st.st_mode)) continue;
        if (mount(S_ISDIR(st.st_mode) ? vide : rien, p, NULL, MS_BIND, NULL) && errno != ENOENT) { sur = false; break; }
        mount(NULL, p, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
        n++;
    }
    if (d) closedir(d);
    if (!d || !sur) { umount2(target, MNT_DETACH); LOG(0, "attention : dossier Linux non montré (masquage impossible)\n"); return; }
    LOG(1, "dossier Linux %s -> %s (%d éléments cachés masqués)\n", src, target, n);
}

static void mkdirs(const char *path)
{
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(buf, 0755); *p = '/'; }
    mkdir(buf, 0755);
}

/* Superpose RACINE (prioritaire) au volume Système de macOS (lecture seule) ;
 * les écritures vont dans un tmpfs jetable. Renvoie la racine fusionnée, ou
 * NULL si overlayfs refuse (on garde alors RACINE seule). */
static const char *overlay_root(const char *root, const char *system)
{
    static char stage[256], merged[300];
    char upper[300], work[300], opts[8192];
    snprintf(stage, sizeof stage, "/tmp/.openmac-%u", getuid());
    mkdir(stage, 0700);
    if (mount("tmpfs", stage, "tmpfs", 0, "mode=700")) {
        LOG(0, "attention : tmpfs de superposition impossible\n");
        return NULL;
    }
    snprintf(upper, sizeof upper, "%s/upper", stage);
    snprintf(work, sizeof work, "%s/work", stage);
    snprintf(merged, sizeof merged, "%s/merged", stage);
    mkdir(upper, 0755);
    mkdir(work, 0755);
    mkdir(merged, 0755);
    /* xino=on : numéros de fichiers uniques entre couches, stables, et
     * identiques d'un processus à l'autre (voir mac_ino) */
    snprintf(opts, sizeof opts, "lowerdir=%s:%s,upperdir=%s,workdir=%s,userxattr,xino=on", root, system, upper, work);
    if (mount("overlay", merged, "overlay", 0, opts)) {
        snprintf(opts, sizeof opts, "lowerdir=%s:%s,upperdir=%s,workdir=%s", root, system, upper, work);
        if (mount("overlay", merged, "overlay", 0, opts)) {
            LOG(0, "attention : superposition avec le volume Système impossible (%s)\n", strerror(errno));
            return NULL;
        }
    }
    LOG(1, "racine superposée au volume Système %s\n", system);
    return merged;
}

void sandbox_enter(const char *root, const char *cryptex_host, const char *dyld_cache_host, const char *system_host,
                   const char *data_host)
{
    uid_t uid = getuid();
    gid_t gid = getgid();
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS)) {
        refus_ubuntu();
        DIE("espaces de noms utilisateur indisponibles\n");
    }
    char map[64];
    int essai = open("/proc/self/setgroups", O_WRONLY | O_CLOEXEC);
    if (essai < 0 || write(essai, "deny", 4) != 4) refus_ubuntu();
    if (essai >= 0) close(essai);
    snprintf(map, sizeof map, "%u %u 1\n", uid, uid);
    write_file("/proc/self/uid_map", map);
    snprintf(map, sizeof map, "%u %u 1\n", gid, gid);
    write_file("/proc/self/gid_map", map);

    /* Nos montages ne doivent pas se propager vers l'hôte. */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
        DIE("impossible de rendre les montages privés\n");
    if (system_host) {
        const char *m = overlay_root(root, system_host);
        if (m) root = m;
    }
    char target[4096];
    {
        if (data_host) {
            /* /private/etc du volume Données (comptes : passwd, group...), en
             * lecture seule. */
            char src[4096];
            snprintf(src, sizeof src, "%s/private/etc", data_host);
            snprintf(target, sizeof target, "%s/private/etc", root);
            if (mount(src, target, NULL, MS_BIND | MS_REC, NULL) == 0) {
                mount(NULL, target, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
                LOG(1, "/private/etc du volume Données : %s\n", src);
            } else {
                LOG(0, "attention : montage de %s impossible\n", src);
            }
        }
    }
    bind("/dev", root, "/dev");
    bind("/proc", root, "/proc");
    bind("/tmp", root, "/private/tmp");
    if (cryptex_host) {
        bind(cryptex_host, root, "/System/Cryptexes/OS");
        snprintf(target, sizeof target, "%s/System/Cryptexes/OS", root);
        mount(NULL, target, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
    } else if (dyld_cache_host) {
        /* Sans image du cryptex : un tmpfs tient lieu de cryptex, il ne
         * contient que le dossier du cache. */
        snprintf(target, sizeof target, "%s/System/Cryptexes/OS", root);
        if (mount("tmpfs", target, "tmpfs", 0, "mode=755"))
            DIE("tmpfs sur %s impossible\n", target);
        snprintf(target, sizeof target, "%s/System/Cryptexes/OS/System/Library/dyld", root);
        mkdirs(target);
    }
    /* Copie locale du cache dyld : bien plus rapide à lire que l'image du
     * cryptex (apfs-fuse). Elle recouvre le dossier du cache du cryptex. */
    if (dyld_cache_host) {
        bind(dyld_cache_host, root, "/System/Cryptexes/OS/System/Library/dyld");
        LOG(1, "cache dyld local : %s\n", dyld_cache_host);
    }

    /* OPENMAC_LIER=dossier_hôte:chemin_macOS[,…] : dossiers persistants et
     * partagés entre processus (les écritures ailleurs vont dans le tmpfs
     * propre au processus). Ex. la base de tccd. */
    const char *lier = getenv("OPENMAC_LIER");
    for (const char *q = lier; q && *q;) {
        const char *c = strchr(q, ','), *e = c ? c : q + strlen(q), *sep = memchr(q, ':', (size_t)(e - q));
        if (sep) {
            char src[2048], dst[2048];
            snprintf(src, sizeof src, "%.*s", (int)(sep - q), q);
            snprintf(dst, sizeof dst, "%.*s", (int)(e - sep - 1), sep + 1);
            snprintf(target, sizeof target, "%s%s", root, dst);
            if (src[0] == '~') { /* « ~/dossier:chemin » : dossier personnel de Linux (tools/app.sh --fichiers) */
                char stage[256];
                snprintf(stage, sizeof stage, "/tmp/.openmac-%u", uid);
                lier_linux(src + 1, target, stage);
                q = c ? c + 1 : e;
                continue;
            }
            mkdirs(src);
            mkdirs(target);
            bind(src, root, dst);
            LOG(1, "dossier persistant %s -> %s\n", src, dst);
        }
        q = c ? c + 1 : e;
    }
    if (chroot(root) || chdir("/"))
        DIE("chroot dans %s impossible\n", root);
    LOG(1, "isolé dans %s\n", root);
}
