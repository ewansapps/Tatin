/* Sources libdispatch : minuterie répétitive (5 déclenchements) et source de
 * lecture sur un tube alimenté par une autre tâche. */
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <unistd.h>

static dispatch_semaphore_t done;
static dispatch_source_t timer, reader;
static int ticks, fds[2];
static long bytes;

static void on_tick(void *ctx)
{
    (void)ctx;
    if (++ticks == 5) {
        dispatch_source_cancel(timer);
        dispatch_semaphore_signal(done);
    }
}

static void on_read(void *ctx)
{
    (void)ctx;
    char buf[64];
    ssize_t n = read(fds[0], buf, sizeof buf);
    if (n > 0) bytes += n;
    if (bytes >= 30) {
        dispatch_source_cancel(reader);
        dispatch_semaphore_signal(done);
    }
}

static void writer(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < 3; i++) {
        write(fds[1], "0123456789", 10);
        usleep(20000);
    }
}

int main(void)
{
    dispatch_queue_t q = dispatch_get_global_queue(0, 0);
    done = dispatch_semaphore_create(0);

    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 10000000), 20000000, 1000000);
    dispatch_source_set_event_handler_f(timer, on_tick);
    dispatch_resume(timer);

    pipe(fds);
    reader = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fds[0], 0, q);
    dispatch_source_set_event_handler_f(reader, on_read);
    dispatch_resume(reader);
    dispatch_async_f(q, NULL, writer);

    long r1 = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3000000000ll));
    long r2 = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3000000000ll));
    printf("minuterie : %d déclenchements, lecture : %ld octets -> %s\n", ticks, bytes,
           r1 == 0 && r2 == 0 && ticks == 5 && bytes == 30 ? "ok" : "ÉCHEC");
    return r1 == 0 && r2 == 0 ? 0 : 1;
}
