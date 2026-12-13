#pragma once

#include "platform/key_code.h"
#include "platform/virtual_keys.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace keyrecord {

// 键盘分区：用于键盘分区统计。
enum class KeyRegion : std::uint8_t {
    Letters = 0, // 字母区 A-Z
    Digits,      // 主键盘数字区 0-9
    Numpad,      // 小键盘
    Function,    // 功能键 F1-F12
    Navigation,  // 方向键与编辑导航键
    Modifiers,   // 修饰键与锁定键
    Control,     // 空格、回车、Tab、退格、Esc 等控制键
    Punctuation, // 标点符号
    Other,       // 其它未归类按键
};

// 左右手归属：基于标准盲打指法。
enum class KeyHand : std::uint8_t {
    Left = 0,
    Right,
    Both, // 拇指键（空格）
    Unknown,
};

// 组合键修饰掩码位（与 daily_combo.mods 字段契约一致）。
inline constexpr std::uint8_t kModNone = 0;
inline constexpr std::uint8_t kModCtrl = 1 << 0;  // 1
inline constexpr std::uint8_t kModShift = 1 << 1; // 2
inline constexpr std::uint8_t kModAlt = 1 << 2;   // 4
inline constexpr std::uint8_t kModWin = 1 << 3;   // 8

struct KeyPosition {
    double x;
    double y;
    int width;
    int height;
};

struct KeyMetadata {
    std::string_view name{};
    KeyRegion region = KeyRegion::Other;
    KeyHand hand = KeyHand::Unknown;
    std::uint8_t modMask = kModNone;
    bool hasPosition = false;
    double centerX = 0.0;
    double centerY = 0.0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
};

namespace detail {

inline constexpr char kDigitChars[] = "0123456789";
inline constexpr char kLetterChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";

consteval std::array<KeyMetadata, 256> buildKeyMetadataTable() {
    std::array<KeyMetadata, 256> table{};

    // 数字区 0-9
    for (int i = 0; i < 10; ++i) {
        const int code = '0' + i;
        table[code].name = std::string_view(&kDigitChars[i], 1);
        table[code].region = KeyRegion::Digits;
        table[code].hand = (code >= '1' && code <= '5') ? KeyHand::Left : KeyHand::Right;
    }

    // 字母区 A-Z
    for (int i = 0; i < 26; ++i) {
        const int code = 'A' + i;
        table[code].name = std::string_view(&kLetterChars[i], 1);
        table[code].region = KeyRegion::Letters;
    }

    for (const char c : {'Q', 'W', 'E', 'R', 'T', 'A', 'S', 'D', 'F', 'G', 'Z', 'X', 'C', 'V', 'B'}) {
        table[static_cast<unsigned char>(c)].hand = KeyHand::Left;
    }
    for (const char c : {'Y', 'U', 'I', 'O', 'P', 'H', 'J', 'K', 'L', 'N', 'M'}) {
        table[static_cast<unsigned char>(c)].hand = KeyHand::Right;
    }

    // 标准键名表
    table[vk::Back].name = "Backspace";
    table[vk::Tab].name = "Tab";
    table[vk::Return].name = "Enter";
    table[vk::Shift].name = "Shift";
    table[vk::Control].name = "Ctrl";
    table[vk::Menu].name = "Alt";
    table[vk::Pause].name = "Pause";
    table[vk::Capital].name = "CapsLock";
    table[vk::Escape].name = "Esc";
    table[vk::Space].name = "Space";
    table[vk::Prior].name = "PageUp";
    table[vk::Next].name = "PageDown";
    table[vk::End].name = "End";
    table[vk::Home].name = "Home";
    table[vk::Left].name = "Left";
    table[vk::Up].name = "Up";
    table[vk::Right].name = "Right";
    table[vk::Down].name = "Down";
    table[vk::Snapshot].name = "PrintScreen";
    table[vk::Insert].name = "Insert";
    table[vk::Delete].name = "Delete";
    table[vk::LWin].name = "LeftWin";
    table[vk::RWin].name = "RightWin";
    table[vk::Apps].name = "Menu";

    table[vk::Numpad0].name = "Numpad0";
    table[vk::Numpad1].name = "Numpad1";
    table[vk::Numpad2].name = "Numpad2";
    table[vk::Numpad3].name = "Numpad3";
    table[vk::Numpad4].name = "Numpad4";
    table[vk::Numpad5].name = "Numpad5";
    table[vk::Numpad6].name = "Numpad6";
    table[vk::Numpad7].name = "Numpad7";
    table[vk::Numpad8].name = "Numpad8";
    table[vk::Numpad9].name = "Numpad9";
    table[vk::Multiply].name = "Numpad*";
    table[vk::Add].name = "Numpad+";
    table[vk::Subtract].name = "Numpad-";
    table[vk::Decimal].name = "Numpad.";
    table[vk::Divide].name = "Numpad/";

    table[vk::F1].name = "F1";
    table[vk::F2].name = "F2";
    table[vk::F3].name = "F3";
    table[vk::F4].name = "F4";
    table[vk::F5].name = "F5";
    table[vk::F6].name = "F6";
    table[vk::F7].name = "F7";
    table[vk::F8].name = "F8";
    table[vk::F9].name = "F9";
    table[vk::F10].name = "F10";
    table[vk::F11].name = "F11";
    table[vk::F12].name = "F12";

    table[vk::NumLock].name = "NumLock";
    table[vk::Scroll].name = "ScrollLock";
    table[vk::LShift].name = "LeftShift";
    table[vk::RShift].name = "RightShift";
    table[vk::LControl].name = "LeftCtrl";
    table[vk::RControl].name = "RightCtrl";
    table[vk::LMenu].name = "LeftAlt";
    table[vk::RMenu].name = "RightAlt";

    table[vk::Oem1].name = ";";
    table[vk::OemPlus].name = "=";
    table[vk::OemComma].name = ",";
    table[vk::OemMinus].name = "-";
    table[vk::OemPeriod].name = ".";
    table[vk::Oem2].name = "/";
    table[vk::Oem3].name = "`";
    table[vk::Oem4].name = "[";
    table[vk::Oem5].name = "\\";
    table[vk::Oem6].name = "]";
    table[vk::Oem7].name = "'";

    // 小键盘分区与手别（归右手）
    for (int code = static_cast<int>(vk::Numpad0); code <= static_cast<int>(vk::Divide); ++code) {
        table[code].region = KeyRegion::Numpad;
        table[code].hand = KeyHand::Right;
    }

    // 功能键 F1-F12
    for (int code = static_cast<int>(vk::F1); code <= static_cast<int>(vk::F12); ++code) {
        table[code].region = KeyRegion::Function;
        table[code].hand = (code <= static_cast<int>(vk::F6)) ? KeyHand::Left : KeyHand::Right;
    }

    // 导航与方向键（归右手）
    for (int code = static_cast<int>(vk::Prior); code <= static_cast<int>(vk::Down); ++code) {
        table[code].region = KeyRegion::Navigation;
        table[code].hand = KeyHand::Right;
    }
    for (const KeyCode code : {vk::Insert, vk::Delete}) {
        table[code].region = KeyRegion::Navigation;
        table[code].hand = KeyHand::Right;
    }

    // 修饰键与锁定键
    for (const KeyCode code : {vk::Shift, vk::Control, vk::Menu, vk::LWin, vk::RWin,
                               vk::Capital, vk::NumLock, vk::Scroll,
                               vk::LShift, vk::RShift, vk::LControl, vk::RControl, vk::LMenu, vk::RMenu}) {
        table[code].region = KeyRegion::Modifiers;
    }
    for (const KeyCode code : {vk::Capital, vk::LShift, vk::LControl, vk::LMenu}) {
        table[code].hand = KeyHand::Left;
    }
    for (const KeyCode code : {vk::NumLock, vk::RShift, vk::RControl, vk::RMenu}) {
        table[code].hand = KeyHand::Right;
    }

    // 控制键
    for (const KeyCode code : {vk::Back, vk::Tab, vk::Return, vk::Escape, vk::Space}) {
        table[code].region = KeyRegion::Control;
    }
    table[vk::Escape].hand = KeyHand::Left;
    table[vk::Tab].hand = KeyHand::Left;
    table[vk::Back].hand = KeyHand::Right;
    table[vk::Return].hand = KeyHand::Right;
    table[vk::Space].hand = KeyHand::Both;

    // 标点符号
    for (int code = static_cast<int>(vk::Oem1); code <= static_cast<int>(vk::Oem3); ++code) {
        table[code].region = KeyRegion::Punctuation;
    }
    for (int code = static_cast<int>(vk::Oem4); code <= static_cast<int>(vk::Oem7); ++code) {
        table[code].region = KeyRegion::Punctuation;
    }
    table[vk::Oem3].hand = KeyHand::Left;
    for (const KeyCode code : {vk::OemMinus, vk::OemPlus, vk::Oem4, vk::Oem6, vk::Oem5,
                               vk::Oem1, vk::Oem7, vk::OemComma, vk::OemPeriod, vk::Oem2}) {
        table[code].hand = KeyHand::Right;
    }

    // 组合键修饰位掩码
    for (const KeyCode code : {vk::Control, vk::LControl, vk::RControl}) {
        table[code].modMask = kModCtrl;
    }
    for (const KeyCode code : {vk::Shift, vk::LShift, vk::RShift}) {
        table[code].modMask = kModShift;
    }
    for (const KeyCode code : {vk::Menu, vk::LMenu, vk::RMenu}) {
        table[code].modMask = kModAlt;
    }
    for (const KeyCode code : {vk::LWin, vk::RWin}) {
        table[code].modMask = kModWin;
    }

    // 键盘热力图几何坐标（与 visualize/public/js/keyboard.js 一致，x/y 为键帽左上角）
    struct LayoutSpec {
        int code;
        int x;
        int y;
        std::uint16_t w;
        std::uint16_t h;
    };
    constexpr LayoutSpec kLayout[] = {
        {27, 50, 20, 50, 50},    {112, 135, 20, 50, 50},  {113, 195, 20, 50, 50},  {114, 255, 20, 50, 50},
        {115, 315, 20, 50, 50},  {116, 400, 20, 50, 50},  {117, 460, 20, 50, 50},  {118, 520, 20, 50, 50},
        {119, 580, 20, 50, 50},  {120, 665, 20, 50, 50},  {121, 725, 20, 50, 50},  {122, 785, 20, 50, 50},
        {123, 845, 20, 50, 50},  {44, 970, 20, 50, 50},   {145, 1030, 20, 50, 50}, {19, 1090, 20, 50, 50},
        {192, 50, 80, 50, 50},   {49, 110, 80, 50, 50},   {50, 170, 80, 50, 50},   {51, 230, 80, 50, 50},
        {52, 290, 80, 50, 50},   {53, 350, 80, 50, 50},   {54, 410, 80, 50, 50},   {55, 470, 80, 50, 50},
        {56, 530, 80, 50, 50},   {57, 590, 80, 50, 50},   {48, 650, 80, 50, 50},   {189, 710, 80, 50, 50},
        {187, 770, 80, 50, 50},  {8, 830, 80, 110, 50},   {45, 970, 80, 50, 50},   {36, 1030, 80, 50, 50},
        {33, 1090, 80, 50, 50},  {144, 1140, 80, 50, 50}, {111, 1200, 80, 50, 50}, {106, 1260, 80, 50, 50},
        {109, 1320, 80, 50, 50}, {9, 50, 140, 75, 50},    {81, 135, 140, 50, 50},  {87, 195, 140, 50, 50},
        {69, 255, 140, 50, 50},  {82, 315, 140, 50, 50},  {84, 375, 140, 50, 50},  {89, 435, 140, 50, 50},
        {85, 495, 140, 50, 50},  {73, 555, 140, 50, 50},  {79, 615, 140, 50, 50},  {80, 675, 140, 50, 50},
        {219, 735, 140, 50, 50}, {221, 795, 140, 50, 50}, {220, 855, 140, 85, 50}, {46, 970, 140, 50, 50},
        {35, 1030, 140, 50, 50}, {34, 1090, 140, 50, 50}, {103, 1140, 140, 50, 50},{104, 1200, 140, 50, 50},
        {105, 1260, 140, 50, 50},{107, 1320, 140, 50, 110},{20, 50, 200, 90, 50},   {65, 150, 200, 50, 50},
        {83, 210, 200, 50, 50},  {68, 270, 200, 50, 50},  {70, 330, 200, 50, 50},  {71, 390, 200, 50, 50},
        {72, 450, 200, 50, 50},  {74, 510, 200, 50, 50},  {75, 570, 200, 50, 50},  {76, 630, 200, 50, 50},
        {186, 690, 200, 50, 50}, {222, 750, 200, 50, 50}, {13, 810, 200, 130, 50}, {100, 1140, 200, 50, 50},
        {101, 1200, 200, 50, 50},{102, 1260, 200, 50, 50},{160, 50, 260, 110, 50}, {90, 170, 260, 50, 50},
        {88, 230, 260, 50, 50},  {67, 290, 260, 50, 50},  {86, 350, 260, 50, 50},  {66, 410, 260, 50, 50},
        {78, 470, 260, 50, 50},  {77, 530, 260, 50, 50},  {188, 590, 260, 50, 50}, {190, 650, 260, 50, 50},
        {191, 710, 260, 50, 50}, {161, 770, 260, 170, 50},{38, 1030, 260, 50, 50}, {97, 1140, 260, 50, 50},
        {98, 1200, 260, 50, 50}, {99, 1260, 260, 50, 50}, {162, 50, 320, 70, 50},  {164, 210, 320, 70, 50},
        {32, 290, 320, 300, 50}, {165, 600, 320, 70, 50}, {163, 840, 320, 100, 50},{37, 970, 320, 50, 50},
        {40, 1030, 320, 50, 50}, {39, 1090, 320, 50, 50}, {96, 1140, 320, 110, 50},{110, 1260, 320, 50, 50},
    };
    for (const auto& entry : kLayout) {
        auto& meta = table[entry.code];
        meta.hasPosition = true;
        meta.centerX = entry.x + entry.w / 2.0;
        meta.centerY = entry.y + entry.h / 2.0;
        meta.width = entry.w;
        meta.height = entry.h;
    }

    return table;
}

} // namespace detail

inline constexpr std::array<KeyMetadata, 256> kKeyMetadataTable = detail::buildKeyMetadataTable();
inline constexpr KeyMetadata kDefaultKeyMetadata{};

constexpr const KeyMetadata& getKeyMetadata(int vkCode) noexcept {
    if (vkCode < 0 || vkCode > 255) {
        return kDefaultKeyMetadata;
    }
    return kKeyMetadataTable[static_cast<std::size_t>(vkCode)];
}

constexpr KeyRegion getKeyRegion(int vkCode) noexcept {
    return getKeyMetadata(vkCode).region;
}

constexpr KeyHand getKeyHand(int vkCode) noexcept {
    return getKeyMetadata(vkCode).hand;
}

constexpr std::uint8_t getModifierMask(int vkCode) noexcept {
    return getKeyMetadata(vkCode).modMask;
}

constexpr bool isModifierKey(int vkCode) noexcept {
    return getModifierMask(vkCode) != kModNone;
}

constexpr std::optional<KeyPosition> getKeyPosition(int vkCode) noexcept {
    const auto& meta = getKeyMetadata(vkCode);
    if (!meta.hasPosition) {
        return std::nullopt;
    }
    return KeyPosition{meta.centerX, meta.centerY, meta.width, meta.height};
}

constexpr std::string_view regionName(KeyRegion region) noexcept {
    switch (region) {
        case KeyRegion::Letters: return "letters";
        case KeyRegion::Digits: return "digits";
        case KeyRegion::Numpad: return "numpad";
        case KeyRegion::Function: return "function";
        case KeyRegion::Navigation: return "navigation";
        case KeyRegion::Modifiers: return "modifiers";
        case KeyRegion::Control: return "control";
        case KeyRegion::Punctuation: return "punctuation";
        case KeyRegion::Other: return "other";
    }
    return "other";
}

constexpr std::string_view handName(KeyHand hand) noexcept {
    switch (hand) {
        case KeyHand::Left: return "left";
        case KeyHand::Right: return "right";
        case KeyHand::Both: return "both";
        case KeyHand::Unknown: return "unknown";
    }
    return "unknown";
}

std::string getKeyName(int vkCode);
std::string formatComboName(std::uint8_t mods, int vkCode);

} // namespace keyrecord
