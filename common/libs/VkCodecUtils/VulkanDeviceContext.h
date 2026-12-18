/*
* Copyright 2022 NVIDIA Corporation.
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

#ifndef _VULKANDEVICECONTEXT_H_
#define _VULKANDEVICECONTEXT_H_

#include <assert.h>
#include <vector>
#include <array>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vulkan_interfaces.h>
#include "VkCodecUtils/Helpers.h"
#include <VkCodecUtils/HelpersDispatchTable.h>
#include "VkCodecUtils/PresentSupport.h"
#include "VkCodecUtils/VulkanSemaphoreDump.h"

class VulkanDeviceContext : public vk::VkInterfaceFunctions {

public:

    enum LogPriority {
        LOG_DEBUG,
        LOG_INFO,
        LOG_WARN,
        LOG_ERR,
    };

    enum QueueFamilySubmitType {
        GRAPHICS = VK_QUEUE_GRAPHICS_BIT,
        COMPUTE  = VK_QUEUE_COMPUTE_BIT,
        TRANSFER = VK_QUEUE_TRANSFER_BIT,
        DECODE   = VK_QUEUE_VIDEO_DECODE_BIT_KHR,
        ENCODE   = VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
        PRESENT,
        // The queue of GetVideoDecodeCopyQueueFamilyIdx(): the decode queue at index 0 when the decode
        // family has transfers.
        DECODE_COPY,
    };

    enum {
        MAX_QUEUE_INSTANCES = 8,
        MAX_QUEUE_FAMILIES = 6, // Gfx, Present, Compute, Transfer, Decode, Encode
    };

    static const VkVideoCodecOperationFlagsKHR VIDEO_CODEC_OPERATIONS_DECODE =
        VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;

    static const VkVideoCodecOperationFlagsKHR VIDEO_CODEC_OPERATIONS_ENCODE =
        VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
        VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;

    static const VkVideoCodecOperationFlagsKHR VIDEO_CODEC_OPERATIONS_ALL =
        VIDEO_CODEC_OPERATIONS_DECODE |
        VIDEO_CODEC_OPERATIONS_ENCODE;

    VulkanDeviceContext();

    VkInstance getInstance() const {
        return m_instance;
    }

    VkPhysicalDevice getPhysicalDevice() const {
        return m_physDevice;
    }

    VkDevice getDevice() const {
        return m_device;
    }

    int32_t GetGfxQueueFamilyIdx() const { return m_gfxQueueFamily; }
    VkQueue GetGfxQueue() const { return m_gfxQueue; }
    int32_t GetComputeQueueFamilyIdx() const { return m_computeQueueFamily; }
    VkQueue GetComputeQueue() const { return m_computeQueue; }
    int32_t GetPresentQueueFamilyIdx() const { return m_presentQueueFamily; }
    VkQueue GetPresentQueue() const { return m_presentQueue; }
    int32_t GetTransferQueueFamilyIdx() const { return m_transferQueueFamily; }
    VkQueue GetTransferQueue() const { return m_trasferQueue; }
    int32_t GetVideoDecodeQueueFamilyIdx() const { return m_videoDecodeQueueFamily; }
    int32_t GetVideoDecodeDefaultQueueIndex() const { return m_videoDecodeDefaultQueueIndex; }
    int32_t GetVideoDecodeNumQueues() const { return m_videoDecodeNumQueues; }
    VkQueue GetVideoDecodeQueue(int32_t index = 0) const {
        if ((size_t)index >= m_videoDecodeQueues.size()) {
            return VK_NULL_HANDLE;
        }
        return m_videoDecodeQueues[index];
    }
    int32_t GetVideoEncodeQueueFamilyIdx() const { return m_videoEncodeQueueFamily; }
    int32_t GetVideoEncodeDefaultQueueIndex() const { return m_videoEncodeDefaultQueueIndex; }
    int32_t GetVideoEncodeNumQueues() const { return m_videoEncodeNumQueues; }
    VkQueue GetVideoEncodeQueue(int32_t index = 0) const {
        if ((size_t)index >= m_videoEncodeQueues.size()) {
            return VK_NULL_HANDLE;
        }
        return m_videoEncodeQueues[index];
    }
    bool    GetVideoDecodeQueryResultStatusSupport() const { return m_videoDecodeQueryResultStatusSupport; }
    bool    GetVideoEncodeQueryResultStatusSupport() const { return m_videoEncodeQueryResultStatusSupport; }
    VkQueueFlags GetVideoDecodeQueueFlag() const { return m_videoDecodeQueueFlags; }
    VkQueueFlags GetVideoEncodeQueueFlag() const { return m_videoEncodeQueueFlags; }
    // The family that copies the images of the video decode family (a decoder's copy to a linear image,
    // a client's image readback or upload): the decode family when it supports transfers; otherwise
    // the transfer-capable family a copy needs least of, by capability: a transfer-only family with a
    // (1,1,1) image transfer granularity, then a compute family without graphics, then a graphics
    // family. -1 without a decode family.
    int32_t GetVideoDecodeCopyQueueFamilyIdx() const { return m_videoDecodeCopyQueueFamily; }
    // Whether the copies of decoded images need a queue family other than the decode family. Images
    // that both use are then created concurrent over the two families, and a copy waits for the decode
    // on a semaphore.
    bool HasSeparateVideoDecodeCopyQueueFamily() const {
        return (m_videoDecodeCopyQueueFamily >= 0) && (m_videoDecodeCopyQueueFamily != m_videoDecodeQueueFamily);
    }
    // The queue of GetVideoDecodeCopyQueueFamilyIdx(), once the device has decode queues. A device the
    // caller created (CreateVulkanDevice() with a VkDevice) has none in a separate family.
    VkQueue GetVideoDecodeCopyQueue() const { return m_videoDecodeCopyQueue; }
    // The lock of a queue for one host access to it: a submit, a present or a wait for idle, which
    // Vulkan requires to be externally synchronized. The lock is the queue's, whichever role names
    // it: one VkQueue can be the graphics and the present queue, or the compute queue and a queue a
    // filter retrieves itself, and every holder of the handle takes the same mutex.
    class MtQueueMutex {

    public:
        MtQueueMutex(const VulkanDeviceContext* devCtx, const QueueFamilySubmitType submitType, const int32_t queueIndex)
            : m_queue(VK_NULL_HANDLE)
            , m_mutex(nullptr)
        {
            switch (submitType) {
            case GRAPHICS:
                m_queue = devCtx->m_gfxQueue;
                break;
            case COMPUTE:
                m_queue = devCtx->m_computeQueue;
                break;
            case TRANSFER:
                m_queue = devCtx->m_trasferQueue;
                break;
            case DECODE:
                assert((queueIndex >= 0) && (queueIndex < devCtx->m_videoDecodeNumQueues));
                if ((queueIndex >= 0) && ((size_t)queueIndex < devCtx->m_videoDecodeQueues.size())) {
                    m_queue = devCtx->m_videoDecodeQueues[queueIndex];
                }
                break;
            case ENCODE:
                assert((queueIndex >= 0) && (queueIndex < devCtx->m_videoEncodeNumQueues));
                if ((queueIndex >= 0) && ((size_t)queueIndex < devCtx->m_videoEncodeQueues.size())) {
                    m_queue = devCtx->m_videoEncodeQueues[queueIndex];
                }
                break;
            case PRESENT:
                m_queue = devCtx->m_presentQueue;
                break;
            case DECODE_COPY:
                m_queue = devCtx->m_videoDecodeCopyQueue;
                break;
            default:
                assert(!"Invalid queue type!");
                break;
            }
            Lock(devCtx);
        }

        // A queue the caller holds the handle of.
        MtQueueMutex(const VulkanDeviceContext* devCtx, VkQueue queue)
            : m_queue(queue)
            , m_mutex(nullptr)
        {
            Lock(devCtx);
        }

        MtQueueMutex(const MtQueueMutex&) = delete;
        MtQueueMutex& operator=(const MtQueueMutex&) = delete;

        ~MtQueueMutex() {
            if (m_mutex) {
                m_mutex->unlock();
                m_mutex = nullptr;
            }
        }

        VkQueue GetQueue() {
            return m_queue;
        }

        operator VkQueue() { return m_queue; }

        operator bool() { return (m_queue != VK_NULL_HANDLE); }

    private:
        void Lock(const VulkanDeviceContext* devCtx) {
            if (m_queue != VK_NULL_HANDLE) {
                m_mutex = &devCtx->GetQueueMutex(m_queue);
                m_mutex->lock();
            }
        }

        VkQueue     m_queue;
        std::mutex* m_mutex;
    };

    VkResult MultiThreadedQueueSubmit(const QueueFamilySubmitType submitType, const int32_t queueIndex,
                                      uint32_t submitCount, const VkSubmitInfo2KHR* pSubmits, VkFence fence,
                                      const char* submissionName = nullptr,
                                      uint64_t decodeEncodeOrder = UINT64_MAX,
                                      uint64_t displayInputOrder = UINT64_MAX) const
    {
        MtQueueMutex queue(this, submitType, queueIndex);
        if (queue) {

            // Dump semaphore info for debugging
            if (false) {
                for (uint32_t i = 0; i < submitCount; i++) {
                    VulkanSemaphoreDump::DumpSemaphoreInfo(pSubmits[i], submissionName, decodeEncodeOrder, displayInputOrder);
                }
            }

            return QueueSubmit2KHR(queue, submitCount, pSubmits, fence);
        } else {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

    VkResult MultiThreadedQueueWaitIdle(const QueueFamilySubmitType submitType, const int32_t queueIndex) const
    {
        MtQueueMutex queue(this, submitType, queueIndex);
        if (queue) {
            return QueueWaitIdle(queue);
        } else {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

    void GetMemoryProperties(VkPhysicalDeviceMemoryProperties& physicalDeviceMemoryProperties) const {
        if (m_physDevice) {
            GetPhysicalDeviceMemoryProperties(m_physDevice, &physicalDeviceMemoryProperties);
        }
    }

    operator VkDevice() const { return m_device; }

    // Returns the driver's verdict rather than discarding it. A wait that
    // does not return VK_SUCCESS has not proved the device is idle, and a
    // shutdown that treats it as if it had lets a caller reclaim memory the
    // GPU is still reading.
    VkResult DeviceWaitIdle() const;

    ~VulkanDeviceContext();

    int32_t AddRequiredDeviceExtension(const char* deviceExtensionName) {
        m_reqDeviceExtensions.push_back(deviceExtensionName);
        return (int32_t)m_reqDeviceExtensions.size();
    }

    const VkExtensionProperties* FindExtension(
        const std::vector<VkExtensionProperties>& extensions,
        const char* name) const;

    const VkExtensionProperties* FindInstanceExtension(const char* name) const;

    const VkExtensionProperties* FindDeviceExtension(const char* name) const;
    const char * FindRequiredDeviceExtension(const char* name) const;

    // True when the device was created for descriptor buffers: VK_EXT_descriptor_buffer and
    // VK_KHR_buffer_device_address are enabled, VK_KHR_push_descriptor is not, and the descriptorBuffer and
    // bufferDeviceAddress features are on.
    // The descriptor set layouts then use descriptor buffers (VulkanDescriptorSetLayout::CreateDescriptorSet).
    bool UsesDescriptorBuffers() const { return m_descriptorBufferEnabled; }
    // The device enables every core feature it has, robustBufferAccess among them, which sets the size of a
    // buffer descriptor in a descriptor buffer.
    bool IsRobustBufferAccessEnabled() const { return m_robustBufferAccessEnabled; }
    // storageBuffer8BitAccess and storageBuffer16BitAccess, enabled when the device has them: the compute
    // filter's YCbCr buffers hold their samples in 8- and 16-bit storage buffer elements.
    bool HasStorageBuffer8BitAccess() const { return m_storageBuffer8BitAccess; }
    bool HasStorageBuffer16BitAccess() const { return m_storageBuffer16BitAccess; }

    void PrintExtensions(bool deviceExt = false) const;

    // Keep the Vulkan loader (libvulkan.so.1 / vulkan-1.dll) mapped for
    // the process lifetime: this context's destructor will NOT
    // dlclose()/FreeLibrary() it.
    //
    // Closing it is right for a standalone sample that owns its process.
    // It is wrong wherever anything ELSE in the process has resolved
    // Vulkan entry points out of the same shared object -- for example an
    // embedder's own dispatch table bound to the same libvulkan -- because
    // the unload invalidates their function pointers while they
    // still hold them. The encoder context sets this in both of its
    // modes, including for a context it creates and releases inside one
    // call; nothing else in the tree does.
    //
    // One-way: there is deliberately no way to un-retain. A second owner
    // asking for retention must not be able to have it revoked by the
    // first.
    void RetainLoaderHandle() { m_retainedLibHandle = true; }

#if !defined(_WIN32)
    typedef void* VulkanLibraryHandleType;
#else
    typedef HMODULE VulkanLibraryHandleType;
#endif

    VkResult InitVulkanDevice(const char * pAppName,
                              VkInstance vkInstance = VK_NULL_HANDLE,
                              bool verbose = false,
                              const char * pCustomLoader = nullptr);

    VkResult InitVulkanDecoderDevice(const char * pAppName,
                                     VkInstance vkInstance = VK_NULL_HANDLE,
                                     VkVideoCodecOperationFlagsKHR videoCodecs = VIDEO_CODEC_OPERATIONS_ALL,
                                     bool enableWsi = false,
                                     bool enableWsiDirectMode = false,  // must be false: not supported
                                     bool enableValidation = false,
                                     bool enableVerboseValidation = false,
                                     bool enbaleVerboseDump = false,
                                     bool enableInlineSessionParameters = false,
                                     const char * pCustomLoader = nullptr);

    VkResult AddReqInstanceLayers(const char* const* requiredInstanceLayers, bool verbose = false);
    VkResult CheckAllInstanceLayers(bool verbose = false);
    VkResult AddReqInstanceExtensions(const char* const* requiredInstanceExtensions, bool verbose = false);
    VkResult AddReqInstanceExtension(const char* requiredInstanceExtension, bool verbose = false);
    VkResult CheckAllInstanceExtensions(bool verbose = false);
    VkResult AddReqDeviceExtensions(const char* const* requiredDeviceExtensions, bool verbose = false);
    VkResult AddReqDeviceExtension(const char* requiredDeviceExtension, bool verbose = false);
    VkResult AddOptDeviceExtensions(const char* const* optionalDeviceExtensions, bool verbose = false);
    bool HasAllDeviceExtensions(VkPhysicalDevice physDevice, const char* printMissingDeviceExt = nullptr);

    bool DebugReportCallback(VkDebugReportFlagsEXT flags, VkDebugReportObjectTypeEXT obj_type,
                             uint64_t object, size_t location,
                             int32_t msg_code, const char *layer_prefix, const char *msg);

    static VKAPI_ATTR VkBool32 VKAPI_CALL DebugUtilsMessengerCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
        VkDebugUtilsMessageTypeFlagsEXT messageType,
        const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
        void* pUserData);

    // Adopt a caller-supplied physical device WITHOUT queue selection.
    //
    // For capability probing on an ADOPT-mode context. The queries
    // it enables -- vkGetPhysicalDeviceVideoCapabilitiesKHR and
    // vkGetPhysicalDeviceVideoFormatPropertiesKHR -- are physical-device-level
    // and need no queue family and no VkDevice, so running the full candidate
    // scan is both unnecessary and wrong here: the caller has already chosen
    // the device, and asking InitPhysicalDevice to re-derive it forces a queue
    // request the probe has no use for.
    //
    // Populates the device-extension list, so callers do not have to re-query
    // it themselves the way the capability path used to.
    //
    // Does NOT set any queue family. Anything that creates a VkDevice must go
    // through InitPhysicalDevice() instead.
    VkResult AdoptPhysicalDevice(VkPhysicalDevice physicalDevice);

    VkResult InitPhysicalDevice(int32_t deviceId, const vk::DeviceUuidUtils& deviceUuid,
                                const VkQueueFlags requestQueueTypes =  (VK_QUEUE_GRAPHICS_BIT |
                                                                   /*  VK_QUEUE_COMPUTE_BIT |  */
                                                                   /* VK_QUEUE_TRANSFER_BIT | */
                                                                   VK_QUEUE_VIDEO_DECODE_BIT_KHR |
                                                                   VK_QUEUE_VIDEO_ENCODE_BIT_KHR ),
                                const PresentSupport* pPresentSupport = nullptr,
                                const VkQueueFlags requestVideoDecodeQueueMask = VK_QUEUE_VIDEO_DECODE_BIT_KHR |
                                                                                 VK_QUEUE_TRANSFER_BIT,
                                const VkVideoCodecOperationFlagsKHR requestVideoDecodeQueueOperations =
                                                                  VIDEO_CODEC_OPERATIONS_DECODE,
                                const VkQueueFlags requestVideoEncodeQueueMask = VK_QUEUE_VIDEO_ENCODE_BIT_KHR |
                                                                                 VK_QUEUE_TRANSFER_BIT,
                                const VkVideoCodecOperationFlagsKHR requestVideoEncodeQueueOperations =
                                                                  VIDEO_CODEC_OPERATIONS_ENCODE,
                                VkPhysicalDevice vkPhysicalDevice = VK_NULL_HANDLE);

    VkResult CreateVulkanDevice(int32_t numDecodeQueues = 1,
                                int32_t numEncodeQueues = 0,
                                VkVideoCodecOperationFlagsKHR videoCodecs = VIDEO_CODEC_OPERATIONS_ALL,
                                bool createTransferQueue = false,
                                bool createGraphicsQueue = false,
                                bool createPresentQueue = false,
                                bool createComputeQueue = false,
                                VkDevice vkDevice = VK_NULL_HANDLE);

    // Imported-device support: override the queue families the
    // internal InitPhysicalDevice() probe selected with the families the
    // CALLER created queues for on its imported VkDevice. Must be called
    // after InitPhysicalDevice() and before CreateVulkanDevice(). Passing
    // UINT32_MAX for an index keeps the probed family (no override).
    //
    // Rationale: for an imported VkDevice the library never creates queues;
    // it only vkGetDeviceQueue()s them. The probe picks families purely from
    // the physical device's properties, which may legally differ from the
    // families the caller's vkCreateDevice actually requested queues on --
    // and vkGetDeviceQueue on a family the device was not created with is
    // undefined behavior. The override is validated against the physical
    // device: the family index must exist, the encode family must expose
    // VK_QUEUE_VIDEO_ENCODE_BIT_KHR and support videoEncodeQueueOperations,
    // and the compute family must expose VK_QUEUE_COMPUTE_BIT.
    VkResult OverrideImportedQueueFamilies(
        uint32_t videoEncodeQueueFamilyIndex,
        VkVideoCodecOperationFlagsKHR videoEncodeQueueOperations,
        uint32_t computeQueueFamilyIndex);

    VkResult InitDebugReport(bool validate = false, bool validateVerbose = false);

    // Validation-error accounting.
    //
    // Printing is not a gate: a test can emit a VUID on every dispatch and still report
    // success, because the debug callbacks only log. Counting the errors is what lets a
    // harness fail the run on them -- vk_filter_test exits nonzero on a nonzero count.
    //
    // Counts ERROR-severity messages and the warnings the layer files under
    // Undefined-Value- (an access whose result is undefined), those not in the
    // suppressed-id list. Zero unless the validation layers are enabled.
    static uint32_t GetValidationErrorCount();
    static void     ResetValidationErrorCount();
private:

    static PFN_vkGetInstanceProcAddr LoadVk(VulkanLibraryHandleType &vulkanLibHandle,
                                            const char * pCustomLoader = nullptr);

    VkResult InitVkInstance(const char * pAppName, VkInstance vkInstance = VK_NULL_HANDLE, bool verbose = false);

    VkResult PopulateInstanceExtensions();

    VkResult PopulateDeviceExtensions();

    // The mutex of a queue, made on its first use: one for each VkQueue handle, so that every
    // MtQueueMutex of that queue takes the same one.
    std::mutex& GetQueueMutex(VkQueue queue) const;

private:
    VulkanLibraryHandleType m_libHandle;
    VkInstance m_instance;
    VkPhysicalDevice m_physDevice;
    int32_t  m_gfxQueueFamily;
    int32_t  m_computeQueueFamily;
    int32_t  m_presentQueueFamily;
    int32_t  m_transferQueueFamily;
    int32_t  m_transferNumQueues;
    int32_t  m_videoDecodeQueueFamily;
    int32_t  m_videoDecodeDefaultQueueIndex;
    int32_t  m_videoDecodeNumQueues;
    int32_t  m_videoEncodeQueueFamily;
    int32_t  m_videoEncodeDefaultQueueIndex;
    int32_t  m_videoEncodeNumQueues;
    int32_t  m_videoDecodeEncodeComputeQueueFamily;
    int32_t  m_videoDecodeEncodeComputeNumQueues;
    int32_t  m_videoDecodeCopyQueueFamily;
    VkQueueFlags m_videoDecodeQueueFlags;
    VkQueueFlags m_videoEncodeQueueFlags;
    uint32_t m_importedInstanceHandle : 1;
    // See RetainLoaderHandle(): suppresses the destructor's unload.
    uint32_t m_retainedLibHandle : 1;
    uint32_t m_importedDeviceHandle : 1;
    uint32_t m_videoDecodeQueryResultStatusSupport : 1;
    uint32_t m_videoEncodeQueryResultStatusSupport : 1;
    VkDevice                m_device;
    VkQueue                 m_gfxQueue;
    VkQueue                 m_computeQueue;
    VkQueue                 m_trasferQueue;
    VkQueue                 m_presentQueue;
    VkQueue                 m_videoDecodeCopyQueue;
    std::vector<VkQueue>    m_videoDecodeQueues;
    std::vector<VkQueue>    m_videoEncodeQueues;
    // The mutex of each queue MtQueueMutex has locked, by handle (GetQueueMutex()).
    mutable std::mutex                                               m_queueMutexesLock;
    mutable std::unordered_map<VkQueue, std::unique_ptr<std::mutex>> m_queueMutexes;
    bool                               m_descriptorBufferEnabled = false;
    bool                               m_robustBufferAccessEnabled = false;
    bool                               m_storageBuffer8BitAccess = false;
    bool                               m_storageBuffer16BitAccess = false;
    VkDebugReportCallbackEXT           m_debugReport = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT           m_debugUtilsMessenger = VK_NULL_HANDLE;
    PFN_vkCreateDebugUtilsMessengerEXT  m_createDebugUtilsMessengerEXT = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT m_destroyDebugUtilsMessengerEXT = nullptr;
    std::vector<const char *>          m_reqInstanceLayers;
    std::vector<const char *>          m_reqInstanceExtensions;
    std::vector<const char *>          m_requestedDeviceExtensions;
    std::vector<const char *>          m_optDeviceExtensions;
    std::vector<const char *>          m_reqDeviceExtensions;
    std::vector<VkExtensionProperties> m_instanceExtensions;
    std::vector<VkExtensionProperties> m_deviceExtensions;
};

#endif /* _VULKANDEVICECONTEXT_H_ */
