// The stress suites. Every check prints PASS or FAIL with the reason; a suite returns how many
// failed. Each suite opens the device itself, so one that re-enumerates or kills the device
// cannot poison the next.
#include "Suites.hpp"

#include "RunProgram.hpp"
#include "SuiteSupport.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <print>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace usbstress {
namespace {

    // ---- desc ----------------------------------------------------------------------------------

    int suiteDesc(Context const& ctx,
                  Options const& o) {
        Report r;
        auto   dev = open(ctx, o);

        auto const device = dev.getDescriptor(LIBUSB_DT_DEVICE, 0, 18);
        r.check("device descriptor: composite triple EF/02/01",
                [&]() -> std::optional<std::string> {
                    auto const cls = std::to_integer<unsigned>(device[4]);
                    auto const sub = std::to_integer<unsigned>(device[5]);
                    auto const pro = std::to_integer<unsigned>(device[6]);
                    if(cls == 0xEF && sub == 0x02 && pro == 0x01) { return std::nullopt; }
                    return std::format("{:02X}/{:02X}/{:02X}", cls, sub, pro);
                });
        r.check("device descriptor: bcdUSB", [&] {
            // Both carry the WinUSB mixin, which needs 2.01 for the BOS.
            return expectEq("bcdUSB", le16(device, 2), std::uint16_t{0x0201});
        });

        auto const config = dev.getDescriptor(LIBUSB_DT_CONFIG, 0, 1024);
        r.check("configuration: wTotalLength matches what was sent", [&] {
            return expectEq("wTotalLength", std::size_t{le16(config, 2)}, config.size());
        });
        r.check("configuration: bmAttributes bit 7 set", [&]() -> std::optional<std::string> {
            if((std::to_integer<unsigned>(config[7]) & 0x80U) != 0) { return std::nullopt; }
            return std::format("bmAttributes {:#04x}", std::to_integer<unsigned>(config[7]));
        });
        r.check(
          "configuration: GET_DESCRIPTOR honours wLength 9, total-1, total, 255",
          [&]() -> std::optional<std::string> {
              std::size_t const total = config.size();
              for(std::size_t const want : {std::size_t{9}, total - 1, total, std::size_t{255}}) {
                  auto const got
                    = dev.getDescriptor(LIBUSB_DT_CONFIG, 0, static_cast<std::uint16_t>(want));
                  if(got.size() != std::min(want, total)) {
                      return std::format("wLength {} answered {} bytes", want, got.size());
                  }
              }
              return std::nullopt;
          });

        if(o.main == Main::tty) {
            r.check("CDC ACM functional descriptor: bmCapabilities 0x02 (line coding)",
                    [&]() -> std::optional<std::string> {
                        for(std::size_t at = 0; at + 2 <= config.size();) {
                            auto const len = std::to_integer<std::size_t>(config[at]);
                            if(len < 2) { break; }
                            if(std::to_integer<unsigned>(config[at + 1]) == 0x24 && len >= 4
                               && std::to_integer<unsigned>(config[at + 2]) == 0x02)
                            {
                                return expectEq("bmCapabilities",
                                                std::to_integer<unsigned>(config[at + 3]),
                                                0x02U);
                            }
                            at += len;
                        }
                        return "no ACM functional descriptor";
                    });
        }
        {
            r.check("BOS with the MS OS 2.0 platform capability, descriptor set reachable",
                    [&]() -> std::optional<std::string> {
                        auto const bos = dev.getDescriptor(LIBUSB_DT_BOS, 0, 255);
                        if(bos.size() != 33) {
                            return std::format("BOS is {} bytes, expected 33", bos.size());
                        }
                        std::uint16_t const setLength  = le16(bos, 5 + 24);
                        auto const          vendorCode = std::to_integer<std::uint8_t>(bos[5 + 26]);
                        std::vector<std::byte> set(setLength);
                        int const              n = dev.controlIn(
                          reqType(LIBUSB_REQUEST_TYPE_VENDOR, LIBUSB_RECIPIENT_DEVICE),
                          vendorCode,
                          0,
                          7,
                          set);
                        if(n < 0) {
                            return std::format("descriptor set request: {}", libusb_error_name(n));
                        }
                        if(static_cast<std::size_t>(n) != setLength) {
                            return std::format("descriptor set is {} bytes, BOS announced {}",
                                               n,
                                               setLength);
                        }
                        std::string_view const text{
                          static_cast<char const*>(static_cast<void const*>(set.data())),
                          set.size()};
                        if(!text.contains("WINUSB")) {
                            return "no WINUSB compatible ID in the set";
                        }
                        return std::nullopt;
                    });
        }
        return r.failures;
    }

    // ---- std -----------------------------------------------------------------------------------

    int suiteStd(Context const& ctx,
                 Options const& o) {
        Report     r;
        auto       dev = open(ctx, o);
        auto const l   = dev.layout();
        auto       ch  = rawChannel(dev);
        dev.setMode(Mode::echo);
        ch->drain();

        std::uint8_t const devIn = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_DEVICE);
        std::uint8_t const ifIn = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_INTERFACE);
        std::uint8_t const epIn = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_ENDPOINT);
        auto const         ifIndex = static_cast<std::uint16_t>(l.dataInterface);

        r.check("GET_STATUS(device): 2 bytes, bus powered", [&]() -> std::optional<std::string> {
            std::array<std::byte, 2> s{std::byte{0xFF}, std::byte{0xFF}};
            int const                n = dev.controlIn(devIn, LIBUSB_REQUEST_GET_STATUS, 0, 0, s);
            if(n != 2) { return n < 0 ? libusb_error_name(n) : std::format("{} bytes", n); }
            return expectEq("status",
                            std::to_integer<unsigned>(s[0])
                              | (std::to_integer<unsigned>(s[1]) << 8U),
                            0U);
        });
        r.check("GET_CONFIGURATION: 1", [&]() -> std::optional<std::string> {
            std::array<std::byte, 1> c{};
            int const n = dev.controlIn(devIn, LIBUSB_REQUEST_GET_CONFIGURATION, 0, 0, c);
            if(n != 1) { return n < 0 ? libusb_error_name(n) : std::format("{} bytes", n); }
            return expectEq("configuration", std::to_integer<unsigned>(c[0]), 1U);
        });
        r.check("GET_STATUS(interface): 2 zero bytes", [&]() -> std::optional<std::string> {
            std::array<std::byte, 2> s{std::byte{0xFF}, std::byte{0xFF}};
            int const n = dev.controlIn(ifIn, LIBUSB_REQUEST_GET_STATUS, 0, ifIndex, s);
            if(n != 2) { return n < 0 ? libusb_error_name(n) : std::format("{} bytes", n); }
            return expectEq("status",
                            std::to_integer<unsigned>(s[0]) | std::to_integer<unsigned>(s[1]),
                            0U);
        });
        r.check("GET_INTERFACE: alternate setting 0", [&]() -> std::optional<std::string> {
            std::array<std::byte, 1> a{std::byte{0xFF}};
            int const n = dev.controlIn(ifIn, LIBUSB_REQUEST_GET_INTERFACE, 0, ifIndex, a);
            if(n != 1) { return n < 0 ? libusb_error_name(n) : std::format("{} bytes", n); }
            return expectEq("alternate setting", std::to_integer<unsigned>(a[0]), 0U);
        });
        r.check("SET_INTERFACE(alt 0) is accepted and data still flows",
                [&]() -> std::optional<std::string> {
                    if(int const rc
                       = libusb_set_interface_alt_setting(dev.handle(), l.dataInterface, 0);
                       rc != 0)
                    {
                        return libusb_error_name(rc);
                    }
                    std::mt19937 rng{1};
                    return echoOnce(*ch, randomBytes(rng, 100));
                });
        r.check("SET_FEATURE(ENDPOINT_HALT) on OUT: GET_STATUS says halted, CLEAR_HALT resumes",
                [&]() -> std::optional<std::string> {
                    int rc = dev.controlOut(
                      reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_ENDPOINT),
                      LIBUSB_REQUEST_SET_FEATURE,
                      0,
                      l.outEndpoint);
                    if(rc < 0) { return std::format("SET_FEATURE: {}", libusb_error_name(rc)); }
                    std::array<std::byte, 2> s{};
                    int const                n
                      = dev.controlIn(epIn, LIBUSB_REQUEST_GET_STATUS, 0, l.outEndpoint, s);
                    if(n != 2) {
                        return std::format("GET_STATUS(endpoint): {}",
                                           n < 0 ? libusb_error_name(n) : "short");
                    }
                    if(std::to_integer<unsigned>(s[0]) != 1) {
                        return "GET_STATUS(endpoint) does not report the halt";
                    }
                    std::array<std::byte, 8> probe{};
                    if(ch->write(probe, 300ms) != 0) {
                        return "a halted OUT endpoint accepted data";
                    }
                    if(rc = libusb_clear_halt(dev.handle(), l.outEndpoint); rc != 0) {
                        return std::format("CLEAR_HALT: {}", libusb_error_name(rc));
                    }
                    std::array<std::byte, 2> after{std::byte{0xFF}};
                    if(dev.controlIn(epIn, LIBUSB_REQUEST_GET_STATUS, 0, l.outEndpoint, after) != 2
                       || std::to_integer<unsigned>(after[0]) != 0)
                    {
                        return "GET_STATUS(endpoint) still reports a halt after CLEAR_HALT";
                    }
                    ch->drain();
                    std::mt19937 rng{2};
                    return echoOnce(*ch, randomBytes(rng, 300));
                });
        r.check("device counters clean", [&] { return healthy(dev); });

        // Last: a device that wrongly accepts it leaves the kernel's view of the configuration stale.
        r.check("SET_CONFIGURATION(5) is refused with a STALL",
                [&]() -> std::optional<std::string> {
                    dev.releaseAll();
                    int const rc = dev.controlOut(
                      reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_DEVICE),
                      LIBUSB_REQUEST_SET_CONFIGURATION,
                      5,
                      0);
                    if(rc == LIBUSB_ERROR_PIPE) { return std::nullopt; }
                    libusb_reset_device(dev.handle());
                    return rc < 0
                           ? std::format("failed with {}, not a STALL", libusb_error_name(rc))
                           : std::string{"accepted (device reset to recover)"};
                });
        return r.failures;
    }

    // ---- boundaries ----------------------------------------------------------------------------

    int suiteBoundaries(Context const& ctx,
                        Options const& o) {
        Report r;
        auto   dev = open(ctx, o);
        auto   ch  = userChannel(dev);
        dev.setMode(Mode::echo);
        ch->drain();
        dev.resetStats();

        std::mt19937 rng{3};
        for(std::size_t const size : {1UZ, 63UZ, 64UZ, 65UZ, 128UZ, maxMessage - 1, maxMessage}) {
            r.check(std::format("echo {} bytes", size),
                    [&] { return echoOnce(*ch, randomBytes(rng, size)); });
        }

        static constexpr std::uint32_t sourceLength = 200'000;
        r.check("source 200000 bytes in chunks around 64 and the largest message", [&] {
            dev.setMode(Mode::source, sourceLength);
            return readPattern(*ch, sourceLength);
        });
        dev.setMode(Mode::idle);

        if(o.main == Main::bulk) {
            // Transfer boundaries are not visible through a tty.
            r.check(
              "messages of 0 bytes to the largest, empty ones back to back: one transfer each",
              [&]() -> std::optional<std::string> {
                  static constexpr std::size_t cycles = 20;
                  auto const                   max    = static_cast<std::uint16_t>(maxMessage);
                  std::array<std::uint16_t, UsbStress::messageSizes.size()> sizes{};
                  for(std::size_t i = 0; i != sizes.size(); ++i) {
                      sizes[i] = UsbStress::messageSize(i, max);
                  }
                  std::uint32_t const total
                    = cycles * std::accumulate(sizes.begin(), sizes.end(), std::uint32_t{0});
                  auto const l = dev.layout();
                  ch->drain();
                  dev.setMode(Mode::messages, total);
                  std::array<std::byte, 16384> buffer{};
                  std::uint64_t                offset = 0;
                  for(std::size_t i = 0; i != cycles * sizes.size(); ++i) {
                      std::size_t const want = sizes[i % sizes.size()];
                      int               rc   = 0;
                      std::size_t const n    = dev.bulk(l.inEndpoint, buffer, 1s, rc);
                      if(rc != 0 || n != want) {
                          return std::format(
                            "message {}: a transfer of {} bytes ({}) where {} were sent",
                            i,
                            n,
                            rc == 0 ? "complete" : libusb_error_name(rc),
                            want);
                      }
                      for(std::size_t b = 0; b != n; ++b) {
                          if(buffer[b] != UsbStress::patternByte(offset + b)) {
                              return std::format("message {}: pattern broken at byte {}",
                                                 i,
                                                 offset + b);
                          }
                      }
                      offset += n;
                  }
                  return std::nullopt;
              });
            dev.setMode(Mode::idle);
        }

        if(auto const l = dev.layout(); l.libStreamInterface) {
            // The device flushes behind the last byte: a zero-length packet where the data filled
            // its last packet, nothing where a short packet already ended the transfer.
            dev.claim(*l.libStreamInterface);
            // Half the largest message, and one more: the mixin's ring is one message long, and a
            // transfer longer than the ring can only be a race between the application filling it
            // and the endpoint emptying it - the ring running dry ends the host's transfer with a
            // short packet. (1280 fixed bytes were fine against a 4096-byte ring and read as a
            // lost flush against the SAM D21's 1024.) A multiple of 64 needs a zero-length packet
            // to end it, one byte more ends itself.
            auto const full = static_cast<std::uint32_t>(maxMessage / 128 * 64);
            for(std::uint32_t const length : {full, full + 1, 64U, 1U}) {
                r.check(
                  std::format("byte stream: flush() ends a transfer of {} bytes, once", length),
                  [&]() -> std::optional<std::string> {
                      dev.setMode(Mode::idle);
                      UsbChannel{dev, 0, l.libStreamEndpoint}.drain(100ms);
                      dev.setMode(Mode::libStream, length);
                      std::array<std::byte, 16384> buffer{};
                      int                          rc = 0;
                      std::size_t n = dev.bulk(l.libStreamEndpoint, buffer, 1s, rc);
                      if(rc != 0 || n != length) {
                          return std::format("the transfer brought {} bytes and {}",
                                             n,
                                             rc == 0 ? "ended" : libusb_error_name(rc));
                      }
                      n = dev.bulk(l.libStreamEndpoint, buffer, 100ms, rc);
                      if(rc != LIBUSB_ERROR_TIMEOUT || n != 0) {
                          return std::format("a second transfer followed ({} bytes, {})",
                                             n,
                                             rc == 0 ? "ended" : libusb_error_name(rc));
                      }
                      return std::nullopt;
                  });
            }
            dev.setMode(Mode::idle);
        }

        if(auto const l = dev.layout(); l.streamInterface) {
            r.check("stream 200000 bytes on the IN-only interface",
                    [&]() -> std::optional<std::string> {
                        dev.claim(*l.streamInterface);
                        UsbChannel stream{dev, 0, l.streamEndpoint};
                        stream.drain();
                        dev.setMode(Mode::stream, sourceLength);
                        return readPattern(stream, sourceLength);
                    });
            dev.setMode(Mode::idle);
        }
        r.check("device counters clean", [&] { return healthy(dev); });
        return r.failures;
    }

    // ---- halt ----------------------------------------------------------------------------------

    int suiteHalt(Context const& ctx,
                  Options const& o) {
        Report     r;
        auto       dev = open(ctx, o);
        auto const l   = dev.layout();
        auto       ch  = rawChannel(dev);
        dev.setMode(Mode::echo);
        ch->drain();
        dev.resetStats();

        r.check(
          "echo integrity across CLEAR_FEATURE(ENDPOINT_HALT) on OUT and IN",
          [&]() -> std::optional<std::string> {
              std::mt19937                               rng{4};
              std::uniform_int_distribution<std::size_t> sizes{1, maxMessage};
              for(unsigned i = 0; i < 200 * o.scale; ++i) {
                  if(i % 20 == 10) {
                      if(int const rc = libusb_clear_halt(dev.handle(), l.outEndpoint); rc != 0) {
                          return std::format("CLEAR_HALT OUT: {}", libusb_error_name(rc));
                      }
                      if(int const rc = libusb_clear_halt(dev.handle(), l.inEndpoint); rc != 0) {
                          return std::format("CLEAR_HALT IN: {}", libusb_error_name(rc));
                      }
                  }
                  if(auto why = echoOnce(*ch, randomBytes(rng, sizes(rng)))) {
                      return std::format("message {}: {} ({})", i, *why, postMortem(ctx, o));
                  }
              }
              return std::nullopt;
          });
        r.check(
          "an idle endpoint still works after a halt clear",
          [&]() -> std::optional<std::string> {
              // Nothing is armed here, so the restart must not wait for an abort to finish.
              dev.setMode(Mode::idle);
              std::this_thread::sleep_for(200ms);
              for(unsigned char const ep : {l.inEndpoint, l.outEndpoint}) {
                  if(int const rc = libusb_clear_halt(dev.handle(), ep); rc != 0) {
                      return std::format("CLEAR_HALT on {:#04x}: {}", ep, libusb_error_name(rc));
                  }
              }
              std::this_thread::sleep_for(200ms);
              dev.setMode(Mode::echo);
              ch->drain();
              std::mt19937 rng{41};
              for(int i = 0; i < 10; ++i) {
                  if(auto why = echoOnce(*ch, randomBytes(rng, 1000))) {
                      return std::format("message {}: {} ({})", i, *why, postMortem(ctx, o));
                  }
              }
              return std::nullopt;
          });
        r.check("device counters clean", [&] { return healthy(dev); });
        return r.failures;
    }

    // ---- midstream -----------------------------------------------------------------------------

    // One device-to-host flow of the pattern: which endpoint, and the mode that starts it.
    struct Flow {
        std::string_view name;
        unsigned char    endpoint;
        Mode             mode;
    };

    // Reads the pattern on from byte `got` until at least `until` (reads are whole packets, at most
    // `readSize` bytes each). A timeout is not an error; `patience` of them in a row without a byte is.
    std::optional<std::string> readOn(Device const&             dev,
                                      unsigned char             endpoint,
                                      std::uint64_t&            got,
                                      std::uint64_t             until,
                                      std::chrono::milliseconds timeout,
                                      int                       patience,
                                      int*                      lastRc   = nullptr,
                                      std::size_t               readSize = 4096) {
        std::array<std::byte, 4096> buffer{};
        int                         idle = 0;
        while(got < until) {
            int               rc = 0;
            std::size_t const n
              = dev.bulk(endpoint,
                         std::span{buffer}.first(std::min(readSize, buffer.size())),
                         timeout,
                         rc);
            for(std::size_t i = 0; i != n; ++i) {
                if(buffer[i] != UsbStress::patternByte(got + i)) {
                    return std::format("pattern broken at byte {}: {:#04x} where {:#04x} belonged",
                                       got + i,
                                       std::to_integer<unsigned>(buffer[i]),
                                       std::to_integer<unsigned>(UsbStress::patternByte(got + i)));
                }
            }
            got += n;
            if(lastRc != nullptr) { *lastRc = rc; }
            if(rc != 0 && rc != LIBUSB_ERROR_TIMEOUT) {
                return std::format("{} after {} bytes", libusb_error_name(rc), got);
            }
            idle = n == 0 ? idle + 1 : 0;
            if(idle > patience) { return std::format("stalled after {} of {} bytes", got, until); }
        }
        return std::nullopt;
    }

    int suiteMidStream(Context const& ctx,
                       Options const& o) {
        Report              r;
        std::uint32_t const length = 300'000 * o.scale;
        {
            auto       dev = open(ctx, o);
            auto const l   = dev.layout();
            auto       ch  = rawChannel(dev);
            dev.setMode(Mode::idle);
            ch->drain();
            dev.resetStats();

            std::vector<Flow> flows{
              {"data endpoint", l.inEndpoint, Mode::source}
            };
            if(l.streamInterface) {
                dev.claim(*l.streamInterface);
                flows.push_back({"IN-only interface", l.streamEndpoint, Mode::stream});
            }
            if(l.libStreamInterface) {
                dev.claim(*l.libStreamInterface);
                flows.push_back({"byte stream", l.libStreamEndpoint, Mode::libStream});
            }

            auto start = [&](Flow const& f) {
                dev.setMode(Mode::idle);
                libusb_clear_halt(dev.handle(), f.endpoint);
                UsbChannel{dev, 0, f.endpoint}.drain();
                dev.setMode(f.mode, length);
            };
            auto const epStatus = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_ENDPOINT);

            for(auto const& f : flows) {
                r.check(std::format("{}: halt clears between reads, the pattern goes on", f.name),
                        [&]() -> std::optional<std::string> {
                            start(f);
                            std::mt19937                                 rng{50};
                            std::uniform_int_distribution<std::uint64_t> step{1, 30'000};
                            std::uint64_t                                got = 0;
                            while(got < length) {
                                auto const until = std::min<std::uint64_t>(length, got + step(rng));
                                if(auto why = readOn(dev, f.endpoint, got, until, 1s, 1)) {
                                    return why;
                                }
                                if(int const rc = libusb_clear_halt(dev.handle(), f.endpoint);
                                   rc != 0) {
                                    return std::format("CLEAR_HALT: {}", libusb_error_name(rc));
                                }
                            }
                            return std::nullopt;
                        });

                // A host read shorter than what the device armed ends between two packets of one
                // transfer; the halt clear then takes back a transfer that went out in part. Where
                // the controller splits transfers itself (the SAM D21 takes up to 512 bytes at once)
                // only the unsent rest may come again - PCKSIZE.MULTI_PACKET_SIZE says how much went.
                r.check(
                  std::format("{}: halt clears between short reads, mid-transfer, the pattern "
                              "goes on",
                              f.name),
                  [&]() -> std::optional<std::string> {
                      start(f);
                      std::mt19937                               rng{51};
                      std::uniform_int_distribution<std::size_t> packets{1, 7};
                      std::uint64_t                              got = 0;
                      while(got < length) {
                          std::size_t const size = 64 * packets(rng);
                          if(auto why = readOn(dev,
                                               f.endpoint,
                                               got,
                                               std::min<std::uint64_t>(length, got + size),
                                               1s,
                                               1,
                                               nullptr,
                                               size))
                          {
                              return why;
                          }
                          if(int const rc = libusb_clear_halt(dev.handle(), f.endpoint); rc != 0) {
                              return std::format("CLEAR_HALT: {}", libusb_error_name(rc));
                          }
                      }
                      return std::nullopt;
                  });

                r.check(
                  std::format("{}: SET_FEATURE(ENDPOINT_HALT) mid-transfer stalls the reads, and "
                              "after the clear the pattern goes on",
                              f.name),
                  [&]() -> std::optional<std::string> {
                      start(f);
                      std::uint64_t got = 0;
                      for(std::uint64_t const until :
                          {std::uint64_t{70'001}, std::uint64_t{length}})
                      {
                          if(auto why = readOn(dev, f.endpoint, got, until, 1s, 1)) { return why; }
                          if(until == length) { break; }
                          if(int const rc
                             = dev.controlOut(epStatus, LIBUSB_REQUEST_SET_FEATURE, 0, f.endpoint);
                             rc < 0)
                          {
                              return std::format("SET_FEATURE: {}", libusb_error_name(rc));
                          }
                          // What was on its way may still arrive; after it, only STALLs.
                          int  rc     = 0;
                          auto before = got;
                          (void)readOn(dev, f.endpoint, got, length, 300ms, 0, &rc);
                          if(rc != LIBUSB_ERROR_PIPE) {
                              return std::format(
                                "a halted endpoint answered {} ({} more bytes) instead of a STALL",
                                rc == 0 ? "with data" : libusb_error_name(rc),
                                got - before);
                          }
                          if(int const c = libusb_clear_halt(dev.handle(), f.endpoint); c != 0) {
                              return std::format("CLEAR_HALT: {}", libusb_error_name(c));
                          }
                      }
                      return std::nullopt;
                  });

                r.check(
                  std::format("{}: every read times out after 1 to 3 ms, nothing is lost", f.name),
                  [&]() -> std::optional<std::string> {
                      start(f);
                      std::uint64_t got  = 0;
                      std::uint64_t half = length / 2;
                      if(auto why = readOn(dev, f.endpoint, got, half, 1ms, 2000)) { return why; }
                      return readOn(dev, f.endpoint, got, length, 3ms, 1000);
                  });
            }
            dev.setMode(Mode::idle);

            // OUT: what the device acknowledged must reach the application. A paused device takes
            // it into the stack's receive buffer and nothing drains it, so both halves together
            // have to fit that buffer on every board: half of the largest message each (1024 on
            // the RP boards, 256 on the SAM D21, whose buffer is 1024 - 1500 fixed bytes here
            // were more than it can hold, and read as a device that lost them).
            std::size_t const half    = maxMessage / 4;
            auto              data    = patternBytes(2 * half);
            auto              arrived = [&](std::size_t expected) -> std::optional<std::string> {
                UsbStress::Stats s{};
                for(int i = 0; i < 50; ++i) {
                    s = dev.stats();
                    if(s.rxBytes >= expected) { break; }
                    std::this_thread::sleep_for(20ms);
                }
                if(std::uint32_t const rx = s.rxBytes; rx != expected) {
                    return std::format("the device has {} of the {} bytes it acknowledged",
                                       rx,
                                       expected);
                }
                UsbStress::Adler32 adler;
                adler.update(std::span{data}.first(expected));
                return checkReceived(s, adler.value());
            };
            auto parkHalf = [&] {
                dev.setMode(Mode::sink);
                libusb_clear_halt(dev.handle(), l.outEndpoint);
                dev.setMode(Mode::pause);
                dev.resetStats();
                std::this_thread::sleep_for(50ms);
                return ch->write(std::span{data}.first(half), 1s) == half;
            };
            r.check("OUT: data waiting in the device survives a halt clear",
                    [&]() -> std::optional<std::string> {
                        if(!parkHalf()) {
                            return std::format("the paused device did not take {} bytes", half);
                        }
                        if(int const rc = libusb_clear_halt(dev.handle(), l.outEndpoint); rc != 0) {
                            return std::format("CLEAR_HALT: {}", libusb_error_name(rc));
                        }
                        if(ch->write(std::span{data}.subspan(half), 1s) != half) {
                            return "the second half was not taken after the halt clear";
                        }
                        dev.setMode(Mode::sink);
                        return arrived(2 * half);
                    });
            r.check("OUT: SET_FEATURE(ENDPOINT_HALT) refuses writes and keeps what came before",
                    [&]() -> std::optional<std::string> {
                        if(!parkHalf()) {
                            return std::format("the paused device did not take {} bytes", half);
                        }
                        if(int const rc
                           = dev.controlOut(epStatus, LIBUSB_REQUEST_SET_FEATURE, 0, l.outEndpoint);
                           rc < 0)
                        {
                            return std::format("SET_FEATURE: {}", libusb_error_name(rc));
                        }
                        int rc = 0;
                        if(std::size_t const n
                           = dev.bulk(l.outEndpoint, std::span{data}.subspan(half), 300ms, rc);
                           n != 0 || rc != LIBUSB_ERROR_PIPE)
                        {
                            return std::format("a halted endpoint took {} bytes ({})",
                                               n,
                                               rc == 0 ? "no error" : libusb_error_name(rc));
                        }
                        if(int const c = libusb_clear_halt(dev.handle(), l.outEndpoint); c != 0) {
                            return std::format("CLEAR_HALT: {}", libusb_error_name(c));
                        }
                        if(ch->write(std::span{data}.subspan(half), 1s) != half) {
                            return "the second half was not taken after the halt clear";
                        }
                        dev.setMode(Mode::sink);
                        return arrived(2 * half);
                    });
            dev.setMode(Mode::idle);
            r.check("device counters clean", [&] { return healthy(dev); });

            // An application that goes away in the middle of a transfer.
            dev.setMode(Mode::sourceSink, 1'000'000);
            std::array<std::byte, 78 * 64> partial{};
            ch->readExactly(partial, 500ms);
        }
        r.check("the device closed mid-transfer, opened again: echo works",
                [&]() -> std::optional<std::string> {
                    auto dev = open(ctx, o);
                    auto ch  = rawChannel(dev);
                    dev.setMode(Mode::echo);
                    ch->drain();
                    std::mt19937 rng{51};
                    for(int i = 0; i < 10; ++i) {
                        if(auto why = echoOnce(*ch, randomBytes(rng, 2000))) {
                            return std::format("message {}: {} ({})", i, *why, postMortem(ctx, o));
                        }
                    }
                    return std::nullopt;
                });
        return r.failures;
    }

    // ---- resetguard ----------------------------------------------------------------------------

    int suiteResetGuard(Context const& ctx,
                        Options const& o) {
        Report r;
        r.check("standard CLEAR_FEATURE to the reset interface does not reboot",
                [&]() -> std::optional<std::string> {
                    {
                        auto const dev = open(ctx, o);
                        static_cast<void>(dev.controlOut(
                          reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_INTERFACE),
                          LIBUSB_REQUEST_CLEAR_FEATURE,
                          0,
                          static_cast<std::uint16_t>(dev.layout().resetInterface)));
                    }
                    std::this_thread::sleep_for(2s);
                    if(Device::find(ctx, o.main, o.board)) { return std::nullopt; }
                    // Only this board: a plain `picotool reboot` reboots every board it can reach.
                    for(int i = 0; i < 100; ++i) {
                        if(auto const bootsel = findBootsel(ctx)) {
                            std::println(
                              "        rebooted into BOOTSEL; recovering with `picotool reboot`");
                            std::string output;   // not shown
                            if(runProgram(picotoolReboot({}, *bootsel), output) != 0) {
                                std::println(
                                  "        picotool reboot failed - replug or reflash the board");
                            }
                            try {
                                open(ctx, o, 15s);
                            } catch(std::exception const& e) {
                                std::println("        the board did not come back: {}", e.what());
                            }
                            return "the device rebooted into BOOTSEL";
                        }
                        std::this_thread::sleep_for(100ms);
                    }
                    return "the device disappeared";
                });
        return r.failures;
    }

    // ---- hid -----------------------------------------------------------------------------------

    // The tty's HID interface (src/HidEcho.hpp): a 7-byte output report comes back as the tail of
    // the next 8-byte input report, behind a counter.
    int suiteHid(Context const& ctx,
                 Options const& o) {
        Report r;
        if(o.main != Main::tty) {
            r.skip("HID interface", "tty only");
            return r.failures;
        }
        auto       dev = open(ctx, o);
        auto const l   = dev.layout();
        if(!l.hidInterface) {
            r.fail("HID interface", "the layout of this device names none");
            return r.failures;
        }
        int const  hidInterface = *l.hidInterface;
        auto const hid          = static_cast<std::uint16_t>(hidInterface);
        try {
            dev.claim(hidInterface);   // usbhid off it
        } catch(std::exception const& e) {
            r.check("claim the HID interface",
                    [&] { return std::optional<std::string>{e.what()}; });
            return r.failures;
        }
        auto const classIf = reqType(LIBUSB_REQUEST_TYPE_CLASS, LIBUSB_RECIPIENT_INTERFACE);
        auto const stdIf   = reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_INTERFACE);

        r.check("the report descriptor, as long as the HID descriptor says",
                [&]() -> std::optional<std::string> {
                    auto const  cfg       = dev.getDescriptor(LIBUSB_DT_CONFIG, 0, 512);
                    std::size_t announced = 0;
                    for(std::size_t i = 0; i + 1 < cfg.size() && cfg[i] != std::byte{0};
                        i += std::to_integer<std::size_t>(cfg[i]))
                    {
                        if(cfg[i + 1] == std::byte{0x21} && i + 8 < cfg.size()) {
                            announced = std::to_integer<std::size_t>(cfg[i + 7])
                                      | (std::to_integer<std::size_t>(cfg[i + 8]) << 8U);
                        }
                    }
                    if(announced == 0) { return "no HID descriptor in the configuration"; }
                    std::array<std::byte, 256> buffer{};
                    int const                  n
                      = dev.controlIn(stdIf, LIBUSB_REQUEST_GET_DESCRIPTOR, 0x2200, hid, buffer);
                    if(n < 0) {
                        return std::format("GET_DESCRIPTOR(report): {}", libusb_error_name(n));
                    }
                    if(static_cast<std::size_t>(n) != announced) {
                        return std::format("{} bytes, the HID descriptor says {}", n, announced);
                    }
                    if(buffer[0] != std::byte{0x06}) { return "does not start with a usage page"; }
                    return std::nullopt;
                });

        std::mt19937 rng{11};
        auto const   roundTrip = [&](unsigned i) -> std::optional<std::string> {
            auto const out = randomBytes(rng, 7);
            if(int const rc = dev.controlOutData(classIf, 0x09, 0x0200, hid, out); rc < 0) {
                return std::format("report {}: SET_REPORT: {}", i, libusb_error_name(rc));
            }
            std::array<std::byte, 8> in{};
            int                      rc = 0;
            std::size_t const        n  = dev.bulk(l.hidEndpoint, in, 1s, rc, true);
            if(rc != 0 || n != in.size()) {
                return std::format("report {}: {} bytes ({})", i, n, libusb_error_name(rc));
            }
            if(!std::equal(out.begin(), out.end(), in.begin() + 1)) {
                return std::format("report {}: not the output report that was written", i);
            }
            return std::nullopt;
        };

        r.check(std::format("{} output reports come back as input reports", 500 * o.scale),
                [&]() -> std::optional<std::string> {
                    for(unsigned i = 0; i < 500 * o.scale; ++i) {
                        if(auto why = roundTrip(i)) { return why; }
                    }
                    return std::nullopt;
                });

        r.check("GET_REPORT(input) is the report the endpoint would send",
                [&]() -> std::optional<std::string> {
                    std::array<std::byte, 8> in{};
                    int const                n = dev.controlIn(classIf, 0x01, 0x0100, hid, in);
                    if(n != 8) {
                        return std::format("{} ({})", n, n < 0 ? libusb_error_name(n) : "short");
                    }
                    return std::nullopt;
                });

        r.check("SET_IDLE is taken, SET_PROTOCOL and a feature report are refused",
                [&]() -> std::optional<std::string> {
                    if(int const rc = dev.controlOut(classIf, 0x0A, 0, hid); rc < 0) {
                        return std::format("SET_IDLE: {}", libusb_error_name(rc));
                    }
                    if(int const rc = dev.controlOut(classIf, 0x0B, 0, hid);
                       rc != LIBUSB_ERROR_PIPE) {
                        return std::format("SET_PROTOCOL: {} instead of a STALL", rc);
                    }
                    std::array<std::byte, 8> in{};
                    if(int const rc = dev.controlIn(classIf, 0x01, 0x0300, hid, in);
                       rc != LIBUSB_ERROR_PIPE)
                    {
                        return std::format("GET_REPORT(feature): {} instead of a STALL", rc);
                    }
                    return std::nullopt;
                });

        r.check("a halt clear on the report endpoint, then reports again",
                [&]() -> std::optional<std::string> {
                    for(unsigned i = 0; i < 20; ++i) {
                        if(int const rc = libusb_clear_halt(dev.handle(), l.hidEndpoint); rc != 0) {
                            return std::format("clear halt: {}", libusb_error_name(rc));
                        }
                        if(auto why = roundTrip(i)) { return why; }
                    }
                    return std::nullopt;
                });

        r.check("the serial port next to it still echoes", [&]() -> std::optional<std::string> {
            dev.releaseAll();
            auto ch = userChannel(dev);
            dev.setMode(Mode::echo);
            ch->drain();
            auto const why = echoOnce(*ch, randomBytes(rng, 1000));
            dev.setMode(Mode::idle);
            return why;
        });
        r.check("device counters clean", [&] { return healthy(dev); });
        return r.failures;
    }

    // ---- flow ----------------------------------------------------------------------------------

    int suiteFlow(Context const& ctx,
                  Options const& o) {
        Report r;
        auto   dev = open(ctx, o);
        auto   ch  = userChannel(dev);
        dev.setMode(Mode::sink);
        ch->drain();
        dev.setMode(Mode::pause);
        dev.resetStats();
        std::this_thread::sleep_for(100ms);

        r.check(
          "256 KiB into a paused device: nothing lost once it reads again",
          [&]() -> std::optional<std::string> {
              static constexpr std::size_t total = 256UZ * 1024UZ;
              std::mt19937                 rng{5};
              auto const                   data = randomBytes(rng, total);

              // A device that applies back-pressure stops accepting; one that drops keeps going.
              std::size_t accepted = 0;
              while(accepted < total) {
                  auto const chunk
                    = std::span{data}.subspan(accepted,
                                              std::min<std::size_t>(4096, total - accepted));
                  std::size_t const n = ch->write(chunk, 500ms);
                  accepted += n;
                  if(n < chunk.size()) { break; }
              }
              std::println("        device accepted {} of {} bytes while paused", accepted, total);

              dev.setMode(Mode::sink);
              // Once paused writes are released, the rest follows.
              while(accepted < total) {
                  auto const chunk
                    = std::span{data}.subspan(accepted,
                                              std::min<std::size_t>(4096, total - accepted));
                  std::size_t const n = ch->write(chunk, 2s);
                  accepted += n;
                  if(n == 0) { break; }
              }

              UsbStress::Stats s{};
              auto             last     = std::uint32_t{0xFFFFFFFF};
              auto             deadline = std::chrono::steady_clock::now() + 15s;
              while(std::chrono::steady_clock::now() < deadline) {
                  s = dev.stats();
                  if(s.rxBytes == accepted) { break; }
                  if(s.rxBytes == last) {
                      std::this_thread::sleep_for(1s);
                      if(dev.stats().rxBytes == last) { break; }
                  }
                  last = s.rxBytes;
                  std::this_thread::sleep_for(100ms);
              }
              s = dev.stats();
              UsbStress::Adler32 adler;
              adler.update(std::span{data}.first(accepted));
              std::size_t const received = s.rxBytes;
              if(received != accepted) {
                  return std::format("device received {} of {} accepted bytes ({} lost)",
                                     received,
                                     accepted,
                                     accepted - received);
              }
              if(accepted != total) {
                  return std::format("only {} of {} bytes were ever accepted", accepted, total);
              }
              return expectEq("Adler-32", std::uint32_t{s.rxAdler}, adler.value());
          });
        dev.setMode(Mode::idle);
        return r.failures;
    }

    // ---- reconfig ------------------------------------------------------------------------------

    int suiteReconfig(Context const& ctx,
                      Options const& o) {
        Report r;
        auto   dev = open(ctx, o);
        auto   ch  = rawChannel(dev);
        dev.setMode(Mode::echo);
        ch->drain();
        dev.resetStats();

        r.check("SET_CONFIGURATION and SET_INTERFACE while data is in flight, then echo integrity",
                [&]() -> std::optional<std::string> {
                    std::mt19937                               rng{6};
                    std::uniform_int_distribution<std::size_t> sizes{1, maxMessage};
                    auto const                                 l = dev.layout();
                    for(unsigned i = 0; i < 20 * o.scale; ++i) {
                        // Leave an IN transfer armed and OUT data queued on the device.
                        dev.setMode(Mode::sourceSink, 1'000'000);
                        std::array<std::byte, 47 * 64> partial{};
                        ch->readExactly(partial, 500ms);
                        auto const junk = randomBytes(rng, 2000);
                        ch->write(junk, 500ms);

                        bool const viaZero      = i % 4 == 3;
                        bool const setInterface = i % 4 == 1;
                        if(setInterface) {
                            // The interface's endpoints start over, the rest of the device stays as it is.
                            if(int const rc
                               = libusb_set_interface_alt_setting(dev.handle(), l.dataInterface, 0);
                               rc != 0)
                            {
                                return std::format("round {}: SET_INTERFACE: {}",
                                                   i,
                                                   libusb_error_name(rc));
                            }
                        } else {
                            if(viaZero) {
                                if(int const rc = setConfiguration(dev, -1); rc != 0) {
                                    return std::format("round {}: unconfigure: {}",
                                                       i,
                                                       libusb_error_name(rc));
                                }
                            }
                            if(int const rc = setConfiguration(dev, 1); rc != 0) {
                                return std::format("round {}: SET_CONFIGURATION(1): {}",
                                                   i,
                                                   libusb_error_name(rc));
                            }
                        }
                        dev.claimData();
                        dev.setMode(Mode::echo);
                        ch->drain();
                        for(int m = 0; m < 5; ++m) {
                            if(auto why = echoOnce(*ch, randomBytes(rng, sizes(rng)))) {
                                return std::format("round {} ({}), message {}: {} ({})",
                                                   i,
                                                   setInterface ? "SET_INTERFACE"
                                                   : viaZero    ? "via config 0"
                                                                : "config 1 again",
                                                   m,
                                                   *why,
                                                   postMortem(ctx, o));
                            }
                        }
                    }
                    return std::nullopt;
                });
        r.check("device counters clean", [&] { return healthy(dev); });
        return r.failures;
    }

    // ---- race ----------------------------------------------------------------------------------

    int suiteRace(Context const& ctx,
                  Options const& o) {
        Report     r;
        auto       dev = open(ctx, o);
        auto const l   = dev.layout();
        auto       ch  = rawChannel(dev);
        dev.setMode(Mode::echo);
        ch->drain();
        dev.resetStats();

        r.check(std::format("{} s of echo with halt clears and reconfigurations in between",
                            o.raceDuration.count()),
                [&]() -> std::optional<std::string> {
                    std::mt19937                               rng{7};
                    std::uniform_int_distribution<std::size_t> sizes{1, 8192};
                    std::uniform_int_distribution<int>         event{0, 29};
                    auto const  end    = std::chrono::steady_clock::now() + o.raceDuration;
                    std::size_t rounds = 0;
                    std::size_t events = 0;
                    while(std::chrono::steady_clock::now() < end) {
                        switch(event(rng)) {
                        case 0:
                            libusb_clear_halt(dev.handle(), l.inEndpoint);
                            ++events;
                            break;
                        case 1:
                            libusb_clear_halt(dev.handle(), l.outEndpoint);
                            ++events;
                            break;
                        case 2:
                            if(int const rc = setConfiguration(dev, 1); rc != 0) {
                                return std::format("SET_CONFIGURATION(1): {}",
                                                   libusb_error_name(rc));
                            }
                            dev.claimData();
                            dev.setMode(Mode::echo);
                            ++events;
                            break;
                        default: break;
                        }
                        if(auto why = echoOnce(*ch, randomBytes(rng, sizes(rng)))) {
                            return std::format("after {} messages and {} events: {} ({})",
                                               rounds,
                                               events,
                                               *why,
                                               postMortem(ctx, o));
                        }
                        ++rounds;
                    }
                    std::println("        {} messages, {} events", rounds, events);
                    return std::nullopt;
                });
        r.check("device counters clean", [&] { return healthy(dev); });
        return r.failures;
    }

    constexpr std::array<SuiteInfo, 20> suiteTable{
      {
       {"desc",
         "descriptors: class triple, bcdUSB, bmAttributes, wLength, ACM caps / BOS + MS OS 2.0",
         suiteDesc},
       {"std",
         "standard requests: GET_STATUS, GET_CONFIGURATION, GET/SET_INTERFACE, endpoint halt, bad "
         "SET_CONFIGURATION",
         suiteStd},
       {"boundaries",
         "message sizes around the 64-byte packet and the 4096-byte buffer, empty messages, the "
         "zero-length packet that ends a transfer",
         suiteBoundaries},
       {"midstream",
         "halt set and cleared, timed-out reads and a closed device in the middle of a transfer: "
         "no byte lost or repeated",
         suiteMidStream},
       {"halt", "echo integrity across endpoint halt clears", suiteHalt},
       {"resetguard",
         "a standard request to the reset interface must not reboot",
         suiteResetGuard},
       {"hid",
         "tty only: output reports come back as input reports, the class requests, a halt clear",
         suiteHid},
       {"flow", "256 KiB into a paused device: back-pressure instead of loss", suiteFlow},
       {"reconfig", "SET_CONFIGURATION (again, and via 0) with data in flight", suiteReconfig},
       {"busreset", "USB port resets with data in flight, then echo integrity", suiteBusReset},
       {"ctrlstorm",
         "echo while a second thread floods EP0 with standard and vendor requests",
         suiteCtrlStorm},
       {"duplex", "4 MiB each way at once (and the IN-only stream), with throughput", suiteDuplex},
       {"throughput",
         "MiB/s device to host, host to device and echo, each checked",
         suiteThroughput},
       {"fast",
         "how close to the full-speed ceiling the endpoints get, and what costs what",
         suiteFast},
       {"cpu",
         "what each data path costs the core: MiB/s, CPU share, cycles per byte, interrupts",
         suiteCpu},
       {"ttyreopen",
         "tty open/close, baud changes, break, data queued while DTR is off",
         suiteTtyReopen},
       {"badrequests",
         "malformed and unsupported requests STALL, aborted control reads, zero-length OUT",
         suiteBadRequests},
       {"picotool", "picotool info -F and reboot -f through the reset interface", suitePicotool},
       {"suspend", "runtime suspend and resume by the host (needs the udev rule)", suiteSuspend},
       {"unplug",
         "deauthorize and hub-port disable: logical unplug and replug (needs the udev rule)",
         suiteUnplug},
       }
    };

    constexpr SuiteInfo raceSuite{
      "race",
      "echo flood with random halt clears and reconfigurations (--seconds)",
      suiteRace};

    constexpr auto allSuites = [] {
        std::array<SuiteInfo, suiteTable.size() + 1> all{};
        std::ranges::copy(suiteTable, all.begin());
        all.back() = raceSuite;
        return all;
    }();
}   // namespace

std::span<SuiteInfo const> suites() { return allSuites; }
}   // namespace usbstress
