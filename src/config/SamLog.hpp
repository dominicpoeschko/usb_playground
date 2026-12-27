#pragma once
// The log of the SAM D21 board: the sink of the image's log kind and the SysTick clock.
// Needs the board header (HW::Board) first. USB_PLAYGROUND_LOG_OVER_USB / _MIXED are the image's log kind
// (CMakeLists.txt, per main). Never include uc_log/uc_log.hpp here.
#include "chip/atsam_common/DebuggerPresent.hpp"

#if USB_PLAYGROUND_LOG_OVER_USB
    // The log mains: the log goes out over the board's own USB (UsbLog.hpp), read by `usblog`; logmix sends every
    // record to RTT (read by the printer) as well, through uc_log's FanOutBackend - each sink whole-or-counted on its own.
    #include "../UsbLog.hpp"

namespace HW {
// 32 KB of RAM in all: a 4 KiB queue, records up to 256 bytes
using UsbLogSink = UsbLog::Backend<UsbLog::Config<UsbLog::ArmPlatform, 4096, 256>>;
}   // namespace HW

    #if USB_PLAYGROUND_LOG_MIXED
        #include "chip/WaitBounds.hpp"   // Register::CpuHzCeiling<Tag::User>: the loss policy's CPU ceiling

        #include <uc_log/FanOutBackend.hpp>
        #include <uc_log/RttLog.hpp>

namespace uc_log {
template<>
struct ComBackend<uc_log::Tag::User>
  : FanOutBackend<
      RttLog<Kvasir::Chip::DebuggerPresent,
             Rings<1024, 256>,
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
    #include <uc_log/RttLog.hpp>

namespace uc_log {
// 32 KB of RAM in all: the RTT buffers are a sixteenth of what the RP boards give them.
template<>
struct ComBackend<uc_log::Tag::User>
  : public uc_log::RttLog<Kvasir::Chip::DebuggerPresent, uc_log::Rings<1024, 256>> {};
}   // namespace uc_log
#endif

#include <kvasir/Log/SystickLogClock.hpp>
#include <uc_log/LogClock.hpp>

namespace HW {
static constexpr auto clockSpeedValue = 48'000'000;

using SystickClock = Kvasir::Log::SystickLogClock<clockSpeedValue>;
}   // namespace HW

namespace uc_log {
template<>
struct LogClock<uc_log::Tag::User> : public HW::SystickClock {};
}   // namespace uc_log
