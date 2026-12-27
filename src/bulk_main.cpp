// usb_playground bulk: a vendor bulk device with an IN-only stream interface, the picotool
// reset interface and the MS OS 2.0 descriptors for WinUSB. The host tool `usbstress` drives it
// through the vendor requests of TestControl.
#include "HWConfig.hpp"
//
#include "FastIn.hpp"
#include "StressApp.hpp"
#include "TestControl.hpp"
#include "UsbStack.hpp"
#include "UsbStressProtocol.hpp"

#include <cstddef>
#include <cstdint>
#include <kvasir/StartUp/StartUp.hpp>

// The reset interface reboots from inside the USB interrupt; the pause lets its log line reach the
// printer first, so a reboot a host tool asked for is told apart from a power or bus event.
struct LetLogDrain {
    void operator()() const {
        Runtime::Guard::
          plannedReset();   // a reboot a host asked for: the boot guard does not count it
        for(std::uint32_t i = 0; i < 20'000'000U; ++i) { asm volatile("nop"); }
    }
};

template<typename C, typename Cfg, typename D, std::size_t I, std::size_t E>
using ResetInterface = Stack::ResetInterface<C, Cfg, D, I, E, LetLogDrain>;

struct UsbConfig {
    static constexpr auto manufacturerString = "Kvasir usb_playground";
    static constexpr auto productString      = "usb_playground bulk " USB_PLAYGROUND_BOARD_NAME;
    static constexpr auto serialNumberString = []() { return HW::serialNumberString(); };
    static constexpr auto productVersionBcd  = 0x0100;
    static constexpr auto vendorId           = UsbStress::vendorId;
    static constexpr auto productId          = UsbStress::bulkProductId;
    // The largest message is the board's (RAM decides it), and the stack's buffers follow it.
    static constexpr std::size_t sendBufferSize = HW::maxMessage;
    static constexpr std::size_t recvBufferSize = HW::maxMessage;
};

using Usb = Stack::BulkDevice<Clock,
                              UsbConfig,
                              Kvasir::USB::SimpleBulk::InMixin,
                              ResetInterface,
                              Kvasir::USB::WinUsb::Mixin,
                              FastIn::Mixin,
                              Kvasir::USB::SimpleBulk::StreamMixin,
                              TestControl::Mixin>;

using MeteredUsb = CpuMeter::Device<Usb, Stack::Backend<Clock, UsbConfig>::template Isr>;

using Startup = Kvasir::Startup::Startup<HW::ClockSettings,
                                         Clock,
                                         HW::ComBackend,
                                         Runtime,
                                         Kvasir::StackUsage,
                                         HW::PinConfig,
                                         MeteredUsb>;

int main() {
    HW::pauseWatchdogForDiagnostics();

    UC_LOG_I("usb_playground bulk on {}", HW::Board::name);
    static_cast<void>(Usb::selfTest());
    // Each interface is addressed by its own type: a device with several bulk interfaces has
    // several bases with the same member names.
    using Data       = Kvasir::USB::SimpleBulk::Mixin<Clock, UsbConfig, Usb, 0, 1>;
    using Stream     = Kvasir::USB::SimpleBulk::InMixin<Clock, UsbConfig, Usb, 1, 2>;
    using ByteStream = Kvasir::USB::SimpleBulk::StreamMixin<Clock, UsbConfig, Usb, 4, 5>;
    StressApp<Usb, Data, Stream, ByteStream, true>::run<Startup>();
}

template struct Kvasir::Startup::Start<Startup>;
