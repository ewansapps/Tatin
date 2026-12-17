/*
 * Service « com.apple.dnssd.service » d'openmac : la résolution de noms telle
 * que Network.framework et NSURLSession la demandent (dnssd_getaddrinfo, par
 * XPC). Programme macOS, API publiques seulement (xpc, dns_sd). Protocole :
 * dnssd_xpc.c / dnssd_server.c de mDNSResponder (sources ouvertes d'Apple).
 * Les questions partent vers tools/resolveur.py par DNSServiceQueryRecord.
 */
#include <dispatch/dispatch.h>
#include <dns_sd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xpc/xpc.h>

enum { AUCUNE = 0, SANS_DONNEE = 1, NOM_ABSENT = 2, SUPPRIMEE = 3, SANS_SERVICE = 4, ERREUR_SERVEUR = 5 };
struct demande { xpc_object_t resultats; uint16_t type; int positifs, fini; };

static xpc_object_t resultat(const char *nom, uint16_t type, const void *d, size_t n, int raison)
{
    static const uint8_t vide;
    xpc_object_t r = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(r, "error", raison ? kDNSServiceErr_NoSuchRecord : 0);
    xpc_dictionary_set_uint64(r, "flags", kDNSServiceFlagsAdd);
    xpc_dictionary_set_uint64(r, "interface_index", 0);
    xpc_dictionary_set_string(r, "rname", nom);
    xpc_dictionary_set_uint64(r, "rtype", type);
    xpc_dictionary_set_uint64(r, "rclass", 1);
    xpc_dictionary_set_uint64(r, "rprotocol", 1); /* UDP */
    xpc_dictionary_set_data(r, "rdata", n ? d : &vide, n);
    if (raison) xpc_dictionary_set_int64(r, "negative_reason", raison);
    return r;
}

static void recu(DNSServiceRef s, DNSServiceFlags f, uint32_t i, DNSServiceErrorType e, const char *nom,
                 uint16_t type, uint16_t cls, uint16_t n, const void *d, uint32_t ttl, void *ctx)
{
    struct demande *q = ctx;
    if (!e && type == q->type) {
        xpc_object_t r = resultat(nom, type, d, n, 0);
        xpc_array_append_value(q->resultats, r);
        xpc_release(r);
        q->positifs++;
    }
    /* un alias (CNAME) seul est toujours suivi de la réponse demandée ou d'un refus */
    if ((e || type == q->type) && !(f & kDNSServiceFlagsMoreComing)) q->fini = 1;
}

static void chercher(xpc_connection_t c, uint64_t id, const char *question, const char *nom, uint16_t type, DNSServiceFlags fl)
{
    char *question2 = strdup(question), *nom2 = strdup(nom);
    xpc_retain(c);
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
        struct demande q = {xpc_array_create(NULL, 0), type, 0, 0};
        DNSServiceRef s = NULL;
        DNSServiceErrorType e = DNSServiceQueryRecord(&s, (fl & kDNSServiceFlagsSuppressUnusable) | kDNSServiceFlagsReturnIntermediates,
                                                      0, question2, type, 1, recu, &q);
        while (!e && !q.fini) e = DNSServiceProcessResult(s);
        if (s) DNSServiceRefDeallocate(s);
        if (!q.positifs) {
            char absolu[1100];
            size_t l = strlen(nom2);
            snprintf(absolu, sizeof absolu, "%s%s", nom2, l && nom2[l - 1] == '.' ? "" : ".");
            xpc_object_t r = resultat(absolu, type, NULL, 0, e ? SANS_SERVICE : SANS_DONNEE);
            xpc_array_append_value(q.resultats, r);
            xpc_release(r);
        }
        xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(m, "id", id);
        xpc_dictionary_set_int64(m, "error", 0);
        xpc_dictionary_set_value(m, "results", q.resultats);
        xpc_connection_send_message(c, m);
        xpc_release(m);
        xpc_release(q.resultats);
        xpc_release(c);
        free(question2);
        free(nom2);
    });
}

static void message(xpc_connection_t c, xpc_object_t m)
{
    const char *cmd = xpc_dictionary_get_string(m, "command");
    xpc_object_t p = xpc_dictionary_get_value(m, "params");
    const char *nom = p && xpc_get_type(p) == XPC_TYPE_DICTIONARY ? xpc_dictionary_get_string(p, "hostname") : NULL;
    int gai = cmd && !strcmp(cmd, "getaddrinfo");
    xpc_object_t r = xpc_dictionary_create_reply(m);
    if (r) { /* la réponse d'abord : le client ignore les résultats avant */
        xpc_dictionary_set_int64(r, "error", (gai && nom) || (cmd && !strcmp(cmd, "stop")) ? 0 : kDNSServiceErr_BadParam);
        xpc_connection_send_message(c, r);
        xpc_release(r);
    }
    if (!gai || !nom) return; /* « stop » : des résultats tardifs sont ignorés par le client */
    uint64_t id = xpc_dictionary_get_uint64(m, "id"), proto = xpc_dictionary_get_uint64(p, "protocols");
    DNSServiceFlags fl = (DNSServiceFlags)xpc_dictionary_get_uint64(p, "flags");
    const char *sv = xpc_dictionary_get_string(p, "service_scheme");
    if (sv) {
        char n[1200];
        int https = !strcasecmp(sv, "_443._https");
        snprintf(n, sizeof n, "%s%s%s", https ? "" : sv, https ? "" : ".", nom);
        chercher(c, id, n, n, https ? 65 : 64, 0);
    }
    if (!(proto & 3) || (proto & kDNSServiceProtocol_IPv4)) chercher(c, id, nom, nom, kDNSServiceType_A, fl);
    if (!(proto & 3) || (proto & kDNSServiceProtocol_IPv6)) chercher(c, id, nom, nom, kDNSServiceType_AAAA, fl);
}

int main(void)
{
    xpc_connection_t l = xpc_connection_create_mach_service("com.apple.dnssd.service", dispatch_get_main_queue(),
                                                            XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(l, ^(xpc_object_t c) {
        if (xpc_get_type(c) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_event_handler(c, ^(xpc_object_t m) {
            if (xpc_get_type(m) == XPC_TYPE_DICTIONARY) message(c, m);
        });
        xpc_connection_resume(c);
    });
    xpc_connection_resume(l);
    dispatch_main();
}
