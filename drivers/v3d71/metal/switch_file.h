// switch_file.h - the words in /private/tmp/malum_off and malum_on (diagnostic builds).
#ifndef MALUM_SWITCH_FILE_H
#define MALUM_SWITCH_FILE_H
#include <stdbool.h>
#include <stddef.h>

// How much of a file is read. All words together have to fit (tests/test_switch_words.py).
#define MALUM_SWITCH_BYTES 1024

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
#endif
