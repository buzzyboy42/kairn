// Kairn RHI: Direct3D 12 backend (Windows), milestone M8.
// Not written yet: this placeholder lets the rest of the engine build and link on Windows (the Windows build on
// GitHub Actions checks that on every push). createD3D12Device reports that the backend is missing.
#include "rhi/rhi.h"

#include <SDL3/SDL.h>

namespace kairn::rhi {

std::unique_ptr<Device> createD3D12Device(SDL_Window* window, std::string& error) {
    (void)window;
    error = "the Direct3D 12 backend is not written yet (milestone M8, engine/rhi/d3d12/d3d12_device.cpp); "
            "Kairn renders only on macOS for now";
    return nullptr;
}

} // namespace kairn::rhi
