#pragma once
// The device's data channel as the suites see it: a byte pipe with timeouts. Over libusb for
// the bulk device and for raw access to the tty; over Boost.Asio for the tty as the kernel's
// cdc_acm presents it.
#include "UsbDevice.hpp"

#include <algorithm>
#include <boost/asio/io_context.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/serial_port.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>

namespace usbstress {

class Channel {
public:
    virtual ~Channel() = default;

    // Bytes accepted within the timeout; fewer than data.size() means the device stopped taking data.
    virtual std::size_t write(std::span<std::byte const> data,
                              std::chrono::milliseconds  timeout) = 0;

    // Bytes read; returns as soon as anything arrived (or on timeout with 0).
    virtual std::size_t readSome(std::span<std::byte>      data,
                                 std::chrono::milliseconds timeout) = 0;

    // Whether reading and writing may run on two threads at once.
    virtual bool concurrent() const { return false; }

    // A read timed out with full packets in hand: no zero-length packet ended the message.
    bool transferLeftOpen{};

    // Reads until data is full or nothing arrives for `idle`.
    std::size_t readExactly(std::span<std::byte>      data,
                            std::chrono::milliseconds idle) {
        std::size_t got = 0;
        while(got < data.size()) {
            std::size_t const n = readSome(data.subspan(got), idle);
            if(n == 0) { break; }
            got += n;
        }
        return got;
    }

    // Throws away whatever is still on its way.
    std::size_t drain(std::chrono::milliseconds idle = 200ms) {
        std::array<std::byte, 16384> sink{};
        std::size_t                  total = 0;
        while(std::size_t const n = readSome(sink, idle)) { total += n; }
        transferLeftOpen = false;
        return total;
    }
};

class UsbChannel final : public Channel {
public:
    UsbChannel(Device const& dev,
               unsigned char out,
               unsigned char in)
      : dev_{dev}
      , out_{out}
      , in_{in} {}

    bool concurrent() const override { return true; }

    std::size_t write(std::span<std::byte const> data,
                      std::chrono::milliseconds  timeout) override {
        if(out_ == 0) { return 0; }
        std::vector<std::byte> copy(data.begin(), data.end());
        int                    rc = 0;
        return dev_.bulk(out_, copy, timeout, rc);
    }

    // Always reads whole packets: one that does not fit the request is babble, after which host
    // and device disagree on the data toggle. The surplus waits for the next read.
    std::size_t readSome(std::span<std::byte>      data,
                         std::chrono::milliseconds timeout) override {
        if(data.empty()) { return 0; }
        if(surplus_.empty() && data.size() % PacketSize != 0) {
            surplus_.resize((data.size() / PacketSize + 1) * PacketSize);
            surplus_.resize(readPackets(surplus_, timeout));
        }
        if(!surplus_.empty()) {
            std::size_t const n = std::min(data.size(), surplus_.size());
            std::copy_n(surplus_.begin(), n, data.begin());
            surplus_.erase(surplus_.begin(), surplus_.begin() + static_cast<std::ptrdiff_t>(n));
            return n;
        }
        return readPackets(data, timeout);
    }

private:
    static constexpr std::size_t PacketSize = 64;

    std::size_t readPackets(std::span<std::byte>      data,
                            std::chrono::milliseconds timeout) {
        // A zero-length packet ends a message but carries nothing: read on.
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while(true) {
            int               rc = 0;
            std::size_t const n  = dev_.bulk(in_, data, timeout, rc);
            if(rc == LIBUSB_ERROR_TIMEOUT && n > 0 && n % PacketSize == 0) {
                transferLeftOpen = true;
            }
            if(n != 0 || rc != 0 || std::chrono::steady_clock::now() > deadline) { return n; }
        }
    }

    std::vector<std::byte> surplus_;
    Device const&          dev_;
    unsigned char          out_;
    unsigned char          in_;
};

// /dev/serial/by-id/usb-<manufacturer>_<product>_<serial>-if00-port0 of the tty device.
inline std::optional<std::filesystem::path> ttyPath(std::string const& serial) {
    std::filesystem::path const dir{"/dev/serial/by-id"};
    std::error_code             ec;
    for(auto const& entry : std::filesystem::directory_iterator{dir, ec}) {
        auto const file = entry.path().filename().string();
        if(file.find("usb_playground") != std::string::npos
           && file.find(serial) != std::string::npos && file.find("-if00") != std::string::npos)
        {
            return std::filesystem::canonical(entry.path(), ec);
        }
    }
    return std::nullopt;
}

// The tty as cdc_acm presents it. Reads and writes run on two io_contexts over two descriptors of
// the same file, so they may run on two threads at once.
class TtyChannel final : public Channel {
public:
    explicit TtyChannel(std::filesystem::path const& path)
      : readPort_{readIo_,
                  path.string()}
      , writePort_{writeIo_} {
        using boost::asio::serial_port_base;
        readPort_.set_option(serial_port_base::baud_rate{115200});
        readPort_.set_option(serial_port_base::character_size{8});
        readPort_.set_option(serial_port_base::parity{serial_port_base::parity::none});
        readPort_.set_option(serial_port_base::stop_bits{serial_port_base::stop_bits::one});
        readPort_.set_option(serial_port_base::flow_control{serial_port_base::flow_control::none});
        writePort_.assign(::dup(readPort_.native_handle()));
    }

    bool concurrent() const override { return true; }

    std::size_t write(std::span<std::byte const> data,
                      std::chrono::milliseconds  timeout) override {
        std::size_t done = 0;
        boost::asio::async_write(
          writePort_,
          boost::asio::buffer(data.data(), data.size()),
          [&](boost::system::error_code const&, std::size_t n) { done = n; });
        run(writeIo_, writePort_, timeout);
        return done;
    }

    std::size_t readSome(std::span<std::byte>      data,
                         std::chrono::milliseconds timeout) override {
        std::size_t done = 0;
        readPort_.async_read_some(
          boost::asio::buffer(data.data(), data.size()),
          [&](boost::system::error_code const&, std::size_t n) { done = n; });
        run(readIo_, readPort_, timeout);
        return done;
    }

    // SET_LINE_CODING
    void setBaud(unsigned baud) {
        readPort_.set_option(boost::asio::serial_port_base::baud_rate{baud});
    }

    // The modem lines as the kernel has them (TIOCM_* bits): cdc_acm sets DSR, CD and RI from
    // the device's SERIAL_STATE notifications.
    int modemLines() {
        int bits = 0;
        if(::ioctl(readPort_.native_handle(), TIOCMGET, &bits) != 0) { return -1; }
        return bits;
    }

    // SEND_BREAK; throws when the device refuses it
    void sendBreak() { readPort_.send_break(); }

private:
    // Runs the one pending operation; on timeout it is cancelled and its partial result kept.
    static void run(boost::asio::io_context&  io,
                    boost::asio::serial_port& port,
                    std::chrono::milliseconds timeout) {
        io.restart();
        io.run_for(timeout);
        if(!io.stopped()) {
            port.cancel();
            io.run();
        }
    }

    boost::asio::io_context  readIo_;
    boost::asio::io_context  writeIo_;
    boost::asio::serial_port readPort_;
    boost::asio::serial_port writePort_;
};
}   // namespace usbstress
