/* souris L H cmd... : m x y | d (appui) | u | D/U (droit) | w n (molette) | s ms */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <wayland-client.h>
#include "vp.h"
static struct zwlr_virtual_pointer_manager_v1 *m; static struct wl_seat *s;
static void g(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) { if (!strcmp(i, "zwlr_virtual_pointer_manager_v1")) m = wl_registry_bind(r, n, &zwlr_virtual_pointer_manager_v1_interface, 1); if (!strcmp(i, "wl_seat")) s = wl_registry_bind(r, n, &wl_seat_interface, 1); }
static void rm(void *d, struct wl_registry *r, uint32_t n) {}
static const struct wl_registry_listener L = {g, rm};
static uint32_t t(void) { struct timespec x; clock_gettime(CLOCK_MONOTONIC, &x); return x.tv_sec * 1000 + x.tv_nsec / 1000000; }
int main(int c, char **v) {
  struct wl_display *d = wl_display_connect(0); if (!d) return 1; struct wl_registry *r = wl_display_get_registry(d); wl_registry_add_listener(r, &L, 0); wl_display_roundtrip(d);
  struct zwlr_virtual_pointer_v1 *p = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(m, s); int W = atoi(v[1]), H = atoi(v[2]); wl_display_roundtrip(d); usleep(100000);
  for (int i = 3; i < c; i++) { char k = v[i][0];
    if (k == 'm') { int x = atoi(v[i + 1]), y = atoi(v[i + 2]); i += 2; zwlr_virtual_pointer_v1_motion_absolute(p, t(), x, y, W, H); }
    else if (k == 'd' || k == 'u') zwlr_virtual_pointer_v1_button(p, t(), 272, k == 'd');
    else if (k == 'D' || k == 'U') zwlr_virtual_pointer_v1_button(p, t(), 273, k == 'D');
    else if (k == 'w') { int n = atoi(v[++i]); zwlr_virtual_pointer_v1_axis_source(p, 0); zwlr_virtual_pointer_v1_axis_discrete(p, t(), 0, wl_fixed_from_int(15 * n), n); }
    else if (k == 's') { wl_display_flush(d); usleep(atoi(v[++i]) * 1000); continue; }
    zwlr_virtual_pointer_v1_frame(p); wl_display_roundtrip(d); usleep(30000); }
  wl_display_roundtrip(d); usleep(50000); return 0; }
