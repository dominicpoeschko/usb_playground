#pragma once
// The playground's own USB mixin: no interface, no endpoint, only the vendor requests of
// UsbStressProtocol.hpp on EP0. It runs in the USB interrupt and only hands values over to the
// main loop (TestControl::State); the loop owns the data channel.
#include "CpuMeter.hpp"
#include "UsbStack.hpp"
#include "UsbStressProtocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace TestControl {

struct State {
    static inline std::atomic<UsbStress::Mode> mode{UsbStress::Mode::idle};
    static inline std::atomic<std::uint32_t>   length{};
    static inline std::atomic<bool>            modeChanged{};
    static inline std::atomic<bool>            resetRequested{};

    // Written by the main loop, read by GET_STATS in the interrupt.
    static inline std::atomic<std::uint32_t> rxBytes{};
    static inline std::atomic<std::uint32_t> rxAdler{1};
    static inline std::atomic<std::uint32_t> txBytes{};
    static inline std::atomic<std::uint32_t> streamTxBytes{};
    static inline std::atomic<std::uint32_t> sendRejected{};
    static inline std::atomic<std::uint32_t> sendStalls{};
    static inline std::atomic<std::uint32_t> pendingSend{};

    static inline std::atomic<std::uint32_t> uptimeMs{};
    static inline std::atomic<std::uint8_t>  resetCause{};
    static inline std::atomic<std::uint32_t> suspendCount{};
    static inline std::atomic<std::uint32_t> fastTxBytes{};
    static inline std::atomic<std::uint32_t> streamWritten{};
    static inline std::atomic<std::uint32_t> inState{};
    static inline std::atomic<std::uint32_t> rxFirstBadOffset{UsbStress::noMismatch};
    static inline std::atomic<std::uint8_t>  rxBadExpected{};
    static inline std::atomic<std::uint8_t>  rxBadGot{};

    // Written by the interrupt.
    static inline std::atomic<std::uint32_t> busResets{};
    static inline std::atomic<std::uint32_t> configuredEvents{};
    static inline std::atomic<std::uint32_t> deconfigured{};

    // Which build this is: the CMake variant name, passed in by usb_playground's CMakeLists.
    // The host holds a device to the throughput floors of its board AND its build.
    static constexpr auto variant = UsbStress::variantFromName(USB_PLAYGROUND_VARIANT);
    static_assert(variant != UsbStress::Variant::unknown,
                  "USB_PLAYGROUND_VARIANT is not one of the four build variants");

    static UsbStress::Stats snapshot() {
        return UsbStress::Stats{.rxBytes          = rxBytes,
                                .rxAdler          = rxAdler,
                                .txBytes          = txBytes,
                                .streamTxBytes    = streamTxBytes,
                                .sendRejected     = sendRejected,
                                .sendStalls       = sendStalls,
                                .busResets        = busResets,
                                .configuredEvents = configuredEvents,
                                .deconfigured     = deconfigured,
                                .pendingSend      = pendingSend,
                                .mode             = static_cast<std::uint16_t>(mode.load()),
                                .uptimeMs         = uptimeMs,
                                .resetCause       = resetCause,
                                .suspendCount     = suspendCount,
                                .fastTxBytes      = fastTxBytes,
                                .streamWritten    = streamWritten,
                                .inState          = inState,
                                .rxFirstBadOffset = rxFirstBadOffset,
                                .rxBadExpected    = rxBadExpected,
                                .rxBadGot         = rxBadGot,
                                .maxMessage       = HW::maxMessage,
                                .variant          = static_cast<std::uint8_t>(variant),
                                .idleTurns        = CpuMeter::State::idleTurns,
                                .usbIsrCount      = CpuMeter::State::isrCount,
                                .usbIsrCycles     = CpuMeter::State::isrCycles,
                                .cpuHz            = HW::clockSpeedValue};
    }
};

template<typename Clock,
         typename Config,
         typename Derived,
         std::size_t FirstInterfaceNumber,
         std::size_t FirstEndpointNumber>
struct Mixin {
private:
    friend Derived;
    friend struct Kvasir::USB::MixinTraits;

    static constexpr std::size_t interfaceCount = 0;
    static constexpr std::size_t endpointCount  = 0;

    static constexpr std::array<std::byte, 0> interfaceDescriptor{};

    // GET_STATS answers from here: the data stage outlives the callback.
    static inline std::array<std::byte, sizeof(UsbStress::Stats)> statsBuffer{};

    static bool setupPacketRequestCallback(Kvasir::USB::SetupPacket const& pkt) {
        using Kvasir::USB::SetupPacket;
        using UsbStress::Request;
        if(pkt.type() != SetupPacket::Type::vendor
           || pkt.recipient() != SetupPacket::Recipient::device)
        {
            return false;
        }
        bool const out = pkt.direction() == SetupPacket::Direction::hostToDevice;
        switch(static_cast<Request>(std::to_underlying(pkt.bRequest))) {
        case Request::setMode:
            if(!out || pkt.wLength != 0) { return false; }
            State::mode        = static_cast<UsbStress::Mode>(pkt.wValue);
            State::modeChanged = true;
            Derived::acknowledgeSetupRequest();
            return true;
        case Request::resetStats:
            if(!out || pkt.wLength != 0) { return false; }
            State::resetRequested = true;
            Derived::acknowledgeSetupRequest();
            return true;
        case Request::setLength:
            if(!out || pkt.wLength != 0) { return false; }
            State::length = static_cast<std::uint32_t>(pkt.wValue)
                          | (static_cast<std::uint32_t>(pkt.wIndex) << 16U);
            Derived::acknowledgeSetupRequest();
            return true;
        case Request::serialState:
            // The CDC notification endpoint, where the device has one.
            if constexpr(requires { Derived::sendSerialState(pkt.wValue); }) {
                if(!out || pkt.wLength != 0 || !Derived::sendSerialState(pkt.wValue)) {
                    return false;
                }
                Derived::acknowledgeSetupRequest();
                return true;
            } else {
                return false;
            }
        case Request::getStats:
            if(out) { return false; }
            statsBuffer
              = std::bit_cast<std::array<std::byte, sizeof(UsbStress::Stats)>>(State::snapshot());
            return Derived::ep0INDataPhase(statsBuffer, pkt.wLength);
        }
        return false;
    }

    static void resetCallback() { ++State::busResets; }

    static void configuredCallback(std::uint8_t configuration) {
        if(configuration == 0) {
            ++State::deconfigured;
        } else {
            ++State::configuredEvents;
        }
    }
};
}   // namespace TestControl
