#pragma once
// The USB stack this build runs on: kvasir_devices' device on the chip package's backend - the
// RP2040 / RP2350 one or, on the samd21 board, the SAM one.
#include <cstddef>
#include <kvasir/Devices/USB/CdcAcm.hpp>
#include <kvasir/Devices/USB/SimpleBulk.hpp>
#include <kvasir/Devices/USB/VendorReset.hpp>
#include <kvasir/Devices/USB/WinUsb.hpp>

#ifdef USB_PLAYGROUND_CHIP_SAM
    #include <chip/atsam_common/usb/Backend.hpp>
    #include <core/SystemControl.hpp>

namespace Stack {
template<typename Clock, typename Config>
using Backend = Kvasir::USB::Sam::Backend<Clock, Config>;

// The reset interface, so that the device has the same interfaces on every chip. The SAM D21 has
// no bootloader in ROM, so both requests restart the application.
struct ResetActions {
    [[noreturn]] static void bootloader() { reboot(); }

    [[noreturn]] static void reboot() {
        apply(Kvasir::SystemControl::SystemReset{});
        while(true) {}
    }
};
}   // namespace Stack
#else
    #include <chip/rp_common/usb/backend.hpp>
    #include <chip/rp_common/usb/resetInterface.hpp>

namespace Stack {
template<typename Clock, typename Config>
using Backend = Kvasir::USB::Rp::Backend<Clock, Config>;

using ResetActions = Kvasir::USB::Rp::ResetActions;
}   // namespace Stack
#endif

namespace Stack {
template<typename Clock,
         typename Config,
         template<typename, typename, typename, std::size_t, std::size_t> class... Mixins>
using CdcAcmDevice = Kvasir::USB::CdcAcm<Backend, Clock, Config, Mixins...>;

template<typename Clock,
         typename Config,
         template<typename, typename, typename, std::size_t, std::size_t> class... Mixins>
using BulkDevice = Kvasir::USB::Bulk<Backend, Clock, Config, Mixins...>;

template<typename C, typename Cfg, typename D, std::size_t I, std::size_t E, typename BeforeReboot>
using ResetInterface
  = Kvasir::USB::VendorReset::Mixin<C, Cfg, D, I, E, ResetActions, BeforeReboot, BeforeReboot>;
}   // namespace Stack
