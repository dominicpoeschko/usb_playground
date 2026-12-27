#pragma once
// The contract between the firmware and the host tool `usbstress`. Plain C++, no Kvasir: both
// sides include this file.
//
// Data goes over the device's data channel (CDC-ACM or the bulk interface). Control goes over
// EP0 as vendor requests to the device, which usbfs lets through even while cdc_acm owns the
// tty.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace UsbStress {
inline constexpr std::uint16_t vendorId     = 0x2e8a;   // Raspberry Pi
inline constexpr std::uint16_t ttyProductId = 0x000a;   // Pico SDK CDC: udev and cdc_acm know it
inline constexpr std::uint16_t bulkProductId
  = 0x0009;   // udev knows it; class 255, no driver binds

inline constexpr std::string_view manufacturer = "Kvasir usb_playground";

// bRequest of the vendor requests; recipient device.
enum class Request : std::uint8_t {
    setMode     = 0x40,   // OUT, wValue = Mode
    resetStats  = 0x41,   // OUT
    getStats    = 0x42,   // IN, answers Stats
    setLength   = 0x43,   // OUT, bytes for source/stream: wValue low 16 bits, wIndex high 16 bits
    serialState = 0x44,   // OUT, tty only: send a SERIAL_STATE notification, wValue = its bits
};

enum class Mode : std::uint16_t {
    idle       = 0,    // data is left in the receive queue, nothing is sent
    echo       = 1,    // everything received is sent back
    sink       = 2,    // received bytes are counted and checksummed
    source     = 3,    // Length bytes of the pattern are sent on the data channel
    sourceSink = 4,    // source and sink at once
    pause      = 5,    // like idle: the receive queue fills up
    stream     = 6,    // Length bytes of the pattern on the IN-only interface (bulk only)
    duplex     = 7,    // sink, source and (bulk) stream at once, Length bytes each way
    fast       = 8,    // Length bytes on the throughput endpoint (bulk only)
    sourceFull = 9,    // like source, but always full-size chunks (throughput, not packet edges)
    libStream  = 10,   // Length bytes through the stack's byte-stream mixin (bulk only)
    messages   = 11,   // Length bytes as messages of MessageSizes, the empty ones included
};

struct [[gnu::packed]] Stats {
    std::uint32_t rxBytes;
    std::uint32_t rxAdler;
    std::uint32_t txBytes;         // accepted by send() on the data channel
    std::uint32_t streamTxBytes;   // accepted by sendStream() on the IN-only interface
    std::uint32_t sendRejected;    // send() returned false although isSendReady() was true
    std::uint32_t sendStalls;      // data waiting and isSendReady() false for over a second
    std::uint32_t busResets;
    std::uint32_t configuredEvents;   // SET_CONFIGURATION with a non-zero value
    std::uint32_t deconfigured;       // SET_CONFIGURATION(0)
    std::uint32_t pendingSend;        // bytes of the pattern or echo still to go
    std::uint16_t mode;
    std::uint32_t uptimeMs;           // since the last reset of the chip
    std::uint8_t  resetCause;         // Kvasir::PM::ResetCause of that reset
    std::uint32_t suspendCount;       // times the controller saw the bus suspended
    std::uint32_t fastTxBytes;        // handed to the throughput endpoints
    std::uint32_t streamWritten;      // written into the byte-stream mixin's ring
    std::uint32_t inState;            // the data endpoint's IN side, see packSendState()
    std::uint32_t rxFirstBadOffset;   // where the received pattern first broke, NoMismatch if not
    std::uint8_t  rxBadExpected;      // the byte the pattern called for there
    std::uint8_t  rxBadGot;           // what arrived instead
    std::uint16_t maxMessage;         // the largest message the device takes or sends, see below
    std::uint8_t  variant;            // which build it is running: Variant, see below
    // What the work costs the core (the `cpu` suite; the firmware's CpuMeter.hpp). All three
    // count up and wrap: take differences over a window of seconds.
    std::uint32_t idleTurns;      // main loop turns that found nothing to do
    std::uint32_t usbIsrCount;    // entries of the USB interrupt
    std::uint32_t usbIsrCycles;   // core clock cycles spent in it
    std::uint32_t cpuHz;          // the core clock, to turn cycles into a share
};

// Which of the four builds the device runs (Stats::variant). The throughput floors depend on it:
// the sanitize build carries UBSan, the integer checks and libc++'s hardening, which costs a
// Cortex-M0+ at 48 MHz about 3.5x (SAM D21, 2026-09-20) - a floor that fits it would let a real
// collapse of the release build pass unnoticed.
enum class Variant : std::uint8_t {
    unknown    = 0,
    debug      = 1,
    release    = 2,
    releaseLog = 3,
    sanitize   = 4,
};

// The names the build system uses (kvasir_executable_variants; the firmware passes its own).
constexpr Variant variantFromName(std::string_view name) {
    if(name == "debug") { return Variant::debug; }
    if(name == "release") { return Variant::release; }
    if(name == "release_log") { return Variant::releaseLog; }
    if(name == "sanitize") { return Variant::sanitize; }
    return Variant::unknown;
}

constexpr std::string_view variantName(Variant v) {
    switch(v) {
    case Variant::debug:      return "debug";
    case Variant::release:    return "release";
    case Variant::releaseLog: return "release_log";
    case Variant::sanitize:   return "sanitize";
    case Variant::unknown:    break;
    }
    return "unknown";
}

// The largest message, and with it the device's send and receive buffers: 4096 bytes where RAM
// allows (the RP2040 and RP2350), less on a small part (the SAM D21 has 32 KB in all). The device
// says which in Stats::maxMessage, and every size below that depends on it is derived from it on
// both sides.
inline constexpr std::uint16_t defaultMaxMessage = 4096;

// Stats::rxFirstBadOffset when everything received so far was the pattern.
inline constexpr std::uint32_t noMismatch = 0xFFFF'FFFFU;

// Stats::inState: what the send side of the data endpoint is doing, in one word.
constexpr std::uint32_t packSendState(bool          armed,
                                      std::uint16_t heldBytes,
                                      bool          restarting,
                                      bool          halted,
                                      std::uint32_t queuedBytes) {
    return std::uint32_t{armed ? 1U : 0U} | (std::uint32_t{heldBytes} << 1U)
         | (std::uint32_t{restarting ? 1U : 0U} << 16U) | (std::uint32_t{halted ? 1U : 0U} << 17U)
         | (queuedBytes << 18U);
}

// Mode::messages sends these sizes over and over; the host must see each as its own transfer.
// The large one is the device's largest message: messageSize().
inline constexpr std::array<std::uint16_t, 12>
  messageSizes{64, 0, 0, 1, 128, 0, 63, defaultMaxMessage, 0, 65, 0, 192};

constexpr std::uint16_t messageSize(std::size_t   index,
                                    std::uint16_t maxMessage) {
    std::uint16_t const size = messageSizes[index % messageSizes.size()];
    return size < maxMessage ? size : maxMessage;
}

// The sizes the source mode cycles through and the boundaries suite echoes: around the 64-byte
// packet, and around the largest message.
constexpr std::array<std::size_t,
                     8>
edgeSizes(std::uint16_t maxMessage) {
    std::size_t const max = maxMessage;
    return {1, 63, 64, 65, 128, max - 1, max, max < 1000 ? max / 2 + 1 : 1000};
}

// The source pattern: byte n of a transfer is n mod 251, so a lost or repeated 64-byte packet
// shows as a phase error at its first byte.
constexpr std::byte patternByte(std::uint64_t n) { return static_cast<std::byte>(n % 251); }

// The same bytes from offset on, counted instead of divided: one modulo for the chunk, not one
// per byte. A Cortex-M0+ has no divide instruction, so `n % 251` on a 64-bit offset is a call to
// __aeabi_uldivmod - filling a 1024-byte message that way took 7.5 ms on the SAM D21 at 48 MHz,
// which was the whole of what the device reached (the loop turned 131 times a second under load,
// 26 900 times idle). Every board builds its pattern with this.
constexpr void fillPattern(std::span<std::byte> out,
                           std::uint64_t        offset) {
    auto byte = static_cast<std::uint8_t>(offset % 251);
    for(auto& o : out) {
        o    = static_cast<std::byte>(byte);
        byte = byte == 250 ? 0 : static_cast<std::uint8_t>(byte + 1);
    }
}

// Adler-32, incremental: start with Adler32{}, feed chunks, read value().
struct Adler32 {
    std::uint32_t a{1};
    std::uint32_t b{0};

    // The same value as a modulo per byte, with two per block instead: 5552 is the most bytes
    // that can be summed before b can overflow 32 bits (zlib's NMAX). Two divisions a byte cost
    // the SAM D21's receive path what the pattern cost its send path - see fillPattern.
    constexpr void update(std::span<std::byte const> data) {
        static constexpr std::uint32_t mod  = 65521;
        static constexpr std::size_t   nMax = 5552;
        while(!data.empty()) {
            std::size_t const n = std::min(data.size(), nMax);
            for(auto const byte : data.first(n)) {
                a += std::to_integer<std::uint32_t>(byte);
                b += a;
            }
            a %= mod;
            b %= mod;
            data = data.subspan(n);
        }
    }

    [[nodiscard]] constexpr std::uint32_t value() const { return (b << 16) | a; }
};
}   // namespace UsbStress
