#pragma once

#include <cmath>
#include <cstddef>
#include <type_traits>

#include "vector.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

struct alignas(16) FMatrix
{
    float M[4][4];

    Vector3 TransformPoint(const Vector3 &Point) const
    {
#if defined(__aarch64__)
        float32x4_t Result = vld1q_f32(M[3]);
        Result = vfmaq_f32(Result, vdupq_n_f32(Point.x), vld1q_f32(M[0]));
        Result = vfmaq_f32(Result, vdupq_n_f32(Point.y), vld1q_f32(M[1]));
        Result = vfmaq_f32(Result, vdupq_n_f32(Point.z), vld1q_f32(M[2]));
        return {vgetq_lane_f32(Result, 0), vgetq_lane_f32(Result, 1), vgetq_lane_f32(Result, 2)};
#else
        const auto TransformAxis = [&](int Axis)
        {
            float Value = std::fma(Point.x, M[0][Axis], M[3][Axis]);
            Value = std::fma(Point.y, M[1][Axis], Value);
            return std::fma(Point.z, M[2][Axis], Value);
        };
        return {TransformAxis(0), TransformAxis(1), TransformAxis(2)};
#endif
    }
};

static_assert(std::is_standard_layout_v<FMatrix> && std::is_trivially_copyable_v<FMatrix>);
static_assert(sizeof(FMatrix) == 0x40 && alignof(FMatrix) == 16);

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

    FMatrix ToMatrix() const
    {
        const float TwiceX = Rotation.X + Rotation.X;
        const float TwiceY = Rotation.Y + Rotation.Y;
        const float TwiceZ = Rotation.Z + Rotation.Z;
        const float XX = Rotation.X * TwiceX, YY = Rotation.Y * TwiceY, ZZ = Rotation.Z * TwiceZ;
        const float YZ = Rotation.Y * TwiceZ, WX = Rotation.W * TwiceX, XY = Rotation.X * TwiceY;
        const float WZ = Rotation.W * TwiceZ, XZ = Rotation.X * TwiceZ, WY = Rotation.W * TwiceY;
        return {{
            {(1.0f - (YY + ZZ)) * Scale3D.x, (XY + WZ) * Scale3D.x, (XZ - WY) * Scale3D.x, 0.0f},
            {(XY - WZ) * Scale3D.y, (1.0f - (XX + ZZ)) * Scale3D.y, (YZ + WX) * Scale3D.y, 0.0f},
            {(XZ + WY) * Scale3D.z, (YZ - WX) * Scale3D.z, (1.0f - (XX + YY)) * Scale3D.z, 0.0f},
            {translation.x, translation.y, translation.z, 1.0f},
        }};
    }
};

static_assert(std::is_standard_layout_v<Quat> && std::is_trivially_copyable_v<Quat>);
static_assert(sizeof(Quat) == 0x10 && alignof(Quat) == 4);
static_assert(offsetof(Quat, X) == 0 && offsetof(Quat, Y) == 4 && offsetof(Quat, Z) == 8 && offsetof(Quat, W) == 12);
static_assert(sizeof(Rotator) == 0x0C && alignof(Rotator) == 4);
static_assert(std::is_standard_layout_v<Transform> && std::is_trivially_copyable_v<Transform>);
static_assert(sizeof(Transform) == 0x28 && alignof(Transform) == 4);
static_assert(offsetof(Transform, Rotation) == 0 && offsetof(Transform, translation) == 0x10 && offsetof(Transform, Scale3D) == 0x1C);