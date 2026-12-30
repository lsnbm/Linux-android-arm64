#pragma once

#include "android_drm/drm_atomic_state_manager.h"
#include "android_drm/drm_fb_importer.h"
#include "imgui_draw_data.h"
#include "render_model.h"
#include "vulkan_scanout_image.h"
#include "imgui/backends/imgui_impl_vulkan.h"
#include "logger/logger.h"
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

class VulkanDrmBackend
{
public:
    struct SubmissionTiming
    {
        int64_t present_us = 0;
        int64_t completion_us = 0;
        int64_t record_us = 0;
        int64_t submit_us = 0;
    };

private:
    DrmDevice drm_;
    DrmDisplayPipeline display_{drm_};
    DrmAtomicStateManager atomic_{display_};
    DrmFbImporter importer_{drm_};
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t queue_family_ = VK_QUEUE_FAMILY_IGNORED;
    VkExternalMemoryHandleTypeFlagBits memory_handle_type_ = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    bool copy_scanout_ = false;
    VkRenderPass render_pass_ = VK_NULL_HANDLE;
    VkCommandPool command_pool_ = VK_NULL_HANDLE;

    struct Frame
    {
        VulkanScanoutImage target;
        std::shared_ptr<DrmFbIdHandle> framebuffer;
        VkCommandBuffer command = VK_NULL_HANDLE;
        SubmissionTiming timing;
    };
    std::array<Frame, 4> frames_;
    FrameSequence sequence_;
    int queued_frame_ = -1;
    SubmissionTiming last_timing_;

    struct Submission
    {
        std::mutex lock;
        std::condition_variable changed;
        std::jthread worker;
        int frame = -1;
        int status = 0;
    } submission_;

    int CreateFrames(RenderExtent extent)
    {
        int status = 0;
        VkCommandBufferAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocation.commandPool = command_pool_;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 1;
        for (auto &frame : frames_)
        {
            if (frame.command) vkFreeCommandBuffers(device_, command_pool_, 1, &frame.command);
            frame.command = VK_NULL_HANDLE;
            frame.target.Reset();
            frame.framebuffer.reset();
            if (copy_scanout_)
            {
                status = importer_.CreateDumb(extent.width, extent.height, frame.framebuffer);
                if (status) return status;
            }
            status = frame.target.Create(physical_device_, device_, render_pass_, extent.width, extent.height, memory_handle_type_, frame.framebuffer.get());
            if (status)
            {
                std::fprintf(stderr, "DRM_INIT_FAILURE stage=scanout_image status=%d width=%u height=%u\n", status, extent.width, extent.height);
                return status;
            }
            if (!copy_scanout_)
            {
                const DrmBufferInfo buffer{extent.width, extent.height, frame.target.layout.rowPitch, frame.target.layout.offset, frame.target.allocation_size};
                status = importer_.GetOrCreateFbId(frame.target.memory_fd.get(), buffer, frame.framebuffer);
                if (status)
                {
                    std::fprintf(stderr, "DRM_INIT_FAILURE stage=framebuffer_import domain=errno status=%d pitch=%llu offset=%llu size=%llu\n", status, static_cast<unsigned long long>(buffer.pitch), static_cast<unsigned long long>(buffer.offset), static_cast<unsigned long long>(buffer.size));
                    return status;
                }
            }
            status = vkAllocateCommandBuffers(device_, &allocation, &frame.command);
            if (status) return status;
        }
        sequence_.ResetBuffers();
        return status;
    }

    int ValidatePlane(RenderExtent extent)
    {
        std::vector<uint32_t> excluded;
        for (;;)
        {
            int status = display_.Query();
            if (status) return status;
            status = atomic_.Test(frames_[0].framebuffer->id);
            if (!status) return status;
            if (status != -EINVAL && status != -ENOSPC && status != -E2BIG && status != -ERANGE) return status;
            excluded.push_back(display_.plane.info.plane_id);
            if (excluded.size() >= 256) return status;
            RenderExtent candidate = extent;
            status = display_.Configure(candidate.width, candidate.height, excluded);
            if (status) return status;
            if (candidate != extent) return -ESTALE;
        }
    }

public:
    int Open(RenderExtent extent)
    {
        int status = 0;
        status = drm_.Open();
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=drm_open domain=errno status=%d\n", status);
            return status;
        }
        status = display_.Configure(extent.width, extent.height);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=drm_configure domain=errno status=%d\n", status);
            return status;
        }
        status = display_.Query();
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=drm_query domain=errno status=%d\n", status);
            return status;
        }
        VkApplicationInfo application{};
        application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        application.pApplicationName = "LS_KTool";
        application.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instanceInfo{};
        instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instanceInfo.pApplicationInfo = &application;
        status = vkCreateInstance(&instanceInfo, nullptr, &instance_);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkCreateInstance domain=vulkan status=%d\n", status);
            instance_ = VK_NULL_HANDLE;
            return status;
        }
        uint32_t deviceCount = 0;
        status = vkEnumeratePhysicalDevices(instance_, &deviceCount, nullptr);
        if (status) return status;
        if (!deviceCount) return VK_ERROR_INITIALIZATION_FAILED;
        std::vector<VkPhysicalDevice> devices(deviceCount);
        status = vkEnumeratePhysicalDevices(instance_, &deviceCount, devices.data());
        if (status) return status;
        VkResult(VKAPI_PTR * getImageProperties)(VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *, VkImageFormatProperties2 *) = reinterpret_cast<decltype(getImageProperties)>(vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceImageFormatProperties2"));
        void(VKAPI_PTR * getSemaphoreProperties)(VkPhysicalDevice, const VkPhysicalDeviceExternalSemaphoreInfo *, VkExternalSemaphoreProperties *) = reinterpret_cast<decltype(getSemaphoreProperties)>(vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceExternalSemaphoreProperties"));
        auto getBufferProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceExternalBufferProperties"));
        if (!getImageProperties || !getSemaphoreProperties) return -ENOSYS;
        // VkResult 与 errno 的数值可能重叠，远端排查须保留能力项和原始查询结果。
        for (const auto candidate : devices)
        {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(candidate, &properties);
            if (properties.apiVersion < VK_API_VERSION_1_1)
            {
                std::fprintf(stderr, "DRM_VK_REJECT gpu=\"%s\" reason=api_version api=%u.%u.%u required=1.1\n", properties.deviceName, VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion), VK_VERSION_PATCH(properties.apiVersion));
                continue;
            }
            VkFormatProperties format{};
            vkGetPhysicalDeviceFormatProperties(candidate, VK_FORMAT_B8G8R8A8_UNORM, &format);
            constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
            if ((format.linearTilingFeatures & required) != required && (format.optimalTilingFeatures & required) != required)
            {
                std::fprintf(stderr, "DRM_VK_REJECT gpu=\"%s\" vendor=0x%x driver=0x%x reason=bgra_linear_attachment linear_features=0x%x optimal_features=0x%x required=0x%x\n", properties.deviceName, properties.vendorID, properties.driverVersion, format.linearTilingFeatures, format.optimalTilingFeatures, required);
                continue;
            }
            VkPhysicalDeviceExternalImageFormatInfo external{};
            external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            VkPhysicalDeviceImageFormatInfo2 image{};
            image.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
            image.pNext = &external;
            image.format = VK_FORMAT_B8G8R8A8_UNORM;
            image.type = VK_IMAGE_TYPE_2D;
            image.tiling = VK_IMAGE_TILING_LINEAR;
            image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            VkExternalImageFormatProperties exported{};
            exported.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
            VkImageFormatProperties2 imageProperties{};
            imageProperties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
            imageProperties.pNext = &exported;
            uint32_t extensionCount = 0;
            status = vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr);
            if (status) return status;
            std::vector<VkExtensionProperties> availableExtensions(extensionCount);
            status = vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, availableExtensions.data());
            if (status) return status;
            bool dmaBuf = false;
            for (const auto &extension : availableExtensions)
                if (!std::strcmp(extension.extensionName, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) dmaBuf = true;
            bool exportable = false;
            // 分别查询外部句柄能力；图像创建、分配和导出必须使用同一类型。
            for (const auto handle : {VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT})
            {
                if ((format.linearTilingFeatures & required) != required) break;
                if (handle == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT && !dmaBuf) continue;
                external.handleType = handle;
                exported.externalMemoryProperties = {};
                status = getImageProperties(candidate, &image, &imageProperties);
                exportable = !status && (exported.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) && (exported.externalMemoryProperties.compatibleHandleTypes & handle);
                if (exportable) break;
                std::fprintf(stderr, "DRM_VK_EXTERNAL gpu=\"%s\" format=%d tiling=%d handle_type=0x%x status=%d features=0x%x compatible_handles=0x%x\n", properties.deviceName, image.format, image.tiling, handle, status, exported.externalMemoryProperties.externalMemoryFeatures, exported.externalMemoryProperties.compatibleHandleTypes);
            }
            bool copyScanout = false;
            // 图像无法导出时，须同时支持 dma-buf buffer 导入和 optimal 图像渲染/复制。
            if (!exportable && dmaBuf && getBufferProperties && (format.optimalTilingFeatures & (required | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) == (required | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT))
            {
                VkPhysicalDeviceExternalBufferInfo bufferInfo{};
                bufferInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
                bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                bufferInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                VkExternalBufferProperties bufferProperties{};
                bufferProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
                getBufferProperties(candidate, &bufferInfo, &bufferProperties);
                if ((bufferProperties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) && (bufferProperties.externalMemoryProperties.compatibleHandleTypes & bufferInfo.handleType))
                {
                    image.pNext = nullptr;
                    image.tiling = VK_IMAGE_TILING_OPTIMAL;
                    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                    imageProperties.pNext = nullptr;
                    status = getImageProperties(candidate, &image, &imageProperties);
                    copyScanout = !status;
                }
                if (!copyScanout) std::fprintf(stderr, "DRM_VK_REJECT gpu=\"%s\" reason=scanout_buffer_import status=%d features=0x%x optimal_features=0x%x\n", properties.deviceName, status, bufferProperties.externalMemoryProperties.externalMemoryFeatures, format.optimalTilingFeatures);
            }
            if (!exportable && !copyScanout)
            {
                continue;
            }
            VkPhysicalDeviceExternalSemaphoreInfo semaphore{};
            semaphore.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
            semaphore.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkExternalSemaphoreProperties semaphoreProperties{};
            semaphoreProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
            getSemaphoreProperties(candidate, &semaphore, &semaphoreProperties);
            if (!(semaphoreProperties.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT))
            {
                std::fprintf(stderr, "DRM_VK_REJECT gpu=\"%s\" reason=sync_fd_export features=0x%x compatible_handles=0x%x\n", properties.deviceName, semaphoreProperties.externalSemaphoreFeatures, semaphoreProperties.compatibleHandleTypes);
                continue;
            }
            uint32_t count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
            for (uint32_t index = 0; index < count; ++index)
            {
                if (!families[index].queueCount || !(families[index].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
                queue_family_ = index;
                memory_handle_type_ = copyScanout ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : external.handleType;
                copy_scanout_ = copyScanout;
                physical_device_ = candidate;
                break;
            }
            if (physical_device_) break;
            std::fprintf(stderr, "DRM_VK_REJECT gpu=\"%s\" reason=graphics_queue queue_families=%u\n", properties.deviceName, count);
        }
        if (!physical_device_)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=device_selection domain=vulkan status=%d name=VK_ERROR_FEATURE_NOT_PRESENT\n", VK_ERROR_FEATURE_NOT_PRESENT);
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo{};
        queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueInfo.queueFamilyIndex = queue_family_;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        VkDeviceCreateInfo deviceInfo{};
        deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        const char *extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
        deviceInfo.enabledExtensionCount = memory_handle_type_ == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? 4 : 3;
        deviceInfo.ppEnabledExtensionNames = extensions;
        status = vkCreateDevice(physical_device_, &deviceInfo, nullptr, &device_);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkCreateDevice domain=vulkan status=%d\n", status);
            device_ = VK_NULL_HANDLE;
            return status;
        }
        vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
        VkAttachmentDescription color{};
        color.format = VK_FORMAT_B8G8R8A8_UNORM;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &reference;
        VkRenderPassCreateInfo passInfo{};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.attachmentCount = 1;
        passInfo.pAttachments = &color;
        passInfo.subpassCount = 1;
        passInfo.pSubpasses = &subpass;
        status = vkCreateRenderPass(device_, &passInfo, nullptr, &render_pass_);
        if (status)
        {
            render_pass_ = VK_NULL_HANDLE;
            return status;
        }
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queue_family_;
        status = vkCreateCommandPool(device_, &poolInfo, nullptr, &command_pool_);
        if (status)
        {
            command_pool_ = VK_NULL_HANDLE;
            return status;
        }
        // 保留低分辨率合成路径，超采样尺寸限制到 CRTC；绘制数据负责缩放与旋转。
        status = CreateFrames(extent);
        if (!status) status = ValidatePlane(extent);
        return status;
    }

private:
    // 单提交线程；atomic 接收后即交回，显示完成由主线程按 fence 顺序确认。
    static void PresentLoop(std::stop_token stop, VulkanDrmBackend *backend)
    {
        int status = 0;
        auto &submission = backend->submission_;
        std::unique_lock lock{submission.lock};
        for (;;)
        {
            while (submission.frame < 0 || submission.status != -EINPROGRESS)
            {
                if (stop.stop_requested()) return;
                submission.changed.wait(lock);
            }
            auto &frame = backend->frames_[submission.frame];
            lock.unlock();
            const auto started = std::chrono::steady_clock::now();
            status = backend->atomic_.ExecuteAtomicCommit(frame.framebuffer, frame.target.ready.get());
            frame.target.ready.reset();
            const auto presented = std::chrono::steady_clock::now();
            if (status) LS_LOGE_TAG("RenderVK", "present failed: status=%d fb=%u", status, frame.framebuffer->id);
            lock.lock();
            frame.timing.present_us = std::chrono::duration_cast<std::chrono::microseconds>(presented - started).count();
            submission.status = status;
            submission.changed.notify_all();
        }
    }

    int CollectPresented(int timeout, bool drain = false)
    {
        int status = 0;
        int firstError = 0;
        while (sequence_.pending_count)
        {
            const int index = sequence_.pending[0];
            auto &frame = frames_[index];
            uint32_t framebuffer = 0;
            status = atomic_.Complete(timeout, framebuffer, frame.timing.completion_us);
            // 非零 framebuffer 表示 atomic 已消费该帧，错误完成也必须同步移出渲染队列。
            if (status && !framebuffer) return status;
            if (framebuffer != frame.framebuffer->id)
            {
                // 完成事件与待回收队首不一致，说明 atomic->完成队列失配；
                // 记录双方 fb 便于定位是 ESTALE 重配还是序列状态不同步。
                std::fprintf(stderr, "DRM_COMPLETION_MISMATCH expect=%u actual=%u status=%d\n", frame.framebuffer->id, framebuffer, status);
                return -EPROTO;
            }
            if (!status) last_timing_ = frame.timing;
            sequence_.Complete(static_cast<size_t>(index), frames_.size(), !status);
            if (status)
            {
                if (!drain) return status;
                if (!firstError) firstError = status;
            }
            if (!drain) timeout = 0;
        }
        return firstError;
    }

public:
    VulkanDrmBackend() = default;
    VulkanDrmBackend(const VulkanDrmBackend &) = delete;
    VulkanDrmBackend &operator=(const VulkanDrmBackend &) = delete;
    RenderExtent GetExtent() const
    {
        return {frames_[0].target.extent.width, frames_[0].target.extent.height};
    }

    uint64_t GetPresentedFrames() const
    {
        return sequence_.presented;
    }

    SubmissionTiming GetSubmissionTiming() const
    {
        return last_timing_;
    }

    bool IsAvailable() const
    {
        return submission_.frame < 0;
    }

    bool IsWritable() const
    {
        return sequence_.Acquire(frames_.size(), submission_.frame, queued_frame_) >= 0;
    }

    void DiscardQueued()
    {
        if (queued_frame_ >= 0) frames_[queued_frame_].target.ready.reset();
        queued_frame_ = -1;
    }

    void PresentQueued()
    {
        std::lock_guard lock{submission_.lock};
        if (submission_.frame >= 0 || queued_frame_ < 0) return;
        // MediaTek 的 CRTC 只保存一个 page-flip 事件，后续提交须等待真实完成。
        if (display_.single_pending_commit && sequence_.pending_count) return;
        submission_.frame = queued_frame_;
        submission_.status = -EINPROGRESS;
        queued_frame_ = -1;
        submission_.changed.notify_all();
    }

    ImGui_ImplVulkan_InitInfo GetImGuiInfo() const
    {
        ImGui_ImplVulkan_InitInfo info{};
        info.ApiVersion = VK_API_VERSION_1_1;
        info.Instance = instance_;
        info.PhysicalDevice = physical_device_;
        info.Device = device_;
        info.QueueFamily = queue_family_;
        info.Queue = queue_;
        info.DescriptorPoolSize = 1024;
        info.MinImageCount = static_cast<uint32_t>(frames_.size());
        info.ImageCount = info.MinImageCount;
        info.PipelineInfoMain.RenderPass = render_pass_;
        info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        return info;
    }

    void Start()
    {
        submission_.worker = std::jthread(&VulkanDrmBackend::PresentLoop, this);
    }

    // 接收成功进入在途队列，fence 完成才计帧；队列满时只等待有限时间。
    int CollectSubmission(std::chrono::milliseconds timeout, bool waitWhenIdle = false)
    {
        int status = 0;
        status = CollectPresented(0);
        if (status && status != -EINPROGRESS) return status;
        {
            std::unique_lock lock{submission_.lock};
            if (submission_.frame >= 0 && submission_.status == -EINPROGRESS && (waitWhenIdle || !IsWritable())) submission_.changed.wait_for(lock, timeout);
            if (submission_.frame >= 0 && submission_.status != -EINPROGRESS)
            {
                status = submission_.status;
                if (!status && !sequence_.Submit(static_cast<size_t>(submission_.frame), frames_.size()))
                {
                    // FrameSequence 拒绝重复或超出容量的提交，属于内部状态失配。
                    std::fprintf(stderr, "DRM_SEQUENCE_SUBMIT_REJECT frame=%d pending=%zu displayed=%d\n", submission_.frame, sequence_.pending_count, sequence_.displayed);
                    return -EPROTO;
                }
                submission_.frame = -1;
                if (status) return status;
            }
            if (submission_.frame < 0 && !sequence_.pending_count && waitWhenIdle) submission_.changed.wait_for(lock, timeout);
        }
        // 单事件槽已有在途帧时，即使下一帧已绘制，也应阻塞等待完成而非忙轮询。
        const bool wait = submission_.frame < 0 && (waitWhenIdle || (display_.single_pending_commit && sequence_.pending_count) || (queued_frame_ < 0 && !IsWritable()));
        status = CollectPresented(wait ? static_cast<int>(timeout.count()) : 0);
        if (status == -EINPROGRESS) status = 0;
        return status;
    }

    int Configure(RenderExtent extent, bool force)
    {
        int status = 0;
        if (!IsAvailable()) return -EBUSY;
        const RenderExtent limited{std::min(extent.width, static_cast<uint32_t>(display_.crtc.mode.hdisplay)), std::min(extent.height, static_cast<uint32_t>(display_.crtc.mode.vdisplay))};
        if (!force && limited == GetExtent())
        {
            status = display_.Query();
            if (status != -ESTALE && status != -EPIPE) return status;
        }
        status = CollectPresented(3000, true);
        if (status && (sequence_.pending_count || status != -ESTALE)) return status == -EINPROGRESS ? -ETIMEDOUT : status;
        // AOSP DrmAtomicStateManager 的恢复顺序：先排空在途帧，能复用显示配置时
        // 不撤层、不销毁扫描资源。方向变化或归属 ESTALE 后若扫描尺寸与 plane 归属
        // 均未失效，只丢弃待提交帧并保留 displayed 引用，下一帧自然继续翻页，
        // 避免阻塞 atomic 撤层与 vkDeviceWaitIdle/资源重建造成的卡屏闪屏。
        if (!force && limited == GetExtent() && atomic_.IsOwned())
        {
            status = display_.Query();
            if (!status) status = atomic_.Test(frames_[0].framebuffer->id);
            if (!status)
            {
                DiscardQueued();
                return 0;
            }
            if (status != -ESTALE && status != -EPIPE && status != -EINVAL && status != -ENOSPC && status != -E2BIG && status != -ERANGE) return status;
        }
        status = atomic_.Detach();
        if (status) return status;
        status = display_.Configure(extent.width, extent.height);
        if (status) return status;
        DiscardQueued();
        sequence_.Detach();
        if (extent == GetExtent()) return ValidatePlane(extent);
        status = vkDeviceWaitIdle(device_);
        if (status) return status;
        status = CreateFrames(extent);
        if (!status) status = ValidatePlane(extent);
        return status;
    }

    int BeginFrame()
    {
        int status = 0;
        const int index = sequence_.Acquire(frames_.size(), submission_.frame, queued_frame_);
        if (index < 0) return -EBUSY;
        sequence_.next = static_cast<size_t>(index);
        auto &frame = frames_[sequence_.next];
        status = vkWaitForFences(device_, 1, &frame.target.submitted, VK_TRUE, 3000000000ULL);
        if (status) return status;
        status = vkResetCommandBuffer(frame.command, 0);
        return status;
    }

    int Render(const ImGuiDrawData &drawData)
    {
        int status = 0;
        const auto started = std::chrono::steady_clock::now();
        auto &frame = frames_[sequence_.next];
        auto &target = frame.target;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        status = vkBeginCommandBuffer(frame.command, &begin);
        if (status) return status;
        target.AcquireForRender(frame.command, queue_family_);
        const VkClearValue clear{};
        VkRenderPassBeginInfo render{};
        render.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        render.renderPass = render_pass_;
        render.framebuffer = target.framebuffer;
        render.renderArea.extent = target.extent;
        render.clearValueCount = 1;
        render.pClearValues = &clear;
        vkCmdBeginRenderPass(frame.command, &render, VK_SUBPASS_CONTENTS_INLINE);
        ImGui_ImplVulkan_RenderDrawData(&drawData.data, frame.command);
        vkCmdEndRenderPass(frame.command);
        target.ReleaseToScanout(frame.command, queue_family_);
        status = vkEndCommandBuffer(frame.command);
        if (status) return status;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &frame.command;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &target.rendered_signal;
        status = vkResetFences(device_, 1, &target.submitted);
        if (status) return status;
        const auto recorded = std::chrono::steady_clock::now();
        status = vkQueueSubmit(queue_, 1, &submit, target.submitted);
        if (status) return status;
        target.rendered = true;
        status = target.ExportReady();
        if (status) return status;
        const auto queued = std::chrono::steady_clock::now();
        frame.timing = {};
        frame.timing.record_us = std::chrono::duration_cast<std::chrono::microseconds>(recorded - started).count();
        frame.timing.submit_us = std::chrono::duration_cast<std::chrono::microseconds>(queued - recorded).count();
        queued_frame_ = static_cast<int>(sequence_.next);
        PresentQueued();
        return status;
    }

    // 上层先 stop 排空并撤层，销毁借用 device 的 ImGui backend 后再 release。
    int Stop()
    {
        int status = 0;
        DiscardQueued();
        if (submission_.worker.joinable())
        {
            {
                std::lock_guard lock{submission_.lock};
                submission_.worker.request_stop();
            }
            submission_.changed.notify_all();
            submission_.worker.join();
        }
        status = CollectSubmission(std::chrono::milliseconds(0));
        const int presented = CollectPresented(3000, true);
        if (!status && presented) status = presented == -EINPROGRESS ? -ETIMEDOUT : presented;
        if (presented == -EINPROGRESS && device_)
            for (const auto &frame : frames_)
                if (frame.target.submitted) std::fprintf(stderr, "DRM_GPU_FENCE fb=%u status=%d\n", frame.framebuffer ? frame.framebuffer->id : 0, vkGetFenceStatus(device_, frame.target.submitted));
        if (device_)
        {
            const int waited = vkDeviceWaitIdle(device_);
            if (!status) status = waited;
        }
        if (display_.GetFd() >= 0)
        {
            const int closed = atomic_.Detach();
            if (!status) status = closed;
            if (closed) LS_LOGE_TAG("RenderVK", "DRM detach failed: %d", closed);
            if (!closed) sequence_.Detach();
        }
        return status;
    }

    void Release()
    {
        atomic_.Reset();
        for (auto &frame : frames_)
        {
            if (frame.command) vkFreeCommandBuffers(device_, command_pool_, 1, &frame.command);
            frame.framebuffer.reset();
            frame.target.Reset();
            frame.command = VK_NULL_HANDLE;
        }
        importer_.Reset();
        display_.Reset();
        drm_.Close();
        if (device_)
        {
            vkDestroyRenderPass(device_, render_pass_, nullptr);
            vkDestroyCommandPool(device_, command_pool_, nullptr);
            vkDestroyDevice(device_, nullptr);
        }
        if (instance_) vkDestroyInstance(instance_, nullptr);
        render_pass_ = VK_NULL_HANDLE;
        command_pool_ = VK_NULL_HANDLE;
        device_ = VK_NULL_HANDLE;
        instance_ = VK_NULL_HANDLE;
        physical_device_ = VK_NULL_HANDLE;
        queue_ = VK_NULL_HANDLE;
        queue_family_ = VK_QUEUE_FAMILY_IGNORED;
        sequence_.ResetBuffers();
        queued_frame_ = -1;
        submission_.frame = -1;
        submission_.status = 0;
    }

    ~VulkanDrmBackend()
    {
        Stop();
        Release();
    }
};