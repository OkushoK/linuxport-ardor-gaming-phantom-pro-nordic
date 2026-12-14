#pragma once

#include <hidapi/hidapi.h>
#include <string>
#include <cstddef>
#include <array>
#include <cstdint>

namespace mouse {

using COLORREF = uint32_t;
using DWORD = uint32_t;
using Byte = unsigned char;
using Image = std::array<Byte, 192>;
constexpr int slots = 8;
constexpr int maxEnabledStages = 6;
constexpr int minDpi = 50;
constexpr int maxDpi = 26000;
constexpr int dpiStep = 50;
constexpr int polling = 0x00, stageCount = 0x02, activeStage = 0x04, lod = 0x0A;
constexpr int dpiTable = 0x0C, colorTable = 0x2C;
constexpr int dpiEffectAddr = 0x4C, dpiEnableAddr = 0x52;
constexpr int ledBarAddr = 0xA0, ledEnableAddr = 0xA7, ledOffMoving = 0xB3;
constexpr int ledModeCount = 7;
constexpr int buttonTable = 0x0060;
constexpr int buttonCount = 6;
constexpr Byte keyTypeMouse = 0x01, keyTypeDpi = 0x02, keyTypeMacro = 0x06;
constexpr Byte macroRepeatUntilAnyKey = 0xFF, macroRepeatUntilRelease = 0xFE, macroRepeatToggle = 0xFD;
constexpr int macroBaseAddr = 0x0300, macroStride = 0x180, macroSlots = 16;
constexpr int maxMacroEvents = 70, maxMacroNameLen = 30;
constexpr Byte macroActionModify = 0x00, macroActionKey = 0x01, macroActionMouse = 0x04, macroActionMove = 0x05;
constexpr int dongleLedConnHz = 1, dongleLedBattery = 2, dongleLedLowOnly = 3;

struct ButtonBinding {
    Byte type{}, param1{}, param2{};
    bool operator==(const ButtonBinding&) const = default;
};

struct MacroEvent {
    bool down{true};
    Byte type{macroActionKey};
    Byte code{};
    Byte codeHi{};
    uint16_t delayMs{10};
    bool neutral{};
    bool operator==(const MacroEvent&) const = default;
};

struct MacroSlot {
    bool present{};
    char name[maxMacroNameLen + 1]{};
    int count{};
    std::array<MacroEvent, maxMacroEvents> events{};
    bool operator==(const MacroSlot&) const;
};

ButtonBinding defaultButtonBinding(int index);
constexpr int debounce = 0xA9, motion = 0xAB, lightsDormancy = 0xAD, angle = 0xAF, ripple = 0xB1;
constexpr int peakEnable = 0xB5, peakTimer = 0xB7, sensor = 0xB9;
constexpr int lightsPresets[] = {1, 3, 6, 30, 60, 90, 120, 150, 180, 210, 240};
constexpr int peakPresets[] = {3, 6, 12, 30, 60, 90};
constexpr int maxDebounce = 20;
constexpr int hertz[] = {125, 250, 500, 1000, 2000, 4000};
constexpr int pollingCodes[] = {0x08, 0x04, 0x02, 0x01, 0x10, 0x20};
constexpr int firstCordedRate = 4;
constexpr bool cordedMode(int pollingIndex) { return pollingIndex >= firstCordedRate; }
struct Settings {
    int pollingIndex, count, active, lodMm, debounceMs, lightsUnits, peakUnits;
    bool motionSync, angleSnap, rippleControl, highPerformance, ledOffWhenMoving, peakEnabled;
    int ledMode, ledSpeed, ledBrightness, dpiEffect;
    COLORREF ledColor;
    std::array<int, slots> dpi;
    std::array<COLORREF, slots> colors;
    bool longRangeMode{false};
    int dongleLedMode{dongleLedBattery};
    std::array<Byte, 9> dongleLedColors{};
    bool longRangeSupported{true}, dongleLedSupported{true};
    std::array<ButtonBinding, buttonCount> buttons{};
    std::array<MacroSlot, macroSlots> macros{};
    bool operator==(const Settings& other) const;
};

using StageSources = std::array<int, slots>;
inline constexpr StageSources originalStages{0, 1, 2, 3, 4, 5, 6, 7};

enum class Operation { refresh, battery, setting, backup, restore, factoryReset, applyBatch };

struct Job {
    Operation operation{};
    int address{}, value{};
    std::string path;
    bool loadMacros{true}, macrosReady{};
    bool forceFullRead{}, followActiveStage{true};
    bool online{}, charging{}, hasImage{}, successful{}, possiblyChanged{};
    bool statusChecked{}, statusKnown{}, fullImage{};
    int percent{-1};
    Image image{};
    Settings settings{};
    bool hasSettings{};
    wchar_t error[256]{};
    Settings baseSettings{}, targetSettings{};
    StageSources stageSources{originalStages};
};

Image demoImage();
Settings decode(const Image& image);
Settings rebaseChanges(const Settings& base, const Settings& draft, const Settings& current,
                       const StageSources& sources, bool followActiveStage);
int snapDpi(int dpi);

class Device {
public:
    explicit Device(bool demo, bool readOnly = false);
    void run(Job& job);
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

private:
    bool connect();
    bool transfer(bool write, Byte* data, DWORD size, DWORD timeout, DWORD& done);
    bool exchange(Byte command, int address, Byte* data, int length);
    bool read(int address, Byte* data, int length);
    bool readRaw(int address, Byte* data, int length);
    bool writeVerified(int address, const Byte* data, int length);
    bool writeRawVerified(int address, const Byte* data, int length);
    bool writePair(int address, int value);
    void readExtraState();
    bool readSlot(int index, MacroSlot& slot);
    bool loadMacroBank();
    bool macrosReady_{};
    bool applyBatch(const Job& job);
    bool restoreImage(const Image& current, const Image& backup);
    bool fail(const wchar_t* message, DWORD code = 0);

    friend int selfTest();
    bool demo_;
    bool readOnly_;
    Image simulated_;
    std::array<Byte, macroSlots * macroStride> simulatedMacros_{};
    bool demoLongRange_{false};
    Byte demoDongleLedMode_{dongleLedBattery};
    std::array<Byte, 9> demoDongleLedColors_{};
    Byte demoStatus_{1}, demoBattery_{78}, demoCharging_{}, demoFailedCommand_{};
    int demoFailedAddress_{-1}, demoWrites_{};
    Image cached_{};
    bool cachedLongRange_{false};
    int cachedDongleLedMode_{dongleLedBattery};
    std::array<Byte, 9> cachedDongleLedColors_{};
    bool cachedLongRangeSupported_{true}, cachedDongleLedSupported_{true};
    std::array<MacroSlot, macroSlots> cachedMacros_{};
    bool hasCache_{};
    bool hasExtraCache_{};
    hid_device* hid_{};
    DWORD inputSize_{}, outputSize_{};
    bool writeStarted_{};
    wchar_t error_[256]{};
};

int diagnose();
int selfTest();

} // namespace mouse
