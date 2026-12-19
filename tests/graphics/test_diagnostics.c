#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

// No real logs or host process state are touched.
static const char *program;
static int gIsWindowServer;
static unsigned opens, writes;
static bool deny;
static char output[300];
static size_t bytes;
static const char *getprogname(void) { return program; }
static int malum_has_prefix(const char *text, const char *prefix) {
    return !strncmp(text, prefix, strlen(prefix));
}
static int fake_open(const char *path, int flags, int mode) {
    assert(!strncmp(path, "/private/tmp/", 13));
    assert(flags == 0x601 || flags == 0x209);
    assert(mode == 0644 || mode == 0666);
    ++opens;
    return deny ? -1 : 7;
}
static long fake_write(int fd, const void *line, size_t count) {
    ++writes;
    assert(fd == 7 && count < sizeof output);
    memcpy(output, line, count);
    bytes = count;
    return count;
}
#define open fake_open
#define write fake_write
static bool trace_requested;
static char *fake_getenv(const char *key) {
    assert(!strcmp(key, "MALUM_DESK_LOG"));
    return trace_requested ? "1" : NULL;
}
#define getenv fake_getenv
#include "diagnostics.h"
#undef getenv
#undef open
#undef write

int main(int argc, char **argv) {
    assert(malum_shape_request("shape", 5) && malum_shape_request("shape\n", 6));
    assert(!malum_shape_request("shapes", 6) && !malum_shape_request("", -1));
    assert(!malum_shape_request("shape\nx", 7) && !malum_shape_request("blur", 4));
    assert(!malum_blur_request("", 0) && !malum_blur_request("", -1));
    assert(malum_blur_request("blur", 4) && malum_blur_request("blur\n", 5));
    assert(!malum_blur_request("blurred", 6) && !malum_blur_request("blur ", 5));
    assert(!malum_blur_consumer(0, 0, 0));
    assert(malum_blur_consumer(27, 27, 11) && malum_blur_consumer(27, 11, 27));
    assert(!malum_blur_consumer(27, 26, 28));
    // switch words: whole words only, any separator, no word in an empty file
    assert(malum_switch_word("rpwbdiag", "rpwbdiag") && malum_switch_word("x,rpwbdiag\n", "rpwbdiag"));
    assert(malum_switch_word("a b\trpwbdiag\r\n", "rpwbdiag") &&
           malum_switch_word("wsair wsairall", "wsair"));
    assert(!malum_switch_word("wsairall", "wsair") && !malum_switch_word("xrpwbdiag", "rpwbdiag"));
    assert(!malum_switch_word("rpwbdia", "rpwbdiag") && !malum_switch_word("", "rpwbdiag"));
    assert(!malum_switch_word("rpwb", "") && malum_switch_word("apprange", "apprange"));
    if (argc == 2 && !strcmp(argv[1], "disabled")) {
        int calls = 0;
        gIsWindowServer = 1;
        MALUM_FRAME_APPEND("frame %d", ++calls);
        assert(!frame_log.length && !calls && !opens && !writes);
        puts("PASS desktop frame diagnostics disabled by default");
        return 0;
    }
    trace_requested = true;
    assert(!malum_shell_process(NULL) && !malum_shell_process("dock"));
    assert(malum_shell_process("Dock") && malum_shell_process("WallpaperAgent"));
    program = "Dock";
    int calls = 0;
    MALUM_FRAME_APPEND("test %d", ++calls);
    assert(!calls && !opens);
    deny = true;
    MALUM_SHELL_LOG("test");
    assert(opens == 1 && !writes && shell_log.remaining == 80);
    deny = false;
    MALUM_SHELL_LOG("test");
    assert(opens == 2 && writes == 1 && bytes == 12 && !memcmp(output, "[Dock] test\n", 12));
    for (unsigned i = 0; i < 120; ++i) MALUM_SHELL_LOG("test %d", ++calls);
    assert(calls == 79 && opens == 2 && writes == 80);
    gIsWindowServer = 1;
    char long_text[512];
    memset(long_text, 'a', sizeof long_text - 1);
    long_text[sizeof long_text - 1] = 0;
    malum_record(&compositor_log, long_text);
    assert(bytes == 239 && output[238] == 'a');
    malum_record(&stub_log, long_text);
    assert(bytes == 256 && output[255] == 0);
    MALUM_FRAME_APPEND("frame %u", 1u);
    assert(frame_log.length == 7);
    frame_log.length = sizeof frame_log.text - 257;
    MALUM_FRAME_APPEND("%s", long_text);
    assert(frame_log.length == sizeof frame_log.text - 1);
    MALUM_FRAME_APPEND("%d", ++calls);
    assert(calls == 79);
    puts("PASS graphics log limits, failed opens, process selection and frame truncation");
}
