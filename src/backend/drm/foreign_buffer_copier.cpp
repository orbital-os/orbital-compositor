// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/foreign_buffer_copier.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "core/logging.h"
#include "core/scoped_fd.h"

namespace orbital::backend {

namespace {

constexpr uint64_t kCopyTimeoutNs = 1'000'000'000ULL;
constexpr int kFenceWaitTimeoutMs = 1000;
constexpr VkExternalMemoryHandleTypeFlagBits kDmaBuf =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
constexpr VkExternalSemaphoreHandleTypeFlagBits kSyncFd =
        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;

struct Format {
    uint32_t drm;
    VkFormat vulkan;
    uint32_t bytes;
};

// The copy moves bits, so formats that differ in alpha alone share a layout.
constexpr Format kFormats[] = {
        {DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, 4},
        {DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, 4},
        {DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, 4},
        {DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, 4},
        {DRM_FORMAT_XRGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4},
        {DRM_FORMAT_ARGB2101010, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4},
        {DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4},
        {DRM_FORMAT_ABGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4},
};

const Format *formatFor(uint32_t drm)
{
    const auto it = std::find_if(std::begin(kFormats), std::end(kFormats),
                                 [drm](const Format &format) { return format.drm == drm; });
    return it == std::end(kFormats) ? nullptr : it;
}

constexpr const char *kDeviceExtensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
};

#define ORBITAL_VK_INSTANCE_FUNCTIONS(X) \
    X(DestroyInstance) \
    X(EnumeratePhysicalDevices) \
    X(EnumerateDeviceExtensionProperties) \
    X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceFormatProperties2) \
    X(GetPhysicalDeviceImageFormatProperties2) \
    X(GetPhysicalDeviceExternalSemaphoreProperties) \
    X(CreateDevice) \
    X(GetDeviceProcAddr)

#define ORBITAL_VK_DEVICE_FUNCTIONS(X) \
    X(DestroyDevice) \
    X(DeviceWaitIdle) \
    X(GetDeviceQueue) \
    X(CreateCommandPool) \
    X(DestroyCommandPool) \
    X(AllocateCommandBuffers) \
    X(BeginCommandBuffer) \
    X(EndCommandBuffer) \
    X(CmdPipelineBarrier) \
    X(CmdCopyImageToBuffer) \
    X(CreateFence) \
    X(DestroyFence) \
    X(ResetFences) \
    X(WaitForFences) \
    X(GetFenceStatus) \
    X(CreateSemaphore) \
    X(DestroySemaphore) \
    X(ImportSemaphoreFdKHR) \
    X(GetSemaphoreFdKHR) \
    X(QueueSubmit) \
    X(CreateImage) \
    X(DestroyImage) \
    X(GetImageMemoryRequirements) \
    X(BindImageMemory) \
    X(CreateBuffer) \
    X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) \
    X(AllocateMemory) \
    X(FreeMemory) \
    X(GetMemoryFdPropertiesKHR)

ScopedFd duplicateFd(int fd)
{
    return ScopedFd(fcntl(fd, F_DUPFD_CLOEXEC, 0));
}

// Every plane has to live in the one memory object the import binds.
bool sharesOneBuffer(const std::vector<render::DmaBufPlane> &planes)
{
    struct stat first = {}, other = {};
    if (planes.empty() || fstat(planes.front().fd.get(), &first) != 0)
        return false;
    return std::all_of(planes.begin(), planes.end(), [&](const render::DmaBufPlane &plane) {
        return fstat(plane.fd.get(), &other) == 0 && other.st_ino == first.st_ino;
    });
}

// Invalid when nothing is pending or the kernel cannot tell.
render::SyncFence implicitFence(int dmaBuf, uint32_t access)
{
    dma_buf_export_sync_file request = {.flags = access, .fd = -1};
    int result;
    do {
        result = ::ioctl(dmaBuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &request);
    } while (result != 0 && (errno == EINTR || errno == EAGAIN));
    return result == 0 ? render::SyncFence(ScopedFd(request.fd)) : render::SyncFence();
}

void attachImplicitFence(int dmaBuf, const render::SyncFence &fence, uint32_t access)
{
    dma_buf_import_sync_file request = {.flags = access, .fd = fence.get()};
    int result;
    do {
        result = ::ioctl(dmaBuf, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &request);
    } while (result != 0 && (errno == EINTR || errno == EAGAIN));
}

} // namespace

struct ForeignBufferCopier::Impl {
    // One submission. Its objects are free again once `done` signals.
    struct Job {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        VkFence done = VK_NULL_HANDLE;
        // The client's drawing, and readers of the frame copied before.
        std::array<VkSemaphore, 2> waits = {};
        VkSemaphore finished = VK_NULL_HANDLE;
        bool pending = false;
        // Counts submissions, so a user of an old one can tell it was reused.
        uint64_t serial = 0;
    };

    void *library = nullptr;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<std::unique_ptr<Job>> jobs;
    render::DmaBufFormats formats;
    std::map<std::pair<uint32_t, uint64_t>, uint32_t> planeCounts;
    bool lost = false;

#define X(name) PFN_vk##name name = nullptr;
    ORBITAL_VK_INSTANCE_FUNCTIONS(X)
    ORBITAL_VK_DEVICE_FUNCTIONS(X)
#undef X

    ~Impl()
    {
        if (device != VK_NULL_HANDLE) {
            DeviceWaitIdle(device);
            for (const auto &job : jobs)
                destroyJob(*job);
            if (pool != VK_NULL_HANDLE)
                DestroyCommandPool(device, pool, nullptr);
            DestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE)
            DestroyInstance(instance, nullptr);
        if (library)
            dlclose(library);
    }

    bool open(int drmFd);
    bool choosePhysicalDevice(dev_t node);
    bool chooseQueue();
    bool hasExtensions() const;
    bool sharesSyncFds() const;
    void readFormats();

    std::unique_ptr<Job> createJob();
    void destroyJob(Job &job);
    // Null when every submission is still running, which only a hung GPU causes.
    Job *freeJob();
    bool finish(Job &job);

    bool importMemory(int dmaBuf, const VkMemoryRequirements &requirements, VkImage dedicated,
                      VkDeviceMemory *memory) const;
    // False when the fence has to be waited for on the CPU.
    bool importWait(VkSemaphore semaphore, const render::SyncFence &fence) const;

    bool failed(VkResult result, const char *what)
    {
        if (result == VK_SUCCESS)
            return false;
        lost = lost || result == VK_ERROR_DEVICE_LOST;
        CF_WARNING(cfDrm).printf("ForeignBufferCopier: %s failed (%d)", what, int(result));
        return true;
    }
};

bool ForeignBufferCopier::Impl::open(int drmFd)
{
    struct stat node = {};
    if (drmFd < 0 || fstat(drmFd, &node) != 0 || !S_ISCHR(node.st_mode))
        return false;
    library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        CF_INFO(cfDrm) << "ForeignBufferCopier: no Vulkan loader";
        return false;
    }
    getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(library, "vkGetInstanceProcAddr"));
    const auto createInstance = getInstanceProcAddr
            ? reinterpret_cast<PFN_vkCreateInstance>(
                      getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"))
            : nullptr;
    if (!createInstance)
        return false;

    VkApplicationInfo application = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "orbital-compositor";
    application.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &application;
    if (failed(createInstance(&instanceInfo, nullptr, &instance), "vkCreateInstance")) {
        instance = VK_NULL_HANDLE;
        return false;
    }
    bool resolved = true;
#define X(name) \
    name = reinterpret_cast<PFN_vk##name>(getInstanceProcAddr(instance, "vk" #name)); \
    resolved = resolved && name;
    ORBITAL_VK_INSTANCE_FUNCTIONS(X)
#undef X
    if (!resolved || !choosePhysicalDevice(node.st_rdev) || !hasExtensions() || !chooseQueue()
        || !sharesSyncFds())
        return false;

    const float priority = 1;
    VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = queueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.enabledExtensionCount = std::size(kDeviceExtensions);
    deviceInfo.ppEnabledExtensionNames = kDeviceExtensions;
    if (failed(CreateDevice(physical, &deviceInfo, nullptr, &device), "vkCreateDevice")) {
        device = VK_NULL_HANDLE;
        return false;
    }
#define X(name) \
    name = reinterpret_cast<PFN_vk##name>(GetDeviceProcAddr(device, "vk" #name)); \
    resolved = resolved && name;
    ORBITAL_VK_DEVICE_FUNCTIONS(X)
#undef X
    if (!resolved) {
        // The destructor needs the functions that are missing.
        device = VK_NULL_HANDLE;
        return false;
    }
    GetDeviceQueue(device, queueFamily, 0, &queue);

    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamily;
    if (failed(CreateCommandPool(device, &poolInfo, nullptr, &pool), "vkCreateCommandPool")) {
        pool = VK_NULL_HANDLE;
        return false;
    }
    readFormats();
    return !formats.empty();
}

bool ForeignBufferCopier::Impl::choosePhysicalDevice(dev_t node)
{
    uint32_t count = 0;
    if (EnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || !count)
        return false;
    std::vector<VkPhysicalDevice> devices(count);
    if (EnumeratePhysicalDevices(instance, &count, devices.data()) < 0)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceDrmPropertiesEXT drm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &drm;
        GetPhysicalDeviceProperties2(devices[i], &properties);
        if (properties.properties.apiVersion < VK_API_VERSION_1_1
            || !((drm.hasPrimary && makedev(drm.primaryMajor, drm.primaryMinor) == node)
                 || (drm.hasRender && makedev(drm.renderMajor, drm.renderMinor) == node)))
            continue;
        physical = devices[i];
        CF_INFO(cfDrm) << "ForeignBufferCopier uses" << properties.properties.deviceName;
        return true;
    }
    CF_INFO(cfDrm) << "ForeignBufferCopier: no Vulkan driver for this GPU";
    return false;
}

bool ForeignBufferCopier::Impl::hasExtensions() const
{
    uint32_t count = 0;
    if (EnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr) != VK_SUCCESS)
        return false;
    std::vector<VkExtensionProperties> available(count);
    if (EnumerateDeviceExtensionProperties(physical, nullptr, &count, available.data()) < 0)
        return false;
    return std::all_of(std::begin(kDeviceExtensions), std::end(kDeviceExtensions),
                       [&](const char *wanted) {
        const bool found = std::any_of(available.begin(), available.end(), [&](const auto &extension) {
            return std::strcmp(extension.extensionName, wanted) == 0;
        });
        if (!found)
            CF_INFO(cfDrm) << "ForeignBufferCopier: the driver lacks" << wanted;
        return found;
    });
}

bool ForeignBufferCopier::Impl::chooseQueue()
{
    uint32_t count = 0;
    GetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    GetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    constexpr VkQueueFlags kDraws = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    std::optional<uint32_t> copies, any;
    for (uint32_t i = 0; i < count; ++i) {
        const VkQueueFlags flags = families[i].queueFlags;
        if (!families[i].queueCount || !(flags & (kDraws | VK_QUEUE_TRANSFER_BIT)))
            continue;
        // Video queues list the transfer bit too, but not for this. Whole images
        // are copied, so the granularity does not matter.
        const bool copyEngine = !(flags & kDraws)
                && !(flags & ~(VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT
                               | VK_QUEUE_PROTECTED_BIT));
        if (copyEngine && !copies)
            copies = i;
        if ((flags & kDraws) && !any)
            any = i;
    }
    const std::optional<uint32_t> chosen = copies ? copies : any;
    if (!chosen)
        return false;
    queueFamily = *chosen;
    CF_INFO(cfDrm) << "ForeignBufferCopier copy engine:" << bool(copies);
    return true;
}

bool ForeignBufferCopier::Impl::sharesSyncFds() const
{
    VkPhysicalDeviceExternalSemaphoreInfo info = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
    info.handleType = kSyncFd;
    VkExternalSemaphoreProperties properties = {VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    GetPhysicalDeviceExternalSemaphoreProperties(physical, &info, &properties);
    constexpr VkExternalSemaphoreFeatureFlags kBoth =
            VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    return (properties.externalSemaphoreFeatures & kBoth) == kBoth;
}

void ForeignBufferCopier::Impl::readFormats()
{
    for (const Format &format : kFormats) {
        VkDrmFormatModifierPropertiesListEXT list = {
                VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 properties = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        properties.pNext = &list;
        GetPhysicalDeviceFormatProperties2(physical, format.vulkan, &properties);
        std::vector<VkDrmFormatModifierPropertiesEXT> modifiers(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = modifiers.data();
        GetPhysicalDeviceFormatProperties2(physical, format.vulkan, &properties);
        for (uint32_t i = 0; i < list.drmFormatModifierCount; ++i) {
            const auto &entry = modifiers[i];
            if (entry.drmFormatModifier == DRM_FORMAT_MOD_LINEAR
                || !(entry.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)
                || entry.drmFormatModifierPlaneCount > render::kMaxDmaBufPlanes)
                continue;
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierInfo = {
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
            modifierInfo.drmFormatModifier = entry.drmFormatModifier;
            modifierInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkPhysicalDeviceExternalImageFormatInfo external = {
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            external.pNext = &modifierInfo;
            external.handleType = kDmaBuf;
            VkPhysicalDeviceImageFormatInfo2 image = {
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            image.pNext = &external;
            image.format = format.vulkan;
            image.type = VK_IMAGE_TYPE_2D;
            image.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            VkExternalImageFormatProperties externalResult = {
                    VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 result = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            result.pNext = &externalResult;
            if (GetPhysicalDeviceImageFormatProperties2(physical, &image, &result) != VK_SUCCESS
                || !(externalResult.externalMemoryProperties.externalMemoryFeatures
                     & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
                continue;
            formats[format.drm].push_back(entry.drmFormatModifier);
            planeCounts[{format.drm, entry.drmFormatModifier}] = entry.drmFormatModifierPlaneCount;
        }
    }
}

std::unique_ptr<ForeignBufferCopier::Impl::Job> ForeignBufferCopier::Impl::createJob()
{
    auto job = std::make_unique<Job>();
    VkCommandBufferAllocateInfo commands = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commands.commandPool = pool;
    commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commands.commandBufferCount = 1;
    VkFenceCreateInfo fence = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo semaphore = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkExportSemaphoreCreateInfo exported = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
    exported.handleTypes = kSyncFd;
    bool ok = !failed(AllocateCommandBuffers(device, &commands, &job->commands),
                      "vkAllocateCommandBuffers")
            && !failed(CreateFence(device, &fence, nullptr, &job->done), "vkCreateFence");
    for (VkSemaphore &wait : job->waits)
        ok = ok && !failed(CreateSemaphore(device, &semaphore, nullptr, &wait), "vkCreateSemaphore");
    semaphore.pNext = &exported;
    ok = ok && !failed(CreateSemaphore(device, &semaphore, nullptr, &job->finished),
                       "vkCreateSemaphore");
    if (ok)
        return job;
    destroyJob(*job);
    return nullptr;
}

// The pool frees the command buffer.
void ForeignBufferCopier::Impl::destroyJob(Job &job)
{
    DestroyFence(device, job.done, nullptr);
    for (const VkSemaphore wait : job.waits)
        DestroySemaphore(device, wait, nullptr);
    DestroySemaphore(device, job.finished, nullptr);
}

ForeignBufferCopier::Impl::Job *ForeignBufferCopier::Impl::freeJob()
{
    constexpr size_t kMaxJobs = 16;
    for (const auto &job : jobs) {
        if (job->pending && GetFenceStatus(device, job->done) == VK_SUCCESS)
            job->pending = false;
        if (!job->pending)
            return job.get();
    }
    if (jobs.size() >= kMaxJobs)
        return nullptr;
    auto job = createJob();
    if (!job)
        return nullptr;
    jobs.push_back(std::move(job));
    return jobs.back().get();
}

bool ForeignBufferCopier::Impl::finish(Job &job)
{
    if (job.pending
        && failed(WaitForFences(device, 1, &job.done, VK_TRUE, kCopyTimeoutNs), "vkWaitForFences"))
        return false;
    job.pending = false;
    return true;
}

bool ForeignBufferCopier::Impl::importMemory(int dmaBuf, const VkMemoryRequirements &requirements,
                                             VkImage dedicated, VkDeviceMemory *memory) const
{
    VkMemoryFdPropertiesKHR properties = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (GetMemoryFdPropertiesKHR(device, kDmaBuf, dmaBuf, &properties) != VK_SUCCESS)
        return false;
    const uint32_t types = properties.memoryTypeBits & requirements.memoryTypeBits;
    const off_t size = lseek(dmaBuf, 0, SEEK_END);
    if (!types || size <= 0 || VkDeviceSize(size) < requirements.size)
        return false;
    ScopedFd owned = duplicateFd(dmaBuf);
    if (!owned.isValid())
        return false;
    VkMemoryDedicatedAllocateInfo dedicatedInfo = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicatedInfo.image = dedicated;
    VkImportMemoryFdInfoKHR import = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    import.pNext = dedicated != VK_NULL_HANDLE ? &dedicatedInfo : nullptr;
    import.handleType = kDmaBuf;
    import.fd = owned.get();
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.pNext = &import;
    // A dedicated allocation has the image's size exactly.
    allocate.allocationSize = dedicated != VK_NULL_HANDLE ? requirements.size : VkDeviceSize(size);
    allocate.memoryTypeIndex = uint32_t(__builtin_ctz(types));
    if (AllocateMemory(device, &allocate, nullptr, memory) != VK_SUCCESS) {
        *memory = VK_NULL_HANDLE;
        return false;
    }
    owned.release();
    return true;
}

bool ForeignBufferCopier::Impl::importWait(VkSemaphore semaphore, const render::SyncFence &fence) const
{
    render::SyncFence owned = fence.duplicate();
    if (!owned.isValid())
        return false;
    VkImportSemaphoreFdInfoKHR import = {VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
    import.semaphore = semaphore;
    import.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
    import.handleType = kSyncFd;
    import.fd = owned.get();
    if (ImportSemaphoreFdKHR(device, &import) != VK_SUCCESS)
        return false;
    owned.release();
    return true;
}

class ForeignBufferCopier::Copy : public render::DmaBufCopy
{
public:
    Copy(std::shared_ptr<Impl> impl, gbm_device *target)
        : m_impl(std::move(impl))
        , m_gbm(target)
    {
    }

    ~Copy() override
    {
        auto &vk = *m_impl;
        // After a timeout the GPU may still use them; it is hung, so they leak.
        if (m_job && m_jobSerial == m_job->serial && !vk.finish(*m_job))
            return;
        vk.DestroyBuffer(vk.device, m_buffer, nullptr);
        vk.FreeMemory(vk.device, m_bufferMemory, nullptr);
        vk.DestroyImage(vk.device, m_image, nullptr);
        vk.FreeMemory(vk.device, m_imageMemory, nullptr);
    }

    bool importSource(const render::DmaBufAttributes &source, const Format &format);

    const render::DmaBufAttributes *target() override
    {
        if (!m_allocated) {
            m_allocated = true;
            if (!allocateTarget())
                m_target.planes.clear();
        }
        return m_target.planes.empty() ? nullptr : &m_target;
    }

    std::optional<render::SyncFence> copy(const render::SyncFence &drawn) override;

private:
    bool allocateTarget();
    void record(VkCommandBuffer commands) const;

    const std::shared_ptr<Impl> m_impl;
    gbm_device *const m_gbm;
    ScopedFd m_source;
    render::DmaBufAttributes m_target;
    uint32_t m_bytesPerPixel = 4;
    bool m_allocated = false;
    VkImage m_image = VK_NULL_HANDLE;
    VkDeviceMemory m_imageMemory = VK_NULL_HANDLE;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VkDeviceMemory m_bufferMemory = VK_NULL_HANDLE;
    Impl::Job *m_job = nullptr;
    uint64_t m_jobSerial = 0;
};

bool ForeignBufferCopier::Copy::importSource(const render::DmaBufAttributes &source,
                                             const Format &format)
{
    auto &vk = *m_impl;
    m_source = duplicateFd(source.planes.front().fd.get());
    if (!m_source.isValid())
        return false;
    m_bytesPerPixel = format.bytes;
    m_target.size = source.size;
    m_target.format = source.format;
    m_target.modifier = DRM_FORMAT_MOD_LINEAR;
    m_target.yInvert = source.yInvert;

    std::vector<VkSubresourceLayout> layouts(source.planes.size());
    for (size_t i = 0; i < layouts.size(); ++i) {
        layouts[i].offset = source.planes[i].offset;
        layouts[i].rowPitch = source.planes[i].stride;
    }
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifier = {
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    modifier.drmFormatModifier = source.modifier;
    modifier.drmFormatModifierPlaneCount = uint32_t(layouts.size());
    modifier.pPlaneLayouts = layouts.data();
    VkExternalMemoryImageCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.pNext = &modifier;
    external.handleTypes = kDmaBuf;
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.pNext = &external;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format.vulkan;
    info.extent = {uint32_t(source.size.width()), uint32_t(source.size.height()), 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.failed(vk.CreateImage(vk.device, &info, nullptr, &m_image), "vkCreateImage")) {
        m_image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements = {};
    vk.GetImageMemoryRequirements(vk.device, m_image, &requirements);
    if (!vk.importMemory(m_source.get(), requirements, m_image, &m_imageMemory)) {
        CF_WARNING(cfDrm) << "ForeignBufferCopier: cannot import a client's buffer" << source.size;
        return false;
    }
    return !vk.failed(vk.BindImageMemory(vk.device, m_image, m_imageMemory, 0), "vkBindImageMemory");
}

bool ForeignBufferCopier::Copy::allocateTarget()
{
    auto &vk = *m_impl;
    gbm_bo *bo = gbm_bo_create(m_gbm, uint32_t(m_target.size.width()),
                               uint32_t(m_target.size.height()), m_target.format,
                               GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
    if (!bo) {
        CF_WARNING(cfDrm) << "ForeignBufferCopier: no linear buffer of" << m_target.size;
        return false;
    }
    render::DmaBufPlane plane;
    plane.fd = ScopedFd(gbm_bo_get_fd(bo));
    plane.offset = gbm_bo_get_offset(bo, 0);
    plane.stride = gbm_bo_get_stride(bo);
    // The DMA-BUF keeps the memory, whatever happens to the GBM device.
    gbm_bo_destroy(bo);
    if (!plane.fd.isValid() || plane.stride % m_bytesPerPixel || plane.offset % m_bytesPerPixel)
        return false;

    VkExternalMemoryBufferCreateInfo external = {
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    external.handleTypes = kDmaBuf;
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.pNext = &external;
    info.size = plane.offset + VkDeviceSize(plane.stride) * uint32_t(m_target.size.height());
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk.failed(vk.CreateBuffer(vk.device, &info, nullptr, &m_buffer), "vkCreateBuffer")) {
        m_buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements = {};
    vk.GetBufferMemoryRequirements(vk.device, m_buffer, &requirements);
    if (!vk.importMemory(plane.fd.get(), requirements, VK_NULL_HANDLE, &m_bufferMemory)) {
        CF_WARNING(cfDrm) << "ForeignBufferCopier: cannot write the rendering GPU's memory";
        return false;
    }
    if (vk.failed(vk.BindBufferMemory(vk.device, m_buffer, m_bufferMemory, 0), "vkBindBufferMemory"))
        return false;
    m_target.planes.push_back(std::move(plane));
    return true;
}

void ForeignBufferCopier::Copy::record(VkCommandBuffer commands) const
{
    auto &vk = *m_impl;
    const render::DmaBufPlane &plane = m_target.planes.front();
    VkImageMemoryBarrier image = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    image.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    // Shared images are kept in the general layout.
    image.oldLayout = image.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    image.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    image.dstQueueFamilyIndex = vk.queueFamily;
    image.image = m_image;
    image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &image);

    VkBufferImageCopy region = {};
    region.bufferOffset = plane.offset;
    region.bufferRowLength = plane.stride / m_bytesPerPixel;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {uint32_t(m_target.size.width()), uint32_t(m_target.size.height()), 1};
    vk.CmdCopyImageToBuffer(commands, m_image, VK_IMAGE_LAYOUT_GENERAL, m_buffer, 1, &region);

    std::swap(image.srcAccessMask, image.dstAccessMask);
    std::swap(image.srcQueueFamilyIndex, image.dstQueueFamilyIndex);
    VkBufferMemoryBarrier buffer = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    buffer.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    buffer.srcQueueFamilyIndex = vk.queueFamily;
    buffer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    buffer.buffer = m_buffer;
    buffer.size = VK_WHOLE_SIZE;
    vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &buffer, 1, &image);
}

std::optional<render::SyncFence> ForeignBufferCopier::Copy::copy(const render::SyncFence &drawn)
{
    auto &vk = *m_impl;
    if (vk.lost || !target())
        return std::nullopt;
    Impl::Job *job = vk.freeJob();
    if (!job) {
        CF_WARNING(cfDrm) << "ForeignBufferCopier: every copy is still running";
        return std::nullopt;
    }

    std::vector<VkSemaphore> waits;
    const auto waitFor = [&](const render::SyncFence &fence) {
        if (fence.isSignaled())
            return true;
        if (vk.importWait(job->waits[waits.size()], fence)) {
            waits.push_back(job->waits[waits.size()]);
            return true;
        }
        return fence.wait(kFenceWaitTimeoutMs);
    };
    // The frame before may still be sampled by the rendering GPU.
    const int targetFd = m_target.planes.front().fd.get();
    if (!waitFor(drawn) || !waitFor(implicitFence(targetFd, DMA_BUF_SYNC_WRITE))) {
        CF_WARNING(cfDrm) << "ForeignBufferCopier: the buffer was not ready in time";
        // An imported fence stays on its semaphore until waited for.
        if (!waits.empty()) {
            vk.DestroySemaphore(vk.device, job->waits[0], nullptr);
            job->waits[0] = VK_NULL_HANDLE;
            const VkSemaphoreCreateInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vk.lost = vk.CreateSemaphore(vk.device, &info, nullptr, &job->waits[0]) != VK_SUCCESS;
        }
        return std::nullopt;
    }

    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk.failed(vk.BeginCommandBuffer(job->commands, &begin), "vkBeginCommandBuffer"))
        return std::nullopt;
    record(job->commands);
    if (vk.failed(vk.EndCommandBuffer(job->commands), "vkEndCommandBuffer")
        || vk.failed(vk.ResetFences(vk.device, 1, &job->done), "vkResetFences"))
        return std::nullopt;

    const std::vector<VkPipelineStageFlags> stages(waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = uint32_t(waits.size());
    submit.pWaitSemaphores = waits.data();
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &job->commands;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &job->finished;
    if (vk.failed(vk.QueueSubmit(vk.queue, 1, &submit, job->done), "vkQueueSubmit")) {
        // Its semaphores may hold fences nothing will wait for.
        vk.lost = true;
        return std::nullopt;
    }
    job->pending = true;
    m_job = job;
    m_jobSerial = ++job->serial;

    VkSemaphoreGetFdInfoKHR getFd = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
    getFd.semaphore = job->finished;
    getFd.handleType = kSyncFd;
    int fd = -1;
    if (vk.failed(vk.GetSemaphoreFdKHR(vk.device, &getFd, &fd), "vkGetSemaphoreFdKHR")) {
        vk.lost = true;
        return vk.finish(*job) ? std::optional(render::SyncFence()) : std::nullopt;
    }
    // -1 means the copy has finished already.
    render::SyncFence finished {ScopedFd(fd)};
    // For clients without explicit sync, which look for readers on the buffer.
    if (finished.isValid())
        attachImplicitFence(m_source.get(), finished, DMA_BUF_SYNC_READ);
    return finished;
}

std::shared_ptr<ForeignBufferCopier> ForeignBufferCopier::create(int drmFd)
{
    auto impl = std::make_shared<Impl>();
    if (!impl->open(drmFd))
        return nullptr;
    return std::shared_ptr<ForeignBufferCopier>(new ForeignBufferCopier(std::move(impl)));
}

ForeignBufferCopier::ForeignBufferCopier(std::shared_ptr<Impl> impl)
    : m_impl(std::move(impl))
{
}

ForeignBufferCopier::~ForeignBufferCopier() = default;

const render::DmaBufFormats &ForeignBufferCopier::formats() const
{
    return m_impl->formats;
}

std::unique_ptr<render::DmaBufCopy> ForeignBufferCopier::prepare(
        const render::DmaBufAttributes &source, gbm_device *target)
{
    const Format *format = formatFor(source.format);
    if (!format || !target || m_impl->lost || source.size.isEmpty())
        return nullptr;
    const auto planes = m_impl->planeCounts.find({source.format, source.modifier});
    if (planes == m_impl->planeCounts.end() || planes->second != source.planes.size()
        || !sharesOneBuffer(source.planes))
        return nullptr;
    auto copy = std::make_unique<Copy>(m_impl, target);
    return copy->importSource(source, *format) ? std::move(copy) : nullptr;
}

} // namespace orbital::backend
