#pragma once

#include <stdio.h>
#include "util/log.h"

/* Only the offline command decoder needs to send a dump to a per-job
 * file. Its first member is the stream passed to clif_dump_init. Leave
 * Mesa's own logger and its stream layout unchanged. */
struct clif_output {
    struct log_stream log;
    FILE *file;
};

static inline void
clif_output_printf(struct log_stream *stream, const char *format, ...)
{
    if (!stream)
        return;
    va_list args;
    va_start(args, format);
    vfprintf(((struct clif_output *)stream)->file, format, args);
    va_end(args);
}

/* This header is preincluded only in the offline CLIF and CLE objects. */
#define mesa_log_stream_printf clif_output_printf
