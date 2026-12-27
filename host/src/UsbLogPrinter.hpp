#pragma once
// What `usblog` does with the decoder's events, apart from USB: each record through remote_fmt's parser and
// uc_log's LogEntry (the same decoding the J-Link printer does), each loss as a warn line, and the counter check.
// No libusb, so the host tests run recorded streams through exactly this.
//
// Images: a run's records are decoded only with the catalog of the image that sent them. The run's hello names the
// image (its CRC); `resolve` finds the catalog for it (usblog: the `_flash.hex` beside each candidate catalog). Until
// the hello has come, the run's records and losses wait, in order; a run whose image has no catalog is refused: its
// records are counted (wrongImage), never decoded with other strings.
#include "UsbLogDecoder.hpp"
#include "UsbLogWire.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <regex>
#include <remote_fmt/parser.hpp>
#include <remote_fmt/wire.hpp>
#include <string>
#include <string_view>
#include <uc_log/printer/LogEntry.hpp>
#include <uc_log/printer/LogFormat.hpp>
#include <uc_log/printer/SignatureTable.hpp>
#include <unordered_map>
#include <utility>

namespace UsbLog {

struct Printer {
    // One printed line: `entry` is set for a decoded record, empty for the tool's own lines (loss, errors).
    using LineF
      = std::function<void(std::string_view line, uc_log::printer::LogEntry const* entry)>;

    struct Catalog {
        std::string name;   // for the messages: the file it came from
        std::unordered_map<std::uint16_t, std::string> strings;
        uc_log::printer::SignatureTable                signatures;
        // the image checks its frames (the catalog's "FrameCheck": a CRC-8 per frame, start 0x57)
        bool frameCheck{};
    };

    // The catalog of the image with this CRC, or nullptr. Asked once per run.
    using ResolveF = std::function<std::shared_ptr<Catalog const>(std::uint32_t imageCrc)>;
    ResolveF resolve;
    // --no-image-check: every run with this catalog, hello or not (a device built without IMAGE_CRC)
    std::shared_ptr<Catalog const> fixedCatalog;

    // Records a run may hold while its hello has not come (a reader joining mid-run waits up to a second).
    static constexpr std::size_t maxPending = 1'000'000;

    Decoder       decoder;
    LineF         out;
    std::ostream* csv{nullptr};

    // --expect-counter: a regex whose first group is a number that steps by one per channel. A step of more is
    // fine only as far as the records announced lost on that channel since the last match explain it.
    std::optional<std::regex> counter;

    struct CounterState {
        std::optional<std::uint64_t> last;
        std::uint64_t                lostSince{};
    };

    std::array<CounterState, Wire::maxChannels> counters{};
    std::uint64_t                               counterLines{};
    std::uint64_t                               counterFailures{};
    std::uint64_t                               decodeErrors{};
    std::uint64_t                               anomalies{};
    std::uint64_t                               wrongImage{};   // records of a refused run
    std::uint64_t noHello{};   // records still waiting for their run's hello at the end
    std::uint64_t hellosSeen{};

    void feed(std::span<std::byte const> bytes) {
        decoder.feed(
          bytes,
          [this](Decoder::Record const& r) { record(r); },
          [this](Decoder::Lost const& l) { lost(l); },
          [this](Decoder::Skipped const& s) {
              line(fmt::format("[usblog] skipped {} byte{} that belong to no whole record ({})",
                               s.bytes,
                               s.bytes == 1 ? "" : "s",
                               anySeen() ? "the stream was cut" : "the reader started inside one"));
          });
    }

    // A new USB session: the device was opened again.
    void reset() { decoder.reset(); }

    // The stream has been quiet: take a first record that is all there is (UsbLogDecoder.hpp, sync).
    void idle() {
        decoder.acceptIdle([this](Decoder::Record const& r) { record(r); },
                           [this](Decoder::Lost const& l) { lost(l); },
                           [](Decoder::Skipped const&) {});
    }

    // At the end: what still waits for a hello is counted, not decoded.
    void finish() {
        for(auto& [run, st] : runs) {
            std::size_t n = 0;
            for(auto const& e : st.pending) { n += e.isRecord ? 1 : 0; }
            if(n != 0) {
                noHello += n;
                line(fmt::format(
                  "[usblog] run {}: {} record{} never decoded - the run's hello did not come",
                  run,
                  n,
                  n == 1 ? "" : "s"));
            }
            st.pending.clear();
        }
    }

    [[nodiscard]] bool failed() const {
        // noHello is not a failure: a reader stopped within a second of joining a run never got to know its image -
        // those records were refused, as they must be, and are reported.
        return counterFailures != 0 || decodeErrors != 0 || anomalies != 0 || wrongImage != 0;
    }

    [[nodiscard]] std::uint64_t lostTotal() const {
        std::uint64_t n = 0;
        for(auto const& c : decoder.stats) { n += c.lost; }
        return n;
    }

    [[nodiscard]] std::uint64_t recordsTotal() const {
        std::uint64_t n = 0;
        for(auto const& c : decoder.stats) { n += c.records; }
        return n;
    }

private:
    struct Waiting {
        bool                   isRecord;
        Decoder::Record        record{};   // frame points into `bytes`
        std::vector<std::byte> bytes;
        Decoder::Lost          lost{};
    };

    struct RunState {
        bool                           helloSeen{false};
        bool                           refused{false};
        std::uint32_t                  imageCrc{};
        std::shared_ptr<Catalog const> catalog;
        std::deque<Waiting>            pending;
    };

    std::map<std::uint16_t, RunState> runs;

    [[nodiscard]] bool anySeen() const {
        for(auto const& c : decoder.stats) {
            if(c.seen) { return true; }
        }
        return false;
    }

    void line(std::string const& text) {
        if(out) { out(text, nullptr); }
    }

    void record(Decoder::Record const& r) {
        if(r.channel == Wire::helloChannel) {
            hello(r);
            return;
        }
        if(fixedCatalog) {
            decodeWith(*fixedCatalog, r);
            return;
        }
        auto& st = runs[r.run];
        if(st.refused) {
            ++wrongImage;
            return;
        }
        if(!st.helloSeen) {
            if(st.pending.size() >= maxPending) {
                st.refused = true;
                wrongImage += 1
                            + static_cast<std::uint64_t>(
                                std::ranges::count_if(st.pending,
                                                      [](Waiting const& w) { return w.isRecord; }));
                st.pending.clear();
                line(fmt::format("[usblog] run {}: no hello after {} records - refused",
                                 r.run,
                                 maxPending));
                return;
            }
            Waiting w{
              .isRecord = true,
              .record   = r,
              .bytes    = {r.frame.begin(), r.frame.end()},
              .lost     = {}
            };
            st.pending.push_back(std::move(w));
            auto& back        = st.pending.back();
            back.record.frame = back.bytes;
            return;
        }
        decodeWith(*st.catalog, r);
    }

    void hello(Decoder::Record const& r) {
        auto const h  = Wire::decodeHello(r.frame.first<Wire::helloSize>());
        auto&      st = runs[r.run];
        ++hellosSeen;
        if(st.helloSeen) {
            if(h.imageCrc != st.imageCrc) {
                ++anomalies;
                line(fmt::format(
                  "[usblog] run {}: a hello with image CRC {:#010x} after {:#010x} in the same run",
                  r.run,
                  h.imageCrc,
                  st.imageCrc));
            }
            return;
        }
        st.helloSeen = true;
        st.imageCrc  = h.imageCrc;
        if(fixedCatalog) { return; }
        std::string why;
        if(h.imageCrc == 0) {
            why = "the image has no CRC (built without IMAGE_CRC): use --no-image-check";
        } else if(resolve) {
            st.catalog = resolve(h.imageCrc);
            if(!st.catalog) { why = fmt::format("no catalog for image CRC {:#010x}", h.imageCrc); }
        } else {
            why = "no catalog to look in";
        }
        if(!why.empty()) {
            st.refused      = true;
            std::uint64_t n = 0;
            for(auto const& w : st.pending) { n += w.isRecord ? 1 : 0; }
            wrongImage += n;
            st.pending.clear();
            line(fmt::format("[usblog] run {}: {} - its records are not decoded", r.run, why));
            return;
        }
        line(fmt::format("[usblog] run {}: image {:#010x}, strings from {}",
                         r.run,
                         h.imageCrc,
                         st.catalog->name));
        auto pending = std::move(st.pending);
        st.pending.clear();
        for(auto& w : pending) {
            if(w.isRecord) {
                w.record.frame = w.bytes;
                decodeWith(*st.catalog, w.record);
            } else {
                announce(w.lost);
            }
        }
    }

    void decodeWith(Catalog const&         c,
                    Decoder::Record const& r) {
        std::string error;
        auto const  onError = [&](std::string_view e) { error = std::string{e}; };
        // a frame of the other kind than the catalog says is refused, a checked frame whose CRC fails is dropped
        auto const expect
          = c.frameCheck ? remote_fmt::FrameCheck::required : remote_fmt::FrameCheck::none;
        auto const parsed = remote_fmt::parseMessage(r.frame, c.strings, onError, expect);
        if(!parsed.message || parsed.discarded != 0 || !parsed.remaining.empty()) {
            ++decodeErrors;
            line(fmt::format("[usblog] channel {} record {}: not decoded{}{}",
                             r.channel,
                             r.sequence,
                             error.empty() ? "" : ": ",
                             error));
            return;
        }
        uc_log::printer::LogEntry const entry{r.channel,
                                              *parsed.message,
                                              c.signatures.find(parsed.catalogId)};
        if(csv != nullptr) {
            uc_log::printer::logformat::writeEntry(*csv, std::chrono::system_clock::now(), entry);
        }
        if(out) {
            out(fmt::format("{:>14} {:>5} [{}] {}: {}",
                            fmt::format("{:%T}",
                                        std::chrono::duration_cast<std::chrono::microseconds>(
                                          entry.ucTime.time)),
                            fmt::format("{}", entry.logLevel),
                            entry.module,
                            entry.functionName,
                            entry.logMsg),
                &entry);
        }
        checkCounter(r.channel, entry.logMsg);
    }

    // A loss waits with its run's records, so the counter check sees it where it happened.
    void lost(Decoder::Lost const& l) {
        if(!fixedCatalog) {
            auto& st = runs[l.run];
            if(!st.helloSeen && !st.refused) {
                st.pending.push_back(
                  Waiting{.isRecord = false, .record = {}, .bytes = {}, .lost = l});
                return;
            }
        }
        announce(l);
    }

    void announce(Decoder::Lost const& l) {
        if(l.kind == Decoder::LossKind::beforeFirst) {
            line(fmt::format(
              "[usblog] channel {}: {} log record{} went out before the first one this reader saw "
              "(read by an earlier reader, or lost)",
              l.channel,
              l.count,
              l.count == 1 ? "" : "s"));
            return;
        }
        if(l.kind == Decoder::LossKind::wentBack) {
            ++anomalies;
            line(fmt::format(
              "[usblog] SEQUENCE WENT BACK on channel {} by {} in the same run: a duplicate, or a "
              "restart whose run id came out the same",
              l.channel,
              l.count));
            return;
        }
        if(l.kind == Decoder::LossKind::restarted) {
            counters[l.channel] = {};
            line(
              fmt::format("[usblog] ⚠ channel {}: the target started again; {} log record{} before "
                          "this one lost",
                          l.channel,
                          l.count,
                          l.count == 1 ? "" : "s"));
            return;
        }
        counters[l.channel].lostSince += l.count;
        line(fmt::format("[usblog] ⚠ {} log record{} lost on channel {}",
                         l.count,
                         l.count == 1 ? "" : "s",
                         l.channel));
    }

    void checkCounter(std::uint8_t       channel,
                      std::string const& msg) {
        if(!counter) { return; }
        std::smatch m;
        if(!std::regex_search(msg, m, *counter) || m.size() < 2) { return; }
        std::uint64_t value{};
        auto const    text   = m[1].str();
        auto const [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
        if(ec != std::errc{} || ptr != text.data() + text.size()) { return; }
        ++counterLines;
        auto& c = counters[channel];
        if(c.last) {
            std::uint64_t const step = value - *c.last;
            if(value <= *c.last || step > 1 + c.lostSince) {
                ++counterFailures;
                line(fmt::format(
                  "[usblog] COUNTER FAIL channel {}: {} after {} with {} record{} announced lost",
                  channel,
                  value,
                  *c.last,
                  c.lostSince,
                  c.lostSince == 1 ? "" : "s"));
            }
        }
        c.last      = value;
        c.lostSince = 0;
    }
};
}   // namespace UsbLog
