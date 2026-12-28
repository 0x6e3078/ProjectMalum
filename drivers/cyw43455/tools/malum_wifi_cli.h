#pragma once
/* Pure CLI parsing, scan filtering/sorting, and secure-zero helpers for malum-wifi. */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum MalumScanFilter {
    kScanFilterAll = 0,
    kScanFilterSecure = 1,
    kScanFilterOpen = 2,
};

struct MalumJoinArgs {
    const char *ssid;
    const char *psk_arg;
    int stay;
};

static inline void malum_secure_zero(void *ptr, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--)
        *p++ = 0u;
}

static inline int malum_parse_join_args(int argc, char **argv, struct MalumJoinArgs *out) {
    if (!out || argc < 3 || !argv || !argv[2]) return -1;
    out->ssid = argv[2];
    out->psk_arg = NULL;
    out->stay = 0;
    for (int i = 3; i < argc; i++) {
        const char *arg = argv[i];
        if (!arg) return -1;
        if (strcmp(arg, "--stay") == 0) {
            out->stay = 1;
        } else if (arg[0] == '-' && arg[1] == '-') {
            return -1;
        } else if (out->psk_arg == NULL) {
            out->psk_arg = arg;
        } else {
            return -1;
        }
    }
    return 0;
}

static inline int malum_parse_scan_args(int argc, char **argv, enum MalumScanFilter *out_filter) {
    if (!out_filter || argc < 2 || !argv) return -1;
    *out_filter = kScanFilterAll;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!arg) return -1;
        if (strcmp(arg, "--secure") == 0) {
            if (*out_filter != kScanFilterAll) return -1;
            *out_filter = kScanFilterSecure;
        } else if (strcmp(arg, "--open") == 0) {
            if (*out_filter != kScanFilterAll) return -1;
            *out_filter = kScanFilterOpen;
        } else {
            return -1;
        }
    }
    return 0;
}

static inline int malum_scan_entry_matches(uint32_t security_flags, enum MalumScanFilter filter) {
    const int is_secure = (security_flags & 3u) != 0u;
    if (filter == kScanFilterSecure) return is_secure ? 1 : 0;
    if (filter == kScanFilterOpen) return is_secure ? 0 : 1;
    return 1;
}

static inline int malum_scan_rssi_cmp(int16_t a_rssi, int16_t b_rssi) {
    if (a_rssi > b_rssi) return -1;
    if (a_rssi < b_rssi) return 1;
    return 0;
}

static inline uint32_t malum_scan_buf_cap(uint32_t reported_count, uint32_t min_cap) {
    uint32_t cap = reported_count > min_cap ? reported_count : min_cap;
    if (cap > 4096u) cap = 4096u;
    return cap;
}

/* The group keys this association has installed, by key index. */
struct MalumGroupKeys {
    uint8_t key[4][16];
    uint8_t valid[4];
};

static inline int malum_group_key_in_use(const struct MalumGroupKeys *keys, int index,
                                         const uint8_t key[16]) {
    return index >= 0 && index < 4 && keys->valid[index] && memcmp(keys->key[index], key, 16) == 0;
}

static inline void malum_group_key_installed(struct MalumGroupKeys *keys, int index, const uint8_t key[16]) {
    if (index < 0 || index >= 4) return;
    memcpy(keys->key[index], key, 16);
    keys->valid[index] = 1;
}
