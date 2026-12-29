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

    int CreateDevice()
    {
        VkApplicationInfo application{};
        application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        application.pApplicationName = "LS_KTool";
        application.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instanceInfo{};
        instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instanceInfo.pApplicationInfo = &application;
        int status = vkCreateInstance(&instanceInfo, nullptr, &instance_);
        if (status)
        {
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
        if (!getImageProperties || !getSemaphoreProperties) return -ENOSYS;
        for (const auto candidate : devices)
        {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(candidate, &properties);
            if (properties.apiVersion < VK_API_VERSION_1_1) continue;
            VkFormatProperties format{};
            vkGetPhysicalDeviceFormatProperties(candidate, VK_FORMAT_B8G8R8A8_UNORM, &format);
            constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
            if ((format.linearTilingFeatures & required) != required) continue;
            VkPhysicalDeviceExternalImageFormatInfo external{};
            external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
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
            if (getImageProperties(candidate, &image, &imageProperties) != VK_SUCCESS || !(exported.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) continue;
            VkPhysicalDeviceExternalSemaphoreInfo semaphore{};
            semaphore.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
            semaphore.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkExternalSemaphoreProperties semaphoreProperties{};
            semaphoreProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
            getSemaphoreProperties(candidate, &semaphore, &semaphoreProperties);
            if (!(semaphoreProperties.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)) continue;
            uint32_t count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
            for (uint32_t index = 0; index < count; ++index)
            {
                if (!families[index].queueCount || !(families[index].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
                queue_family_ = index;
                physical_device_ = candidate;
                break;
            }
            if (physical_device_) break;
        }
        if (!physical_device_) return VK_ERROR_FEATURE_NOT_PRESENT;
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
        const char *extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
        deviceInfo.enabledExtensionCount = std::size(extensions);
        deviceInfo.ppEnabledExtensionNames = extensions;
        status = vkCreateDevice(physical_device_, &deviceInfo, nullptr, &device_);
        if (status)
        {
            device_ = VK_NULL_HANDLE;
            return status;
        }
        vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
        return 0;
    }

    int CreateFrames(RenderExtent extent)
    {
        VkCommandBufferAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocation.commandPool = command_pool_;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocation.commandBufferCount = 1;
        for (auto &frame : frames_)
        {
            if (frame.command) vkFreeCommandBuffers(device_, command_pool_, 1, &frame.command);
            frame.command = VK_NULL_HANDLE;
            frame.framebuffer.reset();
            frame.target.Reset();
            int status = frame.target.Create(physical_device_, device_, render_pass_, extent.width, extent.height);
            if (status) return status;
            const auto &target = frame.target;
            const DrmBufferInfo buffer{extent.width, extent.height, target.layout.rowPitch, target.layout.offset, target.allocation_size};
            status = importer_.GetOrCreateFbId(target.memory_fd.get(), buffer, frame.framebuffer);
            if (status) return status;
            status = vkAllocateCommandBuffers(device_, &allocation, &frame.command);
            if (status) return status;
        }
        sequence_.ResetBuffers();
        return 0;
    }

    int CreateResources(RenderExtent extent)
    {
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
        int status = vkCreateRenderPass(device_, &passInfo, nullptr, &render_pass_);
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
        return CreateFrames(extent);
    }

    // 单提交线程；atomic 接收后即交回，显示完成由主线程按 fence 顺序确认。
    static void PresentLoop(std::stop_token stop, VulkanDrmBackend *backend)
    {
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
            auto &target = frame.target;
            lock.unlock();
            const auto started = std::chrono::steady_clock::now();
            const int status = backend->atomic_.ExecuteAtomicCommit(frame.framebuffer, target.ready.get());
            target.ready.reset();
            const auto presented = std::chrono::steady_clock::now();
            if (status) LS_LOGE_TAG("RenderVK", "present failed: status=%d fb=%u", status, frame.framebuffer->id);
            lock.lock();
            frame.timing.present_us = std::chrono::duration_cast<std::chrono::microseconds>(presented - started).count();
            submission.status = status;
            submission.changed.notify_all();
        }
    }

    int CollectPresented(int timeout)
    {
        while (sequence_.pending_count)
        {
            const int index = sequence_.pending[0];
            auto &frame = frames_[index];
            uint32_t framebuffer = 0;
            const int status = atomic_.Complete(timeout, framebuffer, frame.timing.completion_us);
            if (status) return status;
            if (framebuffer != frame.framebuffer->id) return -EPROTO;
            last_timing_ = frame.timing;
            sequence_.Complete(static_cast<size_t>(index), frames_.size(), true);
        }
        return 0;
    }

public:
    VulkanDrmBackend() = default;
    VulkanDrmBackend(const VulkanDrmBackend &) = delete;
    VulkanDrmBackend &operator=(const VulkanDrmBackend &) = delete;
    ~VulkanDrmBackend()
    {
        Stop();
        Release();
    }

    RenderExtent GetExtent() const
    {
        const auto extent = frames_[0].target.extent;
        return {extent.width, extent.height};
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

    int Open(RenderExtent extent)
    {
        int status = drm_.Open();
        if (!status) status = display_.Configure(extent.width, extent.height);
        if (status)
        {
            LS_LOGE_TAG("RenderVK", "DRM open failed: %d", status);
            return status;
        }
        status = display_.Query();
        if (!status) status = CreateDevice();
        if (!status) status = CreateResources(extent);
        return status;
    }

    void Start()
    {
        submission_.worker = std::jthread(&VulkanDrmBackend::PresentLoop, this);
    }

    // 接收成功进入在途队列，fence 完成才计帧；队列满时只等待有限时间。
    int CollectSubmission(std::chrono::milliseconds timeout, bool waitWhenIdle = false)
    {
        int status = CollectPresented(0);
        if (status && status != -EINPROGRESS) return status;
        {
            std::unique_lock lock{submission_.lock};
            if (submission_.frame >= 0 && submission_.status == -EINPROGRESS && (waitWhenIdle || !IsWritable())) submission_.changed.wait_for(lock, timeout);
            if (submission_.frame >= 0 && submission_.status != -EINPROGRESS)
            {
                status = submission_.status;
                if (!status && !sequence_.Submit(static_cast<size_t>(submission_.frame), frames_.size())) return -EPROTO;
                submission_.frame = -1;
                if (status) return status;
            }
            if (submission_.frame < 0 && !sequence_.pending_count && waitWhenIdle) submission_.changed.wait_for(lock, timeout);
        }
        const bool wait = submission_.frame < 0 && (waitWhenIdle || (queued_frame_ < 0 && !IsWritable()));
        status = CollectPresented(wait ? static_cast<int>(timeout.count()) : 0);
        return status == -EINPROGRESS ? 0 : status;
    }

    int Configure(RenderExtent extent, bool force)
    {
        if (!IsAvailable()) return -EBUSY;
        const auto current = this->GetExtent();
        const bool resized = extent != current;
        bool reconfigure = force || resized;
        int status = reconfigure ? 0 : display_.Query();
        if (!reconfigure && (status == -ESTALE || status == -EPIPE))
        {
            reconfigure = true;
            status = 0;
        }
        if (status) return status;
        if (reconfigure)
        {
            status = CollectPresented(3000);
            if (status) return status == -EINPROGRESS ? -ETIMEDOUT : status;
            status = atomic_.Detach();
            if (!status) status = display_.Configure(extent.width, extent.height);
            if (status) return status;
            DiscardQueued();
            sequence_.Detach();
        }
        return 0;
    }

    int ResizeFrames(RenderExtent extent)
    {
        const auto current = this->GetExtent();
        if (extent == current) return 0;
        if (!IsAvailable()) return -EBUSY;
        const int status = vkDeviceWaitIdle(device_);
        return status ? status : CreateFrames(extent);
    }

    int BeginFrame()
    {
        const int index = sequence_.Acquire(frames_.size(), submission_.frame, queued_frame_);
        if (index < 0) return -EBUSY;
        sequence_.next = static_cast<size_t>(index);
        auto &frame = frames_[sequence_.next];
        const int status = vkWaitForFences(device_, 1, &frame.target.submitted, VK_TRUE, 3000000000ULL);
        if (status) return status;
        return vkResetCommandBuffer(frame.command, 0);
    }

    int Render(const ImGuiDrawData &drawData)
    {
        const auto started = std::chrono::steady_clock::now();
        auto &frame = frames_[sequence_.next];
        auto &target = frame.target;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        int status = vkBeginCommandBuffer(frame.command, &begin);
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
        return 0;
    }

    // 上层先 stop 排空并撤层，销毁借用 device 的 ImGui backend 后再 release。
    int Stop()
    {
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
        int status = CollectSubmission(std::chrono::milliseconds(0));
        const int presented = CollectPresented(3000);
        if (!status && presented) status = presented == -EINPROGRESS ? -ETIMEDOUT : presented;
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
};