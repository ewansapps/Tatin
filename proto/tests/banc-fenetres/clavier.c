/* clavier [+mod]mots : chaque argument = suite de touches evdev « 30 48 » ; « c:46 » = Ctrl+touche ; t:texte en AZERTY minuscule */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "vk.h"
static struct zwp_virtual_keyboard_manager_v1 *m; static struct wl_seat *s;
static void g(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) { if (!strcmp(i, "zwp_virtual_keyboard_manager_v1")) m = wl_registry_bind(r, n, &zwp_virtual_keyboard_manager_v1_interface, 1); if (!strcmp(i, "wl_seat")) s = wl_registry_bind(r, n, &wl_seat_interface, 1); }
static void rm(void *d, struct wl_registry *r, uint32_t n) {}
static const struct wl_registry_listener L = {g, rm};
static uint32_t t(void) { struct timespec x; clock_gettime(CLOCK_MONOTONIC, &x); return x.tv_sec * 1000 + x.tv_nsec / 1000000; }
static struct wl_display *d; static struct zwp_virtual_keyboard_v1 *k;
static void e(uint32_t c, int a) { zwp_virtual_keyboard_v1_key(k, t(), c, a); wl_display_roundtrip(d); usleep(25000); }
int main(int c, char **v) {
  d = wl_display_connect(0); struct wl_registry *r = wl_display_get_registry(d); wl_registry_add_listener(r, &L, 0); wl_display_roundtrip(d);
  k = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m, s);
  struct xkb_context *x = xkb_context_new(0); struct xkb_rule_names n = {.layout = "fr"}; struct xkb_keymap *km = xkb_keymap_new_from_names(x, &n, 0); char *str = xkb_keymap_get_as_string(km, 1);
  int fd = memfd_create("k", 0); write(fd, str, strlen(str) + 1); zwp_virtual_keyboard_v1_keymap(k, 1, fd, strlen(str) + 1); wl_display_roundtrip(d); usleep(100000);
  static const char *az = "azertyuiop"; static const char *qs = "qsdfghjklm"; static const char *wx = "wxcvbn";
  for (int i = 1; i < c; i++) {
    if (!strncmp(v[i], "c:", 2)) { e(29, 1); e(atoi(v[i] + 2), 1); e(atoi(v[i] + 2), 0); e(29, 0); }
    else if (!strncmp(v[i], "t:", 2)) for (char *q = v[i] + 2; *q; q++) { char *p; int code = *q == ' ' ? 57 : 0; if ((p = strchr(az, *q))) code = 16 + (p - az); if ((p = strchr(qs, *q))) code = 30 + (p - qs); if ((p = strchr(wx, *q))) code = 44 + (p - wx); int mod = 0; if (*q == '@') { code = 11; mod = 100; } if (*q == '.') { code = 51; mod = 42; } if (*q == ':') code = 52; if (*q == '-') code = 7; if (*q >= '0' && *q <= '9') { code = *q == '0' ? 11 : *q - '1' + 2; mod = 42; }
      if (mod) e(mod, 1); if (code) { e(code, 1); e(code, 0); } if (mod) e(mod, 0); }
    else { int q = atoi(v[i]); e(q, 1); e(q, 0); } }
  usleep(100000); return 0; }
