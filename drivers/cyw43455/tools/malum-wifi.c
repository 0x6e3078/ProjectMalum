/*
 * Project Malum — malum-wifi
 *
 * Native macOS IOKit control utility for the Raspberry Pi 5 CYW43455 Wi-Fi
 * driver (`MalumPi5WiFi` / `MalumPi5WiFiUserClient` / BSD `en1`).
 *
 * Build on macOS ARM64:
 *   clang -O2 -Wall -Wextra -framework IOKit -framework CoreFoundation \
 *     malum-wifi.c -o malum-wifi
 */

#include <CommonCrypto/CommonCrypto.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonSymmetricKeywrap.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <net/bpf.h>
#include <sys/resource.h>
#include <time.h>
#include <net/if.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include "malum_wifi_cli.h"

enum {
    kSelGetInfo = 0,
    kSelLoadChunk = 1,
    kSelBootFirmware = 2,
    kSelIovar = 3,
    kSelScanStart = 4,
    kSelScanResults = 5,
    kSelJoin = 6,
    kSelLeave = 7,
    kSelSetKey = 8,
    kSelAssocIes = 9,
};

struct __attribute__((packed)) WifiInfoOut {
    uint32_t chip_id;
    uint32_t chip_rev;
    uint32_t ram_base;
    uint32_t ram_size;
    uint32_t fw_booted;
    uint32_t link_up;
    int32_t rssi_dbm;
    uint32_t scan_count;
    uint32_t scan_active;
    uint32_t tx_packets;
    uint32_t rx_packets;
    uint32_t rx_events;
    uint8_t mac[6];
    uint8_t reserved[2];
    char ssid[36];
    uint32_t rx_errors;
    uint32_t scan_status;
    uint32_t psk_sup_status;
    uint32_t tx_credit_waits;
    uint32_t rx_drop_qfull;
    uint32_t rx_bad_hdr;
    uint32_t rx_read_fail;
    uint32_t rx_cycles;
    uint32_t rx_cap_hits;
    uint64_t rx_read_us;
    uint64_t rx_read_bytes;
    uint64_t rx_prof_start_us;
};

struct __attribute__((packed)) ScanEntryOut {
    uint8_t bssid[6];
    uint8_t channel;
    uint8_t ssid_len;
    int16_t rssi_dbm;
    uint16_t capability;
    uint32_t security_flags;
    char ssid[36];
};

struct __attribute__((packed)) JoinReqIn {
    uint32_t ssid_len;
    uint32_t psk_len;
    uint32_t security;
    uint32_t timeout_ms;
    char ssid[36];
    char psk[68];
};

struct __attribute__((packed)) KeyIn {
    uint32_t index;
    uint32_t len;
    uint32_t algo;
    uint32_t flags;
    uint8_t ea[6];
    uint8_t pad[2];
    uint8_t data[32];
};

static int cmd_status(io_connect_t conn);

static io_connect_t open_wifi_client(void) {
    CFMutableDictionaryRef match = IOServiceMatching("MalumPi5WiFi");
    if (!match) return IO_OBJECT_NULL;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "malum-wifi: MalumPi5WiFi IOKit service not found\n");
        return IO_OBJECT_NULL;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: IOServiceOpen failed (0x%x)\n", kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

static uint8_t *read_whole_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 2 * 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

/* Pack Broadcom NVRAM text file (key=val lines) into binary NVRAM image with
 * 4-byte aligned NUL-terminated entries + 4-byte (~nwords << 16 | nwords) footer. */
static uint8_t *pack_nvram_txt(const uint8_t *txt, size_t txt_len, size_t *out_len) {
    uint8_t *out = (uint8_t *)calloc(txt_len + 64, 1);
    if (!out) return NULL;
    size_t o = 0;
    size_t i = 0;
    while (i < txt_len) {
        while (i < txt_len && (txt[i] == ' ' || txt[i] == '\t' || txt[i] == '\r' || txt[i] == '\n'))
            i++;
        if (i >= txt_len) break;
        if (txt[i] == '#') {
            while (i < txt_len && txt[i] != '\n')
                i++;
            continue;
        }
        size_t line_start = i;
        while (i < txt_len && txt[i] != '\n' && txt[i] != '\r')
            i++;
        size_t line_end = i;
        /* Strip trailing comments/spaces */
        for (size_t k = line_start; k < line_end; k++) {
            if (txt[k] == '#') {
                line_end = k;
                break;
            }
        }
        while (line_end > line_start && (txt[line_end - 1] == ' ' || txt[line_end - 1] == '\t'))
            line_end--;
        if (line_end > line_start && memchr(txt + line_start, '=', line_end - line_start)) {
            memcpy(out + o, txt + line_start, line_end - line_start);
            o += (line_end - line_start);
            out[o++] = '\0';
        }
    }
    /* Double-NUL terminator, padded up to 4-byte boundary */
    out[o++] = '\0';
    while ((o & 3u) != 0u)
        out[o++] = '\0';
    uint32_t nwords = (uint32_t)(o / 4u);
    uint32_t token = ((~nwords & 0xFFFFu) << 16) | (nwords & 0xFFFFu);
    out[o + 0] = (uint8_t)(token & 0xFFu);
    out[o + 1] = (uint8_t)((token >> 8) & 0xFFu);
    out[o + 2] = (uint8_t)((token >> 16) & 0xFFu);
    out[o + 3] = (uint8_t)((token >> 24) & 0xFFu);
    o += 4;
    *out_len = o;
    return out;
}

static int upload_blob(io_connect_t conn, uint64_t kind, const uint8_t *data, size_t len) {
    const size_t kChunk = 2048;
    for (size_t off = 0; off < len; off += kChunk) {
        size_t take = (len - off > kChunk) ? kChunk : (len - off);
        uint64_t scalars[3] = {kind, (uint64_t)len, (uint64_t)off};
        kern_return_t kr =
            IOConnectCallMethod(conn, kSelLoadChunk, scalars, 3, data + off, take, NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "malum-wifi: upload kind=%llu @ %zu failed (0x%x)\n", (unsigned long long)kind,
                    off, kr);
            return -1;
        }
    }
    return 0;
}

static int cmd_status(io_connect_t conn) {
    struct WifiInfoOut info;
    size_t out_sz = sizeof(info);
    kern_return_t kr = IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &out_sz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: GetInfo failed (0x%x)\n", kr);
        return 1;
    }
    printf("Chip:      CYW%04x rev %u (TCM %u KiB @ 0x%x)\n", info.chip_id, info.chip_rev,
           info.ram_size / 1024u, info.ram_base);
    printf("Firmware:  %s\n", info.fw_booted ? "ONLINE" : "NOT LOADED");
    printf("MAC:       %02x:%02x:%02x:%02x:%02x:%02x\n", info.mac[0], info.mac[1], info.mac[2], info.mac[3],
           info.mac[4], info.mac[5]);
    printf("Link:      %s", info.link_up ? "UP" : "DOWN");
    if (info.ssid[0]) printf(" (SSID=\"%s\")", info.ssid);
    printf("\n");
    printf("Counters:  tx=%u rx=%u events=%u scan_bsses=%u rx_errors=%u tx_credit_waits=%u\n",
           info.tx_packets, info.rx_packets, info.rx_events, info.scan_count, info.rx_errors,
           info.tx_credit_waits);
    printf("RX errors: queue-full=%u bad-header=%u read-fail=%u\n", info.rx_drop_qfull, info.rx_bad_hdr,
           info.rx_read_fail);
    if (info.rx_cycles)
        printf(
            "RX worker: wakes=%u at-cap=%u (%.1f%%) sdio-read=%.3f s for %.1f MB (%.2f MB/s while reading)\n",
            info.rx_cycles, info.rx_cap_hits, 100.0 * info.rx_cap_hits / info.rx_cycles,
            info.rx_read_us / 1e6, info.rx_read_bytes / 1e6,
            info.rx_read_us ? (double)info.rx_read_bytes / (double)info.rx_read_us : 0.0);
    if (info.psk_sup_status != 0xFFFFFFFFu)
        printf("PSK_SUP:   status=%u%s\n", info.psk_sup_status,
               info.psk_sup_status == 6u ? " (handshake complete)" : "");
    return 0;
}

static int cmd_load(io_connect_t conn, const char *dir) {
    char p_bin[512], p_txt[512], p_clm[512];
    snprintf(p_bin, sizeof(p_bin), "%s/brcmfmac43455-sdio.bin", dir);
    snprintf(p_txt, sizeof(p_txt), "%s/brcmfmac43455-sdio.txt", dir);
    snprintf(p_clm, sizeof(p_clm), "%s/brcmfmac43455-sdio.clm_blob", dir);

    size_t fw_len = 0, txt_len = 0, nv_len = 0, clm_len = 0;
    uint8_t *fw = read_whole_file(p_bin, &fw_len);
    uint8_t *txt = read_whole_file(p_txt, &txt_len);
    uint8_t *clm = read_whole_file(p_clm, &clm_len);
    if (!fw || !txt) {
        fprintf(stderr, "malum-wifi: missing firmware/nvram in %s\n", dir);
        free(fw);
        free(txt);
        free(clm);
        return 1;
    }
    uint8_t *nv = pack_nvram_txt(txt, txt_len, &nv_len);
    free(txt);
    if (!nv) {
        free(fw);
        free(clm);
        return 1;
    }

    printf("Streaming FW (%zu B), packed NVRAM (%zu B), CLM (%zu B)...\n", fw_len, nv_len, clm ? clm_len : 0);
    int rc = 0;
    if (upload_blob(conn, 0, fw, fw_len) != 0 || upload_blob(conn, 1, nv, nv_len) != 0 ||
        (clm && upload_blob(conn, 2, clm, clm_len) != 0)) {
        rc = 1;
    }
    free(fw);
    free(nv);
    free(clm);
    if (rc != 0) return 1;

    kern_return_t kr = IOConnectCallMethod(conn, kSelBootFirmware, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: BootFirmware failed (0x%x)\n", kr);
        return 1;
    }
    printf("CYW43455 firmware booted & en1 attached!\n");
    return cmd_status(conn);
}

static int scan_entry_cmp(const void *a, const void *b) {
    const struct ScanEntryOut *ea = (const struct ScanEntryOut *)a;
    const struct ScanEntryOut *eb = (const struct ScanEntryOut *)b;
    return malum_scan_rssi_cmp(ea->rssi_dbm, eb->rssi_dbm);
}

static int cmd_scan(io_connect_t conn, enum MalumScanFilter filter) {
    kern_return_t kr = IOConnectCallMethod(conn, kSelScanStart, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: ScanStart failed (0x%x)\n", kr);
        return 1;
    }
    /* A full active 2.4 + 5 GHz scan takes several seconds; wait for the firmware's completion event. */
    struct WifiInfoOut info;
    memset(&info, 0, sizeof(info));
    int done = 0;
    for (int i = 0; i < 100 && !done; i++) {
        usleep(200000);
        size_t sz = sizeof(info);
        if (IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &sz) ==
                KERN_SUCCESS &&
            !info.scan_active) {
            done = 1;
        }
    }
    if (done)
        printf("Scan complete (status=%u)\n", info.scan_status);
    else
        printf("Scan still running after 20 s; partial results\n");

    uint32_t cap = malum_scan_buf_cap(info.scan_count, 64u);
    struct ScanEntryOut *list = (struct ScanEntryOut *)calloc(cap, sizeof(struct ScanEntryOut));
    if (!list) {
        fprintf(stderr, "malum-wifi: out of memory allocating scan list\n");
        return 1;
    }
    size_t out_sz = (size_t)cap * sizeof(struct ScanEntryOut);
    uint64_t sc_out[2] = {0, 0};
    uint32_t sc_cnt = 2;
    kr = IOConnectCallMethod(conn, kSelScanResults, NULL, 0, NULL, 0, sc_out, &sc_cnt, list, &out_sz);
    if (kr != KERN_SUCCESS) {
        free(list);
        fprintf(stderr, "malum-wifi: ScanResults failed (0x%x)\n", kr);
        return 1;
    }
    if (sc_out[0] > cap && cap < 4096u) {
        uint32_t bigger = malum_scan_buf_cap((uint32_t)sc_out[0], cap);
        struct ScanEntryOut *grown = (struct ScanEntryOut *)calloc(bigger, sizeof(struct ScanEntryOut));
        if (grown) {
            free(list);
            list = grown;
            cap = bigger;
            out_sz = (size_t)cap * sizeof(struct ScanEntryOut);
            sc_cnt = 2;
            kr = IOConnectCallMethod(conn, kSelScanResults, NULL, 0, NULL, 0, sc_out, &sc_cnt, list, &out_sz);
            if (kr != KERN_SUCCESS) {
                free(list);
                fprintf(stderr, "malum-wifi: ScanResults failed (0x%x)\n", kr);
                return 1;
            }
        }
    }
    uint32_t n = (uint32_t)(out_sz / sizeof(struct ScanEntryOut));
    if (n > 1u) qsort(list, n, sizeof(struct ScanEntryOut), scan_entry_cmp);
    printf("%-19s  %3s  %5s  %-8s  %s\n", "BSSID", "CH", "RSSI", "SECURITY", "SSID");
    uint32_t shown = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct ScanEntryOut *e = &list[i];
        if (!malum_scan_entry_matches(e->security_flags, filter)) continue;
        const char *sec = (e->security_flags & 2u) ? "WPA2/3" : ((e->security_flags & 1u) ? "WEP" : "OPEN");
        printf("%02x:%02x:%02x:%02x:%02x:%02x  %3u  %4ddBm  %-8s  %s\n", e->bssid[0], e->bssid[1],
               e->bssid[2], e->bssid[3], e->bssid[4], e->bssid[5], e->channel, e->rssi_dbm, sec,
               e->ssid_len ? e->ssid : "<hidden>");
        shown++;
    }
    if (filter == kScanFilterAll)
        printf("Total networks discovered: %u\n", n);
    else
        printf("Networks shown: %u (of %u discovered)\n", shown, n);
    free(list);
    return 0;
}

/* ---- WPA2-PSK (CCMP) host supplicant --------------------------------------------------------
 * The Pi's CYW43455 firmware has no in-dongle supplicant, so the 4-way handshake runs here, as
 * wpa_supplicant does on Linux: EAPOL frames come and go through BPF on en1, the derived keys are
 * installed with kSelSetKey. With --stay, stay_resident() handles GTK group rekeys, AP-initiated
 * PTK rekeys, and link-loss rejoin. */

/* RSN IE the kernel puts in the association request (wifi_bcm43455.cpp kRsnIePskCcmp). */
static const uint8_t kRsnIe[22] = {0x30, 0x14, 0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04, 0x01, 0x00, 0x00,
                                   0x0F, 0xAC, 0x04, 0x01, 0x00, 0x00, 0x0F, 0xAC, 0x02, 0x00, 0x00};

enum {
    kKiVersionMask = 0x0007, /* 2 = HMAC-SHA1 MIC + AES key wrap */
    kKiPairwise = 0x0008,
    kKiInstall = 0x0040,
    kKiAck = 0x0080,
    kKiMic = 0x0100,
    kKiSecure = 0x0200,
    kKiEncKeyData = 0x1000,
};

/* Offsets inside an EAPOL-Key frame, counted from the 802.1X header (version byte). */
enum {
    kEkInfo = 5,
    kEkReplay = 9,
    kEkNonce = 17,
    kEkMic = 81,
    kEkDataLen = 97,
    kEkData = 99,
};

static int bpf_open_en1(void) {
    char dev[32];
    int fd = -1;
    for (int i = 0; i < 64 && fd < 0; i++) {
        snprintf(dev, sizeof(dev), "/dev/bpf%d", i);
        fd = open(dev, O_RDWR);
    }
    if (fd < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, "en1", sizeof(ifr.ifr_name));
    u_int one = 1;
    if (ioctl(fd, BIOCSETIF, &ifr) < 0 || ioctl(fd, BIOCIMMEDIATE, &one) < 0 ||
        ioctl(fd, BIOCSHDRCMPLT, &one) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Wait for an EAPOL-Key frame from the AP; returns its length (802.1X header onward), 0 on timeout. */
static size_t bpf_wait_eapol(int fd, uint8_t *bpfbuf, size_t bufsz, uint8_t *out, size_t outsz, uint8_t aa[6],
                             int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 100) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 100) <= 0) continue;
        ssize_t n = read(fd, bpfbuf, bufsz);
        size_t got = 0;
        for (ssize_t off = 0; off < n;) {
            const struct bpf_hdr *bh = (const struct bpf_hdr *)(bpfbuf + off);
            const uint8_t *pkt = bpfbuf + off + bh->bh_hdrlen;
            const size_t cap = bh->bh_caplen;
            off += BPF_WORDALIGN(bh->bh_hdrlen + bh->bh_caplen);
            if (cap < 14 + kEkData || pkt[12] != 0x88 || pkt[13] != 0x8E || pkt[15] != 3) continue;
            size_t len = 4u + (size_t)((pkt[16] << 8) | pkt[17]); /* 802.1X body length, no padding */
            if (len > cap - 14 || len > outsz) continue;
            memcpy(out, pkt + 14, len);
            memcpy(aa, pkt + 6, 6);
            got = len;
        }
        if (got) return got;
    }
    return 0;
}

static int bpf_send_eapol(int fd, const uint8_t aa[6], const uint8_t spa[6], const uint8_t *eapol,
                          size_t len) {
    uint8_t frame[14 + 256];
    if (len > 256) return -1;
    memcpy(frame, aa, 6);
    memcpy(frame + 6, spa, 6);
    frame[12] = 0x88;
    frame[13] = 0x8E;
    memcpy(frame + 14, eapol, len);
    return write(fd, frame, 14 + len) == (ssize_t)(14 + len) ? 0 : -1;
}

/* IEEE 802.11 PRF-384 (HMAC-SHA1) for "Pairwise key expansion". */
static void prf384(const uint8_t pmk[32], const uint8_t *data, size_t dlen, uint8_t out[48]) {
    static const char label[] = "Pairwise key expansion";
    uint8_t buf[sizeof(label) + 100 + 1];
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    memcpy(buf, label, sizeof(label)); /* includes the 0x00 separator */
    memcpy(buf + sizeof(label), data, dlen);
    for (int i = 0, pos = 0; pos < 48; i++) {
        buf[sizeof(label) + dlen] = (uint8_t)i;
        CCHmac(kCCHmacAlgSHA1, pmk, 32, buf, sizeof(label) + dlen + 1, digest);
        int take = (48 - pos) < CC_SHA1_DIGEST_LENGTH ? (48 - pos) : CC_SHA1_DIGEST_LENGTH;
        memcpy(out + pos, digest, take);
        pos += take;
    }
}

static void eapol_mic(const uint8_t kck[16], uint8_t *eapol, size_t len) {
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    memset(eapol + kEkMic, 0, 16);
    CCHmac(kCCHmacAlgSHA1, kck, 16, eapol, len, digest);
    memcpy(eapol + kEkMic, digest, 16);
}

static int eapol_mic_ok(const uint8_t kck[16], const uint8_t *eapol, size_t len) {
    uint8_t copy[512];
    if (len > sizeof(copy)) return 0;
    memcpy(copy, eapol, len);
    eapol_mic(kck, copy, len);
    return memcmp(copy + kEkMic, eapol + kEkMic, 16) == 0;
}

/* Build message 2 or 4 (version/replay copied from the AP's frame). */
static size_t eapol_build(uint8_t *out, const uint8_t *from_ap, uint16_t info, const uint8_t *nonce,
                          const uint8_t *kd, uint16_t kdlen) {
    const size_t body = 95 + kdlen;
    memset(out, 0, 4 + body);
    out[0] = from_ap[0]; /* 802.1X version as the AP used */
    out[1] = 3;          /* EAPOL-Key */
    out[2] = (uint8_t)(body >> 8);
    out[3] = (uint8_t)body;
    out[4] = 2; /* RSN key descriptor */
    out[kEkInfo] = (uint8_t)(info >> 8);
    out[kEkInfo + 1] = (uint8_t)info;
    memcpy(out + kEkReplay, from_ap + kEkReplay, 8);
    if (nonce) memcpy(out + kEkNonce, nonce, 32);
    out[kEkDataLen] = (uint8_t)(kdlen >> 8);
    out[kEkDataLen + 1] = (uint8_t)kdlen;
    if (kdlen) memcpy(out + kEkData, kd, kdlen);
    return 4 + body;
}

static int install_key(io_connect_t conn, uint32_t index, const uint8_t *key, const uint8_t ea[6],
                       int pairwise) {
    struct KeyIn k;
    memset(&k, 0, sizeof(k));
    k.index = index;
    k.len = 16;
    k.algo = 4; /* CRYPTO_ALGO_AES_CCM */
    k.flags = pairwise ? 2u : 0u;
    if (ea) memcpy(k.ea, ea, 6);
    memcpy(k.data, key, 16);
    kern_return_t kr = IOConnectCallMethod(conn, kSelSetKey, NULL, 0, &k, sizeof(k), NULL, NULL, NULL, NULL);
    memset(&k, 0, sizeof(k));
    return kr == KERN_SUCCESS ? 0 : -1;
}

static uint8_t g_rsn_ie[64];
static size_t g_rsn_ie_len;
static struct MalumGroupKeys g_group_keys; /* what this association has installed */

/* A group key already in use is not installed again: that would restart its replay counter. */
static int install_group_key(io_connect_t conn, int index, const uint8_t key[16]) {
    if (malum_group_key_in_use(&g_group_keys, index, key)) return 0;
    const int rc = install_key(conn, (uint32_t)index, key, NULL, 0);
    if (rc == 0) malum_group_key_installed(&g_group_keys, index, key);
    return rc;
}

static int is_msg1(uint16_t info) {
    return (info & (kKiPairwise | kKiAck | kKiMic)) == (kKiPairwise | kKiAck);
}

/* Derive the PTK from message 1 and answer it with message 2 (same SNonce for every retransmission). */
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int answer_msg1(int bpf, const uint8_t pmk[32], const uint8_t *m1, const uint8_t aa[6],
                       const uint8_t spa[6], const uint8_t snonce[32], uint8_t ptk[48]) {
    uint8_t data[6 + 6 + 32 + 32], tx[256];
    const int a_lt = memcmp(aa, spa, 6) < 0;
    memcpy(data, a_lt ? aa : spa, 6);
    memcpy(data + 6, a_lt ? spa : aa, 6);
    const int n_lt = memcmp(m1 + kEkNonce, snonce, 32) < 0;
    memcpy(data + 12, n_lt ? m1 + kEkNonce : snonce, 32);
    memcpy(data + 44, n_lt ? snonce : m1 + kEkNonce, 32);
    prf384(pmk, data, sizeof(data), ptk); /* KCK = ptk[0..15], KEK = [16..31], TK = [32..47] */
    /* Message 2: SNonce + our RSN IE, MIC'd with the KCK; echoes message 1's replay counter */
    const uint8_t *ie = g_rsn_ie_len ? g_rsn_ie : kRsnIe;
    const uint16_t ie_len = (uint16_t)(g_rsn_ie_len ? g_rsn_ie_len : sizeof(kRsnIe));
    size_t tl = eapol_build(tx, m1, (uint16_t)(2 | kKiPairwise | kKiMic), snonce, ie, ie_len);
    eapol_mic(ptk, tx, tl);
    return bpf_send_eapol(bpf, aa, spa, tx, tl);
}

/* Unwrap EAPOL-Key data with the KEK and pull out the CCMP GTK KDE (dd len 00-0f-ac 01 keyid rsvd gtk).
 * Returns the GTK length (16 for CCMP) or 0. */
static int unwrap_gtk(const uint8_t ptk[48], const uint8_t *m, size_t n, uint8_t gtk[32], int *gtk_idx) {
    const uint16_t info = (uint16_t)((m[kEkInfo] << 8) | m[kEkInfo + 1]);
    const size_t kdlen = (size_t)((m[kEkDataLen] << 8) | m[kEkDataLen + 1]);
    uint8_t plain[256];
    size_t plen = sizeof(plain);
    int gtk_len = 0;
    if (!(info & kKiEncKeyData) || kdlen < 24 || kdlen > 256 || kEkData + kdlen > n ||
        CCSymmetricKeyUnwrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, ptk + 16, 16, m + kEkData, kdlen,
                             plain, &plen) != kCCSuccess)
        return 0;
    for (size_t p = 0; p + 2 <= plen;) {
        const uint8_t id = plain[p], l = plain[p + 1];
        if (p + 2 + l > plen) break;
        if (id == 0xDD && l >= 6 + 16 && plain[p + 2] == 0x00 && plain[p + 3] == 0x0F &&
            plain[p + 4] == 0xAC && plain[p + 5] == 0x01) {
            *gtk_idx = plain[p + 6] & 3;
            gtk_len = l - 6;
            if (gtk_len > 32) gtk_len = 32;
            memcpy(gtk, plain + p + 8, (size_t)gtk_len);
        }
        p += 2u + l;
    }
    memset(plain, 0, sizeof(plain));
    return gtk_len;
}

static uint64_t replay_of(const uint8_t *m) {
    uint64_t r = 0;
    for (int i = 0; i < 8; i++)
        r = (r << 8) | m[kEkReplay + i];
    return r;
}

/* Run the 4-way handshake. m1_in (optional) is an already-received message 1 (AP-initiated PTK rekey).
 * On success the PTK is copied to ptk_out (the resident loop needs the KCK/KEK for group rekeys). */
static int wpa2_handshake(io_connect_t conn, int bpf, const uint8_t pmk_in[32], const uint8_t spa[6],
                          const uint8_t *m1_in, size_t m1_len, const uint8_t aa_in[6], uint8_t ptk_out[48]) {
    uint8_t pmk[32], ptk[48], snonce[32], m[512], tx[256], aa[6];
    static uint8_t bpfbuf[65536];
    u_int blen = 0;
    if (ioctl(bpf, BIOCGBLEN, &blen) < 0 || blen > sizeof(bpfbuf)) blen = sizeof(bpfbuf);
    memcpy(pmk, pmk_in, sizeof(pmk));
    arc4random_buf(snonce, sizeof(snonce));
    int rc = -1;
    static uint8_t m2buf[512];
    uint8_t aa2[6];

    /* Message 1: ANonce from the AP */
    size_t n = 0;
    if (m1_in && m1_len <= sizeof(m)) {
        memcpy(m, m1_in, m1_len);
        memcpy(aa, aa_in, 6);
        n = m1_len;
    } else {
        n = bpf_wait_eapol(bpf, bpfbuf, blen, m, sizeof(m), aa, 12000);
    }
    uint16_t info = n ? (uint16_t)((m[kEkInfo] << 8) | m[kEkInfo + 1]) : 0;
    if (!n || !is_msg1(info)) {
        fprintf(stderr, "wpa2: no message 1 from the AP (got %zu bytes, info=0x%04x)\n", n, info);
        goto out;
    }
    /* If we were slow, the AP has retransmitted: answer the newest message 1 (its replay counter). */
    for (size_t n2; (n2 = bpf_wait_eapol(bpf, bpfbuf, blen, m2buf, sizeof(m2buf), aa2, 1)) != 0;) {
        if (is_msg1((uint16_t)((m2buf[kEkInfo] << 8) | m2buf[kEkInfo + 1]))) {
            memcpy(m, m2buf, n2);
            memcpy(aa, aa2, 6);
            n = n2;
        }
    }
    const double t_m1 = now_ms();
    printf("WPA2: message 1 from %02x:%02x:%02x:%02x:%02x:%02x\n", aa[0], aa[1], aa[2], aa[3], aa[4], aa[5]);
    printf("WPA2: M1 info=0x%04x replay=%02x%02x%02x%02x%02x%02x%02x%02x len=%zu\n", info, m[kEkReplay],
           m[kEkReplay + 1], m[kEkReplay + 2], m[kEkReplay + 3], m[kEkReplay + 4], m[kEkReplay + 5],
           m[kEkReplay + 6], m[kEkReplay + 7], n);
    if (g_rsn_ie_len) {
        /* Same network, same firmware settings: its RSN IE does not change, and a firmware ioctl here holds the
         * driver's bus lock while the AP's retransmit clock runs. */
        printf("WPA2: M2 RSN IE: firmware's, cached (%zu B)\n", g_rsn_ie_len);
    } else {
        /* The IEs the firmware really put in the association request: our M2 RSN IE must match its RSN IE */
        uint8_t ies[4 + 512];
        size_t isz = sizeof(ies);
        if (IOConnectCallMethod(conn, kSelAssocIes, NULL, 0, NULL, 0, NULL, NULL, ies, &isz) ==
            KERN_SUCCESS) {
            const uint32_t il = (uint32_t)ies[0] | ((uint32_t)ies[1] << 8);
            printf("WPA2: assoc req IEs (%u B):", il);
            for (uint32_t i = 0; i < il && i < 512; i++)
                printf(" %02x", ies[4 + i]);
            printf("\n");
            g_rsn_ie_len = 0;
            for (uint32_t p = 0; p + 2 <= il && p + 2 <= 512;) {
                const uint32_t el = ies[4 + p + 1];
                if (p + 2 + el > il || p + 2 + el > 512) break;
                if (ies[4 + p] == 0x30 && 2 + el <= sizeof(g_rsn_ie)) {
                    memcpy(g_rsn_ie, ies + 4 + p, 2 + el);
                    g_rsn_ie_len = 2 + el;
                }
                p += 2 + el;
            }
            printf("WPA2: M2 RSN IE: %s (%zu B)\n", g_rsn_ie_len ? "firmware's" : "built-in",
                   g_rsn_ie_len ? g_rsn_ie_len : sizeof(kRsnIe));
        } else {
            printf("WPA2: assoc_req_ies unavailable\n");
        }
        printf("WPA2: assoc IEs read %.1f ms after message 1\n", now_ms() - t_m1);
    }
    if (answer_msg1(bpf, pmk, m, aa, spa, snonce, ptk) != 0) {
        fprintf(stderr, "wpa2: sending message 2 failed\n");
        goto out;
    }
    printf("WPA2: message 2 sent %.1f ms after message 1\n", now_ms() - t_m1);

    /* Message 3: install + encrypted key data carrying the GTK */
    for (;;) {
        n = bpf_wait_eapol(bpf, bpfbuf, blen, m, sizeof(m), aa, 8000);
        if (!n) {
            fprintf(stderr, "wpa2: no message 3 (wrong passphrase?)\n");
            goto out;
        }
        info = (uint16_t)((m[kEkInfo] << 8) | m[kEkInfo + 1]);
        if ((info & (kKiPairwise | kKiAck | kKiMic | kKiInstall)) ==
            (kKiPairwise | kKiAck | kKiMic | kKiInstall))
            break;
        if (is_msg1(info)) { /* retransmitted message 1: answer it again (wpa_supplicant does too) */
            printf("WPA2: message 1 retransmitted, answering again\n");
            (void)answer_msg1(bpf, pmk, m, aa, spa, snonce, ptk);
        }
    }
    if (!eapol_mic_ok(ptk, m, n)) {
        fprintf(stderr, "wpa2: message 3 MIC mismatch (wrong passphrase)\n");
        goto out;
    }
    uint8_t gtk[32];
    int gtk_idx = 0;
    const int gtk_len = unwrap_gtk(ptk, m, n, gtk, &gtk_idx);
    if (gtk_len != 16) {
        fprintf(stderr, "wpa2: no CCMP GTK in message 3 (len %d)\n", gtk_len);
        goto out;
    }

    /* Message 4, then install keys (M4 must leave unencrypted) */
    size_t tl = eapol_build(tx, m, (uint16_t)(2 | kKiPairwise | kKiMic | kKiSecure), NULL, NULL, 0);
    eapol_mic(ptk, tx, tl);
    if (bpf_send_eapol(bpf, aa, spa, tx, tl) != 0) {
        fprintf(stderr, "wpa2: sending message 4 failed\n");
        goto out;
    }
    usleep(100000);
    if (install_key(conn, 0, ptk + 32, aa, 1) != 0 || install_group_key(conn, gtk_idx, gtk) != 0) {
        fprintf(stderr, "wpa2: key install failed\n");
        goto out;
    }
    printf("WPA2: 4-way handshake complete, PTK + GTK (index %d) installed\n", gtk_idx);
    if (ptk_out) memcpy(ptk_out, ptk, 48);
    rc = 0;
out:
    memset(pmk, 0, sizeof(pmk));
    memset(ptk, 0, sizeof(ptk));
    memset(gtk, 0, sizeof(gtk));
    return rc;
}

/* Associate and (for WPA2) run the 4-way handshake, up to 3 attempts. */
static int associate(io_connect_t conn, const struct JoinReqIn *req, int bpf, const uint8_t pmk[32],
                     const uint8_t spa[6], uint8_t ptk[48]) {
    int rc = 1;
    for (int attempt = 1; attempt <= 3 && rc != 0; attempt++) {
        malum_secure_zero(&g_group_keys, sizeof(g_group_keys)); /* a new association has no keys */
        kern_return_t kr =
            IOConnectCallMethod(conn, kSelJoin, NULL, 0, req, sizeof(*req), NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "malum-wifi: Join failed (0x%x)\n", kr);
            return 1;
        }
        printf("Join attempt %d: association requested\n", attempt);
        rc = req->security ? (wpa2_handshake(conn, bpf, pmk, spa, NULL, 0, NULL, ptk) == 0 ? 0 : 1) : 0;
        if (rc != 0) usleep(500000);
    }
    return rc;
}

static int link_is_up(io_connect_t conn) {
    struct WifiInfoOut info;
    size_t sz = sizeof(info);
    return IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &sz) == KERN_SUCCESS &&
           info.link_up;
}

/* Stay resident after joining: answer group-key rekeys (group message 1 -> install GTK, send message 2),
 * redo the 4-way handshake on an AP-initiated PTK rekey, and re-join when the link drops. */
static void stay_resident(io_connect_t conn, const struct JoinReqIn *req, int bpf, const uint8_t pmk[32],
                          const uint8_t spa[6], uint8_t ptk[48]) {
    static uint8_t bpfbuf[65536];
    u_int blen = 0;
    if (ioctl(bpf, BIOCGBLEN, &blen) < 0 || blen > sizeof(bpfbuf)) blen = sizeof(bpfbuf);
    uint8_t m[512], tx[256], aa[6];
    uint64_t last_replay = 0;
    int down_checks = 0;
    printf("resident: watching for rekeys and link loss\n");
    for (;;) {
        const size_t n = req->security ? bpf_wait_eapol(bpf, bpfbuf, blen, m, sizeof(m), aa, 2000) : 0;
        if (!req->security) sleep(2);
        if (n) {
            const uint16_t info = (uint16_t)((m[kEkInfo] << 8) | m[kEkInfo + 1]);
            const uint64_t replay = replay_of(m);
            if (is_msg1(info)) {
                printf("resident: AP started a PTK rekey\n");
                if (wpa2_handshake(conn, bpf, pmk, spa, m, n, aa, ptk) != 0)
                    printf("resident: PTK rekey failed\n");
                last_replay = 0;
            } else if (!(info & kKiPairwise) &&
                       (info & (kKiAck | kKiMic | kKiSecure)) == (kKiAck | kKiMic | kKiSecure)) {
                uint8_t gtk[32];
                int idx = 0;
                if (replay <= last_replay) {
                    printf("resident: stale group message (replay %llu)\n", (unsigned long long)replay);
                } else if (!eapol_mic_ok(ptk, m, n)) {
                    printf("resident: group message MIC mismatch\n");
                } else if (unwrap_gtk(ptk, m, n, gtk, &idx) != 16) {
                    printf("resident: no CCMP GTK in group message\n");
                } else {
                    last_replay = replay;
                    const double t_g = now_ms();
                    const size_t tl = eapol_build(tx, m, (uint16_t)(2 | kKiMic | kKiSecure), NULL, NULL, 0);
                    eapol_mic(ptk, tx, tl);
                    const int sent = bpf_send_eapol(bpf, aa, spa, tx, tl);
                    const int inst = install_group_key(conn, idx, gtk);
                    printf("resident: group rekey -> GTK index %d (msg2 %s, install %s, %.1f ms)\n", idx,
                           sent ? "FAILED" : "sent", inst ? "FAILED" : "ok", now_ms() - t_g);
                }
                memset(gtk, 0, sizeof(gtk));
            }
        }
        if (link_is_up(conn)) {
            down_checks = 0;
            continue;
        }
        if (++down_checks < 3) continue; /* ~6 s of link down before re-joining */
        printf("resident: link lost, re-joining\n");
        down_checks = 0;
        if (associate(conn, req, bpf, pmk, spa, ptk) != 0) {
            printf("resident: re-join failed, retrying in 10 s\n");
            sleep(10);
        }
        last_replay = 0;
    }
}

static int cmd_join(io_connect_t conn, const char *ssid, const char *psk, int stay) {
    int rc = 1;
    int bpf = -1;
    char pskbuf[80];
    uint8_t pmk[32] = {0};
    uint8_t ptk[48] = {0};
    struct JoinReqIn req;
    memset(&req, 0, sizeof(req));
    memset(pskbuf, 0, sizeof(pskbuf));

    req.ssid_len = (uint32_t)strlen(ssid);
    if (req.ssid_len == 0 || req.ssid_len > 32) {
        fprintf(stderr, "malum-wifi: invalid SSID length\n");
        goto out;
    }
    memcpy(req.ssid, ssid, req.ssid_len);
    if (psk && strcmp(psk, "-") == 0) { /* -: read passphrase from stdin (keeps it out of argv) */
        if (!fgets(pskbuf, sizeof(pskbuf), stdin)) {
            fprintf(stderr, "malum-wifi: cannot read passphrase from stdin\n");
            goto out;
        }
        pskbuf[strcspn(pskbuf, "\r\n")] = '\0';
        psk = pskbuf;
    } else if (psk && psk[0] == '@') { /* @file: read passphrase from a file (keeps it out of argv) */
        FILE *fp = fopen(psk + 1, "r");
        if (!fp || !fgets(pskbuf, sizeof(pskbuf), fp)) {
            fprintf(stderr, "malum-wifi: cannot read passphrase file\n");
            if (fp) fclose(fp);
            goto out;
        }
        fclose(fp);
        pskbuf[strcspn(pskbuf, "\r\n")] = '\0';
        psk = pskbuf;
    }
    if (psk && psk[0]) {
        size_t pl = strlen(psk);
        if (pl < 8 || pl > 63) {
            fprintf(stderr, "malum-wifi: WPA2 passphrase must be 8..63 chars\n");
            goto out;
        }
        req.psk_len = (uint32_t)pl; /* the kernel no longer uses it; kept for the ABI */
        req.security = 1;
    }
    req.timeout_ms = 10000;

    struct WifiInfoOut info;
    size_t sz = sizeof(info);
    if (IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &sz) != KERN_SUCCESS)
        goto out;
    uint8_t spa[6];
    memcpy(spa, info.mac, 6);

    (void)setpriority(PRIO_PROCESS, 0, -20);
    /* PMK before associating: message 1 arrives right after association and the AP gives up quickly */
    if (req.security && CCKeyDerivationPBKDF(kCCPBKDF2, psk, strlen(psk), (const uint8_t *)ssid, strlen(ssid),
                                             kCCPRFHmacAlgSHA1, 4096, pmk, sizeof(pmk)) != kCCSuccess) {
        fprintf(stderr, "wpa2: PBKDF2 failed\n");
        goto out;
    }
    /* Passphrase is no longer needed once PMK is derived. */
    malum_secure_zero(pskbuf, sizeof(pskbuf));
    if (req.security) {
        bpf = bpf_open_en1(); /* before associating: message 1 follows association immediately */
        if (bpf < 0) {
            fprintf(stderr, "malum-wifi: cannot open BPF on en1\n");
            goto out;
        }
    }
    rc = associate(conn, &req, bpf, pmk, spa, ptk);
    if (rc == 0 && stay) {
        printf("Connected to \"%s\"\n", ssid);
        cmd_status(conn);
        stay_resident(conn, &req, bpf, pmk, spa, ptk); /* does not return */
    }
    if (rc == 0) {
        for (int i = 0; i < 40; i++) { /* LINK event */
            usleep(250000);
            sz = sizeof(info);
            if (IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &sz) ==
                    KERN_SUCCESS &&
                info.link_up)
                break;
        }
        printf("Connected to \"%s\"\n", ssid);
    }
    cmd_status(conn);
out:
    if (bpf >= 0) close(bpf);
    malum_secure_zero(pskbuf, sizeof(pskbuf));
    malum_secure_zero(pmk, sizeof(pmk));
    malum_secure_zero(ptk, sizeof(ptk));
    return rc;
}

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "Usage: %s <status|load <fw_dir>|scan [--secure|--open]|join <ssid> [psk|@file|-] [--stay]|leave>\n",
        prog);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0); /* progress must reach a log file even if we hang */
    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }
    io_connect_t conn = open_wifi_client();
    if (conn == IO_OBJECT_NULL) return 1;

    int rc = 2;
    if (strcmp(argv[1], "status") == 0) {
        rc = cmd_status(conn);
    } else if (strcmp(argv[1], "load") == 0 && argc >= 3) {
        rc = cmd_load(conn, argv[2]);
    } else if (strcmp(argv[1], "scan") == 0) {
        enum MalumScanFilter filter = kScanFilterAll;
        if (malum_parse_scan_args(argc, argv, &filter) != 0) {
            print_usage(argv[0]);
            rc = 2;
        } else {
            rc = cmd_scan(conn, filter);
        }
    } else if (strcmp(argv[1], "join") == 0) {
        struct MalumJoinArgs jargs;
        if (malum_parse_join_args(argc, argv, &jargs) != 0) {
            print_usage(argv[0]);
            rc = 2;
        } else {
            rc = cmd_join(conn, jargs.ssid, jargs.psk_arg, jargs.stay);
        }
    } else if (strcmp(argv[1], "leave") == 0) {
        rc = (IOConnectCallMethod(conn, kSelLeave, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL) == KERN_SUCCESS)
                 ? 0
                 : 1;
    } else {
        print_usage(argv[0]);
    }
    IOServiceClose(conn);
    return rc;
}
