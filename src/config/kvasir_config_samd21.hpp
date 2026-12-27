#pragma once
// The image's config header: what the libraries look up by uc_log::Tag::User - the log sink and the log clock, both
// complete. uc_log/uc_log.hpp includes it first (UC_LOG_CONFIG_HEADER: CMakeLists.txt names one config header per
// board target, CONFIG_HEADER), so every TU that logs sees the same specialisations before any log line. Never
// include uc_log/uc_log.hpp here, directly or through another header (that is a named #error).
// Board samd21.
#include "../boards/Samd21.hpp"
#include "SamLog.hpp"
