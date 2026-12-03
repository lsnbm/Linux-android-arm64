#pragma once

#include <cmath>

struct Vector2
{
    float x, y;
};

struct Vector3
{
    float x, y, z;

    Vector3 operator+(const Vector3 &b) const
    {
        return {x + b.x, y + b.y, z + b.z};
    }

    Vector3 operator-(const Vector3 &b) const
    {
        return {x - b.x, y - b.y, z - b.z};
    }

    Vector3 operator*(float s) const
    {
        return {x * s, y * s, z * s};
    }

    Vector3 operator*(const Vector3 &b) const
    {
        return {x * b.x, y * b.y, z * b.z};
    }

    float Dot(const Vector3 &b) const
    {
        return x * b.x + y * b.y + z * b.z;
    }

    Vector3 Cross(const Vector3 &b) const
    {
        return {y * b.z - z * b.y, z * b.x - x * b.z, x * b.y - y * b.x};
    }
};

static_assert(sizeof(Vector2) == 0x08 && alignof(Vector2) == 4);
static_assert(sizeof(Vector3) == 0x0C && alignof(Vector3) == 4);

inline float GetDistance(const Vector3 &p1, const Vector3 &p2)
{
    const float dx = p1.x - p2.x;
    const float dy = p1.y - p2.y;
    const float dz = p1.z - p2.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}