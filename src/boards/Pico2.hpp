#pragma once
// Raspberry Pi Pico 2 (RP2350A). Selected with -DUSB_PLAYGROUND_BOARD=pico2; builds against chip_rp2350.
#include <chip/rp_common/PinConfig.hpp>

// Kvasir::Chip::part: from the chip package (chip_rp2350, KVASIR_RP2350_MPU=RP2350A, the default)

#include <string_view>

namespace HW::Board {
static constexpr std::string_view name      = "pico2";
static constexpr auto             crystalHz = 12'000'000;
}   // namespace HW::Board
