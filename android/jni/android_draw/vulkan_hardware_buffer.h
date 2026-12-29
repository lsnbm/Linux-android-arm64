#pragma once

#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#include <cerrno>

// 单个共享颜色附件；释放前必须确认 GPU 和显示端均不再使用它。
struct VulkanHardwareBuffer
{
    VkDevice device = VK_NULL_HANDLE;
    AHardwareBuffer *buffer = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkSemaphore rendered = VK_NULL_HANDLE;
    VkFence submitted = VK_NULL_HANDLE;
    VkExtent2D extent{};
    bool external = false;

    VulkanHardwareBuffer() = default;
    VulkanHardwareBuffer(const VulkanHardwareBuffer &) = delete;
    VulkanHardwareBuffer &operator=(const VulkanHardwareBuffer &) = delete;
    ~VulkanHardwareBuffer()
    {
        reset();
    }

    void reset()
    {
        if (device)
        {
            vkDestroyFence(device, submitted, nullptr);
            vkDestroySemaphore(device, rendered, nullptr);
            vkDestroyFramebuffer(device, framebuffer, nullptr);
            vkDestroyImageView(device, view, nullptr);
            vkDestroyImage(device, image, nullptr);
            vkFreeMemory(device, memory, nullptr);
        }
        if (buffer) AHardwareBuffer_release(buffer);
        device = VK_NULL_HANDLE;
        buffer = nullptr;
        image = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        view = VK_NULL_HANDLE;
        framebuffer = VK_NULL_HANDLE;
        rendered = VK_NULL_HANDLE;
        submitted = VK_NULL_HANDLE;
        extent = {};
        external = false;
    }

    int create(VkDevice owner, VkRenderPass renderPass, uint32_t width, uint32_t height)
    {
        if (device) return -EALREADY;
        if (!owner || !renderPass || !width || !height) return -EINVAL;
        device = owner;
        struct Rollback
        {
            VulkanHardwareBuffer *target;
            ~Rollback()
            {
                if (target) target->reset();
            }
        } rollback{this};
        VkResult(VKAPI_PTR * getProperties)(VkDevice, const AHardwareBuffer *, VkAndroidHardwareBufferPropertiesANDROID *) = reinterpret_cast<decltype(getProperties)>(vkGetDeviceProcAddr(device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
        if (!getProperties) return -ENOSYS;

        AHardwareBuffer_Desc description{};
        description.width = width;
        description.height = height;
        description.layers = 1;
        description.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        description.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        int status = AHardwareBuffer_allocate(&description, &buffer);
        if (status) return status;
        VkAndroidHardwareBufferFormatPropertiesANDROID format{};
        format.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID properties{};
        properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        properties.pNext = &format;
        status = getProperties(device, buffer, &properties);
        if (status) return status;
        if (format.format != VK_FORMAT_R8G8B8A8_UNORM || !(format.formatFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) || !properties.memoryTypeBits) return VK_ERROR_FORMAT_NOT_SUPPORTED;

        VkExternalMemoryImageCreateInfo externalImage{};
        externalImage.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        externalImage.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.pNext = &externalImage;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = format.format;
        imageInfo.extent = {width, height, 1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        status = vkCreateImage(device, &imageInfo, nullptr, &image);
        if (status)
        {
            image = VK_NULL_HANDLE;
            return status;
        }

        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = image;
        VkImportAndroidHardwareBufferInfoANDROID imported{};
        imported.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        imported.pNext = &dedicated;
        imported.buffer = buffer;
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.pNext = &imported;
        allocation.allocationSize = properties.allocationSize;
        allocation.memoryTypeIndex = static_cast<uint32_t>(__builtin_ctz(properties.memoryTypeBits));
        status = vkAllocateMemory(device, &allocation, nullptr, &memory);
        if (status)
        {
            memory = VK_NULL_HANDLE;
            return status;
        }
        status = vkBindImageMemory(device, image, memory, 0);
        if (status) return status;

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format.format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        status = vkCreateImageView(device, &viewInfo, nullptr, &view);
        if (status)
        {
            view = VK_NULL_HANDLE;
            return status;
        }
        VkFramebufferCreateInfo framebufferInfo{};
        framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        framebufferInfo.renderPass = renderPass;
        framebufferInfo.attachmentCount = 1;
        framebufferInfo.pAttachments = &view;
        framebufferInfo.width = width;
        framebufferInfo.height = height;
        framebufferInfo.layers = 1;
        status = vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer);
        if (status)
        {
            framebuffer = VK_NULL_HANDLE;
            return status;
        }

        VkExportSemaphoreCreateInfo exported{};
        exported.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exported.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkSemaphoreCreateInfo semaphoreInfo{};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semaphoreInfo.pNext = &exported;
        status = vkCreateSemaphore(device, &semaphoreInfo, nullptr, &rendered);
        if (status)
        {
            rendered = VK_NULL_HANDLE;
            return status;
        }
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        status = vkCreateFence(device, &fenceInfo, nullptr, &submitted);
        if (status)
        {
            submitted = VK_NULL_HANDLE;
            return status;
        }
        extent = {width, height};
        rollback.target = nullptr;
        return 0;
    }
};