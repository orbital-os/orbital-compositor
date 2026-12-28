// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/cross_gpu_blitter.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>

#include "backend/drm/drm_framebuffer.h"
#include "core/scoped_fd.h"
#include "core/logging.h"

namespace orbital::backend {

namespace {

constexpr EGLTimeKHR kFenceWaitTimeoutNs = 1'000'000'000ULL;
constexpr int kFenceWaitTimeoutMs = 1000;
// On screen, waiting for its flip, queued behind it and being drawn.
constexpr size_t kMaxBuffers = 4;

struct SavedEglContext {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface draw = EGL_NO_SURFACE;
    EGLSurface read = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;

    SavedEglContext()
        : display(eglGetCurrentDisplay())
        , draw(eglGetCurrentSurface(EGL_DRAW))
        , read(eglGetCurrentSurface(EGL_READ))
        , context(eglGetCurrentContext())
    {
    }

    ~SavedEglContext()
    {
        if (display != EGL_NO_DISPLAY)
            eglMakeCurrent(display, draw, read, context);
    }
};

GLuint compileShader(GLenum type, const char *source)
{
    const GLuint shader = glCreateShader(type);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        CF_WARNING(cfDrm) << "CrossGpuBlitter shader compile failed:" << log;
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

constexpr const char *kVertexShader =
        "attribute vec2 aPos;\n"
        "varying vec2 vTexCoord;\n"
        "void main() {\n"
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        // Both buffers start with the top row, so nothing is flipped.
        "    vTexCoord = aPos * 0.5 + 0.5;\n"
        "}\n";

constexpr const char *kFragmentShader =
        "#extension GL_OES_EGL_image_external : require\n"
        // Half floats cannot address single pixels of a wide screen.
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "varying vec2 vTexCoord;\n"
        "uniform samplerExternalOES uTexture;\n"
        "void main() {\n"
        "    gl_FragColor = texture2D(uTexture, vTexCoord);\n"
        "}\n";

bool hasExt(const char *list, const char *name)
{
    return list && std::strstr(list, name) != nullptr;
}

} // namespace

struct CrossGpuBlitter::Impl {
    // The destination buffers of one source surface. Not a gbm_surface: taking
    // a frame from one makes nvidia's CPU side wait until the frame is drawn.
    struct Target {
        struct Buffer {
            gbm_bo *bo = nullptr;
            EGLImageKHR image = EGL_NO_IMAGE_KHR;
            GLuint renderbuffer = 0;
            GLuint framebuffer = 0;
            bool busy = false;
        };

        base::Size size;
        std::vector<uint64_t> modifiers;
        // Addresses are held by the frames on screen.
        std::vector<std::unique_ptr<Buffer>> buffers;

        // The GL side is gone by now; see releaseDrawing().
        ~Target()
        {
            for (const auto &buffer : buffers)
                gbm_bo_destroy(buffer->bo);
        }
    };

    struct CachedImage {
        // Names the DMA-BUF: a surface may replace a bo at the same address.
        ino_t buffer = 0;
        EGLImageKHR image = EGL_NO_IMAGE_KHR;
        GLuint texture = 0;
    };

    // Every source surface has its own destination, so two outputs of one GPU
    // neither share buffers nor resize each other's surface.
    struct Source {
        std::shared_ptr<Target> target;
        std::map<gbm_bo *, CachedImage> images;
    };

    ScopedFd fd;
    uint32_t format = DRM_FORMAT_XRGB8888;
    gbm_device *gbm = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    std::map<const void *, Source> sources;
    EGLSyncKHR lastBlitSync = EGL_NO_SYNC_KHR;
    GLuint program = 0;
    bool hasNativeFence = false;
    bool hasWaitSync = false;
    bool hasImportModifiers = false;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;
    PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC imageTargetRenderbuffer = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLWAITSYNCKHRPROC waitSync = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC clientWaitSync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupNativeFenceFd = nullptr;

    void drainLastBlit()
    {
        if (lastBlitSync == EGL_NO_SYNC_KHR)
            return;
        if (clientWaitSync)
            clientWaitSync(display, lastBlitSync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                           kFenceWaitTimeoutNs);
        if (destroySync)
            destroySync(display, lastBlitSync);
        lastBlitSync = EGL_NO_SYNC_KHR;
    }

    void releaseImage(CachedImage &entry)
    {
        if (entry.texture)
            glDeleteTextures(1, &entry.texture);
        if (entry.image != EGL_NO_IMAGE_KHR)
            destroyImage(display, entry.image);
        entry = {};
    }

    // Needs the context; the buffers themselves may still be on screen.
    void releaseDrawing(Target &target)
    {
        for (const auto &buffer : target.buffers) {
            if (buffer->framebuffer)
                glDeleteFramebuffers(1, &buffer->framebuffer);
            if (buffer->renderbuffer)
                glDeleteRenderbuffers(1, &buffer->renderbuffer);
            if (buffer->image != EGL_NO_IMAGE_KHR)
                destroyImage(display, buffer->image);
            buffer->framebuffer = buffer->renderbuffer = 0;
            buffer->image = EGL_NO_IMAGE_KHR;
        }
    }

    void releaseSource(Source &source)
    {
        for (auto &[bo, image] : source.images)
            releaseImage(image);
        source.images.clear();
        if (source.target)
            releaseDrawing(*source.target);
        source.target.reset();
    }

    void clearSources()
    {
        drainLastBlit();
        for (auto &[key, source] : sources)
            releaseSource(source);
        sources.clear();
    }

    // Makes the GPU, or failing that the CPU, wait for the source's writes.
    bool waitForSource(const render::SyncFence &fence)
    {
        if (!fence.isValid())
            return true;
        if (hasNativeFence && hasWaitSync) {
            render::SyncFence duplicate = fence.duplicate();
            if (duplicate.isValid()) {
                const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, duplicate.get(), EGL_NONE};
                const EGLSyncKHR sync = createSync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
                if (sync != EGL_NO_SYNC_KHR) {
                    duplicate.release();
                    const bool waiting = waitSync(display, sync, 0) == EGL_TRUE;
                    destroySync(display, sync);
                    if (waiting)
                        return true;
                }
            }
        }
        return fence.wait(kFenceWaitTimeoutMs);
    }

    EGLImageKHR importBo(gbm_bo *bo, const base::Size &size) const;
    Target::Buffer *freeBuffer(Target &target);
    bool addBuffer(Target &target);
    GLuint textureFor(Source &source, gbm_bo *bo, const base::Size &size);

    ~Impl()
    {
        if (display != EGL_NO_DISPLAY) {
            SavedEglContext saved;
            if (context != EGL_NO_CONTEXT
                && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
                clearSources();
                if (program)
                    glDeleteProgram(program);
            } else if (lastBlitSync != EGL_NO_SYNC_KHR && destroySync) {
                destroySync(display, lastBlitSync);
                lastBlitSync = EGL_NO_SYNC_KHR;
            }
            sources.clear();
            if (context != EGL_NO_CONTEXT)
                eglDestroyContext(display, context);
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglTerminate(display);
        }
        if (gbm)
            gbm_device_destroy(gbm);
    }
};

std::unique_ptr<CrossGpuBlitter> CrossGpuBlitter::create(int drmFd, uint32_t format)
{
    if (drmFd < 0)
        return nullptr;

    SavedEglContext saved;
    auto impl = std::make_unique<Impl>();
    impl->format = format;
    // A duplicate shares the caller's GEM handles and stays usable while a
    // device that went away is being torn down.
    impl->fd = ScopedFd(fcntl(drmFd, F_DUPFD_CLOEXEC, 0));
    if (!impl->fd.isValid())
        return nullptr;
    impl->gbm = gbm_create_device(impl->fd.get());
    if (!impl->gbm) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: gbm_create_device failed";
        return nullptr;
    }

    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (getPlatformDisplay)
        impl->display = getPlatformDisplay(EGL_PLATFORM_GBM_KHR, impl->gbm, nullptr);
    if (impl->display == EGL_NO_DISPLAY)
        impl->display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(impl->gbm));
    if (impl->display == EGL_NO_DISPLAY) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: failed to get EGLDisplay";
        return nullptr;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(impl->display, &major, &minor)) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglInitialize failed";
        return nullptr;
    }
    const char *extensions = eglQueryString(impl->display, EGL_EXTENSIONS);
    if (!hasExt(extensions, "EGL_EXT_image_dma_buf_import")) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: EGL_EXT_image_dma_buf_import unavailable";
        return nullptr;
    }

    impl->hasImportModifiers = hasExt(extensions, "EGL_EXT_image_dma_buf_import_modifiers");

    impl->createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
    impl->destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
    impl->imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    impl->imageTargetRenderbuffer = reinterpret_cast<PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC>(
            eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES"));
    if (!impl->createImage || !impl->destroyImage || !impl->imageTargetTexture
        || !impl->imageTargetRenderbuffer) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: missing EGLImage entry points";
        return nullptr;
    }

    impl->createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
            eglGetProcAddress("eglCreateSyncKHR"));
    impl->destroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
            eglGetProcAddress("eglDestroySyncKHR"));
    impl->waitSync = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(
            eglGetProcAddress("eglWaitSyncKHR"));
    impl->clientWaitSync = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(
            eglGetProcAddress("eglClientWaitSyncKHR"));
    impl->dupNativeFenceFd = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    impl->hasNativeFence = hasExt(extensions, "EGL_ANDROID_native_fence_sync")
            && impl->createSync && impl->destroySync && impl->clientWaitSync
            && impl->dupNativeFenceFd;
    impl->hasWaitSync = hasExt(extensions, "EGL_KHR_wait_sync") && impl->waitSync;

    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint configAttrs[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_NONE,
    };
    EGLint count = 0;
    if (!eglChooseConfig(impl->display, configAttrs, &impl->config, 1, &count) || count <= 0) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglChooseConfig failed";
        return nullptr;
    }

    const EGLint contextAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    impl->context = eglCreateContext(impl->display, impl->config, EGL_NO_CONTEXT, contextAttrs);
    if (impl->context == EGL_NO_CONTEXT) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglCreateContext failed";
        return nullptr;
    }
    if (!eglMakeCurrent(impl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, impl->context)) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: eglMakeCurrent failed";
        return nullptr;
    }

    const GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    const GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return nullptr;
    }
    impl->program = glCreateProgram();
    glAttachShader(impl->program, vs);
    glAttachShader(impl->program, fs);
    glBindAttribLocation(impl->program, 0, "aPos");
    glLinkProgram(impl->program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(impl->program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(impl->program, sizeof(log), nullptr, log);
        CF_WARNING(cfDrm) << "CrossGpuBlitter program link failed:" << log;
        return nullptr;
    }
    glUseProgram(impl->program);
    glUniform1i(glGetUniformLocation(impl->program, "uTexture"), 0);

    CF_INFO(cfDrm) << "CrossGpuBlitter initialized on EGL vendor"
                   << eglQueryString(impl->display, EGL_VENDOR)
                   << "native-fence" << impl->hasNativeFence
                   << "wait-sync" << impl->hasWaitSync;
    return std::unique_ptr<CrossGpuBlitter>(new CrossGpuBlitter(std::move(impl)));
}

CrossGpuBlitter::CrossGpuBlitter(std::unique_ptr<Impl> impl)
    : m_impl(std::move(impl))
{
}

CrossGpuBlitter::~CrossGpuBlitter() = default;

void CrossGpuBlitter::retireSourceSurface(const void *srcSurfaceKey)
{
    const auto it = m_impl->sources.find(srcSurfaceKey);
    if (it == m_impl->sources.end())
        return;
    SavedEglContext saved;
    if (eglMakeCurrent(m_impl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_impl->context)) {
        m_impl->drainLastBlit();
        m_impl->releaseSource(it->second);
    }
    // Frames still on screen keep the destination alive.
    m_impl->sources.erase(it);
}

EGLImageKHR CrossGpuBlitter::Impl::importBo(gbm_bo *bo, const base::Size &size) const
{
    static constexpr struct {
        EGLint fd, offset, pitch, modifierLow, modifierHigh;
    } kPlanes[] = {
            {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
             EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
             EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
             EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
             EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
    };
    const uint64_t modifier = gbm_bo_get_modifier(bo);
    std::vector<EGLint> attrs {
            EGL_WIDTH, size.width(), EGL_HEIGHT, size.height(),
            EGL_LINUX_DRM_FOURCC_EXT, EGLint(gbm_bo_get_format(bo)),
    };
    std::vector<ScopedFd> fds; // EGL takes no ownership.
    const int planes = std::min<int>(gbm_bo_get_plane_count(bo), std::size(kPlanes));
    for (int i = 0; i < planes; ++i) {
        fds.emplace_back(gbm_bo_get_fd_for_plane(bo, i));
        if (!fds.back().isValid())
            return EGL_NO_IMAGE_KHR;
        attrs.insert(attrs.end(), {kPlanes[i].fd, fds.back().get(),
                                   kPlanes[i].offset, EGLint(gbm_bo_get_offset(bo, i)),
                                   kPlanes[i].pitch, EGLint(gbm_bo_get_stride_for_plane(bo, i))});
        if (modifier != DRM_FORMAT_MOD_INVALID && hasImportModifiers)
            attrs.insert(attrs.end(), {kPlanes[i].modifierLow, EGLint(modifier & 0xffffffffu),
                                       kPlanes[i].modifierHigh, EGLint(modifier >> 32)});
    }
    attrs.push_back(EGL_NONE);
    const EGLImageKHR image =
            createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs.data());
    if (image == EGL_NO_IMAGE_KHR)
        CF_WARNING(cfDrm).printf("CrossGpuBlitter: cannot import a buffer (0x%x)",
                                 unsigned(eglGetError()));
    return image;
}

bool CrossGpuBlitter::Impl::addBuffer(Target &target)
{
    // Prefer the scanout GPU's own layouts (e.g. NVIDIA block-linear).
    std::vector<uint64_t> tiled;
    for (uint64_t mod : target.modifiers) {
        if (mod != DRM_FORMAT_MOD_INVALID && mod != DRM_FORMAT_MOD_LINEAR)
            tiled.push_back(mod);
    }
    const uint32_t width = target.size.width(), height = target.size.height();
    constexpr uint32_t kUsage = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
    for (const bool implicit : {false, true}) {
        if (!implicit && tiled.empty())
            continue;
        gbm_bo *bo = implicit ? gbm_bo_create(gbm, width, height, format, kUsage)
                              : gbm_bo_create_with_modifiers2(gbm, width, height, format,
                                                              tiled.data(), unsigned(tiled.size()),
                                                              kUsage);
        if (!bo)
            continue;
        auto buffer = std::make_unique<Target::Buffer>();
        buffer->bo = bo;
        buffer->image = importBo(bo, target.size);
        target.buffers.push_back(std::move(buffer));
        Target::Buffer &added = *target.buffers.back();
        if (added.image != EGL_NO_IMAGE_KHR) {
            glGenRenderbuffers(1, &added.renderbuffer);
            glBindRenderbuffer(GL_RENDERBUFFER, added.renderbuffer);
            imageTargetRenderbuffer(GL_RENDERBUFFER, added.image);
            glGenFramebuffers(1, &added.framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, added.framebuffer);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                                      added.renderbuffer);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
                return true;
        }
        Target failed;
        failed.buffers.push_back(std::move(target.buffers.back()));
        target.buffers.pop_back();
        releaseDrawing(failed);
    }
    CF_WARNING(cfDrm) << "CrossGpuBlitter: failed to create a destination buffer" << target.size;
    return false;
}

CrossGpuBlitter::Impl::Target::Buffer *CrossGpuBlitter::Impl::freeBuffer(Target &target)
{
    for (const auto &buffer : target.buffers)
        if (!buffer->busy)
            return buffer.get();
    if (target.buffers.size() >= kMaxBuffers) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: every destination buffer is in use";
        return nullptr;
    }
    return addBuffer(target) ? target.buffers.back().get() : nullptr;
}

GLuint CrossGpuBlitter::Impl::textureFor(Source &source, gbm_bo *bo, const base::Size &size)
{
    const ScopedFd dmaBuf(gbm_bo_get_fd(bo));
    struct stat info = {};
    if (!dmaBuf.isValid() || fstat(dmaBuf.get(), &info) != 0)
        return 0;
    if (const auto it = source.images.find(bo); it != source.images.end()) {
        if (it->second.buffer == info.st_ino)
            return it->second.texture;
        drainLastBlit();
        releaseImage(it->second);
        source.images.erase(it);
    }

    CachedImage entry;
    entry.buffer = info.st_ino;
    entry.image = importBo(bo, size);
    if (entry.image == EGL_NO_IMAGE_KHR)
        return 0;
    while (glGetError() != GL_NO_ERROR) { }
    glGenTextures(1, &entry.texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, entry.texture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    imageTargetTexture(GL_TEXTURE_EXTERNAL_OES, entry.image);
    if (glGetError() != GL_NO_ERROR) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: cannot sample the rendered buffer";
        releaseImage(entry);
        return 0;
    }
    return source.images.emplace(bo, entry).first->second.texture;
}

CrossGpuBlitter::Result CrossGpuBlitter::blit(DrmDeviceApi *device, const void *srcSurfaceKey,
                                              gbm_bo *srcBo, const base::Size &size,
                                              const std::vector<uint64_t> &modifiers,
                                              const render::SyncFence &inFence, bool useOutFence)
{
    if (!device || !srcSurfaceKey || !srcBo || size.isEmpty())
        return {};

    SavedEglContext saved;
    if (!eglMakeCurrent(m_impl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_impl->context))
        return {};
    Impl::Source &source = m_impl->sources[srcSurfaceKey];
    if (source.target && (source.target->size != size || source.target->modifiers != modifiers)) {
        m_impl->releaseDrawing(*source.target);
        source.target.reset();
    }
    if (!source.target) {
        source.target = std::make_shared<Impl::Target>();
        source.target->size = size;
        source.target->modifiers = modifiers;
    }
    const std::shared_ptr<Impl::Target> target = source.target;

    if (!m_impl->waitForSource(inFence)) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: the rendering GPU did not finish in time";
        return {};
    }
    const GLuint texture = m_impl->textureFor(source, srcBo, size);
    if (!texture)
        return {};

    Impl::Target::Buffer *buffer = m_impl->freeBuffer(*target);
    DrmFramebuffer *framebuffer = buffer ? DrmFramebuffer::forBuffer(device, buffer->bo) : nullptr;
    if (!framebuffer)
        return {};

    glBindFramebuffer(GL_FRAMEBUFFER, buffer->framebuffer);
    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(m_impl->program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);

    static constexpr GLfloat kQuad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    if (glGetError() != GL_NO_ERROR) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: the copy failed";
        return {};
    }

    Result result;
    EGLSyncKHR outSync = EGL_NO_SYNC_KHR;
    if (m_impl->hasNativeFence)
        outSync = m_impl->createSync(m_impl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    bool finished = true;
    if (outSync == EGL_NO_SYNC_KHR) {
        glFinish();
    } else {
        // The fence fd only becomes available once the commands are in the driver.
        glFlush();
        if (useOutFence) {
            const int fd = m_impl->dupNativeFenceFd(m_impl->display, outSync);
            if (fd >= 0)
                result.acquireFence = std::make_shared<render::SyncFence>(ScopedFd(fd));
        }
        if (!result.acquireFence)
            finished = m_impl->clientWaitSync(m_impl->display, outSync,
                                              EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, kFenceWaitTimeoutNs)
                    == EGL_CONDITION_SATISFIED_KHR;
        if (m_impl->lastBlitSync != EGL_NO_SYNC_KHR)
            m_impl->destroySync(m_impl->display, m_impl->lastBlitSync);
        m_impl->lastBlitSync = outSync;
    }

    if (!finished) {
        CF_WARNING(cfDrm) << "CrossGpuBlitter: the copy did not finish in time";
        return {};
    }

    buffer->busy = true;
    result.framebuffer = framebuffer;
    result.release = [target, buffer] {
        buffer->busy = false;
    };
    return result;
}

} // namespace orbital::backend
