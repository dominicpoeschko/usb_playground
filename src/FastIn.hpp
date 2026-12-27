#pragma once
// Two device-to-host bulk endpoints built for throughput: the pattern is generated straight into
// the DPRAM buffer as it is armed, from the interrupt, so the application never has to keep up.
#include "TestControl.hpp"
#include "UsbStack.hpp"
#include "UsbStressProtocol.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace FastIn {

template<typename Clock,
         typename Config,
         typename Derived,
         std::size_t FirstInterfaceNumber,
         std::size_t FirstEndpointNumber>
struct Mixin {
private:
    friend Derived;
    friend struct Kvasir::USB::MixinTraits;

    template<std::size_t Number>
    using EndpointOf = Kvasir::USB::EndpointOf<Derived,
                                               Number,
                                               Kvasir::USB::EndpointDirection::in,
                                               Kvasir::USB::EndpointTransferType::bulk>;

    static constexpr std::size_t interfaceCount = 1;
    static constexpr std::size_t endpointCount  = 2;

    // Class 255, protocol 3: the other vendor interfaces here are protocol 0 (command), 1 (the
    // picotool reset interface) and 2 (the stream).
    static constexpr auto endpointDescriptor(std::size_t number) {
        return Kvasir::USB::Descriptors::endpoint(Kvasir::USB::EndpointDirection::in,
                                                  number,
                                                  Kvasir::USB::EndpointTransferType::bulk);
    }

    static constexpr auto interfaceDescriptor = Kvasir::USB::Descriptors::generateArray(
      Kvasir::USB::Descriptors::Interface{.bInterfaceNumber   = FirstInterfaceNumber,
                                          .bAlternateSetting  = 0,
                                          .bNumEndpoints      = 2,
                                          .bInterfaceClass    = 255,
                                          .bInterfaceSubClass = 0,
                                          .bInterfaceProtocol = 3},
      endpointDescriptor(FirstEndpointNumber),
      endpointDescriptor(FirstEndpointNumber + 1));

    // The pattern as a table, so the interrupt copies bytes instead of computing a modulo for each
    // one: one period plus one packet, so any offset can be copied in one go.
    static constexpr std::size_t patternPeriod = 251;

    static constexpr auto patternTable = [] {
        std::array<std::byte, patternPeriod + Kvasir::USB::maxPacketSize> table{};
        for(std::size_t i = 0; i < table.size(); ++i) { table[i] = UsbStress::patternByte(i); }
        return table;
    }();

    // One of the two endpoints, with its own pattern position.
    template<std::size_t Number>
    struct Stream {
        using EP = EndpointOf<Number>;

        // Where cancelling is a request (the RP controller, EP::asyncCancel) this drives the two
        // DPRAM buffers and the abort handshake itself, beyond what a backend has to offer
        // (kvasir/Devices/USB/Backend.hpp); elsewhere it keeps to the contract, and a cancel is
        // done on return.
        static constexpr bool drivesRpEndpoint = EP::asyncCancel;
        static_assert(
          !drivesRpEndpoint || requires {
              EP::rewindArmed(std::size_t{});
              EP::cancelTransfer();
              EP::abort();
              EP::abortDone();
          },
          "FastIn's asynchronous path drives the RP2040/RP2350 endpoint directly; this backend's "
          "endpoint is not one");

        static constexpr std::uint8_t address
          = Kvasir::USB::makeEndpointAddress(Kvasir::USB::EndpointDirection::in,
                                             static_cast<std::uint8_t>(Number));

        // Whether the controller takes a whole transfer and splits it into packets itself, and how
        // much of it at a time (EP::MaxTransfer). It decides what one endpoint reaches: a 64-byte
        // arm leaves the wire idle for a whole interrupt round trip, and where queueDepth is 1
        // there is no second buffer to cover that gap. Measured on the SAM D21 at 48 MHz on a root
        // port, 2026-09-20: 83 us per packet against 55 us of wire time, 0.732 MiB/s on one
        // endpoint - eight packets from one arm put that gap on 512 bytes instead of 64.
        static constexpr bool armsInPlace
          = requires(std::span<std::byte const> data, typename EP::FreeBuffers const& free) {
                EP::template tryTransferInPlace<true>(data, free);
            };

        static constexpr std::size_t armSize = [] {
            if constexpr(armsInPlace && requires { EP::MaxTransfer; }) {
                return std::size_t{EP::MaxTransfer};
            } else {
                return std::size_t{Kvasir::USB::maxPacketSize};
            }
        }();

        // What such a controller reads while the transfer runs: RAM of this endpoint's own, word
        // aligned, left alone until the transfer is over or taken back - tryTransferInPlace's
        // contract. It cannot read PatternTable itself: the module is a bus master and the table
        // is in flash. Empty where a packet is armed from the table.
        alignas(4) static inline std::array<std::byte,
                                            armsInPlace ? armSize : 0> staging{};

        static inline std::uint64_t offset{};
        static inline std::uint32_t remaining{};
        static inline std::uint32_t armed{};   // what the outstanding arm carries
        static inline bool          halted{false};

        // The pattern from `offset` on, into the staging buffer. The table holds one period, so a
        // copy that reaches its end goes on at its start.
        static void copyPattern(std::size_t n) {
            std::size_t pos  = static_cast<std::size_t>(offset % patternPeriod);
            std::size_t done = 0;
            while(done != n) {
                std::size_t const part = std::min(n - done, patternPeriod - pos);
                std::copy_n(patternTable.data() + pos, part, staging.data() + done);
                done += part;
                pos = 0;
            }
        }

        // Arms one transfer of the pattern: as many packets at once as the controller takes.
        static bool armOne() {
            if(remaining == 0) { return false; }
            std::size_t const size = std::min<std::size_t>(armSize, remaining);
            auto const        free = EP::freeBuffers();
            if constexpr(armsInPlace) {
                copyPattern(size);
                if(!EP::template tryTransferInPlace<true>(std::span{staging}.first(size), free)) {
                    return false;
                }
            } else {
                auto const chunk = std::span{patternTable}.subspan(offset % patternPeriod, size);
                // The endpoint moves its buffer and PID on as the packet is handed over
                // (EndpointOps::AdvancesOnArm), which is what lets the second one be armed behind
                // it.
                if(!EP::template tryTransfer<true>(chunk, free)) { return false; }
            }
            armed = static_cast<std::uint32_t>(size);
            offset += size;
            remaining -= static_cast<std::uint32_t>(size);
            TestControl::State::fastTxBytes += static_cast<std::uint32_t>(size);
            return true;
        }

        // Cancels what is armed (done on return) and takes back what was counted as sent when it
        // was armed but never went out - of a multi-packet transfer that is up to ArmSize - 64
        // bytes. `offset` then still says where the pattern stands and the counter the host reads
        // is what really left the device. `remaining` is deliberately not given back: every caller
        // ends the run anyway (start() restarts it; clearHalt(), busReset() and configured() stop
        // it), and handing it back would make a halted endpoint send on.
        static void cancelArmed() {
            if(EP::cancel() != 0) {
                std::size_t sent = 0;
                if constexpr(requires { EP::sentOfCancelled(); }) { sent = EP::sentOfCancelled(); }
                std::size_t const unsent = armed - std::min<std::size_t>(sent, armed);
                offset -= unsent;
                TestControl::State::fastTxBytes -= static_cast<std::uint32_t>(unsent);
            }
            armed = 0;
        }

        // How many packets the controller still holds
        static std::size_t armedBuffers() { return EP::armedBuffers(); }

        // As many packets armed as the controller takes (two DPRAM buffers on the RP, which it
        // sends back to back).
        static void fill() {
            while(armedBuffers() < EP::queueDepth && armOne()) {}
        }

        // Takes back what is armed, and the endpoint's buffer cursor with it.
        static void dropArmed() {
            if constexpr(drivesRpEndpoint) {
                if constexpr(requires { EP::rewindArmed(std::size_t{}); }) {
                    EP::rewindArmed(armedBuffers());
                }
                EP::cancelTransfer();
            } else {
                cancelArmed();
            }
        }

        static void start(std::uint32_t length) {
            // Whatever a previous run left armed is dropped: its data and its toggle are stale.
            dropArmed();
            offset    = 0;
            remaining = length;
            fill();
        }

        static void stop() { remaining = 0; }

        static void halt() {
            halted = true;
            EP::stall();
        }

        static void clearHalt() {
            halted    = false;
            remaining = 0;
            EP::clearStall();
            dropArmed();
            EP::resetDataToggle();
        }

        static bool bufferDone(std::size_t epNum) {
            if(epNum != Number) { return false; }
            fill();
            return true;
        }

        static bool abortDone(std::size_t epNum) {
            if(epNum != Number) { return false; }
            if constexpr(drivesRpEndpoint) {
                EP::abortDone();
                if(Derived::isConfigured() && !halted) { fill(); }
            }
            return true;
        }

        static void busReset() {
            halted    = false;
            remaining = 0;
            if constexpr(drivesRpEndpoint) {
                EP::abort();
            } else {
                cancelArmed();
            }
            EP::reset();
        }

        static void configured() {
            remaining = 0;
            if constexpr(drivesRpEndpoint) {
                EP::abort();
            } else {
                cancelArmed();
            }
            EP::resetDataToggle();
        }
    };

    using StreamA = Stream<FirstEndpointNumber>;
    using StreamB = Stream<FirstEndpointNumber + 1>;

    static bool endpointHandlerCallback(std::size_t epNum,
                                        bool        in) {
        if(!in) { return false; }
        return StreamA::bufferDone(epNum) || StreamB::bufferDone(epNum);
    }

    static bool abortDoneCallback(std::size_t epNum,
                                  bool        in) {
        if(!in) { return false; }
        return StreamA::abortDone(epNum) || StreamB::abortDone(epNum);
    }

    static bool setupPacketRequestCallback(Kvasir::USB::SetupPacket const& pkt) {
        return Kvasir::USB::handleEndpointRequest<Derived, StreamA>(pkt)
            || Kvasir::USB::handleEndpointRequest<Derived, StreamB>(pkt);
    }

    static void resetCallback() {
        StreamA::busReset();
        StreamB::busReset();
    }

    static void configuredCallback(std::uint8_t) {
        StreamA::configured();
        StreamB::configured();
    }

    static void setupEndpointsCallback() {
        StreamA::EP::setupEndpoint();
        StreamB::EP::setupEndpoint();
    }

public:
    // Sends `length` bytes of the pattern on each of the two endpoints, from its first byte.
    static void fastStart(std::uint32_t length) {
        Derived::withIsrMasked([&] {
            StreamA::start(length);
            StreamB::start(length);
        });
    }

    static void fastStop() {
        Derived::withIsrMasked([] {
            StreamA::stop();
            StreamB::stop();
        });
    }
};
}   // namespace FastIn
