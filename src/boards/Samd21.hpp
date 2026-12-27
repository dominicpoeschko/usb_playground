#pragma once
// A bare ATSAMD21G18A. Selected with -DUSB_PLAYGROUND_BOARD=samd21; builds against chip_atsamd21
// with KVASIR_ATSAMD21_MPU=ATSAMD21G18A (CMakeLists.txt). NOT YET ON THE BENCH: the LED pin is a
// placeholder until the board is known.
#define USB_PLAYGROUND_CHIP_SAM 1

#include <string_view>

namespace HW::Board { static constexpr std::string_view name = "samd21"; }   // namespace HW::Board
