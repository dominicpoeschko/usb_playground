// usbstress: runs the usb_playground suites against a flashed device.
//
//   usbstress <tty|bulk> [--board pico|pico2|samd21|feather] [--seconds N] [--soak] [--only TEXT] <suite>|all
//
// The exit code is the number of failed checks (capped at 125), 126 for a usage error.
#include "Suites.hpp"
#include "UsbDevice.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {
void usage() {
    std::println(
      stderr,
      "usage: usbstress <tty|bulk> [--board pico|pico2|samd21|feather] [--seconds N] [--soak] "
      "[--verbose] <suite>|all");
    std::println(stderr, "suites:");
    for(auto const& s : usbstress::suites()) {
        std::println(stderr, "  {:<11} {}", s.name, s.checks);
    }
}
}   // namespace

int main(int    argc,
         char** argv) {
    std::vector<std::string_view> args(argv + 1, argv + argc);
    usbstress::Options            options;
    std::string_view              suite;
    bool                          haveMain     = false;
    bool                          secondsGiven = false;

    for(std::size_t i = 0; i < args.size(); ++i) {
        auto const a = args[i];
        if(a == "--list") {
            for(auto const& s : usbstress::suites()) { std::println("{}", s.name); }
            return 0;
        }
        if(a == "--help" || a == "-h") {
            usage();
            return 0;
        }
        if(a == "--board" && i + 1 < args.size()) {
            options.board = args[++i];
        } else if(a == "--seconds" && i + 1 < args.size()) {
            auto const v = args[++i];
            long       s = 0;
            if(std::from_chars(v.data(), v.data() + v.size(), s).ec != std::errc{} || s <= 0) {
                usage();
                return 126;
            }
            options.raceDuration = std::chrono::seconds{s};
            secondsGiven         = true;
        } else if(a == "--only" && i + 1 < args.size()) {
            usbstress::onlyChecks = args[++i];
        } else if(a == "--soak") {
            options.scale = 4;
            if(!secondsGiven) { options.raceDuration = std::chrono::seconds{60}; }
        } else if(a == "--verbose") {
            options.verbose = true;
        } else if(!haveMain && (a == "tty" || a == "bulk")) {
            options.main = a == "tty" ? usbstress::Main::tty : usbstress::Main::bulk;
            haveMain     = true;
        } else if(suite.empty() && !a.starts_with("-")) {
            suite = a;
        } else {
            usage();
            return 126;
        }
    }
    if(!haveMain || suite.empty()
       || (options.board != "pico" && options.board != "pico2" && options.board != "samd21"
           && options.board != "feather"))
    {
        usage();
        return 126;
    }

    auto const all   = usbstress::suites();
    bool const every = suite == "all";
    if(!every && std::ranges::none_of(all, [&](auto const& s) { return s.name == suite; })) {
        std::println(stderr, "unknown suite '{}'", suite);
        usage();
        return 126;
    }

    try {
        usbstress::Context const ctx;
        int                      failures = 0;
        std::vector<std::string> failedSuites;
        for(auto const& s : all) {
            if(!every && s.name != suite) { continue; }
            std::println("=== {} {} {}", usbstress::name(options.main), options.board, s.name);
            usbstress::suiteStart = std::chrono::steady_clock::now();
            int f                 = 0;
            try {
                f = s.run(ctx, options);
            } catch(std::exception const& e) {
                // Outside any check: the device is gone or could not be opened.
                std::println("  FAIL  {}", e.what());
                f = 1;
            }
            std::println("  ----  {:.1f} s",
                         std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                       - usbstress::suiteStart)
                           .count());
            std::fflush(stdout);
            if(f != 0) { failedSuites.emplace_back(s.name); }
            failures += f;
        }
        std::println("");
        if(failures == 0) {
            std::println("ALL PASSED");
        } else {
            std::string list;
            for(auto const& f : failedSuites) { list += " " + f; }
            std::println("{} FAILED CHECK(S) in:{}", failures, list);
        }
        return std::min(failures, 125);
    } catch(std::exception const& e) {
        std::println(stderr, "usbstress: {}", e.what());
        return 125;
    }
}
