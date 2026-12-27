#pragma once
// The host half of the USB log (protocol/UsbLogWire.hpp): bytes as libusb hands them over in, records and losses
// out. Pure, no libusb and no remote_fmt, so the host tests drive it with recorded and mutilated streams.
//
// Sync: a reader may start in the middle of a record (protocol/UsbLogWire.hpp). Until it is in sync it takes a
// header only if its record passes every check AND the next header right behind it does too (or the record ends
// exactly where the bytes end and the next bytes then bring a valid header); every byte skipped on the way is
// counted. Once in sync, the first header that fails throws it out of sync again.
//
// Losses: per channel the next expected sequence number. A higher one is that many records lost; another run is a
// target that started again (its numbers begin at 0), with the records of the new run before it lost; a lower one
// in the same run is an anomaly (wentBack) - it never happens on a working link. The first record of a channel this
// reader sees only sets the number: what came before it is reported as `beforeFirst`, not as lost - an earlier
// reader may have read it. A marker (length 0) accounts for its number
// without a record (protocol/UsbLogWire.hpp).
#include "UsbLogWire.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace UsbLog {

struct Decoder {
    // A log record, or (channel == Wire::HelloChannel) a hello: `frame` is then its Wire::HelloSize bytes (Wire::decodeHello).
    struct Record {
        std::uint8_t               channel;
        std::uint32_t              sequence;
        std::uint16_t              run;
        std::span<std::byte const> frame;   // valid during the callback only
    };

    enum class LossKind : std::uint8_t {
        gap,         // numbers skipped: records dropped or cut on the way
        restarted,   // the numbers began again: the target restarted
        beforeFirst,   // numbers before the channel's first record this reader saw: read by an earlier reader,
                       // or lost - not counted in `lost`
        wentBack,   // a lower number in the same run: a duplicate, or a restart whose run id came out the same
        // (from power-on the id starts wherever the RAM came up) - counted as an anomaly
    };

    struct Lost {
        std::uint8_t  channel;
        std::uint64_t count;
        LossKind      kind;
        std::uint16_t run;   // of the packet that showed the loss
    };

    struct Skipped {
        std::size_t bytes;   // not part of any record that passed its checks
    };

    struct ChannelStats {
        std::uint64_t records{};
        std::uint64_t lost{};
        std::uint64_t restarts{};
        std::uint64_t beforeFirst{};
        std::uint64_t anomalies{};   // LossKind::wentBack
        std::uint64_t markers{};
        bool          seen{false};
    };

    std::array<ChannelStats, Wire::maxChannels> stats{};
    std::uint64_t                               skippedBytes{};
    std::uint64_t                               resyncs{};
    std::uint64_t                               hellos{};

    // A new USB session (the device was opened again): what is buffered belongs to the old one, and the stream
    // may begin anywhere. The sequence numbers are kept: a gap across the reopen is a loss like any other.
    void reset() {
        buffer.clear();
        synced = false;
    }

    // Feeds bytes; calls onRecord(Record), onLost(Lost) and onSkipped(Skipped) in stream order.
    template<typename OnRecord,
             typename OnLost,
             typename OnSkipped>
    void feed(std::span<std::byte const> bytes,
              OnRecord&&                 onRecord,
              OnLost&&                   onLost,
              OnSkipped&&                onSkipped) {
        buffer.insert(buffer.end(), bytes.begin(), bytes.end());
        std::size_t pos          = 0;
        std::size_t skipped      = 0;
        auto const  flushSkipped = [&] {
            if(skipped != 0) {
                skippedBytes += skipped;
                onSkipped(Skipped{skipped});
                skipped = 0;
            }
        };
        while(true) {
            std::span<std::byte const> const rest{buffer.data() + pos, buffer.size() - pos};
            auto const                       at = check(rest);
            if(at.verdict == Verdict::needMore) { break; }
            if(at.verdict == Verdict::bad) {
                if(synced) {
                    synced = false;
                    ++resyncs;
                }
                ++pos;
                ++skipped;
                continue;
            }
            std::size_t const total = Wire::headerSize + at.header.length;
            if(!synced) {
                // confirm with the header behind it; wait if it has not arrived yet
                auto const next = check(rest.subspan(total));
                if(next.verdict == Verdict::needMore) { break; }
                if(next.verdict == Verdict::bad) {
                    ++pos;
                    ++skipped;
                    continue;
                }
                synced = true;
            }
            flushSkipped();
            if(at.header.channel == Wire::helloChannel) {
                ++hellos;
                if(Wire::decodeHello(rest.subspan(Wire::headerSize).first<Wire::helloSize>())
                     .firstOfRun)
                {
                    runStartSeen  = at.header.run;
                    runStartKnown = true;
                }
            } else {
                account(at.header, onLost);
            }
            if(at.header.length != 0) {
                onRecord(Record{at.header.channel,
                                at.header.sequence,
                                at.header.run,
                                rest.subspan(Wire::headerSize, at.header.length)});
            }
            pos += total;
        }
        flushSkipped();
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(pos));
    }

    // The stream has been quiet: out of sync, a first record that passes every check and is all that is buffered is
    // taken without the confirmation of a header behind it (else a reader that starts on a quiet device would show
    // its first line only with the second).
    template<typename OnRecord,
             typename OnLost,
             typename OnSkipped>
    void acceptIdle(OnRecord&&  onRecord,
                    OnLost&&    onLost,
                    OnSkipped&& onSkipped) {
        if(synced || buffer.empty()) { return; }
        auto const at = check(buffer);
        if(at.verdict != Verdict::ok || Wire::headerSize + at.header.length != buffer.size()) {
            return;
        }
        synced = true;
        feed({}, onRecord, onLost, onSkipped);
    }

    // Bytes waiting for the rest of their record (or for the confirmation of a first one).
    [[nodiscard]] std::size_t pending() const { return buffer.size(); }

    [[nodiscard]] bool inSync() const { return synced; }

private:
    enum class Verdict : std::uint8_t { ok, bad, needMore };

    struct Checked {
        Verdict      verdict;
        Wire::Header header{};
    };

    static Checked check(std::span<std::byte const> rest) {
        if(rest.empty()) { return {Verdict::needMore}; }
        if(rest.front() != Wire::magic) { return {Verdict::bad}; }
        if(rest.size() < Wire::headerSize) { return {Verdict::needMore}; }
        Wire::Header h{};
        if(!Wire::decode(rest.first<Wire::headerSize>(), h)) { return {Verdict::bad}; }
        if(rest.size() < Wire::headerSize + h.length) { return {Verdict::needMore}; }
        if(!Wire::recordValid(h, rest.subspan(Wire::headerSize, h.length))) {
            return {Verdict::bad};
        }
        return {Verdict::ok, h};
    }

    // A record takes its number; a marker (length 0) says its number and every one before it are used, i.e. the
    // record with that number is lost too.
    template<typename OnLost>
    void account(Wire::Header const& h,
                 OnLost&&            onLost) {
        auto&      c      = stats[h.channel];
        bool const marker = h.length == 0;
        if(marker) {
            ++c.markers;
        } else {
            ++c.records;
        }
        // the numbers this packet accounts for: [from, h.sequence], where `from` is the record's own for a record
        std::uint64_t const own = marker ? 1 : 0;
        if(!c.seen) {
            c.seen                = true;
            std::uint64_t const n = h.sequence + own;
            if(n != 0 && runStartKnown && runStartSeen == h.run) {
                // this reader saw the run start: what is before the channel's first packet was lost on the way
                c.lost += n;
                onLost(Lost{h.channel, n, LossKind::gap, h.run});
            } else if(n != 0) {
                c.beforeFirst = n;
                onLost(Lost{h.channel, n, LossKind::beforeFirst, h.run});
            }
        } else if(h.run != run[h.channel]) {
            ++c.restarts;
            std::uint64_t const n = h.sequence + own;
            c.lost += n;
            onLost(Lost{h.channel, n, LossKind::restarted, h.run});
        } else if(h.sequence < expected[h.channel]) {
            ++c.anomalies;
            onLost(Lost{h.channel, expected[h.channel] - h.sequence, LossKind::wentBack, h.run});
        } else {
            std::uint64_t const n = h.sequence - expected[h.channel] + own;
            if(n != 0) {
                c.lost += n;
                onLost(Lost{h.channel, n, LossKind::gap, h.run});
            }
        }
        expected[h.channel] = h.sequence + 1;
        run[h.channel]      = h.run;
    }

    std::vector<std::byte>                       buffer;
    std::array<std::uint32_t, Wire::maxChannels> expected{};
    std::array<std::uint16_t, Wire::maxChannels> run{};
    std::uint16_t runStartSeen{};   // the run whose first packet this reader saw
    bool          runStartKnown{false};
    bool          synced{false};
};
}   // namespace UsbLog
