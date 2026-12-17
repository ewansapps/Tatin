#pragma once
#include <sys/types.h>
typedef struct dispatch_queue_s *dispatch_queue_t; typedef struct dispatch_semaphore_s *dispatch_semaphore_t; typedef struct dispatch_group_s *dispatch_group_t;
typedef struct dispatch_source_s *dispatch_source_t; typedef const struct dispatch_source_type_s { int o; } *dispatch_source_type_t;
typedef uint64_t dispatch_time_t; typedef void (*dispatch_function_t)(void *); typedef void (^dispatch_block_t)(void);
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull
#define DISPATCH_TIME_NOW 0ull
#define DISPATCH_TIME_FOREVER (~0ull)
#define DISPATCH_QUEUE_PRIORITY_DEFAULT 0
extern struct dispatch_queue_s _dispatch_main_q;
extern const struct dispatch_source_type_s _dispatch_source_type_timer, _dispatch_source_type_read, _dispatch_source_type_mach_recv;
#define DISPATCH_SOURCE_TYPE_TIMER (&_dispatch_source_type_timer)
#define DISPATCH_SOURCE_TYPE_READ (&_dispatch_source_type_read)
#define DISPATCH_SOURCE_TYPE_MACH_RECV (&_dispatch_source_type_mach_recv)
#define dispatch_get_main_queue() (&_dispatch_main_q)
dispatch_queue_t dispatch_get_global_queue(long, unsigned long); dispatch_time_t dispatch_time(dispatch_time_t, int64_t);
void dispatch_async(dispatch_queue_t, dispatch_block_t); void dispatch_async_f(dispatch_queue_t, void *, dispatch_function_t);
void dispatch_after(dispatch_time_t, dispatch_queue_t, dispatch_block_t); void dispatch_after_f(dispatch_time_t, dispatch_queue_t, void *, dispatch_function_t);
void dispatch_main(void) __attribute__((noreturn)); void dispatch_resume(void *); void dispatch_release(void *);
dispatch_semaphore_t dispatch_semaphore_create(long); long dispatch_semaphore_wait(dispatch_semaphore_t, dispatch_time_t); long dispatch_semaphore_signal(dispatch_semaphore_t);
dispatch_group_t dispatch_group_create(void); void dispatch_group_async_f(dispatch_group_t, dispatch_queue_t, void *, dispatch_function_t); long dispatch_group_wait(dispatch_group_t, dispatch_time_t);
dispatch_source_t dispatch_source_create(dispatch_source_type_t, uintptr_t, unsigned long, dispatch_queue_t); void dispatch_source_cancel(dispatch_source_t);
void dispatch_source_set_event_handler_f(dispatch_source_t, dispatch_function_t); void dispatch_source_set_timer(dispatch_source_t, dispatch_time_t, uint64_t, uint64_t);
unsigned long dispatch_source_get_data(dispatch_source_t);
