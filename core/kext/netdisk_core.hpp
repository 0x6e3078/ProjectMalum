#pragma once
/* Network disk client: wire format, frame building and the request state machine.
 *
 * No kernel, IOKit or driver dependency, so the same file is built into the kext, into another
 * kernel (Pectin) and into the host simulation. The caller provides a Port:
 *   bool tx(const void *head, uint32_t head_len, const void *body, uint32_t body_len)
 *                               queue one Ethernet frame (copied); false = no room now
 *   void kick()                 start the transmitter after a run of tx() calls
 *   void copy(void *, const void *, uint32_t)
 * and one lock around every call. Nothing here allocates memory or sleeps.
 *
 * Protocol (one UDP datagram per frame, little endian, CRC-32 over header and payload):
 *   - A request carries (session, epoch, id). Ids only grow. `floor` is the oldest id the client
 *     still waits for; the server drops anything older, and answers a repeated id it has already
 *     finished without writing again. A late copy of an old write can therefore never land on
 *     top of a newer one.
 *   - Data moves in fragments of kPayload bytes, so every datagram fits a standard 1500 byte
 *     frame. A repeated READ carries the mask of fragments that already arrived.
 *   - `epoch` is new for every server start. After "no session" the client says HELLO again and
 *     repeats what is outstanding. It continues only if the server still has the same disk id;
 *     the server changes that id whenever acknowledged writes may have been lost.
 *   - WRITE is acknowledged once the data is in the image file, FLUSH once it is on the PC's disk. */

#include <stddef.h>
#include <stdint.h>

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace netdisk {

inline constexpr uint32_t kMagic = 0x31444E4Du; /* "MND1" */
inline constexpr uint32_t kVersion = 1u;
inline constexpr uint32_t kSector = 512u;
inline constexpr uint32_t kChunk = 32768u; /* largest request on the wire */
inline constexpr uint32_t kSlots = 16u;    /* requests in flight: 368 frames, the RX ring has 512 */
inline constexpr uint16_t kPort = 7750u;
inline constexpr uint64_t kGoneUs = 1000000u; /* time for four HELLOs */

enum Op : uint8_t { kHello = 1, kRead, kWrite, kFlush, kBye, kReply = 0x80 };
enum Status : uint8_t { kOk = 0, kBadRange, kIoError, kReadOnly, kNoSession, kRefused, kGone = 0xFF };

struct Header {
    uint32_t magic;
    uint8_t op, status;
    uint16_t frag;
    uint32_t session, epoch, id, floor;
    uint64_t lba;
    uint32_t bytes; /* of the whole request */
    uint32_t have;  /* READ: fragments the client already holds */
    uint32_t crc;   /* over the 40 bytes above, then the payload */
    uint32_t pad;   /* not sent */
};
inline constexpr uint32_t kHeader = 44u;
inline constexpr uint32_t kCrcAt = 40u;
static_assert(offsetof(Header, lba) == 24u && offsetof(Header, crc) == kCrcAt);

inline constexpr uint32_t kFrameHead = 14u + 20u + 8u + kHeader;
inline constexpr uint32_t kPayload = 1500u - 20u - 8u - kHeader;
inline constexpr uint32_t kMaxFrags = (kChunk + kPayload - 1u) / kPayload;
static_assert(kPayload == 1428u && kMaxFrags == 23u);

/* HELLO payload, both directions. */
struct Hello {
    uint64_t disk_id; /* request: the id this client is attached to, 0 = fresh start */
    uint64_t sectors;
    uint32_t version;
    uint32_t flags; /* bit 0: read-only */
    char name[24];
};
static_assert(sizeof(Hello) == 48u);

inline uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t n) noexcept {
    crc = ~crc;
#if defined(__ARM_FEATURE_CRC32)
    for (; n && (reinterpret_cast<uintptr_t>(p) & 7u); --n)
        crc = __crc32b(crc, *p++);
    for (; n >= 8u; n -= 8u, p += 8)
        crc = __crc32d(crc, *reinterpret_cast<const uint64_t *>(p));
    for (; n; --n)
        crc = __crc32b(crc, *p++);
#else
    for (; n; --n) {
        crc ^= *p++;
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
#endif
    return ~crc;
}

/* Addresses are kept as they appear on the wire. */
struct Address {
    uint8_t mac[6];
    uint8_t ip[4];
};

template <class T> inline T load(const uint8_t *p) noexcept {
    T v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

inline bool same_ip(const uint8_t *a, const uint8_t *b) noexcept {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

struct Slot {
    enum State : uint8_t { Free, Owned, Active, Done };
    uint8_t *buf; /* kChunk bytes */
    uint64_t lba;
    uint64_t due_us, first_us;
    uint32_t id, bytes, have, rto_us;
    uint8_t op, state, status, next, frames, tries;
};

template <class Port> struct Client {
    Port port;
    Address self, server;
    uint32_t session, epoch, last_id, hello_id;
    uint64_t hello_due_us, heard_us;
    uint64_t give_up_us; /* 0: wait for the server for ever */
    Hello disk;
    bool have_mac, up, attached;
    bool gone;        /* a request was given up and nothing was heard since: the next ones fail soon */
    uint8_t dead;     /* status that ended the session for good */
    uint32_t unsaved; /* 0: every finished write is on the PC's disk; else newest id at the last write */
    uint32_t resent, bad_frames;
    Slot slot[kSlots];

    /* Is this Ethernet frame for the disk's own IP address? Needs no lock. */
    bool mine(const uint8_t *f, uint32_t len) const noexcept {
        if (len < 42u || f[12] != 8u) return false;
        if (f[13] == 6u) return same_ip(f + 38, self.ip);
        return f[13] == 0u && f[14] == 0x45u && same_ip(f + 30, self.ip);
    }

    Slot *take() noexcept {
        for (Slot &s : slot) {
            if (s.state != Slot::Free) continue;
            s.state = Slot::Owned;
            return &s;
        }
        return nullptr;
    }

    void start(Slot &s, Op op, uint64_t lba, uint32_t bytes, uint64_t now) noexcept {
        s.op = op;
        s.lba = lba;
        s.bytes = bytes;
        s.id = ++last_id;
        s.have = 0u;
        s.next = s.tries = s.status = 0u;
        s.frames = op == kWrite ? static_cast<uint8_t>((bytes + kPayload - 1u) / kPayload) : 1u;
        s.rto_us = op >= kFlush ? 1000000u : 50000u;
        s.due_us = s.first_us = now;
        s.state = Slot::Active;
        if (dead)
            finish(s, dead);
        else if (up)
            pump(s, now);
    }

    /* Repeat what is overdue. Returns when to call again. */
    uint64_t service(uint64_t now) noexcept {
        uint64_t next = now + 1000000u;
        if (!up && !dead) {
            if (now >= hello_due_us) {
                hello_due_us = now + 250000u;
                if (have_mac) say_hello();
                /* Also while the address is known: the PC may be back with another adapter. */
                arp(1u, nullptr, server.ip);
                port.kick();
            }
            next = hello_due_us;
        }
        for (Slot &s : slot) {
            if (s.state != Slot::Active) continue;
            const uint64_t since = s.first_us > heard_us ? s.first_us : heard_us;
            if (dead || (give_up_us && now > since + (gone ? kGoneUs : give_up_us))) {
                gone = true;
                finish(s, dead ? dead : kGone);
                continue;
            }
            if (!up) continue;
            if (now >= s.due_us) {
                if (s.next == s.frames) { /* everything was sent, no answer in time */
                    s.next = 0u;
                    ++resent;
                    if (s.rto_us < 1000000u) s.rto_us *= 2u;
                    if (++s.tries == 4u) up = false; /* silent for 0.75 s: HELLO and ARP */
                }
                pump(s, now);
            }
            if (s.due_us < next) next = s.due_us;
        }
        return next;
    }

    /* One frame for which mine() was true. Returns the request it completed, if any. */
    Slot *receive(const uint8_t *f, uint32_t len, uint64_t now) noexcept {
        if (f[13] == 6u) {
            if (!same_ip(f + 28, server.ip)) return nullptr;
            learn(f + 22);
            if (f[21] == 1u) {
                arp(2u, f + 22, f + 28);
                port.kick();
            }
            return nullptr;
        }
        const uint32_t udp = (uint32_t(f[38]) << 8) | f[39];
        if (len < kFrameHead || f[23] != 17u || (f[20] & 0x3Fu) || f[21] || !same_ip(f + 26, server.ip) ||
            udp < 8u + kHeader || 34u + udp > len) {
            return nullptr;
        }
        Header h{};
        port.copy(&h, f + 42, kHeader);
        const uint8_t *body = f + kFrameHead;
        const uint32_t n = udp - 8u - kHeader;
        if (h.magic != kMagic || h.session != session) return nullptr;
        if (h.crc != crc32(crc32(0u, reinterpret_cast<const uint8_t *>(&h), kCrcAt), body, n)) {
            ++bad_frames;
            return nullptr;
        }
        learn(f + 6);
        heard_us = now;
        gone = false;
        if (h.op == (kHello | kReply)) {
            if (!up && h.id == hello_id) welcome(h, body, n, now);
            return nullptr;
        }
        if (h.epoch != epoch) {
            /* The server was restarted. Its answers to our old requests say so. */
            if (h.status == kNoSession) up = false;
            return nullptr;
        }
        for (Slot &s : slot) {
            if (s.state != Slot::Active || s.id != h.id || (s.op | kReply) != h.op) continue;
            if (h.status == kNoSession) {
                up = false;
                return nullptr;
            }
            if (h.status == kOk && s.op == kRead) {
                const uint32_t at = h.frag * kPayload;
                if (at >= s.bytes) return nullptr;
                const uint32_t want = s.bytes - at < kPayload ? s.bytes - at : kPayload;
                if (n != want || h.bytes != s.bytes || (s.have >> h.frag & 1u)) return nullptr;
                port.copy(s.buf + at, body, n);
                s.have |= 1u << h.frag;
                if (s.have != (1u << ((s.bytes + kPayload - 1u) / kPayload)) - 1u) return nullptr;
            }
            finish(s, h.status);
            return &s;
        }
        return nullptr;
    }

  private:
    void finish(Slot &s, uint8_t status) noexcept {
        /* A flush covers the writes that were finished before it started. A failed write counts too:
         * it may have reached the file. */
        if (s.op == kWrite) unsaved = last_id;
        if (s.op >= kFlush && status == kOk && unsaved < s.id) unsaved = 0u;
        s.status = status;
        s.state = Slot::Done;
    }

    void learn(const uint8_t *mac) noexcept {
        port.copy(server.mac, mac, 6u);
        have_mac = true;
    }

    void welcome(const Header &h, const uint8_t *body, uint32_t n, uint64_t now) noexcept {
        Hello got{};
        if (h.status == kOk && n == sizeof(got)) port.copy(&got, body, n);
        if (got.version != kVersion || !got.disk_id || !got.sectors ||
            (attached && (got.disk_id != disk.disk_id || got.sectors != disk.sectors))) {
            dead = kRefused;
            return;
        }
        got.name[sizeof(got.name) - 1u] = '\0'; /* the drive's name in macOS, read as a C string */
        disk = got;
        epoch = h.epoch;
        up = attached = true;
        ++hello_id; /* a late copy of this answer must not count for the next HELLO */
        for (Slot &s : slot) {
            if (s.state != Slot::Active) continue;
            s.next = s.tries = 0u;
            pump(s, now);
        }
    }

    void say_hello() noexcept {
        Header h{};
        h.op = kHello;
        h.id = hello_id;
        Hello body{};
        body.disk_id = attached ? disk.disk_id : 0u;
        body.version = kVersion;
        (void)send(h, reinterpret_cast<const uint8_t *>(&body), sizeof(body));
    }

    void pump(Slot &s, uint64_t now) noexcept {
        Header h{};
        h.op = s.op;
        h.id = h.floor = s.id;
        for (const Slot &o : slot) {
            if (o.state == Slot::Active && o.id < h.floor) h.floor = o.id;
        }
        h.lba = s.lba;
        h.bytes = s.bytes;
        h.have = s.have;
        while (s.next < s.frames) {
            const uint32_t at = s.next * kPayload;
            const uint32_t left = s.op == kWrite ? s.bytes - at : 0u;
            h.frag = s.next;
            if (!send(h, s.buf + at, left < kPayload ? left : kPayload)) break;
            ++s.next;
        }
        port.kick();
        s.due_us = now + (s.next == s.frames ? s.rto_us : 500u); /* no room: try again soon */
    }

    bool send(Header &h, const uint8_t *body, uint32_t n) noexcept {
        h.magic = kMagic;
        h.session = session;
        h.epoch = epoch;
        h.crc = crc32(crc32(0u, reinterpret_cast<const uint8_t *>(&h), kCrcAt), body, n);
        alignas(8) uint8_t f[kFrameHead];
        ether(f, server.mac, 0u);
        const uint32_t total = 28u + kHeader + n;
        /* version, length, id 0 + don't fragment, TTL 64 + UDP; the checksum follows */
        const uint8_t ip[12] = {0x45u, 0u, uint8_t(total >> 8), uint8_t(total), 0u, 0u, 0x40u, 0u, 64u, 17u};
        port.copy(f + 14, ip, sizeof(ip));
        port.copy(f + 26, self.ip, 4u);
        port.copy(f + 30, server.ip, 4u);
        uint32_t sum = 0u;
        for (uint32_t i = 14u; i < 34u; i += 2u)
            sum += (uint32_t(f[i]) << 8) | f[i + 1u];
        sum = (sum & 0xFFFFu) + (sum >> 16);
        sum = ~((sum & 0xFFFFu) + (sum >> 16));
        f[24] = uint8_t(sum >> 8);
        f[25] = uint8_t(sum);
        const uint32_t udp = total - 20u;
        /* UDP checksum 0 = none: the CRC covers header and payload, and the GEM may fill it in. */
        const uint8_t ports[8] = {kPort >> 8,        kPort & 0xFFu, kPort >> 8, kPort & 0xFFu,
                                  uint8_t(udp >> 8), uint8_t(udp),  0u,         0u};
        port.copy(f + 34, ports, sizeof(ports));
        port.copy(f + 42, &h, kHeader);
        return port.tx(f, sizeof(f), body, n);
    }

    void ether(uint8_t *f, const uint8_t *dst, uint8_t type_low) noexcept {
        if (dst)
            port.copy(f, dst, 6u);
        else
            for (int i = 0; i < 6; ++i)
                f[i] = 0xFFu;
        port.copy(f + 6, self.mac, 6u);
        f[12] = 8u;
        f[13] = type_low;
    }

    /* op 1: ask who has `ip`; op 2: tell `ip` at `mac` that self.ip is here. */
    void arp(uint8_t op, const uint8_t *mac, const uint8_t *ip) noexcept {
        uint8_t f[60] = {};
        ether(f, mac, 6u);
        const uint8_t fixed[8] = {0u, 1u, 8u, 0u, 6u, 4u, 0u, op};
        port.copy(f + 14, fixed, sizeof(fixed));
        port.copy(f + 22, self.mac, 6u);
        port.copy(f + 28, self.ip, 4u);
        if (mac) port.copy(f + 32, mac, 6u);
        port.copy(f + 38, ip, 4u);
        (void)port.tx(f, sizeof(f), nullptr, 0u);
    }
};

} // namespace netdisk
