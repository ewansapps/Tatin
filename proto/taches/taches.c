/*
 * Service « com.apple.xpc.activity.unmanaged » d'openmac : le planificateur de
 * tâches de fond des applications (xpc_activity_register), tenu sur un Mac par
 * UserEventAgent et dasd. Programme macOS, API publiques seulement (xpc).
 * Protocole observé : une connexion par tâche. Le client envoie ses critères
 * {name, _SequenceNumber, Interval, Delay, Repeating…}, puis ses états
 * {state} ; chaque état attend un accusé de réception {state}. La tâche
 * démarre à la réception de {run: true, name, _SequenceNumber, XPCEventName,
 * XPCEventStreamName}.
 * Seules les tâches de la liste « permises » sont exécutées ; les autres
 * (statistiques, téléchargements…) restent en attente, comme sans ce service.
 */
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xpc/xpc.h>

enum { ATTENTE = 1, REPORTEE = 3, FINIE = 5 }; /* XPC_ACTIVITY_STATE_WAIT, DEFER, DONE */

static const char *const permises[] = {
    "com.apple.email.searchableIndex.scheduler.", /* Mail : messages à donner à Spotlight (recherche) */
};

struct tache {
    xpc_connection_t c; /* NULL : client parti */
    char *nom;
    uint64_t numero;
    int64_t delai, intervalle;
    bool repetee, prevue; /* prevue : un départ est programmé et garde la tâche en vie */
};

static bool permise(const char *nom)
{
    for (size_t i = 0; i < sizeof permises / sizeof *permises; i++)
        if (!strncmp(nom, permises[i], strlen(permises[i]))) return true;
    return false;
}

static void liberer(struct tache *t)
{
    if (t->c || t->prevue) return;
    free(t->nom);
    free(t);
}

static void demarrer(struct tache *t)
{
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_bool(m, "run", true);
    xpc_dictionary_set_string(m, "name", t->nom);
    xpc_dictionary_set_uint64(m, "_SequenceNumber", t->numero);
    xpc_dictionary_set_string(m, "XPCEventName", t->nom);
    xpc_dictionary_set_string(m, "XPCEventStreamName", "com.apple.xpc.activity");
    xpc_connection_send_message(t->c, m);
    xpc_release(m);
    printf("tâche démarrée : %s\n", t->nom);
    fflush(stdout);
}

static void prevoir(struct tache *t, int64_t secondes)
{
    if (t->prevue || !t->nom || !permise(t->nom)) return;
    t->prevue = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, secondes * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        t->prevue = false;
        if (t->c) demarrer(t);
        else liberer(t);
    });
}

static void message(struct tache *t, xpc_object_t m)
{
    const char *nom = xpc_dictionary_get_string(m, "name");
    if (nom) {
        free(t->nom);
        t->nom = strdup(nom);
        t->numero = xpc_dictionary_get_uint64(m, "_SequenceNumber");
        t->delai = xpc_dictionary_get_int64(m, "Delay");
        t->intervalle = xpc_dictionary_get_int64(m, "Interval");
        t->repetee = xpc_dictionary_get_bool(m, "Repeating");
    }
    if (!xpc_dictionary_get_value(m, "state")) return;
    int64_t etat = xpc_dictionary_get_int64(m, "state");
    xpc_object_t r = xpc_dictionary_create_reply(m);
    if (r) {
        xpc_dictionary_set_int64(r, "state", etat);
        xpc_connection_send_message(t->c, r);
        xpc_release(r);
    }
    /* un peu de marge : l'application finit de s'ouvrir */
    if (etat == ATTENTE) prevoir(t, t->delai > 5 ? t->delai : 5);
    else if (etat == REPORTEE) prevoir(t, 300);
    else if (etat == FINIE && t->repetee) prevoir(t, t->intervalle > 60 ? t->intervalle : 60);
}

int main(void)
{
    xpc_connection_t l = xpc_connection_create_mach_service("com.apple.xpc.activity.unmanaged", dispatch_get_main_queue(),
                                                            XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(l, ^(xpc_object_t c) {
        if (xpc_get_type(c) != XPC_TYPE_CONNECTION) return;
        struct tache *t = calloc(1, sizeof *t);
        if (!t) return;
        t->c = xpc_retain(c);
        xpc_connection_set_event_handler(c, ^(xpc_object_t m) {
            if (xpc_get_type(m) == XPC_TYPE_DICTIONARY) message(t, m);
            else if (t->c) { /* connexion fermée : dernier événement */
                xpc_release(t->c);
                t->c = NULL;
                liberer(t);
            }
        });
        xpc_connection_resume(c);
    });
    xpc_connection_resume(l);
    dispatch_main();
}
