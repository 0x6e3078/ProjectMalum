#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// Keep the existing paths, first-open modes and per-process limits used
// by the graphics tools. No file is opened until it has a record to write.
typedef struct {
    const char *path;
    int fd, flags, permissions;
    unsigned remaining, capacity;
    bool program, truncate_nul;
} MalumLog;

// Darwin fcntl.h flags, for the freestanding build.
enum { MALUM_LOG_REPLACE = 0x601, MALUM_LOG_APPEND = 0x209 };
static MalumLog compositor_log = {
    "/private/tmp/malum_ws_mtl.log", -1, MALUM_LOG_REPLACE, 0644, 260, 240, false, false};
static MalumLog shell_log = {
    "/private/tmp/malum_dock_wall.log", -1, MALUM_LOG_APPEND, 0644, 80, 256, true, true};
static MalumLog stub_log = {"/private/tmp/malum_stubs.log", -1, MALUM_LOG_APPEND, 0666, 120, 256, true, true};

static inline void malum_record(MalumLog *log, const char *message) {
    if (!log->remaining || !message) return;
    if (log->fd < 0) log->fd = open(log->path, log->flags, log->permissions);
    if (log->fd < 0) return;
    --log->remaining;
    char line[280];
    size_t capacity = log->capacity < sizeof line ? log->capacity : sizeof line;
    if (!capacity) return;
    const char *name = log->program ? getprogname() : NULL;
    int n = log->program ? snprintf(line, capacity, "[%s] %s\n", name ? name : "?", message)
                         : snprintf(line, capacity, "%s\n", message);
    if (n <= 0) return;
    const size_t max = log->truncate_nul ? capacity : capacity - 1;
    (void)write(log->fd, line, (size_t)n > max ? max : (size_t)n);
}

static inline bool malum_shell_process(const char *process) {
    return process && (!strcmp(process, "Dock") || malum_has_prefix(process, "Wallpaper"));
}

static inline bool malum_shell_trace(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = malum_shell_process(getprogname());
    return enabled && shell_log.remaining;
}

// Preserve lazy evaluation of expensive per-draw arguments.
#define MALUM_LOG_WHEN(condition, sink, bytes, ...)                                                          \
    do {                                                                                                     \
        if (condition) {                                                                                     \
            char message_[bytes];                                                                            \
            snprintf(message_, sizeof message_, __VA_ARGS__);                                                \
            malum_record(&(sink), message_);                                                                 \
        }                                                                                                    \
    } while (0)
#define MALUM_SHELL_LOG(...) MALUM_LOG_WHEN(malum_shell_trace(), shell_log, 224, __VA_ARGS__)

typedef struct {
    char text[49152];
    size_t length;
} MalumFrameLog;

static inline void malum_frame_written(MalumFrameLog *frame, int requested) {
    if (requested <= 0) return;
    const size_t available = sizeof frame->text - 1 - frame->length;
    frame->length += (size_t)requested < available ? (size_t)requested : available;
}

// Only explicitly requested desktop diagnostics may collect a frame.
static inline bool malum_frame_trace(void) {
    if (!gIsWindowServer) return false;
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("MALUM_DESK_LOG") != NULL;
    return enabled != 0;
}

// A plain flag file requests the full trace. Only an exact "blur" opts in.
static inline bool malum_shape_request(const char *text, long length) {
    return (length == 5 || (length == 6 && text[5] == '\n')) && text[0] == 's' && text[1] == 'h' &&
           text[2] == 'a' && text[3] == 'p' && text[4] == 'e';
}

static inline bool malum_blur_request(const char *text, long length) {
    if (length == 5 && text[4] == '\n') --length;
    return length == 4 && text[0] == 'b' && text[1] == 'l' && text[2] == 'u' && text[3] == 'r';
}

// 'word' as a whole word of a switch file's text (/private/tmp/malum_off, malum_on): words are
// separated by blanks, commas or line ends, so a switch whose name prefixes another's ("wsair",
// "wsairall") is not found inside it.
static inline bool malum_switch_word(const char *text, const char *word) {
    size_t n = 0;
    while (word[n])
        ++n;
    if (!n) return false;
    for (const char *q = text; *q; ++q) {
        if (q != text && q[-1] != ' ' && q[-1] != '\t' && q[-1] != '\n' && q[-1] != ',') continue;
        size_t i = 0;
        while (i < n && q[i] == word[i])
            ++i;
        if (i < n) continue;
        const char e = q[n];
        if (!e || e == ' ' || e == '\t' || e == '\n' || e == '\r' || e == ',') return true;
    }
    return false;
}

// Keep a resource ID only. The diagnostic must never retain textures or
// allocate a new ID just to track a draw.
static inline bool malum_blur_consumer(uint64_t target, uint64_t first, uint64_t second) {
    return target && (target == first || target == second);
}

static MalumFrameLog frame_log;
#define MALUM_FRAME_APPEND(...)                                                                              \
    do {                                                                                                     \
        const size_t remaining_ = sizeof frame_log.text - frame_log.length;                                  \
        if (malum_frame_trace() && remaining_ > 256) {                                                       \
            int count_ = snprintf(frame_log.text + frame_log.length, remaining_, __VA_ARGS__);               \
            malum_frame_written(&frame_log, count_);                                                         \
        }                                                                                                    \
    } while (0)
