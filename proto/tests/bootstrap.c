/* Recherche de services auprès de launchd (bootstrap_look_up). */
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>

int main(void)
{
    mach_port_t bp = MACH_PORT_NULL, ws = MACH_PORT_NULL, none = MACH_PORT_NULL;
    task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &bp);
    printf("port bootstrap : %#x (global %#x)\n", bp, bootstrap_port);
    kern_return_t kr = bootstrap_look_up(bootstrap_port, "org.openmac.test", &ws);
    printf("org.openmac.test : kr=%d (%s) port=%#x\n", kr, bootstrap_strerror(kr), ws);
    kern_return_t kr2 = bootstrap_look_up(bootstrap_port, "org.exemple.inexistant", &none);
    printf("inexistant : kr=%d (%s)\n", kr2, bootstrap_strerror(kr2));
    int ok = kr == 0 && ws != MACH_PORT_NULL && kr2 != 0;
    printf("bootstrap : %s\n", ok ? "ok" : "ÉCHEC");
    return !ok;
}
