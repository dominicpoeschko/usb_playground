#pragma once
#include "UsbDevice.hpp"

#include <chrono>
#include <span>
#include <string>
#include <string_view>

namespace usbstress {

struct Options {
    Main                 main{Main::bulk};
    std::string          board{"pico2"};
    std::chrono::seconds raceDuration{15};
    // How much of everything; --soak makes it 4.
    unsigned scale{1};
    bool     verbose{};
};

struct SuiteInfo {
    std::string_view name;
    std::string_view checks;
    int (*run)(Context const&,
               Options const&);   // number of failed checks
};

std::span<SuiteInfo const> suites();

// --only: run just the checks whose name contains this, to take a failing suite apart.
inline std::string onlyChecks{};

// When the running suite started; a device whose uptime is shorter was reset during it.
inline std::chrono::steady_clock::time_point suiteStart{};
}   // namespace usbstress
