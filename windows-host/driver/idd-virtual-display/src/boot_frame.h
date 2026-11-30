#pragma once

// Device interface for reading only the image assigned to this IDD monitor.
inline constexpr GUID kBootFrameInterface =
    {0xc2503641, 0x60b7, 0x4730, {0x9e, 0xca, 0x8c, 0x78, 0x58, 0x34, 0xba, 0x15}};
inline constexpr ULONG kReadBootFrame = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x810, METHOD_BUFFERED, FILE_READ_ACCESS);
inline constexpr ULONG kBootFrameBytes = 1920 * 1080 * 4;

struct BootFrameInfo {
    UINT64 sequence;
    UINT width;
    UINT height;
};
