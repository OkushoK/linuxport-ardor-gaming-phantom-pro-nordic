#include "mouse.hpp"
#include "text_buffer.hpp"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <chrono>
#include <thread>
#include <fstream>
#include <unistd.h>
#include <set>
#include <iostream>
#include <cerrno>
#include <fcntl.h>

using USHORT = uint16_t;
using ULONGLONG = uint64_t;
constexpr uint32_t RGB(unsigned r,unsigned g,unsigned b){return r|(g<<8)|(b<<16);}
constexpr uint8_t GetRValue(uint32_t c){return c;}
constexpr uint8_t GetGValue(uint32_t c){return c>>8;}
constexpr uint8_t GetBValue(uint32_t c){return c>>16;}
static void Sleep(unsigned ms){std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
static uint64_t GetTickCount64(){
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
template<size_t N> void strcpy_s(char (&out)[N],const char* in){std::snprintf(out,N,"%s",in);}

namespace mouse {
namespace {

constexpr Byte report = 0x08;
constexpr Byte statusCommand = 0x03, batteryCommand = 0x04;
constexpr Byte writeCommand = 0x07, readCommand = 0x08;
constexpr Byte factoryResetCommand = 0x09;
constexpr Byte setDongleLedCommand = 0x14, getDongleLedCommand = 0x15;
constexpr Byte setLongRangeCommand = 0x16, getLongRangeCommand = 0x17;
constexpr int maxFlashAddress = macroBaseAddr + macroSlots * macroStride;
constexpr DWORD factoryResetAckMs = 2000, factoryResetSettleMs = 400;
constexpr int chunkSize = 8;
constexpr int flashPayloadSize = 10;
constexpr int macroHeaderSize = 32, macroEventSize = 5, macroCountOffset = 31;
constexpr DWORD macroSettleMs = 100;
constexpr DWORD maxReportSize = 1024;
constexpr USHORT vendor = 0x3554, product = 0xF5C4, usagePage = 0xFF02, usage = 2;
constexpr int liveHeaderSize = activeStage + 2;
using Packet = std::array<Byte, 17>;

constexpr Byte checksum(const Byte* data, size_t count) {
    unsigned sum = 0;
    for (size_t i = 0; i < count; ++i) sum += data[i];
    return static_cast<Byte>(0x55u - sum);
}

constexpr Packet makePacket(Byte command, int address, const Byte* data, int length) {
    Packet packet{};
    packet[0] = report;
    packet[1] = command;
    packet[3] = static_cast<Byte>(address >> 8);
    packet[4] = static_cast<Byte>(address);
    packet[5] = static_cast<Byte>(length);
    if ((command == writeCommand || command == setDongleLedCommand || command == setLongRangeCommand) &&
        data && length > 0)
        std::copy_n(data, length, packet.begin() + 6);
    packet.back() = checksum(packet.data(), packet.size() - 1);
    return packet;
}

constexpr bool matchesReply(const Packet& request, const Byte* reply) {
    if (reply[0] != report || reply[1] != request[1] || reply[2] != 0 ||
        checksum(reply, request.size()) != 0)
        return false;
    switch (request[1]) {
    case writeCommand:
        return std::equal(request.begin(), request.end(), reply);
    case readCommand:
        return reply[3] == request[3] && reply[4] == request[4] && reply[5] == request[5];
    case setDongleLedCommand:
        return std::equal(request.begin() + 6, request.end() - 1, reply + 6);
    case setLongRangeCommand:
        return reply[6] == request[6];
    case getDongleLedCommand:
        return reply[5] > 0 && reply[5] <= flashPayloadSize;
    case getLongRangeCommand:
        return reply[5] == flashPayloadSize;
    default:
        return true;
    }
}

constexpr int macroRecordSize(int events) {
    return macroHeaderSize + events * macroEventSize + 1;
}

constexpr auto encodeButton(const ButtonBinding& binding) {
    std::array<Byte, 4> record{binding.type, binding.param1, binding.param2, 0};
    record.back() = checksum(record.data(), record.size() - 1);
    return record;
}

// ClearSetting in the vendor HID library for Ardor Nordic 1.0.0.4.
static_assert(makePacket(factoryResetCommand, 0, nullptr, 0) == Packet{
    0x08, 0x09, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x44
});

std::array<Byte, 2> encodePair(int value) {
    std::array<Byte, 2> bytes{static_cast<Byte>(value), 0};
    bytes[1] = checksum(bytes.data(), 1);
    return bytes;
}

std::array<Byte, 4> encodeDpi(int dpi) {
    const int code = snapDpi(dpi) / dpiStep - 1;
    const auto low = static_cast<Byte>(code);
    const auto high = static_cast<Byte>(code >> 8);
    std::array<Byte, 4> bytes{low, low, static_cast<Byte>((high << 6) | (high << 2)), 0};
    bytes[3] = checksum(bytes.data(), 3);
    return bytes;
}

int pair(const Image& image, int address, int fallback, int low, int high) {
    const int value = image[address];
    if (checksum(image.data() + address, 2) != 0 || value < low || value > high)
        return fallback;
    return value;
}

int dpiValue(const Byte* record) {
    if (checksum(record, 4) != 0) return 0;
    const int flags = record[2];
    int value = (1 + (record[0] | ((flags >> 6) << 8))) * dpiStep;
    // The vendor decoder also accepts the multiplier flags used by other sensor profiles.
    if (flags & 0x22) value *= 2;
    if (flags & 0x11) value *= 2;
    return value <= maxDpi ? value : 0;
}

bool flag(const Image& image, int address, bool fallback = false) {
    return pair(image, address, fallback ? 1 : 0, 0, 255) != 0;
}

bool allowedValue(int address, int value);

int invalidButton(const Image& image) {
    for (int i = 0; i < buttonCount; ++i) {
        const auto rec = image.data() + buttonTable + 4 * i;
        if (std::all_of(rec, rec + 4, [](Byte b) { return b == 0xFF; })) continue;
        if (checksum(rec, 4) || (rec[0] == keyTypeMacro && (rec[1] >= macroSlots || !rec[2]))) return i + 1;
    }
    return 0;
}

bool validBackup(const Image& image) {
    if (invalidButton(image) || image[dpiEnableAddr] > 1 || image[ledEnableAddr] > 1 ||
        image[dpiEffectAddr] > 2 || image[ledBarAddr] >= ledModeCount ||
        image[ledBarAddr + 4] > 9 || image[ledBarAddr + 5] > 9) return false;
    for (int address : {polling, lod, debounce, motion, lightsDormancy, angle, ripple,
                        ledOffMoving, peakEnable, peakTimer, sensor})
        if (!allowedValue(address, image[address])) return false;
    const int count = pair(image, stageCount, 0, 1, slots);
    if (count == 0 || pair(image, activeStage, -1, 0, count - 1) < 0 ||
        checksum(image.data() + ledBarAddr, 7) != 0)
        return false;
    for (const int address : {polling, lod, dpiEffectAddr, dpiEnableAddr, ledEnableAddr,
                              debounce, motion, lightsDormancy, angle, ripple, ledOffMoving,
                              peakEnable, peakTimer, sensor}) {
        if (checksum(image.data() + address, 2) != 0) return false;
    }
    for (int i = 0; i < count; ++i) {
        if (dpiValue(image.data() + dpiTable + 4 * i) == 0 ||
            checksum(image.data() + colorTable + 4 * i, 4) != 0)
            return false;
    }
    return true;
}

bool isOnline(Byte status) { return status != 0; }

int batteryPercent(Byte level) { return level <= 100 ? level : -1; }

bool validRange(int address, int length) {
    return address >= 0 && length >= 0 && address <= static_cast<int>(Image{}.size()) &&
        length <= static_cast<int>(Image{}.size()) - address;
}

bool validRawRange(int address, int length) {
    return address >= 0 && length >= 0 && address <= maxFlashAddress &&
        length <= maxFlashAddress - address;
}

int encodeMacroSlot(const MacroSlot& slot, std::array<Byte, macroStride>& out) {
    out.fill(0xFF);
    const int nameLen = slot.present ? static_cast<int>(strnlen(slot.name, maxMacroNameLen)) : 0;
    out[0] = static_cast<Byte>(nameLen);
    if (nameLen > 0) std::copy_n(reinterpret_cast<const Byte*>(slot.name), nameLen, out.data() + 1);
    const int cnt = slot.present ? std::clamp(slot.count, 0, maxMacroEvents) : 0;
    out[macroCountOffset] = static_cast<Byte>(cnt);
    for (int k = 0; k < cnt; ++k) {
        Byte* p = out.data() + macroHeaderSize + k * macroEventSize;
        const auto& ev = slot.events[k];
        const Byte flags = ev.neutral ? 0 : (ev.down ? 0x80 : 0x40);
        p[0] = static_cast<Byte>((ev.type & 0x0F) | flags);
        p[1] = ev.code;
        p[2] = ev.codeHi;
        p[3] = static_cast<Byte>((ev.delayMs >> 8) & 0xFF);
        p[4] = static_cast<Byte>(ev.delayMs & 0xFF);
    }
    const int size = macroRecordSize(cnt);
    out[size - 1] = checksum(out.data() + macroCountOffset, static_cast<size_t>(size - macroHeaderSize));
    return size;
}

bool decodeMacroSlot(const Byte* buf, MacroSlot& out) {
    out = MacroSlot{};
    const int nameLen = buf[0] <= maxMacroNameLen ? buf[0] : 0;
    const int cnt = buf[macroCountOffset];
    if (buf[0] == 0xFF && cnt == 0xFF)
        return std::all_of(buf, buf + macroHeaderSize, [](Byte b) { return b == 0xFF; });
    if (buf[0] > maxMacroNameLen) return false;
    if (cnt == 1 || cnt > maxMacroEvents) return false;
    if (checksum(buf + macroCountOffset, static_cast<size_t>(macroRecordSize(cnt) - macroCountOffset)) != 0)
        return false;
    if (nameLen == 0 && cnt == 0) return true;
    out.present = true;
    if (nameLen > 0) std::copy_n(reinterpret_cast<const char*>(buf + 1), nameLen, out.name);
    out.name[nameLen] = '\0';
    out.count = cnt;
    for (int k = 0; k < cnt; ++k) {
        const Byte* p = buf + macroHeaderSize + k * macroEventSize;
        auto& ev = out.events[k];
        const int flags = p[0] & 0xC0;
        ev.down = flags == 0x80;
        ev.neutral = flags != 0x80 && flags != 0x40;
        ev.type = static_cast<Byte>(p[0] & 0x0F);
        ev.code = p[1];
        ev.codeHi = p[2];
        ev.delayMs = static_cast<uint16_t>((static_cast<unsigned>(p[3]) << 8) | p[4]);
    }
    return true;
}

bool allowedValue(int address, int value) {
    switch (address) {
    case polling:
        return std::find(std::begin(pollingCodes), std::end(pollingCodes), value) !=
            std::end(pollingCodes);
    case debounce: return value >= 0 && value <= maxDebounce;
    case lod: return value == 1 || value == 2;
    case lightsDormancy: case peakTimer: return value >= 1 && value <= 255;
    case motion: case angle: case ripple: case ledOffMoving: case peakEnable: case sensor:
        return value == 0 || value == 1;
    default: return false;
    }
}

bool validLiveHeader(const Image& image) {
    const int count = pair(image, stageCount, 0, 1, slots);
    return count != 0 && pair(image, activeStage, -1, 0, count - 1) >= 0 &&
        allowedValue(polling, pair(image, polling, -1, 0, 255));
}

int retainedStage(const StageSources& sources, int count, int active, int fallback) {
    int mapped = fallback;
    for (int i = 0; i < count; ++i) {
        if (sources[i] < 0) continue;
        mapped = i;
        if (sources[i] >= active) break;
    }
    return mapped;
}

bool loadBackup(const std::string& path, Image& image) {
    std::ifstream in(path, std::ios::binary);
    return in.read(reinterpret_cast<char*>(image.data()),image.size()) && in.peek()==EOF && !in.bad();
}
bool saveBackup(const std::string& path, const Image& image) {
    auto tmp=path+".XXXXXX";
    int fd=mkstemp(tmp.data());
    if(fd<0) return false;
    bool ok=::write(fd,image.data(),image.size())==ssize_t(image.size()) && fsync(fd)==0;
    if(close(fd)==0 && ok && rename(tmp.c_str(),path.c_str())==0) return true;
    unlink(tmp.c_str());
    return false;
}

constexpr COLORREF fallbackColors[] = {
    RGB(255, 59, 48), RGB(0, 122, 255), RGB(52, 199, 89), RGB(255, 204, 0),
    RGB(0, 199, 190), RGB(175, 82, 222), RGB(255, 149, 0), RGB(255, 255, 255)
};

} // namespace

ButtonBinding defaultButtonBinding(int index) {
    constexpr ButtonBinding defaults[buttonCount] = {
        {keyTypeMouse, 0x01, 0x00}, // LMB
        {keyTypeMouse, 0x02, 0x00}, // RMB
        {keyTypeMouse, 0x04, 0x00}, // MMB
        {keyTypeMouse, 0x08, 0x00}, // Back (Side 1)
        {keyTypeMouse, 0x10, 0x00}, // Forward (Side 2)
        {keyTypeDpi,   0x01, 0x00}  // DPI cycle
    };
    return (index >= 0 && index < buttonCount) ? defaults[index] : ButtonBinding{};
}

bool MacroSlot::operator==(const MacroSlot& other) const {
    if (present != other.present) return false;
    if (!present) return true;
    return count == other.count && std::strncmp(name, other.name, maxMacroNameLen) == 0 &&
        std::equal(events.begin(), events.begin() + std::clamp(count, 0, maxMacroEvents), other.events.begin());
}

int snapDpi(int dpi) {
    return ((std::clamp(dpi, minDpi, maxDpi) + dpiStep / 2) / dpiStep) * dpiStep;
}

bool Settings::operator==(const Settings& other) const {
    return pollingIndex == other.pollingIndex && count == other.count && active == other.active &&
        lodMm == other.lodMm && debounceMs == other.debounceMs && lightsUnits == other.lightsUnits &&
        peakUnits == other.peakUnits && motionSync == other.motionSync && angleSnap == other.angleSnap &&
        rippleControl == other.rippleControl && highPerformance == other.highPerformance &&
        ledOffWhenMoving == other.ledOffWhenMoving && peakEnabled == other.peakEnabled &&
        ledMode == other.ledMode && ledSpeed == other.ledSpeed && ledBrightness == other.ledBrightness &&
        dpiEffect == other.dpiEffect && ledColor == other.ledColor &&
        longRangeMode == other.longRangeMode && dongleLedMode == other.dongleLedMode &&
        dongleLedColors == other.dongleLedColors && buttons == other.buttons && macros == other.macros &&
        std::equal(dpi.begin(), dpi.begin() + count, other.dpi.begin()) &&
        std::equal(colors.begin(), colors.begin() + count, other.colors.begin());
}

Settings rebaseChanges(const Settings& base, const Settings& draft, const Settings& current,
                       const StageSources& sources, bool followActiveStage) {
    Settings next = draft;
    const auto adopt = [&](auto field) {
        if (draft.*field == base.*field) next.*field = current.*field;
    };
    for (auto field : {&Settings::pollingIndex, &Settings::lodMm, &Settings::debounceMs,
                       &Settings::lightsUnits, &Settings::peakUnits, &Settings::ledMode,
                       &Settings::ledSpeed, &Settings::ledBrightness, &Settings::dpiEffect,
                       &Settings::dongleLedMode}) adopt(field);
    for (auto field : {&Settings::motionSync, &Settings::angleSnap, &Settings::rippleControl,
                       &Settings::highPerformance, &Settings::ledOffWhenMoving, &Settings::peakEnabled,
                       &Settings::longRangeMode})
        adopt(field);
    adopt(&Settings::ledColor);
    next.dongleLedColors = current.dongleLedColors;
    next.longRangeSupported = current.longRangeSupported;
    next.dongleLedSupported = current.dongleLedSupported;
    for (int i = 0; i < buttonCount; ++i)
        if (draft.buttons[i] == base.buttons[i]) next.buttons[i] = current.buttons[i];
    for (int i = 0; i < macroSlots; ++i)
        if (draft.macros[i] == base.macros[i]) next.macros[i] = current.macros[i];

    bool editedStages = draft.count != base.count || draft.active != base.active;
    for (int i = 0; i < draft.count; ++i)
        editedStages |= sources[i] != i || draft.dpi[i] != base.dpi[i] || draft.colors[i] != base.colors[i];
    if (!editedStages) {
        next.count = current.count;
        next.active = current.active;
        next.dpi = current.dpi;
        next.colors = current.colors;
        return next;
    }

    for (int i = 0; i < draft.count; ++i) {
        const int from = sources[i];
        if (from < 0) continue;
        if (draft.dpi[i] == base.dpi[from]) next.dpi[i] = current.dpi[from];
        if (draft.colors[i] == base.colors[from]) next.colors[i] = current.colors[from];
    }
    if (followActiveStage) next.active = retainedStage(sources, draft.count, current.active, next.active);
    return next;
}

Settings decode(const Image& image) {
    Settings out{};
    out.pollingIndex = 3;
    const int code = pair(image, polling, -1, 0, 255);
    for (int i = 0; i < static_cast<int>(std::size(pollingCodes)); ++i)
        if (pollingCodes[i] == code) out.pollingIndex = i;
    out.count = pair(image, stageCount, maxEnabledStages, 1, slots);
    out.active = pair(image, activeStage, std::min(2, out.count - 1), 0, out.count - 1);
    out.lodMm = pair(image, lod, 1, 1, 2);
    out.debounceMs = pair(image, debounce, 8, 0, maxDebounce);
    out.lightsUnits = pair(image, lightsDormancy, 6, 1, 255);
    out.peakUnits = pair(image, peakTimer, 6, 1, 255);
    out.motionSync = flag(image, motion, true);
    out.angleSnap = flag(image, angle);
    out.rippleControl = flag(image, ripple);
    out.ledOffWhenMoving = flag(image, ledOffMoving);
    out.peakEnabled = flag(image, peakEnable);
    out.highPerformance = pair(image, sensor, 0, 0, 1) != 0;
    const Byte* bar = image.data() + ledBarAddr;
    const bool validBar = checksum(bar, 7) == 0;
    out.ledMode = validBar && bar[0] < ledModeCount && pair(image, ledEnableAddr, 0, 0, 1) ? bar[0] : 0;
    out.ledColor = validBar ? RGB(bar[1], bar[2], bar[3]) : RGB(255, 255, 255);
    out.ledSpeed = validBar && bar[4] <= 9 ? bar[4] + 1 : 1;
    out.ledBrightness = validBar && bar[5] <= 9 ? bar[5] + 1 : 1;
    out.dpiEffect = pair(image, dpiEnableAddr, 0, 0, 1) ? pair(image, dpiEffectAddr, 0, 0, 2) : 0;
    for (int i = 0; i < slots; ++i) {
        const Byte* dpi = image.data() + dpiTable + 4 * i;
        const int value = dpiValue(dpi);
        out.dpi[i] = value ? value : 800;
        const Byte* color = image.data() + colorTable + 4 * i;
        const COLORREF rgb = RGB(color[0], color[1], color[2]);
        out.colors[i] = checksum(color, 4) == 0 ? rgb : fallbackColors[i];
    }
    for (int i = 0; i < buttonCount; ++i) {
        const Byte* rec = image.data() + buttonTable + 4 * i;
        if (checksum(rec, 4) == 0) out.buttons[i] = {rec[0], rec[1], rec[2]};
        else out.buttons[i] = defaultButtonBinding(i);
    }
    return out;
}

Image demoImage() {
    Image image{};
    constexpr int addresses[] = {polling, stageCount, activeStage, lod,
                                 dpiEffectAddr, dpiEnableAddr, ledEnableAddr, ledOffMoving,
                                 debounce, motion, lightsDormancy, angle, ripple, peakEnable, peakTimer, sensor};
    constexpr int values[] = {0x01, 4, 1, 1, 1, 1, 0, 0, 8, 1, 6, 0, 0, 1, 6, 1};
    constexpr int dpi[] = {400, 800, 1600, 3200, 6400, 12000, 20000, 26000};
    for (size_t i = 0; i < std::size(values); ++i) {
        const auto bytes = encodePair(values[i]);
        std::copy(bytes.begin(), bytes.end(), image.begin() + addresses[i]);
    }
    constexpr Byte defaultBar[] = {1, 0xFF, 0x50, 0, 6, 9, 0xF6};
    std::copy(std::begin(defaultBar), std::end(defaultBar), image.begin() + ledBarAddr);
    for (int i = 0; i < slots; ++i) {
        const auto bytes = encodeDpi(dpi[i]);
        std::copy(bytes.begin(), bytes.end(), image.begin() + dpiTable + i * 4);
        Byte* color = image.data() + colorTable + i * 4;
        color[0] = GetRValue(fallbackColors[i]);
        color[1] = GetGValue(fallbackColors[i]);
        color[2] = GetBValue(fallbackColors[i]);
        color[3] = checksum(color, 3);
    }
    for (int i = 0; i < buttonCount; ++i) {
        const auto b = defaultButtonBinding(i);
        Byte* rec = image.data() + buttonTable + 4 * i;
        rec[0] = b.type;
        rec[1] = b.param1;
        rec[2] = b.param2;
        rec[3] = checksum(rec, 3);
    }
    return image;
}

Device::Device(bool demo, bool readOnly) : demo_(demo), readOnly_(readOnly), simulated_(demoImage()) {
    std::array<Byte, macroStride> emptyBuf{};
    encodeMacroSlot(MacroSlot{}, emptyBuf);
    for (int i = 0; i < macroSlots; ++i)
        std::copy(emptyBuf.begin(), emptyBuf.end(), simulatedMacros_.begin() + i * macroStride);
}

bool Device::fail(const wchar_t* message, DWORD code) {
    if (!error_[0]) {
        if (code) text::write(error_, message, L" (код ", code, L")");
        else text::write(error_, message);
    }
    return false;
}

int diagnose() {
    auto* list=hid_enumerate(vendor, product);
    int rc=20;
    std::set<std::string> paths;
    std::cout<<"Phantom Nordic 0.2.1 | USB 3554:f5c4 | uid="<<getuid()<<"\n";
    for(auto* p=list;p;p=p->next) {
        if(!p->path || p->usage_page!=usagePage || p->usage!=usage) continue;
        if(!paths.emplace(p->path).second) continue;
        std::cout<<p->path<<" | FF02:0002 | interface="<<p->interface_number<<"\n";
        // Only check open permissions. Never send reports during diagnostics.
        int fd=open(p->path,O_RDWR|O_NONBLOCK|O_CLOEXEC);
        if(fd<0) {
            int code=errno;
            std::cout<<"open: errno="<<code<<" ("<<std::strerror(code)<<")\n";
            continue;
        }
        close(fd);
        std::cout<<"open: OK\n";
        auto* h=hid_open_path(p->path);
        if(h){hid_close(h);std::cout<<"HIDAPI: OK\n";rc=0;}
        else std::cout<<"HIDAPI: failed\n";
    }
    hid_free_enumeration(list);
    if(paths.empty()) std::cout<<"No matching HID interface\n";
    if(paths.size()>1){std::cout<<"Multiple receivers\n";return 20;}
    return rc;
}

bool Device::connect() {
    auto* list=hid_enumerate(vendor,product);
    std::set<std::string> candidates;
    for(auto* p=list;p;p=p->next)
        if(p->path && p->usage_page==usagePage && p->usage==usage)
            candidates.emplace(p->path);
    hid_free_enumeration(list);
    if(candidates.empty()) return fail(L"Ресивер 3554:f5c4 не найден. Проверьте подключение и права доступа к hidraw.");
    if(candidates.size()!=1) return fail(L"Оставьте подключённым только один ресивер.");
    hid_=hid_open_path(candidates.begin()->c_str());
    if(!hid_) {
        auto path=candidates.begin()->c_str();
        std::wstring node(path,path+std::strlen(path));
        const wchar_t* detail=hid_error(nullptr);
        text::write(error_,L"Не удалось открыть ",node.c_str(),L". ",
                    detail?detail:L"",L" Запустите phantom-nordic --diagnose");
        return false;
    }
    inputSize_=outputSize_=Packet{}.size();
    return true;
}

bool Device::transfer(bool sending,Byte* data,DWORD length,DWORD timeout,DWORD& done) {
    int n=sending?hid_write(hid_,data,length):hid_read_timeout(hid_,data,length,timeout);
    if(n<0) return fail(L"Ошибка обмена с ресивером.");
    done=n;
    return true;
}

bool Device::exchange(Byte command, int address, Byte* data, int length) {
    const bool memory = command == readCommand || command == writeCommand;
    const bool dongleSet = command == setDongleLedCommand || command == setLongRangeCommand;
    const bool dongleGet = command == getDongleLedCommand || command == getLongRangeCommand;
    const bool reset = command == factoryResetCommand;
    const bool mutates = command == writeCommand || reset || dongleSet;
    if ((!memory && !reset && !dongleSet && !dongleGet && command != statusCommand && command != batteryCommand) ||
        (memory && (!validRawRange(address, length) || length < 1 || length > flashPayloadSize || !data)) ||
        (dongleSet && (address != 0 || length != flashPayloadSize || !data)) ||
        ((!memory && !dongleSet) && (address != 0 || length != 0)))
        return fail(L"Команда HID отклонена");
    if (readOnly_ && mutates) return fail(L"Запись EEPROM запрещена");

    if (demo_) {
        if (demoFailedCommand_ == command) return fail(L"Ошибка ответа HID");
        if (command == statusCommand) data[0] = demoStatus_;
        if (command == batteryCommand) { data[0] = demoBattery_; data[1] = demoCharging_; }
        if (command == getLongRangeCommand) {
            std::fill_n(data, 10, Byte{0});
            data[0] = demoLongRange_ ? 1 : 0;
        }
        if (command == setLongRangeCommand) {
            writeStarted_ = true;
            demoLongRange_ = data[0] != 0;
            ++demoWrites_;
        }
        if (command == getDongleLedCommand) {
            data[0] = demoDongleLedMode_;
            std::copy(demoDongleLedColors_.begin(), demoDongleLedColors_.end(), data + 1);
        }
        if (command == setDongleLedCommand) {
            writeStarted_ = true;
            demoDongleLedMode_ = data[0];
            std::copy_n(data + 1, 9, demoDongleLedColors_.begin());
            ++demoWrites_;
        }
        if (command == readCommand) {
            if (validRange(address, length)) {
                std::copy_n(simulated_.data() + address, length, data);
            } else if (address >= macroBaseAddr && address + length <= macroBaseAddr + macroSlots * macroStride) {
                std::copy_n(simulatedMacros_.data() + (address - macroBaseAddr), length, data);
            } else {
                std::fill_n(data, length, Byte{0});
            }
        }
        if (command == writeCommand) {
            if (address == demoFailedAddress_) return fail(L"Ошибка ответа HID");
            writeStarted_ = true;
            if (validRange(address, length)) {
                Image next = simulated_;
                std::copy_n(data, length, next.data() + address);
                if (address < activeStage + 2 && address + length > stageCount) {
                    const int count = pair(next, stageCount, 0, 1, slots);
                    if (!count || pair(next, activeStage, -1, 0, count - 1) < 0)
                        return fail(L"Активная ступень DPI за пределами списка");
                }
                simulated_ = next;
            } else if (address >= macroBaseAddr && address + length <= macroBaseAddr + macroSlots * macroStride) {
                std::copy_n(data, length, simulatedMacros_.data() + (address - macroBaseAddr));
            }
            ++demoWrites_;
        }
        return true;
    }

    std::array<Byte, maxReportSize> output{};
    const Packet packet = makePacket(command, address, data, length);
    std::copy(packet.begin(), packet.end(), output.begin());

    // A lost acknowledgement may follow a completed reset. Never resend it automatically.
    const int attempts = reset ? 1 : 3;
    for (int retry = 0; retry < attempts; ++retry) {
        if (retry > 0) Sleep(45);
        std::array<Byte,maxReportSize> stale{};
        for(int i=0;i<48 && hid_read_timeout(hid_,stale.data(),stale.size(),0)>0;++i) {}
        DWORD done{};
        if (mutates) writeStarted_ = true;
        if (!transfer(true, output.data(), outputSize_, 500, done)) return false;
        if (done != outputSize_) {
            if (retry + 1 == attempts) return fail(L"Отправлен неполный HID-отчёт");
            continue;
        }

        std::array<Byte, maxReportSize> input{};
        const DWORD timeout = reset ? factoryResetAckMs : (retry == 0 ? 700 : 1200);
        const ULONGLONG deadline = GetTickCount64() + timeout;
        for (int attempt = 0; attempt < 48; ++attempt) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) break;
            if (!transfer(false, input.data(), inputSize_, static_cast<DWORD>(deadline - now), done))
                return false;
            if (done >= packet.size() && matchesReply(packet, input.data())) {
                if (command == readCommand) std::copy_n(input.data() + 6, length, data);
                else if (dongleGet) std::copy_n(input.data() + 6, flashPayloadSize, data);
                else if (!memory && !reset && !dongleSet) std::copy_n(input.data() + 6, 2, data);
                return true;
            }
        }
    }
    wchar_t message[100]{};
    text::write(message, L"Нет корректного ответа HID (команда 0x", text::HexByte{command},
                L", адрес 0x", text::HexByte{static_cast<Byte>(address >> 8)},
                text::HexByte{static_cast<Byte>(address)}, L")");
    return fail(message);
}

bool Device::read(int address, Byte* data, int length) {
    if (!validRange(address, length)) return fail(L"Адрес чтения EEPROM вне диапазона");
    for (int i = 0; i < length; i += chunkSize)
        if (!exchange(readCommand, address + i, data + i, std::min(chunkSize, length - i)))
            return false;
    return true;
}

bool Device::readRaw(int address, Byte* data, int length) {
    if (!validRawRange(address, length)) return fail(L"Адрес чтения памяти вне диапазона");
    for (int i = 0; i < length; i += flashPayloadSize)
        if (!exchange(readCommand, address + i, data + i, std::min(flashPayloadSize, length - i)))
            return false;
    return true;
}

bool Device::writeVerified(int address, const Byte* data, int length) {
    if (!validRange(address, length)) return fail(L"Адрес записи EEPROM вне диапазона");
    for (int i = 0; i < length; i += chunkSize) {
        std::array<Byte, chunkSize> piece{}, readback{};
        const int count = std::min(chunkSize, length - i);
        std::copy_n(data + i, count, piece.data());
        if (!exchange(writeCommand, address + i, piece.data(), count)) return false;
        // Give 4K dongle / PAW3395 MCU a brief settle window when changing polling rate or sensor mode.
        const int start = address + i;
        if (!demo_ && (start == polling || (start <= sensor && sensor < start + count))) Sleep(60);
        if (!read(address + i, readback.data(), count)) return false;
        if (piece != readback) {
            wchar_t message[100]{};
            text::write(message, L"Запись EEPROM не подтверждена по адресу 0x",
                        text::HexByte{static_cast<Byte>(address + i)});
            return fail(message);
        }
        if (hasCache_) std::copy_n(piece.data(), count, cached_.data() + address + i);
    }
    return true;
}

bool Device::writeRawVerified(int address, const Byte* data, int length) {
    if (!validRawRange(address, length) || length > macroStride)
        return fail(L"Адрес записи памяти вне диапазона");
    // The Ardor driver queues an entire macro record in 10-byte reports before reading.
    for (int i = 0; i < length; i += flashPayloadSize) {
        std::array<Byte, flashPayloadSize> piece{};
        const int count = std::min(flashPayloadSize, length - i);
        std::copy_n(data + i, count, piece.data());
        if (!exchange(writeCommand, address + i, piece.data(), count)) return false;
    }

    std::array<Byte, macroStride> readback{};
    int mismatch = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!demo_) Sleep(macroSettleMs);
        error_[0] = L'\0';
        if (readRaw(address, readback.data(), length)) {
            const auto first = std::mismatch(data, data + length, readback.data()).first;
            if (first == data + length) return true;
            mismatch = static_cast<int>(first - data);
        }
    }
    if (error_[0]) return false;
    wchar_t message[100]{};
    text::write(message, L"Запись макроса не подтверждена по адресу 0x",
                text::HexByte{static_cast<Byte>((address + mismatch) >> 8)},
                text::HexByte{static_cast<Byte>(address + mismatch)});
    return fail(message);
}

void Device::readExtraState() {
    Byte buf[flashPayloadSize]{};
    cachedLongRangeSupported_ = exchange(getLongRangeCommand, 0, buf, 0);
    if (cachedLongRangeSupported_) {
        cachedLongRange_ = buf[0] != 0;
    } else {
        error_[0] = L'\0';
    }
    cachedDongleLedSupported_ = exchange(getDongleLedCommand, 0, buf, 0);
    if (cachedDongleLedSupported_) {
        cachedDongleLedMode_ = buf[0];
        std::copy_n(buf + 1, 9, cachedDongleLedColors_.begin());
    } else {
        error_[0] = L'\0';
    }

    hasExtraCache_ = true;
}

bool Device::readSlot(int index, MacroSlot& slot) {
    constexpr int firstRead = 4 * flashPayloadSize;
    std::array<Byte, macroStride> raw{};
    const int base = macroBaseAddr + index * macroStride;
    if (!readRaw(base, raw.data(), firstRead)) return false;
    const int count = raw[macroCountOffset];
    if (count >= 2 && count <= maxMacroEvents &&
        !readRaw(base + firstRead, raw.data() + firstRead, macroRecordSize(count) - firstRead)) return false;
    return decodeMacroSlot(raw.data(), slot) || fail(L"Повреждён макрос. Повторите чтение.");
}

bool Device::loadMacroBank() {
    // Publish only a complete snapshot. A failed read never frees a slot.
    decltype(cachedMacros_) bank{};
    macrosReady_ = false;
    for (int i = 0; i < macroSlots; ++i)
        if (!readSlot(i, bank[i])) return false;
    cachedMacros_ = bank;
    macrosReady_ = true;
    return true;
}

bool Device::writePair(int address, int value) {
    const auto bytes = encodePair(value);
    return writeVerified(address, bytes.data(), static_cast<int>(bytes.size()));
}

bool Device::restoreImage(const Image& current, const Image& backup) {
    const auto writeChanged = [&](int address, int size) {
        const Byte* first = backup.data() + address;
        return std::equal(first, first + size, current.data() + address) ||
            writeVerified(address, first, size);
    };
    int start = activeStage + 2;
    for (const int end : {dpiTable, colorTable, dpiEffectAddr, ledBarAddr, ledEnableAddr,
                          debounce, 0xBF, static_cast<int>(backup.size())}) {
        for (int address = start; address < end; address += chunkSize) {
            if (!writeChanged(address, std::min(chunkSize, end - address))) return false;
        }
        start = end;
    }
    const int oldCount = pair(current, stageCount, 0, 1, slots);
    bool selectionSaved{};
    if (oldCount == 0 || pair(current, activeStage, -1, 0, oldCount - 1) < 0)
        selectionSaved = writeChanged(stageCount, 4);
    else if (backup[stageCount] > oldCount)
        selectionSaved = writeChanged(stageCount, 2) && writeChanged(activeStage, 2);
    else
        selectionSaved = writeChanged(activeStage, 2) && writeChanged(stageCount, 2);
    return selectionSaved && writeChanged(polling, 2);
}

bool Device::applyBatch(const Job& job) {
    const Settings& draft = job.targetSettings;
    if (draft.count < 1 || draft.count > slots ||
        (draft.count > maxEnabledStages && draft.count > job.baseSettings.count) ||
        draft.active < 0 || draft.active >= draft.count ||
        draft.pollingIndex < 0 || draft.pollingIndex >= static_cast<int>(std::size(pollingCodes)) ||
        !allowedValue(lod, draft.lodMm) || !allowedValue(debounce, draft.debounceMs) ||
        !allowedValue(lightsDormancy, draft.lightsUnits) || !allowedValue(peakTimer, draft.peakUnits) ||
        draft.ledMode < 0 || draft.ledMode >= ledModeCount ||
        draft.ledSpeed < 1 || draft.ledSpeed > 10 || draft.ledBrightness < 1 ||
        draft.ledBrightness > 10 || draft.dpiEffect < 0 || draft.dpiEffect > 2)
        return fail(L"Недопустимый набор настроек");
    for (int i = 0; i < draft.count; ++i) {
        if (job.stageSources[i] < -1 || job.stageSources[i] >= slots || snapDpi(draft.dpi[i]) != draft.dpi[i])
            return fail(L"Недопустимая ступень DPI");
    }

    if (!read(0, cached_.data(), static_cast<int>(cached_.size()))) return false;
    if (!validLiveHeader(cached_)) return fail(L"Некорректное состояние ступеней DPI или частоты опроса");
    hasCache_ = true;
    if (!hasExtraCache_) readExtraState();
    Settings current = decode(cached_);
    current.longRangeMode = cachedLongRange_;
    current.dongleLedMode = cachedDongleLedMode_;
    current.dongleLedColors = cachedDongleLedColors_;
    current.longRangeSupported = cachedLongRangeSupported_;
    current.dongleLedSupported = cachedDongleLedSupported_;
    current.macros = cachedMacros_;
    // Recheck touched records before the first write, including both sides of a swap.
    for (int i = 0; i < macroSlots; ++i) {
        if (draft.macros[i] == job.baseSettings.macros[i]) continue;
        MacroSlot actual{};
        if (!readSlot(i, actual)) return false;
        if (actual != job.baseSettings.macros[i] && actual != draft.macros[i])
            return fail(L"Макрос изменён на устройстве. Обновите данные и проверьте изменения.");
        current.macros[i] = actual;
    }
    for (int i = 0; i < buttonCount; ++i) {
        const auto& binding = draft.buttons[i];
        if (binding == job.baseSettings.buttons[i]) continue;
        if (binding.type == keyTypeMacro) {
            if (binding.param1 >= macroSlots || !draft.macros[binding.param1].present)
                return fail(L"Макрос для этой кнопки не найден.");
            if (draft.macros[binding.param1] == job.baseSettings.macros[binding.param1]) {
                MacroSlot actual{};
                if (!readSlot(binding.param1, actual) || actual != draft.macros[binding.param1])
                    return fail(L"Макрос изменён. Обновите данные перед назначением кнопки.");
            }
        }
        if (current.buttons[i] != job.baseSettings.buttons[i] && current.buttons[i] != draft.buttons[i])
            return fail(L"Назначение кнопки изменилось. Обновите данные.");
    }
    cachedMacros_ = current.macros;
    const Settings next = rebaseChanges(job.baseSettings, draft, current, job.stageSources, job.followActiveStage);
    if (next == current) return true;
    if (next.longRangeMode != current.longRangeMode && !current.longRangeSupported)
        return fail(L"Увеличенная дальность связи недоступна");
    const bool ledChanged = next.dongleLedMode != current.dongleLedMode;
    if (ledChanged &&
        (!current.dongleLedSupported || next.dongleLedMode < dongleLedConnHz ||
         next.dongleLedMode > dongleLedLowOnly))
        return fail(L"Недопустимый режим индикатора ресивера");
    for (int i = 0; i < macroSlots; ++i) {
        const auto& slot = next.macros[i];
        if (slot != current.macros[i] && slot.present &&
            (slot.count < 0 || slot.count == 1 || slot.count > maxMacroEvents))
            return fail(L"Для макроса нужно не менее двух шагов");
    }
    const bool sensorChanged = next.highPerformance != current.highPerformance;
    const bool currentCorded = cordedMode(current.pollingIndex);
    if (sensorChanged && currentCorded && cordedMode(next.pollingIndex))
        return fail(L"Режимы LP и HP доступны при частоте до 1000 Гц");

    Image target = cached_;
    const auto setPair = [&](int address, int value) {
        const auto bytes = encodePair(value);
        std::copy(bytes.begin(), bytes.end(), target.begin() + address);
    };
    const auto setChangedPair = [&](int address, int oldValue, int value) {
        if (oldValue != value) setPair(address, value);
    };
    setChangedPair(polling, pollingCodes[current.pollingIndex], pollingCodes[next.pollingIndex]);
    setChangedPair(stageCount, current.count, next.count);
    setChangedPair(activeStage, current.active, next.active);
    setChangedPair(lod, current.lodMm, next.lodMm);
    setChangedPair(debounce, current.debounceMs, next.debounceMs);
    setChangedPair(lightsDormancy, current.lightsUnits, next.lightsUnits);
    setChangedPair(peakTimer, current.peakUnits, next.peakUnits);
    setChangedPair(motion, current.motionSync, next.motionSync);
    setChangedPair(angle, current.angleSnap, next.angleSnap);
    setChangedPair(ripple, current.rippleControl, next.rippleControl);
    setChangedPair(sensor, current.highPerformance, next.highPerformance);
    setChangedPair(ledOffMoving, current.ledOffWhenMoving, next.ledOffWhenMoving);
    setChangedPair(peakEnable, current.peakEnabled, next.peakEnabled);
    if (next.dpiEffect != current.dpiEffect) {
        if (next.dpiEffect) setPair(dpiEffectAddr, next.dpiEffect);
        setPair(dpiEnableAddr, next.dpiEffect != 0);
    }
    if (next.ledMode != current.ledMode || next.ledColor != current.ledColor ||
        next.ledSpeed != current.ledSpeed || next.ledBrightness != current.ledBrightness) {
        auto* bar = target.data() + ledBarAddr;
        const bool rebuild = checksum(bar, 7) != 0;
        if (rebuild || next.ledMode != current.ledMode) bar[0] = static_cast<Byte>(next.ledMode);
        if (rebuild || next.ledColor != current.ledColor) {
            bar[1] = GetRValue(next.ledColor);
            bar[2] = GetGValue(next.ledColor);
            bar[3] = GetBValue(next.ledColor);
        }
        if (rebuild || next.ledSpeed != current.ledSpeed) bar[4] = static_cast<Byte>(next.ledSpeed - 1);
        if (rebuild || next.ledBrightness != current.ledBrightness)
            bar[5] = static_cast<Byte>(next.ledBrightness - 1);
        bar[6] = checksum(bar, 6);
        if (next.ledMode != current.ledMode) setPair(ledEnableAddr, next.ledMode != 0);
    }

    for (int i = 0; i < next.count; ++i) {
        const int from = job.stageSources[i];
        auto* dpi = target.data() + dpiTable + 4 * i;
        auto* color = target.data() + colorTable + 4 * i;
        const bool moved = from != i && i < draft.count;
        if (moved || next.dpi[i] != current.dpi[i] || i >= current.count) {
            const auto* source = from < 0 ? nullptr : cached_.data() + dpiTable + 4 * from;
            if (source && dpiValue(source) == next.dpi[i]) std::copy_n(source, 4, dpi);
            else {
                const auto bytes = encodeDpi(next.dpi[i]);
                std::copy(bytes.begin(), bytes.end(), dpi);
            }
        }
        if (moved || next.colors[i] != current.colors[i] || i >= current.count) {
            const auto* source = from < 0 ? nullptr : cached_.data() + colorTable + 4 * from;
            if (source && current.colors[from] == next.colors[i] && checksum(source, 4) == 0)
                std::copy_n(source, 4, color);
            else {
                color[0] = GetRValue(next.colors[i]);
                color[1] = GetGValue(next.colors[i]);
                color[2] = GetBValue(next.colors[i]);
                color[3] = checksum(color, 3);
            }
        }
    }

    for (int i = 0; i < buttonCount; ++i) {
        if (next.buttons[i] != current.buttons[i]) {
            const auto record = encodeButton(next.buttons[i]);
            std::copy(record.begin(), record.end(), target.data() + buttonTable + 4 * i);
        }
    }

    const auto writeChanged = [&](int address, int size) {
        const Byte* first = target.data() + address;
        return std::equal(first, first + size, cached_.data() + address) || writeVerified(address, first, size);
    };
    for (int i = 0; i < next.count; ++i)
        if (!writeChanged(dpiTable + 4 * i, 4) || !writeChanged(colorTable + 4 * i, 4)) return false;
    const auto writeMacros = [&](bool present) {
        for (int i = 0; i < macroSlots; ++i) {
            if (next.macros[i].present != present || next.macros[i] == current.macros[i]) continue;
            std::array<Byte, macroStride> encoded{};
            const int writeLen = encodeMacroSlot(next.macros[i], encoded);
            if (!writeRawVerified(macroBaseAddr + i * macroStride, encoded.data(), writeLen)) return false;
            cachedMacros_[i] = next.macros[i];
        }
        return true;
    };
    if (!writeMacros(true)) return false;
    for (int i = 0; i < buttonCount; ++i)
        if (!writeChanged(buttonTable + 4 * i, 4)) return false;
    if (!writeMacros(false)) return false;
    if (next.longRangeMode != current.longRangeMode) {
        Byte payload[flashPayloadSize]{};
        payload[0] = next.longRangeMode ? 1 : 0;
        if (!exchange(setLongRangeCommand, 0, payload, flashPayloadSize)) return false;
        Byte confirm[flashPayloadSize]{};
        if (!exchange(getLongRangeCommand, 0, confirm, 0) || confirm[0] != payload[0])
            return fail(L"Ресивер не подтвердил изменение режима.");
        cachedLongRange_ = next.longRangeMode;
    }
    if (ledChanged) {
        Byte payload[flashPayloadSize]{};
        payload[0] = static_cast<Byte>(next.dongleLedMode);
        std::copy(cachedDongleLedColors_.begin(), cachedDongleLedColors_.end(), payload + 1);
        if (!exchange(setDongleLedCommand, 0, payload, flashPayloadSize)) return false;
        Byte confirm[flashPayloadSize]{};
        if (!exchange(getDongleLedCommand, 0, confirm, 0) ||
            !std::equal(std::begin(payload), std::end(payload), confirm))
            return fail(L"Ресивер не подтвердил изменение режима.");
        cachedDongleLedMode_ = next.dongleLedMode;
    }
    if (next.count < current.count) {
        // The physical DPI button can change the index while the stage records are being written.
        if (!read(activeStage, cached_.data() + activeStage, 2)) return false;
        const int active = pair(cached_, activeStage, -1, 0, current.count - 1);
        if (active < 0) return fail(L"Некорректная активная ступень DPI");
        if (job.followActiveStage)
            setPair(activeStage, retainedStage(job.stageSources, next.count, active, next.active));
    }
    if (next.count > current.count && !writeChanged(stageCount, 2)) return false;
    if (!writeChanged(activeStage, 2) ||
        (next.count <= current.count && !writeChanged(stageCount, 2))) return false;
    if (!writeChanged(ledBarAddr, 7)) return false;
    for (int address : {lod, debounce, lightsDormancy, peakTimer, motion, angle, ripple, ledOffMoving,
                        peakEnable, dpiEffectAddr, dpiEnableAddr, ledEnableAddr})
        if (!writeChanged(address, 2)) return false;
    // Leave corded mode before changing LP/HP. Enter it only after the sensor block is verified.
    if (currentCorded && sensorChanged)
        return writeChanged(polling, 2) && writeChanged(sensor, 2);
    return writeChanged(sensor, 2) && writeChanged(polling, 2);
}

void Device::run(Job& job) {
    error_[0] = L'\0';
    writeStarted_ = false;
    job.online = job.charging = job.hasImage = job.successful = job.possiblyChanged = false;
    job.statusChecked = job.statusKnown = job.fullImage = false;
    job.hasSettings = job.macrosReady = false;
    job.percent = -1;
    job.error[0] = L'\0';
    if (readOnly_ && (job.operation == Operation::factoryReset || job.operation == Operation::applyBatch)) {
        fail(L"Запись EEPROM запрещена в режиме только чтения");
        text::write(job.error, error_);
        return;
    }
    const int imageSize = static_cast<int>(job.image.size());
    Image backup{};
    if (job.operation == Operation::restore) {
        if (!loadBackup(job.path, backup)) {
            text::write(job.error, L"Не удалось прочитать резервную копию. Требуется файл на 192 байта.");
            return;
        }
        if (const int button = invalidButton(backup)) {
            text::write(job.error, L"Повреждена запись кнопки № ", button, L". Импорт отменён.");
            return;
        }
        if (!validBackup(backup)) {
            text::write(job.error, L"Некорректная структура или контрольная сумма резервной копии EEPROM.");
            return;
        }
    }

    const auto process = [&]() {
        job.statusChecked = true;
        if (!demo_ && !connect()) return false;
        Byte state[2]{};
        if (!exchange(statusCommand, 0, state, 0)) return false;
        job.statusKnown = true;
        job.online = isOnline(state[0]);
        if (!job.online)
            return job.operation == Operation::refresh || job.operation == Operation::battery ||
                fail(L"Разбудите мышь и повторите операцию");

        const bool pollTelemetry = job.operation == Operation::battery || job.operation == Operation::refresh;
        if (pollTelemetry) {
            if (exchange(batteryCommand, 0, state, 0)) {
                job.percent = batteryPercent(state[0]);
                job.charging = state[1] != 0;
            } else {
                // Battery reports are optional. Keep the EEPROM result and its diagnostics independent.
                error_[0] = L'\0';
            }
        }

        bool needFullRead = true;
        switch (job.operation) {
        case Operation::battery:
            needFullRead = job.forceFullRead || !hasCache_;
            break;
        case Operation::setting:
            if (!allowedValue(job.address, job.value) && job.address != activeStage)
                return fail(L"Недопустимое значение настройки");
            if (job.address == activeStage) {
                std::array<Byte, 2> count{};
                if (!read(stageCount, count.data(), static_cast<int>(count.size()))) return false;
                if (checksum(count.data(), count.size()) != 0 || count[0] < 1 ||
                    count[0] > slots || job.value < 0 || job.value >= count[0])
                    return fail(L"Выбранная ступень DPI недоступна");
            }
            if (job.address == sensor) {
                std::array<Byte, 2> rate{};
                if (!read(polling, rate.data(), static_cast<int>(rate.size()))) return false;
                if (checksum(rate.data(), rate.size()) != 0 || !allowedValue(polling, rate[0]) ||
                    rate[0] >= pollingCodes[firstCordedRate])
                    return fail(L"Режимы LP и HP доступны при частоте до 1000 Гц");
            }
            if (!writePair(job.address, job.value)) return false;
            needFullRead = !hasCache_;
            break;
        case Operation::restore:
            if (!read(0, job.image.data(), imageSize)) return false;
            for (const auto& binding : decode(backup).buttons) {
                if (binding.type != keyTypeMacro) continue;
                MacroSlot slot{};
                if (!readSlot(binding.param1, slot) || !slot.present)
                    return fail(L"Макрос из резервной копии отсутствует или не читается. Импорт отменён.");
            }
            if (!restoreImage(job.image, backup)) return false;
            needFullRead = true;
            break;
        case Operation::applyBatch:
            if (!applyBatch(job)) return false;
            needFullRead = false;
            break;
        case Operation::factoryReset:
            hasCache_ = false;
            if (demo_) {
                simulated_ = demoImage();
                job.image = simulated_;
                job.hasImage = job.fullImage = true;
                return true;
            }
            if (!exchange(factoryResetCommand, 0, nullptr, 0)) return false;
            Sleep(factoryResetSettleMs);
            break;
        default:
            needFullRead = true;
            break;
        }

        Image next = cached_;
        if (!needFullRead) {
            if (!read(polling, next.data(), liveHeaderSize)) return false;
            // A changed stage count can also mean the DPI and color tables have changed.
            if (job.operation == Operation::battery &&
                (!validLiveHeader(next) || next[stageCount] != cached_[stageCount])) needFullRead = true;
        }
        if (needFullRead && !read(0, next.data(), imageSize)) return false;
        if (!validLiveHeader(next)) return fail(L"Некорректное состояние ступеней DPI или частоты опроса");
        cached_ = next;
        hasCache_ = true;
        if ((needFullRead && job.operation != Operation::battery) || !hasExtraCache_) readExtraState();
        job.fullImage = needFullRead;
        job.image = cached_;
        job.hasImage = true;
        job.settings = decode(cached_);
        job.settings.longRangeMode = cachedLongRange_;
        job.settings.dongleLedMode = cachedDongleLedMode_;
        job.settings.dongleLedColors = cachedDongleLedColors_;
        job.settings.longRangeSupported = cachedLongRangeSupported_;
        job.settings.dongleLedSupported = cachedDongleLedSupported_;
        if (job.operation == Operation::refresh || job.operation == Operation::restore ||
            job.operation == Operation::factoryReset || job.forceFullRead) macrosReady_ = false;
        if (job.loadMacros && !macrosReady_) loadMacroBank();
        job.macrosReady = macrosReady_;
        job.settings.macros = cachedMacros_;
        job.hasSettings = true;
        if (job.operation == Operation::restore && job.image != backup)
            return fail(L"Резервная копия не совпала с прочитанным EEPROM");
        if (job.operation == Operation::backup && !saveBackup(job.path, job.image))
            return fail(L"Не удалось сохранить файл резервной копии");
        return true;
    };

    job.successful = process();
    job.possiblyChanged = !job.successful && writeStarted_;
    if (!job.successful || !job.online) { hasCache_ = false; hasExtraCache_ = false; macrosReady_ = false; }
    if(hid_){hid_close(hid_);hid_=nullptr;}
    if (!job.successful) text::write(job.error, error_);
}

int selfTest() {
    {
        Device test(true);
        test.demoDongleLedColors_ = {1,2,3,4,5,6,7,8,9};
        Job read{Operation::refresh};
        test.run(read);
        if (!read.successful) return 170;
        const auto originalBytes = read.settings.dongleLedColors;
        Job edit{Operation::applyBatch};
        edit.targetSettings = edit.baseSettings = read.settings;
        edit.targetSettings.dongleLedColors.fill(0);
        test.run(edit);
        if (!edit.successful || test.demoWrites_ != 0) return 172;
        edit.targetSettings.buttons[3]=defaultButtonBinding(4);
        edit.targetSettings.dongleLedMode=dongleLedLowOnly;
        test.run(edit);
        test.run(read);
        if (!edit.successful || !read.successful ||
            read.settings.dongleLedColors != originalBytes ||
            read.settings.dongleLedMode != dongleLedLowOnly ||
            read.settings.buttons != edit.targetSettings.buttons) return 171;
    }
    {
        Device test(true);
        Job read{Operation::refresh};
        read.loadMacros = false;
        test.run(read);
        if (!read.successful || read.macrosReady) return 151;
        auto corrupt = read.image;
        corrupt[buttonTable + 3] ^= 1;
        if (validBackup(corrupt)) return 152;
        test.simulatedMacros_[macroCountOffset] = 1;
        read.loadMacros = true;
        test.run(read);
        if (!read.successful || read.macrosReady) return 153;
        Job edit{Operation::applyBatch};
        edit.targetSettings = edit.baseSettings = read.settings;
        edit.targetSettings.macros[0].present = true;
        strcpy_s(edit.targetSettings.macros[0].name, "new");
        test.run(edit);
        if (edit.successful || test.demoWrites_) return 154;
        MacroSlot old = edit.targetSettings.macros[0];
        strcpy_s(old.name, "old");
        std::array<Byte, macroStride> data{};
        encodeMacroSlot(old, data);
        std::copy(data.begin(), data.end(), test.simulatedMacros_.begin());
        test.run(edit);
        if (edit.successful || test.demoWrites_) return 155;
        test.run(read);
        if (!read.macrosReady || read.settings.macros[0] != old) return 162;
        test.demoFailedCommand_ = getLongRangeCommand;
        edit.baseSettings = edit.targetSettings = read.settings;
        edit.targetSettings.longRangeMode = !read.settings.longRangeMode;
        test.run(edit);
        if (edit.successful || !edit.possiblyChanged) return 163;
    }
    const std::array<Byte, flashPayloadSize> macroPrefix{
        1, 'A', 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    };
    const std::array<Byte, flashPayloadSize> rgb{2, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    const std::array<Byte, flashPayloadSize> rf{1};
    const auto left = encodeButton(defaultButtonBinding(0));
    const auto dpiMacro = encodeButton({keyTypeMacro, 5, macroRepeatUntilRelease});
    const auto writeMacro = makePacket(writeCommand, 0x0300, macroPrefix.data(), 10);
    const auto readMacro = makePacket(readCommand, 0x0300, nullptr, 10);
    const auto setRgb = makePacket(setDongleLedCommand, 0, rgb.data(), 10);
    const auto setRf = makePacket(setLongRangeCommand, 0, rf.data(), 10);
    const Byte tail[]{1, 2, 3};
    if (writeMacro != Packet{8, 7, 0, 3, 0, 10, 1, 'A', 255, 255, 255, 255, 255, 255, 255, 255, 0xFF} ||
        readMacro != Packet{8, 8, 0, 3, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x38} ||
        makePacket(writeCommand, 0x035A, tail, 3) !=
            Packet{8, 7, 0, 3, 0x5A, 3, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0, 0xE0} ||
        setRgb != Packet{8, 0x14, 0, 0, 0, 10, 2, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0} ||
        makePacket(getDongleLedCommand, 0, nullptr, 0) !=
            Packet{8, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x38} ||
        setRf != Packet{8, 0x16, 0, 0, 0, 10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2C} ||
        makePacket(getLongRangeCommand, 0, nullptr, 0) !=
            Packet{8, 0x17, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x36} ||
        makePacket(writeCommand, buttonTable, left.data(), 4) !=
            Packet{8, 7, 0, 0, 0x60, 4, 1, 1, 0, 0x53, 0, 0, 0, 0, 0, 0, 0x8D} ||
        makePacket(writeCommand, buttonTable + 4 * 5, dpiMacro.data(), 4) !=
            Packet{8, 7, 0, 0, 0x74, 4, 6, 5, 0xFE, 0x4C, 0, 0, 0, 0, 0, 0, 0x79})
        return 81;
    auto wrongEcho = writeMacro;
    wrongEcho[7] = 'B';
    wrongEcho.back() = checksum(wrongEcho.data(), wrongEcho.size() - 1);
    auto wrongRgb = setRgb;
    wrongRgb[15] = 0;
    wrongRgb.back() = checksum(wrongRgb.data(), wrongRgb.size() - 1);
    const auto shortRead = makePacket(readCommand, 0x0300, nullptr, 8);
    const auto getRgb = makePacket(getDongleLedCommand, 0, nullptr, 0);
    const auto getRf = makePacket(getLongRangeCommand, 0, nullptr, 0);
    const Packet rgbReply{8, 0x15, 0, 0, 0, 10, 2, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xFF};
    const Packet rfReply{8, 0x17, 0, 0, 0, 10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2B};
    if (!matchesReply(writeMacro, writeMacro.data()) || matchesReply(writeMacro, wrongEcho.data()) ||
        !matchesReply(readMacro, readMacro.data()) || matchesReply(readMacro, shortRead.data()) ||
        !matchesReply(setRgb, setRgb.data()) || matchesReply(setRgb, wrongRgb.data()) ||
        !matchesReply(setRf, setRf.data()) || !matchesReply(getRgb, rgbReply.data()) ||
        !matchesReply(getRf, rfReply.data()) || matchesReply(getRgb, getRgb.data()) ||
        matchesReply(getRf, getRf.data()))
        return 82;
    MacroSlot fixture{};
    fixture.present = true;
    strcpy_s(fixture.name, "A");
    fixture.count = 3;
    fixture.events[0] = {true, macroActionKey, 4, 0, 0x1234};
    fixture.events[1] = {false, macroActionMouse, 2, 0, 0x00FF};
    fixture.events[2] = {false, macroActionMove, 0xFE, 0x7F, 0, true};
    std::array<Byte, macroStride> wire{};
    const std::array<Byte, 17> eventBytes{
        3, 0x81, 4, 0, 0x12, 0x34, 0x44, 2, 0, 0, 0xFF, 0x05, 0xFE, 0x7F, 0, 0, 0xC0
    };
    MacroSlot parsed{};
    if (encodeMacroSlot(fixture, wire) != 48 ||
        !std::equal(macroPrefix.begin(), macroPrefix.end(), wire.begin()) ||
        !std::equal(eventBytes.begin(), eventBytes.end(), wire.begin() + 31) ||
        !decodeMacroSlot(wire.data(), parsed) || parsed != fixture)
        return 83;
    wire[36] ^= 1;
    if (decodeMacroSlot(wire.data(), parsed)) return 84;
    wire.fill(0xFF);
    if (!decodeMacroSlot(wire.data(), parsed) || parsed.present) return 85;

    constexpr std::array<Byte, 4> expectedDpi[] = {
        {0x00, 0x00, 0x00, 0x55}, {0xFF, 0xFF, 0x00, 0x57},
        {0x00, 0x00, 0x44, 0x11}, {0x07, 0x07, 0x88, 0xBF}
    };
    constexpr int boundaries[] = {50, 12800, 12850, 26000};
    for (size_t i = 0; i < std::size(boundaries); ++i) {
        if (encodeDpi(boundaries[i]) != expectedDpi[i]) return 30;
    }
    for (int dpi = minDpi; dpi <= maxDpi; dpi += dpiStep) {
        const auto record = encodeDpi(dpi);
        if (dpiValue(record.data()) != dpi) return 31;
    }
    constexpr Byte multiplierRecord[] = {7, 7, 0x33, 0x14};
    if (dpiValue(multiplierRecord) != 1600 || isOnline(0) || !isOnline(1) || !isOnline(2) ||
        batteryPercent(0) != 0 || batteryPercent(100) != 100 || batteryPercent(0xFF) != -1)
        return 32;

    Device device(true);
    Job refresh{};
    device.run(refresh);
    if (!refresh.successful || !refresh.online || refresh.percent != 78 || !refresh.hasImage)
        return 10;
    const auto initial = decode(refresh.image);
    if (initial.count != 4 || initial.active != 1 || initial.dpi[7] != maxDpi ||
        initial.dpi[0] != 400 || initial.colors[2] != RGB(52, 199, 89)) return 11;

    Device telemetry(true, true);
    Image before{};
    {
        Job poll{Operation::battery};
        telemetry.demoFailedCommand_ = batteryCommand;
        telemetry.run(poll);
        if (!poll.successful || !poll.statusKnown || !poll.online || !poll.fullImage || !poll.hasImage ||
            poll.percent != -1 || poll.charging || poll.error[0]) return 60;
        telemetry.demoFailedCommand_ = 0;
        telemetry.demoBattery_ = 0;
        telemetry.demoCharging_ = 1;
        const auto selectThird = encodePair(2);
        std::copy(selectThird.begin(), selectThird.end(), telemetry.simulated_.begin() + activeStage);
        telemetry.run(poll);
        if (!poll.successful || !poll.hasImage || poll.fullImage || decode(poll.image).active != 2 ||
            poll.percent != 0 || !poll.charging) return 61;
        poll.forceFullRead = true;
        telemetry.run(poll);
        if (!poll.successful || !poll.fullImage) return 61;
        poll.forceFullRead = false;
        telemetry.demoStatus_ = 0;
        telemetry.run(poll);
        if (!poll.successful || !poll.statusKnown || poll.online || poll.hasImage || telemetry.hasCache_ ||
            poll.percent != -1 || poll.charging) return 62;
        telemetry.demoStatus_ = 1;
        const auto newDebounce = encodePair(11);
        std::copy(newDebounce.begin(), newDebounce.end(), telemetry.simulated_.begin() + debounce);
        telemetry.run(poll);
        if (!poll.successful || !poll.hasImage || !poll.fullImage || decode(poll.image).debounceMs != 11) return 63;
        telemetry.demoFailedCommand_ = statusCommand;
        telemetry.run(poll);
        if (poll.successful || poll.statusKnown || poll.online || poll.hasImage || telemetry.hasCache_) return 64;
        telemetry.demoFailedCommand_ = readCommand;
        telemetry.run(poll);
        if (poll.successful || !poll.statusKnown || !poll.online || poll.hasImage || telemetry.hasCache_) return 65;
        telemetry.demoFailedCommand_ = 0;
        telemetry.demoBattery_ = 0xFF;
        telemetry.run(poll);
        if (!poll.successful || !poll.hasImage || !poll.fullImage || poll.percent != -1 || !poll.charging) return 66;
        const auto fewerStages = encodePair(3);
        std::copy(fewerStages.begin(), fewerStages.end(), telemetry.simulated_.begin() + stageCount);
        telemetry.run(poll);
        if (!poll.successful || !poll.fullImage || decode(poll.image).count != 3) return 67;
        telemetry.simulated_[activeStage + 1] ^= 0x80;
        telemetry.run(poll);
        if (poll.successful || poll.hasImage || telemetry.hasCache_) return 67;
        before = telemetry.simulated_;
        Job forbiddenDiagnostic{Operation::setting, debounce, 1};
        telemetry.run(forbiddenDiagnostic);
        if (forbiddenDiagnostic.successful || forbiddenDiagnostic.possiblyChanged ||
            telemetry.simulated_ != before) return 68;
    }

    constexpr Byte rateBytes[][2] = {{8, 0x4D}, {4, 0x51}, {2, 0x53}, {1, 0x54}, {16, 0x45}, {32, 0x35}};
    for (int i = 0; i < static_cast<int>(std::size(pollingCodes)); ++i) {
        Job setRate{Operation::setting, polling, pollingCodes[i]};
        device.run(setRate);
        if (!setRate.successful || decode(setRate.image).pollingIndex != i ||
            setRate.image[0] != rateBytes[i][0] || setRate.image[1] != rateBytes[i][1])
            return 26;
    }
    for (int value : {0, 1}) {
        for (const int address : {motion, angle, ripple, lod}) {
            const int raw = address == lod ? value + 1 : value;
            Job setting{Operation::setting, address, raw};
            device.run(setting);
            const Settings decoded = decode(setting.image);
            if (!setting.successful || setting.image[address] != raw ||
                setting.image[address + 1] != 0x55 - raw ||
                (address == motion && decoded.motionSync != (value != 0)) ||
                (address == angle && decoded.angleSnap != (value != 0)) ||
                (address == ripple && decoded.rippleControl != (value != 0)) ||
                (address == lod && decoded.lodMm != raw))
                return 27;
        }
    }
    for (int value = 0; value <= maxDebounce; ++value) {
        Job setting{Operation::setting, debounce, value};
        device.run(setting);
        if (!setting.successful || decode(setting.image).debounceMs != value) return 12;
    }
    const auto batch = [&] {
        Job job{Operation::applyBatch};
        job.baseSettings = job.targetSettings = decode(device.cached_);
        return job;
    };
    {
        Job dpi = batch();
        dpi.targetSettings.dpi[3] = snapDpi(12849);
        device.run(dpi);
        if (!dpi.successful || decode(dpi.image).dpi[3] != 12850 ||
            !std::equal(expectedDpi[2].begin(), expectedDpi[2].end(), dpi.image.begin() + dpiTable + 12))
            return 13;
        device.simulated_[dpiTable + 4 * 4 + 3] ^= 0x80;
        device.simulated_[colorTable + 4 * 4 + 3] ^= 0x80;
        {
            Job add = batch();
            add.targetSettings.count = maxEnabledStages;
            device.run(add);
            const Settings expanded = decode(add.image);
            if (!add.successful || expanded.count != maxEnabledStages || expanded.dpi[4] != 800 ||
                expanded.colors[4] != fallbackColors[4]) return 33;
            Job tooMany = batch();
            ++tooMany.targetSettings.count;
            device.run(tooMany);
            if (tooMany.successful || tooMany.possiblyChanged || device.hasCache_) return 34;
        }
    }

    {
        // Preserve the full record when moving a stage, including its independent Y-axis value.
        const auto lastActive = encodePair(5);
        std::copy(lastActive.begin(), lastActive.end(), device.simulated_.begin() + activeStage);
        constexpr Byte independentAxes[] = {0, 7, 0x44, 0x0A};
        std::copy(std::begin(independentAxes), std::end(independentAxes), device.simulated_.begin() + dpiTable + 20);
        Job remove = batch();
        --remove.targetSettings.count;
        for (int i = 1; i < remove.targetSettings.count; ++i) {
            remove.stageSources[i] = i + 1;
            remove.targetSettings.dpi[i] = remove.baseSettings.dpi[i + 1];
            remove.targetSettings.colors[i] = remove.baseSettings.colors[i + 1];
        }
        device.run(remove);
        if (!remove.successful || decode(remove.image).count != 5 || decode(remove.image).active != 4 ||
            !std::equal(std::begin(independentAxes), std::end(independentAxes), remove.image.begin() + dpiTable + 16) ||
            decode(remove.image).colors[4] != fallbackColors[5]) return 14;
        for (const int count : {4, 3, 2, 1}) {
            Job trim = batch();
            trim.targetSettings.count = count;
            trim.targetSettings.active = count - 1;
            device.run(trim);
            if (!trim.successful || decode(trim.image).count != count ||
                decode(trim.image).active != count - 1) return 35;
        }
        Job removeOnly = batch();
        removeOnly.targetSettings.count = 0;
        device.run(removeOnly);
        if (removeOnly.successful || removeOnly.possiblyChanged) return 36;
        Job forbidden{Operation::setting, 0x09, 1};
        device.run(forbidden);
        if (forbidden.successful || forbidden.possiblyChanged) return 15;
    }

    {
        Job sensorMode = batch();
        sensorMode.targetSettings.highPerformance = false;
        device.run(sensorMode);
        if (sensorMode.successful || sensorMode.possiblyChanged) return 37;
        Job timers = batch();
        timers.targetSettings.lightsUnits = 240;
        timers.targetSettings.peakUnits = 12;
        timers.targetSettings.peakEnabled = false;
        const int writesBeforeTimers = device.demoWrites_;
        device.run(timers);
        if (!timers.successful || decode(timers.image) != timers.targetSettings ||
            device.demoWrites_ != writesBeforeTimers + 3 || timers.image[0xAD] != 0xF0 ||
            timers.image[0xAE] != 0x65 || timers.image[0xB7] != 0x0C || timers.image[0xB8] != 0x49)
            return 38;
        device.run(timers);
        if (!timers.successful || device.demoWrites_ != writesBeforeTimers + 3) return 38;
    }

    Image fileImage{};
    {
        Job backup{Operation::backup};
        char tmp[]="/tmp/phantom-XXXXXX";
        int fd=mkstemp(tmp);
        if(fd<0) return 16;
        close(fd);
        backup.path=tmp;
        Job wrongSize{Operation::restore};
        wrongSize.path=backup.path;
        device.run(wrongSize);
        device.run(backup);
        const bool saved = backup.successful && loadBackup(backup.path, fileImage) &&
            fileImage == backup.image && validBackup(fileImage);
        Job edit{Operation::setting, debounce, 2};
        device.run(edit);
        Job grow = batch();
        ++grow.targetSettings.count;
        device.run(grow);
        Job select{Operation::setting, activeStage, 1};
        device.run(select);
        Job restore{Operation::restore};
        restore.path=backup.path;
        device.run(restore);
        Image corrupted = fileImage;
        corrupted[activeStage + 1] ^= 1;
        const bool corruptedSaved = saveBackup(backup.path, corrupted);
        Job corruptRestore{Operation::restore};
        corruptRestore.path=backup.path;
        device.run(corruptRestore);
        unlink(backup.path.c_str());
        if (!saved) return 17;
        if (!edit.successful || !grow.successful || !select.successful ||
            !restore.successful || restore.image != fileImage ||
            !device.hasCache_ || device.cached_ != fileImage) return 18;
        if (wrongSize.successful || wrongSize.statusChecked ||
            !corruptedSaved || corruptRestore.successful || corruptRestore.statusChecked ||
            device.simulated_ != fileImage) return 39;
    }

    {
        // The Nordic backup has both the magenta bytes at 0x54 and an enabled rainbow bar at 0xA0.
        Image snapshot = fileImage;
        constexpr Byte unusedRegion[] = {0xFF, 0, 0xFF, 0x57, 0, 0x55, 0x80, 0xD5, 3, 0x52, 0, 0x55};
        std::copy(std::begin(unusedRegion), std::end(unusedRegion), snapshot.begin() + 0x54);
        snapshot[0xA7] = 1;
        snapshot[0xA8] = 0x54;
        const auto recorded = decode(snapshot);
        if (recorded.ledMode != 1 || recorded.ledColor != RGB(255, 80, 0) ||
            recorded.ledSpeed != 7 || recorded.ledBrightness != 10) return 24;
        if (decode(fileImage).ledMode != 0) return 25;

        Image expectedImage = fileImage;
        for (int mode = 0; mode < ledModeCount; ++mode) {
            Job modeJob = batch();
            modeJob.targetSettings.ledMode = mode;
            device.run(modeJob);
            if (mode) {
                expectedImage[0xA0] = static_cast<Byte>(mode);
                expectedImage[0xA6] = static_cast<Byte>(0xF7 - mode);
            }
            expectedImage[0xA7] = mode ? 1 : 0;
            expectedImage[0xA8] = mode ? 0x54 : 0x55;
            if (!modeJob.successful || modeJob.image != expectedImage || decode(modeJob.image).ledMode != mode)
                return 19;
        }
        Job lighting = batch();
        lighting.targetSettings.ledMode = 0;
        lighting.targetSettings.ledColor = RGB(0, 200, 255);
        lighting.targetSettings.ledSpeed = 10;
        lighting.targetSettings.ledBrightness = 1;
        device.run(lighting);
        constexpr Byte edited[] = {0, 0, 200, 255, 9, 0, 0x85, 0, 0x55};
        std::copy(std::begin(edited), std::end(edited), expectedImage.begin() + 0xA0);
        if (!lighting.successful || lighting.image != expectedImage ||
            decode(lighting.image) != lighting.targetSettings) return 22;
        for (const int effect : {2, 0, 1}) {
            Job dpiEffect = batch();
            dpiEffect.targetSettings.dpiEffect = effect;
            device.run(dpiEffect);
            if (effect) {
                expectedImage[0x4C] = static_cast<Byte>(effect);
                expectedImage[0x4D] = static_cast<Byte>(0x55 - effect);
            }
            expectedImage[0x52] = effect ? 1 : 0;
            expectedImage[0x53] = effect ? 0x54 : 0x55;
            if (!dpiEffect.successful || expectedImage != dpiEffect.image ||
                decode(dpiEffect.image).dpiEffect != effect) return 23;
        }
        Job dpiColJob = batch();
        dpiColJob.targetSettings.colors[0] = RGB(0, 0, 0);
        device.run(dpiColJob);
        if (!dpiColJob.successful || decode(dpiColJob.image).colors[0] != RGB(0, 0, 0)) return 20;

        Job offMov = batch();
        offMov.targetSettings.ledOffWhenMoving = true;
        device.run(offMov);
        if (!offMov.successful || !decode(offMov.image).ledOffWhenMoving || offMov.image[0xB3] != 1 || offMov.image[0xB4] != 0x54) return 21;
    }

    {
        Job partial = batch();
        partial.targetSettings.pollingIndex = 3;
        partial.targetSettings.highPerformance = false;
        device.demoFailedAddress_ = sensor;
        device.run(partial);
        if (partial.successful || !partial.possiblyChanged || device.hasCache_ ||
            decode(device.simulated_).pollingIndex != 3 || !decode(device.simulated_).highPerformance) return 90;
        device.demoFailedAddress_ = -1;
        device.run(partial);
        if (!partial.successful || decode(partial.image) != partial.targetSettings) return 90;
        Job forbiddenBatch = partial;
        telemetry.run(forbiddenBatch);
        if (forbiddenBatch.successful || forbiddenBatch.statusChecked || forbiddenBatch.possiblyChanged ||
            !forbiddenBatch.error[0] || telemetry.simulated_ != before) return 91;

        Job readOnlyReset{Operation::factoryReset};
        telemetry.run(readOnlyReset);
        if (readOnlyReset.successful || readOnlyReset.statusChecked || readOnlyReset.hasImage ||
            readOnlyReset.possiblyChanged || !readOnlyReset.error[0] || telemetry.simulated_ != before) return 72;
    }

    // Verify Long-Range RF mode, 4K Dongle LED mode, button macro binding, and macro EEPROM round-trip.
    {
        Job extra = batch();
        extra.baseSettings = extra.targetSettings = refresh.settings;
        extra.targetSettings.longRangeMode = true;
        extra.targetSettings.dongleLedMode = dongleLedConnHz;
        extra.targetSettings.buttons[5] = {keyTypeMacro, 5, macroRepeatUntilRelease};
        MacroSlot m{};
        m.present = true;
        strcpy_s(m.name, "TestMacro");
        m.count = 12;
        for (int i = 0; i < m.count; ++i)
            m.events[i] = {i % 2 == 0, macroActionKey, static_cast<Byte>(0x04 + i / 2), 0, 20};
        extra.targetSettings.macros[0] = m;
        extra.targetSettings.macros[5] = m;
        extra.targetSettings.macros[macroSlots - 1] = fixture;
        const auto initialDpiBinding = decode(device.simulated_).buttons[5];
        device.demoFailedAddress_ = macroBaseAddr;
        device.run(extra);
        if (extra.successful || decode(device.simulated_).buttons[5] != initialDpiBinding)
            return 86;
        device.demoFailedAddress_ = -1;
        device.run(extra);
        if (!extra.successful || !extra.hasSettings || !extra.settings.longRangeMode ||
            extra.settings.dongleLedMode != dongleLedConnHz ||
            extra.settings.buttons[5] != extra.targetSettings.buttons[5] ||
            extra.settings.macros[0] != m)
            return 75;
        device.hasExtraCache_ = false;
        Job reload{Operation::refresh};
        device.run(reload);
        if (!reload.successful || !reload.hasSettings || !reload.settings.longRangeMode ||
            reload.settings.dongleLedMode != dongleLedConnHz ||
            reload.settings.buttons[5] != extra.targetSettings.buttons[5] ||
            reload.settings.macros[0] != m || reload.settings.macros[5] != m ||
            reload.settings.macros[macroSlots - 1] != fixture)
            return 76;
    }

    if (!device.hasCache_ || device.simulated_ == refresh.image) return 73;
    Job reset{Operation::factoryReset};
    device.run(reset);
    if (!reset.successful || !reset.online || !reset.hasImage || !reset.fullImage || reset.error[0] ||
        device.hasCache_ || reset.image != refresh.image || device.simulated_ != refresh.image) return 73;
    Job afterReset{Operation::battery};
    device.run(afterReset);
    if (!afterReset.successful || !afterReset.fullImage || !device.hasCache_ ||
        afterReset.image != refresh.image) return 74;
    return 0;
}

} // namespace mouse
