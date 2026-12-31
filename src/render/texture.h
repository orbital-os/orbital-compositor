// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_RENDER_TEXTURE_H_
#define ORBITAL_RENDER_TEXTURE_H_

#include <cstdint>
#include "base/geometry.h"


namespace orbital::render {

class SyncFence;

// In increasing address order; wl_shm's ARGB8888 is Bgra8888 here. Alpha is
// premultiplied.
enum class PixelFormat {
    Rgba8888,
    Rgbx8888,
    Bgra8888,
    Bgrx8888,
};

inline bool pixelFormatHasAlpha(PixelFormat format)
{
    return format == PixelFormat::Rgba8888 || format == PixelFormat::Bgra8888;
}

// DMA-BUF imports never do: EGL knows the DRM fourcc.
inline bool pixelFormatIsBgr(PixelFormat format)
{
    return format == PixelFormat::Bgra8888 || format == PixelFormat::Bgrx8888;
}

class Texture
{
public:
    virtual ~Texture() = default;
    virtual base::Size size() const = 0;

    virtual PixelFormat format() const { return PixelFormat::Rgba8888; }

    // What to draw in its place, and the fence that draw waits on.
    struct Sampled {
        // Null while there is nothing to draw.
        Texture *texture = nullptr;
        const SyncFence *ready = nullptr;
    };

    // `drawn` guards the contents. A texture whose contents this GPU cannot read
    // copies them here, so a buffer that is only scanned out is never copied.
    virtual Sampled sampled(const SyncFence &drawn) { return {this, &drawn}; }

    // The storage it stands for holds a new frame.
    virtual void contentsReplaced() { }

    // Set by whoever filled it when every texel is opaque.
    bool contentOpaque = false;
    // A string literal, for the debug service's memory report.
    const char *label = nullptr;
};

inline std::unique_ptr<Texture> labelled(std::unique_ptr<Texture> texture, const char *label)
{
    if (texture)
        texture->label = label;
    return texture;
}

} // namespace orbital::render

#endif // ORBITAL_RENDER_TEXTURE_H_
