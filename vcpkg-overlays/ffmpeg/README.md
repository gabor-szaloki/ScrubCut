# FFmpeg overlay port

The `ffmpeg` port of the pinned vcpkg submodule (8.1.2) with two patches added.

## What differs

- `1000-videotoolbox-no-opengl-surfaces.patch`
- `1001-videotoolbox-several-frames-at-once.patch`
- Their lines in the `PATCHES` list of `portfile.cmake`

Nothing else; `diff -r ../../vcpkg/ports/ffmpeg .` shows it. The patches don't depend on
each other, and only change code that's compiled on macOS. The second one also declares a
function in `libavcodec/videotoolbox.h`, which gets installed on Windows but isn't used.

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

## Upgrading FFmpeg

When the vcpkg submodule gets a newer `ffmpeg` port:

1. Look at `libavcodec/videotoolbox.c` of the new version. If it no longer sets
   `kCVPixelBufferIOSurfaceOpenGLTextureCompatibilityKey` on macOS, or has an option for it,
   drop the first patch (and use the option). If `VTDecompressionSessionDecodeFrame` is
   called with `kVTDecodeFrame_EnableAsynchronousDecompression`, FFmpeg may have its own way
   to do what the second one does. Without patches, delete this folder.
2. Otherwise replace everything here except this file and the patches with the new port, and
   add the patches to `PATCHES` again.
3. If the first doesn't apply, redo it: remove the `CFDictionarySetValue` call for that key
   in `videotoolbox_buffer_attributes_create`.
4. If the second doesn't apply, the parts to put back are: the `async` field of `VTContext`;
   the structs and functions before `videotoolbox_buffer_release`; `ref->task` wherever
   `ref->pixbuf` is used; waiting for the frames in `videotoolbox_stop`; the branch for
   `sourceFrameRefCon` in the callback; `videotoolbox_session_decode_frame_async`, and its
   call in `ff_videotoolbox_common_end_frame`. The build fails without the wait function.
5. On a Mac, check the first one: `nm -u ScrubCut | grep OpenGLTextureCompatibility` prints
   nothing. For the second, play a 4K HEVC file at 8x: a M4 keeps up, but gets to about 60%
   without the patch. Also compare the pictures with software decoding, and check that a
   failure in the middle (have the callback report one) doesn't skip or repeat frames.

To see whether the first still makes a difference, time seeks in an 8-bit HEVC file on a Mac
with Hardware Decoding set to On, with and without it. It was about twice as fast on an M4.
