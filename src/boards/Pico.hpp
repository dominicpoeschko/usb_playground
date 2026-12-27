#pragma once
// Raspberry Pi Pico (RP2040). Selected with -DUSB_PLAYGROUND_BOARD=pico; builds against chip_rp2040.
#include <chip/rp_common/PinConfig.hpp>

// Kvasir::Chip::part: from the chip package (chip_rp2040, KVASIR_CHIP_RP2040)

#include <string_view>

namespace HW::Board {
static constexpr std::string_view name      = "pico";
static constexpr auto             crystalHz = 12'000'000;
}   // namespace HW::Board
