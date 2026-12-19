/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * vkva-implicit-sync-probe [--vendor 0xVVVV] [--device 0xDDDD] [--modifier 0xMMMM] [--ms N]: whether
 * a reader of a dma-buf on this GPU waits for a write fence attached to the buffer, Linux implicit
 * synchronization. A VA client that reads a decoded surface without vaSyncSurface (Chromium) relies
 * on it. The GPU is the first Vulkan device of the vendor (NVIDIA by default), or the one with the
 * --device ID on a machine with several.
 *
 * A producer VkDevice writes an exportable image at the end of a chain of copies that takes about
 * --ms milliseconds (500). Each case resets the image to an old pattern, submits the producer job,
 * optionally attaches the job's SYNC_FD to the dma-buf as a write fence
 * (DMA_BUF_IOCTL_IMPORT_SYNC_FILE), and lets a reader read the buffer at once:
 *
 *   poll         poll(POLLIN) on the dma-buf with no timeout: a write fence is pending
 *   vulkan       a second VkDevice on the GPU, the image imported before the job
 *   egl          EGL on the GPU's device platform, an EGLImage imported before the job, glReadPixels
 *   egl-late     the same with the EGLImage imported after the fence was attached
 *   explicit     DMA_BUF_IOCTL_EXPORT_SYNC_FILE, imported into the reader VkDevice as a semaphore
 *                its copy waits on
 *   egl-fence    the job's sync file as an EGL_ANDROID_native_fence_sync fence the GL context waits on
 *
 * A reader waited when it read the new pattern and the producer had finished when the read
 * completed; it did not wait when it read the old pattern, or a mix, while the producer still ran.
 * The cases without an attached fence are the controls: a reader that "waits" there is serialized
 * with the producer by something else, and the attached cases say nothing.
 */

#if VA_API_SUPPORT

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// ---- GL, loaded through eglGetProcAddress (no GLES headers needed) ----

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
constexpr GLint GL_NEAREST = 0x2600;
constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
constexpr GLenum GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum GL_RGBA = 0x1908;
constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
constexpr GLenum GL_PACK_ALIGNMENT = 0x0D05;

struct Gl {
    void (*GenTextures)(GLsizei, GLuint*);
    void (*DeleteTextures)(GLsizei, const GLuint*);
    void (*BindTexture)(GLenum, GLuint);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*GenFramebuffers)(GLsizei, GLuint*);
    void (*DeleteFramebuffers)(GLsizei, const GLuint*);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*CheckFramebufferStatus)(GLenum);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
    void (*PixelStorei)(GLenum, GLint);
    void (*Finish)(void);
    GLenum (*GetError)(void);
    void (*EGLImageTargetTexture2DOES)(GLenum, void*);
};

// DRM_FORMAT_ABGR8888: R, G, B, A bytes in memory order, VK_FORMAT_R8G8B8A8_UNORM.
constexpr uint32_t kFourccAbgr8888 = 'A' | ('B' << 8) | ('2' << 16) | ('4' << 24);
constexpr uint32_t kWidth = 256;
constexpr uint32_t kHeight = 256;
constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;

double NowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

[[noreturn]] void Fail(const char* what, long code = 0) {
    fprintf(stderr, "vkva-implicit-sync-probe: %s (%ld)\n", what, code);
    exit(2);
}

void Check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) {
        Fail(what, result);
    }
}

#define LOAD_DEVICE(dev, name) reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(dev, #name))

// ---- Vulkan ----

struct Device {
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR getMemoryFd = nullptr;
    PFN_vkGetMemoryFdPropertiesKHR getMemoryFdProperties = nullptr;
    PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
    PFN_vkImportSemaphoreFdKHR importSemaphoreFd = nullptr;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT getImageModifier = nullptr;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
};

VkPhysicalDevice g_physical = VK_NULL_HANDLE;
uint32_t g_family = 0;
VkPhysicalDeviceMemoryProperties g_memory = {};

uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < g_memory.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && ((g_memory.memoryTypes[i].propertyFlags & flags) == flags)) {
            return i;
        }
    }
    Fail("no memory type", static_cast<long>(bits));
}

Device CreateDevice() {
    const char* extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
                                VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = g_family;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    VkDeviceCreateInfo info = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    info.enabledExtensionCount = sizeof(extensions) / sizeof(extensions[0]);
    info.ppEnabledExtensionNames = extensions;
    Device d;
    Check(vkCreateDevice(g_physical, &info, nullptr, &d.device), "vkCreateDevice");
    vkGetDeviceQueue(d.device, g_family, 0, &d.queue);
    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = g_family;
    Check(vkCreateCommandPool(d.device, &poolInfo, nullptr, &d.pool), "vkCreateCommandPool");
    d.getMemoryFd = LOAD_DEVICE(d.device, vkGetMemoryFdKHR);
    d.getMemoryFdProperties = LOAD_DEVICE(d.device, vkGetMemoryFdPropertiesKHR);
    d.getSemaphoreFd = LOAD_DEVICE(d.device, vkGetSemaphoreFdKHR);
    d.importSemaphoreFd = LOAD_DEVICE(d.device, vkImportSemaphoreFdKHR);
    d.getImageModifier = LOAD_DEVICE(d.device, vkGetImageDrmFormatModifierPropertiesEXT);
    return d;
}

Buffer CreateBuffer(const Device& d, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags) {
    Buffer b;
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    Check(vkCreateBuffer(d.device, &info, nullptr, &b.buffer), "vkCreateBuffer");
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(d.device, b.buffer, &requirements);
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = MemoryType(requirements.memoryTypeBits, flags);
    Check(vkAllocateMemory(d.device, &allocate, nullptr, &b.memory), "vkAllocateMemory buffer");
    Check(vkBindBufferMemory(d.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        Check(vkMapMemory(d.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
    }
    return b;
}

VkCommandBuffer Begin(const Device& d) {
    VkCommandBufferAllocateInfo allocate = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = d.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer cb;
    Check(vkAllocateCommandBuffers(d.device, &allocate, &cb), "vkAllocateCommandBuffers");
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(cb, &begin), "vkBeginCommandBuffer");
    return cb;
}

// Ownership of the shared image moves between the device's queue family and the foreign one
// (VK_EXT_queue_family_foreign) around every use; the layout stays GENERAL.
void Ownership(VkCommandBuffer cb, VkImage image, bool acquire) {
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = acquire ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = acquire ? VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT : 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_FOREIGN_EXT : g_family;
    barrier.dstQueueFamilyIndex = acquire ? g_family : VK_QUEUE_FAMILY_FOREIGN_EXT;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, acquire ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                         acquire ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &barrier);
}

void TransferBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0,
                         nullptr);
}

VkFence Submit(const Device& d, VkCommandBuffer cb, VkSemaphore wait, VkSemaphore signal) {
    Check(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
    VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    Check(vkCreateFence(d.device, &fenceInfo, nullptr, &fence), "vkCreateFence");
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cb;
    submit.waitSemaphoreCount = (wait != VK_NULL_HANDLE) ? 1 : 0;
    submit.pWaitSemaphores = &wait;
    submit.pWaitDstStageMask = &stage;
    submit.signalSemaphoreCount = (signal != VK_NULL_HANDLE) ? 1 : 0;
    submit.pSignalSemaphores = &signal;
    Check(vkQueueSubmit(d.queue, 1, &submit, fence), "vkQueueSubmit");
    return fence;
}

void Finish(const Device& d, VkFence fence, VkCommandBuffer cb) {
    Check(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    vkDestroyFence(d.device, fence, nullptr);
    vkFreeCommandBuffers(d.device, d.pool, 1, &cb);
}

// ---- the shared image ----

struct Shared {
    uint64_t modifier = 0;
    VkSubresourceLayout layout = {};
    int fd = -1;
    VkImage producerImage = VK_NULL_HANDLE;
    VkDeviceMemory producerMemory = VK_NULL_HANDLE;
    VkImage readerImage = VK_NULL_HANDLE;
    VkDeviceMemory readerMemory = VK_NULL_HANDLE;
};

std::vector<uint64_t> VulkanModifiers() {
    VkDrmFormatModifierPropertiesListEXT list = {VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 properties = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
    vkGetPhysicalDeviceFormatProperties2(g_physical, kFormat, &properties);
    std::vector<VkDrmFormatModifierPropertiesEXT> modifiers(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = modifiers.data();
    vkGetPhysicalDeviceFormatProperties2(g_physical, kFormat, &properties);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    std::vector<uint64_t> out;
    for (const auto& m : modifiers) {
        if ((m.drmFormatModifierPlaneCount == 1) && ((m.drmFormatModifierTilingFeatures & needed) == needed)) {
            out.push_back(m.drmFormatModifier);
        }
    }
    return out;
}

VkImage CreateImage(const Device& d, const uint64_t* modifier, const VkSubresourceLayout* layout) {
    VkExternalMemoryImageCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageDrmFormatModifierListCreateInfoEXT list = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
    VkImageDrmFormatModifierExplicitCreateInfoEXT explicitInfo = {
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    VkSubresourceLayout plane = {};
    if (layout != nullptr) {
        plane = *layout;
        plane.size = 0;  // VUID-VkImageDrmFormatModifierExplicitCreateInfoEXT-size-02267
        explicitInfo.drmFormatModifier = *modifier;
        explicitInfo.drmFormatModifierPlaneCount = 1;
        explicitInfo.pPlaneLayouts = &plane;
        external.pNext = &explicitInfo;
    } else {
        list.drmFormatModifierCount = 1;
        list.pDrmFormatModifiers = modifier;
        external.pNext = &list;
    }
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = kFormat;
    info.extent = {kWidth, kHeight, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image;
    Check(vkCreateImage(d.device, &info, nullptr, &image), "vkCreateImage");
    return image;
}

void CreateShared(const Device& producer, const Device& reader, uint64_t modifier, Shared* s) {
    s->producerImage = CreateImage(producer, &modifier, nullptr);
    VkImageDrmFormatModifierPropertiesEXT chosen = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    Check(producer.getImageModifier(producer.device, s->producerImage, &chosen), "modifier of the image");
    s->modifier = chosen.drmFormatModifier;
    VkImageSubresource plane = {VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    vkGetImageSubresourceLayout(producer.device, s->producerImage, &plane, &s->layout);

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(producer.device, s->producerImage, &requirements);
    VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = s->producerImage;
    VkExportMemoryAllocateInfo exportInfo = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &dedicated};
    exportInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exportInfo};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Check(vkAllocateMemory(producer.device, &allocate, nullptr, &s->producerMemory), "vkAllocateMemory export");
    Check(vkBindImageMemory(producer.device, s->producerImage, s->producerMemory, 0), "vkBindImageMemory export");
    VkMemoryGetFdInfoKHR getFd = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    getFd.memory = s->producerMemory;
    getFd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    Check(producer.getMemoryFd(producer.device, &getFd, &s->fd), "vkGetMemoryFdKHR");

    // The reader imports the same dma-buf with the producer's modifier and plane layout.
    s->readerImage = CreateImage(reader, &s->modifier, &s->layout);
    VkMemoryFdPropertiesKHR fdProperties = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    Check(reader.getMemoryFdProperties(reader.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, s->fd, &fdProperties),
          "vkGetMemoryFdPropertiesKHR");
    VkMemoryRequirements readerRequirements;
    vkGetImageMemoryRequirements(reader.device, s->readerImage, &readerRequirements);
    VkMemoryDedicatedAllocateInfo readerDedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    readerDedicated.image = s->readerImage;
    VkImportMemoryFdInfoKHR import = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &readerDedicated};
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import.fd = dup(s->fd);
    VkMemoryAllocateInfo readerAllocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    readerAllocate.allocationSize = readerRequirements.size;
    readerAllocate.memoryTypeIndex = MemoryType(readerRequirements.memoryTypeBits & fdProperties.memoryTypeBits, 0);
    Check(vkAllocateMemory(reader.device, &readerAllocate, nullptr, &s->readerMemory), "vkAllocateMemory import");
    Check(vkBindImageMemory(reader.device, s->readerImage, s->readerMemory, 0), "vkBindImageMemory import");
}

// ---- EGL ----

struct Egl {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    bool nativeFence = false;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLWAITSYNCKHRPROC waitSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    std::vector<uint64_t> modifiers;  // ABGR8888 modifiers EGL imports into GL_TEXTURE_2D
    Gl gl = {};
};

template <typename T>
void LoadGl(T* slot, const char* name) {
    *slot = reinterpret_cast<T>(eglGetProcAddress(name));
    if (*slot == nullptr) {
        Fail(name);
    }
}

bool HasExtension(const char* list, const char* name) {
    if (list == nullptr) {
        return false;
    }
    const size_t n = strlen(name);
    for (const char* p = list; (p = strstr(p, name)) != nullptr; p += n) {
        if (((p == list) || (p[-1] == ' ')) && ((p[n] == ' ') || (p[n] == '\0'))) {
            return true;
        }
    }
    return false;
}

// EGL on the device platform: the EGL device of NVIDIA's EGL whose DRM node is the Vulkan
// device's. GLVND lists the node once per vendor library; Mesa's cannot drive the NVIDIA GPU.
bool CreateEgl(dev_t primary, Egl* e) {
    auto queryDevices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
    auto queryDeviceString = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    auto platformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!queryDevices || !queryDeviceString || !platformDisplay) {
        printf("egl: no EGL_EXT_device_enumeration / platform_device\n");
        return false;
    }
    EGLDeviceEXT devices[16];
    EGLint count = 0;
    queryDevices(16, devices, &count);
    EGLint major = 0, minor = 0;
    for (EGLint i = 0; (i < count) && (e->display == EGL_NO_DISPLAY); i++) {
        const char* file = queryDeviceString(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        struct stat st;
        if (!file || (stat(file, &st) != 0) || (st.st_rdev != primary)) {
            continue;
        }
        EGLDisplay display = platformDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr);
        if ((display == EGL_NO_DISPLAY) || !eglInitialize(display, &major, &minor)) {
            continue;
        }
        const char* vendor = eglQueryString(display, EGL_VENDOR);
        printf("egl: device %d, %s, vendor %s\n", i, file, vendor ? vendor : "?");
        if (vendor && strstr(vendor, "NVIDIA")) {
            e->display = display;
        } else {
            eglTerminate(display);
        }
    }
    if (e->display == EGL_NO_DISPLAY) {
        printf("egl: no NVIDIA EGL device on the Vulkan device's DRM node\n");
        return false;
    }
    const char* extensions = eglQueryString(e->display, EGL_EXTENSIONS);
    printf("egl: %d.%d, %s\n", major, minor, eglQueryString(e->display, EGL_VENDOR));
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint configAttributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config;
    EGLint configs = 0;
    if (!eglChooseConfig(e->display, configAttributes, &config, 1, &configs) || (configs == 0)) {
        printf("egl: no ES3 config\n");
        return false;
    }
    const EGLint contextAttributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    e->context = eglCreateContext(e->display, config, EGL_NO_CONTEXT, contextAttributes);
    EGLSurface surface = EGL_NO_SURFACE;
    if (!HasExtension(extensions, "EGL_KHR_surfaceless_context")) {
        const EGLint pbuffer[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        surface = eglCreatePbufferSurface(e->display, config, pbuffer);
    }
    if ((e->context == EGL_NO_CONTEXT) || !eglMakeCurrent(e->display, surface, surface, e->context)) {
        printf("egl: no current context\n");
        return false;
    }
    e->createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    e->destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    e->nativeFence = HasExtension(extensions, "EGL_ANDROID_native_fence_sync") && HasExtension(extensions, "EGL_KHR_wait_sync");
    if (e->nativeFence) {
        e->createSync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
        e->waitSync = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(eglGetProcAddress("eglWaitSyncKHR"));
        e->destroySync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
    }
    printf("egl: EGL_EXT_image_dma_buf_import_modifiers %s, EGL_ANDROID_native_fence_sync %s, EGL_KHR_wait_sync %s\n",
           HasExtension(extensions, "EGL_EXT_image_dma_buf_import_modifiers") ? "yes" : "no",
           HasExtension(extensions, "EGL_ANDROID_native_fence_sync") ? "yes" : "no",
           HasExtension(extensions, "EGL_KHR_wait_sync") ? "yes" : "no");
    auto queryModifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    if (queryModifiers != nullptr) {
        EGLuint64KHR modifiers[64];
        EGLBoolean externalOnly[64];
        EGLint n = 0;
        queryModifiers(e->display, kFourccAbgr8888, 64, modifiers, externalOnly, &n);
        for (EGLint i = 0; i < n; i++) {
            if (!externalOnly[i]) {
                e->modifiers.push_back(modifiers[i]);
            }
        }
    }
    Gl& gl = e->gl;
    LoadGl(&gl.GenTextures, "glGenTextures");
    LoadGl(&gl.DeleteTextures, "glDeleteTextures");
    LoadGl(&gl.BindTexture, "glBindTexture");
    LoadGl(&gl.TexParameteri, "glTexParameteri");
    LoadGl(&gl.GenFramebuffers, "glGenFramebuffers");
    LoadGl(&gl.DeleteFramebuffers, "glDeleteFramebuffers");
    LoadGl(&gl.BindFramebuffer, "glBindFramebuffer");
    LoadGl(&gl.FramebufferTexture2D, "glFramebufferTexture2D");
    LoadGl(&gl.CheckFramebufferStatus, "glCheckFramebufferStatus");
    LoadGl(&gl.ReadPixels, "glReadPixels");
    LoadGl(&gl.PixelStorei, "glPixelStorei");
    LoadGl(&gl.Finish, "glFinish");
    LoadGl(&gl.GetError, "glGetError");
    LoadGl(&gl.EGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES");
    return true;
}

struct GlView {
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint framebuffer = 0;
};

bool ImportGl(Egl* e, const Shared& s, GlView* v) {
    const EGLint attributes[] = {EGL_WIDTH,
                                 static_cast<EGLint>(kWidth),
                                 EGL_HEIGHT,
                                 static_cast<EGLint>(kHeight),
                                 EGL_LINUX_DRM_FOURCC_EXT,
                                 static_cast<EGLint>(kFourccAbgr8888),
                                 EGL_DMA_BUF_PLANE0_FD_EXT,
                                 s.fd,
                                 EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                                 static_cast<EGLint>(s.layout.offset),
                                 EGL_DMA_BUF_PLANE0_PITCH_EXT,
                                 static_cast<EGLint>(s.layout.rowPitch),
                                 EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                                 static_cast<EGLint>(s.modifier & 0xFFFFFFFFu),
                                 EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                                 static_cast<EGLint>(s.modifier >> 32),
                                 EGL_NONE};
    v->image = e->createImage(e->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes);
    if (v->image == EGL_NO_IMAGE_KHR) {
        printf("egl: eglCreateImageKHR failed 0x%x\n", eglGetError());
        return false;
    }
    Gl& gl = e->gl;
    gl.GenTextures(1, &v->texture);
    gl.BindTexture(GL_TEXTURE_2D, v->texture);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.EGLImageTargetTexture2DOES(GL_TEXTURE_2D, v->image);
    gl.GenFramebuffers(1, &v->framebuffer);
    gl.BindFramebuffer(GL_FRAMEBUFFER, v->framebuffer);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, v->texture, 0);
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("egl: framebuffer incomplete, error 0x%x\n", gl.GetError());
        return false;
    }
    return true;
}

void ReleaseGl(Egl* e, GlView* v) {
    e->gl.DeleteFramebuffers(1, &v->framebuffer);
    e->gl.DeleteTextures(1, &v->texture);
    e->destroyImage(e->display, v->image);
    *v = GlView();
}

// ---- the cases ----

enum class Reader { Poll, Vulkan, Egl, EglLate, Explicit, EglFence };

struct Case {
    const char* name;
    Reader reader;
    bool attach;
};

struct Context {
    Device producer;
    Device reader;
    Shared shared;
    Buffer scratch;   // device-local, the producer's copy chain
    Buffer patterns;  // host-visible, old and new patterns
    Buffer readback;  // host-visible, the Vulkan reader's copy
    uint32_t copies = 0;
    VkDeviceSize half = 0;
    Egl egl;
    bool eglReady = false;
};

const VkDeviceSize kImageBytes = static_cast<VkDeviceSize>(kWidth) * kHeight * 4;

void FillImage(Context& c, uint32_t value) {
    uint32_t* p = static_cast<uint32_t*>(c.patterns.mapped);
    std::fill(p, p + kWidth * kHeight, value);
    VkCommandBuffer cb = Begin(c.producer);
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = c.shared.producerImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &barrier);
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kWidth, kHeight, 1};
    vkCmdCopyBufferToImage(cb, c.patterns.buffer, c.shared.producerImage, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    Ownership(cb, c.shared.producerImage, false);
    Finish(c.producer, Submit(c.producer, cb, VK_NULL_HANDLE, VK_NULL_HANDLE), cb);
}

// The producer job: the copy chain, then the new pattern into the image. Returns its fence and,
// in *cbOut, its command buffer, which Finish frees.
VkFence SubmitProducer(Context& c, uint32_t value, VkSemaphore signal, VkCommandBuffer* cbOut) {
    uint32_t* p = static_cast<uint32_t*>(c.patterns.mapped) + kWidth * kHeight;
    std::fill(p, p + kWidth * kHeight, value);
    VkCommandBuffer cb = Begin(c.producer);
    for (uint32_t i = 0; i < c.copies; i++) {
        VkBufferCopy region = {(i & 1) ? c.half : 0, (i & 1) ? 0 : c.half, c.half};
        vkCmdCopyBuffer(cb, c.scratch.buffer, c.scratch.buffer, 1, &region);
        TransferBarrier(cb);
    }
    Ownership(cb, c.shared.producerImage, true);
    VkBufferImageCopy region = {};
    region.bufferOffset = kImageBytes;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kWidth, kHeight, 1};
    vkCmdCopyBufferToImage(cb, c.patterns.buffer, c.shared.producerImage, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    Ownership(cb, c.shared.producerImage, false);
    *cbOut = cb;
    return Submit(c.producer, cb, VK_NULL_HANDLE, signal);
}

struct Outcome {
    std::string read;  // old, new, mixed, or a reason
    double readMs = 0;
    bool producerDoneAtRead = false;
    double producerMs = 0;
};

std::string Classify(const uint32_t* pixels, size_t count, uint32_t oldValue, uint32_t newValue) {
    size_t olds = 0, news = 0;
    for (size_t i = 0; i < count; i++) {
        olds += (pixels[i] == oldValue);
        news += (pixels[i] == newValue);
    }
    if (olds == count) {
        return "old";
    }
    if (news == count) {
        return "new";
    }
    char text[64];
    snprintf(text, sizeof(text), "mixed(%zu old, %zu new)", olds, news);
    return text;
}

int SyncFileState(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, 0);  // 0: a fence pending, 1: signaled
}

Outcome RunCase(Context& c, const Case& k, uint32_t index) {
    const uint32_t oldValue = 0x01010101u * (2 * index + 1);
    const uint32_t newValue = 0x01010101u * (2 * index + 2);
    FillImage(c, oldValue);

    GlView earlyView;
    if ((k.reader == Reader::Egl) || (k.reader == Reader::EglFence)) {
        if (!ImportGl(&c.egl, c.shared, &earlyView)) {
            return {"egl import failed"};
        }
    }

    VkExportSemaphoreCreateInfo exportInfo = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
    exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &exportInfo};
    VkSemaphore signal;
    Check(vkCreateSemaphore(c.producer.device, &semaphoreInfo, nullptr, &signal), "vkCreateSemaphore");

    const double start = NowMs();
    VkCommandBuffer producerCb = VK_NULL_HANDLE;
    VkFence producerFence = SubmitProducer(c, newValue, signal, &producerCb);
    VkSemaphoreGetFdInfoKHR getFd = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
    getFd.semaphore = signal;
    getFd.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    int syncFd = -1;
    Check(c.producer.getSemaphoreFd(c.producer.device, &getFd, &syncFd), "vkGetSemaphoreFdKHR");
    if (k.attach) {
        struct dma_buf_import_sync_file import = {DMA_BUF_SYNC_WRITE, syncFd};
        if (ioctl(c.shared.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import) != 0) {
            Fail("DMA_BUF_IOCTL_IMPORT_SYNC_FILE", errno);
        }
    }

    Outcome outcome;
    const double readStart = NowMs();
    if (k.reader == Reader::Poll) {
        outcome.read = (SyncFileState(c.shared.fd) == 0) ? "fence pending" : "no fence";
    } else if ((k.reader == Reader::Vulkan) || (k.reader == Reader::Explicit)) {
        VkSemaphore wait = VK_NULL_HANDLE;
        if (k.reader == Reader::Explicit) {
            struct dma_buf_export_sync_file exported = {DMA_BUF_SYNC_READ, -1};
            if (ioctl(c.shared.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exported) != 0) {
                Fail("DMA_BUF_IOCTL_EXPORT_SYNC_FILE", errno);
            }
            VkSemaphoreCreateInfo plain = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            Check(vkCreateSemaphore(c.reader.device, &plain, nullptr, &wait), "vkCreateSemaphore reader");
            VkImportSemaphoreFdInfoKHR importSemaphore = {VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
            importSemaphore.semaphore = wait;
            importSemaphore.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
            importSemaphore.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            importSemaphore.fd = exported.fd;
            Check(c.reader.importSemaphoreFd(c.reader.device, &importSemaphore), "vkImportSemaphoreFdKHR");
        }
        VkCommandBuffer cb = Begin(c.reader);
        Ownership(cb, c.shared.readerImage, true);
        VkBufferImageCopy region = {};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {kWidth, kHeight, 1};
        vkCmdCopyImageToBuffer(cb, c.shared.readerImage, VK_IMAGE_LAYOUT_GENERAL, c.readback.buffer, 1, &region);
        Ownership(cb, c.shared.readerImage, false);
        VkFence fence = Submit(c.reader, cb, wait, VK_NULL_HANDLE);
        Check(vkWaitForFences(c.reader.device, 1, &fence, VK_TRUE, UINT64_MAX), "reader fence");
        outcome.producerDoneAtRead = (vkGetFenceStatus(c.producer.device, producerFence) == VK_SUCCESS);
        outcome.readMs = NowMs() - readStart;
        Finish(c.reader, fence, cb);
        if (wait != VK_NULL_HANDLE) {
            vkDestroySemaphore(c.reader.device, wait, nullptr);
        }
        outcome.read = Classify(static_cast<const uint32_t*>(c.readback.mapped), kWidth * kHeight, oldValue, newValue);
    } else {
        GlView lateView;
        GlView* view = &earlyView;
        if (k.reader == Reader::EglLate) {
            if (!ImportGl(&c.egl, c.shared, &lateView)) {
                outcome.read = "egl import failed";
            }
            view = &lateView;
        }
        if (k.reader == Reader::EglFence) {
            const EGLint attributes[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, dup(syncFd), EGL_NONE};
            EGLSyncKHR sync = c.egl.createSync(c.egl.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
            if ((sync == EGL_NO_SYNC_KHR) || !c.egl.waitSync(c.egl.display, sync, 0)) {
                outcome.read = "native fence failed";
            }
            if (sync != EGL_NO_SYNC_KHR) {
                c.egl.destroySync(c.egl.display, sync);
            }
        }
        if (outcome.read.empty()) {
            std::vector<uint32_t> pixels(kWidth * kHeight);
            c.egl.gl.BindFramebuffer(GL_FRAMEBUFFER, view->framebuffer);
            c.egl.gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
            c.egl.gl.ReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            outcome.producerDoneAtRead = (vkGetFenceStatus(c.producer.device, producerFence) == VK_SUCCESS);
            outcome.readMs = NowMs() - readStart;
            outcome.read = Classify(pixels.data(), pixels.size(), oldValue, newValue);
        }
        if (k.reader == Reader::EglLate) {
            ReleaseGl(&c.egl, &lateView);
        }
    }
    if (k.reader == Reader::Poll) {
        outcome.producerDoneAtRead = (vkGetFenceStatus(c.producer.device, producerFence) == VK_SUCCESS);
        outcome.readMs = NowMs() - readStart;
    }
    Check(vkWaitForFences(c.producer.device, 1, &producerFence, VK_TRUE, UINT64_MAX), "producer fence");
    outcome.producerMs = NowMs() - start;
    vkFreeCommandBuffers(c.producer.device, c.producer.pool, 1, &producerCb);
    if (k.reader == Reader::Poll) {
        // After the job: the attached fence is signaled, and the buffer reads as idle.
        outcome.read += (SyncFileState(c.shared.fd) == 0) ? ", still pending after the job" : ", idle after the job";
    }
    vkDestroyFence(c.producer.device, producerFence, nullptr);
    vkDestroySemaphore(c.producer.device, signal, nullptr);
    close(syncFd);
    if ((k.reader == Reader::Egl) || (k.reader == Reader::EglFence)) {
        ReleaseGl(&c.egl, &earlyView);
    }
    return outcome;
}

}  // namespace

int main(int argc, char** argv) {
    uint32_t vendor = 0x10de;
    uint32_t deviceId = 0;  // 0: any device of the vendor
    uint64_t forcedModifier = UINT64_MAX;
    double targetMs = 500;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--vendor") && (i + 1 < argc)) {
            vendor = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else if (!strcmp(argv[i], "--device") && (i + 1 < argc)) {
            deviceId = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else if (!strcmp(argv[i], "--modifier") && (i + 1 < argc)) {
            forcedModifier = strtoull(argv[++i], nullptr, 0);
        } else if (!strcmp(argv[i], "--ms") && (i + 1 < argc)) {
            targetMs = atof(argv[++i]);
        } else {
            fprintf(stderr, "usage: %s [--vendor 0xVVVV] [--device 0xDDDD] [--modifier 0xMMMM] [--ms N]\n", argv[0]);
            return 2;
        }
    }

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "vkva-implicit-sync-probe";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &app;
    VkInstance instance;
    Check(vkCreateInstance(&instanceInfo, nullptr, &instance), "vkCreateInstance");
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> physicals(count);
    vkEnumeratePhysicalDevices(instance, &count, physicals.data());
    VkPhysicalDeviceDrmPropertiesEXT drm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &drm};
    VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    for (VkPhysicalDevice p : physicals) {
        vkGetPhysicalDeviceProperties2(p, &properties);
        if ((properties.properties.vendorID == vendor) && ((deviceId == 0) || (properties.properties.deviceID == deviceId))) {
            g_physical = p;
            break;
        }
    }
    if (g_physical == VK_NULL_HANDLE) {
        fprintf(stderr, "vkva-implicit-sync-probe: no Vulkan device of vendor 0x%04x and device 0x%04x\n", vendor, deviceId);
        vkDestroyInstance(instance, nullptr);
        return 2;
    }
    printf("vulkan: %s (0x%04x), %s %s\n", properties.properties.deviceName, properties.properties.deviceID, driver.driverName,
           driver.driverInfo);
    vkGetPhysicalDeviceMemoryProperties(g_physical, &g_memory);

    Context c;
    c.producer = CreateDevice();
    c.reader = CreateDevice();
    const dev_t primary = makedev(static_cast<unsigned>(drm.primaryMajor), static_cast<unsigned>(drm.primaryMinor));
    c.eglReady = CreateEgl(primary, &c.egl);

    // The modifier: the one asked for, else the first uncompressed block-linear one both Vulkan and
    // EGL take (the VA driver exports uncompressed block-linear), else LINEAR.
    const std::vector<uint64_t> vulkanModifiers = VulkanModifiers();
    printf("vulkan modifiers:");
    for (uint64_t m : vulkanModifiers) {
        printf(" 0x%" PRIx64, m);
    }
    printf("\negl modifiers (not external-only):");
    for (uint64_t m : c.egl.modifiers) {
        printf(" 0x%" PRIx64, m);
    }
    printf("\n");
    auto compressed = [](uint64_t m) { return ((m >> 23) & 7u) != 0; };
    uint64_t modifier = UINT64_MAX;
    if (forcedModifier != UINT64_MAX) {
        modifier = forcedModifier;
    } else {
        for (uint64_t m : vulkanModifiers) {
            const bool egl = !c.eglReady || std::count(c.egl.modifiers.begin(), c.egl.modifiers.end(), m);
            if (!egl || compressed(m)) {
                continue;
            }
            if ((modifier == UINT64_MAX) || ((modifier == 0) && (m != 0))) {
                modifier = m;
            }
        }
    }
    if (modifier == UINT64_MAX) {
        Fail("no common modifier");
    }
    CreateShared(c.producer, c.reader, modifier, &c.shared);
    printf("image: %ux%u R8G8B8A8, modifier 0x%016" PRIx64 ", offset %" PRIu64 ", pitch %" PRIu64 "\n", kWidth, kHeight,
           c.shared.modifier, static_cast<uint64_t>(c.shared.layout.offset), static_cast<uint64_t>(c.shared.layout.rowPitch));

    c.half = 64ull << 20;
    c.scratch = CreateBuffer(c.producer, 2 * c.half, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    c.patterns = CreateBuffer(c.producer, 2 * kImageBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    c.readback = CreateBuffer(c.reader, kImageBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

    // Calibrate the copy chain to the target duration.
    c.copies = 64;
    for (int round = 0; round < 3; round++) {
        FillImage(c, 0);
        const double t0 = NowMs();
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkFence fence = SubmitProducer(c, 0, VK_NULL_HANDLE, &cb);
        Finish(c.producer, fence, cb);
        const double ms = NowMs() - t0;
        c.copies = std::max<uint32_t>(16, static_cast<uint32_t>(c.copies * targetMs / std::max(ms, 1.0)));
        printf("calibration: %.1f ms -> %u copies\n", ms, c.copies);
    }

    const Case cases[] = {
        {"poll, no fence attached", Reader::Poll, false},
        {"poll, fence attached", Reader::Poll, true},
        {"vulkan, no fence attached", Reader::Vulkan, false},
        {"vulkan, fence attached", Reader::Vulkan, true},
        {"explicit: export sync file -> vulkan semaphore", Reader::Explicit, true},
        {"egl, no fence attached", Reader::Egl, false},
        {"egl, fence attached", Reader::Egl, true},
        {"egl-late (import after attach)", Reader::EglLate, true},
        {"egl-fence: EGL_ANDROID_native_fence_sync wait", Reader::EglFence, false},
    };
    printf("\n%-48s %-34s %10s %16s %12s\n", "case", "read", "read ms", "producer done", "producer ms");
    uint32_t index = 0;
    for (const Case& k : cases) {
        index++;
        const bool egl = (k.reader == Reader::Egl) || (k.reader == Reader::EglLate) || (k.reader == Reader::EglFence);
        if (egl && !c.eglReady) {
            printf("%-48s %-34s\n", k.name, "skipped: no EGL");
            continue;
        }
        if ((k.reader == Reader::EglFence) && !c.egl.nativeFence) {
            printf("%-48s %-34s\n", k.name, "skipped: no native fence sync");
            continue;
        }
        const Outcome o = RunCase(c, k, index);
        printf("%-48s %-34s %10.1f %16s %12.1f\n", k.name, o.read.c_str(), o.readMs, o.producerDoneAtRead ? "yes" : "no",
               o.producerMs);
    }

    // Everything goes, so that a debug driver's leak and lock checks at exit stay quiet.
    if (c.eglReady) {
        eglMakeCurrent(c.egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(c.egl.display, c.egl.context);
        eglTerminate(c.egl.display);
    }
    for (const Device* d : {&c.producer, &c.reader}) {
        vkDeviceWaitIdle(d->device);
    }
    for (Buffer* b : {&c.scratch, &c.patterns}) {
        vkDestroyBuffer(c.producer.device, b->buffer, nullptr);
        vkFreeMemory(c.producer.device, b->memory, nullptr);
    }
    vkDestroyBuffer(c.reader.device, c.readback.buffer, nullptr);
    vkFreeMemory(c.reader.device, c.readback.memory, nullptr);
    vkDestroyImage(c.producer.device, c.shared.producerImage, nullptr);
    vkFreeMemory(c.producer.device, c.shared.producerMemory, nullptr);
    vkDestroyImage(c.reader.device, c.shared.readerImage, nullptr);
    vkFreeMemory(c.reader.device, c.shared.readerMemory, nullptr);
    close(c.shared.fd);
    for (const Device* d : {&c.producer, &c.reader}) {
        vkDestroyCommandPool(d->device, d->pool, nullptr);
        vkDestroyDevice(d->device, nullptr);
    }
    vkDestroyInstance(instance, nullptr);
    return 0;
}

#endif  // VA_API_SUPPORT
