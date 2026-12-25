// Text interface to the WPA3 code for tests/test_wifi_sae.py: one command per line, bytes in hexadecimal.
#include <cstdio>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "wifi_native_sae.hpp"
#include "wifi_native_wpa2.hpp"

using namespace malum::wifi_native;
using namespace malum::wifi_native::native;

namespace {

using Bytes = std::vector<uint8_t>;
Bytes random_bytes;

Bytes unhex(const std::string &text) {
    Bytes out;
    if (text != "-")
        for (size_t i = 0; i + 1 < text.size(); i += 2)
            out.push_back(static_cast<uint8_t>(std::stoul(text.substr(i, 2), nullptr, 16)));
    return out;
}

std::string hex(const uint8_t *data, size_t bytes) {
    std::string out;
    char two[3];
    for (size_t i = 0; i < bytes; ++i) {
        std::snprintf(two, sizeof(two), "%02x", data[i]);
        out += two;
    }
    return out.empty() ? "-" : out;
}

ByteView view(const Bytes &b) {
    return {b.data(), b.size()};
}

void next_random(void *out, uint32_t bytes) {
    auto *p = static_cast<uint8_t *>(out);
    for (uint32_t i = 0; i < bytes; ++i) {
        p[i] = random_bytes.at(0);
        random_bytes.erase(random_bytes.begin());
    }
}

} // namespace

int main() {
    SaeExchange sae;
    Wpa2Supplicant supplicant;
    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream words(line);
        std::string command, word;
        words >> command;
        std::vector<Bytes> a;
        while (words >> word)
            a.push_back(unhex(word));
        if (command == "loop" || command == "hash") {
            CurvePoint point;
            const bool ok = command == "loop"
                                ? sae_password_loop(view(a[0]), a[1].data(), a[2].data(), point)
                                : sae_password_hash(view(a[0]), view(a[3]), a[1].data(), a[2].data(), point);
            uint8_t out[64];
            std::cout << (ok && write_point(point, out) ? hex(out, 64) : "bad");
        } else if (command == "wpa2key") { // password ssid
            JoinSecret secret{};
            secret.set(a[0].data(), static_cast<unsigned>(a[0].size()), true);
            const bool ok = secret.make_wpa2_key(view(a[1]));
            std::cout << ok << ' ' << secret.text << ' ' << hex(secret.bytes, secret.count);
        } else if (command == "cmac") {
            uint8_t out[16];
            Wpa2Supplicant::aes_cmac(a[0].data(), a[1].data(), a[1].size(), out);
            std::cout << hex(out, 16);
        } else if (command == "start") { // password ssid own peer hash random
            random_bytes = a[5];
            const bool ok =
                sae.start(view(a[0]), view(a[1]), a[2].data(), a[3].data(), a[4][0] != 0, next_random);
            std::cout << (ok ? hex(sae.frame().bytes, sae.frame().count) : "bad");
        } else if (command == "input") {
            const auto step = sae.input(view(a[0]));
            std::cout << static_cast<int>(step) << ' ' << sae.status() << ' '
                      << (step == SaeExchange::Step::Send ? hex(sae.frame().bytes, sae.frame().count) : "-");
        } else if (command == "repeat") {
            const auto frame = sae.repeat();
            std::cout << hex(frame.bytes, frame.count);
        } else if (command == "keys") {
            std::cout << hex(sae.pmk(), 32) << ' ' << hex(sae.pmkid(), 16);
        } else if (command == "arm") { // pmk bssid own ap_rsn ap_rsnxe assoc_ies
            StationBss peer{};
            std::copy(a[1].begin(), a[1].end(), peer.bssid);
            std::copy(a[3].begin(), a[3].end(), peer.rsn);
            std::copy(a[4].begin(), a[4].end(), peer.rsnxe);
            peer.rsn_bytes = static_cast<uint16_t>(a[3].size());
            peer.rsnxe_bytes = static_cast<uint8_t>(a[4].size());
            std::cout << supplicant.arm_sae(a[0].data(), peer, a[2].data(), view(a[5]), 12345);
        } else if (command == "arm2") { // pmk bssid own assoc_rsn
            std::cout << supplicant.arm(a[0].data(), a[1].data(), a[2].data(), view(a[3]), 12345);
        } else if (command == "eapol") {
            Wpa2Supplicant::Result r{};
            supplicant.process_eapol(view(a[0]), aes128_decrypt_block, r);
            std::cout << static_cast<int>(r.action) << ' ' << hex(r.reply, r.reply_len) << ' '
                      << hex(r.tk, 16) << ' ' << (r.have_gtk ? hex(r.gtk, 16) : "-") << ' '
                      << int{r.gtk_index} << ' ' << (r.have_igtk ? hex(r.igtk, 16) : "-") << ' '
                      << int{r.igtk_index} << ' ' << hex(r.ipn, 6);
        }
        std::cout << std::endl;
    }
}
