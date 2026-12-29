#pragma once

#include "common/math/geometry2d.h"
#include "imgui/imgui.h"
#include "render_model.h"
#include <algorithm>

// 借用当前帧的数据；变换和消费均在渲染线程内完成，不延长 ImGui 数据的生命周期。
struct ImGuiDrawData
{
    ImDrawData &data;

    // AOSP ui::Transform 的顺时针显示变换；触摸使用相反方向，DRM plane 保持 ROTATE_0。
    void Transform(RenderExtent extent, int orientation)
    {
        if (data.DisplaySize.x <= 0 || data.DisplaySize.y <= 0) return;
        const auto transformed = FitRotatedRect({data.DisplaySize.x, data.DisplaySize.y}, {0, 0}, {static_cast<float>(extent.width), static_cast<float>(extent.height)}, orientation);
        for (auto *list : data.CmdLists)
        {
            for (auto &vertex : list->VtxBuffer)
            {
                const auto point = transformed.Apply({vertex.pos.x - data.DisplayPos.x, vertex.pos.y - data.DisplayPos.y});
                vertex.pos = {point.x, point.y};
            }
            for (auto &command : list->CmdBuffer)
            {
                const auto first = transformed.Apply({command.ClipRect.x - data.DisplayPos.x, command.ClipRect.y - data.DisplayPos.y});
                const auto second = transformed.Apply({command.ClipRect.z - data.DisplayPos.x, command.ClipRect.w - data.DisplayPos.y});
                command.ClipRect = {std::min(first.x, second.x), std::min(first.y, second.y), std::max(first.x, second.x), std::max(first.y, second.y)};
            }
        }
        data.DisplayPos = {0, 0};
        data.DisplaySize = {static_cast<float>(extent.width), static_cast<float>(extent.height)};
        data.FramebufferScale = {1, 1};
    }
};