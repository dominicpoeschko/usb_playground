#pragma once
// libusb for the host tool: finding a usb_playground device by main and board, the playground's
// vendor requests, and raw control transfers for the standard-request checks.
#include "UsbStressProtocol.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <libusb.h>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace usbstress {

using namespace std::chrono_literals;

enum class Main { tty, bulk };

// A bmRequestType from libusb's two enums (or-ing them directly is a deprecated enum mix).
constexpr std::uint8_t reqType(libusb_request_type      type,
                               libusb_request_recipient recipient) {
    return static_cast<std::uint8_t>(static_cast<unsigned>(type)
                                     | static_cast<unsigned>(recipient));
}

constexpr std::string_view name(Main m) { return m == Main::tty ? "tty" : "bulk"; }

struct UsbError : std::runtime_error {
    int code;

    UsbError(std::string const& what,
             int                c)
      : std::runtime_error{what + ": " + libusb_error_name(c)}
      , code{c} {}
};

// The layout of both devices (base.hpp: interface 0 and endpoint 1 are the first mixin's).
struct Layout {
    int                dataInterface;
    unsigned char      outEndpoint;
    unsigned char      inEndpoint;
    int                resetInterface;
    std::vector<int>   kernelInterfaces;   // what kernel drivers have to let go of for raw access
    std::optional<int> streamInterface;
    unsigned char      streamEndpoint{};
    std::optional<int> fastInterface;   // the throughput interface (FastIn), two IN endpoints
    unsigned char      fastEndpoint{};
    unsigned char      fastEndpoint2{};
    std::optional<int> libStreamInterface;   // the stack's byte-stream mixin
    unsigned char      libStreamEndpoint{};
    std::optional<int> hidInterface{};   // HidEcho, on the tty
    unsigned char      hidEndpoint{};

    static Layout of(Main m) {
        if(m == Main::tty) {
            // CDC: interface 0 (notification EP1), interface 1 (data EP2), reset interface 2.
            return Layout{
              .dataInterface  = 1,
              .outEndpoint    = 0x02,
              .inEndpoint     = 0x82,
              .resetInterface = 2,
              // cdc_acm has 0 and 1, usbhid the HID interface: SET_CONFIGURATION is refused
              // (EBUSY) while any kernel driver holds an interface.
              .kernelInterfaces   = {0, 1, 3},
              .streamInterface    = std::nullopt,
              .streamEndpoint     = 0,
              .fastInterface      = std::nullopt,
              .fastEndpoint       = 0,
              .fastEndpoint2      = 0,
              .libStreamInterface = std::nullopt,
              .libStreamEndpoint  = 0,
              .hidInterface       = 3,
              .hidEndpoint        = 0x83
            };
        }
        // SimpleBulk interface 0 (EP1), InMixin interface 1 (EP2 IN), reset interface 2.
        return Layout{.dataInterface      = 0,
                      .outEndpoint        = 0x01,
                      .inEndpoint         = 0x81,
                      .resetInterface     = 2,
                      .kernelInterfaces   = {},
                      .streamInterface    = 1,
                      .streamEndpoint     = 0x82,
                      .fastInterface      = 3,
                      .fastEndpoint       = 0x83,
                      .fastEndpoint2      = 0x84,
                      .libStreamInterface = 4,
                      .libStreamEndpoint  = 0x85};
    }
};

// libusb with its own event thread: transfers are submitted asynchronously and waited for by
// whoever submitted them, so reads and writes may run on several threads at once. The synchronous
// API cannot do that - one thread holds the event lock and the others never see their completion.
class Context {
public:
    Context() {
        if(int const rc = libusb_init_context(&ctx_, nullptr, 0); rc != 0) {
            throw UsbError{"libusb_init_context", rc};
        }
        events_ = std::jthread{[this](std::stop_token const& stop) {
            while(!stop.stop_requested()) {
                timeval tv{0, 50'000};
                libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
            }
        }};
    }

    ~Context() {
        events_.request_stop();
        libusb_interrupt_event_handler(ctx_);
        events_.join();
        libusb_exit(ctx_);
    }

    Context(Context const&)            = delete;
    Context& operator=(Context const&) = delete;

    [[nodiscard]] libusb_context* get() const { return ctx_; }

private:
    libusb_context* ctx_{};
    std::jthread    events_;
};

// One asynchronous transfer, waited for by the thread that submitted it.
struct Completion {
    std::mutex              m;
    std::condition_variable cv;
    bool                    done{};
    int                     status{};
    int                     actual{};

    static void callback(libusb_transfer* t) {
        auto* const self = static_cast<Completion*>(t->user_data);
        {
            std::scoped_lock const lock{self->m};
            self->done   = true;
            self->status = t->status;
            self->actual = t->actual_length;
        }
        self->cv.notify_one();
    }

    // What came back, as a libusb error code.
    [[nodiscard]] int result() const {
        switch(status) {
        case LIBUSB_TRANSFER_COMPLETED: return 0;
        case LIBUSB_TRANSFER_TIMED_OUT: return LIBUSB_ERROR_TIMEOUT;
        case LIBUSB_TRANSFER_STALL:     return LIBUSB_ERROR_PIPE;
        case LIBUSB_TRANSFER_NO_DEVICE: return LIBUSB_ERROR_NO_DEVICE;
        case LIBUSB_TRANSFER_OVERFLOW:  return LIBUSB_ERROR_OVERFLOW;
        case LIBUSB_TRANSFER_CANCELLED: return LIBUSB_ERROR_INTERRUPTED;
        default:                        return LIBUSB_ERROR_IO;
        }
    }
};

class Device {
public:
    // Opens the device whose product string is "usb_playground <main> <board>".
    static std::optional<Device> find(Context const&   ctx,
                                      Main             main,
                                      std::string_view board) {
        std::uint16_t const pid
          = main == Main::tty ? UsbStress::ttyProductId : UsbStress::bulkProductId;
        std::string const product
          = "usb_playground " + std::string{name(main)} + " " + std::string{board};

        libusb_device**       list  = nullptr;
        ssize_t const         count = libusb_get_device_list(ctx.get(), &list);
        std::optional<Device> found;
        for(ssize_t i = 0; i < count && !found; ++i) {
            libusb_device_descriptor desc{};
            if(libusb_get_device_descriptor(list[i], &desc) != 0) { continue; }
            if(desc.idVendor != UsbStress::vendorId || desc.idProduct != pid) { continue; }
            libusb_device_handle* handle = nullptr;
            if(libusb_open(list[i], &handle) != 0) { continue; }
            Device candidate{handle, main};
            if(candidate.stringDescriptor(desc.iProduct) == product) {
                candidate.serial_ = candidate.stringDescriptor(desc.iSerialNumber);
                found.emplace(std::move(candidate));
            }
        }
        libusb_free_device_list(list, 1);
        return found;
    }

    Device(Device&& other) noexcept
      : handle_{std::exchange(other.handle_,
                              nullptr)}
      , main_{other.main_}
      , serial_{std::move(other.serial_)}
      , claimed_{std::move(other.claimed_)}
      , detached_{std::move(other.detached_)} {}

    Device& operator=(Device&&) = delete;

    ~Device() {
        if(handle_ == nullptr) { return; }
        for(int const i : claimed_) { libusb_release_interface(handle_, i); }
        for(int const i : detached_) { libusb_attach_kernel_driver(handle_, i); }
        libusb_close(handle_);
    }

    [[nodiscard]] libusb_device_handle* handle() const { return handle_; }

    [[nodiscard]] Main main() const { return main_; }

    [[nodiscard]] Layout layout() const { return Layout::of(main_); }

    [[nodiscard]] std::string const& serial() const { return serial_; }

    [[nodiscard]] std::string stringDescriptor(std::uint8_t index) const {
        if(index == 0) { return {}; }
        std::array<unsigned char, 256> buffer{};
        int const n = libusb_get_string_descriptor_ascii(handle_,
                                                         index,
                                                         buffer.data(),
                                                         static_cast<int>(buffer.size()));
        if(n < 0) { return {}; }
        return std::string{static_cast<char const*>(static_cast<void const*>(buffer.data())),
                           static_cast<std::size_t>(n)};
    }

    // ---- raw control transfers; the libusb return code, bytes or a negative error ----------

    [[nodiscard]] int controlIn(std::uint8_t         requestType,
                                std::uint8_t         request,
                                std::uint16_t        value,
                                std::uint16_t        index,
                                std::span<std::byte> data,
                                unsigned             timeoutMs = 1000) const {
        return libusb_control_transfer(handle_,
                                       static_cast<std::uint8_t>(requestType | LIBUSB_ENDPOINT_IN),
                                       request,
                                       value,
                                       index,
                                       static_cast<unsigned char*>(static_cast<void*>(data.data())),
                                       static_cast<std::uint16_t>(data.size()),
                                       timeoutMs);
    }

    // With a data stage.
    [[nodiscard]] int controlOutData(std::uint8_t               requestType,
                                     std::uint8_t               request,
                                     std::uint16_t              value,
                                     std::uint16_t              index,
                                     std::span<std::byte const> data,
                                     unsigned                   timeoutMs = 1000) const {
        std::vector<std::byte> copy{data.begin(), data.end()};   // libusb wants it writable
        return libusb_control_transfer(handle_,
                                       requestType,
                                       request,
                                       value,
                                       index,
                                       static_cast<unsigned char*>(static_cast<void*>(copy.data())),
                                       static_cast<std::uint16_t>(copy.size()),
                                       timeoutMs);
    }

    [[nodiscard]] int controlOut(std::uint8_t  requestType,
                                 std::uint8_t  request,
                                 std::uint16_t value,
                                 std::uint16_t index,
                                 unsigned      timeoutMs = 1000) const {
        return libusb_control_transfer(handle_,
                                       requestType,
                                       request,
                                       value,
                                       index,
                                       nullptr,
                                       0,
                                       timeoutMs);
    }

    [[nodiscard]] std::vector<std::byte> getDescriptor(std::uint8_t  type,
                                                       std::uint8_t  index,
                                                       std::uint16_t wLength) const {
        std::vector<std::byte> data(wLength);
        int const n = controlIn(reqType(LIBUSB_REQUEST_TYPE_STANDARD, LIBUSB_RECIPIENT_DEVICE),
                                LIBUSB_REQUEST_GET_DESCRIPTOR,
                                static_cast<std::uint16_t>((type << 8U) | index),
                                0,
                                data);
        if(n < 0) { throw UsbError{"GET_DESCRIPTOR", n}; }
        data.resize(static_cast<std::size_t>(n));
        return data;
    }

    // ---- the playground's vendor requests --------------------------------------------------

    void vendor(UsbStress::Request request,
                std::uint16_t      value = 0,
                std::uint16_t      index = 0) const {
        int const rc = controlOut(reqType(LIBUSB_REQUEST_TYPE_VENDOR, LIBUSB_RECIPIENT_DEVICE),
                                  std::to_underlying(request),
                                  value,
                                  index);
        if(rc < 0) { throw UsbError{"vendor request", rc}; }
    }

    void setMode(UsbStress::Mode mode,
                 std::uint32_t   length = 0) const {
        vendor(UsbStress::Request::setLength,
               static_cast<std::uint16_t>(length & 0xFFFFU),
               static_cast<std::uint16_t>(length >> 16U));
        vendor(UsbStress::Request::setMode, std::to_underlying(mode));
    }

    void resetStats() const { vendor(UsbStress::Request::resetStats); }

    [[nodiscard]] UsbStress::Stats stats() const {
        std::array<std::byte, sizeof(UsbStress::Stats)> raw{};
        int const n = controlIn(reqType(LIBUSB_REQUEST_TYPE_VENDOR, LIBUSB_RECIPIENT_DEVICE),
                                std::to_underlying(UsbStress::Request::getStats),
                                0,
                                0,
                                raw);
        if(n < 0) { throw UsbError{"GET_STATS", n}; }
        if(n != static_cast<int>(raw.size())) {
            throw std::runtime_error{"GET_STATS: short answer (" + std::to_string(n) + " bytes)"};
        }
        return std::bit_cast<UsbStress::Stats>(raw);
    }

    // ---- claiming ----------------------------------------------------------------------------

    // Takes an interface for raw transfers, detaching cdc_acm first where it holds it.
    void claim(int interface) {
        for(int const i : claimed_) {
            if(i == interface) { return; }
        }
        if(libusb_kernel_driver_active(handle_, interface) == 1) {
            if(int const rc = libusb_detach_kernel_driver(handle_, interface); rc != 0) {
                throw UsbError{"detach kernel driver", rc};
            }
            detached_.push_back(interface);
        }
        if(int const rc = libusb_claim_interface(handle_, interface); rc != 0) {
            throw UsbError{"claim interface " + std::to_string(interface), rc};
        }
        claimed_.push_back(interface);
    }

    void releaseAll() {
        for(int const i : claimed_) { libusb_release_interface(handle_, i); }
        claimed_.clear();
    }

    // Raw access to the tty's data interface: cdc_acm off both interfaces, DTR on so the
    // firmware's isSendReady() (which needs isConnected()) is true.
    void claimData() {
        auto const l = layout();
        for(int const i : l.kernelInterfaces) { claim(i); }
        claim(l.dataInterface);
        if(main_ == Main::tty) { setDtr(true); }
    }

    void setDtr(bool on) const {
        int const rc = controlOut(reqType(LIBUSB_REQUEST_TYPE_CLASS, LIBUSB_RECIPIENT_INTERFACE),
                                  0x22,   // SET_CONTROL_LINE_STATE
                                  on ? 0x03 : 0x00,
                                  0);
        if(rc < 0) { throw UsbError{"SET_CONTROL_LINE_STATE", rc}; }
    }

    // Bulk transfer; returns the bytes moved, the error (timeout included) in rc. Asynchronous, so
    // several of these may be in flight on different threads.
    // An interrupt endpoint takes the same road.
    std::size_t bulk(unsigned char             endpoint,
                     std::span<std::byte>      data,
                     std::chrono::milliseconds timeout,
                     int&                      rc,
                     bool                      interrupt = false) const {
        libusb_transfer* const t = libusb_alloc_transfer(0);
        if(t == nullptr) {
            rc = LIBUSB_ERROR_NO_MEM;
            return 0;
        }
        Completion completion;
        libusb_fill_bulk_transfer(t,
                                  handle_,
                                  endpoint,
                                  static_cast<unsigned char*>(static_cast<void*>(data.data())),
                                  static_cast<int>(data.size()),
                                  Completion::callback,
                                  &completion,
                                  static_cast<unsigned>(timeout.count()));
        if(interrupt) { t->type = LIBUSB_TRANSFER_TYPE_INTERRUPT; }
        if(rc = libusb_submit_transfer(t); rc != 0) {
            libusb_free_transfer(t);
            return 0;
        }
        {
            std::unique_lock lock{completion.m};
            if(!completion.cv.wait_for(lock, timeout + 2s, [&] { return completion.done; })) {
                // The transfer was lost: cancel it and wait for the cancellation.
                libusb_cancel_transfer(t);
                completion.cv.wait(lock, [&] { return completion.done; });
            }
        }
        rc                       = completion.result();
        std::size_t const actual = static_cast<std::size_t>(completion.actual);
        libusb_free_transfer(t);
        return actual;
    }

private:
    Device(libusb_device_handle* h,
           Main                  m)
      : handle_{h}
      , main_{m} {}

    libusb_device_handle* handle_{};
    Main                  main_{};
    std::string           serial_;
    std::vector<int>      claimed_;
    std::vector<int>      detached_;
};
}   // namespace usbstress
