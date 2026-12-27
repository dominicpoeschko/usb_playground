#pragma once
// The log of the RP boards (pico, pico2): the sink of the image's log kind and the SysTick clock.
// Needs the board header (HW::Board) first. USB_PLAYGROUND_LOG_OVER_USB / _MIXED are the image's log kind
// (CMakeLists.txt, per main). Never include uc_log/uc_log.hpp here.
#if USB_PLAYGROUND_LOG_OVER_USB
    // The log mains: the log goes out over the board's own USB (UsbLog.hpp), read by `usblog`; logmix sends every
    // record to RTT (read by the printer) as well, through uc_log's FanOutBackend - each sink whole-or-counted on its own.
    #include "../UsbLog.hpp"

namespace HW {
using UsbLogSink = UsbLog::Backend<UsbLog::Config<UsbLog::ArmPlatform, 16384, 256>>;
}   // namespace HW

    #if USB_PLAYGROUND_LOG_MIXED
        #include <chip/rp_common/WaitBounds.hpp>   // Register::CpuHzCeiling<Tag::User>: the loss policy's CPU ceiling
        #include <uc_log/AlwaysAttached.hpp>
        #include <uc_log/FanOutBackend.hpp>
        #include <uc_log/RttLog.hpp>

namespace uc_log {
template<>
struct ComBackend<uc_log::Tag::User>
  : FanOutBackend<
      RttLog<AlwaysAttached,
             Rings<16384>,
             IsrPolicy::MaskedRecord,
             LossPolicy::Counted<Kvasir::Register::CpuHzCeiling<Kvasir::Tag::User>::value>>,
      HW::UsbLogSink> {};
}   // namespace uc_log
    #else
namespace uc_log {
template<>
struct ComBackend<uc_log::Tag::User> : HW::UsbLogSink {};
}   // namespace uc_log
    #endif
#else
    #include <uc_log/AlwaysAttached.hpp>
    #include <uc_log/RttLog.hpp>

namespace uc_log {
static constexpr auto rttBufferSize = 16384;

template<>
struct ComBackend<uc_log::Tag::User>
  : public uc_log::RttLog<uc_log::AlwaysAttached,
                          uc_log::Rings<rttBufferSize>,
                          uc_log::IsrPolicy::MaskedRecord> {};
}   // namespace uc_log
#endif

#include <kvasir/Log/SystickLogClock.hpp>
#include <uc_log/LogClock.hpp>

namespace HW {
static constexpr auto clockSpeedValue
  = Kvasir::PinConfig::isRp2040(Kvasir::Chip::part) ? 125'000'000 : 150'000'000;
static constexpr auto crystalSpeed = Board::crystalHz;

using SystickClock = Kvasir::Log::SystickLogClock<clockSpeedValue>;

// TIMER0, 1 us: the log main's interrupt load (an alarm). The tick generator counts clk_ref, the crystal.
struct TimerClockConfig {
    static constexpr unsigned instance    = 0;
    static constexpr auto     tickClockHz = crystalSpeed;
};
}   // namespace HW

namespace uc_log {
template<>
struct LogClock<uc_log::Tag::User> : public HW::SystickClock {};
}   // namespace uc_log
