// usblog: reads the log a usb_playground firmware sends over its own USB (src/UsbLog.hpp) and prints it decoded,
// with no J-Link and no uc_log_printer. Finds the device by its log interface (vendor class 255,
// bInterfaceProtocol 0x4C), whatever its VID/PID.
//
//   usblog --catalog build_pico2/log_release_log_string_constants.json   (that image only)
//   usblog --build build_pico2                                           (whichever image of the tree runs)
//          [--serial <usb serial>] [--csv <file>] [--seconds N] [--expect-counter 'SOAK\|(\d+)']
//          [--record <raw file>] [--replay <raw file>] [--quiet] [--no-image-check] [--exit-after-hello]
//
// Each run of the target is decoded only with the strings of the image that sent it: its hello names the image CRC,
// and the catalog is the one whose `_flash.hex` carries that CRC (UsbLogCatalogs.hpp). A run without a catalog is
// refused, never decoded with other strings. --no-image-check takes --catalog for every run (an image built without
// IMAGE_CRC).
//
// Exit code: 0, or 1 when --expect-counter found a step the announced losses do not explain, a record did not
// decode or a sequence number went back within a run, 2 on a usage or setup error.
#include "UsbLogCatalogs.hpp"
#include "UsbLogPrinter.hpp"
#include "UsbLogTransfers.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <libusb.h>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> stopRequested{false};

struct Options {
    std::string                catalog;
    std::string                build;
    bool                       noImageCheck{false};
    std::string                serial;
    std::string                csv;
    std::string                record;
    std::string                replay;
    std::optional<std::string> expectCounter;
    double                     seconds{0};
    bool                       quiet{false};
    bool                       exitAfterHello{false};
};

void usage() {
    std::fputs(
      "usage: usblog (--catalog <x_string_constants.json> | --build <dir>) [--serial S] [--csv "
      "FILE]\n"
      "              [--seconds N] [--expect-counter REGEX] [--record RAW] [--replay RAW] "
      "[--quiet]\n"
      "              [--no-image-check]\n",
      stderr);
}

std::optional<Options> parse(int    argc,
                             char** argv) {
    Options o;
    for(int i = 1; i < argc; ++i) {
        std::string_view const a = argv[i];
        auto const  value = [&]() -> char const* { return i + 1 < argc ? argv[++i] : nullptr; };
        char const* v     = nullptr;
        if(a == "--quiet") {
            o.quiet = true;
            continue;
        }
        if(a == "--exit-after-hello") {
            o.exitAfterHello = true;
            continue;
        }
        if(a == "--no-image-check") {
            o.noImageCheck = true;
            continue;
        }
        if(a != "--catalog" && a != "--build" && a != "--serial" && a != "--csv" && a != "--seconds"
           && a != "--expect-counter" && a != "--record" && a != "--replay")
        {
            return std::nullopt;
        }
        v = value();
        if(v == nullptr) { return std::nullopt; }
        if(a == "--catalog") { o.catalog = v; }
        if(a == "--build") { o.build = v; }
        if(a == "--serial") { o.serial = v; }
        if(a == "--csv") { o.csv = v; }
        if(a == "--record") { o.record = v; }
        if(a == "--replay") { o.replay = v; }
        if(a == "--expect-counter") { o.expectCounter = v; }
        if(a == "--seconds") { o.seconds = std::stod(v); }
    }
    if(o.catalog.empty() == o.build.empty()) { return std::nullopt; }   // exactly one
    if(o.noImageCheck && o.catalog.empty()) { return std::nullopt; }
    return o;
}

// The log interface of a device: its number and its bulk IN endpoint.
struct LogInterface {
    int           number{-1};
    unsigned char endpoint{};
};

std::optional<LogInterface> findLogInterface(libusb_device* dev) {
    libusb_config_descriptor* config = nullptr;
    if(libusb_get_active_config_descriptor(dev, &config) != 0) { return std::nullopt; }
    std::optional<LogInterface> found;
    for(int i = 0; i < config->bNumInterfaces && !found; ++i) {
        auto const& itf = config->interface[i];
        for(int a = 0; a < itf.num_altsetting && !found; ++a) {
            auto const& alt = itf.altsetting[a];
            if(alt.bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC
               || alt.bInterfaceProtocol != UsbLog::Wire::interfaceProtocol)
            {
                continue;
            }
            for(int e = 0; e < alt.bNumEndpoints; ++e) {
                auto const& ep = alt.endpoint[e];
                if((ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) != 0
                   && (ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK)
                {
                    found = LogInterface{alt.bInterfaceNumber, ep.bEndpointAddress};
                }
            }
        }
    }
    libusb_free_config_descriptor(config);
    return found;
}

std::string serialOf(libusb_device_handle* h,
                     libusb_device*        dev) {
    libusb_device_descriptor d{};
    if(libusb_get_device_descriptor(dev, &d) != 0 || d.iSerialNumber == 0) { return {}; }
    std::array<unsigned char, 128> buf{};
    int const n = libusb_get_string_descriptor_ascii(h,
                                                     d.iSerialNumber,
                                                     buf.data(),
                                                     static_cast<int>(buf.size()));
    if(n <= 0) { return {}; }
    return std::string{reinterpret_cast<char const*>(buf.data()), static_cast<std::size_t>(n)};
}

struct Opened {
    libusb_device_handle* handle{nullptr};
    LogInterface          itf{};
    std::string           serial;
};

std::optional<Opened> openDevice(libusb_context*    ctx,
                                 std::string const& wantSerial) {
    libusb_device** list = nullptr;
    auto const      n    = libusb_get_device_list(ctx, &list);
    if(n < 0) { return std::nullopt; }
    std::optional<Opened> result;
    for(ssize_t i = 0; i < n && !result; ++i) {
        auto const itf = findLogInterface(list[i]);
        if(!itf) { continue; }
        libusb_device_handle* h = nullptr;
        if(libusb_open(list[i], &h) != 0) { continue; }
        auto const serial = serialOf(h, list[i]);
        if(!wantSerial.empty() && serial != wantSerial) {
            libusb_close(h);
            continue;
        }
        libusb_set_auto_detach_kernel_driver(h, 1);
        if(int const rc = libusb_claim_interface(h, itf->number); rc != 0) {
            // most likely another usblog holds it: say so once per device, not every 200 ms
            static std::string told;
            if(told != serial) {
                fmt::print(stderr,
                           "usblog: cannot claim the log interface of {}: {} (another reader?)\n",
                           serial.empty() ? "the device" : serial,
                           libusb_error_name(rc));
                told = serial;
            }
            libusb_close(h);
            continue;
        }
        // Reset the endpoint on both sides (a reader killed mid-transfer can leave the host controller's side wedged);
        // the device replays what it had not sent (SimpleBulk's clearHalt).
        if(int const rc = libusb_clear_halt(h, itf->endpoint); rc != 0) {
            fmt::print(stderr,
                       "usblog: clearing the endpoint's halt failed: {}\n",
                       libusb_error_name(rc));
        }
        result = Opened{h, *itf, serial};
    }
    libusb_free_device_list(list, 1);
    return result;
}

// The libusb side of UsbLog::TransferPool (UsbLogTransfers.hpp): four bulk IN transfers always in flight, so the
// device's endpoint never waits for the host to come back for more.
struct LibusbOps {
    // No timeout: a transfer that times out is cancelled, and the order of a cancelled transfer's bytes against the
    // next one's is the kernel's business. The device ends each transfer itself (UsbLog pump() flushes), so a
    // transfer completes as soon as the device has handed over what it had.
    static constexpr std::size_t transferSize = 4096;

    struct Slot {
        LibusbOps*                 owner{};
        std::size_t                index{};
        libusb_transfer*           transfer{};
        std::vector<unsigned char> buffer = std::vector<unsigned char>(transferSize);
    };

    libusb_context*                                             ctx{};
    std::array<Slot, UsbLog::TransferPool<LibusbOps>::inFlight> slots{};
    UsbLog::TransferPool<LibusbOps>*                            pool{};

    LibusbOps(libusb_context*       c,
              libusb_device_handle* h,
              unsigned char         ep)
      : ctx{c} {
        for(std::size_t i = 0; i != slots.size(); ++i) {
            auto& s    = slots[i];
            s.owner    = this;
            s.index    = i;
            s.transfer = libusb_alloc_transfer(0);
            libusb_fill_bulk_transfer(s.transfer,
                                      h,
                                      ep,
                                      s.buffer.data(),
                                      static_cast<int>(s.buffer.size()),
                                      done,
                                      &s,
                                      0);
        }
    }

    ~LibusbOps() {
        for(auto& s : slots) { libusb_free_transfer(s.transfer); }
    }

    LibusbOps(LibusbOps const&)            = delete;
    LibusbOps& operator=(LibusbOps const&) = delete;

    bool submit(std::size_t i) { return libusb_submit_transfer(slots[i].transfer) == 0; }

    void cancel(std::size_t i) { libusb_cancel_transfer(slots[i].transfer); }

    void handleEvents() {
        timeval tv{0, 100'000};
        libusb_handle_events_timeout(ctx, &tv);
    }

    static void LIBUSB_CALL done(libusb_transfer* t) {
        auto& slot   = *static_cast<Slot*>(t->user_data);
        auto  status = UsbLog::TransferStatus::other;
        switch(t->status) {
        case LIBUSB_TRANSFER_COMPLETED: status = UsbLog::TransferStatus::completed; break;
        case LIBUSB_TRANSFER_CANCELLED: status = UsbLog::TransferStatus::cancelled; break;
        case LIBUSB_TRANSFER_NO_DEVICE: status = UsbLog::TransferStatus::noDevice; break;
        case LIBUSB_TRANSFER_ERROR:     status = UsbLog::TransferStatus::error; break;
        case LIBUSB_TRANSFER_STALL:     status = UsbLog::TransferStatus::stall; break;
        default:                        break;
        }
        auto const data = std::as_bytes(
          std::span{slot.buffer}.first(static_cast<std::size_t>(std::max(0, t->actual_length))));
        slot.owner->pool->completed(slot.index, status, data);
    }
};

// The catalogs: one fixed (--no-image-check), or every catalog of the build looked up by the image CRC each run's hello
// carries. False: none usable (said).
bool setUpCatalogs(Options const&    opts,
                   UsbLog::Printer&  printer,
                   UsbLog::Catalogs& catalogs) {
    if(opts.noImageCheck) {
        std::string error;
        printer.fixedCatalog = UsbLog::Catalogs::loadFile(opts.catalog, error);
        if(!printer.fixedCatalog) { fmt::print(stderr, "usblog: {}\n", error); }
        return printer.fixedCatalog != nullptr;
    }
    if(!opts.catalog.empty()) {
        catalogs.files.emplace_back(opts.catalog);
    } else {
        std::error_code ec;
        for(auto const& e : std::filesystem::directory_iterator{opts.build, ec}) {
            if(e.path().filename().string().ends_with("_string_constants.json")) {
                catalogs.files.push_back(e.path());
            }
        }
        if(catalogs.files.empty()) {
            fmt::print(stderr, "usblog: no *_string_constants.json in {}\n", opts.build);
            return false;
        }
    }
    printer.resolve = [&catalogs](std::uint32_t crc) { return catalogs.find(crc); };
    return true;
}

// Why live sessions ended without the reader asking: the device left the bus (unplug, reset, a hub drop) or it stayed
// and sent nothing (a stuck endpoint) - two different failures, counted apart.
struct SessionCounts {
    std::uint64_t deviceGone   = 0;
    std::uint64_t deviceSilent = 0;
    std::uint64_t noDevice     = 0;   // times usblog had to wait for a device to appear
};

using Clock = std::chrono::steady_clock;

// Reads the device until `timeUp`: opens it (waiting while there is none), streams its bulk IN endpoint into `feed`,
// and opens it again when it leaves the bus or goes silent (twice silent in a row: a bus reset of the device).
// False: libusb would not start.
bool readLive(Options const&                                         opts,
              UsbLog::Printer&                                       printer,
              std::function<void(std::span<std::byte const>)> const& feed,
              std::function<bool()> const&                           timeUp,
              SessionCounts&                                         counts) {
    libusb_context* ctx = nullptr;
    if(libusb_init(&ctx) != 0) {
        fmt::print(stderr, "usblog: libusb_init failed\n");
        return false;
    }
    bool           announcedWaiting = false;
    bool           stopFlag         = false;   // stopRequested, read on this thread
    std::uint32_t  silentSessions   = 0;
    constexpr auto silenceLimit     = std::chrono::milliseconds{2500};
    while(!timeUp()) {
        auto dev = openDevice(ctx, opts.serial);
        if(!dev) {
            if(!announcedWaiting) {
                ++counts.noDevice;
                fmt::print(stderr,
                           "usblog: waiting for a device with a log interface{}{}\n",
                           opts.serial.empty() ? "" : ", serial ",
                           opts.serial);
                announcedWaiting = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{200});
            continue;
        }
        announcedWaiting = false;
        fmt::print(stderr,
                   "usblog: reading interface {} endpoint {:#04x} of {}\n",
                   dev->itf.number,
                   dev->itf.endpoint,
                   dev->serial.empty() ? "the device" : dev->serial);
        printer.reset();
        LibusbOps                       ops{ctx, dev->handle, dev->itf.endpoint};
        UsbLog::TransferPool<LibusbOps> reader{ops};
        ops.pool             = &reader;
        reader.stopRequested = &stopFlag;
        bool stuck           = false;
        auto lastData        = Clock::now();
        reader.onData        = [&](std::span<std::byte const> bytes) {
            lastData = Clock::now();
            feed(bytes);
        };
        reader.onFailure = [](UsbLog::TransferStatus st) {
            // said, so that a session that ends without "went away" can be told apart
            fmt::print(stderr,
                       "usblog: a bulk transfer ended with {} - reopening\n",
                       st == UsbLog::TransferStatus::stall ? "STALL" : "ERROR");
        };
        if(!reader.start()) {
            fmt::print(stderr, "usblog: submitting the bulk transfers failed - reopening\n");
        } else {
            while(!timeUp() && !reader.gone && reader.active > 0) {
                timeval tv{0, 50'000};
                libusb_handle_events_timeout(ctx, &tv);
                stopFlag = stopRequested.load();
                if(Clock::now() - lastData > std::chrono::milliseconds{200}) { printer.idle(); }
                // The device sends a hello every second: silence this long is a stuck endpoint (or a halted core) -
                // start the session again, which clears the endpoint, instead of waiting for ever.
                if(Clock::now() - lastData > silenceLimit) {
                    ++silentSessions;
                    ++counts.deviceSilent;
                    fmt::print(
                      stderr,
                      "usblog: nothing from the device for {} s (it sends a hello every second) - "
                      "opening it "
                      "again\n",
                      std::chrono::duration_cast<std::chrono::seconds>(silenceLimit).count());
                    stuck = true;
                    break;
                }
            }
        }
        if(!reader.cancelAll()) {
            fmt::print(
              stderr,
              "usblog: the transfers did not end after their cancel - the session is left\n");
        }
        libusb_release_interface(dev->handle, dev->itf.number);
        if(stuck && silentSessions >= 2) {
            // twice in a row: the port, not the endpoint - a bus reset of the device (it enumerates again)
            fmt::print(stderr, "usblog: still silent - resetting the device\n");
            libusb_reset_device(dev->handle);
        }
        if(!stuck) { silentSessions = 0; }
        libusb_close(dev->handle);
        if(reader.gone && !timeUp()) {
            ++counts.deviceGone;
            fmt::print(stderr, "usblog: the device went away (left the bus); waiting for it\n");
        }
    }
    libusb_exit(ctx);
    return true;
}

void printSummary(UsbLog::Printer const& printer,
                  Options const&         opts,
                  SessionCounts const&   counts) {
    fmt::print(stderr,
               "usblog: {} records, {} lost, {} bytes skipped, {} resyncs, {} not decoded, {} "
               "anomalies, {} of a "
               "refused image, {} without a hello, {} hellos",
               printer.recordsTotal(),
               printer.lostTotal(),
               printer.decoder.skippedBytes,
               printer.decoder.resyncs,
               printer.decodeErrors,
               printer.anomalies,
               printer.wrongImage,
               printer.noHello,
               printer.decoder.hellos);
    if(printer.counter) {
        fmt::print(stderr,
                   ", {} counter lines, {} counter failures",
                   printer.counterLines,
                   printer.counterFailures);
    }
    fmt::print(stderr, "\n");
    if(opts.replay.empty()) {
        fmt::print(stderr,
                   "usblog: sessions ended by the device leaving the bus: {}, by silence (a stuck "
                   "endpoint): {}, "
                   "waits for a device: {}\n",
                   counts.deviceGone,
                   counts.deviceSilent,
                   counts.noDevice);
    }
    for(std::size_t c = 0; c != printer.decoder.stats.size(); ++c) {
        auto const& s = printer.decoder.stats[c];
        if(!s.seen) { continue; }
        fmt::print(stderr,
                   "usblog:   channel {}: {} records, {} lost, {} restarts, {} before the first, "
                   "{} markers\n",
                   c,
                   s.records,
                   s.lost,
                   s.restarts,
                   s.beforeFirst,
                   s.markers);
    }
}
}   // namespace

int main(int    argc,
         char** argv) {
    auto const opts = parse(argc, argv);
    if(!opts) {
        usage();
        return 2;
    }
    std::signal(SIGINT, [](int) { stopRequested = true; });
    std::signal(SIGTERM, [](int) { stopRequested = true; });

    UsbLog::Printer  printer;
    UsbLog::Catalogs catalogs;
    if(!setUpCatalogs(*opts, printer, catalogs)) { return 2; }
    if(opts->expectCounter) { printer.counter.emplace(*opts->expectCounter); }
    printer.out
      = [quiet = opts->quiet](std::string_view line, uc_log::printer::LogEntry const* entry) {
            if(quiet && entry != nullptr) { return; }
            fmt::print("{}\n", line);
            std::fflush(stdout);
        };
    std::ofstream csv;
    if(!opts->csv.empty()) {
        csv.open(opts->csv);
        uc_log::printer::logformat::writeHeader(csv);
        printer.csv = &csv;
    }
    std::ofstream raw;
    if(!opts->record.empty()) { raw.open(opts->record, std::ios::binary); }
    auto const feed = [&](std::span<std::byte const> bytes) {
        if(raw.is_open()) {
            raw.write(reinterpret_cast<char const*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
        }
        printer.feed(bytes);
    };

    auto const deadline = opts->seconds > 0
                          ? std::optional{Clock::now()
                                          + std::chrono::duration_cast<Clock::duration>(
                                            std::chrono::duration<double>{opts->seconds})}
                          : std::nullopt;
    // --exit-after-hello (tools/usblog_scenarios.py): stop at the first hello and print when (CLOCK_MONOTONIC s)
    bool       helloTold = false;
    auto const timeUp    = [&] {
        if(opts->exitAfterHello && printer.hellosSeen != 0) {
            if(!helloTold) {
                helloTold = true;
                fmt::print(
                  stderr,
                  "usblog: hello at {:.6f}\n",
                  std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            }
            return true;
        }
        return stopRequested || (deadline && Clock::now() >= *deadline);
    };

    SessionCounts counts;
    if(!opts->replay.empty()) {
        std::ifstream           in{opts->replay, std::ios::binary};
        std::vector<char> const bytes{std::istreambuf_iterator<char>{in}, {}};
        feed(std::as_bytes(std::span{bytes}));
        printer.idle();
    } else if(!readLive(*opts, printer, feed, timeUp, counts)) {
        return 2;
    }

    printer.finish();
    printSummary(printer, *opts, counts);
    return printer.failed() ? 1 : 0;
}
