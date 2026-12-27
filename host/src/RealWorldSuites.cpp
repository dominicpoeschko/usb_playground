// Suites closer to what a device meets in the field: port resets, EP0 traffic during data, full
// duplex, terminal programs, malformed requests, picotool, suspend and unplug.
#include "SuiteSupport.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace usbstress {
namespace {

    constexpr std::uint16_t LangEnglishUs = 0x0409;

    // ---- sysfs ---------------------------------------------------------------------------------

    // /sys/bus/usb/devices/<bus>-<port>.<port>... of the open device.
    std::filesystem::path sysfsPath(Device const& dev) {
        libusb_device* const        d = libusb_get_device(dev.handle());
        std::array<std::uint8_t, 8> ports{};
        int const   n    = libusb_get_port_numbers(d, ports.data(), static_cast<int>(ports.size()));
        std::string name = std::to_string(libusb_get_bus_number(d)) + "-";
        for(int i = 0; i < n; ++i) {
            name += (i == 0 ? "" : ".") + std::to_string(ports[static_cast<std::size_t>(i)]);
        }
        return std::filesystem::path{"/sys/bus/usb/devices"} / name;
    }

    std::string readAttr(std::filesystem::path const& file) {
        std::ifstream in{file};
        std::string   value;
        std::getline(in, value);
        return value;
    }

    bool writeAttr(std::filesystem::path const& file,
                   std::string_view             value) {
        std::ofstream out{file};
        out << value;
        out.flush();
        return static_cast<bool>(out);
    }

    bool writable(std::filesystem::path const& file) { return ::access(file.c_str(), W_OK) == 0; }

    constexpr std::string_view SysfsHint
      = "not writable; install usb_playground/udev/99-usb-playground.rules and replug";

    // Writes a value and puts the old one back when it goes out of scope.
    struct AttrGuard {
        std::filesystem::path file;
        std::string           old;

        AttrGuard(std::filesystem::path f,
                  std::string_view      value)
          : file{std::move(f)}
          , old{readAttr(file)} {
            writeAttr(file, value);
        }

        ~AttrGuard() { writeAttr(file, old); }

        AttrGuard(AttrGuard const&)            = delete;
        AttrGuard& operator=(AttrGuard const&) = delete;
    };

    // ---- small helpers -------------------------------------------------------------------------

    std::optional<std::string> echoBurst(Channel&         ch,
                                         std::mt19937&    rng,
                                         int              count,
                                         std::string_view where) {
        std::uniform_int_distribution<std::size_t> sizes{1, maxMessage};
        for(int m = 0; m < count; ++m) {
            if(auto why = echoOnce(ch, randomBytes(rng, sizes(rng)))) {
                return std::format("{}, message {}: {}", where, m, *why);
            }
        }
        return std::nullopt;
    }

    // Healthy, and not reset since the suite started.
    std::optional<std::string> healthyNoReboot(Device const& dev) {
        if(auto why = healthy(dev)) { return why; }
        auto const          s      = dev.stats();
        std::uint32_t const uptime = s.uptimeMs;
        auto const          suite  = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - suiteStart)
                                       .count();
        if(uptime < suite) {
            return std::format("the chip was reset during the suite (reset cause {})",
                               resetCauseName(s.resetCause));
        }
        return std::nullopt;
    }

    bool waitGone(Context const&            ctx,
                  Options const&            o,
                  std::chrono::milliseconds timeout) {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while(std::chrono::steady_clock::now() < deadline) {
            if(!Device::find(ctx, o.main, o.board)) { return true; }
            std::this_thread::sleep_for(100ms);
        }
        return false;
    }

    bool waitDeconfigured(std::filesystem::path const& device,
                          std::chrono::milliseconds    timeout) {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while(std::chrono::steady_clock::now() < deadline) {
            if(readAttr(device / "bConfigurationValue").empty()) { return true; }
            std::this_thread::sleep_for(100ms);
        }
        return false;
    }

    double mibPerSecond(std::uint64_t                       bytes,
                        std::chrono::steady_clock::duration d) {
        double const seconds = std::chrono::duration<double>(d).count();
        return seconds > 0 ? static_cast<double>(bytes) / (1024.0 * 1024.0) / seconds : 0.0;
    }

}   // namespace

// ---- busreset ------------------------------------------------------------------------------

int suiteBusReset(Context const& ctx,
                  Options const& o) {
    Report r;
    {
        auto const dev = open(ctx, o);
        dev.resetStats();
    }
    int const resets = static_cast<int>(10 * o.scale);
    r.check(std::format("{} USB port resets with data in flight, then echo integrity", resets),
            [&]() -> std::optional<std::string> {
                std::mt19937 rng{21};
                for(int i = 0; i < resets; ++i) {
                    {
                        auto dev = open(ctx, o);
                        auto ch  = rawChannel(dev);
                        dev.setMode(Mode::sourceSink, 1'000'000);
                        std::array<std::byte, 31 * 64> partial{};
                        ch->readExactly(partial, 500ms);
                        ch->write(randomBytes(rng, 1000), 500ms);
                        int const rc = libusb_reset_device(dev.handle());
                        if(rc != 0 && rc != LIBUSB_ERROR_NOT_FOUND) {
                            return std::format("round {}: libusb_reset_device: {}",
                                               i,
                                               libusb_error_name(rc));
                        }
                    }
                    auto dev = open(ctx, o, 10s);
                    auto ch  = rawChannel(dev);
                    dev.setMode(Mode::echo);
                    ch->drain();
                    if(auto why = echoBurst(*ch, rng, 5, std::format("round {}", i))) {
                        return std::format("{} ({})", *why, postMortem(ctx, o));
                    }
                }
                return std::nullopt;
            });
    r.check("the device saw every reset and was not rebooted", [&]() -> std::optional<std::string> {
        auto const          dev = open(ctx, o);
        std::uint32_t const n   = dev.stats().busResets;
        if(n < static_cast<std::uint32_t>(resets)) {
            return std::format("{} bus resets counted, expected at least {}", n, resets);
        }
        return healthyNoReboot(dev);
    });
    return r.failures;
}

// ---- ctrlstorm -----------------------------------------------------------------------------

int suiteCtrlStorm(Context const& ctx,
                   Options const& o) {
    Report r;
    auto   dev = open(ctx, o);
    auto   ch  = rawChannel(dev);
    dev.setMode(Mode::echo);
    ch->drain();
    dev.resetStats();

    auto const duration = std::chrono::seconds{6 * o.scale};
    r.check(
      std::format("{} s of echo while a second thread floods EP0", duration.count()),
      [&]() -> std::optional<std::string> {
          std::atomic<bool>        stop{false};
          std::atomic<std::size_t> requests{0};
          std::atomic<bool>        controlFailed{false};
          std::string              controlError;

          std::jthread control{[&] {
              std::array<std::byte, 255> buffer{};
              auto const devIn = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_DEVICE);
              while(!stop && !controlFailed) {
                  int const results[] = {
                    dev.controlIn(devIn,
                                  LIBUSB_REQUEST_GET_STATUS,
                                  0,
                                  0,
                                  std::span{buffer}.first(2)),
                    dev.controlIn(devIn,
                                  LIBUSB_REQUEST_GET_DESCRIPTOR,
                                  0x0100,
                                  0,
                                  std::span{buffer}.first(18)),
                    dev.controlIn(devIn, LIBUSB_REQUEST_GET_DESCRIPTOR, 0x0200, 0, buffer),
                    dev.controlIn(devIn,
                                  LIBUSB_REQUEST_GET_DESCRIPTOR,
                                  0x0302,
                                  LangEnglishUs,
                                  buffer),
                  };
                  for(int const rc : results) {
                      if(rc < 0) {
                          controlError  = libusb_error_name(rc);
                          controlFailed = true;
                          break;
                      }
                  }
                  try {
                      (void)dev.stats();
                  } catch(std::exception const& e) {
                      controlError  = e.what();
                      controlFailed = true;
                  }
                  requests += 5;
              }
          }};

          std::mt19937               rng{22};
          auto const                 end      = std::chrono::steady_clock::now() + duration;
          std::size_t                messages = 0;
          std::optional<std::string> failure;
          while(std::chrono::steady_clock::now() < end && !controlFailed) {
              if(auto why = echoBurst(*ch, rng, 1, std::format("after {} messages", messages))) {
                  failure = *why;
                  break;
              }
              ++messages;
          }
          stop = true;
          control.join();
          if(!controlError.empty()) {
              return std::format("control request failed after {}: {}",
                                 requests.load(),
                                 controlError);
          }
          if(failure) { return std::format("{} ({})", *failure, postMortem(ctx, o)); }
          std::println("        {} messages, {} control requests", messages, requests.load());
          return std::nullopt;
      });
    r.check("device counters clean", [&] { return healthyNoReboot(dev); });
    return r.failures;
}

// ---- duplex --------------------------------------------------------------------------------

int suiteDuplex(Context const& ctx,
                Options const& o) {
    std::uint32_t const Length = o.scale * 1024U * 1024U;

    Report                      r;
    auto                        dev = open(ctx, o);
    auto const                  l   = dev.layout();
    auto                        ch  = userChannel(dev);
    std::unique_ptr<UsbChannel> stream;
    if(l.streamInterface) {
        dev.claim(*l.streamInterface);
        stream = std::make_unique<UsbChannel>(dev, 0, l.streamEndpoint);
    }
    dev.setMode(Mode::idle);
    ch->drain();
    if(stream) { stream->drain(); }
    dev.resetStats();

    std::mt19937 rng{23};
    auto const   out = patternBytes(Length);

    std::optional<std::string>          inResult;
    std::optional<std::string>          streamResult;
    std::size_t                         written = 0;
    std::chrono::steady_clock::duration inTime{};
    std::chrono::steady_clock::duration outTime{};
    std::chrono::steady_clock::duration streamTime{};

    dev.setMode(Mode::duplex, Length);
    auto const start = std::chrono::steady_clock::now();
    {
        std::jthread reader{[&] {
            inResult = readPattern(*ch, Length);
            inTime   = std::chrono::steady_clock::now() - start;
        }};
        std::jthread streamReader{[&] {
            if(!stream) { return; }
            streamResult = readPattern(*stream, Length);
            streamTime   = std::chrono::steady_clock::now() - start;
        }};
        while(written < Length) {
            auto const chunk
              = std::span{out}.subspan(written, std::min<std::size_t>(4096, Length - written));
            std::size_t const n = ch->write(chunk, 5s);
            written += n;
            if(n < chunk.size()) { break; }
        }
        outTime = std::chrono::steady_clock::now() - start;
    }

    r.check(std::format("device to host: {} MiB of the pattern", o.scale),
            [&] { return inResult; });
    if(stream) {
        r.check(std::format("IN-only stream at the same time: {} MiB", o.scale),
                [&] { return streamResult; });
    }
    r.check(std::format("host to device: {} MiB arrive complete and intact", o.scale),
            [&]() -> std::optional<std::string> {
                if(written != Length) {
                    return std::format("only {} of {} bytes accepted", written, Length);
                }
                UsbStress::Stats s{};
                for(int i = 0; i < 50; ++i) {
                    s = dev.stats();
                    if(s.rxBytes == Length) { break; }
                    std::this_thread::sleep_for(100ms);
                }
                UsbStress::Adler32 adler;
                adler.update(out);
                if(std::uint32_t const rx = s.rxBytes; rx != Length) {
                    return std::format("device received {} of {} bytes", rx, Length);
                }
                return checkReceived(s, adler.value());
            });
    std::println("        out {:.2f} MiB/s, in {:.2f} MiB/s{}",
                 mibPerSecond(written, outTime),
                 mibPerSecond(Length, inTime),
                 stream ? std::format(", stream {:.2f} MiB/s", mibPerSecond(Length, streamTime))
                        : std::string{});
    dev.setMode(Mode::idle);
    // Three bulk flows share one full-speed bus here, so an endpoint may wait over a second for
    // the host; what counts is that everything arrived, checked above.
    r.check("no rejected sends, no reboot", [&]() -> std::optional<std::string> {
        auto const s = dev.stats();
        std::println("        {} sends waited over a second for the host",
                     std::uint32_t{s.sendStalls});
        if(std::uint32_t const n = s.sendRejected; n != 0) {
            return std::format("{} rejected sends", n);
        }
        auto const suite = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - suiteStart)
                             .count();
        if(std::uint32_t{s.uptimeMs} < suite) { return "the chip was reset during the suite"; }
        return std::nullopt;
    });
    return r.failures;
}

// ---- fast ----------------------------------------------------------------------------------

// Several transfers permanently in flight, each resubmitted from its own callback, so the bus
// never waits for the host.
struct Pump {
    Context const&                      ctx;
    Device const&                       dev;
    unsigned char                       endpoint;
    std::uint64_t                       total;
    std::size_t                         transferSize;
    std::vector<std::vector<std::byte>> buffers;
    std::vector<libusb_transfer*>       transfers;

    std::mutex              m{};
    std::condition_variable cv{};
    std::uint64_t           received{};   // verified so far
    std::size_t             inFlight{};
    std::string             error{};
    bool                    submitting{true};

    static void callback(libusb_transfer* t) { static_cast<Pump*>(t->user_data)->done(t); }

    void done(libusb_transfer* t) {
        std::lock_guard const lock{m};
        --inFlight;
        if(t->status != LIBUSB_TRANSFER_COMPLETED && t->status != LIBUSB_TRANSFER_TIMED_OUT) {
            if(error.empty()) { error = std::format("transfer status {}", int{t->status}); }
        } else {
            auto const* const data
              = static_cast<std::byte const*>(static_cast<void const*>(t->buffer));
            for(int i = 0; i < t->actual_length; ++i) {
                if(data[i] != UsbStress::patternByte(received + static_cast<std::uint64_t>(i))) {
                    if(error.empty()) {
                        error = std::format("pattern broken at byte {}",
                                            received + static_cast<std::uint64_t>(i));
                    }
                    break;
                }
            }
            received += static_cast<std::uint64_t>(t->actual_length);
            if(t->status == LIBUSB_TRANSFER_TIMED_OUT && t->actual_length == 0 && error.empty()) {
                error = std::format("stalled after {} of {} bytes", received, total);
            }
        }
        if(submitting && error.empty() && received + (inFlight * transferSize) < total) {
            if(int const rc = libusb_submit_transfer(t); rc == 0) {
                ++inFlight;
            } else if(error.empty()) {
                error = std::format("resubmit: {}", libusb_error_name(rc));
            }
        }
        if(inFlight == 0 || received >= total || !error.empty()) { cv.notify_all(); }
    }

    // Returns how long it took, or the error.
    std::optional<std::string> run(std::size_t                          transfersInFlight,
                                   std::chrono::steady_clock::duration& elapsed) {
        buffers.resize(transfersInFlight);
        transfers.resize(transfersInFlight, nullptr);
        auto const start = std::chrono::steady_clock::now();
        {
            std::unique_lock lock{m};
            for(std::size_t i = 0; i < transfersInFlight; ++i) {
                buffers[i].resize(transferSize);
                transfers[i] = libusb_alloc_transfer(0);
                libusb_fill_bulk_transfer(
                  transfers[i],
                  dev.handle(),
                  endpoint,
                  static_cast<unsigned char*>(static_cast<void*>(buffers[i].data())),
                  static_cast<int>(transferSize),
                  callback,
                  this,
                  3000);
                if(int const rc = libusb_submit_transfer(transfers[i]); rc != 0) {
                    error = std::format("submit: {}", libusb_error_name(rc));
                    break;
                }
                ++inFlight;
            }
            cv.wait_for(lock, 120s, [&] {
                return (received >= total) || !error.empty() || inFlight == 0;
            });
            submitting = false;
            for(auto* const t : transfers) {
                if(t != nullptr) { libusb_cancel_transfer(t); }
            }
            cv.wait_for(lock, 5s, [&] { return inFlight == 0; });
        }
        elapsed = std::chrono::steady_clock::now() - start;
        for(auto* const t : transfers) {
            if(t != nullptr) { libusb_free_transfer(t); }
        }
        if(!error.empty()) { return error; }
        if(received < total) { return std::format("only {} of {} bytes", received, total); }
        return std::nullopt;
    }
};

int suiteFast(Context const& ctx,
              Options const& o) {
    std::uint32_t const          Length       = 2U * o.scale * 1024U * 1024U;
    static constexpr std::size_t TransferSize = 16384;

    Report     r;
    auto       dev = open(ctx, o);
    auto const l   = dev.layout();
    if(!l.fastInterface || !l.streamInterface) {
        r.skip("throughput endpoint", "bulk only");
        return r.failures;
    }
    dev.claim(*l.fastInterface);
    dev.claim(*l.streamInterface);
    dev.setMode(Mode::idle);
    dev.resetStats();

    auto measure = [&](std::string_view what,
                       unsigned char    endpoint,
                       Mode             mode,
                       std::size_t      inFlight,
                       std::size_t      transferSize) -> std::optional<std::string> {
        // A halt clear puts both sides' data toggle back and drops what the device had armed, so
        // each measurement starts from a known state.
        libusb_clear_halt(dev.handle(), endpoint);
        UsbChannel drain{dev, 0, endpoint};
        drain.drain(300ms);
        Pump                                pump{.ctx          = ctx,
                                                 .dev          = dev,
                                                 .endpoint     = endpoint,
                                                 .total        = Length,
                                                 .transferSize = transferSize,
                                                 .buffers      = {},
                                                 .transfers    = {}};
        std::chrono::steady_clock::duration elapsed{};
        dev.setMode(mode, Length);
        auto why = pump.run(inFlight, elapsed);
        dev.setMode(Mode::idle);
        std::println("        {:<34} {:.3f} MiB/s", what, mibPerSecond(pump.received, elapsed));
        return why;
    };

    r.check("stream endpoint, one transfer in flight", [&] {
        return measure("stream, 1 transfer", l.streamEndpoint, Mode::stream, 1, TransferSize);
    });
    r.check("stream endpoint, 4 transfers in flight", [&] {
        return measure("stream, 4 transfers", l.streamEndpoint, Mode::stream, 4, TransferSize);
    });
    r.check("throughput endpoint, one transfer in flight", [&] {
        return measure("fast, 1 transfer", l.fastEndpoint, Mode::fast, 1, TransferSize);
    });
    r.check("throughput endpoint, 4 transfers in flight", [&] {
        return measure("fast, 4 transfers", l.fastEndpoint, Mode::fast, 4, TransferSize);
    });
    r.check("throughput endpoint, 4 transfers of 64 KiB",
            [&] { return measure("fast, 4 x 64 KiB", l.fastEndpoint, Mode::fast, 4, 65536); });
    // The same endpoint the application sends messages on: each message ends in a short or
    // zero-length packet, which ends the host's transfer too.
    r.check("data endpoint (4 KiB messages), 4 transfers in flight", [&] {
        return measure("data endpoint, 4 transfers",
                       l.inEndpoint,
                       Mode::sourceFull,
                       4,
                       TransferSize);
    });
    // The stack's byte-stream mixin, on one endpoint: what an application gets without a
    // test-only endpoint like FastIn.
    if(l.libStreamInterface) {
        dev.claim(*l.libStreamInterface);
        r.check("the stack's byte-stream mixin, 4 transfers in flight", [&] {
            return measure("byte-stream mixin, 4 transfers",
                           l.libStreamEndpoint,
                           Mode::libStream,
                           4,
                           TransferSize);
        });
    }

    // What cdc_acm does: many small reads queued at once, rather than a few large ones.
    r.check("throughput endpoint, 16 transfers of 512 B",
            [&] { return measure("fast, 16 x 512 B", l.fastEndpoint, Mode::fast, 16, 512); });
    r.check("throughput endpoint, 32 transfers of 256 B",
            [&] { return measure("fast, 32 x 256 B", l.fastEndpoint, Mode::fast, 32, 256); });
    r.check("throughput endpoint, 16 transfers of 4 KiB",
            [&] { return measure("fast, 16 x 4 KiB", l.fastEndpoint, Mode::fast, 16, 4096); });

    // One endpoint is not polled often enough to fill a full-speed bus; two are.
    r.check("both throughput endpoints at once, 4 transfers each",
            [&]() -> std::optional<std::string> {
                for(unsigned char const ep : {l.fastEndpoint, l.fastEndpoint2}) {
                    libusb_clear_halt(dev.handle(), ep);
                    UsbChannel drain{dev, 0, ep};
                    drain.drain(200ms);
                }
                Pump                                a{.ctx          = ctx,
                                                      .dev          = dev,
                                                      .endpoint     = l.fastEndpoint,
                                                      .total        = Length,
                                                      .transferSize = TransferSize,
                                                      .buffers      = {},
                                                      .transfers    = {}};
                Pump                                b{.ctx          = ctx,
                                                      .dev          = dev,
                                                      .endpoint     = l.fastEndpoint2,
                                                      .total        = Length,
                                                      .transferSize = TransferSize,
                                                      .buffers      = {},
                                                      .transfers    = {}};
                std::chrono::steady_clock::duration ta{};
                std::chrono::steady_clock::duration tb{};
                std::optional<std::string>          whyA;
                std::optional<std::string>          whyB;
                dev.setMode(Mode::fast, Length);
                auto const start = std::chrono::steady_clock::now();
                {
                    std::jthread second{[&] { whyB = b.run(4, tb); }};
                    whyA = a.run(4, ta);
                }
                auto const elapsed = std::chrono::steady_clock::now() - start;
                dev.setMode(Mode::idle);
                std::println("        {:<34} {:.3f} MiB/s ({:.3f} + {:.3f})",
                             "both endpoints",
                             mibPerSecond(a.received + b.received, elapsed),
                             mibPerSecond(a.received, ta),
                             mibPerSecond(b.received, tb));
                if(whyA) { return std::format("endpoint 1: {}", *whyA); }
                if(whyB) { return std::format("endpoint 2: {}", *whyB); }
                return std::nullopt;
            });

    // A measurement ends by cancelling the transfers, which leaves the device with a send nobody
    // reads; the stall it counts for that is expected here.
    r.check("no rejected sends, no reboot", [&]() -> std::optional<std::string> {
        auto const s = dev.stats();
        if(std::uint32_t const n = s.sendRejected; n != 0) {
            return std::format("{} rejected sends", n);
        }
        auto const suite = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - suiteStart)
                             .count();
        if(std::uint32_t{s.uptimeMs} < suite) { return "the chip was reset during the suite"; }
        return std::nullopt;
    });
    return r.failures;
}

// ---- throughput ----------------------------------------------------------------------------

// One direction at a time, then echo, with the data checked. The floor catches a device that
// stalls per packet, not a slow host.
int suiteThroughput(Context const& ctx,
                    Options const& o) {
    std::uint32_t const Length   = 2U * o.scale * 1024U * 1024U;
    unsigned const      MiB      = 2U * o.scale;
    auto const          echoTime = std::chrono::seconds{3 * o.scale};
    Report              r;
    auto                dev = open(ctx, o);
    // open() read the device's build with its stats: the floor is the board's and that build's.
    double const MinMiBps = throughputFloor(o.board, deviceVariant);
    auto const   l        = dev.layout();
    auto         ch       = userChannel(dev);
    dev.setMode(Mode::idle);
    ch->drain();
    dev.resetStats();

    auto rate = [&](std::string_view                    what,
                    std::uint64_t                       bytes,
                    std::chrono::steady_clock::duration d) -> std::optional<std::string> {
        double const mibps = mibPerSecond(bytes, d);
        std::println("        {}: {:.3f} MiB/s ({} bytes in {:.2f} s)",
                     what,
                     mibps,
                     bytes,
                     std::chrono::duration<double>(d).count());
        if(mibps < MinMiBps) {
            return std::format("{:.3f} MiB/s is below the floor of {} MiB/s for {} {}",
                               mibps,
                               MinMiBps,
                               o.board,
                               UsbStress::variantName(deviceVariant));
        }
        return std::nullopt;
    };

    r.check(std::format("device to host (source, full-size chunks): {} MiB", MiB),
            [&]() -> std::optional<std::string> {
                auto const t0 = std::chrono::steady_clock::now();
                dev.setMode(Mode::sourceFull, Length);
                if(auto why = readPattern(*ch, Length)) { return why; }
                return rate("in", Length, std::chrono::steady_clock::now() - t0);
            });

    if(l.streamInterface) {
        r.check(std::format("device to host on the IN-only stream: {} MiB", MiB),
                [&]() -> std::optional<std::string> {
                    dev.claim(*l.streamInterface);
                    UsbChannel stream{dev, 0, l.streamEndpoint};
                    stream.drain();
                    auto const t0 = std::chrono::steady_clock::now();
                    dev.setMode(Mode::stream, Length);
                    if(auto why = readPattern(stream, Length)) { return why; }
                    return rate("stream", Length, std::chrono::steady_clock::now() - t0);
                });
    }

    r.check(std::format("host to device (sink): {} MiB, checked", MiB),
            [&]() -> std::optional<std::string> {
                dev.setMode(Mode::sink);
                std::this_thread::sleep_for(100ms);
                dev.resetStats();
                std::this_thread::sleep_for(100ms);
                std::mt19937 rng{30};
                auto const   data    = patternBytes(Length);
                std::size_t  written = 0;
                auto const   t0      = std::chrono::steady_clock::now();
                while(written < Length) {
                    auto const chunk
                      = std::span{data}.subspan(written,
                                                std::min<std::size_t>(4096, Length - written));
                    std::size_t const n = ch->write(chunk, 5s);
                    written += n;
                    if(n < chunk.size()) { break; }
                }
                UsbStress::Stats s{};
                for(int i = 0; i < 100; ++i) {
                    s = dev.stats();
                    if(s.rxBytes == written) { break; }
                    std::this_thread::sleep_for(20ms);
                }
                auto const elapsed = std::chrono::steady_clock::now() - t0;
                if(written != Length) {
                    return std::format("only {} of {} bytes accepted", written, Length);
                }
                if(std::uint32_t const rx = s.rxBytes; rx != Length) {
                    return std::format("device received {} of {} bytes", rx, Length);
                }
                UsbStress::Adler32 adler;
                adler.update(data);
                if(auto why = checkReceived(s, adler.value())) { return why; }
                return rate("out", Length, elapsed);
            });

    r.check(std::format("echo: {}-byte messages for {} s", maxMessage, echoTime.count()),
            [&]() -> std::optional<std::string> {
                dev.setMode(Mode::echo);
                ch->drain();
                std::mt19937  rng{31};
                std::uint64_t bytes = 0;
                auto const    t0    = std::chrono::steady_clock::now();
                auto const    end   = t0 + echoTime;
                while(std::chrono::steady_clock::now() < end) {
                    if(auto why = echoOnce(*ch, randomBytes(rng, maxMessage))) {
                        return std::format("after {} bytes: {}", bytes, *why);
                    }
                    bytes += maxMessage;
                }
                return rate("echo (round trip)", bytes, std::chrono::steady_clock::now() - t0);
            });

    dev.setMode(Mode::idle);
    r.check("device counters clean", [&] { return healthyNoReboot(dev); });
    return r.failures;
}

// ---- cpu ------------------------------------------------------------------------------------

// What each data path costs the core. The device counts its main loop's idle turns and the
// cycles its USB interrupt takes (the firmware's CpuMeter.hpp); an idle turn always costs the
// same, so the rate of idle turns under load against the rate of an idle device is the share of
// the core that is left over - what the interrupt took included. One line per path:
//
//   MiB/s, CPU share in all, the interrupt's share of it, cycles per byte, interrupts per second,
//   bytes per interrupt
//
// Nothing here has a floor: the numbers are for RESULTS.md, before and after a change to a data
// path, and with --api both for the two interfaces of one image. Run it with no log printer on
// the board's probe - RTT traffic is work for the core too.
int suiteCpu(Context const& ctx,
             Options const& o) {
    auto const Window = std::chrono::seconds{3 * o.scale};

    Report     r;
    auto       dev = open(ctx, o);
    auto const l   = dev.layout();
    auto       ch  = userChannel(dev);
    dev.setMode(Mode::idle);
    ch->drain();
    dev.resetStats();

    struct Sample {
        UsbStress::Stats                      stats;
        std::chrono::steady_clock::time_point at;
    };

    auto sample = [&] { return Sample{dev.stats(), std::chrono::steady_clock::now()}; };

    double idleTurnsPerSecond = 0;

    // The counters wrap, so differences are taken in 32 bits.
    auto report =
      [&](std::string_view what, Sample const& a, Sample const& b, std::uint64_t bytes) {
          double const seconds = std::chrono::duration<double>(b.at - a.at).count();
          double const turns   = static_cast<std::uint32_t>(b.stats.idleTurns - a.stats.idleTurns);
          double const isrs = static_cast<std::uint32_t>(b.stats.usbIsrCount - a.stats.usbIsrCount);
          double const isrCycles
            = static_cast<std::uint32_t>(b.stats.usbIsrCycles - a.stats.usbIsrCycles);
          double const hz       = b.stats.cpuHz;
          double const cpu      = 1.0 - (turns / seconds) / idleTurnsPerSecond;
          double const isrShare = isrCycles / (hz * seconds);
          double const rate     = static_cast<double>(bytes) / seconds;
          std::println(
            "        {:<26} {:6.3f} MiB/s  cpu {:5.1f} %  (irq {:5.1f} %)  {:6.0f} "
            "cycles/byte  {:6.0f} irq/s  {:5.0f} bytes/irq",
            what,
            rate / (1024.0 * 1024.0),
            100.0 * cpu,
            100.0 * isrShare,
            bytes == 0 ? 0.0 : cpu * hz / rate,
            isrs / seconds,
            isrs == 0 ? 0.0 : static_cast<double>(bytes) / isrs);
      };

    r.check("an idle device, as the reference", [&]() -> std::optional<std::string> {
        auto const a = sample();
        std::this_thread::sleep_for(Window);
        auto const b = sample();
        if(b.stats.cpuHz == 0) { return "the device reports no core clock"; }
        double const seconds = std::chrono::duration<double>(b.at - a.at).count();
        idleTurnsPerSecond
          = static_cast<std::uint32_t>(b.stats.idleTurns - a.stats.idleTurns) / seconds;
        if(idleTurnsPerSecond < 100) {
            return std::format("only {:.0f} idle turns a second", idleTurnsPerSecond);
        }
        std::println(
          "        {:<26} {:.0f} idle turns/s = {:.0f} cycles a turn, {:.0f} irq/s taking "
          "{:.2f} %, {}",
          "idle",
          idleTurnsPerSecond,
          b.stats.cpuHz / idleTurnsPerSecond,
          static_cast<std::uint32_t>(b.stats.usbIsrCount - a.stats.usbIsrCount) / seconds,
          100.0 * static_cast<std::uint32_t>(b.stats.usbIsrCycles - a.stats.usbIsrCycles)
            / (b.stats.cpuHz * seconds),
          UsbStress::variantName(deviceVariant));
        return std::nullopt;
    });
    if(idleTurnsPerSecond < 100) {
        // --only left the reference out: taken all the same, without a line of its own.
        auto const a = sample();
        std::this_thread::sleep_for(1s);
        auto const b       = sample();
        idleTurnsPerSecond = static_cast<std::uint32_t>(b.stats.idleTurns - a.stats.idleTurns)
                           / std::chrono::duration<double>(b.at - a.at).count();
        if(idleTurnsPerSecond < 100) { return r.failures + 1; }
    }

    // Device to host: the device sends for as long as the window lasts and is then cut off.
    auto deviceToHost = [&](std::string_view what,
                            Channel&         in,
                            unsigned char    endpoint,
                            Mode             mode) -> std::optional<std::string> {
        std::vector<std::byte> buffer(16384);
        dev.setMode(mode, 0xFFFF'FFFFU);
        // The first reads carry the start-up; the window begins behind them.
        std::uint64_t warm = 0;
        while(warm < 65536) {
            std::size_t const n = in.readSome(buffer, 2s);
            if(n == 0) { break; }
            warm += n;
        }
        if(warm < 65536) {
            dev.setMode(Mode::idle);
            return std::format("the device stopped after {} bytes", warm);
        }
        auto const    a     = sample();
        std::uint64_t bytes = 0;
        while(std::chrono::steady_clock::now() - a.at < Window) {
            std::size_t const n = in.readSome(buffer, 2s);
            if(n == 0) { break; }
            bytes += n;
        }
        auto const b = sample();
        dev.setMode(Mode::idle);
        if(endpoint != 0) { libusb_clear_halt(dev.handle(), endpoint); }
        in.drain(300ms);
        if(bytes == 0) { return "nothing came in the window"; }
        report(what, a, b, bytes);
        return std::nullopt;
    };

    r.check("device to host, messages of the largest size",
            [&] { return deviceToHost("in, messages", *ch, 0, Mode::sourceFull); });
    if(l.streamInterface) {
        dev.claim(*l.streamInterface);
        r.check("device to host on the IN-only interface", [&] {
            UsbChannel stream{dev, 0, l.streamEndpoint};
            return deviceToHost("in, IN-only interface", stream, l.streamEndpoint, Mode::stream);
        });
    }
    if(l.libStreamInterface) {
        dev.claim(*l.libStreamInterface);
        r.check("device to host through the byte-stream mixin", [&] {
            UsbChannel stream{dev, 0, l.libStreamEndpoint};
            return deviceToHost("in, byte stream", stream, l.libStreamEndpoint, Mode::libStream);
        });
    }
    if(l.fastInterface) {
        dev.claim(*l.fastInterface);
        r.check("device to host from the interrupt (the throughput endpoint)", [&] {
            UsbChannel fast{dev, 0, l.fastEndpoint};
            return deviceToHost("in, from the interrupt", fast, l.fastEndpoint, Mode::fast);
        });
    }

    r.check("host to device, checked by the device", [&]() -> std::optional<std::string> {
        dev.setMode(Mode::sink);
        std::this_thread::sleep_for(100ms);
        dev.resetStats();
        std::this_thread::sleep_for(100ms);
        auto const    data = patternBytes(4096 * 251);   // whole periods: every chunk continues it
        std::uint64_t written = 0;
        auto          next    = [&] {
            auto const chunk = std::span{data}.subspan(written % data.size(), 4096);
            return ch->write(chunk, 5s);
        };
        // Whole chunks only: a short write would leave the next one off the buffer's grid.
        while(written < 65536) {
            std::size_t const n = next();
            written += n;
            if(n != 4096) { return std::format("the device took only {} bytes", written); }
        }
        auto const          a     = sample();
        std::uint64_t const start = written;
        while(std::chrono::steady_clock::now() - a.at < Window) {
            std::size_t const n = next();
            written += n;
            if(n != 4096) { break; }
        }
        auto const b = sample();
        for(int i = 0; i < 100 && dev.stats().rxBytes != static_cast<std::uint32_t>(written); ++i) {
            std::this_thread::sleep_for(20ms);
        }
        auto const s = dev.stats();
        dev.setMode(Mode::idle);
        if(s.rxFirstBadOffset != UsbStress::noMismatch) {
            return std::format("the pattern broke at byte {}", std::uint32_t{s.rxFirstBadOffset});
        }
        if(std::uint32_t const rx = s.rxBytes; rx != static_cast<std::uint32_t>(written)) {
            return std::format("device received {} of {} bytes", rx, written);
        }
        report("out, checked", a, b, written - start);
        return std::nullopt;
    });

    r.check("echo, messages of the largest size", [&]() -> std::optional<std::string> {
        dev.setMode(Mode::echo);
        ch->drain();
        std::mt19937  rng{32};
        auto const    a     = sample();
        std::uint64_t bytes = 0;
        while(std::chrono::steady_clock::now() - a.at < Window) {
            if(auto why = echoOnce(*ch, randomBytes(rng, maxMessage))) {
                return std::format("after {} bytes: {}", bytes, *why);
            }
            bytes += maxMessage;
        }
        auto const b = sample();
        dev.setMode(Mode::idle);
        report("echo (each way)", a, b, bytes);
        return std::nullopt;
    });

    dev.setMode(Mode::idle);
    r.check("device counters clean", [&] { return healthyNoReboot(dev); });
    return r.failures;
}

// ---- ttyreopen -----------------------------------------------------------------------------

int suiteTtyReopen(Context const& ctx,
                   Options const& o) {
    Report r;
    if(o.main != Main::tty) {
        r.skip("terminal program behaviour", "tty only");
        return r.failures;
    }
    auto dev = open(ctx, o);
    dev.resetStats();

    auto const path = [&]() -> std::filesystem::path {
        auto const deadline = std::chrono::steady_clock::now() + 5s;
        while(std::chrono::steady_clock::now() < deadline) {
            if(auto p = ttyPath(dev.serial())) { return *p; }
            std::this_thread::sleep_for(100ms);
        }
        throw std::runtime_error{"no /dev/serial/by-id entry for serial " + dev.serial()};
    }();

    r.check(
      "30 open/close cycles with a baud change and echo each",
      [&]() -> std::optional<std::string> {
          static constexpr std::array<unsigned, 6> bauds{9600, 115200, 1200, 57600, 921600, 300};
          std::mt19937                             rng{24};
          for(int i = 0; i < 30; ++i) {
              TtyChannel tty{path};
              tty.setBaud(bauds[static_cast<std::size_t>(i) % bauds.size()]);
              dev.setMode(Mode::echo);
              tty.drain();
              if(auto why = echoBurst(tty, rng, 3, std::format("cycle {}", i))) {
                  return std::format("{} ({})", *why, postMortem(ctx, o));
              }
          }
          return std::nullopt;
      });

    r.check("SERIAL_STATE notifications reach the tty's modem lines",
            [&]() -> std::optional<std::string> {
                TtyChannel tty{path};
                auto const send = [&](std::uint16_t bits) {
                    return dev.controlOut(
                      reqType(LIBUSB_REQUEST_TYPE_VENDOR, LIBUSB_RECIPIENT_DEVICE),
                      std::to_underlying(UsbStress::Request::serialState),
                      bits,
                      0);
                };
                // bit 0 DCD, bit 1 DSR (PSTN 1.2, table 31)
                for(auto const& [bits, want] :
                    {
                      std::pair{std::uint16_t{0x3}, TIOCM_CAR | TIOCM_DSR},
                      std::pair{std::uint16_t{0x0},                     0},
                      std::pair{std::uint16_t{0x2},             TIOCM_DSR}
                })
                {
                    if(int const rc = send(bits); rc < 0) {
                        return std::format("serialState request: {}", libusb_error_name(rc));
                    }
                    int got = -1;
                    for(int i = 0; i < 50; ++i) {
                        std::this_thread::sleep_for(10ms);
                        got = tty.modemLines() & (TIOCM_CAR | TIOCM_DSR);
                        if(got == want) { break; }
                    }
                    if(got != want) {
                        return std::format("state {:#x}: modem lines {:#x}, expected {:#x}",
                                           bits,
                                           got,
                                           want);
                    }
                }
                return std::nullopt;
            });

    r.check("a break (tcsendbreak, SEND_BREAK) is accepted", [&]() -> std::optional<std::string> {
        TtyChannel tty{path};
        try {
            tty.sendBreak();
        } catch(std::exception const& e) { return std::format("SEND_BREAK refused: {}", e.what()); }
        std::mt19937 rng{25};
        dev.setMode(Mode::echo);
        tty.drain();
        return echoBurst(tty, rng, 3, "after the break");
    });

    r.check("data queued while the port is closed (DTR off) arrives once it is opened",
            [&]() -> std::optional<std::string> {
                static constexpr std::uint32_t Length = 100'000;
                dev.setMode(Mode::idle);
                std::this_thread::sleep_for(200ms);
                dev.resetStats();
                dev.setMode(Mode::source, Length);
                std::this_thread::sleep_for(1s);
                if(std::uint32_t const tx = dev.stats().txBytes; tx != 0) {
                    return std::format("{} bytes were sent although no one had the port open", tx);
                }
                TtyChannel tty{path};
                return readPattern(tty, Length);
            });
    dev.setMode(Mode::idle);
    r.check("device counters clean", [&] { return healthyNoReboot(dev); });
    return r.failures;
}

// ---- badrequests ---------------------------------------------------------------------------

int suiteBadRequests(Context const& ctx,
                     Options const& o) {
    Report     r;
    auto       dev = open(ctx, o);
    auto const l   = dev.layout();

    auto const devIn   = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_DEVICE);
    auto const devOut  = devIn;
    auto const ifIn    = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_INTERFACE);
    auto const ifOut   = ifIn;
    auto const vendIn  = reqType(LIBUSB_REQUEST_TYPE_VENDOR, LIBUSB_RECIPIENT_DEVICE);
    auto const vendOut = vendIn;
    auto const dataIf  = static_cast<std::uint16_t>(l.dataInterface);
    dev.resetStats();

    struct Probe {
        std::string_view name;
        bool             in;
        std::uint8_t     type;
        std::uint8_t     request;
        std::uint16_t    value;
        std::uint16_t    index;
        std::uint16_t    length;
    };

    // The data interface claimed, so usbfs lets interface requests through. Requests to interfaces
    // and endpoints the device does not have never reach it: usbfs refuses them itself.
    auto ch = rawChannel(dev);

    // Requests the device has no answer for: each must end in a STALL, promptly.
    std::array const stalls{
      Probe{                     "GET_DESCRIPTOR(device qualifier)",true,   devIn,6, 0x0600,0,  10                                                                                                  },
      Probe{            "GET_DESCRIPTOR(other speed configuration)",  true,   devIn,    6, 0x0700,             0, 255},
      Probe{"GET_DESCRIPTOR(configuration 1, which does not exist)",
            true,   devIn,
            6, 0x0201,
            0, 255                                                                                                   },
      Probe{                          "GET_DESCRIPTOR(string 0x40)",  true,   devIn,    6, 0x0340, LangEnglishUs, 255},
      Probe{                    "GET_DESCRIPTOR(unknown type 0x42)",  true,   devIn,    6, 0x4200,             0, 255},
      Probe{                                       "SET_DESCRIPTOR", false,  devOut,    7, 0x0100,             0,   0},
      Probe{    "SET_FEATURE(DEVICE_REMOTE_WAKEUP), not advertised", false,  devOut,    3,      1,             0,   0},
      Probe{   "SET_INTERFACE(data interface, alternate setting 1)", false,   ifOut,   11,      1,        dataIf,   0},
      Probe{                               "GET_STATUS sent as OUT", false,  devOut,    0,      0,             0,   0},
      Probe{                               "vendor IN request 0x99",  true,  vendIn, 0x99,      0,             0,   8},
      Probe{                              "vendor OUT request 0x99", false, vendOut, 0x99,      0,             0,   0},
    };
    for(auto const& p : stalls) {
        r.check(std::format("{}: STALL", p.name), [&]() -> std::optional<std::string> {
            std::array<std::byte, 255> buffer{};
            auto const                 t0 = std::chrono::steady_clock::now();
            int const  rc = p.in ? dev.controlIn(p.type,
                                                 p.request,
                                                 p.value,
                                                 p.index,
                                                 std::span{buffer}.first(p.length))
                                 : dev.controlOut(p.type, p.request, p.value, p.index);
            auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
            if(rc == LIBUSB_ERROR_PIPE) { return std::nullopt; }
            if(rc < 0) {
                return std::format("{} after {} ms, not a STALL", libusb_error_name(rc), ms);
            }
            return std::format("answered ({} bytes) instead of a STALL", rc);
        });
    }

    r.check("GET_STATUS with wLength 0: no data stage, completes",
            [&]() -> std::optional<std::string> {
                int const rc = dev.controlIn(devIn, LIBUSB_REQUEST_GET_STATUS, 0, 0, {});
                if(rc == 0) { return std::nullopt; }
                return rc < 0 ? std::string{libusb_error_name(rc)} : std::format("{} bytes", rc);
            });
    r.check("GET_DESCRIPTOR(device) with wLength 1: one byte", [&]() -> std::optional<std::string> {
        std::array<std::byte, 1> b{};
        int const rc = dev.controlIn(devIn, LIBUSB_REQUEST_GET_DESCRIPTOR, 0x0100, 0, b);
        return rc == 1 ? std::nullopt
                       : std::optional<std::string>{
                           std::format("{}", rc < 0 ? libusb_error_name(rc) : std::to_string(rc))};
    });

    int const aborted = static_cast<int>(100 * o.scale);
    r.check(std::format("{} control reads aborted mid-transfer, then EP0 still answers", aborted),
            [&]() -> std::optional<std::string> {
                std::mt19937                       rng{26};
                std::uniform_int_distribution<int> delay{0, 3000};
                for(int i = 0; i < aborted; ++i) {
                    std::array<unsigned char, LIBUSB_CONTROL_SETUP_SIZE + 255> buffer{};
                    libusb_fill_control_setup(buffer.data(),
                                              static_cast<std::uint8_t>(devIn | LIBUSB_ENDPOINT_IN),
                                              LIBUSB_REQUEST_GET_DESCRIPTOR,
                                              0x0200,
                                              0,
                                              255);
                    std::atomic<bool>      done{false};
                    libusb_transfer* const t = libusb_alloc_transfer(0);
                    libusb_fill_control_transfer(
                      t,
                      dev.handle(),
                      buffer.data(),
                      [](libusb_transfer* x) {
                          static_cast<std::atomic<bool>*>(x->user_data)->store(true);
                      },
                      &done,
                      1000);
                    if(int const rc = libusb_submit_transfer(t); rc != 0) {
                        libusb_free_transfer(t);
                        return std::format("submit: {}", libusb_error_name(rc));
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds{delay(rng)});
                    libusb_cancel_transfer(t);
                    timeval tv{0, 100'000};
                    while(!done) {
                        libusb_handle_events_timeout_completed(ctx.get(), &tv, nullptr);
                    }
                    libusb_free_transfer(t);
                    std::array<std::byte, 18> device{};
                    int const                 rc
                      = dev.controlIn(devIn, LIBUSB_REQUEST_GET_DESCRIPTOR, 0x0100, 0, device);
                    if(rc != 18) {
                        return std::format("round {}: GET_DESCRIPTOR afterwards: {}",
                                           i,
                                           rc < 0 ? libusb_error_name(rc) : std::to_string(rc));
                    }
                }
                return std::nullopt;
            });

    dev.setMode(Mode::echo);
    ch->drain();
    r.check("zero-length OUT packets on the data endpoint are ignored",
            [&]() -> std::optional<std::string> {
                std::mt19937 rng{27};
                for(int i = 0; i < 20; ++i) {
                    int rc = 0;
                    dev.bulk(l.outEndpoint, {}, 500ms, rc);
                    if(rc != 0) {
                        return std::format("zero-length OUT: {}", libusb_error_name(rc));
                    }
                    if(auto why
                       = echoBurst(*ch, rng, 1, std::format("after zero-length packet {}", i))) {
                        return why;
                    }
                }
                return std::nullopt;
            });
    r.check("device counters clean", [&] { return healthyNoReboot(dev); });
    return r.failures;
}

// ---- picotool ------------------------------------------------------------------------------

int suitePicotool(Context const& ctx,
                  Options const& o) {
    Report r;
    auto   run = [](std::string const& cmd, std::string& output) {
        std::FILE* const pipe = ::popen((cmd + " 2>&1").c_str(), "r");
        if(pipe == nullptr) { return -1; }
        std::array<char, 512> line{};
        while(std::fgets(line.data(), static_cast<int>(line.size()), pipe) != nullptr) {
            output += line.data();
        }
        return ::pclose(pipe);
    };
    auto location = [&] {
        auto const  dev = open(ctx, o);
        auto* const d   = libusb_get_device(dev.handle());
        return std::format("--bus {} --address {}",
                           libusb_get_bus_number(d),
                           libusb_get_device_address(d));
    };
    auto rebootedSince
      = [&](std::chrono::steady_clock::time_point t) -> std::optional<std::string> {
        auto const dev = open(ctx, o, 20s);
        auto const s   = dev.stats();
        auto const ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t)
                           .count();
        if(std::uint32_t{s.uptimeMs} >= ms) {
            return "the device came back without having rebooted";
        }
        return healthy(dev);
    };

    // BOOTSEL is the RP bootrom's. The SAM D21 has no bootloader in ROM, so its reset interface
    // answers both requests by restarting the application (src/UsbStack.hpp) - there is no board
    // in BOOTSEL to come back from.
    if(o.board == "samd21") {
        r.skip("picotool",
               "no ROM bootloader on this board: both reset requests restart the application");
        return r.failures;
    }

    if(::system("command -v picotool >/dev/null 2>&1") != 0) {
        r.skip("picotool", "picotool is not installed");
        return r.failures;
    }

    // The board is selected by bus and address: its serial number may change across the reboot.
    r.check(
      "picotool reboot -u -f: through the reset interface into BOOTSEL, then back",
      [&]() -> std::optional<std::string> {
          std::string out;
          auto const  t0 = std::chrono::steady_clock::now();
          if(int const rc = run("picotool reboot -u -f " + location(), out); rc != 0) {
              return std::format("exit {}: {}", rc, out.substr(0, 300));
          }
          std::optional<std::pair<int, int>> bootsel;
          for(int i = 0; i < 100 && !bootsel; ++i) {
              std::this_thread::sleep_for(100ms);
              bootsel = findBootsel(ctx);
          }
          if(!bootsel) { return "no board in BOOTSEL appeared"; }
          out.clear();
          if(int const rc = run(std::format("picotool reboot --bus {} --address {}",
                                            bootsel->first,
                                            bootsel->second),
                                out);
             rc != 0)
          {
              return std::format("back to the application: exit {}: {}", rc, out.substr(0, 300));
          }
          return rebootedSince(t0);
      });
    r.check("picotool reboot -a -f: through the reset interface into the application",
            [&]() -> std::optional<std::string> {
                std::string out;
                auto const  t0 = std::chrono::steady_clock::now();
                if(int const rc = run("picotool reboot -a -f " + location(), out); rc != 0) {
                    return std::format("exit {}: {}", rc, out.substr(0, 300));
                }
                return rebootedSince(t0);
            });
    return r.failures;
}

// ---- suspend -------------------------------------------------------------------------------

int suiteSuspend(Context const& ctx,
                 Options const& o) {
    Report                r;
    std::filesystem::path path;
    {
        auto const dev = open(ctx, o);
        dev.setMode(Mode::idle);
        dev.resetStats();
        path = sysfsPath(dev);
    }
    if(!writable(path / "power/control") || !writable(path / "power/autosuspend_delay_ms")) {
        r.skip("runtime suspend and resume",
               std::format("{}: {}", (path / "power").string(), SysfsHint));
        return r.failures;
    }

    r.check("the host suspends the idle device, and it resumes intact",
            [&]() -> std::optional<std::string> {
                {
                    AttrGuard const delay{path / "power/autosuspend_delay_ms", "200"};
                    AttrGuard const control{path / "power/control", "auto"};
                    std::string     status;
                    for(int i = 0; i < 100 && status != "suspended"; ++i) {
                        std::this_thread::sleep_for(100ms);
                        status = readAttr(path / "power/runtime_status");
                    }
                    if(status != "suspended") {
                        return std::format(
                          "the host never suspended the device (runtime_status {})",
                          status);
                    }
                    std::this_thread::sleep_for(3s);
                }
                auto       dev = open(ctx, o, 10s);
                auto const s   = dev.stats();
                if(std::uint32_t const n = s.suspendCount; n == 0) {
                    return "the firmware never saw the bus suspended";
                }
                auto ch = rawChannel(dev);
                dev.setMode(Mode::echo);
                ch->drain();
                std::mt19937 rng{28};
                if(auto why = echoBurst(*ch, rng, 20, "after resume")) { return why; }
                return healthyNoReboot(dev);
            });
    return r.failures;
}

// ---- unplug --------------------------------------------------------------------------------

int suiteUnplug(Context const& ctx,
                Options const& o) {
    Report                r;
    std::filesystem::path path;
    {
        auto const dev = open(ctx, o);
        dev.setMode(Mode::idle);
        dev.resetStats();
        path = sysfsPath(dev);
    }
    std::error_code const ec;
    auto const port = std::filesystem::canonical(path / "port", const_cast<std::error_code&>(ec));

    auto afterReturn = [&](std::string_view what) -> std::optional<std::string> {
        auto dev = open(ctx, o, 15s);
        auto ch  = rawChannel(dev);
        dev.setMode(Mode::echo);
        ch->drain();
        std::mt19937 rng{29};
        if(auto why = echoBurst(*ch, rng, 20, what)) { return why; }
        return healthyNoReboot(dev);
    };

    if(!writable(path / "authorized")) {
        r.skip("deauthorize and authorize",
               std::format("{}: {}", (path / "authorized").string(), SysfsHint));
    } else {
        r.check("authorized 0 then 1: the host drops and takes the device back",
                [&]() -> std::optional<std::string> {
                    if(!writeAttr(path / "authorized", "0")) { return "writing authorized failed"; }
                    // A deauthorized device stays enumerated (lsusb still lists it); the kernel
                    // takes its configuration and interfaces away, so that is what to wait for.
                    bool const gone = waitDeconfigured(path, 5s);
                    std::this_thread::sleep_for(1s);
                    writeAttr(path / "authorized", "1");
                    if(!gone) { return "the device kept its configuration while deauthorized"; }
                    return afterReturn("after authorization");
                });
    }

    if(port.empty() || !writable(port / "disable")) {
        r.skip("port disable and enable (a logical unplug)",
               std::format("{}: {}",
                           (port.empty() ? path / "port" : port / "disable").string(),
                           SysfsHint));
    } else {
        r.check("hub port disabled for 2 s and enabled: the device re-enumerates without a reboot",
                [&]() -> std::optional<std::string> {
                    if(!writeAttr(port / "disable", "1")) { return "writing disable failed"; }
                    bool const gone = waitGone(ctx, o, 5s);
                    std::this_thread::sleep_for(2s);
                    writeAttr(port / "disable", "0");
                    if(!gone) { return "the device stayed while its port was disabled"; }
                    return afterReturn("after re-enabling the port");
                });
    }
    return r.failures;
}
}   // namespace usbstress
