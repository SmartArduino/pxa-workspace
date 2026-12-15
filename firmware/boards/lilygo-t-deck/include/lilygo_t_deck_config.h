#pragma once
// SPDX-License-Identifier: MIT
#include <array>
#include <cstddef>
#include <cstdint>

// LilyGo T-Deck / T-Deck Plus (ESP32-S3 N16R8). Pin assignments follow the
// vendor's published utilities.h; the port has not been verified on hardware.
namespace lilygo_t_deck {
inline constexpr char kName[] = "LilyGo T-Deck";
inline constexpr int kWidth = 320, kHeight = 240;
// Match the physical scan direction; rotate logical landscape frames in software.
inline constexpr int kNativeWidth = kHeight, kNativeHeight = kWidth;
inline constexpr int kTouchNativeWidth = 240, kTouchNativeHeight = 320;
// Switched peripheral rail: keyboard, trackball, backlight driver, SD, audio.
inline constexpr int kPeripheralPower = 10; // active high, first action at boot
// One SPI bus carries the LCD, the SD card and the optional SX1262 radio.
inline constexpr int kSpiMosi = 41, kSpiMiso = 38, kSpiClock = 40;
inline constexpr int kLcdCs = 12, kLcdDc = 11;
inline constexpr int kLcdBacklight = 42; // AW9364 pulse-count dimmer, not PWM
inline constexpr int kSdCs = 39;
inline constexpr int kRadioCs = 9; // parked high; the radio itself is unused
inline constexpr char kSdMount[] = "/sdcard"; // relative to CONFIG_PXA_MOUNT_POINT
// Touch (GT911), keyboard (ESP32-C3 at 0x55) and ES7210 share this bus.
inline constexpr int kI2cSda = 18, kI2cScl = 8;
inline constexpr int kTouchInterrupt = 16; // polarity varies by panel; polled instead
inline constexpr uint8_t kKeyboardAddress = 0x55;
// Hall-sensor pulse outputs, active low with internal pull-ups.
inline constexpr int kTrackballUp = 3, kTrackballDown = 15;
inline constexpr int kTrackballLeft = 1, kTrackballRight = 2;
inline constexpr int kTrackballClick = 0; // also the BOOT strap
// MAX98357A: no codec, no enable pin, no MCLK.
inline constexpr int kAudioBclk = 7, kAudioWs = 5, kAudioDout = 6;
inline constexpr int kAudioSampleRate = 48000;
inline constexpr int kBatteryAdc = 4; // ADC1 channel 3 through 100k/100k

// Controller bits match PXA_HOST_CONTROLLER_*.
enum Button : uint32_t {
    Up = 1u << 0, Down = 1u << 1, Left = 1u << 2, Right = 1u << 3,
    A = 1u << 4, B = 1u << 5, Start = 1u << 6, Select = 1u << 7,
    X = 1u << 8, Y = 1u << 9, L = 1u << 10, R = 1u << 11,
};
inline constexpr uint32_t kControllerMask = 0xfff;
inline constexpr size_t kControllerButtons = 12;

constexpr bool PinsAreUnique() {
    constexpr std::array pins = {
        kPeripheralPower, kSpiMosi, kSpiMiso, kSpiClock, kLcdCs, kLcdDc, kLcdBacklight,
        kSdCs, kRadioCs, kI2cSda, kI2cScl, kTouchInterrupt, kTrackballUp, kTrackballDown,
        kTrackballLeft, kTrackballRight, kTrackballClick, kAudioBclk, kAudioWs, kAudioDout,
        kBatteryAdc,
    };
    for (size_t i = 0; i < pins.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            if (pins[i] == pins[j]) return false;
    return true;
}
static_assert(PinsAreUnique());
}
