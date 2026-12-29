#pragma once

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "imgui_draw_data.h"
#include "render_model.h"
#include "vulkan_drm_backend.h"
#include "android_imgui_input/imgui_touch_input.h"
#include "android_surface/surface_control_manager.h"
#include "imgui/backends/imgui_impl_vulkan.h"
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#include "logger/logger.h"

// 编排业务绘制、输入和显示方向；帧数据交给 VulkanDrmBackend 执行。
class VulkanImGuiRenderer
{
    std::unique_ptr<android::SurfaceControlManager> display_state_;
    DisplayGeometry display_info_{};
    VulkanDrmBackend backend_;

    ImGuiContext *imgui_context_ = nullptr;
    bool vulkan_backend_initialized_ = false;
    std::vector<std::unique_ptr<ImTextureData>> textures_;
    int error_ = 0;
    std::chrono::steady_clock::time_point last_display_query_{};
    std::chrono::steady_clock::time_point last_frame_time_{};

    struct ImGuiContextScope
    {
        ImGuiContext *previous = ImGui::GetCurrentContext();
        explicit ImGuiContextScope(ImGuiContext *current)
        {
            ImGui::SetCurrentContext(current);
        }
        ~ImGuiContextScope()
        {
            ImGui::SetCurrentContext(previous);
        }
    };

    static void CheckVkResult(VkResult result)
    {
        if (result != VK_SUCCESS) LS_LOGE_TAG("RenderVK", "ImGui Vulkan VkResult=%d", result);
    }

    static bool IsDisplayUnavailable(int status)
    {
        return status == -ESTALE || status == -EPIPE || status == -ENOSPC || status == -ENODEV || status == -EAGAIN || status == -EBUSY;
    }

    int QueryDisplayInfo(DisplayGeometry &info)
    {
        const auto logical = display_state_->GetDisplayInfo(android::SurfaceControlManager::DisplayAxes::LayerStack);
        if (logical.width <= 0 || logical.height <= 0) return -ENODEV;
        info = {static_cast<uint32_t>(logical.width), static_cast<uint32_t>(logical.height), logical.orientation};
        return info.IsValid() ? 0 : -ENODEV;
    }

    // 调用时没有在途提交；撤层成功后才允许重选 plane 或释放旧 buffer。
    int RefreshDisplay()
    {
        DisplayGeometry updated;
        int status = QueryDisplayInfo(updated);
        if (status)
        {
            error_ = status;
            return IsDisplayUnavailable(status) ? 0 : status;
        }
        status = backend_.Configure(updated.GetExtent(), error_ != 0);
        if (updated.orientation != display_info_.orientation || updated.width != display_info_.width || updated.height != display_info_.height) backend_.DiscardQueued();
        display_info_ = updated;
        gTouchInput->setScreen(display_info_.width, display_info_.height, display_info_.orientation);
        if (status)
        {
            if (!IsDisplayUnavailable(status)) return status;
            error_ = status;
            return 0;
        }
        status = backend_.ResizeFrames(updated.GetExtent());
        if (status) return status;
        error_ = 0;
        return 0;
    }

public:
    VulkanImGuiRenderer() = default;
    VulkanImGuiRenderer(const VulkanImGuiRenderer &) = delete;
    VulkanImGuiRenderer &operator=(const VulkanImGuiRenderer &) = delete;
    ~VulkanImGuiRenderer()
    {
        Shutdown();
    }

    uint64_t GetPresentedFrames() const
    {
        return backend_.GetPresentedFrames();
    }

    const DisplayGeometry &GetDisplayInfo() const
    {
        return display_info_;
    }

    VulkanDrmBackend::SubmissionTiming GetSubmissionTiming()
    {
        return backend_.GetSubmissionTiming();
    }

    // 先排空提交线程，再等待 GPU 和撤层；失败时内核仍负责保留在途 frame 引用。
    int Shutdown()
    {
        const int status = backend_.Stop();
        if (imgui_context_)
        {
            ImGuiContextScope scope{imgui_context_};
            if (scope.previous == imgui_context_) scope.previous = nullptr;
            if (vulkan_backend_initialized_) ImGui_ImplVulkan_Shutdown();
            for (const auto &texture : textures_) ImGui::UnregisterUserTexture(texture.get());
            textures_.clear();
            ImGui::DestroyContext(imgui_context_);
            imgui_context_ = nullptr;
        }
        vulkan_backend_initialized_ = false;
        backend_.Release();
        display_state_.reset();
        display_info_ = {};
        if (status) error_ = status;
        return status;
    }

    // 在渲染线程调用。引用可在本帧立即绘制，有效期至本实例析构。
    std::optional<ImTextureRef> CreateRgbaTexture(int width, int height, std::span<const uint8_t> pixels)
    {
        if (!vulkan_backend_initialized_ || width <= 0 || height <= 0) return std::nullopt;
        if (width > std::numeric_limits<int>::max() / 4 / height) return std::nullopt;
        if (pixels.size() != static_cast<size_t>(width * height * 4)) return std::nullopt;
        ImGuiContextScope scope{imgui_context_};
        const auto &platform = ImGui::GetPlatformIO();
        if ((platform.Renderer_TextureMaxWidth > 0 && width > platform.Renderer_TextureMaxWidth) || (platform.Renderer_TextureMaxHeight > 0 && height > platform.Renderer_TextureMaxHeight)) return std::nullopt;
        auto texture = std::make_unique<ImTextureData>();
        texture->Create(ImTextureFormat_RGBA32, width, height);
        std::memcpy(texture->GetPixels(), pixels.data(), pixels.size());
        texture->UseColors = true;
        auto &owned = textures_.emplace_back(std::move(texture));
        ImGui::RegisterUserTexture(owned.get());
        return owned->GetTexRef();
    }

    template <class Setup> int Init(Setup &&setup)
    {
        if (vulkan_backend_initialized_) return error_;
        if (error_) return error_;
        if (!gTouchInput) return -ENODEV;
        if (ImGui::GetCurrentContext()) return -EBUSY;
        struct Rollback
        {
            VulkanImGuiRenderer *renderer;
            ~Rollback()
            {
                if (renderer) renderer->Shutdown();
            }
        } rollback{this};
        display_state_ = std::make_unique<android::SurfaceControlManager>();
        int status = QueryDisplayInfo(display_info_);
        if (status) return error_ = status;
        status = backend_.Open(display_info_.GetExtent());
        if (status) return error_ = status;

        IMGUI_CHECKVERSION();
        imgui_context_ = ImGui::CreateContext();
        if (!imgui_context_) return error_ = -ENOMEM;
        auto &io = ImGui::GetIO();
        io.BackendPlatformName = "drm_touch";
        io.DisplaySize = ImVec2(static_cast<float>(display_info_.width), static_cast<float>(display_info_.height));
        io.DisplayFramebufferScale = ImVec2(1, 1);
        io.DeltaTime = 1.0f / 60.0f;
        auto initInfo = backend_.GetImGuiInfo();
        initInfo.CheckVkResultFn = CheckVkResult;
        vulkan_backend_initialized_ = ImGui_ImplVulkan_Init(&initInfo);
        if (!vulkan_backend_initialized_) return error_ = -EIO;
        setup();
        gTouchInput->setScreen(display_info_.width, display_info_.height, display_info_.orientation);
        status = gTouchInput->start();
        if (status) return error_ = status;
        backend_.Start();
        last_frame_time_ = last_display_query_ = std::chrono::steady_clock::now();
        rollback.renderer = nullptr;
        return 0;
    }

    template <typename Draw> int DrawFrame(Draw &&draw)
    {
        if (error_ && !IsDisplayUnavailable(error_)) return error_;
        if (!vulkan_backend_initialized_ || !gTouchInput) return -ENODEV;
        int status = backend_.CollectSubmission(std::chrono::milliseconds(8), error_ != 0);
        if (status)
        {
            error_ = status;
            if (!IsDisplayUnavailable(status)) return status;
        }
        ImGuiContextScope scope{imgui_context_};
        const auto queried = std::chrono::steady_clock::now();
        if (backend_.IsAvailable() && queried - last_display_query_ >= std::chrono::milliseconds(250))
        {
            status = RefreshDisplay();
            if (status) return error_ = status;
            last_display_query_ = queried;
        }
        if (error_) return gTouchInput->setBlocking(false);
        backend_.PresentQueued();
        if (!backend_.IsWritable()) return 0;
        status = backend_.BeginFrame();
        if (status) return error_ = status;
        const auto now = std::chrono::steady_clock::now();
        auto &io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(display_info_.width), static_cast<float>(display_info_.height));
        io.DisplayFramebufferScale = ImVec2(1, 1);
        const float elapsed = std::chrono::duration<float>(now - last_frame_time_).count();
        io.DeltaTime = elapsed > 0 ? elapsed : 1.0f / 60.0f;
        last_frame_time_ = now;
        gTouchInput->updateImGui();
        ImGui_ImplVulkan_NewFrame();
        ImGui::NewFrame();
        const bool block = draw(display_info_.width, display_info_.height);
        ImGui::Render();
        status = gTouchInput->setBlocking(block);
        if (status) return error_ = status;
        ImGuiDrawData data{*ImGui::GetDrawData()};
        data.Transform(backend_.GetExtent(), display_info_.orientation);
        return error_ = backend_.Render(data);
    }
};

inline std::unique_ptr<VulkanImGuiRenderer> gVulkanRenderer = nullptr;