/*
 * Project Malum — malum-wifi
 *
 * Native macOS IOKit control utility for the Raspberry Pi 5 CYW43455 Wi-Fi
 * driver (`RavynPi5WiFi` / `RavynPi5WiFiUserClient` / BSD `en1`).
 *
 * Build on macOS ARM64:
 *   clang -O2 -Wall -Wextra -framework IOKit -framework CoreFoundation \
 *     malum-wifi.c -o malum-wifi
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    kSelGetInfo = 0,
    kSelLoadChunk = 1,
    kSelBootFirmware = 2,
    kSelIovar = 3,
    kSelScanStart = 4,
    kSelScanResults = 5,
    kSelJoin = 6,
    kSelLeave = 7,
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

static io_connect_t open_wifi_client(void) {
    CFMutableDictionaryRef match = IOServiceMatching("RavynPi5WiFi");
    if (!match) return IO_OBJECT_NULL;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "malum-wifi: RavynPi5WiFi IOKit service not found\n");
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
    printf("Counters:  tx=%u rx=%u events=%u scan_bsses=%u\n", info.tx_packets, info.rx_packets,
           info.rx_events, info.scan_count);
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

static int cmd_scan(io_connect_t conn) {
    kern_return_t kr = IOConnectCallMethod(conn, kSelScanStart, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: ScanStart failed (0x%x)\n", kr);
        return 1;
    }
    for (int i = 0; i < 40; i++) {
        usleep(150000);
        struct WifiInfoOut info;
        size_t sz = sizeof(info);
        if (IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &sz) ==
                KERN_SUCCESS &&
            !info.scan_active) {
            break;
        }
    }
    struct ScanEntryOut list[64];
    size_t out_sz = sizeof(list);
    uint64_t sc_out[2] = {0, 0};
    uint32_t sc_cnt = 2;
    kr = IOConnectCallMethod(conn, kSelScanResults, NULL, 0, NULL, 0, sc_out, &sc_cnt, list, &out_sz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: ScanResults failed (0x%x)\n", kr);
        return 1;
    }
    uint32_t n = (uint32_t)(out_sz / sizeof(struct ScanEntryOut));
    printf("%-19s  %3s  %5s  %-8s  %s\n", "BSSID", "CH", "RSSI", "SECURITY", "SSID");
    for (uint32_t i = 0; i < n; i++) {
        const struct ScanEntryOut *e = &list[i];
        const char *sec = (e->security_flags & 2u) ? "WPA2/3" : ((e->security_flags & 1u) ? "WEP" : "OPEN");
        printf("%02x:%02x:%02x:%02x:%02x:%02x  %3u  %4ddBm  %-8s  %s\n", e->bssid[0], e->bssid[1],
               e->bssid[2], e->bssid[3], e->bssid[4], e->bssid[5], e->channel, e->rssi_dbm, sec,
               e->ssid_len ? e->ssid : "<hidden>");
    }
    printf("Total networks discovered: %u\n", n);
    return 0;
}

static int cmd_join(io_connect_t conn, const char *ssid, const char *psk) {
    struct JoinReqIn req;
    memset(&req, 0, sizeof(req));
    req.ssid_len = (uint32_t)strlen(ssid);
    if (req.ssid_len == 0 || req.ssid_len > 32) {
        fprintf(stderr, "malum-wifi: invalid SSID length\n");
        return 1;
    }
    memcpy(req.ssid, ssid, req.ssid_len);
    if (psk && psk[0]) {
        req.psk_len = (uint32_t)strlen(psk);
        if (req.psk_len < 8 || req.psk_len > 64) {
            fprintf(stderr, "malum-wifi: WPA2 passphrase must be 8..64 chars\n");
            return 1;
        }
        memcpy(req.psk, psk, req.psk_len);
        req.security = 1;
    }
    req.timeout_ms = 10000;
    kern_return_t kr =
        IOConnectCallMethod(conn, kSelJoin, NULL, 0, &req, sizeof(req), NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum-wifi: Join failed (0x%x)\n", kr);
        return 1;
    }
    for (int i = 0; i < 40; i++) {
        usleep(250000);
        struct WifiInfoOut info;
        size_t sz = sizeof(info);
        if (IOConnectCallMethod(conn, kSelGetInfo, NULL, 0, NULL, 0, NULL, NULL, &info, &sz) ==
                KERN_SUCCESS &&
            info.link_up) {
            printf("Connected to \"%s\"!\n", ssid);
            return cmd_status(conn);
        }
    }
    printf("Association requested; current status:\n");
    return cmd_status(conn);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <status|load <fw_dir>|scan|join <ssid> [psk]|leave>\n", argv[0]);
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
        rc = cmd_scan(conn);
    } else if (strcmp(argv[1], "join") == 0 && argc >= 3) {
        rc = cmd_join(conn, argv[2], argc >= 4 ? argv[3] : NULL);
    } else if (strcmp(argv[1], "leave") == 0) {
        rc = (IOConnectCallMethod(conn, kSelLeave, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL) == KERN_SUCCESS)
                 ? 0
                 : 1;
    } else {
        fprintf(stderr, "Usage: %s <status|load <fw_dir>|scan|join <ssid> [psk]|leave>\n", argv[0]);
    }
    IOServiceClose(conn);
    return rc;
}
