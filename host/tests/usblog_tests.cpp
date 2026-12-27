// Host tests of the USB log: the firmware's backend (src/UsbLog.hpp) with a fake Cortex-M context under the real
// UC_LOG macros, the wire format, the decoder (host/src/UsbLogDecoder.hpp) and usblog's printing
// (host/src/UsbLogPrinter.hpp) - from a log call to the decoded line, with the stream cut, mutilated and starved.
// REMOTE_FMT_USE_CATALOG=false (strings inline, nothing to generate) and REMOTE_FMT_STAGING_BYTES=0 (every field
// its own write(): the most places for an interrupt to land) come from the target.
#include "UsbLog.hpp"

#include "UsbLogCatalogs.hpp"
#include "UsbLogDecoder.hpp"
#include "UsbLogPrinter.hpp"
#include "UsbLogTransfers.hpp"
#include "UsbLogWire.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <uc_log/uc_log.hpp>
#include <vector>

namespace {

int failures = 0;

#define CHECK(cond, msg)                                        \
    do {                                                        \
        if(!(cond)) {                                           \
            std::printf("FAIL: %s (line %d)\n", msg, __LINE__); \
            ++failures;                                         \
        }                                                       \
    } while(0)

// ---- the fake core: what IPSR would say, and the lock ------------------------------------------------------
struct Fake {
    static inline UsbLog::Context context_{UsbLog::Context::thread};
    static inline std::size_t     core_{0};
    // set by a test to make a fault-context record find the lock taken
    static inline bool lockBusy{false};
    // the image CRC the hello says (the catalogs the test printer knows: knownCrcA, knownCrcB)
    static inline std::uint32_t crc{0x1111'1111U};
};

struct FakePlatform {
    struct RecordGuard {};

    static UsbLog::Context context() { return Fake::context_; }

    static std::size_t core() { return Fake::core_; }

    static std::uint32_t imageCrc() { return Fake::crc; }

    static constexpr std::size_t maxCores = 2;

    // A real lock: the concurrent test has a producer and pump() on two threads, as two cores would be.
    static inline std::mutex mutex;

    struct Lock {
        bool owned{true};

        explicit Lock(bool tryOnly) {
            if(tryOnly && Fake::lockBusy) {
                owned = false;
                return;
            }
            mutex.lock();
        }

        ~Lock() {
            if(owned) { mutex.unlock(); }
        }

        Lock(Lock const&)            = delete;
        Lock& operator=(Lock const&) = delete;
    };
};

constexpr std::size_t queueBytes = 1024;
using Cfg                        = UsbLog::Config<FakePlatform, queueBytes, 512, 2>;
using Backend                    = UsbLog::Backend<Cfg>;

// The bulk endpoint pump() hands the queue to: takes up to `room` bytes a call.
struct FakeStream {
    static inline std::vector<std::byte> wire;
    static inline std::size_t            room{1U << 30U};
    static inline bool                   connected{true};
    static inline int                    flushes{0};

    static bool isConnected() { return connected; }

    static std::size_t write(std::span<std::byte const> data) {
        auto const n = std::min(room, data.size());
        wire.insert(wire.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
        room -= n;
        return n;
    }

    static void flush() { ++flushes; }
};

// An "interrupt" that logs in the middle of a thread record: after `atWrite` write() calls of the record.
struct Preempt {
    static inline int                   countdown{-1};
    static inline std::function<void()> isr;
};

void resetAll() {
    Backend::staging = {};
    for(auto& x : Backend::sequence) { x = 0; }
    for(auto& x : Backend::announced) { x = 0; }
    Backend::run   = 0;
    Backend::stats = {};
    Backend::head  = 0;
    Backend::tail  = 0;
    FakeStream::wire.clear();
    FakeStream::room      = 1U << 30U;
    FakeStream::connected = true;
    Fake::context_        = UsbLog::Context::thread;
    Fake::core_           = 0;
    Fake::lockBusy        = false;
    Fake::crc             = 0x1111'1111U;
    Preempt::countdown    = -1;
}

}   // namespace

namespace uc_log {
template<>
struct ComBackend<Tag::User> : Backend {
    static void write(std::span<std::byte const> data) {
        Backend::write(data);
        if(Preempt::countdown > 0) {
            --Preempt::countdown;
            if(Preempt::countdown == 0) {
                auto const saved = Fake::context_;
                Fake::context_   = UsbLog::Context::isr;
                Preempt::isr();
                Fake::context_ = saved;
            }
        }
    }
};

template<>
struct LogClock<Tag::User> {
    static inline std::chrono::microseconds t{0};

    static std::chrono::microseconds now() { return t += std::chrono::microseconds{7}; }
};
}   // namespace uc_log

namespace {

// Decodes `bytes` and returns the lines usblog would print (only the message part for records).
struct Decoded {
    std::vector<std::string>                       messages;   // records' messages, in order
    std::vector<std::pair<std::uint8_t, uint64_t>> losses;     // channel, count (gaps and restarts)
    UsbLog::Printer                                printer;
};

constexpr std::uint32_t knownCrcA = 0x1111'1111U;
constexpr std::uint32_t knownCrcB = 0x2222'2222U;

// usblog's own lines (no entry): the tests look for what they name.
std::vector<std::string> lineLog;

void attach(Decoded& d) {
    d.printer.out = [&d](std::string_view line, uc_log::printer::LogEntry const* e) {
        if(e != nullptr) {
            d.messages.push_back(e->logMsg);
        } else {
            lineLog.emplace_back(line);
        }
    };
    d.printer.resolve = [](std::uint32_t crc) -> std::shared_ptr<UsbLog::Printer::Catalog const> {
        if(crc != knownCrcA && crc != knownCrcB) { return nullptr; }
        auto c        = std::make_shared<UsbLog::Printer::Catalog>();
        c->name       = crc == knownCrcA ? "A" : "B";
        c->frameCheck = REMOTE_FMT_FRAME_CHECK != 0;   // the frames of this TU, the test's image
        return c;
    };
}

void decodeInto(Decoded&                   d,
                std::span<std::byte const> bytes,
                std::size_t                chunk = 0) {
    // the loss lines come through LineF without an entry; count them from the decoder instead
    auto const before = d.printer.decoder.stats;
    if(chunk == 0) {
        d.printer.feed(bytes);
    } else {
        for(std::size_t i = 0; i < bytes.size(); i += chunk) {
            d.printer.feed(bytes.subspan(i, std::min(chunk, bytes.size() - i)));
        }
    }
    d.printer.idle();
    for(std::size_t c = 0; c != before.size(); ++c) {
        auto const n = d.printer.decoder.stats[c].lost - before[c].lost;
        if(n != 0) { d.losses.emplace_back(static_cast<std::uint8_t>(c), n); }
    }
}

std::span<std::byte const> wire() { return FakeStream::wire; }

// The size of the packet that starts at `at` (header + its length).
std::size_t packetSize(std::span<std::byte const> w,
                       std::size_t                at) {
    return UsbLog::Wire::headerSize + std::to_integer<std::size_t>(w[at + 2])
         + (std::to_integer<std::size_t>(w[at + 3]) << 8U);
}

// As the log main does once a second: a hello, so that a reader joining mid-run learns the image.
void pumpAll() {
    Backend::hello();
    while(Backend::pump<FakeStream>() != 0) {}
}

// ---- the tests ---------------------------------------------------------------------------------------------

void wireRoundTrip() {
    std::array<std::byte, UsbLog::Wire::headerSize> h{};
    UsbLog::Wire::encode(
      {.channel = 4, .length = 300, .sequence = 0xDEADBEEF, .recordCheck = 0x1234},
      h);
    UsbLog::Wire::Header out{};
    CHECK(UsbLog::Wire::decode(h, out), "a header decodes");
    CHECK(out.channel == 4 && out.length == 300 && out.sequence == 0xDEADBEEF
            && out.recordCheck == 0x1234,
          "header fields round trip");
    for(std::size_t i = 0; i != h.size(); ++i) {
        for(unsigned bit = 0; bit != 8; ++bit) {
            auto bad = h;
            bad[i] ^= static_cast<std::byte>(1U << bit);
            UsbLog::Wire::Header o{};
            CHECK(!UsbLog::Wire::decode(bad, o), "any single flipped header bit is caught");
        }
    }
}

void basicLines() {
    resetAll();
    UC_LOG_I("hello {}", 42);
    UC_LOG_W("second {} {}", 1, "two");
    pumpAll();
    Decoded d;
    attach(d);
    decodeInto(d, wire());
    CHECK(d.messages.size() == 2, "two records");
    CHECK(d.messages.size() == 2 && d.messages[0] == "hello 42", "first line text");
    CHECK(d.messages.size() == 2 && d.messages[1] == "second 1 two", "second line text");
    CHECK(d.losses.empty(), "nothing lost");
    CHECK(FakeStream::flushes > 0, "pump ends the host's transfer");
}

// An interrupt record lands after every write() of a thread record: both stay whole, on their own channels.
void preemptAtEveryWrite() {
    for(int at = 1; at <= 12; ++at) {
        resetAll();
        Preempt::countdown = at;
        Preempt::isr       = [] { UC_LOG_I("isr {}", 7); };
        UC_LOG_I("thread {} {} {} {}", 1, 2, "three", 4.5);
        Preempt::countdown = -1;
        UC_LOG_I("after");
        pumpAll();
        Decoded d;
        attach(d);
        decodeInto(d, wire());
        bool const sawIsr = std::ranges::count(d.messages, std::string{"isr 7"}) == 1;
        bool const sawThread
          = std::ranges::count(d.messages, std::string{"thread 1 2 three 4.5"}) == 1;
        CHECK(sawThread, "the preempted thread record arrives whole");
        // `at` past the record's writes: no interrupt fired, also fine
        CHECK(sawIsr || std::ranges::count(d.messages, std::string{"isr 7"}) == 0,
              "the isr record is whole");
        CHECK(d.losses.empty(), "nothing lost while preempted");
        CHECK(d.printer.decoder.skippedBytes == 0, "no byte outside a record");
    }
}

// The queue fills: records are dropped whole and the host's count of lost records is exact.
void queueFullCountsExactly() {
    resetAll();
    std::uint32_t sent = 0;
    for(int i = 0; i != 200; ++i) {
        UC_LOG_I("fill {}", i);
        ++sent;
    }
    auto const dropped = Backend::stats[0].dropped;
    CHECK(dropped > 0, "the 1 KiB queue overflows");
    pumpAll();
    for(int i = 200; i != 210; ++i) {
        UC_LOG_I("fill {}", i);
        ++sent;
    }
    pumpAll();
    Decoded d;
    attach(d);
    d.printer.counter.emplace("fill (\\d+)");
    decodeInto(d, wire());
    CHECK(d.messages.size() + d.printer.lostTotal() == sent, "received + announced lost == sent");
    // the device's count at the end: the ten records after the pump can drop one too, when the queue still holds
    // what the pump could not take (seen once the time stamp went out raw, 8 bytes)
    CHECK(d.printer.lostTotal() == Backend::stats[0].dropped, "the host's count is the device's");
    CHECK(d.printer.counterFailures == 0, "every counter step explained");
}

void tooBigIsAGap() {
    resetAll();
    UC_LOG_I("small 1");
    std::string const big(700, 'x');
    UC_LOG_I("big {}", big);
    UC_LOG_I("small 2");
    pumpAll();
    Decoded d;
    attach(d);
    decodeInto(d, wire());
    CHECK(d.messages.size() == 2, "the too-big record is not sent");
    CHECK(Backend::stats[0].tooBig == 1, "counted on the device");
    CHECK(d.printer.lostTotal() == 1, "and as one lost record on the host");
}

void faultFindsLockTaken() {
    resetAll();
    Fake::context_ = UsbLog::Context::fault;
    Fake::lockBusy = true;
    UC_LOG_E("fault line");
    Fake::lockBusy = false;
    UC_LOG_E("fault line 2");
    Fake::context_ = UsbLog::Context::thread;
    pumpAll();
    Decoded d;
    attach(d);
    decodeInto(d, wire());
    CHECK(d.messages.size() == 1 && d.messages[0] == "fault line 2", "only the second fault line");
    CHECK(Backend::stats[UsbLog::channelOf(0, UsbLog::Context::fault)].locked == 1,
          "counted as locked");
    // the reader saw the run's first packet (its hello): the missing first number is a loss, not "before the reader"
    CHECK(d.printer.decoder.stats[UsbLog::channelOf(0, UsbLog::Context::fault)].lost == 1,
          "the fault channel's first number is counted lost");
}

void secondCoreHasItsChannels() {
    resetAll();
    UC_LOG_I("core0");
    Fake::core_ = 1;
    UC_LOG_I("core1");
    Fake::context_ = UsbLog::Context::isr;
    UC_LOG_I("core1 isr");
    Fake::context_ = UsbLog::Context::thread;
    Fake::core_    = 0;
    pumpAll();
    Decoded d;
    attach(d);
    decodeInto(d, wire());
    CHECK(d.messages.size() == 3, "three records");
    CHECK(d.printer.decoder.stats[0].records == 1 && d.printer.decoder.stats[3].records == 1
            && d.printer.decoder.stats[4].records == 1,
          "channels 0, 3 (core 1 thread), 4 (core 1 interrupt)");
}

// A host that does not read, an endpoint that takes a few bytes at a time, and a disconnected device: pump never
// blocks, and what goes out is still whole and counted.
void slowAndAbsentHost() {
    resetAll();
    FakeStream::connected = false;
    for(int i = 0; i != 100; ++i) { UC_LOG_I("q {}", i); }
    CHECK(Backend::pump<FakeStream>() == 0, "nothing moves while not connected");
    FakeStream::connected    = true;
    std::uint32_t const sent = 100;
    while(true) {
        FakeStream::room = 5;
        if(Backend::pump<FakeStream>() == 0) { break; }
    }
    Decoded d;
    attach(d);
    d.printer.counter.emplace("q (\\d+)");
    decodeInto(d, wire(), 3);
    CHECK(d.messages.size() + d.printer.lostTotal() == sent,
          "received + lost == sent, fed 3 bytes at a time");
    CHECK(d.printer.counterFailures == 0, "counter steps explained");
}

// The first number of a message "fz <number> ...".
std::optional<int> fzNumber(std::string_view message) {
    constexpr std::string_view prefix{"fz "};
    if(!message.starts_with(prefix)) { return std::nullopt; }
    message.remove_prefix(prefix.size());
    int number = 0;
    if(std::from_chars(message.data(), message.data() + message.size(), number).ec != std::errc{}) {
        return std::nullopt;
    }
    return number;
}

// The stream cut anywhere (a reader starting late, a reset dropping half a record) and garbage in between: no
// record that was not sent is ever printed, and sent == received + lost from the first record on.
void cutAndGarbageFuzz() {
    resetAll();
    constexpr int          lines = 300;
    std::vector<std::byte> stream;
    for(int i = 0; i != lines; ++i) {
        UC_LOG_I("fz {} {}",
                 i,
                 std::string(static_cast<std::size_t>(i % 37), static_cast<char>('a' + (i % 26))));
        pumpAll();
    }
    stream = FakeStream::wire;
    std::mt19937 rng{12345};
    for(int round = 0; round != 400; ++round) {
        std::vector<std::byte> m;
        std::size_t const      start = rng() % (stream.size() / 2);
        std::size_t            i     = start;
        while(i < stream.size()) {
            auto const op = rng() % 100;
            if(op < 2) {   // a cut: skip up to 60 bytes
                i += rng() % 60;
                continue;
            }
            if(op < 4) {   // garbage, sometimes with a magic byte in it
                auto const n = rng() % 20;
                for(unsigned k = 0; k != n; ++k) {
                    m.push_back(rng() % 3 == 0 ? UsbLog::Wire::magic
                                               : static_cast<std::byte>(rng()));
                }
            }
            m.push_back(stream[i++]);
        }
        Decoded d;
        attach(d);
        d.printer.counter.emplace("fz (\\d+)");
        decodeInto(d, m, 1 + rng() % 70);
        bool allSent = true;
        for(auto const& msg : d.messages) {
            int const n = fzNumber(msg).value_or(-1);
            if(n < 0 || n >= lines) {
                allSent = false;
                continue;
            }
            std::string const expect = fmt::format(
              "fz {} {}",
              n,
              std::string(static_cast<std::size_t>(n % 37), static_cast<char>('a' + (n % 26))));
            if(msg != expect) { allSent = false; }
        }
        CHECK(allSent, "every printed record is one that was sent, byte for byte");
        CHECK(d.printer.decodeErrors == 0, "no record that passed the checks fails to decode");
        CHECK(d.printer.counterFailures == 0,
              "every counter step is explained by announced losses");
        if(!d.messages.empty()) {
            int const first = fzNumber(d.messages.front()).value_or(0);
            int const last  = fzNumber(d.messages.back()).value_or(0);
            CHECK(d.messages.size() + d.printer.lostTotal()
                    == static_cast<std::size_t>(last - first + 1),
                  "between the first and the last record: received + lost == sent");
        }
    }
}

void restartIsReported() {
    resetAll();
    UC_LOG_I("boot a {}", 1);
    UC_LOG_I("boot a {}", 2);
    pumpAll();
    auto const first = FakeStream::wire;
    resetAll();   // the target starts again: numbers from 0
    UC_LOG_I("boot b {}", 1);
    UC_LOG_I("boot b {}", 2);
    UC_LOG_I("boot b {}", 3);
    pumpAll();
    auto second = FakeStream::wire;
    // the first record of the new run is lost on the way
    Decoded d;
    attach(d);
    decodeInto(d, first);
    d.printer.reset();
    std::size_t const hello = packetSize(second, 0);   // the run's hello comes first
    std::size_t const skip  = hello + packetSize(second, hello);
    decodeInto(d, std::span<std::byte const>{second}.subspan(skip));
    CHECK(d.messages.size() == 4, "two lines of each run");
    CHECK(d.printer.decoder.stats[0].restarts == 1, "the restart is seen");
    CHECK(d.printer.lostTotal() == 1, "the new run's first record counted lost");
}

// A restart whose new numbers are already past the old run's: only the run id tells it from a gap.
void restartPastTheOldNumbers() {
    resetAll();
    UC_LOG_I("old {}", 0);
    UC_LOG_I("old {}", 1);
    pumpAll();
    auto const first = FakeStream::wire;
    resetAll();
    for(int i = 0; i != 6; ++i) { UC_LOG_I("new {}", i); }
    pumpAll();
    auto const second = FakeStream::wire;
    // the reader misses the new run's first three records
    std::size_t skip = packetSize(second, 0);   // the run's hello
    for(int i = 0; i != 3; ++i) { skip += packetSize(second, skip); }
    Decoded d;
    attach(d);
    decodeInto(d, first);
    d.printer.reset();
    decodeInto(d, std::span<std::byte const>{second}.subspan(skip));
    CHECK(d.printer.decoder.stats[0].restarts == 1, "seen as a restart, not a gap");
    CHECK(d.printer.lostTotal() == 3, "the new run's first three counted lost");
    CHECK(d.messages.size() == 5, "two old and three new lines");
}

// Drops at the end of a burst are announced without a later record of that channel (a marker).
void trailingDropsAnnounced() {
    resetAll();
    for(int i = 0; i != 120; ++i) { UC_LOG_I("t {}", i); }
    auto const dropped = Backend::stats[0].dropped;
    pumpAll();
    pumpAll();
    Decoded d;
    attach(d);
    decodeInto(d, wire());
    CHECK(dropped > 0, "the burst overflows");
    CHECK(d.printer.lostTotal() == dropped, "every dropped record counted with no later record");
    CHECK(d.printer.decoder.stats[0].markers == 1, "by one marker");
    CHECK(d.messages.size() + d.printer.lostTotal() == 120, "received + lost == sent");
}

// A record that carries a whole valid packet in its text (a logged buffer can hold anything): a reader that starts
// right at that inner packet must not take it for a record - the sync confirmation sees no header behind it.
void packetInsideARecordIsNotARecord() {
    resetAll();
    UC_LOG_I("inner");
    while(Backend::pump<FakeStream>() != 0) {}
    std::size_t const            hello = packetSize(FakeStream::wire, 0);
    std::vector<std::byte> const inner(
      FakeStream::wire.begin() + static_cast<std::ptrdiff_t>(hello),
      FakeStream::wire.end());   // one whole valid record of this run
    FakeStream::wire.clear();
    std::string const payload{reinterpret_cast<char const*>(inner.data()), inner.size()};
    UC_LOG_I("outer {} tail", std::string_view{payload});
    UC_LOG_I("next");
    pumpAll();
    auto const& w  = FakeStream::wire;
    auto const  it = std::ranges::search(w, inner);
    CHECK(!it.empty(), "the inner packet is in the stream verbatim");
    if(it.empty()) { return; }
    auto const at = static_cast<std::size_t>(std::distance(w.begin(), it.begin()));
    Decoded    d;
    attach(d);
    decodeInto(d, std::span<std::byte const>{w}.subspan(at));
    CHECK(std::ranges::count(d.messages, std::string{"inner"}) == 0,
          "the inner packet is not printed");
    CHECK(d.messages.size() == 1 && d.messages[0] == "next", "the next real record is");
}

// The queue as a real single-producer/single-consumer pair: one thread logs, another pumps (run it under TSan).
void concurrentProducerAndPump() {
    resetAll();
    constexpr int     lines = 50'000;
    std::atomic<bool> done{false};
    std::thread       consumer{[&] {
        while(!done.load(std::memory_order_acquire)) { Backend::pump<FakeStream>(); }
        pumpAll();
    }};
    for(int i = 0; i != lines; ++i) { UC_LOG_I("cc {}", i); }
    done.store(true, std::memory_order_release);
    consumer.join();
    pumpAll();
    Decoded d;
    attach(d);
    d.printer.counter.emplace("cc (\\d+)");
    decodeInto(d, wire(), 4096);
    CHECK(d.messages.size() + d.printer.lostTotal() == lines,
          "received + lost == sent across threads");
    CHECK(d.printer.lostTotal() == Backend::stats[0].dropped, "lost == dropped");
    CHECK(d.printer.counterFailures == 0, "counter steps explained");
    CHECK(d.printer.decoder.skippedBytes == 0, "nothing torn");
}

// A packet that comes twice in one run is an anomaly, never a restart, and the counter check fails on it.
void duplicateIsAnAnomaly() {
    resetAll();
    UC_LOG_I("d {}", 0);
    UC_LOG_I("d {}", 1);
    UC_LOG_I("d {}", 2);
    pumpAll();
    auto const&       w     = FakeStream::wire;
    std::size_t const first = UsbLog::Wire::headerSize + std::to_integer<std::size_t>(w[2]);
    std::size_t const secnd = UsbLog::Wire::headerSize + std::to_integer<std::size_t>(w[first + 2]);
    std::vector<std::byte> dup(w.begin(), w.begin() + static_cast<std::ptrdiff_t>(first + secnd));
    dup.insert(dup.end(),
               w.begin() + static_cast<std::ptrdiff_t>(first),
               w.end());   // record 1 twice
    Decoded d;
    attach(d);
    d.printer.counter.emplace("d (\\d+)");
    decodeInto(d, dup);
    CHECK(d.printer.anomalies == 1, "one anomaly");
    CHECK(d.printer.decoder.stats[0].restarts == 0, "not a restart");
    CHECK(d.printer.counterFailures == 1, "the counter check fails");
}

// An image CRC descriptor as the patcher writes it (kvasir/Util/ImageDescriptor.hpp): "RCIK", the crc, one segment
// (`at`, 1 KiB), the seven unused slots 0 - 76 bytes.
std::vector<std::byte> descriptorBytes(std::uint32_t crc,
                                       std::uint32_t at = 0x1000'0000U) {
    std::vector<std::byte> b;
    for(std::uint32_t const w : {0x4B49'4352U, crc, 1U, at, 0x400U}) {
        for(unsigned i = 0; i != 4; ++i) {
            b.push_back(static_cast<std::byte>((w >> (8U * i)) & 0xFFU));
        }
    }
    b.resize(76);
    return b;
}

std::string intelHex(std::uint32_t                 address,
                     std::vector<std::byte> const& data) {
    auto const record
      = [](std::uint8_t type, std::uint16_t offset, std::vector<std::uint8_t> const& bytes) {
            unsigned sum
              = static_cast<unsigned>(bytes.size()) + (offset >> 8U) + (offset & 0xFFU) + type;
            std::string out = fmt::format(":{:02X}{:04X}{:02X}", bytes.size(), offset, type);
            for(auto const b : bytes) {
                out += fmt::format("{:02X}", b);
                sum += b;
            }
            return out + fmt::format("{:02X}\n", (0x100U - (sum & 0xFFU)) & 0xFFU);
        };
    std::vector<std::uint8_t> payload;
    payload.reserve(data.size());
    for(auto const b : data) { payload.push_back(std::to_integer<std::uint8_t>(b)); }
    return record(
             4,
             0,
             {static_cast<std::uint8_t>(address >> 24U), static_cast<std::uint8_t>(address >> 16U)})
         + record(0, static_cast<std::uint16_t>(address & 0xFFFFU), payload) + record(1, 0, {});
}

// A run is decoded only with its image's catalog: records before the hello wait, a new image's run gets its own
// catalog, an image without one is refused (counted, never decoded), and the hex resolver finds the CRC.
void imagesPerRun() {
    resetAll();
    Fake::crc = knownCrcA;
    UC_LOG_I("img {}", 0);
    UC_LOG_I("img {}", 1);
    while(Backend::pump<FakeStream>() != 0) {}   // no periodic hello: only the run's first
    auto const runA = FakeStream::wire;
    resetAll();
    Fake::crc = knownCrcB;
    UC_LOG_I("img {}", 2);
    pumpAll();
    auto const runB = FakeStream::wire;
    resetAll();
    Fake::crc = 0x3333'3333U;   // an image nobody has the strings of
    UC_LOG_I("img {}", 3);
    pumpAll();
    auto const runC = FakeStream::wire;

    Decoded d;
    attach(d);
    lineLog.clear();
    decodeInto(d, runA);
    d.printer.reset();
    decodeInto(d, runB);
    d.printer.reset();
    decodeInto(d, runC);
    d.printer.finish();
    CHECK(d.messages.size() == 3, "runs A and B decoded");
    CHECK(d.printer.wrongImage == 1, "run C's record refused");
    CHECK(d.printer.failed(), "and the run fails");
    CHECK(
      std::ranges::count_if(lineLog,
                            [](std::string const& l) { return l.contains("strings from A"); })
          == 1
        && std::ranges::count_if(lineLog,
                                 [](std::string const& l) { return l.contains("strings from B"); })
             == 1,
      "each run named its catalog");

    // a reader that joins after the run's first hello: its records wait for the next one
    Decoded late;
    attach(late);
    std::size_t const helloBytes = UsbLog::Wire::headerSize + UsbLog::Wire::helloSize;
    late.printer.feed(std::span<std::byte const>{runA}.subspan(helloBytes));
    late.printer.idle();
    CHECK(late.messages.empty(), "no hello yet: nothing decoded");
    std::vector<std::byte> again(runA.begin(),
                                 runA.begin() + static_cast<std::ptrdiff_t>(helloBytes));
    late.printer.feed(again);
    late.printer.idle();
    CHECK(late.messages.size() == 2 && late.messages[0] == "img 0",
          "the hello lets the waiting records out, in order");

    // the resolver reads the CRC out of a hex
    auto const dir = std::filesystem::temp_directory_path() / "usblog_tests_hex";
    std::filesystem::create_directories(dir);
    std::ofstream{dir / "x_flash.hex"} << intelHex(0x1000'0400U, descriptorBytes(0xCAFE'F00DU));
    auto const crc = UsbLog::descriptorCrcOfHex(dir / "x_flash.hex");
    CHECK(crc && *crc == 0xCAFE'F00DU, "descriptor CRC from the hex");
    // a lone magic word in front of it (a check's literal): no descriptor, the real one is still found
    auto withLiteral = descriptorBytes(0x1234'5678U);
    withLiteral.resize(8);   // "RCIK" and one word: the count would be the next magic
    auto const real = descriptorBytes(0xCAFE'F00DU);
    withLiteral.insert(withLiteral.end(), real.begin(), real.end());
    std::ofstream{dir / "y_flash.hex"} << intelHex(0x1000'0400U, withLiteral);
    auto const past = UsbLog::descriptorCrcOfHex(dir / "y_flash.hex");
    CHECK(past && *past == 0xCAFE'F00DU, "a magic word without a descriptor behind it is skipped");
    CHECK(UsbLog::hexOfCatalog("b/log_sanitize_string_constants.json")
            == "b/log_sanitize_flash.hex",
          "hex beside");
}

#if defined(REMOTE_FMT_FRAME_CHECK) && REMOTE_FMT_FRAME_CHECK
// One wire packet around `frame` (channel 0, the given number, run 1).
std::vector<std::byte> packetOf(std::vector<std::byte> const& frame,
                                std::uint32_t                 seq) {
    std::vector<std::byte> p(UsbLog::Wire::headerSize);
    UsbLog::Wire::encode({.channel     = 0,
                          .length      = static_cast<std::uint16_t>(frame.size()),
                          .sequence    = seq,
                          .run         = 1,
                          .recordCheck = UsbLog::Wire::recordCheckOf(frame)},
                         std::span{p}.first<UsbLog::Wire::headerSize>());
    p.insert(p.end(), frame.begin(), frame.end());
    return p;
}

// The frame check (remote_fmt REMOTE_FMT_FRAME_CHECK): the catalog says whether the image checks its frames, and a
// frame of the other kind, or a checked one whose CRC fails, is never printed.
void frameCheckFromTheCatalog() {
    resetAll();
    UC_LOG_I("checked {}", 1);
    while(Backend::pump<FakeStream>() != 0) {}
    std::size_t const      hello = packetSize(FakeStream::wire, 0);
    std::vector<std::byte> helloPacket(FakeStream::wire.begin(),
                                       FakeStream::wire.begin()
                                         + static_cast<std::ptrdiff_t>(hello));
    std::vector<std::byte> checkedFrame(
      FakeStream::wire.begin() + static_cast<std::ptrdiff_t>(hello + UsbLog::Wire::headerSize),
      FakeStream::wire.end());
    CHECK(checkedFrame.front() == UsbLog::Wire::recordStartChecked,
          "this build checks its frames (0x57)");
    // the same frame unchecked: 0x58, no CRC byte before the end marker
    std::vector<std::byte> unchecked = checkedFrame;
    unchecked.front()                = UsbLog::Wire::recordStart;
    unchecked.erase(unchecked.end() - 2);
    std::vector<std::byte> badCrc = checkedFrame;
    badCrc[badCrc.size() - 2] ^= std::byte{0x5A};

    struct Case {
        char const*            what;
        bool                   catalogSays;
        std::vector<std::byte> frame;
        bool                   printed;
    };

    std::vector<Case> const cases{
      {    "checked frame, catalog says checked",  true, checkedFrame,  true},
      {  "unchecked frame, catalog says checked",  true,    unchecked, false},
      {  "checked frame, catalog says unchecked", false, checkedFrame, false},
      {"unchecked frame, catalog says unchecked", false,    unchecked,  true},
      {           "checked frame with a bad CRC",  true,       badCrc, false},
    };
    for(auto const& c : cases) {
        Decoded d;
        attach(d);
        d.printer.resolve = [say = c.catalogSays](std::uint32_t) {
            auto cat        = std::make_shared<UsbLog::Printer::Catalog>();
            cat->name       = "X";
            cat->frameCheck = say;
            return std::shared_ptr<UsbLog::Printer::Catalog const>{cat};
        };
        std::vector<std::byte> stream = helloPacket;
        // the hello carries the backend's run; the record packet must be of the same run
        auto const run = std::to_integer<unsigned>(helloPacket[8])
                       | (std::to_integer<unsigned>(helloPacket[9]) << 8U);
        auto       rec = packetOf(c.frame, 0);
        rec[8]         = static_cast<std::byte>(run & 0xFFU);
        rec[9]         = static_cast<std::byte>(run >> 8U);
        rec[12]        = UsbLog::Wire::headerCheckOf(
          std::span<std::byte const>{rec}.first<UsbLog::Wire::headerSize - 1>());
        stream.insert(stream.end(), rec.begin(), rec.end());
        stream.insert(stream.end(),
                      helloPacket.begin(),
                      helloPacket.end());   // confirms the sync behind it
        decodeInto(d, stream);
        bool const printed = d.messages.size() == 1 && d.messages[0] == "checked 1";
        if(printed != c.printed) { std::printf("  case: %s\n", c.what); }
        CHECK(printed == c.printed,
              "printed exactly when the frame is the kind the catalog says and intact");
        CHECK(c.printed || d.printer.decodeErrors == 1,
              "a refused frame is counted as not decoded");
    }

    // the loader: FrameCheck read; a catalog without one of its keys is malformed, refused, the key named (the build
    // writes it once, whole, after the link)
    auto const dir = std::filesystem::temp_directory_path() / "usblog_tests_catalogs";
    std::filesystem::create_directories(dir);
    std::ofstream{dir / "a_string_constants.json"}
      << R"({"StringConstants": [], "FrameCheck": true, "Types": {}})";
    std::ofstream{dir / "b_string_constants.json"}
      << R"({"StringConstants": [], "Sites": {}, "FrameCheck": true, "Types": {}})";
    std::ofstream{dir / "c_string_constants.json"}
      << R"({"StringConstants": [], "Sites": {}, "FrameCheck": false, "Types": {}})";
    std::ofstream{dir / "d_string_constants.json"}
      << R"({"StringConstants": [], "Sites": {}, "Types": {}})";
    std::string error;
    CHECK(UsbLog::Catalogs::loadFile(dir / "a_string_constants.json", error) == nullptr,
          "no Sites: malformed, refused");
    CHECK(error.contains("Sites"), "and the error names the key");
    auto const b = UsbLog::Catalogs::loadFile(dir / "b_string_constants.json", error);
    CHECK(b && b->frameCheck, "FrameCheck true");
    auto const cc = UsbLog::Catalogs::loadFile(dir / "c_string_constants.json", error);
    CHECK(cc && !cc->frameCheck, "FrameCheck false = an image without the check");
    error.clear();
    CHECK(UsbLog::Catalogs::loadFile(dir / "d_string_constants.json", error) == nullptr,
          "no FrameCheck: malformed, refused");
    CHECK(error.contains("FrameCheck"), "and the error names the key");
}
#endif

// A reader that attaches mid-run: the recorded stream cut at every byte offset of its first packets. From its first whole record on it decodes everything, in order, once the run's
// hello has come; what went out before that is "before the first", never lost; and from there it counts exactly.
void attachMidRunAtEveryOffset() {
    resetAll();
    int line = 0;
    for(int round = 0; round != 12; ++round) {
        for(int k = 0; k != 3; ++k) {
            UC_LOG_I("mid {}", line);
            ++line;
        }
        pumpAll();   // a hello after every three records, as the device's once a second
    }
    auto const w = FakeStream::wire;
    // packet starts, and which record each one is (-1: a hello)
    std::vector<std::size_t> starts;
    for(std::size_t at = 0; at < w.size(); at += packetSize(w, at)) { starts.push_back(at); }
    std::size_t const limit = starts.size() > 10 ? starts[10] : w.size();
    for(std::size_t cut = 0; cut <= limit; ++cut) {
        Decoded d;
        attach(d);
        decodeInto(d, std::span<std::byte const>{w}.subspan(cut), 1 + cut % 61);
        d.printer.finish();
        // the records that start at or after the cut
        std::vector<std::string> expected;
        int                      n = 0;
        for(std::size_t const at : starts) {
            bool const isHello = w[at + 1] == static_cast<std::byte>(UsbLog::Wire::helloChannel);
            if(isHello) { continue; }
            if(at >= cut) { expected.push_back(fmt::format("mid {}", n)); }
            ++n;
        }
        bool const same = d.messages == expected;
        if(!same) {
            std::printf("  cut at %zu: %zu decoded, %zu expected\n",
                        cut,
                        d.messages.size(),
                        expected.size());
        }
        CHECK(same, "every record from the join point on, in order");
        CHECK(d.printer.lostTotal() == 0, "nothing before the join point counted as lost");
        CHECK(!d.printer.failed(), "no anomaly, no decode error, no refused image");
        CHECK(d.printer.noHello == 0, "nothing left waiting for a hello");
    }
}

// The teardown of a session while the device keeps sending. The fake transfer layer completes every transfer in
// flight with data on each round of events (a device that always has something), a cancelled one with `cancelled` -
// except that the transfer of slot `raceSlot` completes with data once although its cancel was asked for (it had
// finished before the cancel reached it). Nothing may be submitted again once the teardown began, and it must end.
struct FakeOps {
    std::array<bool, 4>            inFlight{};
    std::array<bool, 4>            cancelAsked{};
    int                            submits{0};
    int                            raceSlot{-1};
    bool                           raceDone{false};
    UsbLog::TransferPool<FakeOps>* pool{};
    std::array<std::byte, 8>       data{};

    bool submit(std::size_t i) {
        ++submits;
        inFlight[i]    = true;
        cancelAsked[i] = false;
        return true;
    }

    void cancel(std::size_t i) {
        if(inFlight[i]) { cancelAsked[i] = true; }
    }

    void handleEvents() {
        for(std::size_t i = 0; i != inFlight.size(); ++i) {
            if(!inFlight[i]) { continue; }
            inFlight[i]     = false;
            bool const race = static_cast<int>(i) == raceSlot && !raceDone && cancelAsked[i];
            if(race) { raceDone = true; }
            if(cancelAsked[i] && !race) {
                pool->completed(i, UsbLog::TransferStatus::cancelled, {});
            } else {
                pool->completed(i, UsbLog::TransferStatus::completed, data);
            }
        }
    }
};

void teardownEndsWhileTheDeviceSends() {
    for(int raceSlot = -1; raceSlot != 4; ++raceSlot) {
        for(int stopKind = 0; stopKind != 3;
            ++stopKind) {   // the reader's own exit, a signal, the device gone
            FakeOps                       ops;
            UsbLog::TransferPool<FakeOps> pool{ops};
            ops.pool           = &pool;
            ops.raceSlot       = raceSlot;
            bool signalled     = false;
            pool.stopRequested = &signalled;
            std::size_t bytes  = 0;
            pool.onData        = [&](std::span<std::byte const> d) { bytes += d.size(); };
            CHECK(pool.start(), "four transfers in flight");
            for(int round = 0; round != 5; ++round) {
                ops.handleEvents();
            }   // reading: each one re-submitted
            CHECK(pool.active == 4 && bytes == 5 * 4 * 8,
                  "steady state: four in flight, all data delivered");
            if(stopKind == 1) { signalled = true; }
            if(stopKind == 2) {
                pool.completed(0, UsbLog::TransferStatus::noDevice, {});
                ops.inFlight[0] = false;
            }
            int const  submitsBefore = ops.submits;
            bool const ended         = pool.cancelAll(50);
            CHECK(ended, "the teardown ends while the device keeps sending");
            CHECK(ops.submits == submitsBefore, "nothing is submitted again during the teardown");
            CHECK(pool.active == 0, "no transfer left active");
        }
    }
}

// Overload: records keep the queue full, yet every hello() still goes in - a reader joining then gets its hello
// within a second (the room kept back for the hello and the markers).
void helloGetsThroughAFullQueue() {
    resetAll();
    int sent = 0;
    for(int round = 0; round != 20; ++round) {
        for(int k = 0; k != 200; ++k) {   // far more than the 1 KiB queue holds
            UC_LOG_I("over {}", sent);
            ++sent;
        }
        Backend::hello();
        FakeStream::room = 256;   // the host takes a little each turn
        Backend::pump<FakeStream>();
    }
    FakeStream::room = 1U << 30U;
    Backend::hello();
    pumpAll();
    std::size_t hellos = 0;
    auto const& w      = FakeStream::wire;
    for(std::size_t at = 0; at < w.size(); at += packetSize(w, at)) {
        hellos += w[at + 1] == static_cast<std::byte>(UsbLog::Wire::helloChannel) ? 1U : 0U;
    }
    CHECK(Backend::stats[0].dropped > 0, "the queue was overloaded");
    CHECK(hellos >= 22, "every hello() went in although the records kept the queue full");
    Decoded d;
    attach(d);
    d.printer.counter.emplace("over (\\d+)");
    decodeInto(d, w);
    CHECK(d.printer.counterFailures == 0 && !d.printer.failed(), "and the stream stays exact");
}

// The reserve does not starve itself: a burst fills the queue up to the reserve with nobody reading, then a hello,
// the drop markers (pump() with an endpoint that takes nothing) and the next hello must all go in; and the records
// refused because of the reserve are counted exactly.
void reserveHoldsHelloMarkerHello() {
    resetAll();
    int sent = 0;
    for(int k = 0; k != 400; ++k) {
        UC_LOG_I("burst {}", sent);
        ++sent;
    }
    Fake::context_ = UsbLog::Context::isr;
    for(int k = 0; k != 50; ++k) { UC_LOG_I("isr burst {}", k); }   // drops on a second channel too
    Fake::context_ = UsbLog::Context::thread;
    CHECK(Backend::stats[0].dropped > 0 && Backend::stats[1].dropped > 0,
          "the burst ran into the reserve");
    auto const before = Backend::queued();
    Backend::hello();
    FakeStream::room = 0;   // the endpoint takes nothing: pump() only puts the markers in
    Backend::pump<FakeStream>();
    Backend::hello();
    auto const after = Backend::queued();
    CHECK(after - before
            == 2 * (UsbLog::Wire::headerSize + UsbLog::Wire::helloSize)
                 + 2 * UsbLog::Wire::headerSize,
          "hello + a marker per dropping channel + hello all went in");
    FakeStream::room = 1U << 30U;
    while(Backend::pump<FakeStream>() != 0) {}
    Decoded d;
    attach(d);
    d.printer.counter.emplace("burst (\\d+)");
    decodeInto(d, FakeStream::wire);
    std::uint64_t const deviceDropped = Backend::stats[0].dropped + Backend::stats[1].dropped;
    CHECK(d.printer.lostTotal() == deviceDropped,
          "every record refused for the reserve counted lost, exactly");
    CHECK(d.printer.counterFailures == 0 && !d.printer.failed(), "the stream stays exact");
}

void idleAcceptsALoneFirstRecord() {
    resetAll();
    UC_LOG_I("lonely");
    while(Backend::pump<FakeStream>() != 0) {}   // the run's hello, then the record
    std::size_t const hello = packetSize(FakeStream::wire, 0);
    Decoded           d;
    attach(d);
    d.printer.feed(wire().first(hello));
    CHECK(!d.printer.decoder.inSync(), "out of sync, a lone packet waits for a confirmation");
    d.printer.idle();
    CHECK(d.printer.decoder.inSync(), "the quiet stream lets it through");
    d.printer.feed(wire().subspan(hello));
    CHECK(d.messages.size() == 1, "and the record behind it is decoded");
}

}   // namespace

// For the end-to-end test of the usblog program (CMakeLists.txt, usblog_replay): a raw stream with a cut start,
// garbage, drops and a restart, and a catalog (empty: the strings are inline here).
int writeFixture(std::string const& dir) {
    resetAll();
    for(int i = 0; i != 150; ++i) {
        UC_LOG_I("SOAK|T|{}", i);
    }   // overflows the 1 KiB queue: drops
    pumpAll();
    for(int i = 150; i != 160; ++i) { UC_LOG_I("SOAK|T|{}", i); }
    pumpAll();
    std::vector<std::byte> raw(FakeStream::wire.begin() + 5,
                               FakeStream::wire.end());   // starts inside a record
    raw.insert(raw.end(), {std::byte{0xC5}, std::byte{0x00}, std::byte{0x13}});   // garbage
    resetAll();   // the target restarts
    for(int i = 0; i != 5; ++i) { UC_LOG_I("SOAK|T|{}", i); }
    pumpAll();
    raw.insert(raw.end(), FakeStream::wire.begin(), FakeStream::wire.end());
    std::ofstream{dir + "/usblog_fixture.raw", std::ios::binary}.write(
      reinterpret_cast<char const*>(raw.data()),
      static_cast<std::streamsize>(raw.size()));
#if defined(REMOTE_FMT_FRAME_CHECK) && REMOTE_FMT_FRAME_CHECK
    constexpr bool checked = true;
#else
    constexpr bool checked = false;
#endif
    std::ofstream{dir + "/usblog_fixture_string_constants.json"}
      << R"({"StringConstants": [], "Sites": {}, "FrameCheck": )" << (checked ? "true" : "false")
      << R"(, "Types": {}})";
    // the image's hex: only the CRC descriptor, which is all usblog looks for (UsbLogCatalogs.hpp)
    std::ofstream{dir + "/usblog_fixture_flash.hex"}
      << intelHex(0x1000'0000U, descriptorBytes(knownCrcA));
    return 0;
}

int main(int    argc,
         char** argv) {
    if(argc == 3 && std::string_view{argv[1]} == "--fixture") { return writeFixture(argv[2]); }
    wireRoundTrip();
    basicLines();
    preemptAtEveryWrite();
    queueFullCountsExactly();
    tooBigIsAGap();
    faultFindsLockTaken();
    secondCoreHasItsChannels();
    slowAndAbsentHost();
    cutAndGarbageFuzz();
    restartIsReported();
    restartPastTheOldNumbers();
    trailingDropsAnnounced();
    packetInsideARecordIsNotARecord();
    concurrentProducerAndPump();
    duplicateIsAnAnomaly();
    imagesPerRun();
    attachMidRunAtEveryOffset();
    teardownEndsWhileTheDeviceSends();
    helloGetsThroughAFullQueue();
    reserveHoldsHelloMarkerHello();
#if defined(REMOTE_FMT_FRAME_CHECK) && REMOTE_FMT_FRAME_CHECK
    frameCheckFromTheCatalog();
#endif
    idleAcceptsALoneFirstRecord();
    if(failures != 0) {
        std::printf("%d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("usblog tests passed\n");
    return 0;
}
