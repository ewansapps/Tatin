#pragma once
#include <mach/mach.h>
kern_return_t bootstrap_check_in(mach_port_t, const char *, mach_port_t *), bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
const char *bootstrap_strerror(kern_return_t);
