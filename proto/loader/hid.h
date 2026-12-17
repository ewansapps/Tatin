#pragma once
#include <stdint.h>
/* hid.c : file d'événements d'IOHIDSystem (IOServiceOpen type 3) */
int32_t hid_method(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout);
int hid_map(uint32_t type, uint64_t *addr, uint64_t *len);
void hid_notify_port(uint32_t port);
