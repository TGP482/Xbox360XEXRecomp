// Which renderer draws: the one the setting names, Direct3D 12 for a title that extends it
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/ext.h"
#include "kernel/kernel.h"

namespace gpu {

namespace {

constexpr wchar_t kNoRenderer[] =
    L"No renderer could be started. "
    L"Make sure your graphics card supports Direct3D 12, Direct3D 11 or Vulkan and its driver is up to date.";

}  // namespace

app::Renderer Renderer(app::Renderer setting) { return g_extension ? app::Renderer::D3D12 : setting; }

std::unique_ptr<Backend> CreateRenderer(app::Renderer setting) {
    switch (Renderer(setting)) {
        case app::Renderer::D3D12: return CreateBackend();
        case app::Renderer::D3D11: return CreateD3D11Backend();
        default: return nullptr;
    }
}

void NoRenderer() {
    LOGE("Renderer: none could be started");
    // no owner window: this runs on the title's thread and the window may already be fullscreen over the box
    MessageBoxW(nullptr, kNoRenderer, app::kGame.short_title, MB_ICONERROR | MB_TOPMOST);
    kernel::Shutdown(1);
}

}  // namespace gpu
