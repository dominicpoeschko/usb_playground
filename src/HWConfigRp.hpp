#pragma once
// HWConfig.hpp for the RP2040 / RP2350 boards: included by it, after the board header.
// The log sink and clock are in the board target's config header (config/kvasir_config_<board>.hpp, CMakeLists.txt),
// read by uc_log.hpp before anything else; every other header in any order.
#include "UsbStressProtocol.hpp"

#include <chip/chip.hpp>
#include <chip/rp_common/SerialNumber.hpp>
#include <chip/rp_common/usb.hpp>
#include <kvasir/Runtime/BootLog.hpp>
#include <kvasir/Runtime/StackUsage.hpp>
#include <kvasir/Runtime/Standard.hpp>
#include <kvasir/Util/Trace.hpp>
#include <uc_log/uc_log.hpp>

namespace HW {
using ComBackend    = uc_log::ComBackend<uc_log::Tag::User>;
using ClockSettings = Kvasir::DefaultClockSettings::Settings<clockSpeedValue, crystalSpeed>;

namespace Pin {
    using led = decltype(makePinLocation(Kvasir::Io::port0, Kvasir::Io::pin25));
}   // namespace Pin

struct PinConfig {
    static constexpr auto powerClockEnable
      = list(clear(Kvasir::Peripheral::RESETS::Registers<>::RESET::io_bank0),
             clear(Kvasir::Peripheral::RESETS::Registers<>::RESET::pads_bank0));

    static constexpr auto initStepPinConfig = list(makeOutput(Pin::led{}));
};
}   // namespace HW

namespace HW {
// The largest message, and the size of the stack's send and receive buffers (UsbStressProtocol.hpp).
inline constexpr std::uint16_t maxMessage = UsbStress::defaultMaxMessage;

// The USB serial number string: the flash's unique id.
inline auto serialNumberString() { return Kvasir::serialNumberString(); }

// Whether the controller sees the bus suspended, for the suspend counter.
inline bool usbSuspended() {
    return get<0>(apply(read(Kvasir::Peripheral::USB::Registers<0>::SIE_STATUS::suspended))) != 0;
}

// DIAGNOSTIC: the bootrom leaves the watchdog armed, so a bkpt (an assert or a fault) locks the
// core and the watchdog resets the chip about a millisecond later, before the log printer has read
// the RTT buffer - every crash looks like a silent reboot. Paused so a crash stays put and its log
// line can be read.
inline void pauseWatchdogForDiagnostics() {
    apply(clear(Kvasir::Peripheral::WATCHDOG::Registers<>::CTRL::enable));
}
}   // namespace HW

using Clock = HW::SystickClock;
// the fault handler, the stack protector, a boot-loop guard and the boot report (kvasir/Runtime/Standard.hpp)
using Runtime = Kvasir::Runtime::Standard<Clock>;
