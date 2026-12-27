// usb_playground tty: a CDC-ACM device (plus the picotool reset interface) whose data channel
// the host tool `usbstress` drives through the vendor requests of TestControl.
#include "HWConfig.hpp"
//
#include "HidEcho.hpp"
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
    static constexpr auto productString      = "usb_playground tty " USB_PLAYGROUND_BOARD_NAME;
    static constexpr auto serialNumberString = []() { return HW::serialNumberString(); };
    static constexpr auto productVersionBcd  = 0x0100;
    static constexpr auto vendorId           = UsbStress::vendorId;
    static constexpr auto productId          = UsbStress::ttyProductId;
    // The largest message is the board's (RAM decides it), and the stack's buffers follow it.
    static constexpr std::size_t sendBufferSize = HW::maxMessage;
    static constexpr std::size_t recvBufferSize = HW::maxMessage;
};

// WinUsb binds WinUSB to the reset interface (the only vendor interface here), so Windows shows
// no driverless device next to the COM port and picotool can reach it.
// Interface 3, endpoint 3: a HID interface next to the serial port (HidEcho.hpp), which the `hid`
// suite drives. The mixins in order: CDC-ACM 0, the reset interface 1, WinUSB 2, HID 3.
using Usb     = Stack::CdcAcmDevice<Clock,
                                    UsbConfig,
                                    ResetInterface,
                                    Kvasir::USB::WinUsb::Mixin,
                                    HidEcho::Mixin,
                                    TestControl::Mixin>;
using HidPoll = HidEcho::Poll<Usb::Function<3>>;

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
    UC_LOG_I("usb_playground tty on {}", HW::Board::name);
    static_cast<void>(Usb::selfTest());
    StressApp<Usb, Usb::Function<0>, void, void, false, HidPoll>::run<Startup>();
}

template struct Kvasir::Startup::Start<Startup>;
