#pragma once

#include <cstddef>
#include <type_traits>

#include "vector.h"

struct Quat
{
    float X, Y, Z, W;

    // 单位四元数表示纯旋转；此处不隐式归一化。
    Vector3 Rotate(const Vector3 &v) const
    {
        const Vector3 u{X, Y, Z};
        return u * (2.0f * u.Dot(v)) + v * (W * W - u.Dot(u)) + u.Cross(v) * (2.0f * W);
    }

    Vector3 operator*(const Vector3 &v) const
    {
        return Rotate(v);
    }
};

// 欧拉角，单位为度：x = pitch，y = yaw，z = roll。
struct Rotator
{
    float x, y, z;
};

// 物体的空间变换(世界空间 (World) 与 局部空间 (Relative))
struct Transform
{
    Quat Rotation;
    Vector3 translation;
    Vector3 Scale3D;
};

static_assert(std::is_standard_layout_v<Quat> && std::is_trivially_copyable_v<Quat>);
static_assert(sizeof(Quat) == 0x10 && alignof(Quat) == 4);
static_assert(offsetof(Quat, X) == 0 && offsetof(Quat, Y) == 4 && offsetof(Quat, Z) == 8 && offsetof(Quat, W) == 12);
static_assert(sizeof(Rotator) == 0x0C && alignof(Rotator) == 4);
static_assert(std::is_standard_layout_v<Transform> && std::is_trivially_copyable_v<Transform>);
static_assert(sizeof(Transform) == 0x28 && alignof(Transform) == 4);
static_assert(offsetof(Transform, Rotation) == 0 && offsetof(Transform, translation) == 0x10 && offsetof(Transform, Scale3D) == 0x1C);