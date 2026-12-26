// The title's achievement pictures inside ImGui's font texture, which every renderer already has bound
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <imgui.h>

#include "app/app.h"
#include "core/log.h"
#include "xam/achievements.h"

namespace app {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kTexelBytes = 4;
constexpr UINT kMaxSide = 256;  // the console's are 64

struct Picture {
    UINT width = 0;
    UINT height = 0;
    std::vector<uint8_t> rgba;
    int rect = 0;  // of the font atlas
};
std::map<uint32_t, PictureCorners> g_corners;  // by the SPA's image id

bool Decode(IWICImagingFactory* wic, std::vector<uint8_t> png, Picture& out) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> rgba;
    if (png.empty()) return false;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(png.data(), DWORD(png.size()));
    if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppRGBA, frame.Get(), &rgba);
    if (SUCCEEDED(hr)) hr = rgba->GetSize(&out.width, &out.height);
    if (FAILED(hr) || !out.width || !out.height || out.width > kMaxSide || out.height > kMaxSide) return false;
    UINT pitch = out.width * kTexelBytes;
    out.rgba.resize(size_t(pitch) * out.height);
    return SUCCEEDED(rgba->CopyPixels(nullptr, pitch, UINT(out.rgba.size()), out.rgba.data()));
}

std::map<uint32_t, Picture> DecodeAll() {
    std::map<uint32_t, Picture> out;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr)) return out;
    for (const xam::Achievement& a : xam::Achievements()) {
        Picture picture;
        if (Decode(wic.Get(), xam::AchievementImage(a.image), picture)) out[a.image] = std::move(picture);
    }
    return out;
}

}  // namespace

void LoadAchievementPictures() {
    std::map<uint32_t, Picture> pictures = DecodeAll();
    LOGR("achievements: %zu pictures", pictures.size());
    if (pictures.empty()) return;
    std::lock_guard lock(UiLock());
    ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
    for (auto& [image, p] : pictures) p.rect = atlas.AddCustomRectRegular(int(p.width), int(p.height));
    unsigned char* texels = nullptr;
    int width = 0;
    int height = 0;
    atlas.GetTexDataAsRGBA32(&texels, &width, &height);  // packs the texture; the renderers get these same texels
    for (const auto& [image, p] : pictures) {
        const ImFontAtlasCustomRect& rect = *atlas.GetCustomRectByIndex(p.rect);
        size_t pitch = size_t(p.width) * kTexelBytes;
        for (UINT y = 0; y < p.height; y++) {
            size_t to = (size_t(rect.Y + y) * size_t(width) + rect.X) * kTexelBytes;
            std::memcpy(texels + to, p.rgba.data() + y * pitch, pitch);
        }
        g_corners[image] = {float(rect.X) / float(width), float(rect.Y) / float(height),
                            float(rect.X + p.width) / float(width), float(rect.Y + p.height) / float(height)};
    }
}

bool AchievementPicture(uint32_t image, PictureCorners& out) {
    auto it = g_corners.find(image);
    if (it == g_corners.end()) return false;
    out = it->second;
    return true;
}

}  // namespace app
