#pragma once
// HWConfig.hpp for the SAM D21: included by it, after the board header.
// The log sink and clock are in the board target's config header (config/kvasir_config_<board>.hpp, CMakeLists.txt),
// read by uc_log.hpp before anything else; every other header in any order.
#include "UsbStressProtocol.hpp"

#include <array>
#include <chip/atsam_common/Serial_Number.hpp>
#include <chip/atsam_common/usb/Backend.hpp>
#include <chip/chip.hpp>
#include <kvasir/Runtime/BootLog.hpp>
#include <kvasir/Runtime/StackUsage.hpp>
#include <kvasir/Runtime/Standard.hpp>
#include <kvasir/Util/StaticString.hpp>
#include <kvasir/Util/Trace.hpp>
#include <uc_log/uc_log.hpp>

namespace HW {
using ComBackend = uc_log::ComBackend<uc_log::Tag::User>;

// 48 MHz for the CPU and the USB out of the DFLL48M in USB clock recovery mode, no crystal
// (chip/DFLL.hpp), through chip_atsamd21's Tree (chip/ClockTree.hpp): generator 0 undivided
// (GENDIV.DIV 1, DS40001882 15.8.4: 0 and 1 both "not divided"), the flash wait states for 48 MHz
// at 2.7 V to 3.63 V (SAM D21 Table 37-42, chip/ClockLimits.hpp): 1, and GCLK_USB from generator 0
// (32.5.3) - the same clock tree as samd21_bench, where it is explained.
struct ClockSettings {
    using Tree = Kvasir::Clocks::Sam::Tree<{.cpu  = clockSpeedValue,
                                            .kind = Kvasir::Clocks::Sam::Source::dfllUsbRecovery}>;
    static_assert(Tree::waitStates == 1,
                  "the expected wait states");

    // What SysTick and the USB backend claim (chip/atsam_common/Clocks.hpp): the CPU's clock and
    // GCLK_USB at 48 MHz, both from the Tree.
    using Provides = Tree::Provides;

    static void coreClockInit() { Tree::coreClockInit(); }

    // nothing beyond the core clock (Startup calls it)
    static void peripheryClockInit() {}
};

namespace Pin {
    // PLACEHOLDER: PA17, the LED of the Arduino Zero / Feather M0 family.
    using led = decltype(makePinLocation(Kvasir::Io::portA, Kvasir::Io::pin17));
}   // namespace Pin

struct PinConfig {
    static constexpr auto initStepPinConfig = list(makeOutput(Pin::led{}));
};

// A quarter of what the RP boards use: three bulk interfaces with a send ring of twice this and a
// receive queue of this each, plus StressApp's five buffers, have to fit 32 KB with the stack.
inline constexpr std::uint16_t maxMessage = 1024;

// The USB serial number string: the chip's 128-bit serial number, in hex (the chip's own, as on the RP boards).
inline auto serialNumberString() { return Kvasir::serialNumberString(); }

// Whether the controller sees the bus suspended: its state machine says so (FSMSTATUS.FSMSTATE).
inline bool usbSuspended() {
    using Regs = Kvasir::USB::Sam::Traits::Regs;
    return apply(read(Regs::FSMSTATUS::fsmstate)) == Regs::FSMSTATUS::FSMSTATEValC::suspend;
}

// Nothing to pause: the SAM D21's watchdog is off after a reset unless the user row's WDT Enable
// fuse is set, whose default is 0 (datasheet DS40001882, table 10-7, bit 25).
inline void pauseWatchdogForDiagnostics() {}
}   // namespace HW

using Clock = HW::SystickClock;
// the fault handler, the stack protector, a boot-loop guard and the boot report (kvasir/Runtime/Standard.hpp)
using Runtime = Kvasir::Runtime::Standard<Clock>;
