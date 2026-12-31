# SDL3 overlay port

The `sdl3` port of the pinned vcpkg submodule (3.4.10) with one patch added.

## What differs

- `1000-d3d12-import-textures.patch`, and its line in the `PATCHES` list of
  `portfile.cmake`. Nothing else; `diff -r ../../vcpkg/ports/sdl3 .` shows it.

The patch only changes `src/gpu/d3d12/SDL_gpu_d3d12.c`, and only does something when these
properties are used. They are ours, not SDL's:

| Property | Where | Meaning |
| --- | --- | --- |
| `SDL.gpu.device.d3d12.device` | `SDL_GetGPUDeviceProperties`, read | The `ID3D12Device` SDL draws with. |
| `SDL.gpu.texture.create.d3d12.texture` | `SDL_GPUTextureCreateInfo::props` | An `ID3D12Resource` to use instead of creating a texture. SDL adds its own reference. |
| `SDL.gpu.texture.create.d3d12.plane` | `SDL_GPUTextureCreateInfo::props` | Which plane of it to sample: 0 is Y, 1 is UV. |

## Why

FFmpeg decodes to D3D12 textures in GPU memory. SDL has no way to sample a texture that it
didn't create, so without this every frame has to be copied to system memory and back.

The app uses it in `src/ui/VideoTexture.cpp` (`Import`) and `src/core/HWDecode.cpp`
(`SetRenderDevice`, `CanDrawDirectly`). If the device property is missing, as with an
unpatched SDL, the app copies the frames and everything still works, just slower. So a
forgotten patch shows no error: check for it as described below.

## What the patch relies on

Check these when SDL's D3D12 code has changed:

- Textures that can only be sampled (`SDL_GPU_TEXTUREUSAGE_SAMPLER` alone) get no barrier
  before a draw. The decoder's textures rest in `D3D12_RESOURCE_STATE_COMMON`, and D3D12
  promotes them to a readable state and back by itself.
- `SDL_ReleaseGPUTexture` only releases the resource once no command buffer uses it.
- The app never uploads to these textures or cycles them. Cycling would create a second
  SDL texture for the same resource.

SDL doesn't wait for the decoder, and the decoder doesn't wait for SDL. The app does both:
`HWDecode::WaitDecoded` before drawing, and `VideoTexture::RetireImported` before the
decoder may reuse a texture.

## Upgrading SDL

When the vcpkg submodule gets a newer `sdl3` port:

1. Look whether SDL can now use existing textures: search `include/SDL3/SDL_gpu.h` for
   `SDL_PROP_GPU_TEXTURE_CREATE_` properties that take a D3D12 resource. It must also let
   you choose the plane, and tell you its device. If so, use those in the two files above
   and delete this folder. As of December 2026, SDL's main branch can't do it (see SDL issue
   12617).
2. Otherwise replace everything here except this file and the `1000-` patch with the new
   port, and add the patch to `PATCHES` again.
3. If it doesn't apply, redo it. It's three small changes, marked `ScrubCut:` in the patch:
   - `D3D12_INTERNAL_CreateTexture`: if the texture property is set, `AddRef` that resource
     instead of calling `CreateCommittedResource`.
   - Same function, view of a plain 2D texture: `PlaneSlice` from the plane property.
   - `D3D12_CreateDevice`: set the device property in `renderer->props`.

Then check that it works:

- Play an H.264 file with Hardware Decoding set to On, and again with `-copyframes`. They
  must look the same. In a Tracy capture (see `CLAUDE.md`), the first run has
  `VideoTexture::Import` zones and the second one has `VideoTexture::CopyPlanes`.
- Run with `-gpudebug` and look for D3D12 errors in the log while playing and scrubbing.
