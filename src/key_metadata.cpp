#include "key_metadata.h"

namespace keyrecord {

static_assert(getKeyMetadata('A').name == "A");
static_assert(getKeyMetadata('A').region == KeyRegion::Letters);
static_assert(getKeyMetadata('A').hand == KeyHand::Left);
static_assert(getKeyMetadata(116).name == "F5");
static_assert(getKeyMetadata(116).centerX == 425.0 && getKeyMetadata(116).centerY == 45.0);
static_assert(getKeyMetadata(222).name == "'");
static_assert(getKeyMetadata(162).modMask == kModCtrl);
static_assert(getKeyMetadata(32).hand == KeyHand::Both);

std::string getKeyName(int vkCode) {
    const auto& meta = getKeyMetadata(vkCode);
    if (!meta.name.empty()) {
        return std::string(meta.name);
    }
    return "Unknown_" + std::to_string(vkCode);
}

std::string formatComboName(std::uint8_t mods, int vkCode) {
    std::string result;
    result.reserve(32);
    if ((mods & kModCtrl) != 0) {
        result += "Ctrl+";
    }
    if ((mods & kModShift) != 0) {
        result += "Shift+";
    }
    if ((mods & kModAlt) != 0) {
        result += "Alt+";
    }
    if ((mods & kModWin) != 0) {
        result += "Win+";
    }
    const auto& meta = getKeyMetadata(vkCode);
    if (!meta.name.empty()) {
        result.append(meta.name);
    } else {
        result += "Unknown_" + std::to_string(vkCode);
    }
    return result;
}

} // namespace keyrecord
