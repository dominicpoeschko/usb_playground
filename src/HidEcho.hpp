#pragma once
// The playground's HID interface: a vendor-defined device whose 7-byte output report comes back
// as the tail of its next 8-byte input report, behind a counter. The host tool's `hid` suite
// drives it: what goes in over SET_REPORT has to come out of the interrupt endpoint.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <kvasir/Devices/USB/Hid.hpp>
#include <span>

namespace HidEcho {
inline constexpr std::size_t outputSize = 7;
inline constexpr std::size_t inputSize  = 8;

struct State {
    static inline std::array<std::byte, outputSize> last{};
    static inline std::atomic<bool>                 pending{false};
    static inline std::uint8_t                      counter{};
};

struct Traits {
    // Usage page 0xFF00 (vendor), usage 1, one collection: an 8-byte input report (usage 2) and a
    // 7-byte output report (usage 3), bytes 0 to 255, no report ids.
    static constexpr auto reportDescriptor = std::to_array<std::uint8_t>(
      {0x06, 0x00, 0xFF, 0x09,       0x01, 0xA1, 0x01,      0x15, 0x00,
       0x26, 0xFF, 0x00, 0x75,       0x08, 0x95, inputSize, 0x09, 0x02,
       0x81, 0x02, 0x95, outputSize, 0x09, 0x03, 0x91,      0x02, 0xC0});
    static constexpr std::size_t  inputReportSize = inputSize;
    static constexpr std::uint8_t pollIntervalMs  = 1;

    // From the USB interrupt: kept, and sent back from the main loop (poll()).
    static bool setReport(std::uint8_t type,
                          std::uint8_t,
                          std::span<std::byte const> data) {
        if(type != 2 || data.size() != outputSize) { return false; }
        std::ranges::copy(data, State::last.begin());
        State::pending = true;
        return true;
    }

    // GET_REPORT(input): the report as it would go out next.
    static std::size_t getReport(std::uint8_t type,
                                 std::uint8_t,
                                 std::span<std::byte> out) {
        if(type != 1) { return 0; }
        out[0] = std::byte{State::counter};
        std::ranges::copy(State::last, out.begin() + 1);
        return inputSize;
    }
};

template<typename C, typename Cfg, typename D, std::size_t I, std::size_t E>
using Mixin = Kvasir::USB::HID::Mixin<C, Cfg, D, I, E, Traits>;

// The main loop's part: Hid is the device's Function<> that is this mixin.
template<typename Hid>
struct Poll {
    static void poll() {
        if(!State::pending || !Hid::isReportReady()) { return; }
        std::array<std::byte, inputSize> report{};
        report[0] = std::byte{State::counter};
        std::ranges::copy(State::last, report.begin() + 1);
        if(Hid::sendReport(report)) {
            ++State::counter;
            State::pending = false;
        }
    }
};
}   // namespace HidEcho
