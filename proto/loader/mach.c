/*
 * Émulation minimale des traps Mach (numéros : osfmk/kern/syscall_sw.c) et
 * des appels dépendants de la machine. Les ports Mach ne sont pour l'instant
 * que des noms ; mach_msg est journalisé et refusé.
 */
#include "common.h"
#include "ipc.h"
#include <time.h>
#include <sched.h>
#include <asm/prctl.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define KERN_SUCCESS 0
#define KERN_INVALID_ADDRESS 1
#define KERN_NO_SPACE 3
#define KERN_INVALID_ARGUMENT 4
#define KERN_RESOURCE_SHORTAGE 6
#define MACH_SEND_INVALID_DEST 0x10000003

static int vm_prot_to_linux(uint64_t p) { return (int)(p & 7); }

/* Allocation anonyme, à une adresse fixe ou n'importe où, alignée sur mask+1. */
int64_t vm_alloc(uint64_t *addrp, uint64_t size, uint64_t mask, uint64_t flags, int prot)
{
    size = (size + 4095) & ~4095ull;
    if (!(flags & 1)) { /* VM_FLAGS_FIXED */
        void *r = mmap((void *)*addrp, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE |
                       ((flags & 0x4000) /* VM_FLAGS_OVERWRITE */ ? MAP_FIXED : MAP_FIXED_NOREPLACE), -1, 0);
        return r == (void *)*addrp ? KERN_SUCCESS : KERN_NO_SPACE;
    }
    uint64_t align = mask + 1 > 4096 ? mask + 1 : 4096;
    uint64_t total = size + (align > 4096 ? align : 0);
    uint8_t *r = mmap(NULL, total, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) return KERN_RESOURCE_SHORTAGE;
    uint64_t a = ((uint64_t)r + align - 1) & ~(align - 1);
    if (a > (uint64_t)r) munmap(r, a - (uint64_t)r);
    uint64_t end = (uint64_t)r + total;
    if (end > a + size) munmap((void *)(a + size), end - (a + size));
    *addrp = a;
    return KERN_SUCCESS;
}

/* mach_msg_trap(msg, option, send_size, rcv_size, rcv_name, timeout, notify) */
static int64_t do_mach_msg(struct sc *s)
{
    return ipc_mach_msg((void *)s->a[0], (void *)s->a[0], (uint32_t)s->a[1], (uint32_t)s->a[2], (uint32_t)s->a[3],
                        (uint32_t)s->a[4], (int64_t)(uint32_t)s->a[5]);
}

/* mach_msg2_trap(data, option64, bits|send_size, remote|local, voucher|id,
 *                desc_count|rcv_name, rcv_size|priority, timeout)
 * (moitié basse = première valeur). Les champs d'en-tête du message envoyé
 * arrivent dans les registres ; on les réécrit dans le message. En mode
 * vecteur, data pointe sur des mach_msg_vector_t {data, rcv_addr,
 * send_size, rcv_size} et les moitiés « taille » portent les nombres de
 * vecteurs. Contrat : <mach/message.h> (SDK), mach_msg2_internal. */
#define MACH64_MSG_VECTOR (1ull << 32)
#define MACH_SEND_MSG_OPT 0x1u
#define MACH_RCV_MSG_OPT 0x2u
static int64_t do_mach_msg2(struct sc *s)
{
    uint64_t opt = s->a[1];
    uint32_t option = (uint32_t)opt;
    uint32_t bits = (uint32_t)s->a[2], send_size = (uint32_t)(s->a[2] >> 32);
    uint32_t remote = (uint32_t)s->a[3], local = (uint32_t)(s->a[3] >> 32);
    uint32_t voucher = (uint32_t)s->a[4], id = (uint32_t)(s->a[4] >> 32);
    uint32_t rcv_name = (uint32_t)(s->a[5] >> 32), rcv_size = (uint32_t)s->a[6];
    uint8_t *msg = (uint8_t *)s->a[0], *rcv = msg;
    if (opt & MACH64_MSG_VECTOR) {
        const uint64_t *v = (const uint64_t *)s->a[0]; /* vecteur 0 : le message */
        uint32_t nsend = send_size, nrcv = rcv_size;
        if (((option & MACH_SEND_MSG_OPT) && (nsend == 0 || nsend > 2)) ||
            ((option & MACH_RCV_MSG_OPT) && (nrcv == 0 || nrcv > 2)))
            return 0x10000002; /* MACH_SEND_INVALID_DATA */
        if (nsend == 2 && ((const uint32_t *)(v + 6))[0]) /* vecteur 1 : données auxiliaires */
            LOG(1, "mach_msg2 : données auxiliaires ignorées\n");
        msg = (uint8_t *)v[0];
        rcv = v[1] ? (uint8_t *)v[1] : msg;
        send_size = ((const uint32_t *)(v + 2))[0];
        rcv_size = ((const uint32_t *)(v + 2))[1];
    }
    if (option & MACH_SEND_MSG_OPT) {
        if (send_size < 24) return 0x10000010; /* MACH_SEND_INVALID_HEADER */
        uint32_t h[6] = {bits, send_size, remote, local, voucher, id};
        memcpy(msg, h, sizeof h);
        LOG(2, "mach_msg2 : envoi id %#x (%u octets) vers %#x, réponse %#x, bits %#x, options %#lx, réception max %u\n", id, send_size,
            remote, local, bits, opt, rcv_size);
        if (id >= 0x10000000 || getenv("OPENMAC_PILE_ENVOI")) log_apple_backtrace("envoi");
    }
    return ipc_mach_msg(msg, rcv, option, send_size, rcv_size, rcv_name, (int64_t)(uint32_t)s->a[7]);
}

static __thread uint32_t t_special_reply;

int64_t mach_trap(int num, struct sc *s)
{
    switch (num) {
    case 10: /* mach_vm_allocate */
        return vm_alloc((uint64_t *)s->a[1], s->a[2], 0, s->a[3], PROT_READ | PROT_WRITE);
    case 12: /* mach_vm_deallocate */
        if (s->a[2]) munmap((void *)s->a[1], s->a[2]);
        return KERN_SUCCESS;
    case 14: /* mach_vm_protect */
        if (s->a[3]) return KERN_SUCCESS; /* protection maximale : ignorée */
        return mprotect((void *)s->a[1], s->a[2], vm_prot_to_linux(s->a[4])) ? KERN_INVALID_ADDRESS
                                                                              : KERN_SUCCESS;
    case 15: /* mach_vm_map (mémoire anonyme) */
        return vm_alloc((uint64_t *)s->a[1], s->a[2], s->a[3], s->a[4], vm_prot_to_linux(s->a[5]));
    case 13: /* task_dyld_process_info_notify_get */
        *(uint32_t *)s->a[1] = 0;
        return KERN_SUCCESS;
    case 16: /* mach_port_allocate(task, right, *name) */
        return ipc_port_allocate((int)s->a[1], (uint32_t *)s->a[2]);
    case 24: /* mach_port_construct(task, options, context, *name) */
        return ipc_port_construct((const uint32_t *)s->a[1], s->a[2], (uint32_t *)s->a[3]);
    case 25: /* mach_port_destruct(task, name, srdelta, guard) */
        if (getenv("OPENMAC_PILE_DESTRUCT")) {
            LOG(0, "mach_port_destruct(%#lx, %ld, %#lx)\n", s->a[1], (long)(int32_t)s->a[2], s->a[3]);
            log_apple_backtrace("destruct");
        }
        return ipc_port_destruct((uint32_t)s->a[1], (int32_t)s->a[2]);
    case 18: /* mach_port_deallocate(task, name) */
        return ipc_port_deallocate((uint32_t)s->a[1]);
    case 19: /* mach_port_mod_refs(task, name, right, delta) */
        return ipc_port_mod_refs((uint32_t)s->a[1], (int)s->a[2], (int32_t)s->a[3]);
    case 20: /* mach_port_move_member(task, member, after) */
        return ipc_port_move_member((uint32_t)s->a[1], (uint32_t)s->a[2]);
    case 21: /* mach_port_insert_right(task, name, poly, polyPoly) */
        return ipc_port_insert_right((uint32_t)s->a[1], (uint32_t)s->a[2], (int)s->a[3]);
    case 22: /* mach_port_insert_member(task, name, pset) */
        return ipc_port_insert_member((uint32_t)s->a[1], (uint32_t)s->a[2]);
    case 23: /* mach_port_extract_member(task, name, pset) */
        return ipc_port_extract_member((uint32_t)s->a[1], (uint32_t)s->a[2]);
    case 41: case 42: { /* mach_port_guard / unguard(task, name, guard[, strict]) :
                         * la garde d'un port est sa valeur de contexte */
        uint64_t g = num == 41 ? s->a[2] : 0;
        return ipc_port_context((uint32_t)s->a[1], NULL, &g) ? 15 /* KERN_INVALID_NAME */ : KERN_SUCCESS;
    }
    case 40: { /* mach_port_get_attributes(task, name, flavor, info, *count) */
        uint32_t *info = (uint32_t *)s->a[3], *cnt = (uint32_t *)s->a[4];
        uint32_t data[10] = {0}, n;
        if (s->a[2] == 1) { data[0] = 5; n = 1; }          /* LIMITS_INFO : qlimit */
        else if (s->a[2] == 2) { if (ipc_port_status((uint32_t)s->a[1], data)) return 15; n = 10; }
        else if (s->a[2] == 3) n = 2;                       /* DNREQUESTS_SIZE */
        else return 4; /* KERN_INVALID_ARGUMENT */
        if (cnt && *cnt < n) n = *cnt;
        if (info) memcpy(info, data, n * 4);
        if (cnt) *cnt = n;
        return KERN_SUCCESS;
    }
    case 44: case 45: { /* task_name_for_pid / task_for_pid(task, pid, *port) :
                         * seul le processus lui-même existe ici */
        if ((int)s->a[1] == getpid() || (int)s->a[1] == 0) {
            *(uint32_t *)s->a[2] = PORT_TASK;
            return KERN_SUCCESS;
        }
        /* autre processus openmac : mandataire vers son port de tâche (pont) */
        if (pont_alive((uint32_t)s->a[1])) {
            uint32_t t = ipc_pont_proxy((uint32_t)s->a[1], PORT_TASK);
            if (t) { *(uint32_t *)s->a[2] = t; return KERN_SUCCESS; }
        }
        return 5; /* KERN_FAILURE */
    }
    case 46: { /* pid_for_task(tâche, *pid) */
        uint32_t p = ipc_task_pid((uint32_t)s->a[0]);
        if (s->a[1]) *(int32_t *)s->a[1] = p ? (int32_t)p : -1;
        return p ? KERN_SUCCESS : 5;
    }
    case 88: return 46; /* exclaves_ctl : KERN_NOT_SUPPORTED (pas de zone sécurisée) */
    case 70: { /* host_create_mach_voucher(host, recipes, size, *voucher) : les
                * vouchers (attributs QoS, importance...) sont de simples ports
                * sans contenu ici. */
        uint32_t v = ipc_kobject_new(KOBJ_VOUCHER);
        if (!v) return 6;
        *(uint32_t *)s->a[3] = v;
        return KERN_SUCCESS;
    }
    case 72: /* mach_voucher_extract_attr_recipe(voucher, key, recipe, *size) : vide */
        if (s->a[3]) *(uint32_t *)s->a[3] = 0;
        return KERN_SUCCESS;
    case 43: { /* mach_generate_activity_id(task, count, *id) : identifiants croissants */
        static uint64_t next_activity = 1;
        *(uint64_t *)s->a[2] = __atomic_fetch_add(&next_activity, s->a[1] ? s->a[1] : 1, __ATOMIC_SEQ_CST);
        return KERN_SUCCESS;
    }
    case 76: { /* mach_port_type(task, name, *ptype) */
        uint32_t t = ipc_port_type((uint32_t)s->a[1]);
        if (!t) return 15; /* KERN_INVALID_NAME */
        *(uint32_t *)s->a[2] = t;
        return KERN_SUCCESS;
    }
    case 77: { /* mach_port_request_notification(task, name, msgid, sync, notify, poly, *previous) */
        uint32_t prev = 0;
        if (s->a[4] && (s->a[5] == 21 /* MAKE_SEND_ONCE */))
            ipc_port_insert_right((uint32_t)s->a[4], (uint32_t)s->a[4], 21);
        int64_t r = ipc_port_request_notification((uint32_t)s->a[1], (uint32_t)s->a[2], (uint32_t)s->a[3],
                                                  (uint32_t)s->a[4], &prev);
        if (s->a[6]) *(uint32_t *)s->a[6] = prev;
        return r;
    }
    case 91: case 92: case 93: case 94: case 95: /* minuteries Mach */
        return mk_timer_trap(num, s);
    case 26: { /* mach_reply_port */
        uint32_t n = 0;
        ipc_port_allocate(1, &n);
        return n;
    }
    case 50: /* thread_get_special_reply_port : chaque appel crée un nouveau port
              * (l'ancien, souvent détruit par libdispatch pour réveiller un
              * thread en attente, n'est plus celui du thread). */
        t_special_reply = 0;
        ipc_port_allocate(1, &t_special_reply);
        return t_special_reply;
    case 27: return t_thread_port;
    case 28: return PORT_TASK;
    case 29: return PORT_HOST;
    case 31: return do_mach_msg(s);
    case 47: return do_mach_msg2(s);
    case 33: case 34: case 36: case 37: case 38:
        return sema_trap(num, s);
    case 11: /* _kernelrpc_mach_vm_purgable_control_trap(tâche, adresse, contrôle, *état) :
              * mémoire jamais purgée, état « non volatile » (0) */
        if (s->a[3]) *(int *)s->a[3] = 0;
        return KERN_SUCCESS;
    case 100: /* iokit_user_client_trap(connexion, index, p1..p6) */
        return iokit_trap((uint32_t)s->a[0], (uint32_t)s->a[1], &s->a[2]);
    case 89: { /* mach_timebase_info : notre horloge compte en nanosecondes */
        uint32_t *tb = (uint32_t *)s->a[0];
        tb[0] = 1; tb[1] = 1;
        return KERN_SUCCESS;
    }
    case 59: case 60: /* swtch_pri, swtch : céder le processeur ; vrai = un autre thread a pu tourner */
        sched_yield();
        return 1;
    case 61: { /* thread_switch(thread, option, ms) : 2 = attendre, 1 = baisser la priorité */
        if (s->a[1] == 2 || s->a[1] == 5) {
            uint64_t ms = s->a[2] & 0xffffffff;
            struct timespec d = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
            nanosleep(&d, NULL);
        } else sched_yield();
        return KERN_SUCCESS;
    }
    default:
        LOG(1, "trap Mach %d non géré (%#lx, %#lx, %#lx)\n", num, s->a[0], s->a[1], s->a[2]);
        return KERN_INVALID_ARGUMENT;
    }
}

int64_t mdep_call(int num, struct sc *s)
{
    if (num == 3) { /* thread_fast_set_cthread_self : base TLS dans %gs */
        syscall(SYS_arch_prctl, ARCH_SET_GS, s->a[0]);
        return 0;
    }
    LOG(1, "appel machine %d non géré\n", num);
    return KERN_INVALID_ARGUMENT;
}
