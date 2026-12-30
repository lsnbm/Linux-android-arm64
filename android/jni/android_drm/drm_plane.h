#pragma once

#include "drm_property.h"
#include <drm/drm_fourcc.h>
#include <algorithm>

struct DrmPlane
{
    drm_mode_get_plane info{};
    std::array<uint32_t, 256> formats{};
    DrmProperties properties;
    std::vector<uint32_t> identifiers;
    std::vector<uint64_t> values;

    int Read(int descriptor, uint32_t identifier)
    {
        int status = 0;
        info = {};
        info.plane_id = identifier;
        info.count_format_types = formats.size();
        info.format_type_ptr = reinterpret_cast<uint64_t>(formats.data());
        status = DrmCall(descriptor, DRM_IOCTL_MODE_GETPLANE, &info);
        if (status) return status;
        if (info.count_format_types > formats.size()) return -EOVERFLOW;
        return properties.Read(descriptor, identifier, DRM_MODE_OBJECT_PLANE);
    }

    bool IsAvailable(uint32_t crtcIndex, uint64_t preferredType) const
    {
        const auto *type = properties.Find("type");
        if (!type || type->value != preferredType) return false;
        if (info.crtc_id || info.fb_id) return false;
        if (crtcIndex >= 32 || !(info.possible_crtcs & (uint32_t{1} << crtcIndex))) return false;
        if (properties.Find("multirect_mode")) return false;
        const auto end = formats.begin() + info.count_format_types;
        return std::find(formats.begin(), end, DRM_FORMAT_ARGB8888) != end;
    }

    int Add(const char *name, uint64_t value, bool required = true)
    {
        int status = 0;
        const auto *property = properties.Find(name);
        if (!property) return required ? -EOPNOTSUPP : status;
        if (property->info.flags & DRM_MODE_PROP_IMMUTABLE) return property->value == value ? status : -EOPNOTSUPP;
        identifiers.push_back(property->info.prop_id);
        values.push_back(value);
        return status;
    }

    int GetMaximum(int descriptor, const char *name)
    {
        int status = 0;
        const auto *property = properties.Find(name);
        if (!property) return status;
        uint64_t value = 0;
        status = property->GetMaximum(descriptor, value);
        return status ? status : Add(name, value);
    }

    int SetBlend(int descriptor, const char *name, const char *mode)
    {
        int status = 0;
        const auto *property = properties.Find(name);
        if (!property) return status;
        uint64_t value = 0;
        status = property->GetEnumValue(descriptor, mode, value);
        return status ? status : Add(name, value);
    }

    int Configure(int descriptor, uint32_t crtc, uint32_t width, uint32_t height)
    {
        int status = 0;
        identifiers.clear();
        values.clear();
        const struct
        {
            const char *name;
            uint64_t value;
        } geometry[] = {
            {"FB_ID", 0},
            {"CRTC_ID", crtc},
            {"IN_FENCE_FD", UINT64_MAX},
            {"SRC_X", 0},
            {"SRC_Y", 0},
            {"SRC_W", uint64_t(width) << 16},
            {"SRC_H", uint64_t(height) << 16},
            {"CRTC_X", 0},
            {"CRTC_Y", 0},
            {"CRTC_W", width},
            {"CRTC_H", height},
        };
        for (const auto &property : geometry)
        {
            status = Add(property.name, property.value);
            if (status) return status;
        }
        status = GetMaximum(descriptor, "zpos");
        if (status) return status;
        status = GetMaximum(descriptor, "alpha");
        if (status) return status;
        status = Add("rotation", DRM_MODE_ROTATE_0, false);
        if (status) return status;
        // Reset the previous owner's scaler state for 1:1 RGB scanout.
        for (const char *name : {"scaler_v1", "scaler_v2", "h_decimate", "v_decimate", "src_config"})
        {
            status = Add(name, 0, false);
            if (status) return status;
        }
        status = SetBlend(descriptor, "pixel blend mode", "Pre-multiplied");
        if (status) return status;
        return SetBlend(descriptor, "blend_op", "premultiplied");
    }
};
