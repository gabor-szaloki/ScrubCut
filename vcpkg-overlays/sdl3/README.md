# SDL3 overlay port

The `sdl3` port of the pinned vcpkg submodule (3.4.10) with two patches added, one for
each GPU API that the app draws with.

## What differs

- `1000-d3d12-import-textures.patch` (Windows) and `1001-metal-import-iosurface.patch`
  (macOS), and their lines in the `PATCHES` list of `portfile.cmake`. Nothing else;
  `diff -r ../../vcpkg/ports/sdl3 .` shows it.

Each patch only changes one file, `src/gpu/d3d12/SDL_gpu_d3d12.c` or
`src/gpu/metal/SDL_gpu_metal.m`, and only does something when these properties are used.
They are ours, not SDL's:

| Property | Where | Meaning |
| --- | --- | --- |
| `SDL.gpu.device.d3d12.device` | `SDL_GetGPUDeviceProperties`, read | The `ID3D12Device` SDL draws with. |
| `SDL.gpu.texture.create.d3d12.texture` | `SDL_GPUTextureCreateInfo::props` | An `ID3D12Resource` to use instead of creating a texture. SDL adds its own reference. |
| `SDL.gpu.texture.create.d3d12.plane` | `SDL_GPUTextureCreateInfo::props` | Which plane of it to sample: 0 is Y, 1 is UV. |
| `SDL.gpu.device.metal.device` | `SDL_GetGPUDeviceProperties`, read | The `id<MTLDevice>` SDL draws with. |
| `SDL.gpu.texture.create.metal.iosurface` | `SDL_GPUTextureCreateInfo::props` | An `IOSurfaceRef` to use instead of creating a texture. SDL keeps it, and marks it as in use, until it destroys the texture. |
| `SDL.gpu.texture.create.metal.plane` | `SDL_GPUTextureCreateInfo::props` | Which plane of it to sample: 0 is Y, 1 is UV. |

## Why

FFmpeg decodes to D3D12 textures or IOSurfaces in GPU memory. SDL has no way to sample a
texture that it didn't create, so without this every frame has to be copied to another
texture, on Windows by way of system memory.

The app uses it in `src/ui/VideoTexture.cpp` (`Import`) and `src/core/HWDecode.cpp`
(`SetRenderDevice`, `CanDrawDirectly`). If the device property is missing, as with an
unpatched SDL, the app copies the frames and everything still works, just slower. So a
forgotten patch shows no error: check for it as described below.

## What the patches rely on

Check these when SDL's code has changed. On both:

- `SDL_ReleaseGPUTexture` only releases the texture once no command buffer uses it.
- The app never uploads to these textures or cycles them. Cycling would create a second
  SDL texture for the same memory.

On D3D12:

- Textures that can only be sampled (`SDL_GPU_TEXTUREUSAGE_SAMPLER` alone) get no barrier
  before a draw. The decoder's textures rest in `D3D12_RESOURCE_STATE_COMMON`, and D3D12
  promotes them to a readable state and back by itself.
- SDL doesn't wait for the decoder, and the decoder doesn't wait for SDL. The app does
  both: `HWDecode::WaitDecoded` before drawing, and `VideoTexture::RetireImported` before
  the decoder may reuse a texture.

On Metal:

- `METAL_INTERNAL_DestroyTextureContainer` is the only place that destroys these textures.
- VideoToolbox hands out finished frames, so there is no wait before drawing. It reuses a
  surface once nobody marks it as in use (`IOSurfaceIncrementUseCount`). Holding on to the
  surface or its `MTLTexture` doesn't prevent that.
- Apple's GPUs take surfaces as shared textures, others only as managed ones. The latter
  wasn't tested, for lack of an Intel Mac.

## Upgrading SDL

When the vcpkg submodule gets a newer `sdl3` port:

1. Look whether SDL can now use existing textures: search `include/SDL3/SDL_gpu.h` for
   `SDL_PROP_GPU_TEXTURE_CREATE_` properties that take a D3D12 resource or an IOSurface. It
   must also let you choose the plane, and for D3D12 tell you its device. If so, use those
   in the two files above and delete the patch, or this folder if neither is needed. As of
   December 2026, SDL's main branch can't do it (see SDL issue 12617).
2. Otherwise replace everything here except this file and the `100x-` patches with the new
   port, and add the patches to `PATCHES` again.
3. If one doesn't apply, redo it. They are a few small changes, marked `ScrubCut` in the
   code. D3D12:
   - `D3D12_INTERNAL_CreateTexture`: if the texture property is set, `AddRef` that resource
     instead of calling `CreateCommittedResource`.
   - Same function, view of a plain 2D texture: `PlaneSlice` from the plane property.
   - `D3D12_CreateDevice`: set the device property in `renderer->props`.

   Metal:
   - `METAL_INTERNAL_CreateTexture`: if the surface property is set, create the texture
     with `newTextureWithDescriptor:iosurface:plane:`, raise the surface's use count and
     remember that in `MetalTexture`.
   - `METAL_INTERNAL_DestroyTextureContainer`: lower it again.
   - `METAL_CreateDevice`: set the device property in `renderer->props`.

Then check that it works:

- Play an H.264 file with Hardware Decoding set to On, and again with `-copyframes`. They
  must look the same. In a Tracy capture (see `CLAUDE.md`), the first run has
  `VideoTexture::Import` zones and the second one has `VideoTexture::CopyPlanes`.
- Run with `-gpudebug` and look for D3D12 or Metal errors in the log while playing and
  scrubbing.
