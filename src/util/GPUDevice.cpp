#include "util/GPUDevice.h"
#include "util/CommandLine.h"
#include "util/Profiler.h"

#include <SDL3/SDL.h>

// The D3D12 fewer-resource-slots property drops the Tier-2 resource-binding
// requirement (supports older GPUs like Intel Haswell/Broadwell); legal
// because we bind no storage resources. DXBC (SM 5.x) rather than DXIL: our
// shaders don't need SM6, DXBC works on all D3D12 hardware, and declaring DXIL
// would force SDL's D3D12 driver probe to create a throwaway device just to
// check SM6 support — another ~250 ms on drivers where that is slow. With DXBC
// + fewer-resource-slots, the probe is skipped entirely on Windows 11.
//
// GPU API validation: on in debug builds, off in release, overridable with
// -gpudebug / -nogpudebug (the latter wins if both are passed).
SDL_GPUDevice* CreateGPUDevice() {
    PROFILE_SCOPE();
#ifdef NDEBUG
    bool gpuDebug = false;
#else
    bool gpuDebug = true;
#endif
    if (CommandLine::Get().HasFlag("-gpudebug"))
        gpuDebug = true;
    if (CommandLine::Get().HasFlag("-nogpudebug"))
        gpuDebug = false;

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXBC_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN, true);
    SDL_SetBooleanProperty(props,
        SDL_PROP_GPU_DEVICE_CREATE_D3D12_ALLOW_FEWER_RESOURCE_SLOTS_BOOLEAN, true);
    // Always set explicitly: SDL defaults debug mode to true when unset.
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, gpuDebug);
    SDL_GPUDevice* device = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);
    return device;
}
