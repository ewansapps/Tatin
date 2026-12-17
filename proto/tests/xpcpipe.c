/* Aller-retour sur un « tuyau » XPC dans le processus (protocole de launchd) :
 * la réponse fabriquée par libxpc sert de référence pour notre launchd. */
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <xpc/xpc.h>

typedef void *xpc_pipe_t;
extern xpc_pipe_t xpc_pipe_create_from_port(mach_port_t port, uint64_t flags);
extern int xpc_pipe_routine(xpc_pipe_t pipe, xpc_object_t msg, xpc_object_t *reply);
extern int xpc_pipe_receive(mach_port_t port, xpc_object_t *msg);
extern int xpc_pipe_routine_reply(xpc_object_t reply);
extern void xpc_dictionary_set_mach_send(xpc_object_t d, const char *key, mach_port_t port);
extern mach_port_t xpc_dictionary_copy_mach_send(xpc_object_t d, const char *key);

static mach_port_t server, given;

static void *serve(void *arg)
{
    (void)arg;
    xpc_object_t req = NULL;
    int r = xpc_pipe_receive(server, &req);
    printf("  serveur : réception %d, routine %lld\n", r, req ? xpc_dictionary_get_int64(req, "routine") : -1);
    xpc_object_t rep = xpc_dictionary_create_reply(req);
    xpc_dictionary_set_mach_send(rep, "port", given);
    r = xpc_pipe_routine_reply(rep);
    printf("  serveur : réponse envoyée %d\n", r);
    return NULL;
}

int main(void)
{
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &server);
    mach_port_insert_right(mach_task_self(), server, server, MACH_MSG_TYPE_MAKE_SEND);
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &given);
    mach_port_insert_right(mach_task_self(), given, given, MACH_MSG_TYPE_MAKE_SEND);
    pthread_t t;
    pthread_create(&t, NULL, serve, NULL);
    xpc_pipe_t pipe = xpc_pipe_create_from_port(server, 0);
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(msg, "routine", 207);
    xpc_object_t rep = NULL;
    int r = xpc_pipe_routine(pipe, msg, &rep);
    mach_port_t got = rep ? xpc_dictionary_copy_mach_send(rep, "port") : 0;
    printf("client : routine %d, port reçu %#x (donné %#x)\n", r, got, given);
    pthread_join(t, NULL);
    printf("tuyau XPC : %s\n", r == 0 && got == given ? "ok" : "ÉCHEC");
    return 0;
}
