// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/foreign_buffer_copier.h"

#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "core/scoped_fd.h"
#include "render/egl_renderer.h"

using namespace orbital;
using backend::ForeignBufferCopier;

namespace {

using Pixel = std::array<uint8_t, 3>;
constexpr Pixel kRed {255, 0, 0}, kGreen {0, 255, 0}, kBlue {0, 0, 255}, kWhite {255, 255, 255};
const base::Size kSmall(320, 200);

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

// Draws on one GPU into a surface with its own layouts, as a game would.
struct Client {
    Gpu &gpu;
    base::Size size;
    gbm_surface *surface = nullptr;
    std::unique_ptr<render::EglRenderTarget> target;

    Client(Gpu &owner, const base::Size &pixels, const std::vector<uint64_t> &modifiers)
        : gpu(owner)
        , size(pixels)
        , surface(gbm_surface_create_with_modifiers(owner.gbm.get(), uint32_t(size.width()),
                                                    uint32_t(size.height()), DRM_FORMAT_XRGB8888,
                                                    modifiers.data(), unsigned(modifiers.size())))
        , target(surface ? owner.renderer->createTarget(surface, size) : nullptr)
    {
    }

    ~Client()
    {
        gpu.renderer->releaseTarget(target.get());
        target.reset();
        if (surface)
            gbm_surface_destroy(surface);
    }

    // The top left quarter in `corner`, the rest in `rest`.
    gbm_bo *draw(const Pixel &corner, const Pixel &rest, render::SyncFence *drawn)
    {
        auto &renderer = *gpu.renderer;
        renderer.setOutputContext({"client", base::Rect(size), size, 1, 0, 0});
        if (!renderer.beginFrame(target.get()))
            return nullptr;
        const auto fill = [](const Pixel &color) {
            glClearColor(color[0] / 255.f, color[1] / 255.f, color[2] / 255.f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        };
        glDisable(GL_SCISSOR_TEST);
        fill(rest);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, size.height() / 2, size.width() / 2, size.height() / 2);
        fill(corner);
        glDisable(GL_SCISSOR_TEST);
        *drawn = renderer.createReleaseFence();
        if (!renderer.endFrame())
            return nullptr;
        return gbm_surface_lock_front_buffer(surface);
    }
};

render::DmaBufAttributes describe(gbm_bo *bo)
{
    render::DmaBufAttributes attributes;
    attributes.size = base::Size(int(gbm_bo_get_width(bo)), int(gbm_bo_get_height(bo)));
    attributes.format = gbm_bo_get_format(bo);
    attributes.modifier = gbm_bo_get_modifier(bo);
    for (int i = 0; i < gbm_bo_get_plane_count(bo); ++i)
        attributes.planes.push_back({ScopedFd(gbm_bo_get_fd_for_plane(bo, i)),
                                     gbm_bo_get_offset(bo, i), gbm_bo_get_stride_for_plane(bo, i)});
    return attributes;
}

class ForeignBufferCopierGbm : public ::testing::Test
{
protected:
    void SetUp() override
    {
        const char *reader = std::getenv("ORBITAL_TEST_DRM_DEVICE");
        const char *owner = std::getenv("ORBITAL_TEST_SCANOUT_DEVICE");
        if (!reader || !owner)
            GTEST_SKIP() << "Set ORBITAL_TEST_DRM_DEVICE and ORBITAL_TEST_SCANOUT_DEVICE to the "
                            "nodes of two GPUs";
        ASSERT_TRUE(m_reader.open(reader));
        ASSERT_TRUE(m_owner.open(owner));
        m_copier = ForeignBufferCopier::create(m_owner.fd.get());
        ASSERT_TRUE(m_copier);
        const auto formats = m_copier->formats().find(DRM_FORMAT_XRGB8888);
        ASSERT_NE(m_copier->formats().end(), formats);
        m_modifiers = formats->second;
        // The compositor has an output before it has clients; the programs come with it.
        m_surface = gbm_surface_create(m_reader.gbm.get(), 64, 64, DRM_FORMAT_XRGB8888,
                                       GBM_BO_USE_RENDERING);
        ASSERT_TRUE(m_surface);
        m_target = m_reader.renderer->createTarget(m_surface, base::Size(64, 64));
        ASSERT_TRUE(m_target);
        m_reader.renderer->setDmaBufCopyFactory([this](const render::DmaBufAttributes &source) {
            ++m_prepared;
            return m_copier->prepare(source, m_reader.gbm.get());
        });
    }

    void TearDown() override
    {
        if (m_target)
            m_reader.renderer->releaseTarget(m_target.get());
        m_target.reset();
        if (m_surface)
            gbm_surface_destroy(m_surface);
    }

    void expectReads(render::Texture *texture, const render::SyncFence &drawn, const Pixel &corner,
                     const Pixel &rest)
    {
        auto &renderer = *m_reader.renderer;
        renderer.setOutputContext({"reader", base::Rect(0, 0, 64, 64), base::Size(64, 64), 1, 0, 0});
        ASSERT_TRUE(renderer.beginFrame(m_target.get()));
        const auto sampled = texture->sampled(drawn);
        ASSERT_TRUE(sampled.texture);
        renderer.waitFence(*sampled.ready);
        static_cast<render::Renderer &>(renderer).drawTexture(sampled.texture, base::Rect(0, 0, 64, 64));
        const auto at = [](int x, int y) {
            uint8_t rgba[4] = {};
            glReadPixels(x, 63 - y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            return Pixel {rgba[0], rgba[1], rgba[2]};
        };
        EXPECT_EQ(corner, at(2, 2));
        EXPECT_EQ(corner, at(29, 29));
        EXPECT_EQ(rest, at(34, 29));
        EXPECT_EQ(rest, at(61, 2));
        EXPECT_EQ(rest, at(2, 61));
        EXPECT_EQ(rest, at(61, 61));
        EXPECT_TRUE(renderer.endFrame());
        gbm_surface_release_buffer(m_surface, gbm_surface_lock_front_buffer(m_surface));
    }

    Gpu m_reader, m_owner;
    std::shared_ptr<ForeignBufferCopier> m_copier;
    std::vector<uint64_t> m_modifiers;
    int m_prepared = 0;
    gbm_surface *m_surface = nullptr;
    std::unique_ptr<render::EglRenderTarget> m_target;
};

} // namespace

TEST(ForeignBufferCopier, NeedsADevice)
{
    EXPECT_FALSE(ForeignBufferCopier::create(-1));
    const ScopedFd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
    EXPECT_FALSE(ForeignBufferCopier::create(file.get()));
}

TEST_F(ForeignBufferCopierGbm, TheReaderSeesEveryFrame)
{
    Client client(m_owner, kSmall, m_modifiers);
    ASSERT_TRUE(client.target);
    std::vector<std::pair<gbm_bo *, std::shared_ptr<render::Texture>>> buffers;
    for (int i = 0; i < 24; ++i) {
        SCOPED_TRACE(i);
        const Pixel &corner = i % 3 == 0 ? kRed : i % 3 == 1 ? kGreen : kWhite;
        render::SyncFence drawn;
        gbm_bo *bo = client.draw(corner, kBlue, &drawn);
        ASSERT_TRUE(bo);
        auto known = std::find_if(buffers.begin(), buffers.end(),
                                  [bo](const auto &entry) { return entry.first == bo; });
        if (known == buffers.end()) {
            ASSERT_NE(DRM_FORMAT_MOD_LINEAR, gbm_bo_get_modifier(bo));
            auto texture = m_reader.renderer->importDmaBuf(describe(bo));
            ASSERT_TRUE(texture);
            EXPECT_EQ(kSmall, texture->size());
            EXPECT_FALSE(render::pixelFormatHasAlpha(texture->format()));
            known = buffers.insert(buffers.end(), {bo, std::move(texture)});
        }
        known->second->contentsReplaced();
        expectReads(known->second.get(), drawn, corner, kBlue);
        gbm_surface_release_buffer(client.surface, bo);
    }
    EXPECT_EQ(int(buffers.size()), m_prepared);
}

TEST_F(ForeignBufferCopierGbm, OneFrameIsCopiedOnce)
{
    Client client(m_owner, kSmall, m_modifiers);
    ASSERT_TRUE(client.target);
    render::SyncFence drawn;
    gbm_bo *bo = client.draw(kRed, kBlue, &drawn);
    ASSERT_TRUE(bo);
    auto texture = m_reader.renderer->importDmaBuf(describe(bo));
    ASSERT_TRUE(texture);
    expectReads(texture.get(), drawn, kRed, kBlue);
    const auto first = texture->sampled(drawn);
    const int fence = first.ready->get();
    // A second output draws the same copy.
    const auto second = texture->sampled(drawn);
    EXPECT_EQ(first.texture, second.texture);
    EXPECT_EQ(fence, second.ready->get());
    expectReads(texture.get(), drawn, kRed, kBlue);
    gbm_surface_release_buffer(client.surface, bo);
}

TEST_F(ForeignBufferCopierGbm, TexturesOutliveTheCopier)
{
    Client client(m_owner, kSmall, m_modifiers);
    ASSERT_TRUE(client.target);
    render::SyncFence drawn;
    gbm_bo *bo = client.draw(kGreen, kWhite, &drawn);
    ASSERT_TRUE(bo);
    auto texture = m_reader.renderer->importDmaBuf(describe(bo));
    ASSERT_TRUE(texture);
    m_copier.reset();
    expectReads(texture.get(), drawn, kGreen, kWhite);
    gbm_surface_release_buffer(client.surface, bo);
}

TEST_F(ForeignBufferCopierGbm, RefusesWhatItCannotRead)
{
    Client client(m_owner, kSmall, m_modifiers);
    ASSERT_TRUE(client.target);
    render::SyncFence drawn;
    gbm_bo *bo = client.draw(kRed, kBlue, &drawn);
    ASSERT_TRUE(bo);
    gbm_device *target = m_reader.gbm.get();
    EXPECT_TRUE(m_copier->prepare(describe(bo), target));
    auto attributes = describe(bo);
    attributes.modifier = DRM_FORMAT_MOD_LINEAR;
    EXPECT_FALSE(m_copier->prepare(attributes, target));
    attributes = describe(bo);
    attributes.modifier = DRM_FORMAT_MOD_INVALID;
    EXPECT_FALSE(m_copier->prepare(attributes, target));
    attributes = describe(bo);
    attributes.format = DRM_FORMAT_NV12;
    EXPECT_FALSE(m_copier->prepare(attributes, target));
    attributes = describe(bo);
    attributes.planes.clear();
    EXPECT_FALSE(m_copier->prepare(attributes, target));
    // A client that claims more than its buffer holds.
    attributes = describe(bo);
    attributes.size = base::Size(8192, 8192);
    attributes.planes.front().stride = 8192 * 4;
    EXPECT_FALSE(m_copier->prepare(attributes, target));
    EXPECT_FALSE(m_copier->prepare(describe(bo), nullptr));
    gbm_surface_release_buffer(client.surface, bo);
}

TEST_F(ForeignBufferCopierGbm, AFullScreenCopyIsFastAndOffTheCpu)
{
    const base::Size size(3440, 1440);
    Client client(m_owner, size, m_modifiers);
    ASSERT_TRUE(client.target);
    std::vector<double> took, submitted;
    for (int i = 0; i < 60; ++i) {
        render::SyncFence drawn;
        gbm_bo *bo = client.draw(kRed, kBlue, &drawn);
        ASSERT_TRUE(bo);
        ASSERT_TRUE(drawn.wait(1000));
        auto copy = m_copier->prepare(describe(bo), m_reader.gbm.get());
        ASSERT_TRUE(copy);
        ASSERT_TRUE(copy->target());
        const auto began = std::chrono::steady_clock::now();
        const auto finished = copy->copy(render::SyncFence());
        const std::chrono::duration<double, std::milli> cpu = std::chrono::steady_clock::now() - began;
        ASSERT_TRUE(finished);
        ASSERT_TRUE(finished->wait(1000));
        const std::chrono::duration<double, std::milli> all = std::chrono::steady_clock::now() - began;
        submitted.push_back(cpu.count());
        took.push_back(all.count());
        gbm_surface_release_buffer(client.surface, bo);
    }
    std::sort(took.begin(), took.end());
    std::sort(submitted.begin(), submitted.end());
    std::printf("copy: median %.2f ms, p95 %.2f ms; on the CPU: median %.2f ms, p95 %.2f ms\n",
                took[took.size() / 2], took[took.size() * 95 / 100], submitted[submitted.size() / 2],
                submitted[submitted.size() * 95 / 100]);
}
