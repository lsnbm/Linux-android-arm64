#pragma once

#include "drm_ioctl.h"
#include <array>
#include <cstring>
#include <vector>

struct DrmProperty
{
    drm_mode_get_property info{};
    uint64_t value = 0;

    int GetMaximum(int descriptor, uint64_t &result) const
    {
        int status = 0;
        if (!(info.flags & DRM_MODE_PROP_RANGE) || info.count_values != 2) return -EOPNOTSUPP;
        std::array<uint64_t, 2> bounds{};
        auto query = info;
        query.values_ptr = reinterpret_cast<uint64_t>(bounds.data());
        query.count_enum_blobs = 0;
        status = DrmCall(descriptor, DRM_IOCTL_MODE_GETPROPERTY, &query);
        if (status) return status;
        if (query.count_values != bounds.size() || bounds[0] > bounds[1]) return -EINVAL;
        result = bounds[1];
        return status;
    }

    int GetEnumValue(int descriptor, const char *name, uint64_t &result) const
    {
        int status = 0;
        if (!(info.flags & DRM_MODE_PROP_ENUM)) return -EOPNOTSUPP;
        std::array<drm_mode_property_enum, 32> entries{};
        auto query = info;
        query.count_values = 0;
        query.count_enum_blobs = entries.size();
        query.enum_blob_ptr = reinterpret_cast<uint64_t>(entries.data());
        status = DrmCall(descriptor, DRM_IOCTL_MODE_GETPROPERTY, &query);
        if (status) return status;
        if (query.count_enum_blobs > entries.size()) return -EOVERFLOW;
        for (uint32_t index = 0; index < query.count_enum_blobs; ++index)
            if (!std::strncmp(entries[index].name, name, DRM_PROP_NAME_LEN))
            {
                result = entries[index].value;
                return status;
            }
        return -EOPNOTSUPP;
    }
};

struct DrmProperties
{
    std::vector<DrmProperty> entries;

    const DrmProperty *Find(const char *name) const
    {
        for (const auto &property : entries)
            if (!std::strncmp(property.info.name, name, DRM_PROP_NAME_LEN)) return &property;
        return nullptr;
    }

    int Read(int descriptor, uint32_t object, uint32_t type)
    {
        int status = 0;
        std::array<uint32_t, 256> identifiers{};
        std::array<uint64_t, 256> values{};
        drm_mode_obj_get_properties query{};
        query.obj_id = object;
        query.obj_type = type;
        query.count_props = identifiers.size();
        query.props_ptr = reinterpret_cast<uint64_t>(identifiers.data());
        query.prop_values_ptr = reinterpret_cast<uint64_t>(values.data());
        status = DrmCall(descriptor, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &query);
        if (status) return status;
        if (query.count_props > identifiers.size()) return -EOVERFLOW;
        entries.resize(query.count_props);
        for (size_t index = 0; index < entries.size(); ++index)
        {
            auto &property = entries[index];
            property.info = {};
            property.info.prop_id = identifiers[index];
            property.value = values[index];
            status = DrmCall(descriptor, DRM_IOCTL_MODE_GETPROPERTY, &property.info);
            if (status) return status;
        }
        return status;
    }
};
