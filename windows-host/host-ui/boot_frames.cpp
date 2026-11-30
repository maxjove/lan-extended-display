#include <windows.h>
#include <powrprof.h>
#include <atomic>
#include <cfgmgr32.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../driver/idd-virtual-display/src/boot_frame.h"
#include "led/host/jpeg_encoder.h"

// Lengths outside the JPEG size limit are power messages. Zero still means
// there is no current surface (for example during a display mode change).
constexpr DWORD kDisplayOff = 0xfffffffe;
constexpr DWORD kDisplayOn = 0xffffffff;
constexpr DWORD kHandover = 0xfffffffd;
static ULONG CALLBACK DisplayPowerChanged(void* context, ULONG type, void* data) {
    auto* setting = static_cast<POWERBROADCAST_SETTING*>(data);
    if (type == PBT_POWERSETTINGCHANGE && setting && setting->DataLength == sizeof(DWORD) &&
        IsEqualGUID(setting->PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) {
        DWORD value;
        std::memcpy(&value, setting->Data, sizeof(value));
        if (value <= PowerMonitorDim) static_cast<std::atomic<int>*>(context)->store(value != PowerMonitorOff);
    }
    return ERROR_SUCCESS;
}

// stdout is a binary stream to the pinned receiver. stderr reports readiness
// only after a successful read, so a static first frame cannot precede the reader.
int main() {
    _setmode(_fileno(stdout), _O_BINARY);
    ULONG chars = 0;
    GUID iface = kBootFrameInterface;
    if (CM_Get_Device_Interface_List_SizeW(&chars, &iface, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return 1;
    std::vector<wchar_t> path(chars);
    if (!chars || CM_Get_Device_Interface_ListW(&iface, nullptr, path.data(), chars, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !*path.data())
        return 1;
    HANDLE device = CreateFileW(path.data(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (device == INVALID_HANDLE_VALUE) return 2;
    std::atomic<int> power{-1};
    DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS callback{DisplayPowerChanged, &power};
    HPOWERNOTIFY registration = nullptr;
    if (PowerSettingRegisterNotification(&GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_CALLBACK, &callback, &registration) != ERROR_SUCCESS) {
        CloseHandle(device);
        return 4;
    }
    int lastPower = -1;
    ULONGLONG lastPowerSent = 0;
    std::vector<BYTE> bytes(sizeof(BootFrameInfo) + kBootFrameBytes);
    UINT64 previous = ~UINT64{0};
    led::host::CapturedFrame frame;
    led::host::EncodedJpegFrame encoded;
    bool ready = false;
    const HANDLE control = GetStdHandle(STD_INPUT_HANDLE);
    for (;;) {
        DWORD pending = 0;
        if (GetFileType(control) == FILE_TYPE_PIPE) {
            if (!PeekNamedPipe(control, nullptr, 0, nullptr, &pending, nullptr)) break;
            if (pending) {
                BYTE command = 0;
                DWORD read = 0;
                if (ReadFile(control, &command, 1, &read, nullptr) && read == 1 && command == 1) {
                    std::fwrite(&kHandover, 1, sizeof(kHandover), stdout);
                    std::fflush(stdout);
                }
                break;
            }
        }
        DWORD count = 0;
        BootFrameInfo info{};
        if (!DeviceIoControl(device, kReadBootFrame, &previous, sizeof(previous), &info,
                             sizeof(info), &count, nullptr) || count != sizeof(info)) break;
        if (!ready) {
            std::fputs("READY\n", stderr);
            std::fflush(stderr);
            ready = true;
        }
        const int currentPower = power.load();
        const auto now = GetTickCount64();
        if (currentPower >= 0 && (currentPower != lastPower || now - lastPowerSent >= 1000)) {
            const DWORD message = currentPower ? kDisplayOn : kDisplayOff;
            if (std::fwrite(&message, 1, sizeof(message), stdout) != sizeof(message) || std::fflush(stdout)) break;
            if (currentPower && currentPower != lastPower) previous = ~UINT64{0};
            lastPower = currentPower;
            lastPowerSent = now;
        }
        if (previous != info.sequence) {
            DWORD size = 0;
            if (info.width && info.height) {
                if (!DeviceIoControl(device, kReadBootFrame, &previous, sizeof(previous), bytes.data(),
                                     static_cast<DWORD>(bytes.size()), &count, nullptr) || count < sizeof(info)) break;
                std::memcpy(&info, bytes.data(), sizeof(info));
            }
            if (info.width && info.height) {
                const auto pixels = UINT64(info.width) * info.height;
                if (pixels > kBootFrameBytes / 4 || count != sizeof(info) + pixels * 4) break;
                frame.width = info.width;
                frame.height = info.height;
                frame.bgra.assign(bytes.begin() + sizeof(info), bytes.begin() + count);
                if (!led::host::encodeBgraJpeg(frame, 0.80f, encoded).isOk()) break;
                size = static_cast<DWORD>(encoded.jpegBytes.size());
            }
            if (std::fwrite(&size, 1, sizeof(size), stdout) != sizeof(size) ||
                (size && std::fwrite(encoded.jpegBytes.data(), 1, size, stdout) != size) || std::fflush(stdout)) break;
            previous = info.sequence;
        }
        Sleep(150);
    }
    PowerSettingUnregisterNotification(registration);
    CloseHandle(device);
    return 3;
}
