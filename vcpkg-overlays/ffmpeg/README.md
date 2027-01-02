# FFmpeg overlay port

The `ffmpeg` port of the pinned vcpkg submodule (8.1.2) with five patches added.

## What differs

- `1000-videotoolbox-no-opengl-surfaces.patch`
- `1001-videotoolbox-several-frames-at-once.patch`
- `1002-d3d12va-hevc-422-10bit.patch`
- `1003-d3d12va-more-slices.patch`
- `1004-d3d12va-coded-size.patch`
- Their lines in the `PATCHES` list of `portfile.cmake`

Nothing else; `diff -r ../../vcpkg/ports/ffmpeg .` shows it. The patches don't depend on
each other, except that the last one needs the third to apply. The first two only change
code that's compiled on macOS, the other three code that's compiled on Windows. The second one also declares a function in
`libavcodec/videotoolbox.h`, which gets installed on Windows but isn't used.

## Why

### 1000: no OpenGL surfaces

On macOS, FFmpeg asks VideoToolbox for surfaces that OpenGL can use
(`kCVPixelBufferIOSurfaceOpenGLTextureCompatibilityKey`). Apple's decoder doesn't write
8-bit video in such a layout, so VideoToolbox converts every picture, which takes about as
long as decoding it. ScrubCut doesn't use OpenGL. FFmpeg has no option for it, up to and
including 9.1 and the master branch of December 2026.

### 1001: several frames at once

FFmpeg gives VideoToolbox one frame and waits for it before it goes on to the next. Most of
that time nothing is being decoded. With up to four frames at once, 4K files decode about
twice as fast, which shows in seeks, scrubbing and playback at 8x.

So the decoder returns frames that aren't finished. `av_videotoolbox_wait_frame()`, which
the patch adds, waits for one and tells whether decoding it worked. Until then `data[3]` is
NULL, so **every** user of VideoToolbox frames has to call it first; in ScrubCut that's
`HWDecode::WaitDecoded`. How it works:

- The first frame of a session is still waited for, as it tells the surfaces' size and format.
- Once a frame fails, all later ones of that session are reported as failed too, without
  decoding them. They could refer to it, and `VideoDecoder` replays them in software anyway.
- Failures to start decoding are only reported by the wait as well. Else the codec would
  report them before those of earlier frames.
- `VTTask` and `VTAsync` are reference counted, since frames can outlive the session, and
  callbacks can come after a frame was freed.

### 1002: HEVC 4:2:2 10-bit on Windows

Cameras and NVIDIA's encoder can record HEVC in 4:2:2 10-bit, which is slow to decode in
software. Recent GPUs decode it, and D3D12 has a profile for it, but FFmpeg's D3D12 decoder
only does 4:2:0, up to and including 9.1 and the master branch of January 2027. The patch:

- offers D3D12 for this format, with the profile `HEVC_MAIN10_422`. If the driver doesn't
  have it, opening the decoder fails and the app decodes in software;
- passes the driver the range extension parameters (`DXVA_PicParams_HEVC_RangeExt`) that
  this profile needs. Other profiles still get the shorter struct;
- adds the format of the decoded pictures, `AV_PIX_FMT_Y210`, including copying them to
  system memory. It's packed (Y0 U Y1 V, 16 bits each), so there's only one plane.

It needs a Windows SDK that has the struct and the profile; 10.0.26100 does. 8-bit and
12-bit 4:2:2, and 4:4:4, have profiles too, but aren't supported.

### 1003: more slices on Windows

Encoders can split a picture into any number of slices, and some limit their size so that
each fits into a network packet. FFmpeg's D3D12 decoder passes on at most 32 per picture for
H.264 and 256 for HEVC, and leaves out the others without reporting an error, so the rest of
the picture stays black until the next keyframe. The patch raises the limit for H.264 to
4096. Above the limits, decoding now fails, and the app goes on in software.

### 1004: textures of the coded size on Windows

Video is coded in blocks, and what's too much gets cropped off. FFmpeg makes the textures for
D3D12 only as large as the cropped picture, but the GPU decodes all of it. NVIDIA's driver
puts up with a few rows missing, as in 1080p (coded as 1088). With more, it removes the
device, which SDL draws with too. NVIDIA's own encoder makes such files: 4K HEVC with 2176
rows. The patch uses the coded size, as FFmpeg does for DXVA2 and NVDEC, also for the rows
when copying a frame to system memory. So a texture can be larger than its `AVFrame`, whose
`crop_left` and `crop_top` tell where the picture starts.

## Upgrading FFmpeg

When the vcpkg submodule gets a newer `ffmpeg` port:

1. Look at `libavcodec/videotoolbox.c` of the new version. If it no longer sets
   `kCVPixelBufferIOSurfaceOpenGLTextureCompatibilityKey` on macOS, or has an option for it,
   drop the first patch (and use the option). If `VTDecompressionSessionDecodeFrame` is
   called with `kVTDecodeFrame_EnableAsynchronousDecompression`, FFmpeg may have its own way
   to do what the second one does. If `libavcodec/d3d12va_hevc.c` mentions `RangeExt` or
   `422`, drop the third, and check that frames are still `AV_PIX_FMT_Y210`. The fourth is needed
   as long as `d3d12va_h264.c` uses `MAX_SLICES` from `h264dec.h`, and the fifth as long as
   `ff_d3d12va_common_frame_params` uses `avctx->width`. Without patches, delete
   this folder.
2. Otherwise replace everything here except this file and the patches with the new port, and
   add the patches to `PATCHES` again.
3. If the first doesn't apply, redo it: remove the `CFDictionarySetValue` call for that key
   in `videotoolbox_buffer_attributes_create`.
4. If the second doesn't apply, the parts to put back are: the `async` field of `VTContext`;
   the structs and functions before `videotoolbox_buffer_release`; `ref->task` wherever
   `ref->pixbuf` is used; waiting for the frames in `videotoolbox_stop`; the branch for
   `sourceFrameRefCon` in the callback; `videotoolbox_session_decode_frame_async`, and its
   call in `ff_videotoolbox_common_end_frame`. The build fails without the wait function.
5. If the third doesn't apply, the parts to put back are: `AV_PIX_FMT_D3D12` for
   `AV_PIX_FMT_YUV422P10` in `get_format` of `hevcdec.c`; `sw_format` in
   `ff_d3d12va_common_frame_params`; the profile and parameters in `d3d12va_hevc.c`; Y210 in
   `supported_formats` and `d3d12va_transfer_data` of `hwcontext_d3d12va.c`. Check it on a GPU
   that supports the format: the tooltip in the Media menu must say hardware decoding, and
   the picture must look the same as with Off, and with `-copyframes`.
6. On a Mac, check the first one: `nm -u ScrubCut | grep OpenGLTextureCompatibility` prints
   nothing. For the second, play a 4K HEVC file at 8x: a M4 keeps up, but gets to about 60%
   without the patch. Also compare the pictures with software decoding, and check that a
   failure in the middle (have the callback report one) doesn't skip or repeat frames.

To see whether the first still makes a difference, time seeks in an 8-bit HEVC file on a Mac
with Hardware Decoding set to On, with and without it. It was about twice as fast on an M4.
