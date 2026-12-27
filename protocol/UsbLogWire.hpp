#pragma once
// The wire format of the USB log interface (src/UsbLog.hpp on the device, host/src/UsbLogDecoder.hpp on the
// host). Plain C++, no Kvasir: both sides include this file.
//
// The device sends a byte stream on a vendor bulk IN endpoint (class 255, bInterfaceProtocol
// InterfaceProtocol). Each log record (a whole remote_fmt frame, 0x57 ... 0xAA) goes out behind a header:
//
//   0  Magic
//   1  channel          core * 3 + context (0 thread, 1 interrupt, 2 NMI/HardFault)
//   2  length           of the record, little endian
//   4  sequence         per channel, little endian; every record the device committed or dropped has one
//   8  run              little endian: changes when the device starts again (a reset), so the host tells a
//                       restart from a gap even where the new run's numbers are already past the old ones
//  10  record check     Fletcher-16 of the record, little endian
//  12  header check     0xFF - (sum of bytes 0..11 mod 256)
//  13  the record
//
// A gap in a channel's sequence numbers is the number of records lost on the way, wherever they were lost.
// Channel HelloChannel is the image's hello, not a record: 6 bytes, the image CRC (Kvasir::ImageCheck's descriptor,
// the same number the host computes from the build's `_flash.hex`; it picks the catalog), the number of cores and
// whether it is the run's first packet. It is the first packet of every run, and the device repeats it (once a
// second in the log main), so a reader that starts later learns which image - and with it which strings - the run's
// records belong to. Its sequence field is 0.
// A header with length 0 is a marker, not a record: "every number up to and including this one is used" - the
// device sends one when records it dropped are the last of their channel, so a loss at the end of a burst shows
// as soon as the queue has room instead of with the channel's next record.
// Inside one USB session the stream is whole (USB has its own CRC and retries); it can start in the middle of a
// record - a reader that stopped mid-transfer, a reset that dropped half a record - and the checks are what find
// the first real header again (host/src/UsbLogDecoder.hpp).
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace UsbLog::Wire {
inline constexpr std::byte    magic{0xC5};
inline constexpr std::uint8_t interfaceProtocol = 0x4C;   // 'L'
inline constexpr std::size_t  headerSize        = 13;
inline constexpr std::size_t  maxChannels       = 6;   // two cores
inline constexpr std::uint8_t helloChannel      = 0x80;
inline constexpr std::size_t  helloSize         = 6;
// The longest record the device sends; a longer one is dropped (and its number is a gap).
inline constexpr std::size_t maxRecord = 1024;

// remote_fmt's frame markers (remote_fmt/wire.hpp, protocol::startMarker / checkedStartMarker / endMarker): a frame
// starts with 0x58, or 0x57 when the image checks its frames (REMOTE_FMT_FRAME_CHECK: a CRC-8 before the end marker).
// Which of the two an image sends is the catalog's to say (usblog passes it to the parser); the wire takes both.
inline constexpr std::byte recordStart{0x58};
inline constexpr std::byte recordStartChecked{0x57};
inline constexpr std::byte recordEnd{0xAA};

constexpr std::byte headerCheckOf(std::span<std::byte const,
                                            headerSize - 1> bytes) {
    unsigned sum = 0;
    for(auto const b : bytes) { sum += std::to_integer<unsigned>(b); }
    return static_cast<std::byte>(0xFFU - (sum & 0xFFU));
}

// Fletcher-16 (mod 255), reduced once at the end: for MaxRecord bytes the sums stay far below 2^32.
constexpr std::uint16_t recordCheckOf(std::span<std::byte const> record) {
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    for(auto const x : record) {
        a += std::to_integer<std::uint32_t>(x);
        b += a;
    }
    return static_cast<std::uint16_t>(((b % 255U) << 8U) | (a % 255U));
}

static_assert(maxRecord * 255U * (maxRecord + 1U) / 2U < 0xFFFF'FFFFU,
              "Fletcher sums would overflow");

struct Hello {
    std::uint32_t imageCrc{};
    std::uint8_t  cores{};
    // the run's first packet: a reader that sees it has seen every number of the run from 0, so a channel whose
    // first packet comes later counts what is before it as lost, not as "before this reader"
    bool firstOfRun{};
};

constexpr std::array<std::byte,
                     helloSize>
encodeHello(Hello const& h) {
    return {static_cast<std::byte>(h.imageCrc & 0xFFU),
            static_cast<std::byte>((h.imageCrc >> 8U) & 0xFFU),
            static_cast<std::byte>((h.imageCrc >> 16U) & 0xFFU),
            static_cast<std::byte>(h.imageCrc >> 24U),
            static_cast<std::byte>(h.cores),
            static_cast<std::byte>(h.firstOfRun ? 1 : 0)};
}

constexpr Hello decodeHello(std::span<std::byte const,
                                      helloSize> in) {
    return {.imageCrc   = std::to_integer<std::uint32_t>(in[0])
                        | (std::to_integer<std::uint32_t>(in[1]) << 8U)
                        | (std::to_integer<std::uint32_t>(in[2]) << 16U)
                        | (std::to_integer<std::uint32_t>(in[3]) << 24U),
            .cores      = std::to_integer<std::uint8_t>(in[4]),
            .firstOfRun = (std::to_integer<unsigned>(in[5]) & 1U) != 0};
}

struct Header {
    std::uint8_t  channel{};
    std::uint16_t length{};
    std::uint32_t sequence{};
    std::uint16_t run{};
    std::uint16_t recordCheck{};
};

constexpr void encode(Header const&         h,
                      std::span<std::byte,
                                headerSize> out) {
    out[0] = magic;
    out[1] = static_cast<std::byte>(h.channel);
    out[2] = static_cast<std::byte>(h.length & 0xFFU);
    out[3] = static_cast<std::byte>(h.length >> 8U);
    for(std::size_t i = 0; i != 4; ++i) {
        out[4 + i] = static_cast<std::byte>((h.sequence >> (8U * i)) & 0xFFU);
    }
    out[8]  = static_cast<std::byte>(h.run & 0xFFU);
    out[9]  = static_cast<std::byte>(h.run >> 8U);
    out[10] = static_cast<std::byte>(h.recordCheck & 0xFFU);
    out[11] = static_cast<std::byte>(h.recordCheck >> 8U);
    out[12] = headerCheckOf(out.template first<headerSize - 1>());
}

// The header at the start of `in`, if it is one (magic, channel, length, header check). The record check and the
// record's markers are the caller's, once it has the record (recordValid).
constexpr bool decode(std::span<std::byte const,
                                headerSize> in,
                      Header&               h) {
    if(in[0] != magic) { return false; }
    if(headerCheckOf(in.template first<headerSize - 1>()) != in[12]) { return false; }
    h.channel  = std::to_integer<std::uint8_t>(in[1]);
    h.length   = static_cast<std::uint16_t>(std::to_integer<unsigned>(in[2])
                                            | (std::to_integer<unsigned>(in[3]) << 8U));
    h.sequence = 0;
    for(std::size_t i = 0; i != 4; ++i) {
        h.sequence |= std::to_integer<std::uint32_t>(in[4 + i]) << (8U * i);
    }
    h.run         = static_cast<std::uint16_t>(std::to_integer<unsigned>(in[8])
                                               | (std::to_integer<unsigned>(in[9]) << 8U));
    h.recordCheck = static_cast<std::uint16_t>(std::to_integer<unsigned>(in[10])
                                               | (std::to_integer<unsigned>(in[11]) << 8U));
    if(h.channel == helloChannel) { return h.length == helloSize; }
    return h.channel < maxChannels && (h.length == 0 || (h.length >= 2 && h.length <= maxRecord));
}

constexpr bool recordValid(Header const&              h,
                           std::span<std::byte const> record) {
    if(record.size() != h.length) { return false; }
    if(h.length == 0) { return h.recordCheck == 0; }   // a marker
    if(h.channel == helloChannel) { return recordCheckOf(record) == h.recordCheck; }
    return (record.front() == recordStart || record.front() == recordStartChecked)
        && record.back() == recordEnd && recordCheckOf(record) == h.recordCheck;
}
}   // namespace UsbLog::Wire
