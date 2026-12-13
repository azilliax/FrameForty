// SPDX-License-Identifier: GPL-2.0-only
// The parts of the USB transport shared by every platform.
#include "transport.hpp"

namespace cs {

const char* product_name(uint16_t pid) {
    switch (pid) {
        case 0x4000: return "LS-40 ED (Coolscan IV ED)";
        case 0x4001: return "LS-50 ED (Coolscan V ED)";
        case 0x4002: return "LS-5000 ED (Super Coolscan 5000 ED)";
        default: return nullptr;
    }
}

}  // namespace cs
