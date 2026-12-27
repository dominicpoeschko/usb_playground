#pragma once
// The board header (chosen by CMake; the chip comes from its package), then the chip family's configuration. The log
// sink and clock are in the board target's config header (config/), which uc_log.hpp reads first.
#ifndef USB_PLAYGROUND_BOARD_HEADER
    #error \
      "USB_PLAYGROUND_BOARD_HEADER is not defined: CMakeLists.txt sets it from -DUSB_PLAYGROUND_BOARD"
#endif
#include USB_PLAYGROUND_BOARD_HEADER

// The rest is the chip family's: the board header says which.
#ifdef USB_PLAYGROUND_CHIP_SAM
    #include "HWConfigSam.hpp"
#else
    #include "HWConfigRp.hpp"
#endif
