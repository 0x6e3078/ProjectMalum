"""Host unit tests for malum-wifi CLI parsing, scan filtering/sorting, and secure scrub."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "drivers/cyw43455/tools"

DRIVER_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "malum_wifi_cli.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

static int test_join_args(void) {
    struct MalumJoinArgs a;
    char *v1[] = {"malum-wifi", "join", "MyNet"};
    CHECK(malum_parse_join_args(3, v1, &a) == 0);
    CHECK(strcmp(a.ssid, "MyNet") == 0 && a.psk_arg == NULL && a.stay == 0);

    char *v2[] = {"malum-wifi", "join", "MyNet", "--stay"};
    CHECK(malum_parse_join_args(4, v2, &a) == 0);
    CHECK(strcmp(a.ssid, "MyNet") == 0 && a.psk_arg == NULL && a.stay == 1);

    char *v3[] = {"malum-wifi", "join", "MyNet", "secretpass", "--stay"};
    CHECK(malum_parse_join_args(5, v3, &a) == 0);
    CHECK(strcmp(a.ssid, "MyNet") == 0 && strcmp(a.psk_arg, "secretpass") == 0 && a.stay == 1);

    char *v4[] = {"malum-wifi", "join", "MyNet", "--stay", "secretpass"};
    CHECK(malum_parse_join_args(5, v4, &a) == 0);
    CHECK(strcmp(a.ssid, "MyNet") == 0 && strcmp(a.psk_arg, "secretpass") == 0 && a.stay == 1);

    char *v5[] = {"malum-wifi", "join", "MyNet", "--stay", "-"};
    CHECK(malum_parse_join_args(5, v5, &a) == 0);
    CHECK(strcmp(a.ssid, "MyNet") == 0 && strcmp(a.psk_arg, "-") == 0 && a.stay == 1);

    char *v6[] = {"malum-wifi", "join", "MyNet", "p1", "p2"};
    CHECK(malum_parse_join_args(5, v6, &a) != 0);

    char *v7[] = {"malum-wifi", "join", "MyNet", "--unknown"};
    CHECK(malum_parse_join_args(4, v7, &a) != 0);

    char *v8[] = {"malum-wifi", "join"};
    CHECK(malum_parse_join_args(2, v8, &a) != 0);
    return 0;
}

static int test_scan_args_and_filter(void) {
    enum MalumScanFilter f;
    char *s1[] = {"malum-wifi", "scan"};
    CHECK(malum_parse_scan_args(2, s1, &f) == 0 && f == kScanFilterAll);

    char *s2[] = {"malum-wifi", "scan", "--secure"};
    CHECK(malum_parse_scan_args(3, s2, &f) == 0 && f == kScanFilterSecure);

    char *s3[] = {"malum-wifi", "scan", "--open"};
    CHECK(malum_parse_scan_args(3, s3, &f) == 0 && f == kScanFilterOpen);

    char *s4[] = {"malum-wifi", "scan", "--secure", "--open"};
    CHECK(malum_parse_scan_args(4, s4, &f) != 0);

    char *s5[] = {"malum-wifi", "scan", "--bogus"};
    CHECK(malum_parse_scan_args(3, s5, &f) != 0);

    CHECK(malum_scan_entry_matches(0u, kScanFilterAll) == 1);
    CHECK(malum_scan_entry_matches(2u, kScanFilterAll) == 1);
    CHECK(malum_scan_entry_matches(0u, kScanFilterOpen) == 1);
    CHECK(malum_scan_entry_matches(1u, kScanFilterOpen) == 0);
    CHECK(malum_scan_entry_matches(2u, kScanFilterOpen) == 0);
    CHECK(malum_scan_entry_matches(0u, kScanFilterSecure) == 0);
    CHECK(malum_scan_entry_matches(1u, kScanFilterSecure) == 1);
    CHECK(malum_scan_entry_matches(2u, kScanFilterSecure) == 1);
    return 0;
}

static int test_rssi_sort_and_cap(void) {
    CHECK(malum_scan_rssi_cmp(-40, -70) < 0);
    CHECK(malum_scan_rssi_cmp(-85, -50) > 0);
    CHECK(malum_scan_rssi_cmp(-60, -60) == 0);

    CHECK(malum_scan_buf_cap(0u, 64u) == 64u);
    CHECK(malum_scan_buf_cap(12u, 64u) == 64u);
    CHECK(malum_scan_buf_cap(120u, 64u) == 120u);
    CHECK(malum_scan_buf_cap(99999u, 64u) == 4096u);

    uint8_t secret[16];
    memset(secret, 0xA5, sizeof(secret));
    malum_secure_zero(secret, sizeof(secret));
    for (size_t i = 0; i < sizeof(secret); i++) CHECK(secret[i] == 0);
    return 0;
}

static int test_group_keys(void) {
    struct MalumGroupKeys keys;
    memset(&keys, 0, sizeof(keys));
    uint8_t a[16] = {1}, b[16] = {2}, zero[16] = {0};
    CHECK(!malum_group_key_in_use(&keys, 1, zero) && !malum_group_key_in_use(&keys, 1, a));
    malum_group_key_installed(&keys, 1, a);
    CHECK(malum_group_key_in_use(&keys, 1, a));
    CHECK(!malum_group_key_in_use(&keys, 1, b) && !malum_group_key_in_use(&keys, 2, a));
    malum_group_key_installed(&keys, 1, b);
    CHECK(malum_group_key_in_use(&keys, 1, b) && !malum_group_key_in_use(&keys, 1, a));
    malum_group_key_installed(&keys, 4, a);
    CHECK(!malum_group_key_in_use(&keys, 4, a) && !malum_group_key_in_use(&keys, -1, a));
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (strcmp(argv[1], "group_keys") == 0) return test_group_keys();
    if (strcmp(argv[1], "join_args") == 0) return test_join_args();
    if (strcmp(argv[1], "scan_args_and_filter") == 0) return test_scan_args_and_filter();
    if (strcmp(argv[1], "rssi_sort_and_cap") == 0) return test_rssi_sort_and_cap();
    return 2;
}
"""


class TestMalumWifiCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = Path(tempfile.mkdtemp(prefix="malum_wifi_cli_"))
        src = cls._tmp / "driver.c"
        src.write_text(DRIVER_C)
        cls.binary = cls._tmp / "driver"
        cc = shutil.which("clang") or shutil.which("gcc")
        assert cc, "C compiler required"
        subprocess.run(
            [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(TOOLS_DIR), str(src), "-o", str(cls.binary)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def run_case(self, name: str):
        res = subprocess.run([str(self.binary), name], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, f"{name} failed: {res.stderr}")

    def test_join_args(self):
        self.run_case("join_args")

    def test_scan_args_and_filter(self):
        self.run_case("scan_args_and_filter")

    def test_group_keys(self):
        self.run_case("group_keys")

    def test_rssi_sort_and_cap(self):
        self.run_case("rssi_sort_and_cap")


if __name__ == "__main__":
    unittest.main()
