#pragma once

#include <SDL3/SDL_gpu.h>

// Create the SDL_GPU device, shared by the app and headless exports. Needs
// SDL's video subsystem, but no window. Returns nullptr on failure (see
// SDL_GetError()). Safe to call off the main thread.
SDL_GPUDevice* CreateGPUDevice();
