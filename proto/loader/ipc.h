#pragma once
#include "common.h"

/* Types d'objets noyau servis par mig.c */
enum { KOBJ_NONE = 0, KOBJ_TASK, KOBJ_HOST, KOBJ_THREAD, KOBJ_CLOCK, KOBJ_SEMA, KOBJ_CLOCK_CAL, KOBJ_VOUCHER, KOBJ_BOOTSTRAP, KOBJ_WINDOWSERVER, KOBJ_DIRHELPER, KOBJ_OPENDIR, KOBJ_IOKIT, KOBJ_MEMENTRY, KOBJ_DISKARB, KOBJ_EVENTLINK };

void ipc_init(void);
extern __thread bool t_distant; /* requête noyau venue d'un autre processus : ses adresses ne valent rien ici */
uint32_t ipc_kobject_new(int kobj);
int ipc_kobject_type(uint32_t name);
void ipc_kobject_adopt(uint32_t name, int kobj);
int ipc_port_eventfd(uint32_t name);
void ipc_post_kernel_msg(uint32_t port, const void *msg, uint32_t len);
int64_t mk_timer_trap(int num, struct sc *s);

/* Envoi de msg (si MACH_SEND_MSG) puis réception dans rcv_buf (si MACH_RCV_MSG). */
int64_t ipc_mach_msg(void *msg, void *rcv_buf, uint32_t option, uint32_t send_size, uint32_t rcv_size,
                     uint32_t rcv_name, int64_t timeout_ms);
int ipc_kevent_receive(uint32_t name, uint32_t option, uint8_t *buf, uint32_t cap, uint32_t *size,
                       uint32_t *ready_name);

int ipc_port_allocate(int right, uint32_t *name);
int ipc_port_construct(const uint32_t *opts, uint64_t context, uint32_t *name);
int ipc_port_destruct(uint32_t name, int32_t srdelta);
int ipc_port_get_refs(uint32_t name, int right, uint32_t *refs);
int ipc_port_mod_refs(uint32_t name, int right, int32_t delta);
int ipc_port_deallocate(uint32_t name);
int ipc_port_insert_right(uint32_t name, uint32_t poly, int disp);
int ipc_port_move_member(uint32_t member, uint32_t set);
int ipc_port_extract_member(uint32_t member, uint32_t set);
int ipc_port_insert_member(uint32_t member, uint32_t set);
uint32_t ipc_port_type(uint32_t name);
int ipc_port_context(uint32_t name, uint64_t *get, const uint64_t *set);
int ipc_port_status(uint32_t name, uint32_t out[10]);
int ipc_port_request_notification(uint32_t name, uint32_t msgid, uint32_t sync, uint32_t notify, uint32_t *previous);

/* mig.c : traite une requête adressée à un objet noyau ; renvoie la taille de
 * la réponse écrite dans `reply` (0 : aucune réponse). */
uint32_t mig_handle(const void *msg, uint32_t size, void *reply, uint32_t cap);
/* launchd.c : requêtes XPC adressées au port bootstrap */
uint32_t launchd_handle(const void *msg, uint32_t size, void *reply, uint32_t cap);
uint32_t opendirectory_handle(const void *msg, uint32_t size, void *reply, uint32_t cap);
void launchd_describe(const void *msg, uint32_t size, char *out, size_t cap);
extern uint32_t g_bootstrap_port;
/* windowserver.c : messages adressés au port de WindowServer */
uint32_t windowserver_handle(const void *msg, uint32_t size, void *reply, uint32_t cap);
/* services.c : petits démons émulés (dirhelper...) */
/* iokit.c */
uint32_t iokit_master_port(void);
int iokit_entry_node(uint32_t port);
uint32_t iokit_entry_port(int node);
void iokit_entry_set_port(int node, uint32_t port);
uint32_t iokit_handle(const void *msg, uint32_t size, void *reply, uint32_t cap);
/* iokit_user_client_trap (piège Mach 100) : index et 6 paramètres */
int64_t iokit_trap(uint32_t conn, uint32_t index, const uint64_t p[6]);
uint32_t dirhelper_handle(const void *msg, uint32_t size, void *reply, uint32_t cap);

/* pont entre processus openmac (pont.c, ipc.c) */
void pont_init(void);
int pont_send(uint32_t pid, const void *frame, uint32_t len);
void pont_publish(const char *service, uint32_t port);
int pont_lookup(const char *service, uint32_t *pid, uint32_t *name);
void ipc_pont_receive(const uint8_t *frame, uint32_t len);
uint32_t ipc_pont_proxy(uint32_t pid, uint32_t name);
uint32_t ipc_task_pid(uint32_t name); /* processus dont `name` est le port de tâche, 0 si ce n'en est pas un */
void launchd_declare_services(void);
bool mig_mem_entry_export(uint32_t port, char name[48], uint64_t *size, uint64_t *off);
void mig_mem_entry_import(uint32_t port, const char name[48], uint64_t size, uint64_t off);
bool pont_alive(uint32_t pid);
void ipc_pont_process_died(uint32_t pid);
void mig_mem_entry_free(uint32_t port);
void ipc_port_set_service(uint32_t name);
void ipc_kobject_free(uint32_t name);
bool pont_lancer(const char *service);
uint32_t pont_lancer_app(const char *prog, const char *label, const char *bundle);
