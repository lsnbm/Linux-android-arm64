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
        info = {};
        info.plane_id = identifier;
        info.count_format_types = formats.size();
        info.format_type_ptr = reinterpret_cast<uint64_t>(formats.data());
        int status = DrmCall(descriptor, DRM_IOCTL_MODE_GETPLANE, &info);
        if (status) return status;
        if (info.count_format_types > formats.size()) return -EOVERFLOW;
        return properties.Read(descriptor, identifier, DRM_MODE_OBJECT_PLANE);
    }

    bool IsAvailable(uint32_t crtcIndex, uint64_t preferredType) const
    {
        const auto *type = properties.Find("type");
        if (!type || type->value != preferredType || info.crtc_id || info.fb_id || crtcIndex >= 32 || !(info.possible_crtcs & (uint32_t{1} << crtcIndex)) || properties.Find("multirect_mode")) return false;
        const auto end = formats.begin() + info.count_format_types;
        return std::find(formats.begin(), end, DRM_FORMAT_ARGB8888) != end;
    }

    int Add(const char *name, uint64_t value, bool required = true)
    {
        const auto *property = properties.Find(name);
        if (!property) return required ? -EOPNOTSUPP : 0;
        if (property->info.flags & DRM_MODE_PROP_IMMUTABLE) return property->value == value ? 0 : -EOPNOTSUPP;
        identifiers.push_back(property->info.prop_id);
        values.push_back(value);
        return 0;
    }

    int GetMaximum(int descriptor, const char *name)
    {
        const auto *property = properties.Find(name);
        if (!property) return 0;
        uint64_t value = 0;
        const int status = property->GetMaximum(descriptor, value);
        return status ? status : Add(name, value);
    }

    int SetBlend(int descriptor, const char *name, const char *mode)
    {
        const auto *property = properties.Find(name);
        if (!property) return 0;
        uint64_t value = 0;
        const int status = property->GetEnumValue(descriptor, mode, value);
        return status ? status : Add(name, value);
    }

    int Configure(int descriptor, uint32_t crtc, uint32_t width, uint32_t height)
    {
        identifiers.clear();
        values.clear();
        const struct
        {
            const char *name;
            uint64_t value;
        } geometry[] = {
            {"FB_ID", 0}, {"CRTC_ID", crtc}, {"IN_FENCE_FD", UINT64_MAX}, {"SRC_X", 0}, {"SRC_Y", 0}, {"SRC_W", uint64_t(width) << 16}, {"SRC_H", uint64_t(height) << 16}, {"CRTC_X", 0}, {"CRTC_Y", 0}, {"CRTC_W", width}, {"CRTC_H", height},
        };
        int status = 0;
        for (const auto &property : geometry)
            if ((status = Add(property.name, property.value))) return status;
        if (!status) status = GetMaximum(descriptor, "zpos");
        if (!status) status = GetMaximum(descriptor, "alpha");
        if (!status) status = Add("rotation", DRM_MODE_ROTATE_0, false);
        // Reset the previous owner's scaler state for 1:1 RGB scanout.
        for (const char *name : {"scaler_v1", "scaler_v2", "h_decimate", "v_decimate", "src_config"})
            if (!status) status = Add(name, 0, false);
        if (!status) status = SetBlend(descriptor, "pixel blend mode", "Pre-multiplied");
        if (!status) status = SetBlend(descriptor, "blend_op", "premultiplied");
        return status;
    }
};