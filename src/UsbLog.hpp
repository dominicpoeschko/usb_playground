#pragma once
// A uc_log backend that sends the log over the device's own USB: a vendor bulk IN endpoint (class 255,
// bInterfaceProtocol UsbLog::Wire::InterfaceProtocol), read on the host by `usblog` (host/src/usblog.cpp). The
// wire format and why it counts every loss exactly: protocol/UsbLogWire.hpp.
//
//   template<> struct uc_log::ComBackend<uc_log::Tag::User> : UsbLog::Backend<UsbLog::DefaultConfig> {};
//   using LogStream = Kvasir::USB::SimpleBulk::Mixin<Clock, Config, Usb, I, E, false, false,
//                                                    UsbLog::Wire::InterfaceProtocol>;
//   main loop:  UsbLog::Backend<...>::pump<LogStream>();
//
// - A record (remote_fmt brackets each one with initTransfer/finalizeTransfer) is gathered in a staging buffer of
//   its context - thread, interrupt or fault (NMI/HardFault), per core - and committed to the byte queue whole, or
//   dropped whole when the queue has no room or the record is longer than MaxRecord. Either way it took its
//   channel's next sequence number: the host sees every drop as a gap.
// - An interrupt's record is written with PRIMASK set (Platform::RecordGuard, uc_log's IsrRecordGuard), so
//   interrupt records never nest; the thread's has its own buffer and may be preempted at any byte.
// - The commit holds Platform::Lock (PRIMASK, and on a multicore build a spinlock). A fault-context record only
//   tries it: a fault that hit a commit, or the other core's, drops its record (a gap on the fault channel)
//   instead of waiting for a lock its own core may hold.
// - pump() is the queue's one consumer: core 0's main loop, thread mode. A log call never pumps, so a line logged
//   from inside the USB interrupt (the stack logs control requests) only commits.
// - Nothing blocks: no host, or a host that stopped reading, fills the queue and then drops are counted.
#include "UsbLogWire.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <uc_log/ComBackend.hpp>
#include <uc_log/Tag.hpp>

#ifdef __arm__
    #include <core/InterruptMask.hpp>
    #include <kvasir/Util/attributes.hpp>
    #include <uc_log/CortexM.hpp>
    #if defined(KVASIR_IMAGE_CRC) && KVASIR_IMAGE_CRC
        #include <kvasir/Util/ImageDescriptor.hpp>
    #endif
#endif

namespace UsbLog {

enum class Context : std::uint8_t { thread = 0, isr = 1, fault = 2 };

inline constexpr std::size_t contextsPerCore = 3;

// The channel of a context: core * 3 + context (protocol/UsbLogWire.hpp, maxChannels).
constexpr std::uint8_t channelOf(std::size_t core,
                                 Context     ctx) {
    return static_cast<std::uint8_t>(core * contextsPerCore + static_cast<std::size_t>(ctx));
}

#ifdef __arm__
// The Cortex-M side: the context from IPSR (2 = NMI, 3 = HardFault, ARMv6-M ARM DDI 0419E B1.5.2 Table B1-4,
// ARMv8-M ARM DDI 0553B.y B3.30), PRIMASK as the lock on one core.
struct ArmPlatform {
    using RecordGuard = uc_log::IsrRecordGuard;

    // PRIMASK excludes this core only; a multicore build needs a platform whose lock takes a spinlock too.
    static constexpr std::size_t maxCores = 1;

    static Context context() {
        std::uint32_t ipsr{};
        asm volatile("mrs %0, ipsr" : "=r"(ipsr));
        if(ipsr == 0) { return Context::thread; }
        if(ipsr == 2 || ipsr == 3) { return Context::fault; }
        return Context::isr;
    }

    static std::size_t core() { return 0; }

    // What the hello says the image is: the CRC the build patched into Kvasir::ImageCheck's descriptor (IMAGE_CRC in
    // kvasir_executable_variants) - the host computes the same from the `_flash.hex`. 0 without it: usblog then
    // cannot tell images apart and says so.
    static std::uint32_t imageCrc() {
    #if defined(KVASIR_IMAGE_CRC) && KVASIR_IMAGE_CRC
        return Kvasir::ImageCheck::linkedDescriptor.crc;
    #else
        return 0;
    #endif
    }

    // PRIMASK for the commit; `held` tells a fault-context record that it interrupted a commit.
    struct Lock {
        static inline std::atomic<bool> held{false};

        Kvasir::Core::IrqState irqs{Kvasir::Core::IrqState::saveAndMask()};
        bool                   owned{false};

        explicit Lock(bool tryOnly) {
            if(tryOnly && held.load(std::memory_order_relaxed)) { return; }
            held.store(true, std::memory_order_relaxed);
            owned = true;
        }

        ~Lock() {
            if(owned) { held.store(false, std::memory_order_relaxed); }
            irqs.restore();
        }

        Lock(Lock const&)            = delete;
        Lock& operator=(Lock const&) = delete;
    };
};
#endif

// What a backend is built with. Cores > 1 needs a Platform whose core() tells the cores apart and whose Lock also
// excludes the other core.
template<typename PlatformT,
         std::size_t QueueBytesV = 8192,
         std::size_t MaxRecordV  = 256,
         std::size_t CoresV      = 1>
struct Config {
    using Platform                          = PlatformT;
    static constexpr std::size_t queueBytes = QueueBytesV;
    static constexpr std::size_t maxRecord  = MaxRecordV;
    static constexpr std::size_t cores      = CoresV;
};

#ifdef __arm__
using DefaultConfig = Config<ArmPlatform>;
#endif

// What a backend counts, per channel; read over the probe (kvasir_bench.py peek) or by host tests.
struct ChannelStats {
    std::uint32_t committed{};
    std::uint32_t dropped{};   // queue full
    std::uint32_t tooBig{};    // longer than MaxRecord
    std::uint32_t locked{};    // a fault-context record that found the lock taken
};

template<typename Cfg>
struct Backend {
    using Platform = typename Cfg::Platform;

    static constexpr std::size_t queueBytes = Cfg::queueBytes;
    static constexpr std::size_t maxRecord  = Cfg::maxRecord;
    static constexpr std::size_t cores      = Cfg::cores;
    static constexpr std::size_t channels   = cores * contextsPerCore;

    static_assert((queueBytes & (queueBytes - 1)) == 0,
                  "QueueBytes must be a power of two");
    static_assert(maxRecord >= 2 && maxRecord <= Wire::maxRecord,
                  "MaxRecord must be a record the host accepts (UsbLogWire.hpp)");
    static_assert(queueBytes >= Wire::headerSize + maxRecord
                                  + 2 * (Wire::headerSize + Wire::helloSize)
                                  + channels * Wire::headerSize,
                  "the queue must hold the longest record next to the room kept for two hellos and "
                  "the markers");
    static_assert(channels <= Wire::maxChannels,
                  "more channels than the wire format has");
    static_assert(cores <= Platform::maxCores,
                  "this platform's lock does not exclude that many cores");

    using RecordGuard = typename Platform::RecordGuard;

    // Listed in the Startup list next to the peripherals, with nothing for Startup to run.
    static constexpr bool isStartupEntry = true;

    struct Staging {
        alignas(4) std::array<std::byte,
                              Wire::headerSize + maxRecord> bytes{};
        std::size_t size{Wire::headerSize};   // header room + the record so far
        bool        tooBig{false};
    };

    static inline std::array<Staging, channels> staging{};
    // Written under the lock only; atomic (relaxed: plain loads and stores on a Cortex-M) because pump() looks at
    // them without it first.
    static inline std::array<std::atomic<std::uint32_t>, channels> sequence{};
    // per channel the next number the host will learn of: a record's commit, or a marker pump() sends after drops
    static inline std::array<std::atomic<std::uint32_t>, channels> announced{};
    // this run's id (protocol/UsbLogWire.hpp): 0 until the first commit takes the next one from runCounter
    static inline std::uint16_t                      run{0};
    static inline std::array<ChannelStats, channels> stats{};

    alignas(4) static inline std::array<std::byte,
                                        queueBytes> queue{};
    static inline std::atomic<std::uint32_t> head{0};   // producers (under the lock)
    static inline std::atomic<std::uint32_t> tail{0};   // the consumer, pump()
    static inline std::uint32_t              pumped{0};

    static Staging& current() { return staging[channelOf(Platform::core(), Platform::context())]; }

    static void initTransfer() {
        auto& s  = current();
        s.size   = Wire::headerSize;
        s.tooBig = false;
    }

    static void write(std::span<std::byte const> data) {
        auto& s = current();
        if(s.tooBig) { return; }
        if(data.size() > s.bytes.size() - s.size) {
            s.tooBig = true;
            return;
        }
        std::memcpy(s.bytes.data() + s.size, data.data(), data.size());
        s.size += data.size();
    }

    static void finalizeTransfer() {
        auto const ctx     = Platform::context();
        auto const channel = channelOf(Platform::core(), ctx);
        commit(channel, ctx == Context::fault);
    }

    // The queue's one consumer: hands what is queued to the bulk endpoint, as much as it takes, and ends the host's
    // transfer there. Core 0's main loop only.
    template<typename Stream>
    static std::size_t pump() {
        if(!Stream::isConnected()) { return 0; }
        announceDrops();
        auto const  h     = head.load(std::memory_order_acquire);
        auto        t     = tail.load(std::memory_order_relaxed);
        std::size_t moved = 0;
        while(t != h) {
            std::size_t const at    = t & (queueBytes - 1);
            std::size_t const piece = std::min<std::size_t>(h - t, queueBytes - at);
            std::size_t const passed
              = Stream::write(std::span<std::byte const>{queue.data() + at, piece});
            if(passed == 0) { break; }
            t += static_cast<std::uint32_t>(passed);
            moved += passed;
            tail.store(t, std::memory_order_release);
        }
        if(moved != 0) {
            Stream::flush();
            pumped += static_cast<std::uint32_t>(moved);
        }
        return moved;
    }

    // The image's hello (protocol/UsbLogWire.hpp): the first packet of a run goes out by itself; call this
    // periodically (the log main: once a second) so that a reader that starts later learns the image too. Dropped
    // when the queue has no room - the next one comes.
    static void hello() {
        typename Platform::Lock const lock{false};
        sayHello();
    }

    // Bytes waiting for pump().
    static std::size_t queued() {
        return head.load(std::memory_order_acquire) - tail.load(std::memory_order_acquire);
    }

    // The run id: a counter in RAM that a reset does not clear, so it changes with every start (from power-on it
    // starts wherever the RAM came up). On the host a plain variable.
#ifdef __arm__
    [[KVASIR_NOINIT_MEMBER]] static inline std::uint16_t runCounter;
#else
    static inline std::uint16_t runCounter{0};
#endif

private:
    // Under the lock. The first call of a run takes the run's id and puts the hello in front of everything else.
    static std::uint16_t runId() {
        if(run == 0) {
            run = static_cast<std::uint16_t>(runCounter + 1U);
            if(run == 0) { run = 1; }
            runCounter = run;
            sayHello(true);
        }
        return run;
    }

    // Under the lock.
    static void sayHello(bool firstOfRun = false) {
        if(room() < Wire::headerSize + Wire::helloSize) { return; }
        auto const payload = Wire::encodeHello({.imageCrc   = Platform::imageCrc(),
                                                .cores      = static_cast<std::uint8_t>(cores),
                                                .firstOfRun = firstOfRun});
        std::array<std::byte, Wire::headerSize + Wire::helloSize> packet{};
        Wire::encode({.channel     = Wire::helloChannel,
                      .length      = Wire::helloSize,
                      .sequence    = 0,
                      .run         = runId(),
                      .recordCheck = Wire::recordCheckOf(payload)},
                     std::span{packet}.template first<Wire::headerSize>());
        std::memcpy(packet.data() + Wire::headerSize, payload.data(), payload.size());
        enqueue(packet);
    }

    static void enqueue(std::span<std::byte const> bytes) {
        auto const        h     = head.load(std::memory_order_relaxed);
        std::size_t const at    = h & (queueBytes - 1);
        std::size_t const first = std::min(bytes.size(), queueBytes - at);
        std::memcpy(queue.data() + at, bytes.data(), first);
        std::memcpy(queue.data(), bytes.data() + first, bytes.size() - first);
        head.store(h + static_cast<std::uint32_t>(bytes.size()), std::memory_order_release);
    }

    // Room kept back from the records so a queue full under overload still takes the hello and the markers: records
    // stop at Reserve, a marker may use it while one hello's room stays, a hello may take the rest.
    static constexpr std::size_t helloRoom  = Wire::headerSize + Wire::helloSize;
    static constexpr std::size_t markerRoom = channels * Wire::headerSize;
    static constexpr std::size_t reserve    = 2 * helloRoom + markerRoom;

    static std::size_t room() {
        return queueBytes
             - (head.load(std::memory_order_relaxed) - tail.load(std::memory_order_acquire));
    }

    // A channel whose last numbers went to dropped records gets a marker (length 0) with the last one, so the host
    // counts them now and not only with that channel's next record - which may never come.
    static void announceDrops() {
        for(std::uint8_t ch = 0; ch != channels; ++ch) {
            // a stale read only delays the marker a turn
            if(announced[ch].load(std::memory_order_relaxed)
               == sequence[ch].load(std::memory_order_relaxed))
            {
                continue;
            }
            typename Platform::Lock const lock{false};
            auto const                    last    = sequence[ch].load(std::memory_order_relaxed);
            auto const                    thisRun = runId();
            if(announced[ch].load(std::memory_order_relaxed) == last
               || room() < helloRoom + Wire::headerSize)
            {
                continue;
            }
            std::array<std::byte, Wire::headerSize> marker{};
            Wire::encode(
              {.channel = ch, .length = 0, .sequence = last - 1, .run = thisRun, .recordCheck = 0},
              marker);
            enqueue(marker);
            announced[ch].store(last, std::memory_order_relaxed);
        }
    }

    static void commit(std::uint8_t channel,
                       bool         tryOnly) {
        auto& s = staging[channel];
        // the staging buffer is this context's alone: the check needs no lock
        std::size_t const   recordSize = s.size - Wire::headerSize;
        std::uint16_t const check
          = s.tooBig ? std::uint16_t{0}
                     : Wire::recordCheckOf(
                         std::span<std::byte const>{s.bytes}.subspan(Wire::headerSize, recordSize));
        typename Platform::Lock const lock{tryOnly};
        // the number is taken whatever happens to the record: a drop is a gap on the host
        std::uint32_t const seq = sequence[channel].load(std::memory_order_relaxed);
        sequence[channel].store(seq + 1, std::memory_order_relaxed);
        if(!lock.owned) {
            ++stats[channel].locked;
            return;
        }
        if(s.tooBig) {
            ++stats[channel].tooBig;
            return;
        }
        if(recordSize < 2) {   // nothing came between initTransfer and finalizeTransfer
            ++stats[channel].tooBig;
            return;
        }
        auto const thisRun
          = runId();   // first: a run's first commit puts the hello in front, which takes room
        if(s.size + reserve
           > room()) {   // refused for the reserve: dropped and numbered like any drop
            ++stats[channel].dropped;
            return;
        }
        Wire::encode({.channel     = channel,
                      .length      = static_cast<std::uint16_t>(recordSize),
                      .sequence    = seq,
                      .run         = thisRun,
                      .recordCheck = check},
                     std::span{s.bytes}.template first<Wire::headerSize>());
        enqueue(std::span<std::byte const>{s.bytes}.first(s.size));
        announced[channel].store(seq + 1, std::memory_order_relaxed);
        ++stats[channel].committed;
    }
};
}   // namespace UsbLog
