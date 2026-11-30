#include "led/host/capture_engine.h"

#include "led/common/logger.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>
#endif

namespace led::host {

#if defined(_WIN32)
namespace {

constexpr auto kDxgiFallbackRetryInterval = std::chrono::milliseconds(100);
constexpr std::uint32_t kCursorKeyColor = 0x00FF00FF;
constexpr int kCursorDirtyPaddingPixels = 4;

bool cursorOverlayEnabled() {
    // The Linux viewer hides its native pointer. Always provide the Windows
    // pointer unless explicitly disabled for a capture backend that embeds it.
    // Read once: allocating an environment string on every frame is unnecessary.
    static const bool enabled = [] {
        char value[16]{};
        const DWORD length = GetEnvironmentVariableA("LED_HOST_CURSOR_OVERLAY", value, sizeof(value));
        return length != 1 || value[0] != '0';
    }();
    return enabled;
}

std::string hresultText(HRESULT hr, const char* operation) {
    return std::string(operation) + " failed with HRESULT 0x" + std::to_string(static_cast<unsigned long>(hr));
}

void releaseCom(void*& pointer) {
    if (pointer != nullptr) {
        static_cast<IUnknown*>(pointer)->Release();
        pointer = nullptr;
    }
}

std::uint32_t scaleCoordinate(std::uint32_t value, std::uint32_t sourceSize, std::uint32_t destinationSize, bool roundUp) {
    if (sourceSize == 0 || destinationSize == 0) {
        return 0;
    }
    const auto numerator = static_cast<std::uint64_t>(value) * destinationSize;
    if (roundUp) {
        return static_cast<std::uint32_t>((numerator + sourceSize - 1) / sourceSize);
    }
    return static_cast<std::uint32_t>(numerator / sourceSize);
}

void appendScaledDirtyRect(
    CapturedFrame& frame,
    LONG left,
    LONG top,
    LONG right,
    LONG bottom,
    std::uint32_t sourceWidth,
    std::uint32_t sourceHeight) {
    if (sourceWidth == 0 || sourceHeight == 0 || frame.width == 0 || frame.height == 0) {
        return;
    }

    left = std::clamp<LONG>(left, 0, static_cast<LONG>(sourceWidth));
    top = std::clamp<LONG>(top, 0, static_cast<LONG>(sourceHeight));
    right = std::clamp<LONG>(right, 0, static_cast<LONG>(sourceWidth));
    bottom = std::clamp<LONG>(bottom, 0, static_cast<LONG>(sourceHeight));
    if (right <= left || bottom <= top) {
        return;
    }

    const auto x = scaleCoordinate(static_cast<std::uint32_t>(left), sourceWidth, frame.width, false);
    const auto y = scaleCoordinate(static_cast<std::uint32_t>(top), sourceHeight, frame.height, false);
    const auto rightScaled = scaleCoordinate(static_cast<std::uint32_t>(right), sourceWidth, frame.width, true);
    const auto bottomScaled = scaleCoordinate(static_cast<std::uint32_t>(bottom), sourceHeight, frame.height, true);
    const auto clampedRight = std::min<std::uint32_t>(frame.width, std::max<std::uint32_t>(rightScaled, x + 1));
    const auto clampedBottom = std::min<std::uint32_t>(frame.height, std::max<std::uint32_t>(bottomScaled, y + 1));
    if (clampedRight <= x || clampedBottom <= y) {
        return;
    }

    frame.dirtyRects.push_back(CaptureDirtyRect{x, y, clampedRight - x, clampedBottom - y});
}

void refreshCaptureDirtyStats(CapturedFrame& frame) {
    frame.captureDirtyRectCount = 0;
    frame.captureDirtyAreaPixels = 0;
    for (const auto& rect : frame.dirtyRects) {
        const auto right = std::min<std::uint32_t>(frame.width, rect.x + rect.width);
        const auto bottom = std::min<std::uint32_t>(frame.height, rect.y + rect.height);
        if (right <= rect.x || bottom <= rect.y) {
            continue;
        }
        ++frame.captureDirtyRectCount;
        frame.captureDirtyAreaPixels +=
            static_cast<std::uint64_t>(right - rect.x) * static_cast<std::uint64_t>(bottom - rect.y);
    }
}

void markFullFrameDirty(CapturedFrame& frame) {
    frame.dirtyRectsKnown = true;
    frame.partialCopyUsed = false;
    frame.dirtyRects.clear();
    if (frame.width != 0 && frame.height != 0) {
        frame.dirtyRects.push_back(CaptureDirtyRect{0, 0, frame.width, frame.height});
    }
    refreshCaptureDirtyStats(frame);
}

void populateDxgiDirtyRects(IDXGIOutputDuplication* duplication, CaptureEngine& engine, CapturedFrame& frame) {
    frame.dirtyRectsKnown = true;
    frame.partialCopyUsed = false;
    frame.captureDirtyRectCount = 0;
    frame.captureDirtyAreaPixels = 0;
    frame.dirtyRects.clear();

    UINT moveBytesRequired = 0;
    HRESULT hr = duplication->GetFrameMoveRects(0, nullptr, &moveBytesRequired);
    if (hr == DXGI_ERROR_MORE_DATA && moveBytesRequired > 0) {
        std::vector<DXGI_OUTDUPL_MOVE_RECT> moveRects(
            moveBytesRequired / sizeof(DXGI_OUTDUPL_MOVE_RECT));
        UINT moveBytes = moveBytesRequired;
        hr = duplication->GetFrameMoveRects(moveBytes, moveRects.data(), &moveBytes);
        if (SUCCEEDED(hr)) {
            const auto count = moveBytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
            for (std::size_t i = 0; i < count; ++i) {
                const auto& rect = moveRects[i];
                appendScaledDirtyRect(
                    frame,
                    rect.DestinationRect.left,
                    rect.DestinationRect.top,
                    rect.DestinationRect.right,
                    rect.DestinationRect.bottom,
                    engine.sourceWidth_,
                    engine.sourceHeight_);
                const auto width = rect.DestinationRect.right - rect.DestinationRect.left;
                const auto height = rect.DestinationRect.bottom - rect.DestinationRect.top;
                appendScaledDirtyRect(
                    frame,
                    rect.SourcePoint.x,
                    rect.SourcePoint.y,
                    rect.SourcePoint.x + width,
                    rect.SourcePoint.y + height,
                    engine.sourceWidth_,
                    engine.sourceHeight_);
            }
        } else {
            frame.dirtyRectsKnown = false;
        }
    } else if (FAILED(hr) && hr != DXGI_ERROR_MORE_DATA) {
        frame.dirtyRectsKnown = false;
    }

    UINT dirtyBytesRequired = 0;
    hr = duplication->GetFrameDirtyRects(0, nullptr, &dirtyBytesRequired);
    if (hr == DXGI_ERROR_MORE_DATA && dirtyBytesRequired > 0) {
        std::vector<RECT> dirtyRects(dirtyBytesRequired / sizeof(RECT));
        UINT dirtyBytes = dirtyBytesRequired;
        hr = duplication->GetFrameDirtyRects(dirtyBytes, dirtyRects.data(), &dirtyBytes);
        if (SUCCEEDED(hr)) {
            const auto count = dirtyBytes / sizeof(RECT);
            for (std::size_t i = 0; i < count; ++i) {
                appendScaledDirtyRect(
                    frame,
                    dirtyRects[i].left,
                    dirtyRects[i].top,
                    dirtyRects[i].right,
                    dirtyRects[i].bottom,
                    engine.sourceWidth_,
                    engine.sourceHeight_);
            }
        } else {
            frame.dirtyRectsKnown = false;
            frame.dirtyRects.clear();
        }
    } else if (FAILED(hr) && hr != DXGI_ERROR_MORE_DATA) {
        frame.dirtyRectsKnown = false;
        frame.dirtyRects.clear();
    }
    refreshCaptureDirtyStats(frame);
}

void scaleBgra(
    const std::uint8_t* source,
    std::uint32_t sourceWidth,
    std::uint32_t sourceHeight,
    std::uint32_t sourceStride,
    std::uint8_t* destination,
    std::uint32_t destinationWidth,
    std::uint32_t destinationHeight) {
    if (source == nullptr || destination == nullptr || sourceWidth == 0 || sourceHeight == 0 ||
        destinationWidth == 0 || destinationHeight == 0) {
        return;
    }

    const auto destinationStride = static_cast<std::size_t>(destinationWidth) * 4;
    if (sourceWidth == destinationWidth && sourceHeight == destinationHeight) {
        for (std::uint32_t y = 0; y < destinationHeight; ++y) {
            std::memcpy(
                destination + static_cast<std::size_t>(y) * destinationStride,
                source + static_cast<std::size_t>(y) * sourceStride,
                destinationStride);
        }
        return;
    }

    for (std::uint32_t y = 0; y < destinationHeight; ++y) {
        const auto sourceY = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(y) * sourceHeight) / destinationHeight);
        const auto* sourceRow = source + static_cast<std::size_t>(sourceY) * sourceStride;
        auto* destinationRow = destination + static_cast<std::size_t>(y) * destinationStride;
        for (std::uint32_t x = 0; x < destinationWidth; ++x) {
            const auto sourceX = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(x) * sourceWidth) / destinationWidth);
            std::memcpy(destinationRow + static_cast<std::size_t>(x) * 4,
                        sourceRow + static_cast<std::size_t>(sourceX) * 4,
                        4);
        }
    }
}

std::uint64_t captureDirtyRectArea(const CaptureDirtyRect& rect) {
    return static_cast<std::uint64_t>(rect.width) * rect.height;
}

bool shouldUsePartialDxgiCopy(const CaptureEngine& engine, const CapturedFrame& frame) {
    if (!engine.capturedRealFrame_ || !frame.dirtyRectsKnown || frame.dirtyRects.empty()) {
        return false;
    }
    if (engine.sourceWidth_ != frame.width || engine.sourceHeight_ != frame.height) {
        return false;
    }
    if (frame.bgra.size() != static_cast<std::size_t>(frame.width) * frame.height * 4) {
        return false;
    }
    if (frame.dirtyRects.size() > 32) {
        return false;
    }

    std::uint64_t totalArea = 0;
    for (const auto& rect : frame.dirtyRects) {
        if (rect.width == 0 || rect.height == 0 || rect.x >= frame.width || rect.y >= frame.height) {
            continue;
        }
        if (rect.x == 0 && rect.y == 0 && rect.width >= frame.width && rect.height >= frame.height) {
            return false;
        }
        totalArea += captureDirtyRectArea(rect);
    }
    const auto fullArea = static_cast<std::uint64_t>(frame.width) * frame.height;
    return fullArea != 0 && totalArea != 0 && totalArea * 100 <= fullArea * 35;
}

Status copyPartialDxgiFrame(
    ID3D11DeviceContext* context,
    ID3D11Texture2D* stagingTexture,
    ID3D11Texture2D* desktopTexture,
    CapturedFrame& frame) {
    for (const auto& rect : frame.dirtyRects) {
        const auto right = std::min<std::uint32_t>(frame.width, rect.x + rect.width);
        const auto bottom = std::min<std::uint32_t>(frame.height, rect.y + rect.height);
        if (right <= rect.x || bottom <= rect.y) {
            continue;
        }
        D3D11_BOX sourceBox{};
        sourceBox.left = rect.x;
        sourceBox.top = rect.y;
        sourceBox.front = 0;
        sourceBox.right = right;
        sourceBox.bottom = bottom;
        sourceBox.back = 1;
        context->CopySubresourceRegion(
            stagingTexture,
            0,
            rect.x,
            rect.y,
            0,
            desktopTexture,
            0,
            &sourceBox);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = context->Map(stagingTexture, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        return Status::unavailable(hresultText(hr, "Map(stagingTexture partial)"));
    }

    const auto destinationStride = static_cast<std::size_t>(frame.width) * 4;
    for (const auto& rect : frame.dirtyRects) {
        const auto right = std::min<std::uint32_t>(frame.width, rect.x + rect.width);
        const auto bottom = std::min<std::uint32_t>(frame.height, rect.y + rect.height);
        if (right <= rect.x || bottom <= rect.y) {
            continue;
        }
        const auto rowBytes = static_cast<std::size_t>(right - rect.x) * 4;
        for (std::uint32_t y = rect.y; y < bottom; ++y) {
            const auto* sourceRow =
                static_cast<const std::uint8_t*>(mapped.pData) +
                static_cast<std::size_t>(y) * mapped.RowPitch +
                static_cast<std::size_t>(rect.x) * 4;
            auto* destinationRow =
                frame.bgra.data() +
                static_cast<std::size_t>(y) * destinationStride +
                static_cast<std::size_t>(rect.x) * 4;
            std::memcpy(destinationRow, sourceRow, rowBytes);
        }
    }

    context->Unmap(stagingTexture, 0);
    return Status::ok();
}

Status startDxgiCapture(
    CaptureEngine& engine,
    const protocol::Resolution& resolution,
    bool captureRegion,
    int regionOriginX,
    int regionOriginY) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> selectedAdapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> selectedOutput;

    if (captureRegion) {
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            return Status::unavailable(hresultText(hr, "CreateDXGIFactory1"));
        }

        for (UINT adapterIndex = 0; selectedOutput == nullptr; ++adapterIndex) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapters1(adapterIndex, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(hr)) {
                return Status::unavailable(hresultText(hr, "EnumAdapters1"));
            }

            for (UINT outputIndex = 0; selectedOutput == nullptr; ++outputIndex) {
                Microsoft::WRL::ComPtr<IDXGIOutput> output;
                hr = adapter->EnumOutputs(outputIndex, &output);
                if (hr == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (FAILED(hr)) {
                    return Status::unavailable(hresultText(hr, "EnumOutputs"));
                }

                DXGI_OUTPUT_DESC desc{};
                hr = output->GetDesc(&desc);
                if (FAILED(hr)) {
                    return Status::unavailable(hresultText(hr, "GetDesc"));
                }

                const auto left = desc.DesktopCoordinates.left;
                const auto top = desc.DesktopCoordinates.top;
                const auto right = desc.DesktopCoordinates.right;
                const auto bottom = desc.DesktopCoordinates.bottom;
                const bool originMatches = left == regionOriginX && top == regionOriginY;
                const bool containsOrigin =
                    regionOriginX >= left && regionOriginX < right && regionOriginY >= top && regionOriginY < bottom;
                if (originMatches || containsOrigin) {
                    selectedAdapter = adapter;
                    selectedOutput = output;
                }
            }
        }

        if (selectedOutput == nullptr || selectedAdapter == nullptr) {
            return Status::unavailable("DXGI output for requested display region was not found");
        }
    }

    D3D_FEATURE_LEVEL featureLevel{};
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT hr = D3D11CreateDevice(
        selectedAdapter.Get(),
        selectedAdapter != nullptr ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr,
        0,
        D3D11_SDK_VERSION,
        &device,
        &featureLevel,
        &context);
    if (FAILED(hr)) {
        return Status::unavailable(hresultText(hr, "D3D11CreateDevice"));
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) {
        context->Release();
        device->Release();
        return Status::unavailable(hresultText(hr, "QueryInterface(IDXGIDevice)"));
    }

    if (selectedOutput == nullptr) {
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        hr = dxgiDevice->GetAdapter(&adapter);
        if (FAILED(hr)) {
            context->Release();
            device->Release();
            return Status::unavailable(hresultText(hr, "GetAdapter"));
        }

        hr = adapter->EnumOutputs(0, &selectedOutput);
        if (FAILED(hr)) {
            context->Release();
            device->Release();
            return Status::unavailable(hresultText(hr, "EnumOutputs(0)"));
        }
    }

    DXGI_OUTPUT_DESC outputDesc{};
    selectedOutput->GetDesc(&outputDesc);
    const auto sourceWidth = static_cast<std::uint32_t>(
        std::max<LONG>(1, outputDesc.DesktopCoordinates.right - outputDesc.DesktopCoordinates.left));
    const auto sourceHeight = static_cast<std::uint32_t>(
        std::max<LONG>(1, outputDesc.DesktopCoordinates.bottom - outputDesc.DesktopCoordinates.top));

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    hr = selectedOutput.As(&output1);
    if (FAILED(hr)) {
        context->Release();
        device->Release();
        return Status::unavailable(hresultText(hr, "QueryInterface(IDXGIOutput1)"));
    }

    IDXGIOutputDuplication* duplication = nullptr;
    hr = output1->DuplicateOutput(device, &duplication);
    if (FAILED(hr)) {
        context->Release();
        device->Release();
        return Status::unavailable(hresultText(hr, "DuplicateOutput"));
    }

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width = sourceWidth;
    stagingDesc.Height = sourceHeight;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* stagingTexture = nullptr;
    hr = device->CreateTexture2D(&stagingDesc, nullptr, &stagingTexture);
    if (FAILED(hr)) {
        duplication->Release();
        context->Release();
        device->Release();
        return Status::unavailable(hresultText(hr, "CreateTexture2D(staging)"));
    }

    engine.d3dDevice_ = device;
    engine.d3dContext_ = context;
    engine.dxgiDuplication_ = duplication;
    engine.stagingTexture_ = stagingTexture;
    engine.sourceWidth_ = sourceWidth;
    engine.sourceHeight_ = sourceHeight;
    engine.sourceOriginX_ = outputDesc.DesktopCoordinates.left;
    engine.sourceOriginY_ = outputDesc.DesktopCoordinates.top;
    engine.dxgiCapture_ = true;
    logInfo(
        "host DXGI capture source " + std::to_string(sourceWidth) + "x" + std::to_string(sourceHeight) +
        " at " + std::to_string(engine.sourceOriginX_) + "," + std::to_string(engine.sourceOriginY_) +
        " target " + std::to_string(resolution.width) + "x" + std::to_string(resolution.height));
    (void)resolution;
    return Status::ok();
}

void stopDxgiCapture(CaptureEngine& engine) {
    releaseCom(engine.stagingTexture_);
    releaseCom(engine.dxgiDuplication_);
    releaseCom(engine.d3dContext_);
    releaseCom(engine.d3dDevice_);
    engine.dxgiCapture_ = false;
}

Status startGdiCapture(CaptureEngine& engine, const protocol::Resolution& resolution) {
    if (!engine.sourceDeviceName_.empty()) {
        engine.screenDc_ = CreateDCA("DISPLAY", engine.sourceDeviceName_.c_str(), nullptr, nullptr);
        engine.screenDcCreated_ = true;
        if (engine.screenDc_ == nullptr) {
            logWarn("GDI display DC unavailable for " + engine.sourceDeviceName_ + ", falling back to desktop DC");
            engine.screenDc_ = GetDC(nullptr);
            engine.screenDcCreated_ = false;
        }
    } else {
        engine.screenDc_ = GetDC(nullptr);
        engine.screenDcCreated_ = false;
    }
    if (engine.screenDc_ == nullptr) {
        return Status::unavailable("failed to acquire screen DC");
    }

    engine.memoryDc_ = CreateCompatibleDC(static_cast<HDC>(engine.screenDc_));
    if (engine.memoryDc_ == nullptr) {
        if (engine.screenDcCreated_) {
            DeleteDC(static_cast<HDC>(engine.screenDc_));
        } else {
            ReleaseDC(nullptr, static_cast<HDC>(engine.screenDc_));
        }
        engine.screenDc_ = nullptr;
        engine.screenDcCreated_ = false;
        return Status::unavailable("failed to create capture memory DC");
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(resolution.width);
    info.bmiHeader.biHeight = -static_cast<LONG>(resolution.height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    engine.bitmap_ = CreateDIBSection(
        static_cast<HDC>(engine.screenDc_),
        &info,
        DIB_RGB_COLORS,
        &engine.bitmapBits_,
        nullptr,
        0);
    if (engine.bitmap_ == nullptr || engine.bitmapBits_ == nullptr) {
        DeleteDC(static_cast<HDC>(engine.memoryDc_));
        if (engine.screenDcCreated_) {
            DeleteDC(static_cast<HDC>(engine.screenDc_));
        } else {
            ReleaseDC(nullptr, static_cast<HDC>(engine.screenDc_));
        }
        engine.memoryDc_ = nullptr;
        engine.screenDc_ = nullptr;
        engine.screenDcCreated_ = false;
        engine.bitmapBits_ = nullptr;
        return Status::unavailable("failed to create capture DIB section");
    }

    SelectObject(static_cast<HDC>(engine.memoryDc_), static_cast<HBITMAP>(engine.bitmap_));
    SetStretchBltMode(static_cast<HDC>(engine.memoryDc_), HALFTONE);
    if (engine.sourceWidth_ == 0) {
        engine.sourceWidth_ = resolution.width;
    }
    if (engine.sourceHeight_ == 0) {
        engine.sourceHeight_ = resolution.height;
    }
    return Status::ok();
}

void stopGdiCapture(CaptureEngine& engine) {
    if (engine.bitmap_ != nullptr) {
        DeleteObject(static_cast<HBITMAP>(engine.bitmap_));
        engine.bitmap_ = nullptr;
        engine.bitmapBits_ = nullptr;
    }
    if (engine.memoryDc_ != nullptr) {
        DeleteDC(static_cast<HDC>(engine.memoryDc_));
        engine.memoryDc_ = nullptr;
    }
    if (engine.screenDc_ != nullptr) {
        if (engine.screenDcCreated_) {
            DeleteDC(static_cast<HDC>(engine.screenDc_));
        } else {
            ReleaseDC(nullptr, static_cast<HDC>(engine.screenDc_));
        }
        engine.screenDc_ = nullptr;
        engine.screenDcCreated_ = false;
    }
}

Status captureGdiFrame(CaptureEngine& engine, CapturedFrame& frame) {
    if (engine.screenDc_ == nullptr || engine.memoryDc_ == nullptr || engine.bitmapBits_ == nullptr) {
        return Status::invalidState("GDI capture backend is not initialized");
    }

    const bool displayDcCapture = !engine.sourceDeviceName_.empty() && engine.screenDcCreated_;
    const auto sourceX = displayDcCapture ? 0 : (engine.captureRegion_ ? engine.sourceOriginX_ : GetSystemMetrics(SM_XVIRTUALSCREEN));
    const auto sourceY = displayDcCapture ? 0 : (engine.captureRegion_ ? engine.sourceOriginY_ : GetSystemMetrics(SM_YVIRTUALSCREEN));
    const auto sourceWidth = engine.captureRegion_ ? static_cast<int>(engine.sourceWidth_) : std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    const auto sourceHeight = engine.captureRegion_ ? static_cast<int>(engine.sourceHeight_) : std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

    const BOOL copied = StretchBlt(
        static_cast<HDC>(engine.memoryDc_),
        0,
        0,
        static_cast<int>(frame.width),
        static_cast<int>(frame.height),
        static_cast<HDC>(engine.screenDc_),
        sourceX,
        sourceY,
        sourceWidth,
        sourceHeight,
        SRCCOPY | CAPTUREBLT);
    if (!copied) {
        return Status::unavailable("GDI desktop capture failed");
    }

    const auto byteCount = static_cast<std::size_t>(frame.width) * frame.height * 4;
    frame.bgra.resize(byteCount);
    std::memcpy(frame.bgra.data(), engine.bitmapBits_, byteCount);
    frame.dirtyRectsKnown = false;
    frame.partialCopyUsed = false;
    frame.captureDirtyRectCount = 0;
    frame.captureDirtyAreaPixels = 0;
    frame.dirtyRects.clear();
    engine.capturedRealFrame_ = true;
    return Status::ok();
}

Status retryDxgiCapture(CaptureEngine& engine, const protocol::Resolution& resolution, bool forceLog) {
    auto status = startDxgiCapture(engine, resolution, engine.captureRegion_, engine.sourceOriginX_, engine.sourceOriginY_);
    if (status.isOk()) {
        stopGdiCapture(engine);
        engine.dxgiFallbackActive_ = false;
        engine.dxgiFallbackRetryCount_ = 0;
        engine.nextDxgiRetryTime_ = {};
        logInfo("host capture engine recovered DXGI Desktop Duplication backend");
        return Status::ok();
    }

    engine.dxgiFallbackActive_ = true;
    engine.nextDxgiRetryTime_ = std::chrono::steady_clock::now() + kDxgiFallbackRetryInterval;
    ++engine.dxgiFallbackRetryCount_;
    if (forceLog || engine.dxgiFallbackRetryCount_ == 1 || (engine.dxgiFallbackRetryCount_ % 20) == 0) {
        logWarn("DXGI fallback retry failed: " + status.message());
    }
    return status;
}

Status captureDxgiFrame(CaptureEngine& engine, CapturedFrame& frame) {
    auto* duplication = static_cast<IDXGIOutputDuplication*>(engine.dxgiDuplication_);
    auto* context = static_cast<ID3D11DeviceContext*>(engine.d3dContext_);
    auto* stagingTexture = static_cast<ID3D11Texture2D*>(engine.stagingTexture_);
    if (duplication == nullptr || context == nullptr || stagingTexture == nullptr) {
        return Status::invalidState("DXGI capture backend is not initialized");
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    IDXGIResource* desktopResource = nullptr;
    HRESULT hr = duplication->AcquireNextFrame(1, &frameInfo, &desktopResource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (!engine.capturedRealFrame_) {
            if (engine.memoryDc_ == nullptr) {
                auto gdiStatus = startGdiCapture(engine, protocol::Resolution{frame.width, frame.height, 0});
                if (!gdiStatus.isOk()) {
                    return gdiStatus;
                }
            }
            return captureGdiFrame(engine, frame);
        }
        frame = engine.latestFrame_;
        frame.dirtyRectsKnown = true;
        frame.partialCopyUsed = false;
        frame.captureDirtyRectCount = 0;
        frame.captureDirtyAreaPixels = 0;
        frame.dirtyRects.clear();
        return Status::ok();
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        return Status::unavailable("DXGI_ACCESS_LOST");
    }
    if (FAILED(hr)) {
        return Status::unavailable(hresultText(hr, "AcquireNextFrame"));
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> desktopTexture;
    hr = desktopResource->QueryInterface(IID_PPV_ARGS(&desktopTexture));
    desktopResource->Release();
    if (FAILED(hr)) {
        duplication->ReleaseFrame();
        return Status::unavailable(hresultText(hr, "QueryInterface(ID3D11Texture2D)"));
    }

    populateDxgiDirtyRects(duplication, engine, frame);

    if (shouldUsePartialDxgiCopy(engine, frame)) {
        auto status = copyPartialDxgiFrame(context, stagingTexture, desktopTexture.Get(), frame);
        duplication->ReleaseFrame();
        if (!status.isOk()) {
            return status;
        }
        frame.partialCopyUsed = true;
        engine.capturedRealFrame_ = true;
        return Status::ok();
    }

    context->CopyResource(stagingTexture, desktopTexture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(stagingTexture, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        duplication->ReleaseFrame();
        return Status::unavailable(hresultText(hr, "Map(stagingTexture)"));
    }

    frame.bgra.resize(static_cast<std::size_t>(frame.width) * frame.height * 4);
    scaleBgra(
        static_cast<const std::uint8_t*>(mapped.pData),
        engine.sourceWidth_,
        engine.sourceHeight_,
        mapped.RowPitch,
        frame.bgra.data(),
        frame.width,
        frame.height);

    context->Unmap(stagingTexture, 0);
    duplication->ReleaseFrame();
    frame.partialCopyUsed = false;
    engine.capturedRealFrame_ = true;
    return Status::ok();
}

void appendCursorOverlayDirtyRect(
    CaptureEngine& engine,
    CapturedFrame& frame,
    int left,
    int top,
    int width,
    int height) {
    if (width <= 0 || height <= 0) {
        return;
    }
    appendScaledDirtyRect(
        frame,
        left - kCursorDirtyPaddingPixels,
        top - kCursorDirtyPaddingPixels,
        left + width + kCursorDirtyPaddingPixels,
        top + height + kCursorDirtyPaddingPixels,
        engine.sourceWidth_,
        engine.sourceHeight_);
}

void markCursorOverlayDirty(
    CaptureEngine& engine,
    CapturedFrame& frame,
    bool includeNewCursor,
    int newCursorLeft = 0,
    int newCursorTop = 0,
    int newCursorWidth = 0,
    int newCursorHeight = 0) {
    if (!frame.dirtyRectsKnown) {
        return;
    }
    if (engine.cursorOverlayVisible_) {
        appendCursorOverlayDirtyRect(
            engine,
            frame,
            engine.cursorOverlayLeft_,
            engine.cursorOverlayTop_,
            engine.cursorOverlayWidth_,
            engine.cursorOverlayHeight_);
    }
    if (includeNewCursor) {
        appendCursorOverlayDirtyRect(
            engine,
            frame,
            newCursorLeft,
            newCursorTop,
            newCursorWidth,
            newCursorHeight);
    }
    refreshCaptureDirtyStats(frame);
}

bool overlayWindowsCursor(CaptureEngine& engine, CapturedFrame& frame) {
    if (frame.bgra.empty() || frame.width == 0 || frame.height == 0 ||
        engine.sourceWidth_ == 0 || engine.sourceHeight_ == 0) {
        return false;
    }

    CURSORINFO cursorInfo{};
    cursorInfo.cbSize = sizeof(cursorInfo);
    if (!GetCursorInfo(&cursorInfo)) {
        if (engine.cursorOverlayVisible_) {
            markCursorOverlayDirty(engine, frame, false);
            engine.cursorOverlayVisible_ = false;
            engine.cursorOverlayHandle_ = 0;
        }
        return false;
    }

    // Remote-control software can hide the OS pointer entirely. The viewer
    // also hides its local pointer, so retain a visible desktop pointer in
    // the video without changing any global Windows cursor settings.
    if ((cursorInfo.flags & CURSOR_SHOWING) == 0 || cursorInfo.hCursor == nullptr) {
        cursorInfo.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
        if (cursorInfo.hCursor == nullptr) return false;
    }

    ICONINFO iconInfo{};
    if (!GetIconInfo(cursorInfo.hCursor, &iconInfo)) {
        if (engine.cursorOverlayVisible_) {
            markCursorOverlayDirty(engine, frame, false);
            engine.cursorOverlayVisible_ = false;
            engine.cursorOverlayHandle_ = 0;
        }
        return false;
    }

    BITMAP bitmap{};
    HBITMAP sizeBitmap = iconInfo.hbmColor != nullptr ? iconInfo.hbmColor : iconInfo.hbmMask;
    if (sizeBitmap == nullptr || GetObject(sizeBitmap, sizeof(bitmap), &bitmap) == 0) {
        if (iconInfo.hbmColor != nullptr) {
            DeleteObject(iconInfo.hbmColor);
        }
        if (iconInfo.hbmMask != nullptr) {
            DeleteObject(iconInfo.hbmMask);
        }
        return false;
    }

    const int iconWidth = std::max<LONG>(1, bitmap.bmWidth);
    const int iconHeight = std::max<LONG>(1, iconInfo.hbmColor != nullptr ? bitmap.bmHeight : bitmap.bmHeight / 2);
    if (iconInfo.hbmColor != nullptr) {
        DeleteObject(iconInfo.hbmColor);
    }
    if (iconInfo.hbmMask != nullptr) {
        DeleteObject(iconInfo.hbmMask);
    }

    BITMAPINFO dibInfo{};
    dibInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dibInfo.bmiHeader.biWidth = iconWidth;
    dibInfo.bmiHeader.biHeight = -iconHeight;
    dibInfo.bmiHeader.biPlanes = 1;
    dibInfo.bmiHeader.biBitCount = 32;
    dibInfo.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    if (dc == nullptr) {
        return false;
    }
    HBITMAP dib = CreateDIBSection(dc, &dibInfo, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib == nullptr || bits == nullptr) {
        DeleteDC(dc);
        return false;
    }
    HGDIOBJ oldBitmap = SelectObject(dc, dib);
    auto* pixels = static_cast<std::uint32_t*>(bits);
    std::fill(pixels, pixels + static_cast<std::size_t>(iconWidth) * iconHeight, kCursorKeyColor);
    DrawIconEx(dc, 0, 0, cursorInfo.hCursor, iconWidth, iconHeight, 0, nullptr, DI_NORMAL);
    GdiFlush();

    const int desktopOriginX = engine.captureRegion_ ? engine.sourceOriginX_ : GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int desktopOriginY = engine.captureRegion_ ? engine.sourceOriginY_ : GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int cursorLeft = cursorInfo.ptScreenPos.x - desktopOriginX - static_cast<int>(iconInfo.xHotspot);
    const int cursorTop = cursorInfo.ptScreenPos.y - desktopOriginY - static_cast<int>(iconInfo.yHotspot);
    const auto cursorHandle = reinterpret_cast<std::uintptr_t>(cursorInfo.hCursor);
    const bool cursorIntersects =
        cursorLeft < static_cast<int>(engine.sourceWidth_) &&
        cursorTop < static_cast<int>(engine.sourceHeight_) &&
        cursorLeft + iconWidth > 0 &&
        cursorTop + iconHeight > 0;
    const bool cursorChanged =
        !engine.cursorOverlayVisible_ ||
        engine.cursorOverlayLeft_ != cursorLeft ||
        engine.cursorOverlayTop_ != cursorTop ||
        engine.cursorOverlayWidth_ != iconWidth ||
        engine.cursorOverlayHeight_ != iconHeight ||
        engine.cursorOverlayHandle_ != cursorHandle;
    if (!cursorIntersects) {
        if (engine.cursorOverlayVisible_) {
            markCursorOverlayDirty(engine, frame, false);
        }
        engine.cursorOverlayVisible_ = false;
        engine.cursorOverlayHandle_ = 0;
        SelectObject(dc, oldBitmap);
        DeleteObject(dib);
        DeleteDC(dc);
        return false;
    }

    bool drewCursor = false;
    for (int y = 0; y < iconHeight; ++y) {
        const int sourceY = cursorTop + y;
        if (sourceY < 0 || sourceY >= static_cast<int>(engine.sourceHeight_)) {
            continue;
        }
        const auto frameY = scaleCoordinate(static_cast<std::uint32_t>(sourceY), engine.sourceHeight_, frame.height, false);
        if (frameY >= frame.height) {
            continue;
        }
        for (int x = 0; x < iconWidth; ++x) {
            const auto pixel = pixels[static_cast<std::size_t>(y) * iconWidth + x];
            if (pixel == kCursorKeyColor) {
                continue;
            }
            const int sourceX = cursorLeft + x;
            if (sourceX < 0 || sourceX >= static_cast<int>(engine.sourceWidth_)) {
                continue;
            }
            const auto frameX = scaleCoordinate(static_cast<std::uint32_t>(sourceX), engine.sourceWidth_, frame.width, false);
            if (frameX >= frame.width) {
                continue;
            }

            const auto srcB = static_cast<std::uint8_t>(pixel & 0xFF);
            const auto srcG = static_cast<std::uint8_t>((pixel >> 8) & 0xFF);
            const auto srcR = static_cast<std::uint8_t>((pixel >> 16) & 0xFF);
            auto srcA = static_cast<std::uint8_t>((pixel >> 24) & 0xFF);
            if (srcA == 0) {
                srcA = 255;
            }

            auto* dst = frame.bgra.data() + (static_cast<std::size_t>(frameY) * frame.width + frameX) * 4;
            dst[0] = static_cast<std::uint8_t>((srcB * srcA + dst[0] * (255 - srcA)) / 255);
            dst[1] = static_cast<std::uint8_t>((srcG * srcA + dst[1] * (255 - srcA)) / 255);
            dst[2] = static_cast<std::uint8_t>((srcR * srcA + dst[2] * (255 - srcA)) / 255);
            dst[3] = 255;
            drewCursor = true;
        }
    }

    SelectObject(dc, oldBitmap);
    DeleteObject(dib);
    DeleteDC(dc);
    if (drewCursor && cursorChanged) {
        markCursorOverlayDirty(engine, frame, true, cursorLeft, cursorTop, iconWidth, iconHeight);
    }
    if (drewCursor) {
        static bool loggedFirstOverlay = false;
        if (!loggedFirstOverlay) {
            led::logInfo("Windows cursor composited into captured video frame");
            loggedFirstOverlay = true;
        }
        engine.cursorOverlayVisible_ = true;
        engine.cursorOverlayLeft_ = cursorLeft;
        engine.cursorOverlayTop_ = cursorTop;
        engine.cursorOverlayWidth_ = iconWidth;
        engine.cursorOverlayHeight_ = iconHeight;
        engine.cursorOverlayHandle_ = cursorHandle;
    }
    return drewCursor;
}

Status finalizeCapturedFrame(CaptureEngine& engine, CapturedFrame& frame) {
    frame = engine.latestFrame_;
    if (cursorOverlayEnabled()) {
        overlayWindowsCursor(engine, frame);
    }
    return Status::ok();
}

}  // namespace
#endif

namespace {

Status startCapture(CaptureEngine& engine, const protocol::Resolution& resolution, bool captureRegion, int originX, int originY, std::string deviceName) {
    if (resolution.width == 0 || resolution.height == 0) {
        return Status::invalidArgument("capture resolution must be non-zero");
    }

    engine.running_ = true;
    engine.captureRegion_ = captureRegion;
    engine.capturedRealFrame_ = false;
    engine.dxgiFallbackActive_ = false;
    engine.nextDxgiRetryTime_ = {};
    engine.dxgiFallbackRetryCount_ = 0;
    engine.sourceOriginX_ = originX;
    engine.sourceOriginY_ = originY;
    engine.sourceDeviceName_ = std::move(deviceName);
    engine.sourceWidth_ = resolution.width;
    engine.sourceHeight_ = resolution.height;
    engine.latestFrame_ = CapturedFrame{};
    engine.latestFrame_.width = resolution.width;
    engine.latestFrame_.height = resolution.height;
    engine.latestFrame_.bgra.assign(static_cast<std::size_t>(resolution.width) * resolution.height * 4, 0);
    engine.cursorOverlayVisible_ = false;
    engine.cursorOverlayLeft_ = 0;
    engine.cursorOverlayTop_ = 0;
    engine.cursorOverlayWidth_ = 0;
    engine.cursorOverlayHeight_ = 0;
    engine.cursorOverlayHandle_ = 0;
    engine.startTime_ = std::chrono::steady_clock::now();

#if defined(_WIN32)
    auto dxgiStatus = startDxgiCapture(engine, resolution, captureRegion, originX, originY);
    if (dxgiStatus.isOk()) {
        logInfo("host capture engine started with DXGI Desktop Duplication backend");
        return Status::ok();
    }
    logWarn("DXGI Desktop Duplication unavailable, using temporary GDI capture while retrying DXGI: " + dxgiStatus.message());
    auto gdiStatus = startGdiCapture(engine, resolution);
    if (!gdiStatus.isOk()) {
        engine.running_ = false;
        return gdiStatus;
    }
    engine.dxgiFallbackActive_ = true;
    engine.dxgiFallbackRetryCount_ = 1;
    engine.nextDxgiRetryTime_ = std::chrono::steady_clock::now() + kDxgiFallbackRetryInterval;
    logInfo("host capture engine started with temporary GDI desktop capture backend");
#else
    logInfo("host capture engine started with placeholder D3D11 path");
#endif
    return Status::ok();
}

}  // namespace

Status CaptureEngine::start(const protocol::Resolution& resolution) {
    return startCapture(*this, resolution, false, 0, 0, {});
}

Status CaptureEngine::startRegion(const protocol::Resolution& resolution, int originX, int originY, std::string deviceName) {
    return startCapture(*this, resolution, true, originX, originY, std::move(deviceName));
}

Status CaptureEngine::captureNextFrame(CapturedFrame& frame) {
    if (!running_) {
        return Status::invalidState("cannot capture frame while capture engine is stopped");
    }

    const auto elapsed = std::chrono::steady_clock::now() - startTime_;
    latestFrame_.frameId += 1;
    latestFrame_.timestampUs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());

#if defined(_WIN32)
    if (dxgiCapture_) {
        auto status = captureDxgiFrame(*this, latestFrame_);
        if (!status.isOk()) {
            logWarn("DXGI capture failed, trying to reinitialize Desktop Duplication: " + status.message());
            const auto restartOriginX = sourceOriginX_;
            const auto restartOriginY = sourceOriginY_;
            stopDxgiCapture(*this);
            auto restartStatus = startDxgiCapture(
                *this,
                protocol::Resolution{latestFrame_.width, latestFrame_.height, 0},
                captureRegion_,
                restartOriginX,
                restartOriginY);
            if (restartStatus.isOk()) {
                status = captureDxgiFrame(*this, latestFrame_);
                if (status.isOk()) {
                    markFullFrameDirty(latestFrame_);
                    return finalizeCapturedFrame(*this, frame);
                }
            }
            const auto dxgiFailure = restartStatus.isOk() ? status.message() : restartStatus.message();
            logWarn("DXGI reinitialize failed, using temporary GDI capture while retrying DXGI: " + dxgiFailure);
            auto gdiStatus = startGdiCapture(*this, protocol::Resolution{
                latestFrame_.width,
                latestFrame_.height,
                0,
            });
            if (!gdiStatus.isOk()) {
                return gdiStatus;
            }
            dxgiFallbackActive_ = true;
            dxgiFallbackRetryCount_ = 1;
            nextDxgiRetryTime_ = std::chrono::steady_clock::now() + kDxgiFallbackRetryInterval;
            logInfo("host capture engine switched to temporary GDI desktop capture backend");
        } else {
            return finalizeCapturedFrame(*this, frame);
        }
    }

    if (!dxgiCapture_ && dxgiFallbackActive_ && std::chrono::steady_clock::now() >= nextDxgiRetryTime_) {
        const auto retryStatus = retryDxgiCapture(*this, protocol::Resolution{latestFrame_.width, latestFrame_.height, 0}, false);
        if (retryStatus.isOk()) {
            auto status = captureDxgiFrame(*this, latestFrame_);
            if (status.isOk()) {
                markFullFrameDirty(latestFrame_);
                return finalizeCapturedFrame(*this, frame);
            }
            logWarn("DXGI capture failed immediately after recovery: " + status.message());
        }
    }

    auto gdiStatus = captureGdiFrame(*this, latestFrame_);
    if (!gdiStatus.isOk()) {
        return gdiStatus;
    }

    return finalizeCapturedFrame(*this, frame);
#else
    frame = latestFrame_;
    return Status::ok();
#endif
}

Status CaptureEngine::stop() {
    running_ = false;
#if defined(_WIN32)
    stopDxgiCapture(*this);
    stopGdiCapture(*this);
    dxgiFallbackActive_ = false;
    nextDxgiRetryTime_ = {};
    dxgiFallbackRetryCount_ = 0;
#endif
    logInfo("host capture engine stopped");
    return Status::ok();
}

bool CaptureEngine::isRunning() const {
    return running_;
}

CapturedFrame CaptureEngine::latestFrame() const {
    return latestFrame_;
}

}  // namespace led::host
