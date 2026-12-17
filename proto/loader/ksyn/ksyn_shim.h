/*
 * Services du noyau XNU utilisés par kern_synch.c (synchroniseur psynch du
 * kext pthread d'Apple), fournis par le chargeur sur Linux (ksyn_shim.c).
 *
 * Modèle : un « thread » noyau est un thread Linux du programme macOS ; un
 * appel psynch s'exécute dans le gestionnaire SIGSYS de ce thread. Attendre
 * (thread_block_parameter) endort le thread sur un futex puis appelle la
 * continuation, qui termine l'appel par unix_syscall_return : un saut
 * (longjmp) ramène à l'entrée de l'appel (ksyn_syscall).
 */
#ifndef KSYN_SHIM_H
#define KSYN_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <sys/queue.h>
#include <sys/time.h>
#include <time.h>

#ifndef TAILQ_FOREACH_SAFE
#define TAILQ_FOREACH_SAFE(var, head, field, tvar) \
    for ((var) = TAILQ_FIRST((head)); (var) && ((tvar) = TAILQ_NEXT((var), field), 1); (var) = (tvar))
#endif
#ifndef LIST_FOREACH_SAFE
#define LIST_FOREACH_SAFE(var, head, field, tvar) \
    for ((var) = LIST_FIRST((head)); (var) && ((tvar) = LIST_NEXT((var), field), 1); (var) = (tvar))
#endif

/* ---- types ---- */
typedef int kern_return_t;
typedef int wait_result_t;
typedef int boolean_t;
typedef uint32_t mach_port_name_t;
typedef uint32_t mach_msg_type_number_t;
typedef unsigned long long user_addr_t;
typedef int64_t user_long_t;
typedef int block_hint_t;
typedef int __darwin_time_t;
typedef struct ksyn_thread *thread_t;
typedef struct ksyn_proc *proc_t;
typedef void *task_t;
typedef void *vm_map_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
typedef struct ksyn_lock { uint32_t word; } lck_mtx_t, lck_spin_t;
typedef void lck_grp_t, lck_attr_t, lck_grp_attr_t;
typedef struct ksyn_zone *zone_t;
typedef struct ksyn_thread_call *thread_call_t;
struct turnstile;
struct uthread;

typedef struct {
    int protection, max_protection, inheritance, ref_count, depth;
    uint64_t object_id, offset;
} vm_page_info_basic_data_t;
typedef int *vm_page_info_t;
#define VM_PAGE_INFO_BASIC 1
#define VM_PAGE_INFO_BASIC_COUNT 8

#define THREAD_NULL ((thread_t)0)
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_INTERRUPTED 2
#define THREAD_RESTART 3
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#define KERN_NOT_WAITING 48
#define TRUE 1
#define FALSE 0
#define PDROP 0x200
#define M_PROC 0
#define M_PCB 0
#define NSEC_PER_SEC 1000000000ull
#define USEC_PER_SEC 1000000ull
#define NSEC_PER_USEC 1000ull
#define __dead2 __attribute__((__noreturn__))
#define __unused __attribute__((__unused__))
#define __improbable(x) __builtin_expect(!!(x), 0)
#define __probable(x) __builtin_expect(!!(x), 1)
#define __builtin_unreachable_ok

/* drapeaux d'options des mutex/rwlocks (libpthread, internal.h) */
#define _PTHREAD_MTX_OPT_PSHARED 0x010
#define _PTHREAD_MTX_OPT_NOTIFY 0x1000
#define _PTHREAD_MTX_OPT_MUTEX 0x2000
#define _PTHREAD_RWLOCK_UPGRADE_TRY 0x10000

/* indices de blocage (kern/block_hint.h) */
enum { kThreadWaitNone, kThreadWaitPThreadMutex = 0x0a, kThreadWaitPThreadRWLockRead,
       kThreadWaitPThreadRWLockWrite, kThreadWaitPThreadCondVar };

/* traces kdebug : sans effet */
#define PTHREAD_TRACE(...) do { } while (0)
#define PTHREAD_TRACE_WQ(...) do { } while (0)

void ksyn_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ksyn_panic(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
#define panic(...) ksyn_panic(__VA_ARGS__)
#define assert(e) do { if (!(e)) ksyn_panic("assertion %s (%s:%d)", #e, __FILE__, __LINE__); } while (0)
#define bzero(p, n) memset((p), 0, (n))
void ksyn_free_hash(void *);
#define FREE(p, type) ksyn_free_hash(p)
#define THREAD_QOS_UNSPECIFIED 0

/* ---- élément d'attente (libpthread kern/kern_internal.h, APSL) ---- */
struct ksyn_waitq_element {
    TAILQ_ENTRY(ksyn_waitq_element) kwe_list;
    void *kwe_kwqqueue;
    thread_t kwe_thread;
    uint16_t kwe_state;
    uint16_t kwe_flags;
    uint32_t kwe_lockseq;
    uint32_t kwe_count;
    uint32_t kwe_psynchretval;
    void *kwe_uth;
};
typedef struct ksyn_waitq_element *ksyn_waitq_element_t;

#define ECVCLEARED 0x100
#define ECVPREPOST 0x200

/* ---- services du noyau ---- */
void lck_mtx_lock(lck_mtx_t *);
void lck_mtx_lock_spin(lck_mtx_t *);
void lck_mtx_unlock(lck_mtx_t *);
void lck_spin_init(lck_spin_t *, lck_grp_t *, lck_attr_t *);
void lck_spin_destroy(lck_spin_t *, lck_grp_t *);
void lck_spin_lock(lck_spin_t *);
void lck_spin_unlock(lck_spin_t *);
int msleep(void *chan, lck_mtx_t *mtx, int pri, const char *wmesg, struct timespec *ts);
void wakeup(void *chan);
zone_t zinit(size_t size, size_t max, size_t alloc, const char *name);
void *zalloc(zone_t);
void zfree(zone_t, void *);
void *hashinit(int elements, int type, unsigned long *hashmask);
thread_t current_thread(void);
struct uthread *current_uthread(void);
proc_t current_proc(void);
task_t current_task(void);
uint64_t thread_tid(thread_t);
void thread_reference(thread_t);
void thread_deallocate(thread_t);
thread_t port_name_to_thread(mach_port_name_t);
void thread_block_parameter(thread_continue_t, void *) __attribute__((noreturn));
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abstime);
void clock_absolutetime_interval_to_deadline(uint64_t abstime, uint64_t *deadline);
void microuptime(struct timeval *);
uint64_t tvtoabstime(struct timeval *);
void thread_call_enter_delayed(thread_call_t, uint64_t deadline);

typedef struct ksyn_callbacks {
    struct ksyn_waitq_element *(*uthread_get_uukwe)(struct uthread *);
    struct uthread *(*get_bsdthread_info)(thread_t);
    void (*unix_syscall_return)(int error) __attribute__((noreturn));
    void (*uthread_set_returnval)(struct uthread *, int);
    void (*psynch_wait_cleanup)(void);
    void (*psynch_wait_complete)(void *kwq, struct turnstile **);
    void (*thread_deallocate_safe)(thread_t);
    thread_t (*task_findtid)(task_t, uint64_t);
    void (*psynch_wait_update_owner)(void *kwq, thread_t owner, struct turnstile **);
    int (*uthread_is_cancelled)(struct uthread *);
    kern_return_t (*vm_map_page_info)(vm_map_t, user_addr_t, int flavor, vm_page_info_t, mach_msg_type_number_t *);
    vm_map_t (*current_map)(void);
    kern_return_t (*psynch_wait_wakeup)(void *kwq, struct ksyn_waitq_element *, struct turnstile **);
    void (*psynch_wait_update_complete)(struct turnstile *);
    wait_result_t (*psynch_wait_prepare)(uintptr_t kwq, struct turnstile **, thread_t owner, block_hint_t,
                                         uint64_t deadline);
    void *(*proc_get_pthhash)(proc_t);
    void (*proc_set_pthhash)(proc_t, void *);
    void (*__pthread_testcancel)(int);
    uint32_t (*get_task_threadmax)(void);
} ksyn_callbacks_t;
extern const ksyn_callbacks_t *pthread_kern;

extern lck_mtx_t *pthread_list_mlock;
extern thread_call_t psynch_thcall;
extern lck_grp_t *pthread_lck_grp;
extern lck_attr_t *pthread_lck_attr;

/* points d'entrée (kern_synch.c) */
void psynch_zoneinit(void);
void pth_global_hashinit(void);
void _pth_proc_hashinit(proc_t p);
void psynch_wq_cleanup(void *, void *);
int _psynch_mutexwait(proc_t, user_addr_t, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t *);
int _psynch_mutexdrop(proc_t, user_addr_t, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t *);
int _psynch_cvbroad(proc_t, user_addr_t, uint64_t, uint64_t, uint32_t, user_addr_t, uint64_t, uint64_t, uint32_t *);
int _psynch_cvsignal(proc_t, user_addr_t, uint64_t, uint32_t, int, user_addr_t, uint64_t, uint64_t, uint32_t,
                     uint32_t *);
int _psynch_cvwait(proc_t, user_addr_t, uint64_t, uint32_t, user_addr_t, uint64_t, uint32_t, int64_t, uint32_t,
                   uint32_t *);
int _psynch_cvclrprepost(proc_t, user_addr_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, int *);
int _psynch_rw_rdlock(proc_t, user_addr_t, uint32_t, uint32_t, uint32_t, int, uint32_t *);
int _psynch_rw_wrlock(proc_t, user_addr_t, uint32_t, uint32_t, uint32_t, int, uint32_t *);
int _psynch_rw_unlock(proc_t, user_addr_t, uint32_t, uint32_t, uint32_t, int, uint32_t *);
int _psynch_rw_longrdlock(proc_t, user_addr_t, uint32_t, uint32_t, uint32_t, int, uint32_t *);
int _psynch_rw_yieldwrlock(proc_t, user_addr_t, uint32_t, uint32_t, uint32_t, int, uint32_t *);

#include "synch_internal.h"

#endif
