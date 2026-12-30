#pragma once

#include "io/owned_fd.h"
#include <vulkan/vulkan.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>

struct VulkanScanoutImage
{
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkSemaphore rendered_signal = VK_NULL_HANDLE;
    VkFence submitted = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkSubresourceLayout layout{};
    uint64_t allocation_size = 0;
    Io::Fd memory_fd;
    Io::Fd ready;
    bool rendered = false;
    VkResult(VKAPI_PTR *get_semaphore_fd)(VkDevice, const VkSemaphoreGetFdInfoKHR *, int *) = nullptr;

    VulkanScanoutImage() = default;
    VulkanScanoutImage(const VulkanScanoutImage &) = delete;
    VulkanScanoutImage &operator=(const VulkanScanoutImage &) = delete;
    ~VulkanScanoutImage()
    {
        Reset();
    }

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
        }
        device = VK_NULL_HANDLE;
        image = VK_NULL_HANDLE;
        image_memory = VK_NULL_HANDLE;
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

    int AllocateImage(VkPhysicalDevice physicalDevice, const VkMemoryRequirements &requirements)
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
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = image;
        VkExportMemoryAllocateInfo exported{};
        exported.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exported.pNext = &dedicated;
        exported.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.pNext = &exported;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = selected;
        status = vkAllocateMemory(device, &allocation, nullptr, &image_memory);
        if (status) std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkAllocateMemory domain=vulkan status=%d memory_type=%u size=%llu\n", status, selected, static_cast<unsigned long long>(requirements.size));
        return status;
    }

    int Create(VkPhysicalDevice physicalDevice, VkDevice owner, VkRenderPass pass, uint32_t width, uint32_t height)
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
        if (!getMemoryFd || !get_semaphore_fd) return -ENOSYS;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.pNext = &external;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_B8G8R8A8_UNORM;
        imageInfo.extent = {width, height, 1};
        imageInfo.mipLevels = imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_LINEAR;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        status = vkCreateImage(device, &imageInfo, nullptr, &image);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkCreateImage domain=vulkan status=%d format=%d tiling=%d usage=0x%x handle_type=0x%x\n", status, imageInfo.format, imageInfo.tiling, imageInfo.usage, external.handleTypes);
            return status;
        }
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, image, &requirements);
        status = AllocateImage(physicalDevice, requirements);
        if (status) return status;
        status = vkBindImageMemory(device, image, image_memory, 0);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkBindImageMemory domain=vulkan status=%d\n", status);
            return status;
        }
        const VkImageSubresource subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        vkGetImageSubresourceLayout(device, image, &subresource, &layout);
        VkMemoryGetFdInfoKHR exported{};
        exported.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        exported.memory = image_memory;
        exported.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int exportedDescriptor = -1;
        status = getMemoryFd(device, &exported, &exportedDescriptor);
        memory_fd.reset(exportedDescriptor);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=vkGetMemoryFdKHR domain=vulkan status=%d handle_type=0x%x\n", status, exported.handleType);
            return status;
        }
        allocation_size = requirements.size;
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
        VkImageMemoryBarrier acquire{};
        acquire.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquire.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        acquire.oldLayout = rendered ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        acquire.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        acquire.srcQueueFamilyIndex = rendered ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
        acquire.dstQueueFamilyIndex = rendered ? queueFamily : VK_QUEUE_FAMILY_IGNORED;
        acquire.image = image;
        acquire.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &acquire);
    }

    void ReleaseToScanout(VkCommandBuffer command, uint32_t queueFamily) const
    {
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
        if (ready.get() >= 0) return -EBUSY;
        VkSemaphoreGetFdInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        info.semaphore = rendered_signal;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int descriptor = -1;
        const int status = get_semaphore_fd(device, &info, &descriptor);
        ready.reset(descriptor);
        return status;
    }
};