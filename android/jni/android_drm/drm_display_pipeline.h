#pragma once

#include "drm_device.h"
#include "drm_plane.h"

class DrmDisplayPipeline
{
public:
    DrmDevice &device;

    drm_mode_crtc crtc{};
    uint32_t connector = 0;
    uint32_t connector_crtc_property = 0;
    uint32_t out_fence_property = 0;
    bool single_pending_commit = false;

    DrmPlane plane;

private:
    int FindDisplay(uint32_t &crtcIndex)
    {
        int status = 0;
        std::array<uint32_t, 32> crtcs{}, connectors{};
        drm_mode_card_res resources{};
        resources.count_crtcs = crtcs.size();
        resources.crtc_id_ptr = reinterpret_cast<uint64_t>(crtcs.data());
        resources.count_connectors = connectors.size();
        resources.connector_id_ptr = reinterpret_cast<uint64_t>(connectors.data());
        status = DrmCall(GetFd(), DRM_IOCTL_MODE_GETRESOURCES, &resources);
        if (status) return status;
        if (resources.count_crtcs > crtcs.size() || resources.count_connectors > connectors.size()) return -EOVERFLOW;
        for (uint32_t index = 0; index < resources.count_connectors; ++index)
        {
            drm_mode_modeinfo mode{};
            drm_mode_get_connector connected{};
            connected.connector_id = connectors[index];
            connected.count_modes = 1;
            connected.modes_ptr = reinterpret_cast<uint64_t>(&mode);
            status = DrmCall(GetFd(), DRM_IOCTL_MODE_GETCONNECTOR, &connected);
            if (status) return status;
            if (connected.connector_type != DRM_MODE_CONNECTOR_DSI || connected.connection != 1 || !connected.encoder_id) continue;
            drm_mode_get_encoder encoder{};
            encoder.encoder_id = connected.encoder_id;
            status = DrmCall(GetFd(), DRM_IOCTL_MODE_GETENCODER, &encoder);
            if (status) return status;
            if (!encoder.crtc_id) continue;
            crtc = {};
            crtc.crtc_id = encoder.crtc_id;
            status = DrmCall(GetFd(), DRM_IOCTL_MODE_GETCRTC, &crtc);
            if (status) return status;
            if (!crtc.mode_valid || !crtc.mode.hdisplay || !crtc.mode.vdisplay) continue;
            for (crtcIndex = 0; crtcIndex < resources.count_crtcs; ++crtcIndex)
            {
                if (crtcs[crtcIndex] != crtc.crtc_id) continue;
                connector = connected.connector_id;
                DrmProperties properties;
                status = properties.Read(GetFd(), connector, DRM_MODE_OBJECT_CONNECTOR);
                if (status) return status;
                const auto *binding = properties.Find("CRTC_ID");
                if (!binding) return -EOPNOTSUPP;
                connector_crtc_property = binding->info.prop_id;
                status = properties.Read(GetFd(), crtc.crtc_id, DRM_MODE_OBJECT_CRTC);
                if (status) return status;
                const auto *fence = properties.Find("OUT_FENCE_PTR");
                if (!fence) return -EOPNOTSUPP;
                out_fence_property = fence->info.prop_id;
                // 此属性组合标识联发科单 page-flip 事件槽，限制未完成提交以免事件被覆盖。
                single_pending_commit = properties.Find("PRESENT_FENCE") && properties.Find("LAYERING_IDX");
                return status;
            }
        }
        return -ENODEV;
    }

    int SelectPlane(uint32_t crtcIndex, uint32_t width, uint32_t height, uint32_t previous, const std::vector<uint32_t> &excluded)
    {
        int status = 0;
        std::array<uint32_t, 256> identifiers{};
        drm_mode_get_plane_res resources{};
        resources.count_planes = identifiers.size();
        resources.plane_id_ptr = reinterpret_cast<uint64_t>(identifiers.data());
        status = DrmCall(GetFd(), DRM_IOCTL_MODE_GETPLANERESOURCES, &resources);
        if (status) return status;
        if (resources.count_planes > identifiers.size()) return -EOVERFLOW;
        std::vector<DrmPlane> planes(resources.count_planes);
        size_t first = 0;
        for (size_t index = 0; index < planes.size(); ++index)
        {
            status = planes[index].Read(GetFd(), identifiers[index]);
            if (status) return status;
            if (identifiers[index] == previous) first = index + 1;
        }
        for (uint64_t preferredType : {uint64_t{0}, uint64_t{1}})
            for (size_t offset = 0; offset < planes.size(); ++offset)
            {
                auto &candidate = planes[(first + offset) % planes.size()];
                if (std::find(excluded.begin(), excluded.end(), candidate.info.plane_id) != excluded.end()) continue;
                if (!candidate.IsAvailable(crtcIndex, preferredType)) continue;
                status = candidate.Configure(GetFd(), crtc.crtc_id, width, height);
                if (status)
                {
                    LS_LOGE_TAG("DRM", "plane=%u property setup failed: %d", candidate.info.plane_id, status);
                    continue;
                }
                plane = std::move(candidate);
                return status;
            }
        return -ENOSPC;
    }

public:
    explicit DrmDisplayPipeline(DrmDevice &owner) : device(owner)
    {
    }

    int GetFd() const
    {
        return device.GetFd();
    }

    int Configure(uint32_t &width, uint32_t &height, const std::vector<uint32_t> &excluded = {})
    {
        int status = 0;
        if (GetFd() < 0) return -ENODEV;
        if (!width || !height) return -EINVAL;
        const auto previous = plane.info.plane_id;
        Reset();
        uint32_t crtcIndex = 0;
        status = FindDisplay(crtcIndex);
        if (status) return status;
        width = std::min(width, static_cast<uint32_t>(crtc.mode.hdisplay));
        height = std::min(height, static_cast<uint32_t>(crtc.mode.vdisplay));
        return SelectPlane(crtcIndex, width, height, previous, excluded);
    }

    int Query() const
    {
        int status = 0;
        if (GetFd() < 0 || !crtc.crtc_id) return -ENODEV;
        drm_mode_crtc current{};
        current.crtc_id = crtc.crtc_id;
        status = DrmCall(GetFd(), DRM_IOCTL_MODE_GETCRTC, &current);
        if (status) return status;
        if (!current.mode_valid) return -EPIPE;
        if (current.mode.hdisplay != crtc.mode.hdisplay || current.mode.vdisplay != crtc.mode.vdisplay) return -ESTALE;
        return status;
    }

    void Reset()
    {
        crtc = {};
        connector = connector_crtc_property = out_fence_property = 0;
        single_pending_commit = false;
        plane = {};
    }
};
