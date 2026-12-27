#pragma once
// What the suites share: reporting, opening the device and its channels, echo and pattern checks,
// and a look at the device after a failure.
#include "Channel.hpp"
#include "Suites.hpp"
#include "UsbDevice.hpp"
#include "UsbStressProtocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace usbstress {
using UsbStress::Mode;

// ---- reporting ---------------------------------------------------------------------------

struct Report {
    int failures{};

    void pass(std::string_view what) { std::println("  PASS  {}", what); }

    // Not run here, and not a failure: the reason says what is missing.
    void skip(std::string_view what,
              std::string_view why) {
        std::println("  SKIP  {}: {}", what, why);
    }

    void fail(std::string_view what,
              std::string_view why) {
        ++failures;
        std::println("  FAIL  {}: {}", what, why);
    }

    // Runs one check; a thrown exception is its failure.
    void check(std::string_view                                   what,
               std::function<std::optional<std::string>()> const& body) {
        if(!onlyChecks.empty() && !what.contains(onlyChecks)) { return; }
        try {
            if(auto const why = body()) {
                fail(what, *why);
            } else {
                pass(what);
            }
        } catch(std::exception const& e) { fail(what, e.what()); }
    }
};

inline std::optional<std::string> expectEq(std::string_view what,
                                           auto const&      got,
                                           auto const&      want) {
    if(got == want) { return std::nullopt; }
    return std::format("{} is {}, expected {}", what, got, want);
}

// ---- the device ----------------------------------------------------------------------------

// The largest message the device under test takes or sends (Stats::maxMessage): 4096 bytes on the
// RP boards, less where RAM is short. Read whenever the device is opened; every size in the suites
// that means "a whole buffer" is this.
inline std::size_t maxMessage = UsbStress::defaultMaxMessage;

// Which build the device under test is running (Stats::variant), read with it.
inline UsbStress::Variant deviceVariant = UsbStress::Variant::unknown;

// What the throughput suite holds a device to, in MiB/s. The floor is there to catch a device
// that stalls per packet, not to measure a host, so it sits well under the slowest healthy run of
// that board in that build - and per build, because the sanitize one (UBSan, the integer checks,
// libc++ hardening) costs a Cortex-M0+ about 3.5x:
//
//   board   build         measured in / out / echo      floor
//   pico2   sanitize      1.10 / 0.90 / 0.55            0.2
//   samd21  release_log   0.411 / 0.175 / 0.211         0.15
//   samd21  sanitize      0.118 / 0.042 / 0.060         0.03
//   feather sanitize      0.891 / 0.183 / 0.278         0.1
//   feather release_log   0.900 / 0.202 / 0.408         0.1
//
// "feather" is i2c_testing's combo (src/Combo.hpp there): the same device in the loop of the whole
// I2C bench, 337 KB of code. Host to device is paced by the USB interrupt, which takes ~4400 cycles
// there against ~800 in this repository's image (the flash cache; 2026-09-23, the `cpu` suite) - so
// it re-arms OUT late and a frame carries ~3 packets. Not a per-packet stall, which is what the
// floor catches.
//
// The SAM D21 numbers are of 2026-09-20, the day the board first ran: 48 MHz, and every byte goes
// through the stack's receive queue and the suite's checksum.
inline double throughputFloor(std::string_view   board,
                              UsbStress::Variant variant) {
    bool const instrumented
      = variant == UsbStress::Variant::sanitize || variant == UsbStress::Variant::debug;
    if(board == "samd21") { return instrumented ? 0.03 : 0.15; }
    if(board == "feather") { return 0.1; }
    return 0.2;
}

inline Device open(Context const&            ctx,
                   Options const&            o,
                   std::chrono::milliseconds wait = 5s) {
    auto const deadline = std::chrono::steady_clock::now() + wait;
    while(true) {
        if(auto dev = Device::find(ctx, o.main, o.board)) {
            if(auto const s = dev->stats(); s.maxMessage != 0) {
                maxMessage    = s.maxMessage;
                deviceVariant = static_cast<UsbStress::Variant>(s.variant);
            }
            return std::move(*dev);
        }
        if(std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error{std::format(
              "device not found: usb_playground {} {} ({:04x}:{:04x})",
              name(o.main),
              o.board,
              UsbStress::vendorId,
              o.main == Main::tty ? UsbStress::ttyProductId : UsbStress::bulkProductId)};
        }
        std::this_thread::sleep_for(100ms);
    }
}

// The data channel as a user would open it: cdc_acm's tty for tty, libusb for bulk.
inline std::unique_ptr<Channel> userChannel(Device& dev) {
    if(dev.main() == Main::tty) {
        // udev recreates the link a moment after cdc_acm is bound again.
        auto       path     = ttyPath(dev.serial());
        auto const deadline = std::chrono::steady_clock::now() + 5s;
        while(!path && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(100ms);
            path = ttyPath(dev.serial());
        }
        if(!path) {
            throw std::runtime_error{"no /dev/serial/by-id entry for serial " + dev.serial()};
        }
        return std::make_unique<TtyChannel>(*path);
    }
    dev.claimData();
    auto const l = dev.layout();
    return std::make_unique<UsbChannel>(dev, l.outEndpoint, l.inEndpoint);
}

// Raw libusb access to the data endpoints, for halt clears and reconfiguration.
inline std::unique_ptr<Channel> rawChannel(Device& dev) {
    dev.claimData();
    auto const l = dev.layout();
    return std::make_unique<UsbChannel>(dev, l.outEndpoint, l.inEndpoint);
}

inline std::vector<std::byte> randomBytes(std::mt19937& rng,
                                          std::size_t   n) {
    std::uniform_int_distribution<int> dist{0, 255};
    std::vector<std::byte>             v(n);
    for(auto& b : v) { b = static_cast<std::byte>(dist(rng)); }
    return v;
}

// The source pattern, which the device checks as it arrives: a host-to-device test that sends it
// gets told where a stream broke, not only that the checksum differs.
inline std::vector<std::byte> patternBytes(std::size_t n) {
    std::vector<std::byte> v(n);
    UsbStress::fillPattern(v, 0);
    return v;
}

// What the device made of a host-to-device transfer of patternBytes().
inline std::optional<std::string> checkReceived(UsbStress::Stats const& s,
                                                std::uint32_t           expectedAdler) {
    if(s.rxFirstBadOffset != UsbStress::noMismatch) {
        return std::format("the pattern broke at byte {}: {:#04x} arrived where {:#04x} belonged",
                           std::uint32_t{s.rxFirstBadOffset},
                           std::uint8_t{s.rxBadGot},
                           std::uint8_t{s.rxBadExpected});
    }
    return expectEq("Adler-32", std::uint32_t{s.rxAdler}, expectedAdler);
}

// One message out and back in mode echo. nullopt on success. Over libusb the echo is read
// while the message is still being written: the device echoes what it has and would otherwise
// wait for the host, which is waiting for the device to take the rest.
inline std::optional<std::string> echoOnce(Channel&                   ch,
                                           std::span<std::byte const> message) {
    ch.transferLeftOpen = false;
    std::vector<std::byte> back(message.size());
    std::size_t            got     = 0;
    std::size_t            written = 0;
    if(ch.concurrent()) {
        std::jthread reader{[&] { got = ch.readExactly(back, 2s); }};
        written = ch.write(message, 2s);
    } else {
        written = ch.write(message, 2s);
        if(written == message.size()) { got = ch.readExactly(back, 2s); }
    }
    if(written != message.size()) {
        return std::format("{} of {} bytes written", written, message.size());
    }
    if(got != message.size()) {
        // Where what did arrive stops being the message tells a lost packet from a late one.
        auto const        arrived = std::span{back}.first(got);
        std::size_t const same
          = static_cast<std::size_t>(std::ranges::mismatch(arrived, message).in1 - arrived.begin());
        // A lost packet shows as the message with a hole in it.
        bool const hole = std::ranges::equal(arrived.subspan(same),
                                             message.subspan(same + (message.size() - got)));
        return std::format(
          "{} of {} bytes echoed, the first {} of them right{}{}",
          got,
          message.size(),
          same,
          hole ? ", the rest right too: the bytes in between are missing" : "",
          ch.transferLeftOpen
            ? " (a read timed out on a full packet: no zero-length packet ended it)"
            : "");
    }
    auto const mismatch = std::ranges::mismatch(back, message);
    if(mismatch.in1 != back.end()) {
        return std::format("echo differs at byte {} of {}",
                           mismatch.in1 - back.begin(),
                           message.size());
    }
    return std::nullopt;
}

// Reads the source pattern up to byte `total`, from byte `from` of it on.
inline std::optional<std::string> readPattern(Channel&      ch,
                                              std::uint64_t total,
                                              std::uint64_t from = 0) {
    std::array<std::byte, 16384> buffer{};
    std::uint64_t                got = from;
    ch.transferLeftOpen              = false;
    while(got < total) {
        std::size_t const n = ch.readSome(std::span{buffer}.first(static_cast<std::size_t>(
                                            std::min<std::uint64_t>(buffer.size(), total - got))),
                                          2s);
        if(n == 0) { return std::format("stalled after {} of {} bytes", got, total); }
        for(std::size_t i = 0; i < n; ++i) {
            if(buffer[i] != UsbStress::patternByte(got + i)) {
                return std::format("pattern broken at byte {}", got + i);
            }
        }
        got += n;
    }
    if(ch.transferLeftOpen) {
        return "a read timed out on a full packet: no zero-length packet ended the message";
    }
    return std::nullopt;
}

inline std::optional<std::string> healthy(Device const& dev) {
    auto const s = dev.stats();
    if(s.sendRejected != 0 || s.sendStalls != 0) {
        return std::format("device counted {} rejected sends and {} stalled sends",
                           std::uint32_t{s.sendRejected},
                           std::uint32_t{s.sendStalls});
    }
    return std::nullopt;
}

// Kvasir::PM::ResetCause, in its declaration order - the RP2040 / RP2350 one. A SAM D21 counts
// differently (por, bod12, bod33, ext, wdt, syst), so its causes print under the wrong names.
constexpr std::string_view resetCauseName(std::uint8_t cause) {
    static constexpr std::array<std::string_view, 11> names{"watchdog_force",
                                                            "watchdog_timer",
                                                            "rescue",
                                                            "dp_reset_req",
                                                            "core_reset",
                                                            "glitch_detect",
                                                            "bor",
                                                            "por",
                                                            "run_low",
                                                            "swcore_pd",
                                                            "unknown"};
    return cause < names.size() ? names[cause] : "?";
}

// After a failure: whether the device is still there and whether it was reset meanwhile.
inline std::string postMortem(Context const& ctx,
                              Options const& o) {
    std::this_thread::sleep_for(1s);
    auto const dev = Device::find(ctx, o.main, o.board);
    if(!dev) { return "device gone"; }
    try {
        auto const          s       = dev->stats();
        std::uint32_t const uptime  = s.uptimeMs;
        auto const          suiteMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - suiteStart)
                                        .count();
        if(uptime < suiteMs) {
            return std::format("THE CHIP WAS RESET meanwhile: uptime {} ms, reset cause {}",
                               uptime,
                               resetCauseName(s.resetCause));
        }
        return std::format(
          "device answers, not reset: uptime {} s, it counted {} bytes in and {} "
          "out, {} rejected sends",
          uptime / 1000,
          std::uint32_t{s.rxBytes},
          std::uint32_t{s.txBytes},
          std::uint32_t{s.sendRejected});
    } catch(std::exception const& e) { return std::string{"device present, "} + e.what(); }
}

inline int setConfiguration(Device& dev,
                            int     value) {
    dev.releaseAll();
    return libusb_set_configuration(dev.handle(), value);
}

inline std::uint16_t le16(std::span<std::byte const> d,
                          std::size_t                at) {
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(d[at])
                                      | (std::to_integer<unsigned>(d[at + 1]) << 8U));
}

// A board in the bootrom's USB boot mode: bus and address for picotool.
inline std::optional<std::pair<int,
                               int>>
findBootsel(Context const& ctx) {
    libusb_device**                    list  = nullptr;
    ssize_t const                      count = libusb_get_device_list(ctx.get(), &list);
    std::optional<std::pair<int, int>> found;
    for(ssize_t i = 0; i < count && !found; ++i) {
        libusb_device_descriptor d{};
        if(libusb_get_device_descriptor(list[i], &d) == 0 && d.idVendor == 0x2e8a
           && (d.idProduct == 0x0003 || d.idProduct == 0x000f))
        {
            found.emplace(libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]));
        }
    }
    libusb_free_device_list(list, 1);
    return found;
}

// The command line of `picotool reboot` for the board at this bus and address.
inline std::vector<std::string> picotoolReboot(std::vector<std::string> const& how,
                                               std::pair<int,
                                                         int> const&           at) {
    std::vector<std::string> command{"picotool", "reboot"};
    command.insert(command.end(), how.begin(), how.end());
    command.insert(command.end(),
                   {"--bus", std::to_string(at.first), "--address", std::to_string(at.second)});
    return command;
}

// The suites of RealWorldSuites.cpp.
int suiteBusReset(Context const&,
                  Options const&);
int suiteCtrlStorm(Context const&,
                   Options const&);
int suiteDuplex(Context const&,
                Options const&);
int suiteCpu(Context const&,
             Options const&);
int suiteFast(Context const&,
              Options const&);
int suiteThroughput(Context const&,
                    Options const&);
int suiteTtyReopen(Context const&,
                   Options const&);
int suiteBadRequests(Context const&,
                     Options const&);
int suitePicotool(Context const&,
                  Options const&);
int suiteSuspend(Context const&,
                 Options const&);
int suiteUnplug(Context const&,
                Options const&);
}   // namespace usbstress
