/* Pont Mach entre deux processus openmac.
 * « pont serveur » : enregistre org.openmac.pont, reçoit une requête
 * (valeur, mémoire hors ligne, port de réponse), répond valeur + 1 en
 * joignant un droit d'envoi vers un second port, puis reçoit un message sur
 * ce second port.
 * « pont client » : cherche le service, envoie la requête, vérifie la
 * réponse et écrit sur le second port. */
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct req {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_ool_descriptor_t ool;
    int value;
};
struct rep {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    int value;
};
struct simple { mach_msg_header_t h; int value; };

static int serveur(void)
{
    mach_port_t svc, second;
    kern_return_t kr = bootstrap_check_in(bootstrap_port, "org.openmac.pont", &svc);
    if (kr) { printf("check_in : %d\n", kr); return 1; }
    printf("serveur : prêt\n");
    struct { struct req r; mach_msg_audit_trailer_t t; } in;
    memset(&in, 0, sizeof in);
    kr = mach_msg(&in.r.h, MACH_RCV_MSG | MACH_RCV_TRAILER_TYPE(0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
                  0, sizeof in, svc, 0, 0);
    if (kr) { printf("réception : %#x\n", kr); return 1; }
    const char *txt = (const char *)in.r.ool.address;
    printf("serveur : valeur %d, texte « %s », pid de l'émetteur %u\n", in.r.value, txt ? txt : "(rien)",
           in.t.msgh_audit.val[5]);
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &second);
    struct rep out;
    memset(&out, 0, sizeof out);
    out.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX;
    out.h.msgh_size = sizeof out;
    out.h.msgh_remote_port = in.r.h.msgh_remote_port;
    out.h.msgh_id = 2;
    out.body.msgh_descriptor_count = 1;
    out.port.name = second;
    out.port.disposition = MACH_MSG_TYPE_MAKE_SEND;
    out.port.type = MACH_MSG_PORT_DESCRIPTOR;
    out.value = in.r.value + 1;
    kr = mach_msg(&out.h, MACH_SEND_MSG, sizeof out, 0, 0, 0, 0);
    if (kr) { printf("réponse : %#x\n", kr); return 1; }
    struct { struct simple s; mach_msg_trailer_t t; } in2;
    kr = mach_msg(&in2.s.h, MACH_RCV_MSG, 0, sizeof in2, second, 0, 0);
    if (kr) { printf("réception 2 : %#x\n", kr); return 1; }
    printf("serveur : second message %d\n", in2.s.value);
    if (in.r.value == 41 && txt && !strcmp(txt, "bonjour") && in2.s.value == 7) printf("pont serveur : ok\n");
    return 0;
}

static int client(void)
{
    mach_port_t svc = MACH_PORT_NULL, reply;
    kern_return_t kr = 1;
    for (int i = 0; i < 50 && kr; i++) {
        kr = bootstrap_look_up(bootstrap_port, "org.openmac.pont", &svc);
        if (kr) usleep(100000);
    }
    if (kr) { printf("look_up : %d\n", kr); return 1; }
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply);
    static char texte[] = "bonjour";
    struct req r;
    memset(&r, 0, sizeof r);
    r.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) | MACH_MSGH_BITS_COMPLEX;
    r.h.msgh_size = sizeof r;
    r.h.msgh_remote_port = svc;
    r.h.msgh_local_port = reply;
    r.h.msgh_id = 1;
    r.body.msgh_descriptor_count = 1;
    r.ool.address = texte;
    r.ool.size = sizeof texte;
    r.ool.copy = MACH_MSG_VIRTUAL_COPY;
    r.ool.type = MACH_MSG_OOL_DESCRIPTOR;
    r.value = 41;
    struct { struct rep p; mach_msg_trailer_t t; } in;
    memset(&in, 0, sizeof in);
    kr = mach_msg(&r.h, MACH_SEND_MSG, sizeof r, 0, 0, 0, 0);
    if (kr) { printf("requête : %#x\n", kr); return 1; }
    kr = mach_msg(&in.p.h, MACH_RCV_MSG, 0, sizeof in, reply, 0, 0);
    if (kr) { printf("réponse : %#x\n", kr); return 1; }
    printf("client : réponse %d, port %#x\n", in.p.value, in.p.port.name);
    struct simple s;
    memset(&s, 0, sizeof s);
    s.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    s.h.msgh_size = sizeof s;
    s.h.msgh_remote_port = in.p.port.name;
    s.h.msgh_id = 3;
    s.value = 7;
    kr = mach_msg(&s.h, MACH_SEND_MSG, sizeof s, 0, 0, 0, 0);
    if (kr) { printf("second envoi : %#x\n", kr); return 1; }
    if (in.p.value == 42 && in.p.port.name) printf("pont client : ok\n");
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "serveur")) return serveur();
    return client();
}
