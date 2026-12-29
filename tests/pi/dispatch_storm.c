/* SPDX-License-Identifier: MIT */
/* Many threads on a few serial queues, with dispatch_async() beside dispatch_sync(): does each block still
 * have its turn, one at a time, and does anything stop for ever?
 *
 * Six serial queues stand on a workloop, on a serial queue and on a global queue. Threads of five priorities
 * put blocks on them. A block that is run twice, beside another one or too early is seen, and so is a stop of
 * four seconds.
 *
 *   clang -O2 -arch arm64 -o dispatch_storm dispatch_storm.c
 *   for i in $(seq 100); do ./dispatch_storm || break; done
 *
 * Arguments: seconds (3), threads (24). A stop is rare: lost_request.c shows its cause each time. */
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { BASES = 3, QUEUES = 6, MOST_THREADS = 256, STOP_QUARTERS = 16 };
#define CANARY 0xC0FFEE0Dul

struct job {
    long want, got;
    unsigned long canary;
    int base;
}; /* on the stack of the thread that waits */

static dispatch_queue_t queues[QUEUES];
static long plain[BASES]; /* counted without a lock: the queue is the lock */
static _Atomic int inside[BASES], stop, told, finished;
static _Atomic long done;

static void fault(const char *what) {
    if (atomic_exchange(&told, 1)) {
        sleep(5);
        return;
    }
    printf("dispatch_storm: %s after %ld blocks\n", what, (long)done);
    fflush(stdout);
    _exit(1);
}

static void crashed(int number) {
    fault(number == SIGTRAP ? "SIGTRAP" : number == SIGSEGV ? "SIGSEGV" : "SIGBUS");
}

static void enter(int base) {
    if (atomic_fetch_add(&inside[base], 1)) fault("TWO BLOCKS AT ONCE");
    plain[base]++;
}

static void leave(int base) {
    atomic_fetch_sub(&inside[base], 1);
    done++;
}

static void waited_for(void *context) {
    struct job *job = context;
    if (job->canary != CANARY) fault("A BLOCK OF A THREAD THAT WENT ON");
    enter(job->base);
    job->got = job->want;
    leave(job->base);
}

static void not_waited_for(void *context) {
    int base = (int)(long)context;
    enter(base);
    if ((plain[base] & 63) == 0) usleep(50);
    leave(base);
}

static void *worker(void *argument) {
    static const qos_class_t classes[] = {QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_USER_INITIATED,
                                          QOS_CLASS_DEFAULT, QOS_CLASS_UTILITY, QOS_CLASS_BACKGROUND};
    long number = (long)argument;
    unsigned seed = (unsigned)number * 7919u + 1;
    pthread_set_qos_class_self_np(classes[number % 5], 0);
    while (!stop) {
        int which = rand_r(&seed) % QUEUES, base = which % BASES;
        struct job job = {rand_r(&seed), -1, CANARY, base};
        if (rand_r(&seed) & 1) dispatch_async_f(queues[which], (void *)(long)base, not_waited_for);
        dispatch_sync_f(queues[which], &job, waited_for);
        if (job.got != job.want) fault("A THREAD WENT ON BEFORE ITS TURN");
        memset(&job, 0xA5, sizeof job);
    }
    return NULL;
}

/* To the very end: a stop can come while the threads leave, too. */
static void *watch(void *unused) {
    (void)unused;
    long before = -1;
    for (int still = 0; !finished;) {
        usleep(250000);
        still = done == before ? still + 1 : 0;
        if (still >= STOP_QUARTERS && !finished) fault("STOPPED FOR EVER");
        before = done;
    }
    return NULL;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 3, threads = argc > 2 ? atoi(argv[2]) : 24;
    pthread_t thread[MOST_THREADS], watcher;
    if (seconds < 1 || threads < 1 || threads > MOST_THREADS) return 2;
    signal(SIGTRAP, crashed);
    signal(SIGSEGV, crashed);
    signal(SIGBUS, crashed);
    dispatch_queue_t base[BASES] = {
        (dispatch_queue_t)dispatch_workloop_create("storm.workloop"),
        dispatch_queue_create("storm.serial", DISPATCH_QUEUE_SERIAL),
        dispatch_queue_create_with_target("storm.global", DISPATCH_QUEUE_SERIAL,
                                          dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0)),
    };
    for (int i = 0; i < QUEUES; i++)
        queues[i] = dispatch_queue_create_with_target("storm.queue", DISPATCH_QUEUE_SERIAL, base[i % BASES]);
    for (long i = 0; i < threads; i++)
        pthread_create(&thread[i], NULL, worker, (void *)i);
    pthread_create(&watcher, NULL, watch, NULL);
    sleep((unsigned)seconds);
    stop = 1;
    for (int i = 0; i < threads; i++)
        pthread_join(thread[i], NULL);
    for (int i = 0; i < QUEUES; i++)
        dispatch_sync(queues[i], ^{
                      });
    finished = 1;
    long counted = plain[0] + plain[1] + plain[2];
    if (counted != done) fault("A WRONG COUNT");
    printf("dispatch_storm: right, %ld blocks in %d s, %d threads\n", (long)done, seconds, threads);
    return 0;
}
