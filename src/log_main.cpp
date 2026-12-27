// usb_playground log: the log goes out over the board's own USB, no J-Link needed (UsbLog.hpp). A vendor device with
// the log interface (bulk IN, bInterfaceProtocol 0x4C) and the picotool reset interface; read it with
//
//   build_host/usblog --catalog build_pico2/log_release_log_string_constants.json
//
// A soak for the host tool's counter check (`--expect-counter 'SOAK\|[TI]\|(\d+)'`), set over the probe with
// `kvasir_bench.py poke build_pico2 log_sanitize Soak::linesPerTurn 4` and `... Soak::isrPeriodUs 200`:
//   SOAK|T|n   from the main loop, Soak::linesPerTurn lines each turn       (channel 0)
//   SOAK|I|n   from a timer alarm interrupt every Soak::isrPeriodUs (RP)    (channel 1)
// and once a second STAT|... with what the device counted (UsbLog::ChannelStats), to compare with the host's counts.
#include "HWConfig.hpp"
//
#include "UsbLog.hpp"
#include "UsbLogWire.hpp"
#include "UsbStack.hpp"
#include "UsbStressProtocol.hpp"

#include <array>
#include <chrono>
#include <core/SystemControl.hpp>
#include <cstddef>
#include <cstdint>
#include <kvasir/StartUp/StartUp.hpp>
#include <kvasir/Util/Periodic.hpp>
#include <span>

#if !USB_PLAYGROUND_LOG_OVER_USB
    #error "the log main needs USB_PLAYGROUND_LOG_OVER_USB (CMakeLists.txt)"
#endif

using namespace std::chrono_literals;

// the USB sink itself (in logmix one of two sinks of the user backend)
using Log = HW::UsbLogSink;

// The reset interface reboots from inside the USB interrupt; nothing to wait for here (the log is in the queue, and
// the reboot ends this run's numbers - the host sees the restart).
struct NoWait {
    void operator()() const {
        Runtime::Guard::
          plannedReset();   // a reboot a host asked for: the boot guard does not count it
    }
};

template<typename C, typename Cfg, typename D, std::size_t I, std::size_t E>
using ResetInterface = Stack::ResetInterface<C, Cfg, D, I, E, NoWait>;

// The log: a byte stream device to host, nothing back.
template<typename C, typename Cfg, typename D, std::size_t I, std::size_t E>
using LogInterface
  = Kvasir::USB::SimpleBulk::Mixin<C, Cfg, D, I, E, false, false, UsbLog::Wire::interfaceProtocol>;

struct UsbConfig {
    static constexpr auto manufacturerString = "Kvasir usb_playground";
    static constexpr auto productString      = "usb_playground log " USB_PLAYGROUND_BOARD_NAME;
    static constexpr auto serialNumberString = []() { return HW::serialNumberString(); };
    static constexpr auto productVersionBcd  = 0x0100;
    static constexpr auto vendorId           = UsbStress::vendorId;
    static constexpr auto productId          = UsbStress::bulkProductId;
    // the endpoint's own ring: pump() refills it every turn
    static constexpr std::size_t sendBufferSize = HW::maxMessage;
};

using Usb = Kvasir::USB::Device<Stack::Backend,
                                Clock,
                                UsbConfig,
                                Kvasir::USB::DeviceClass::miscellaneous,
                                Kvasir::USB::DeviceClass::commonClass,
                                0,
                                1,
                                LogInterface,
                                ResetInterface>;

using LogStream = LogInterface<Clock, UsbConfig, Usb, 0, 1>;

namespace Soak {
// Set over the probe (kvasir_bench.py poke ... Soak::linesPerTurn 4); volatile: nothing in the image writes them.
inline std::uint32_t volatile linesPerTurn{0};
inline std::uint32_t volatile isrPeriodUs{0};

// What the soak sent, read over the probe (kvasir_bench.py peek) to compare with the host's count.
inline std::uint32_t threadSent{0};
inline std::uint32_t isrSent{0};

// A reset after `resetAfterLines` more soak lines (tools/usblog_scenarios.py): 1 SYSRESETREQ, 2 a chip reboot.
inline std::uint32_t volatile resetKind{0};
inline std::uint32_t volatile resetAfterLines{0};
}   // namespace Soak

// Levels and long signatures over USB: a scope whose floor compiles its info line out, and a deep template function
// whose long signature usblog shows shortened, as the printer does.
namespace LevelScope {
UC_LOG_SCOPE_MIN_LEVEL(warn);

inline void run() {
    UC_LOG_I("LEVEL|scoped info - compiled out, must never arrive");
    UC_LOG_W("LEVEL|scoped warn");
}
}   // namespace LevelScope

namespace Deep::Nested::Templates {
template<typename T, std::size_t N, typename... More>
struct Holder {
    static void say() { UC_LOG_I("SIG|long signature {} {}", N, sizeof...(More)); }
};
}   // namespace Deep::Nested::Templates

// NOLINTNEXTLINE(misc-use-anonymous-namespace) // usblog_scenarios.py matches this signature in its log lines
static void logLevelsAndSignatures() {
    UC_LOG_T("LEVEL|trace");
    UC_LOG_D("LEVEL|debug");
    UC_LOG_E("LEVEL|error");
    LevelScope::run();
    Deep::Nested::Templates::
      Holder<std::array<std::uint64_t, 7>, 42, int, char const*, std::span<std::byte const>>::say();
}

namespace {
[[noreturn]] void resetNow(std::uint32_t kind) {
    Runtime::Guard::plannedReset();   // the soak's own reset: the boot guard does not count it
#ifndef USB_PLAYGROUND_CHIP_SAM
    if(kind == 2) { Kvasir::Bootrom::reboot(); }
#endif
    static_cast<void>(kind);
    apply(Kvasir::SystemControl::SystemReset{});
    while(true) {}
}
}   // namespace

#ifndef USB_PLAYGROUND_CHIP_SAM
using TimerClock = Kvasir::Timer::TimerClockBase<HW::TimerClockConfig>;

void onSoakAlarm();
using SoakAlarm = Kvasir::Timer::Alarm<TimerClock, 0, &onSoakAlarm>;

void onSoakAlarm() {
    auto const period = Soak::isrPeriodUs;
    if(period == 0) {
        SoakAlarm::armIn(100ms);   // asleep until the probe sets a period
        return;
    }
    UC_LOG_I("SOAK|I|{}", Soak::isrSent);
    ++Soak::isrSent;
    SoakAlarm::armIn(std::chrono::microseconds{period});
}

using Startup = Kvasir::Startup::Startup<HW::ClockSettings,
                                         Clock,
                                         TimerClock,
                                         HW::ComBackend,
                                         Runtime,
                                         Kvasir::StackUsage,
                                         HW::PinConfig,
                                         Usb,
                                         SoakAlarm>;
#else
using Startup = Kvasir::Startup::Startup<HW::ClockSettings,
                                         Clock,
                                         HW::ComBackend,
                                         Runtime,
                                         Kvasir::StackUsage,
                                         HW::PinConfig,
                                         Usb>;
#endif

int main() {
    HW::pauseWatchdogForDiagnostics();
    UC_LOG_I("usb_playground log on {}: the log goes out on USB (protocol {:#04x})",
             HW::Board::name,
             UsbLog::Wire::interfaceProtocol);
    static_cast<void>(Usb::selfTest());
    logLevelsAndSignatures();
#if USB_PLAYGROUND_LOG_IMAGE_B
    // the second image: one more line, so its catalog and CRC differ from log's
    UC_LOG_I("IMAGE|B|this is the second image");
#elif USB_PLAYGROUND_LOG_MIXED
    UC_LOG_I("IMAGE|M|every record to RTT and to USB");
#else
    UC_LOG_I("IMAGE|A|this is the first image");
#endif
#ifndef USB_PLAYGROUND_CHIP_SAM
    SoakAlarm::armIn(100ms);
#endif

    Kvasir::Every<Clock> stat{1s};
    std::uint32_t        statLine{0};
    while(true) {
        Log::pump<LogStream>();
        for(std::uint32_t i = Soak::linesPerTurn; i != 0; --i) {
            UC_LOG_I("SOAK|T|{}", Soak::threadSent);
            ++Soak::threadSent;
            if(auto const kind = Soak::resetKind; kind != 0) {
                if(Soak::resetAfterLines == 0) { resetNow(kind); }
                Soak::resetAfterLines = Soak::resetAfterLines - 1;
            }
        }
        if(stat.due()) {
            Log::hello();   // a reader that joins mid-run learns the image within a second
            auto const& t = Log::stats[0];
            auto const& r = Log::stats[1];
            UC_LOG_I(
              "STAT|{}|thread committed={} dropped={} tooBig={}|isr committed={} dropped={} "
              "tooBig={}|"
              "queued={} pumped={}",
              statLine,
              t.committed,
              t.dropped,
              t.tooBig,
              r.committed,
              r.dropped,
              r.tooBig,
              Log::queued(),
              Log::pumped);
            ++statLine;
        }
        Runtime::StackProtector::turn();
        Runtime::Guard::turn();   // the boot guard: a run this long is healthy
        Startup::runChipEntries<Kvasir::Hook::MainLoop>();   // RP: the degraded boot's switch-up
    }
}

template struct Kvasir::Startup::Start<Startup>;
