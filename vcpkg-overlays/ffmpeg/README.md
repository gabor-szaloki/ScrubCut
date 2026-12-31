# FFmpeg overlay port

The `ffmpeg` port of the pinned vcpkg submodule (8.1.2) with one patch added.

## What differs

- `1000-videotoolbox-no-opengl-surfaces.patch`, and its line in the `PATCHES` list of
  `portfile.cmake`. Nothing else; `diff -r ../../vcpkg/ports/ffmpeg .` shows it.

The patch only changes macOS. Windows builds are the same as without it.

## Why

On macOS, FFmpeg asks VideoToolbox for surfaces that OpenGL can use
(`kCVPixelBufferIOSurfaceOpenGLTextureCompatibilityKey`). Apple's decoder doesn't write
8-bit video in such a layout, so VideoToolbox converts every picture, which takes about as
long as decoding it. ScrubCut doesn't use OpenGL. FFmpeg has no option for it, up to and
including 9.1 and the master branch of December 2026.

## Upgrading FFmpeg

When the vcpkg submodule gets a newer `ffmpeg` port:

1. Look for the key in `libavcodec/videotoolbox.c` of the new version. If FFmpeg no longer
   sets it on macOS, or has an option for it, delete this folder (and use the option).
2. Otherwise replace everything here except this file and the patch with the new port, and
   add the patch to `PATCHES` again. If it doesn't apply, redo it: remove the
   `CFDictionarySetValue` call for that key in `videotoolbox_buffer_attributes_create`.
3. On a Mac, check that it works: `nm -u ScrubCut | grep OpenGLTextureCompatibility`
   prints nothing.

To see whether it still makes a difference, time seeks in an 8-bit HEVC file on a Mac with
Hardware Decoding set to On, with and without the patch. It was about twice as fast on an M4.
