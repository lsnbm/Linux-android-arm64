#pragma once

#include "android_drm/drm_fb_importer.h"
#include <vulkan/vulkan.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>

struct VulkanScanoutImage
{
    VkDevice device = VK_NULL_HANDLE;

    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    // 导入路径用独立 buffer 扫描；image 只在 Vulkan 内部渲染和复制。
    VkBuffer scanout_buffer = VK_NULL_HANDLE;
    VkDeviceMemory scanout_memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;

    VkSemaphore rendered_signal = VK_NULL_HANDLE;
    VkFence submitted = VK_NULL_HANDLE;
    Io::Fd memory_fd;
    Io::Fd ready;

    VkExtent2D extent{};
    VkSubresourceLayout layout{};
    uint64_t allocation_size = 0;
    bool rendered = false;

    VkResult(VKAPI_PTR *get_semaphore_fd)(VkDevice, const VkSemaphoreGetFdInfoKHR *, int *) = nullptr;

    void Reset()
    {
        ready.reset();
        memory_fd.reset();
        if (device)
        {
            vkDestroyFence(device, submitted, nullptr);
            vkDestroySemaphore(device, rendered_signal, nullptr);
            vkDestroyFramebuffer(device, framebuffer, nullptr);
            vkDestroyImageView(device, view, nullptr);
            vkDestroyImage(device, image, nullptr);
            vkFreeMemory(device, image_memory, nullptr);
            vkDestroyBuffer(device, scanout_buffer, nullptr);
            vkFreeMemory(device, scanout_memory, nullptr);
        }
        device = VK_NULL_HANDLE;
        image = VK_NULL_HANDLE;
        image_memory = VK_NULL_HANDLE;
        scanout_buffer = VK_NULL_HANDLE;
        scanout_memory = VK_NULL_HANDLE;
        view = VK_NULL_HANDLE;
        framebuffer = VK_NULL_HANDLE;
        rendered_signal = VK_NULL_HANDLE;
        submitted = VK_NULL_HANDLE;
        extent = {};
        layout = {};
        allocation_size = 0;
        rendered = false;
        get_semaphore_fd = nullptr;
    }

    VulkanScanoutImage() = default;
    VulkanScanoutImage(const VulkanScanoutImage &) = delete;
    VulkanScanoutImage &operator=(const VulkanScanoutImage &) = delete;
    ~VulkanScanoutImage()
    {
        Reset();
    }

    int AllocateMemory(VkPhysicalDevice physicalDevice, const VkMemoryRequirements &requirements, const void *next, VkDeviceMemory &memory)
    {
        int status = 0;
        VkPhysicalDeviceMemoryProperties available{};
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &available);
        uint32_t selected = available.memoryTypeCount;
        for (uint32_t index = 0; index < available.memoryTypeCount; ++index)
        {
            const auto properties = available.memoryTypes[index].propertyFlags;
            if (!(requirements.memoryTypeBits & (uint32_t{1} << index))) continue;
            if (selected == available.memoryTypeCount) selected = index;
            if (!(properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            selected = index;
            break;
        }
        if (selected == available.memoryTypeCount)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=memory_type domain=vulkan status=%d memory_type_bits=0x%x memory_type_count=%u\n", VK_ERROR_FEATURE_NOT_PRESENT, requirements.memoryTypeBits, available.memoryTypeCount);
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.pNext = next;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = selected;
        status = vkAllocateMemory(device, &allocation, nullptr, &memory);
        if (status) std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkAllocateMemory domain=vulkan status=%d memory_type=%u size=%llu\n", status, selected, static_cast<unsigned long long>(requirements.size));
        return status;
    }

    int Create(VkPhysicalDevice physicalDevice, VkDevice owner, VkRenderPass pass, uint32_t width, uint32_t height, VkExternalMemoryHandleTypeFlagBits handleType, const DrmFbIdHandle *scanout = nullptr)
    {
        int status = 0;
        if (device) return -EALREADY;
        if (!owner || !physicalDevice || !pass || !width || !height || width > 16384 || height > 16384) return -EINVAL;
        device = owner;
        struct Rollback
        {
            VulkanScanoutImage *frame;
            ~Rollback()
            {
                if (frame) frame->Reset();
            }
        } rollback{this};
        VkResult(VKAPI_PTR * getMemoryFd)(VkDevice, const VkMemoryGetFdInfoKHR *, int *) = reinterpret_cast<decltype(getMemoryFd)>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
        get_semaphore_fd = reinterpret_cast<decltype(get_semaphore_fd)>(vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR"));
        if ((!scanout && !getMemoryFd) || !get_semaphore_fd) return -ENOSYS;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = scanout ? 0 : handleType;
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.pNext = scanout ? nullptr : &external;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_B8G8R8A8_UNORM;
        imageInfo.extent = {width, height, 1};
        imageInfo.mipLevels = imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = scanout ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (scanout ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        status = vkCreateImage(device, &imageInfo, nullptr, &image);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkCreateImage domain=vulkan status=%d format=%d tiling=%d usage=0x%x handle_type=0x%x\n", status, imageInfo.format, imageInfo.tiling, imageInfo.usage, external.handleTypes);
            return status;
        }
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, image, &requirements);
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = image;
        VkExportMemoryAllocateInfo exportedAllocation{};
        exportedAllocation.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exportedAllocation.pNext = &dedicated;
        exportedAllocation.handleTypes = handleType;
        const void *allocationChain = scanout ? static_cast<const void *>(&dedicated) : &exportedAllocation;
        status = AllocateMemory(physicalDevice, requirements, allocationChain, image_memory);
        if (status) return status;
        status = vkBindImageMemory(device, image, image_memory, 0);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkBindImageMemory domain=vulkan status=%d\n", status);
            return status;
        }
        if (scanout)
        {
            // Mali 仅支持 dma-buf 导入时，使用 DRM 分配的线性布局作为复制目标。
            auto getMemoryFdProperties = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR"));
            if (!getMemoryFdProperties) return -ENOSYS;
            if (!scanout->info.IsValid() || scanout->info.pitch % 4 || scanout->info.width != width || scanout->info.height != height) return -EINVAL;
            VkExternalMemoryBufferCreateInfo externalBuffer{};
            externalBuffer.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
            externalBuffer.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            VkBufferCreateInfo bufferInfo{};
            bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bufferInfo.pNext = &externalBuffer;
            bufferInfo.size = scanout->info.size;
            bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            status = vkCreateBuffer(device, &bufferInfo, nullptr, &scanout_buffer);
            if (status) return status;
            vkGetBufferMemoryRequirements(device, scanout_buffer, &requirements);
            if (requirements.size > scanout->info.size) return -EOVERFLOW;
            memory_fd.reset(fcntl(scanout->dmaBuffer.get(), F_DUPFD_CLOEXEC, 0));
            if (memory_fd.get() < 0) return -errno;
            VkMemoryFdPropertiesKHR memoryProperties{};
            memoryProperties.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
            status = getMemoryFdProperties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, memory_fd.get(), &memoryProperties);
            if (status)
            {
                std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkGetMemoryFdPropertiesKHR domain=vulkan status=%d\n", status);
                return status;
            }
            // 导入内存必须同时满足 VkBuffer 要求和该 dma-buf 实际支持的内存类型。
            requirements.memoryTypeBits &= memoryProperties.memoryTypeBits;
            requirements.size = scanout->info.size;
            dedicated.image = VK_NULL_HANDLE;
            dedicated.buffer = scanout_buffer;
            VkImportMemoryFdInfoKHR imported{};
            imported.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
            imported.pNext = &dedicated;
            imported.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            imported.fd = memory_fd.get();
            status = AllocateMemory(physicalDevice, requirements, &imported, scanout_memory);
            if (status) return status;
            // 成功导入后 fd 归 Vulkan 所有，失败时仍由本对象关闭。
            memory_fd.release();
            status = vkBindBufferMemory(device, scanout_buffer, scanout_memory, 0);
            if (status) return status;
            layout.offset = scanout->info.offset;
            layout.rowPitch = scanout->info.pitch;
            allocation_size = scanout->info.size;
        }
        else
        {
            const VkImageSubresource subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
            vkGetImageSubresourceLayout(device, image, &subresource, &layout);
            VkMemoryGetFdInfoKHR exported{};
            exported.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
            exported.memory = image_memory;
            exported.handleType = handleType;
            int exportedDescriptor = -1;
            status = getMemoryFd(device, &exported, &exportedDescriptor);
            memory_fd.reset(exportedDescriptor);
            if (status)
            {
                std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkGetMemoryFdKHR domain=vulkan status=%d handle_type=0x%x\n", status, exported.handleType);
                return status;
            }
            allocation_size = requirements.size;
        }
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = imageInfo.format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        status = vkCreateImageView(device, &viewInfo, nullptr, &view);
        if (status) return status;
        VkFramebufferCreateInfo framebufferInfo{};
        framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        framebufferInfo.renderPass = pass;
        framebufferInfo.attachmentCount = 1;
        framebufferInfo.pAttachments = &view;
        framebufferInfo.width = width;
        framebufferInfo.height = height;
        framebufferInfo.layers = 1;
        status = vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer);
        if (status) return status;
        VkExportSemaphoreCreateInfo exportSignal{};
        exportSignal.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exportSignal.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkSemaphoreCreateInfo signal{};
        signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        signal.pNext = &exportSignal;
        status = vkCreateSemaphore(device, &signal, nullptr, &rendered_signal);
        if (status) return status;
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        status = vkCreateFence(device, &fenceInfo, nullptr, &submitted);
        if (status) return status;
        extent = {width, height};
        rollback.frame = nullptr;
        return status;
    }

    void AcquireForRender(VkCommandBuffer command, uint32_t queueFamily) const
    {
        // 复制路径的图像始终归 GPU；直接扫描路径才从显示队列取回图像所有权。
        VkImageMemoryBarrier acquire{};
        acquire.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquire.srcAccessMask = scanout_buffer && rendered ? VK_ACCESS_TRANSFER_READ_BIT : 0;
        acquire.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        acquire.oldLayout = !rendered ? VK_IMAGE_LAYOUT_UNDEFINED : scanout_buffer ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        acquire.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        acquire.srcQueueFamilyIndex = rendered && !scanout_buffer ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
        acquire.dstQueueFamilyIndex = rendered && !scanout_buffer ? queueFamily : VK_QUEUE_FAMILY_IGNORED;
        acquire.image = image;
        acquire.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, scanout_buffer && rendered ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &acquire);
    }

    void ReleaseToScanout(VkCommandBuffer command, uint32_t queueFamily) const
    {
        if (scanout_buffer)
        {
            // 上层已等到上一帧显示完成；取回扫描 buffer 后才能覆盖其像素。
            VkBufferMemoryBarrier bufferBarrier{};
            bufferBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bufferBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            bufferBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
            bufferBarrier.dstQueueFamilyIndex = queueFamily;
            bufferBarrier.buffer = scanout_buffer;
            bufferBarrier.size = VK_WHOLE_SIZE;
            VkImageMemoryBarrier imageBarrier{};
            imageBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            imageBarrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            imageBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            imageBarrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            imageBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            imageBarrier.srcQueueFamilyIndex = imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imageBarrier.image = image;
            imageBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &bufferBarrier, 1, &imageBarrier);
            VkBufferImageCopy copy{};
            copy.bufferOffset = layout.offset;
            copy.bufferRowLength = static_cast<uint32_t>(layout.rowPitch / 4);
            copy.bufferImageHeight = extent.height;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {extent.width, extent.height, 1};
            vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scanout_buffer, 1, &copy);
            // 复制写入完成后交还显示端；同次提交的 SYNC_FD 覆盖渲染与复制。
            bufferBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            bufferBarrier.dstAccessMask = 0;
            bufferBarrier.srcQueueFamilyIndex = queueFamily;
            bufferBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &bufferBarrier, 0, nullptr);
            return;
        }
        VkImageMemoryBarrier release{};
        release.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        release.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        release.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        release.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        release.srcQueueFamilyIndex = queueFamily;
        release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        release.image = image;
        release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &release);
    }

    int ExportReady()
    {
        int status = 0;
        if (ready.get() >= 0) return -EBUSY;
        VkSemaphoreGetFdInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        info.semaphore = rendered_signal;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int descriptor = -1;
        status = get_semaphore_fd(device, &info, &descriptor);
        ready.reset(descriptor);
        return status;
    }
};
