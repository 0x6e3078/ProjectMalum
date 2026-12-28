#pragma once
/* The 16550A-compatible UART under the Bluetooth H4 link: FIFO service, interrupt enables and error counts.
 * Register access goes through a small `Io` type (rd32/wr32), so tests/bluetooth_uart_driver.cpp runs the same
 * code against a simulated UART. The caller serialises access; the kernel driver holds an interrupt-safe lock. */

#include <stdint.h>

namespace malum::bt {

namespace uart {
/* 32-bit registers at a 4-byte stride. */
inline constexpr uint32_t kData = 0x00u; /* RBR, THR; DLL with DLAB */
inline constexpr uint32_t kIer = 0x04u;  /* DLH with DLAB */
inline constexpr uint32_t kFcr = 0x08u;  /* IIR when read */
inline constexpr uint32_t kLcr = 0x0cu;
inline constexpr uint32_t kMcr = 0x10u;
inline constexpr uint32_t kLsr = 0x14u;
inline constexpr uint32_t kMsr = 0x18u;

inline constexpr uint32_t kIerRx = 0x01u; /* data at the trigger level, or older than four character times */
inline constexpr uint32_t kIerTx = 0x02u; /* transmit FIFO empty */
inline constexpr uint32_t kIerLine = 0x04u;

/* FIFOs on and cleared, receive trigger at half depth. With automatic flow control the trigger is also where
 * RTS drops. At the lowest trigger (one byte) the chip has to stop after every character. */
inline constexpr uint32_t kFcrEnableClear = 0x87u;

inline constexpr uint32_t kLcr8n1 = 0x03u;
inline constexpr uint32_t kLcrDlab = 0x80u;
/* RTS, OUT2 (gates the interrupt line on PC-style parts, unused otherwise) and automatic RTS/CTS. */
inline constexpr uint32_t kMcrRun = 0x02u | 0x08u | 0x20u;
inline constexpr uint32_t kMcrLoop = 0x10u;

inline constexpr uint32_t kLsrData = 0x01u;
inline constexpr uint32_t kLsrOverrun = 0x02u;
inline constexpr uint32_t kLsrLineError = 0x1cu; /* parity, framing, break */
inline constexpr uint32_t kLsrTxEmpty = 0x20u;   /* THRE: with FIFOs on, the whole transmit FIFO is empty */
inline constexpr uint32_t kLsrIdle = 0x40u;      /* TEMT */

inline constexpr uint32_t kFifoDefault = 16u; /* what every 16550A has */
inline constexpr uint32_t kFifoMax = 64u;
} // namespace uart

template <uint32_t N> struct ByteRing {
    static_assert(N && !(N & (N - 1u)), "power of two");
    uint8_t bytes[N];
    uint32_t head, tail;

    uint32_t count() const noexcept { return tail - head; }
    uint32_t space() const noexcept { return N - count(); }
    void push(uint8_t b) noexcept { bytes[tail++ & (N - 1u)] = b; }
    uint8_t pop() noexcept { return bytes[head++ & (N - 1u)]; }
    void clear() noexcept { head = tail = 0u; }
};

/* Finds the end of each H4 packet (Bluetooth Core, Vol 4, Parts A and E) as bytes arrive, so that the worker is
 * woken once for a packet and not once for every FIFO load of it. */
struct PacketEnd {
    uint32_t left;
    uint8_t type, at, low;

    /* True if this byte ends a packet, or cannot start one: then the worker has to look, too. */
    bool ends(uint8_t b) noexcept {
        if (left) return --left == 0u;
        if (!type) {
            if (b < 2u || b > 5u) return true;
            type = b;
            at = 0u;
            return false;
        }
        ++at;
        const bool two_byte_length = type == 2u || type == 5u;
        const uint32_t header = type == 4u ? 2u : two_byte_length ? 4u : 3u;
        if (at < header) {
            low = b;
            return false;
        }
        left = two_byte_length ? low | (static_cast<uint32_t>(type == 5u ? b & 0x3Fu : b) << 8) : b;
        type = 0u;
        return left == 0u;
    }
};

struct UartCounters {
    uint64_t rx_bytes, tx_bytes;
    uint32_t interrupts;
    uint32_t overruns;    /* a byte was lost: the H4 stream is broken until the next reset */
    uint32_t line_errors; /* framing, parity or break */
    uint32_t rx_paused;   /* times the receive ring filled and RTS held the chip off */
    uint32_t late;        /* work that a timeout found while interrupts were in use */
    uint32_t wakes;       /* times the interrupt handler woke the worker */
};

struct UartPort {
    static constexpr uint32_t kIdleInterruptLimit = 4096u;
    static constexpr uint32_t kLongPacket = 512u; /* start on a longer packet before it has ended */

    ByteRing<16384> rx; /* 54 ms at 3 Mbaud */
    ByteRing<1024> tx;  /* 3.4 ms; the driver's larger ring feeds it */
    UartCounters counters;
    uint32_t fifo;
    uint32_t ier;
    uint32_t idle_interrupts;
    bool interrupts; /* false: the owner polls service() */
    bool receiving, transmitting;
    bool paused;
    bool packet_ready; /* a packet has ended since the worker last emptied the ring */
    PacketEnd edge;

    bool wants_worker() const noexcept { return rx.count() && (packet_ready || rx.count() >= kLongPacket); }

    /* Drops what was received; the next byte starts a packet. */
    void clear_rx() noexcept {
        rx.clear();
        edge = {};
        packet_ready = false;
    }

    void reset() noexcept {
        clear_rx();
        tx.clear();
        ier = 0u;
        idle_interrupts = 0u;
        receiving = transmitting = paused = false;
    }

    template <class Io> void stop(const Io &io) noexcept {
        receiving = transmitting = false;
        write_ier(io, 0u);
    }

    /* Moves what the FIFOs allow and sets the interrupt enables for what is left. True if any byte moved. */
    template <class Io> bool service(const Io &io) noexcept {
        bool progress = false;
        for (unsigned pass = 0; pass < 4u; ++pass) {
            uint32_t lsr = read_lsr(io);
            bool moved = false;
            if (receiving) {
                for (uint32_t n = 0; n < 2u * uart::kFifoMax && (lsr & uart::kLsrData) && rx.space(); ++n) {
                    const auto b = static_cast<uint8_t>(io.rd32(uart::kData));
                    rx.push(b);
                    if (edge.ends(b)) packet_ready = true;
                    ++counters.rx_bytes;
                    lsr = read_lsr(io);
                    moved = true;
                }
            }
            if (transmitting && (lsr & uart::kLsrTxEmpty) && tx.count()) {
                for (uint32_t n = 0; n < fifo && tx.count(); ++n) {
                    io.wr32(uart::kData, tx.pop());
                    ++counters.tx_bytes;
                }
                moved = true;
            }
            if (!moved) break;
            progress = true;
        }
        const bool full = receiving && !rx.space();
        if (full && !paused) ++counters.rx_paused;
        paused = full;
        update_ier(io);
        return progress;
    }

    /* For the interrupt handler. An interrupt that never leads to work is switched off, and the owner polls. */
    template <class Io> bool interrupt(const Io &io) noexcept {
        ++counters.interrupts;
        (void)io.rd32(uart::kFcr); /* IIR: acknowledges transmit-empty */
        if (service(io)) {
            idle_interrupts = 0u;
            return true;
        }
        if (++idle_interrupts >= kIdleInterruptLimit) {
            interrupts = false;
            write_ier(io, 0u);
            return true;
        }
        return false;
    }

    template <class Io> void update_ier(const Io &io) noexcept {
        uint32_t want = 0u;
        if (interrupts) {
            if (receiving && rx.space()) want |= uart::kIerRx | uart::kIerLine;
            if (transmitting && tx.count()) want |= uart::kIerTx;
        }
        write_ier(io, want);
    }

  private:
    template <class Io> void write_ier(const Io &io, uint32_t want) noexcept {
        if (want == ier) return;
        ier = want;
        io.wr32(uart::kIer, want);
    }

    /* Reading LSR clears its error bits, so every read has to count them. */
    template <class Io> uint32_t read_lsr(const Io &io) noexcept {
        const uint32_t lsr = io.rd32(uart::kLsr);
        if (lsr & uart::kLsrOverrun) ++counters.overruns;
        if (lsr & uart::kLsrLineError) ++counters.line_errors;
        return lsr;
    }
};

/* FIFO depth, found in the UART's internal loopback: the largest power of two whose bytes, written in one go,
 * all come back in order. Nothing reaches the TX pin. Call it before the link is configured; it leaves FCR, LCR
 * and MCR for the caller to set. A UART that does not loop back is taken as a plain 16550A. */
template <class Io, class Delay> uint32_t probe_fifo(const Io &io, Delay delay_us) noexcept {
    io.wr32(uart::kIer, 0u);
    io.wr32(uart::kLcr, uart::kLcr8n1 | uart::kLcrDlab);
    io.wr32(uart::kData, 2u); /* 3 Mbaud: 3.3 us a byte, slower than the writes below */
    io.wr32(uart::kIer, 0u);
    io.wr32(uart::kLcr, uart::kLcr8n1);
    io.wr32(uart::kMcr, uart::kMcrLoop);
    uint32_t found = uart::kFifoDefault;
    for (uint32_t depth = uart::kFifoMax; depth >= uart::kFifoDefault; depth >>= 1) {
        io.wr32(uart::kFcr, uart::kFcrEnableClear);
        delay_us(10u);
        for (uint32_t i = 0; i < depth; ++i)
            io.wr32(uart::kData, (i * 37u + 11u) & 0xffu);
        delay_us(400u);
        uint32_t good = 0;
        while (good < depth && (io.rd32(uart::kLsr) & uart::kLsrData) &&
               (io.rd32(uart::kData) & 0xffu) == ((good * 37u + 11u) & 0xffu))
            ++good;
        if (good == depth) {
            found = depth;
            break;
        }
    }
    io.wr32(uart::kFcr, uart::kFcrEnableClear);
    io.wr32(uart::kMcr, 0u);
    return found;
}

} // namespace malum::bt
