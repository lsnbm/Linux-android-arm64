#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <android/native_window.h>

#include "software/imgui_sw.hpp"
#include "android_imgui_input/imgui_touch_input.h"
#include "android_surface/surface_control_manager.h"
#include "imgui/imgui.h"

class CpuImGuiRenderer
{
    std::unique_ptr<android::SurfaceControlManager> display_state_;
    android::SurfaceControlManager::DisplayInfo display_info_{};
    ANativeWindow *native_window_ = nullptr;
    ImGuiContext *imgui_context_ = nullptr;
    bool backend_initialized_ = false;
    uint64_t presented_frames_ = 0;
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

public:
    static constexpr const char *BackendName = "cpu";
    CpuImGuiRenderer() = default;
    CpuImGuiRenderer(const CpuImGuiRenderer &) = delete;
    CpuImGuiRenderer &operator=(const CpuImGuiRenderer &) = delete;
    ~CpuImGuiRenderer()
    {
        Shutdown();
    }

    uint64_t GetPresentedFrames() const
    {
        return presented_frames_;
    }
    const android::SurfaceControlManager::DisplayInfo &GetDisplayInfo() const
    {
        return display_info_;
    }

    int Shutdown()
    {
        if (imgui_context_)
        {
            ImGuiContextScope scope{imgui_context_};
            if (scope.previous == imgui_context_) scope.previous = nullptr;
            if (backend_initialized_) imgui_sw::unbind_imgui_painting();
            ImGui::DestroyContext(imgui_context_);
            imgui_context_ = nullptr;
        }
        backend_initialized_ = false;
        if (native_window_)
        {
            display_state_->Destroy(native_window_);
            ANativeWindow_release(native_window_);
            native_window_ = nullptr;
        }
        display_state_.reset();
        display_info_ = {};
        presented_frames_ = 0;
        return 0;
    }

    template <class Setup> int Init(Setup &&setup, bool allowCapture = true, const char *windowName = "ImGui", int32_t windowType = -1)
    {
        if (backend_initialized_) return 0;
        if (!gTouchInput || (windowType >= 0 && !android::gBinderDump)) return -ENODEV;
        if (ImGui::GetCurrentContext()) return -EBUSY;
        struct Rollback
        {
            CpuImGuiRenderer *renderer;
            ~Rollback()
            {
                if (renderer) renderer->Shutdown();
            }
        } rollback{this};

        display_state_ = std::make_unique<android::SurfaceControlManager>();
        display_info_ = display_state_->GetDisplayInfo();
        if (display_info_.width <= 0 || display_info_.height <= 0) return -ENODEV;
        const int side = std::max(display_info_.width, display_info_.height);
        native_window_ = display_state_->Create(windowName, side, side, !allowCapture, windowType);
        if (!native_window_) return -ENODEV;
        ANativeWindow_acquire(native_window_);
        int status = ANativeWindow_setBuffersGeometry(native_window_, side, side, WINDOW_FORMAT_RGBA_8888);
        if (status) return status;

        IMGUI_CHECKVERSION();
        imgui_context_ = ImGui::CreateContext();
        if (!imgui_context_) return -ENOMEM;
        auto &io = ImGui::GetIO();
        io.BackendPlatformName = "android_cpu";
        io.BackendRendererName = "imgui_sw";
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.DisplaySize = ImVec2(static_cast<float>(side), static_cast<float>(side));
        io.DisplayFramebufferScale = ImVec2(1, 1);
        io.DeltaTime = 1.0f / 60.0f;
        setup();
        imgui_sw::bind_imgui_painting();
        backend_initialized_ = true;
        gTouchInput->setScreen(display_info_.width, display_info_.height, display_info_.orientation);
        status = gTouchInput->start();
        if (status) return status;
        last_frame_time_ = last_display_query_ = std::chrono::steady_clock::now();
        rollback.renderer = nullptr;
        std::printf("RENDER_BACKEND=%s\n", BackendName);
        return 0;
    }

    template <class Draw> int DrawFrame(Draw &&draw)
    {
        if (!backend_initialized_ || !native_window_ || !gTouchInput) return -ENODEV;
        ImGuiContextScope scope{imgui_context_};
        const auto now = std::chrono::steady_clock::now();
        if (now - last_display_query_ >= std::chrono::milliseconds(250))
        {
            const auto updated = display_state_->GetDisplayInfo();
            if (updated.width > 0 && updated.height > 0)
            {
                const int side = std::max(updated.width, updated.height);
                if (side != std::max(display_info_.width, display_info_.height))
                {
                    const int status = ANativeWindow_setBuffersGeometry(native_window_, side, side, WINDOW_FORMAT_RGBA_8888);
                    if (status) return status;
                }
                display_info_ = updated;
                gTouchInput->setScreen(updated.width, updated.height, updated.orientation);
            }
            last_display_query_ = now;
        }

        const int width = ANativeWindow_getWidth(native_window_);
        const int height = ANativeWindow_getHeight(native_window_);
        if (width <= 0 || height <= 0) return -ENODEV;
        auto &io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
        const float elapsed = std::chrono::duration<float>(now - last_frame_time_).count();
        io.DeltaTime = elapsed > 0 ? elapsed : 1.0f / 60.0f;
        last_frame_time_ = now;
        gTouchInput->updateImGui();
        ImGui::NewFrame();
        const bool block = draw(display_info_.width, display_info_.height);
        ImGui::Render();
        int status = gTouchInput->setBlocking(block);
        if (status) return status;

        ANativeWindow_Buffer buffer{};
        status = ANativeWindow_lock(native_window_, &buffer, nullptr);
        if (status) return status;
        struct LockedWindow
        {
            ANativeWindow *window;
            ~LockedWindow()
            {
                if (window) ANativeWindow_unlockAndPost(window);
            }
        } locked{native_window_};
        if (!buffer.bits || buffer.width <= 0 || buffer.height <= 0 || buffer.stride < buffer.width) return -EINVAL;
        if (buffer.format != WINDOW_FORMAT_RGBA_8888) return -ENOTSUP;
        auto *pixels = static_cast<uint32_t *>(buffer.bits);
        for (int row = 0; row < buffer.height; ++row) std::fill_n(pixels + size_t(row) * buffer.stride, buffer.width, uint32_t{0});
        imgui_sw::paint_imgui(pixels, buffer.width, buffer.height, {}, buffer.stride);
        status = ANativeWindow_unlockAndPost(native_window_);
        locked.window = nullptr;
        if (!status) ++presented_frames_;
        return status;
    }
};

inline std::unique_ptr<CpuImGuiRenderer> gCpuRenderer = nullptr;