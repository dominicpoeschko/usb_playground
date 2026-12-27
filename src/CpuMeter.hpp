#pragma once
// What the USB work costs the core, counted so that the host can put a percentage next to a
// data rate (the `cpu` suite of usbstress): the interrupt's entries and the cycles spent in it,
// and the main loop's idle turns.
//
// The cycles come from the SysTick counter, which is the Clock of every board here and counts
// core clock cycles on the processor clock (cortex_common/Systick.hpp: reload 2^24 - 1, so it
// wraps every 349 ms at 48 MHz - an interrupt is far shorter). It is there on a Cortex-M0+ as
// well, which has no DWT cycle counter (the SAM D21's DWT has comparators and PCSR only), and a
// read is one load, where Clock::now() pairs the counter with its overruns in 64 bits.
// Kvasir::Startup::IsrProfiler was not used for that reason: its record() is a dozen atomics, two
// of them 64 bit, which on a Cortex-M0+ costs more than the interrupt it would measure.
//
// Plain volatile words: one writer each, read whole by the other side (a 32-bit load is atomic
// on these cores) and by `kvasir_bench.py peek` over the probe. They wrap - the host takes
// differences over windows of seconds (isrCycles: 28 s of nothing but interrupts at 150 MHz).
#include "core_peripherals/SYSTICK.hpp"
#include "kvasir/Register/Register.hpp"

#include <cstdint>

namespace CpuMeter {

struct State {
    static inline std::uint32_t volatile isrCount{};
    static inline std::uint32_t volatile isrCycles{};
    // Turns of the main loop that found nothing to do. One such turn always costs the same, so
    // their rate against the rate of an idle device is the share of the core that is left - what
    // the interrupt took included.
    static inline std::uint32_t volatile idleTurns{};
};

inline std::uint32_t cycleCounter() {
    return apply(read(Kvasir::Peripheral::SYSTICK::Registers<>::CVR::current));
}

// The interrupt's body with the meter around it. The counter counts down.
template<auto Body>
void meteredIsr() {
    std::uint32_t const enter = cycleCounter();
    Body();
    std::uint32_t const spent = (enter - cycleCounter()) & 0x00FF'FFFFU;
    State::isrCycles          = State::isrCycles + spent;
    State::isrCount           = State::isrCount + 1;
}

// The device as the Startup list takes it, with the meter around its interrupt: everything else is
// the device's own. IsrOf is the backend's Isr (the vector table entries for a handler).
template<typename Usb, template<auto> class IsrOf>
struct Device : Usb {
    using Isr = IsrOf<&meteredIsr<&Usb::runInterrupt>>;
};
}   // namespace CpuMeter
