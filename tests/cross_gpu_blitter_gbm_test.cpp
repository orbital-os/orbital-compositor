// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/cross_gpu_blitter.h"

#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <gtest/gtest.h>
#include <xf86drm.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <thread>
#include <vector>

#include "backend/drm/drm_framebuffer.h"
#include "core/scoped_fd.h"
#include "fake_drm_device.h"
#include "render/egl_renderer.h"

using namespace orbital;
using backend::CrossGpuBlitter;

namespace {

// Not constexpr: the timing test uses a full screen.
base::Size kSize(320, 200);
using Pixel = std::array<uint8_t, 3>;

struct Gpu {
    ScopedFd fd;
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> gbm {nullptr, gbm_device_destroy};
    std::unique_ptr<render::EglRenderer> renderer;

    bool open(const char *path)
    {
        fd = ScopedFd(::open(path, O_RDWR | O_CLOEXEC));
        if (!fd.isValid())
            return false;
        gbm.reset(gbm_create_device(fd.get()));
        if (gbm)
            renderer = render::EglRenderer::create(gbm.get(), DRM_FORMAT_XRGB8888);
        return renderer != nullptr;
    }
};

struct Surface {
    Gpu &gpu;
    gbm_surface *surface;
    std::unique_ptr<render::EglRenderTarget> target;

    Surface(Gpu &owner, uint32_t flags)
        : gpu(owner)
        , surface(gbm_surface_create(owner.gbm.get(), kSize.width(), kSize.height(),
                                     DRM_FORMAT_XRGB8888, flags))
        , target(surface ? owner.renderer->createTarget(surface, kSize) : nullptr)
    {
    }

    ~Surface()
    {
        gpu.renderer->releaseTarget(target.get());
        target.reset();
        if (surface)
            gbm_surface_destroy(surface);
    }
};

struct Frame {
    gbm_bo *bo = nullptr;
    CrossGpuBlitter::Result copy;
};

class CrossGpuBlitterGbm : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const char *source = std::getenv("ORBITAL_TEST_DRM_DEVICE");
        const char *scanout = std::getenv("ORBITAL_TEST_SCANOUT_DEVICE");
        if (!source || !scanout)
            GTEST_SKIP() << "Set ORBITAL_TEST_DRM_DEVICE and ORBITAL_TEST_SCANOUT_DEVICE to the "
                            "nodes of two GPUs";
        ASSERT_TRUE(m_source.open(source));
        ASSERT_TRUE(m_scanout.open(scanout));
        for (const auto &[format, modifiers] : m_scanout.renderer->dmaBufFormats())
            if (format == DRM_FORMAT_XRGB8888)
                m_modifiers.assign(modifiers.begin(), modifiers.end());
        m_blitter = CrossGpuBlitter::create(m_scanout.fd.get(), DRM_FORMAT_XRGB8888);
        ASSERT_TRUE(m_blitter);
    }

    // The top left quarter in `corner`, the rest in `rest`.
    Frame draw(Surface &surface, const Pixel &corner, const Pixel &rest, bool fences)
    {
        Frame frame;
        auto &renderer = *m_source.renderer;
        renderer.setOutputContext({"source", base::Rect(kSize), kSize, 1, 0, 0});
        if (!renderer.beginFrame(surface.target.get()))
            return frame;
        const auto fill = [](const Pixel &color) {
            glClearColor(color[0] / 255.f, color[1] / 255.f, color[2] / 255.f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        };
        glDisable(GL_SCISSOR_TEST);
        fill(rest);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, kSize.height() / 2, kSize.width() / 2, kSize.height() / 2);
        fill(corner);
        glDisable(GL_SCISSOR_TEST);
        render::SyncFence drawn;
        if (fences)
            drawn = renderer.createReleaseFence();
        if (!renderer.endFrame())
            return frame;
        if (!drawn.isValid())
            glFinish();
        frame.bo = gbm_surface_lock_front_buffer(surface.surface);
        if (!frame.bo)
            return frame;
        const EGLContext context = eglGetCurrentContext();
        const EGLSurface current = eglGetCurrentSurface(EGL_DRAW);
        m_device.addFramebufferCalls.clear();
        frame.copy = m_blitter->blit(&m_device, surface.surface, frame.bo, kSize, m_modifiers,
                                     drawn, fences);
        EXPECT_EQ(context, eglGetCurrentContext());
        EXPECT_EQ(current, eglGetCurrentSurface(EGL_DRAW));
        if (!m_device.addFramebufferCalls.empty() && frame.copy.framebuffer)
            m_buffers[frame.copy.framebuffer->id()] = m_device.addFramebufferCalls.back();
        return frame;
    }

    void release(Surface &surface, Frame &frame)
    {
        if (frame.copy.release)
            frame.copy.release();
        if (frame.bo)
            gbm_surface_release_buffer(surface.surface, frame.bo);
        frame = {};
    }

    // Read by the scanout GPU, whose layout only it understands.
    void expectShows(const Frame &frame, const Pixel &corner, const Pixel &rest)
    {
        ASSERT_TRUE(frame.copy.framebuffer);
        if (frame.copy.acquireFence)
            ASSERT_TRUE(frame.copy.acquireFence->wait(1000));
        const auto &params = m_buffers.at(frame.copy.framebuffer->id());
        render::DmaBufAttributes attributes;
        attributes.size = kSize;
        attributes.format = params.format;
        attributes.modifier = params.modifier;
        for (size_t i = 0; i < params.planeCount; ++i) {
            int fd = -1;
            ASSERT_EQ(0, drmPrimeHandleToFD(m_scanout.fd.get(), params.handles[i], DRM_CLOEXEC, &fd));
            attributes.planes.push_back({ScopedFd(fd), params.offsets[i], params.strides[i]});
        }
        auto &renderer = *m_scanout.renderer;
        Surface readback(m_scanout, GBM_BO_USE_RENDERING);
        if (!readback.target) {
            readback.surface = gbm_surface_create_with_modifiers(
                    m_scanout.gbm.get(), kSize.width(), kSize.height(), DRM_FORMAT_XRGB8888,
                    m_modifiers.data(), unsigned(m_modifiers.size()));
            ASSERT_TRUE(readback.surface);
            readback.target = renderer.createTarget(readback.surface, kSize);
        }
        ASSERT_TRUE(readback.target);
        renderer.setOutputContext({"readback", base::Rect(kSize), kSize, 1, 0, 0});
        ASSERT_TRUE(renderer.beginFrame(readback.target.get()));
        auto texture = renderer.importDmaBuf(attributes);
        ASSERT_TRUE(texture);
        static_cast<render::Renderer &>(renderer).drawTexture(texture.get(), base::Rect(kSize));
        const auto at = [](int x, int y) {
            uint8_t rgba[4] = {};
            glReadPixels(x, kSize.height() - 1 - y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            return Pixel {rgba[0], rgba[1], rgba[2]};
        };
        const int right = kSize.width() - 1, bottom = kSize.height() - 1;
        EXPECT_EQ(corner, at(0, 0));
        EXPECT_EQ(corner, at(kSize.width() / 2 - 1, kSize.height() / 2 - 1));
        EXPECT_EQ(rest, at(kSize.width() / 2, kSize.height() / 2 - 1));
        EXPECT_EQ(rest, at(right, 0));
        EXPECT_EQ(rest, at(0, bottom));
        EXPECT_EQ(rest, at(right, bottom));
        EXPECT_TRUE(renderer.endFrame());
        texture.reset();
    }

    Gpu m_source, m_scanout;
    orbital::testing::FakeDrmDevice m_device;
    std::vector<uint64_t> m_modifiers;
    std::unique_ptr<CrossGpuBlitter> m_blitter;
    std::map<uint32_t, backend::FramebufferParams> m_buffers;
};

constexpr uint32_t kSourceFlags = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR;
constexpr Pixel kRed {255, 0, 0}, kGreen {0, 255, 0}, kBlue {0, 0, 255}, kWhite {255, 255, 255};

} // namespace

TEST(CrossGpuBlitter, NeedsADevice)
{
    EXPECT_FALSE(CrossGpuBlitter::create(-1, DRM_FORMAT_XRGB8888));
}

TEST_F(CrossGpuBlitterGbm, CopiesEveryFrameUprightWithAndWithoutFences)
{
    Surface surface(m_source, kSourceFlags);
    ASSERT_TRUE(surface.target);
    int fenced = 0;
    for (const bool fences : {false, true}) {
        // As on screen: the frame before last is released after the next flip.
        std::deque<Frame> held;
        for (int i = 0; i < 12; ++i) {
            SCOPED_TRACE(::testing::Message() << "fences " << fences << " frame " << i);
            const Pixel &corner = i % 3 == 0 ? kRed : i % 3 == 1 ? kGreen : kWhite;
            held.push_back(draw(surface, corner, kBlue, fences));
            EXPECT_TRUE(fences || !held.back().copy.acquireFence);
            if (held.back().copy.acquireFence)
                ++fenced;
            expectShows(held.back(), corner, kBlue);
            if (held.size() > 2) {
                release(surface, held.front());
                held.pop_front();
            }
        }
        for (auto &frame : held)
            release(surface, frame);
    }
    std::printf("copies returned with a fence: %d of 12\n", fenced);
    m_blitter->retireSourceSurface(surface.surface);
}

TEST_F(CrossGpuBlitterGbm, OutputsOfOneGpuDoNotShareBuffers)
{
    Surface first(m_source, kSourceFlags), second(m_source, kSourceFlags);
    ASSERT_TRUE(first.target && second.target);
    std::vector<Frame> a, b;
    for (int i = 0; i < 3; ++i) {
        a.push_back(draw(first, kRed, kBlue, true));
        b.push_back(draw(second, kGreen, kWhite, true));
    }
    for (const auto &frame : a)
        expectShows(frame, kRed, kBlue);
    for (const auto &frame : b)
        expectShows(frame, kGreen, kWhite);

    // A mode change retires the surface while its last frame is on screen.
    m_blitter->retireSourceSurface(first.surface);
    expectShows(a.back(), kRed, kBlue);
    for (auto &frame : a)
        release(first, frame);
    for (auto &frame : b)
        release(second, frame);
    m_blitter->retireSourceSurface(second.surface);
}

TEST_F(CrossGpuBlitterGbm, FailedFramebufferFailsTheCopy)
{
    Surface surface(m_source, kSourceFlags);
    ASSERT_TRUE(surface.target);
    m_device.addFramebufferFails = true;
    // More often than the destination has buffers: none may leak.
    for (int i = 0; i < 8; ++i) {
        Frame frame = draw(surface, kRed, kBlue, true);
        EXPECT_FALSE(frame.copy.framebuffer);
        EXPECT_FALSE(frame.copy.release);
        release(surface, frame);
    }
    m_device.addFramebufferFails = false;
    Frame frame = draw(surface, kRed, kBlue, true);
    expectShows(frame, kRed, kBlue);
    release(surface, frame);
    m_blitter->retireSourceSurface(surface.surface);
}

TEST_F(CrossGpuBlitterGbm, TheFenceTellsWhenAFullScreenCopyFinished)
{
    struct Restore {
        base::Size size = kSize;
        ~Restore() { kSize = size; }
    } restore;
    kSize = base::Size(3440, 1440);
    Surface surface(m_source, kSourceFlags);
    ASSERT_TRUE(surface.target);
    std::vector<double> took;
    for (int i = 0; i < 100; ++i) {
        const auto began = std::chrono::steady_clock::now();
        Frame frame = draw(surface, kRed, kBlue, true);
        ASSERT_TRUE(frame.copy.framebuffer);
        const double submitted = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - began).count();
        if (frame.copy.acquireFence) {
            ASSERT_TRUE(frame.copy.acquireFence->wait(1000));
            const auto signalled = frame.copy.acquireFence->signalTimeNs();
            ASSERT_TRUE(signalled);
            const double ms = double(*signalled - began.time_since_epoch().count()) / 1e6;
            EXPECT_GT(ms, 0);
            EXPECT_LT(ms, 1000);
            took.push_back(ms);
        }
        if (i % 25 == 0)
            std::printf("frame %d: submitted after %.2f ms\n", i, submitted);
        release(surface, frame);
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    if (!took.empty()) {
        std::sort(took.begin(), took.end());
        std::printf("copy finished: median %.2f ms, p95 %.2f ms, slowest %.2f ms\n",
                    took[took.size() / 2], took[took.size() * 95 / 100], took.back());
    }
    m_blitter->retireSourceSurface(surface.surface);
}
