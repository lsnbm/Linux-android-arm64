#pragma once

#include <cmath>

#include "transform.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/*
Unity 默认坐标系其实是：
X：左右
Y：高度
Z：前后
Unreal Engine 默认坐标系其实是：
X：前后
Y：左右
Z：高度
但是他们在内存中都是xyz排列
只是使用语义不一样
*/


struct alignas(16) FMatrix
{
    float M[4][4];
};

static_assert(sizeof(FMatrix) == 0x40 && alignof(FMatrix) == 16);

// 行向量 [x,y,z,1] 乘矩阵，NDC 的 Y 轴向上，屏幕原点在左上角。
// W < 0.001 时返回 {-9999,-9999}；不裁剪屏幕边界。
inline Vector2 WorldToScreen_Matrix(const Vector3 &WorldPos, const FMatrix &Matrix, int ScreenWidth, int ScreenHeight)
{
#if defined(__aarch64__)
    const float32x4_t v_X = vdupq_n_f32(WorldPos.x);
    const float32x4_t v_Y = vdupq_n_f32(WorldPos.y);
    const float32x4_t v_Z = vdupq_n_f32(WorldPos.z);
    const float32x4_t row0 = vld1q_f32(&Matrix.M[0][0]);
    const float32x4_t row1 = vld1q_f32(&Matrix.M[1][0]);
    const float32x4_t row2 = vld1q_f32(&Matrix.M[2][0]);
    float32x4_t res = vld1q_f32(&Matrix.M[3][0]);
    res = vfmaq_f32(res, v_X, row0);
    res = vfmaq_f32(res, v_Y, row1);
    res = vfmaq_f32(res, v_Z, row2);
    const float RenderX = vgetq_lane_f32(res, 0);
    const float RenderY = vgetq_lane_f32(res, 1);
    const float RenderW = vgetq_lane_f32(res, 3);
#else
    // 与 AArch64 路径保持相同的融合乘加顺序。
    const auto Project = [&](int Column)
    {
        float Value = std::fma(WorldPos.x, Matrix.M[0][Column], Matrix.M[3][Column]);
        Value = std::fma(WorldPos.y, Matrix.M[1][Column], Value);
        return std::fma(WorldPos.z, Matrix.M[2][Column], Value);
    };
    const float RenderX = Project(0);
    const float RenderY = Project(1);
    const float RenderW = Project(3);
#endif
    if (RenderW < 0.001f) return {-9999.0f, -9999.0f};
    const float InvW = 1.0f / RenderW;
    const float HalfW = static_cast<float>(ScreenWidth) * 0.5f;
    const float HalfH = static_cast<float>(ScreenHeight) * 0.5f;
    return {HalfW + (RenderX * InvW) * HalfW, HalfH - (RenderY * InvW) * HalfH};
}

// X 向前、Y 向右、Z 向上；旋转遵循 UE 的 pitch/yaw/roll 约定。
// FOV 为水平视场角（度），前向深度 < 1 或 FOV <= 1 时返回 {-9999,-9999}。
// 显式接收数学参数，不依赖游戏相机内存布局。
inline Vector2 WorldToScreen_Camera(const Vector3 &worldPos, const Vector3 &cameraLocation, const Rotator &cameraRotation, float horizontalFov, int screenWidth, int screenHeight)
{
    constexpr float pi = 3.14159265358979323846f;
    const float pitch = cameraRotation.x * pi / 180.0f;
    const float yaw = cameraRotation.y * pi / 180.0f;
    const float roll = cameraRotation.z * pi / 180.0f;

    const float sp = std::sin(pitch);
    const float cp = std::cos(pitch);
    const float sy = std::sin(yaw);
    const float cy = std::cos(yaw);
    const float sr = std::sin(roll);
    const float cr = std::cos(roll);

    const Vector3 axisX = {cp * cy, cp * sy, sp};
    const Vector3 axisY = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    const Vector3 axisZ = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
    const Vector3 delta = worldPos - cameraLocation;
    const Vector3 transformed = {delta.Dot(axisY), delta.Dot(axisZ), delta.Dot(axisX)};

    if (transformed.z < 1.0f || horizontalFov <= 1.0f) return {-9999.0f, -9999.0f};

    const float centerX = static_cast<float>(screenWidth) * 0.5f;
    const float centerY = static_cast<float>(screenHeight) * 0.5f;
    const float scale = centerX / std::tan(horizontalFov * 0.5f * pi / 180.0f);
    return {centerX + transformed.x * scale / transformed.z, centerY - transformed.y * scale / transformed.z};
}