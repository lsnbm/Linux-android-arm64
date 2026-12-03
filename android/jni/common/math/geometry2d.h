#pragma once

#include <algorithm>
#include "vector.h"

struct Affine2D
{
    float xx, xy, yx, yy;
    Vector2 translation;

    constexpr Vector2 Apply(Vector2 point) const
    {
        return {xx * point.x + xy * point.y + translation.x, yx * point.x + yy * point.y + translation.y};
    }
};

constexpr Vector2 RotateUnitSquare(Vector2 point, int quarterTurns)
{
    switch ((quarterTurns % 4 + 4) % 4)
    {
    case 1: return {1 - point.y, point.x};
    case 2: return {1 - point.x, 1 - point.y};
    case 3: return {point.y, 1 - point.x};
    default: return point;
    }
}

constexpr Vector2 NormalizedToScreen(Vector2 point, int width, int height, int quarterTurns)
{
    point = RotateUnitSquare(point, quarterTurns);
    return {point.x * width, point.y * height};
}

constexpr Affine2D FitRotatedRect(Vector2 sourceSize, Vector2 targetMin, Vector2 targetSize, int quarterTurns)
{
    const Vector2 rotatedSize = quarterTurns % 2 ? Vector2{sourceSize.y, sourceSize.x} : sourceSize;
    const float scale = std::min(targetSize.x / rotatedSize.x, targetSize.y / rotatedSize.y);
    const Vector2 origin = RotateUnitSquare({0, 0}, quarterTurns);
    const Vector2 horizontal = RotateUnitSquare({1, 0}, quarterTurns);
    const Vector2 vertical = RotateUnitSquare({0, 1}, quarterTurns);
    return {scale * (horizontal.x - origin.x), scale * (vertical.x - origin.x),
            scale * (horizontal.y - origin.y), scale * (vertical.y - origin.y),
            {targetMin.x + (targetSize.x - rotatedSize.x * scale) * 0.5f + origin.x * rotatedSize.x * scale,
             targetMin.y + (targetSize.y - rotatedSize.y * scale) * 0.5f + origin.y * rotatedSize.y * scale}};
}