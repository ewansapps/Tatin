/*
 * Identifiants émulés (uid/gid réels, effectifs, sauvegardés ; groupes).
 *
 * Le processus Linux garde l'identité de l'utilisateur ; le programme macOS
 * voit une identité fictive, éventuellement root (option -U), qu'il peut
 * changer librement (setuid, setegid...) : c'est ainsi que les démons
 * lancés en root par launchd abandonnent leurs privilèges (WindowServer
 * passe par exemple au groupe _windowserver, 88). Contrat : setuid(2),
 * setgroups(2) de Darwin.
 */
#include "common.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct {
    uint32_t ruid, euid, suid, rgid, egid, sgid;
    uint32_t groups[16];
    int ngroups;
    bool init;
} c;

void creds_init(bool as_root)
{
    if (as_root) {
        c.ruid = c.euid = c.suid = 0;
        c.rgid = c.egid = c.sgid = 0;
    } else {
        c.ruid = getuid(); c.euid = geteuid(); c.suid = c.euid;
        c.rgid = getgid(); c.egid = getegid(); c.sgid = c.egid;
    }
    const char *h = getenv("OPENMAC_CREDS"); /* identité héritée à travers execve */
    if (h) sscanf(h, "%u,%u,%u,%u,%u,%u", &c.ruid, &c.euid, &c.suid, &c.rgid, &c.egid, &c.sgid);
    c.groups[0] = c.egid;
    c.ngroups = 1;
    c.init = true;
}

void creds_export(char *out, size_t len)
{
    snprintf(out, len, "OPENMAC_CREDS=%u,%u,%u,%u,%u,%u", c.ruid, c.euid, c.suid, c.rgid, c.egid, c.sgid);
}

uint32_t cred_uid(void) { return c.ruid; }
uint32_t cred_euid(void) { return c.euid; }
uint32_t cred_gid(void) { return c.rgid; }
uint32_t cred_egid(void) { return c.egid; }

/* Renvoie true si l'appel est un appel d'identité (traité). */
bool creds_syscall(int num, struct sc *s)
{
    uint32_t a = (uint32_t)s->a[0], b = (uint32_t)s->a[1];
    bool root = c.euid == 0;
    switch (num) {
    case 24: s->rv = c.ruid; return true;   /* getuid */
    case 25: s->rv = c.euid; return true;   /* geteuid */
    case 47: s->rv = c.rgid; return true;   /* getgid */
    case 43: s->rv = c.egid; return true;   /* getegid */
    case 23:                                /* setuid */
        if (root) c.ruid = c.euid = c.suid = a;
        else if (a == c.ruid || a == c.suid) c.euid = a;
        else { s->err = 1; return true; }
        return true;
    case 183:                               /* seteuid */
        if (!root && a != c.ruid && a != c.suid) { s->err = 1; return true; }
        c.euid = a;
        return true;
    case 181:                               /* setgid */
        if (root) c.rgid = c.egid = c.sgid = a;
        else if (a == c.rgid || a == c.sgid) c.egid = a;
        else { s->err = 1; return true; }
        return true;
    case 182:                               /* setegid */
        if (!root && a != c.rgid && a != c.sgid) { s->err = 1; return true; }
        c.egid = a;
        return true;
    case 126:                               /* setreuid */
        if (!root) { s->err = 1; return true; }
        if (a != 0xffffffffu) c.ruid = a;
        if (b != 0xffffffffu) c.euid = c.suid = b;
        return true;
    case 127:                               /* setregid */
        if (!root) { s->err = 1; return true; }
        if (a != 0xffffffffu) c.rgid = a;
        if (b != 0xffffffffu) c.egid = c.sgid = b;
        return true;
    case 79: {                              /* getgroups(n, list) */
        int n = (int)s->a[0];
        if (n == 0) { s->rv = c.ngroups; return true; }
        if (n < c.ngroups) { s->err = 22; return true; }
        memcpy((void *)s->a[1], c.groups, (size_t)c.ngroups * 4);
        s->rv = c.ngroups;
        return true;
    }
    case 80: {                              /* setgroups(n, list) */
        int n = (int)s->a[0];
        if (!root) { s->err = 1; return true; }
        if (n < 0 || n > 16) { s->err = 22; return true; }
        memcpy(c.groups, (const void *)s->a[1], (size_t)n * 4);
        c.ngroups = n;
        return true;
    }
    default:
        return false;
    }
}
