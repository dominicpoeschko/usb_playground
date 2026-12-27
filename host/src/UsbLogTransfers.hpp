#pragma once
// usblog's bulk IN transfers, apart from libusb: a few always in flight, each re-submitted when it completes.
// Once the teardown has begun (`stopping`) nothing is re-submitted: a transfer that completes just before its cancel
// would otherwise keep the session alive for ever while the device sends.
//
// Ops is the transfer layer: libusb in usblog, a fake in the host tests.
//   bool submit(std::size_t slot)           start the slot's transfer; false: it could not
//   void cancel(std::size_t slot)           ask for its cancel; its completion still comes through completed()
//   void handleEvents()                     deliver whatever completed (calls completed())
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

namespace UsbLog {

enum class TransferStatus : std::uint8_t { completed, cancelled, noDevice, error, stall, other };

template<typename Ops>
struct TransferPool {
    static constexpr std::size_t inFlight = 4;

    Ops&                                            ops;
    std::function<void(std::span<std::byte const>)> onData{};
    std::function<void(TransferStatus)> onFailure{};   // error / stall: said by the caller
    bool const*                         stopRequested{nullptr};

    int  active{0};
    bool gone{false};       // a transfer reported the device gone or broken: the session ends
    bool stopping{false};   // the teardown has begun: nothing is submitted again

    bool start() {
        gone     = false;
        stopping = false;
        for(std::size_t i = 0; i != inFlight; ++i) {
            if(!ops.submit(i)) {
                gone = true;
                return false;
            }
            ++active;
        }
        return true;
    }

    // The transfer layer reports a slot's end.
    void completed(std::size_t                slot,
                   TransferStatus             status,
                   std::span<std::byte const> data) {
        if(status == TransferStatus::completed) {
            if(!data.empty() && onData) { onData(data); }
            bool const stop = stopping || gone || (stopRequested != nullptr && *stopRequested);
            if(!stop && ops.submit(slot)) { return; }
        } else if(status == TransferStatus::noDevice || status == TransferStatus::error
                  || status == TransferStatus::stall)
        {
            if(status != TransferStatus::noDevice && onFailure) { onFailure(status); }
            gone = true;
        }
        --active;
    }

    // Takes the session down: every transfer cancelled, and their ends collected. Returns false if they did not all
    // end within `maxRounds` rounds of handleEvents() - never the case unless the transfer layer itself hangs.
    bool cancelAll(std::size_t maxRounds = 1000) {
        stopping = true;
        for(std::size_t i = 0; i != inFlight; ++i) { ops.cancel(i); }
        for(std::size_t round = 0; active > 0 && round != maxRounds; ++round) {
            ops.handleEvents();
        }
        return active == 0;
    }
};
}   // namespace UsbLog
