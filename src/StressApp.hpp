#pragma once
// The main loop both devices run: the mode the host set over EP0 (TestControl) decides what
// happens to the data channel. The including main has its board's HWConfig.hpp in first (it gives
// HW::maxMessage, HW::usbSuspended(), HW::Pin::led, Clock and StackProtector); another firmware's
// own loop drives the device with begin() once and turn() on every turn (i2c_testing's combo).
#include "CpuMeter.hpp"
#include "TestControl.hpp"
#include "UsbStressProtocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <kvasir/Runtime/FaultInject.hpp>
#include <span>
#include <type_traits>
#include <utility>

// Usb is the device type, Data the interface the echo and source modes use, StreamOut the IN-only
// interface and LibStream the byte-stream interface (void where the device has none), HasFast
// whether it carries the playground's own throughput endpoints, and Extra something of the main's
// own to run every turn (Extra::poll()).
template<typename Usb,
         typename Data,
         typename StreamOut = void,
         typename LibStream = void,
         bool HasFast       = false,
         typename Extra     = void>
struct StressApp {
    // Startup: the main's list, for the chip's own entries' turns (Startup::runChipEntries)
    template<typename Startup>
    [[noreturn]] static void run() {
        begin();
        while(true) {
            turn();
            Runtime::StackProtector::turn();
            Runtime::Guard::turn();   // the boot guard: a run this long is healthy
            Startup::template runChipEntries<
              Kvasir::Hook::MainLoop>();   // RP: the degraded boot's switch-up
        }
    }

    static void begin() { State::resetCause = static_cast<std::uint8_t>(Kvasir::PM::resetCause()); }

    // One turn of the loop.
    static void turn() {
        // Bench hooks, reached over the probe (JLinkExe `w4 <address> ...`), not over USB: a
        // fault on request, to try the crash capture and the fault record on a real board.
        if(benchCrash == crashKey) {
            benchCrash = 0;
            UC_LOG_W("bench hook: faulting on request");
            // a store to an address nothing answers at (the chip package's Port::UnmappedAddress)
            Kvasir::Fault::Inject::busFaultStore();
        }
        // An example of a trace ring (kvasir_bench.py trace): every 2^18th turn, the turn's
        // number and two counters the host also reads. Nothing here may take long - a scan
        // of the stack (Kvasir::StackUsage::free()) would stall the echo for milliseconds
        // on a part with half a megabyte of it; `kvasir_bench.py stack` does that from outside.
        ++turns;
        if((turns & 0x3FFFFU) == 0) {
            LoopTrace::record(turns, State::busResets.load(), State::resetCause.load());
        }
        // A turn that found nothing to do is an idle one (CpuMeter.hpp).
        if(!step()) { CpuMeter::State::idleTurns = CpuMeter::State::idleTurns + 1; }
        if constexpr(!std::is_void_v<Extra>) { Extra::poll(); }
    }

    static constexpr std::uint32_t crashKey = 0xDEAD'FA17U;
    static inline std::uint32_t volatile benchCrash{};
    static inline std::uint32_t turns{};
    using LoopTrace = Kvasir::Trace::Ring<"loop", 16, "turn", "bus_resets", "reset_cause">;

private:
    using State = TestControl::State;
    using Mode  = UsbStress::Mode;

    // The largest message, which is also the size of the stack's send and receive buffers
    // (UsbConfig in the mains): the board's, because RAM decides it.
    static constexpr std::size_t maxChunk = HW::maxMessage;

    // Sizes around the 64-byte packet boundary and the adapter's send buffer.
    static constexpr auto sourceChunks = UsbStress::edgeSizes(HW::maxMessage);

    // One transfer of the source pattern, from its first byte.
    struct Pattern {
        std::uint64_t                   offset{};
        std::uint32_t                   remaining{};
        std::size_t                     chunkIndex{};
        std::array<std::byte, maxChunk> buffer{};

        void restart(std::uint32_t length) {
            offset     = 0;
            remaining  = length;
            chunkIndex = 0;
        }

        enum class Chunks : std::uint8_t { edges, full, messages };
        Chunks chunks{Chunks::edges};

        [[nodiscard]] std::size_t wanted() const {
            switch(chunks) {
            case Chunks::full:     return maxChunk;
            case Chunks::messages: return UsbStress::messageSize(chunkIndex, HW::maxMessage);
            case Chunks::edges:    break;
            }
            return sourceChunks[chunkIndex % sourceChunks.size()];
        }

        std::span<std::byte const> next(std::size_t limit) {
            std::size_t const size = std::min<std::size_t>({wanted(), remaining, limit});
            UsbStress::fillPattern(std::span{buffer}.first(size), offset);
            return std::span{buffer}.first(size);
        }

        void sent(std::size_t size) {
            offset += size;
            remaining -= static_cast<std::uint32_t>(size);
            ++chunkIndex;
        }
    };

    static inline std::array<std::byte, maxChunk> rxBuffer{};
    static inline std::array<std::byte, maxChunk> echoBuffer{};
    static inline std::span<std::byte const>      echoPending{};
    static inline UsbStress::Adler32              adler{};
    static inline Pattern                         source{};
    static inline Pattern                         stream{};
    static inline Pattern                         libStream{};
    static inline bool                            libStreamOpen{};   // flush() still owed
    static inline Clock::time_point               blockedSince{};
    static inline bool                            blocked{};
    static inline bool                            wasSuspended{};
    static inline Clock::time_point               nextBlink{};

    // The counter is not advanced here: what was received is published once it has been looked
    // at, so a host that sees rxBytes also sees the checksum over exactly those bytes.
    static std::span<std::byte> popAvailable() {
        auto&                queue = Data::getRecvBuffer();
        std::size_t const    n     = std::min(queue.size(), rxBuffer.size());
        std::span<std::byte> chunk{rxBuffer.data(), n};
        if(n == 0 || !queue.popInto(chunk)) { return {}; }
        return chunk;
    }

    // These say whether they moved anything: a turn in which none did is an idle one.
    static bool sink() {
        std::uint64_t const offset = State::rxBytes;
        auto const          chunk  = popAvailable();
        if(chunk.empty()) { return false; }
        adler.update(chunk);
        checkPattern(chunk, offset);
        State::rxAdler = adler.value();
        State::rxBytes = static_cast<std::uint32_t>(offset + chunk.size());
        return true;
    }

    // Reports where the received pattern first broke.
    static void checkPattern(std::span<std::byte const> chunk,
                             std::uint64_t              offset) {
        if(State::rxFirstBadOffset != UsbStress::noMismatch) { return; }
        // Counted rather than divided: no modulo per byte.
        auto expected = static_cast<std::uint8_t>(UsbStress::patternByte(offset));
        for(std::size_t i = 0; i != chunk.size(); ++i) {
            if(std::to_integer<std::uint8_t>(chunk[i]) != expected) {
                State::rxBadExpected    = expected;
                State::rxBadGot         = std::to_integer<std::uint8_t>(chunk[i]);
                State::rxFirstBadOffset = static_cast<std::uint32_t>(offset + i);
                return;
            }
            expected = expected == 250 ? 0 : static_cast<std::uint8_t>(expected + 1);
        }
    }

    static bool echo() {
        if(echoPending.empty()) {
            auto const chunk = popAvailable();
            if(chunk.empty()) { return false; }
            std::ranges::copy(chunk, echoBuffer.begin());
            echoPending = std::span{echoBuffer}.first(chunk.size());
            State::rxBytes += static_cast<std::uint32_t>(chunk.size());
        }
        if(!Data::isSendReady()) { return false; }
        if(Data::send(echoPending)) {
            State::txBytes += static_cast<std::uint32_t>(echoPending.size());
            echoPending = {};
        } else {
            ++State::sendRejected;
        }
        return true;
    }

    static bool sendSource() {
        if(source.remaining == 0 || !Data::isSendReady()) { return false; }
        auto const chunk = source.next(maxChunk);
        if(Data::send(chunk)) {
            State::txBytes += static_cast<std::uint32_t>(chunk.size());
            source.sent(chunk.size());
        } else {
            ++State::sendRejected;
        }
        return true;
    }

    // The stack's byte-stream mixin: keep its ring as full as it takes, and end the host's
    // transfer behind the last byte.
    static bool sendLibStream() {
        bool moved = false;
        if constexpr(!std::is_void_v<LibStream>) {
            while(libStream.remaining != 0) {
                // A host that reads as fast as this writes keeps the ring from ever filling, and
                // the loop from ending: a new mode has to get through all the same.
                if(State::modeChanged.load()) { return moved; }
                std::size_t const room = LibStream::writeAvailable();
                if(room == 0) { return moved; }
                std::size_t const n = LibStream::write(libStream.next(room));
                if(n == 0) { return moved; }
                moved = true;
                libStream.sent(n);
                State::streamWritten += static_cast<std::uint32_t>(n);
            }
            if(std::exchange(libStreamOpen, false)) {
                if constexpr(requires { LibStream::flush(); }) { LibStream::flush(); }
            }
        }
        return moved;
    }

    // The IN-only interface
    static bool streamSendReady() { return StreamOut::isSendReady(); }

    static bool streamSend(std::span<std::byte const> data) { return StreamOut::send(data); }

    static bool sendStream() {
        if constexpr(!std::is_void_v<StreamOut>) {
            if(stream.remaining == 0 || !streamSendReady()) { return false; }
            // The stream interface's send buffer is smaller than the data channel's.
            auto const chunk = stream.next(maxChunk);
            if(streamSend(chunk)) {
                State::streamTxBytes += static_cast<std::uint32_t>(chunk.size());
                stream.sent(chunk.size());
            } else {
                ++State::sendRejected;
            }
            return true;
        } else {
            return false;
        }
    }

    static bool streamBlocked() {
        if constexpr(!std::is_void_v<StreamOut>) {
            return stream.remaining != 0 && !streamSendReady();
        } else {
            return false;
        }
    }

    // A send waiting for over a second while the host is expected to read is a stuck endpoint.
    static void watchStall() {
        bool const dataBlocked
          = (!echoPending.empty() || source.remaining != 0) && !Data::isSendReady();
        State::pendingSend
          = static_cast<std::uint32_t>(echoPending.size()) + source.remaining + stream.remaining;
        if((!dataBlocked && !streamBlocked()) || !Data::isConnected()) {
            blocked = false;
            return;
        }
        auto const now = Clock::now();
        if(!blocked) {
            blocked      = true;
            blockedSince = now;
        } else if(now - blockedSince > std::chrono::seconds{1}) {
            ++State::sendStalls;
            blockedSince = now;
        }
    }

    // The bus going idle (the host suspended the port) as the controller reports it.
    static void watchSuspend() {
        bool const suspended = HW::usbSuspended();
        if(suspended && !wasSuspended) { ++State::suspendCount; }
        wasSuspended = suspended;
    }

    static bool step() {
        bool moved = false;
        if(State::resetRequested.exchange(false)) {
            adler                   = {};
            State::rxBytes          = 0;
            State::rxAdler          = adler.value();
            State::rxFirstBadOffset = UsbStress::noMismatch;
            State::txBytes          = 0;
            State::streamTxBytes    = 0;
            State::sendRejected     = 0;
            State::sendStalls       = 0;
            State::busResets        = 0;
            State::configuredEvents = 0;
            State::deconfigured     = 0;
            State::suspendCount     = 0;
        }
        // The flag first, the mode after it: the other order picks up the mode the interrupt is
        // just replacing, restarts with that one and eats the flag, so the new mode never starts.
        if(State::modeChanged.exchange(false)) {
            auto const mode   = State::mode.load();
            auto const length = State::length.load();
            bool const sends  = mode == Mode::source || mode == Mode::sourceSink
                             || mode == Mode::duplex || mode == Mode::sourceFull
                             || mode == Mode::messages;
            source.chunks     = mode == Mode::sourceFull ? Pattern::Chunks::full
                              : mode == Mode::messages   ? Pattern::Chunks::messages
                                                         : Pattern::Chunks::edges;
            bool const streams
              = !std::is_void_v<StreamOut> && (mode == Mode::stream || mode == Mode::duplex);
            echoPending = {};
            blocked     = false;
            source.restart(sends ? length : 0);
            stream.restart(streams ? length : 0);
            libStream.restart(!std::is_void_v<LibStream> && mode == Mode::libStream ? length : 0);
            libStream.chunks = Pattern::Chunks::full;
            libStreamOpen    = libStream.remaining != 0;
            if constexpr(HasFast) {
                // The throughput endpoint runs on its own once started.
                if(mode == Mode::fast) {
                    Usb::fastStart(length);
                } else {
                    Usb::fastStop();
                }
            }
            UC_LOG_I("mode {} length {}", mode, length);
        }

        auto const mode = State::mode.load();

        switch(mode) {
        case Mode::echo:       moved = echo(); break;
        case Mode::sink:       moved = sink(); break;
        case Mode::source:
        case Mode::sourceFull:
        case Mode::messages:   moved = sendSource(); break;
        case Mode::sourceSink:
            moved = sink();
            moved = sendSource() || moved;
            break;
        case Mode::stream:    moved = sendStream(); break;
        case Mode::libStream: moved = sendLibStream(); break;
        case Mode::duplex:
            moved = sink();
            moved = sendSource() || moved;
            moved = sendStream() || moved;
            break;
        case Mode::fast:   // the endpoint fills itself from the interrupt
        case Mode::idle:
        case Mode::pause:  break;
        }
        // What the data endpoint's IN side is doing, packed for the wire (see Stats::inState).
        if constexpr(requires { Data::sendDiagnostics(); }) {
            auto const d   = Data::sendDiagnostics();
            State::inState = UsbStress::packSendState(d.armed,
                                                      d.heldBytes,
                                                      d.restarting,
                                                      d.halted,
                                                      d.queuedBytes);
        }
        watchStall();
        watchSuspend();

        auto const now  = Clock::now();
        State::uptimeMs = static_cast<std::uint32_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
        if(now > nextBlink) {
            nextBlink = now + std::chrono::milliseconds{500};
            apply(toggle(HW::Pin::led{}));
        }
        return moved;
    }
};
