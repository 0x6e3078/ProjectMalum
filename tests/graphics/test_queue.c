/* Submissions to a full kernel queue. IOConnectCall* are replaced, so the real backend talks to this file. */
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>

static kern_return_t fake_method(mach_port_t conn, uint32_t method, const uint64_t *in, uint32_t nin,
                                 const void *request, size_t bytes, uint64_t *out, uint32_t *nout,
                                 void *reply, size_t *reply_bytes);
static kern_return_t fake_scalar(mach_port_t conn, uint32_t method, const uint64_t *in, uint32_t nin,
                                 uint64_t *out, uint32_t *nout);
#define IOConnectCallMethod fake_method
#define IOConnectCallScalarMethod fake_scalar
#include "../../drivers/v3d71/metal/v3d/mfv3d_iokit.c"

static char g_calls[64]; /* S: submit, Q: query, W: wait */
static unsigned g_busy, g_checks, g_failed;
static uint64_t g_submitted, g_completed, g_waited, g_last_failed;
static kern_return_t g_wait_result;

static void note(char c) {
    const size_t n = strlen(g_calls);
    if (n + 1 < sizeof(g_calls)) g_calls[n] = c, g_calls[n + 1] = 0;
}
static kern_return_t fake_method(mach_port_t conn, uint32_t method, const uint64_t *in, uint32_t nin,
                                 const void *request, size_t bytes, uint64_t *out, uint32_t *nout,
                                 void *reply, size_t *reply_bytes) {
    (void)conn, (void)method, (void)in, (void)nin, (void)request, (void)bytes, (void)nout, (void)reply,
        (void)reply_bytes;
    note('S');
    if (g_busy) {
        g_busy--;
        return kIOReturnBusy;
    }
    *out = ++g_submitted;
    return KERN_SUCCESS;
}
static kern_return_t fake_scalar(mach_port_t conn, uint32_t method, const uint64_t *in, uint32_t nin,
                                 uint64_t *out, uint32_t *nout) {
    (void)conn, (void)nin, (void)nout;
    if (method == MALUM_QUERY_QUEUE) {
        note('Q');
        out[0] = g_completed;
        out[1] = g_submitted;
        return KERN_SUCCESS;
    }
    if (method != MALUM_WAIT_SEQNO) return KERN_SUCCESS;
    note('W');
    g_waited = in[0];
    if (g_wait_result != KERN_SUCCESS) return g_wait_result;
    if (g_completed < g_waited) g_completed = g_waited;
    out[0] = g_completed;
    out[2] = g_last_failed;
    return KERN_SUCCESS;
}

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        g_checks++;                                                                                          \
        if (!(x))                                                                                            \
            g_failed++, printf("test_queue: line %d: %s (calls %s, waited %llu)\n", __LINE__, #x, g_calls,   \
                               (unsigned long long)g_waited);                                                \
    } while (0)

static uint64_t render(struct mf_iokit *k) {
    const struct mf_submit_cl s = {
        .bcl_start = 0x1000, .bcl_end = 0x1010, .rcl_start = 0x2000, .rcl_end = 0x2010};
    g_calls[0] = 0;
    return mf_iokit_submit_cl_async(k, &s, NULL);
}

int main(void) {
    struct mf_iokit k = {.conn = 1, .queued_compute = true, .wait_timeout_us = 1000000};
    g_completed = 900;
    g_submitted = 1000;

    /* the first job of a client, while others fill the queue: it waits for one of theirs */
    g_busy = 1;
    CHECK(render(&k) == 1001 && !strcmp(g_calls, "SQWS") && g_waited == 950);
    /* no room yet after that one */
    g_busy = 3;
    CHECK(render(&k) == 1002 && !strcmp(g_calls, "SQWSQWSQWS"));
    /* the job waited for failed, which is up to its own client */
    g_busy = 1;
    g_wait_result = kIOReturnIOError;
    CHECK(render(&k) == 1003 && !strcmp(g_calls, "SQWS"));
    g_wait_result = KERN_SUCCESS;
    /* emptied in the meantime: nothing to wait for */
    g_completed = g_submitted;
    g_busy = 1;
    CHECK(render(&k) == 1004 && !strcmp(g_calls, "SQS"));
    /* a queue that does not move ends in an error */
    g_busy = 100;
    g_wait_result = kIOReturnTimeout;
    CHECK(!render(&k) && !strcmp(g_calls, "SQW") && k.last_kr == (uint32_t)kIOReturnBusy);
    g_wait_result = KERN_SUCCESS;

    /* "queueroom" off: only after the client's own last job, and only once */
    mf_iokit_wait_room = false;
    g_busy = 1;
    CHECK(render(&k) == 1005 && !strcmp(g_calls, "SWS") && g_waited == 1004);
    k.last_seqno = 0;
    g_busy = 1;
    CHECK(!render(&k) && !strcmp(g_calls, "S"));
    mf_iokit_wait_room = true;
    g_busy = 0;

    /* one answer covers every job that has retired, but not a failed one or those before it */
    mf_iokit_seq_cache = true;
    g_calls[0] = 0;
    g_last_failed = 1100;
    g_completed = 1200;
    CHECK(mf_iokit_wait_seqno(&k, 1200) && !strcmp(g_calls, "W"));
    CHECK(mf_iokit_wait_seqno(&k, 1101) && !strcmp(g_calls, "W"));
    CHECK(!mf_iokit_wait_seqno(&k, 1100) && !strcmp(g_calls, "WWQ"));
    CHECK(mf_iokit_wait_seqno(&k, 1201) && !strcmp(g_calls, "WWQW"));
    mf_iokit_seq_cache = false;
    CHECK(mf_iokit_wait_seqno(&k, 1101) && !strcmp(g_calls, "WWQWW"));

    printf("%s queue: %u of %u checks\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed, g_checks);
    return g_failed != 0;
}
