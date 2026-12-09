#include "core/annotation.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace wintools::core
{

namespace
{

int Round(double value)
{
    return static_cast<int>(std::lround(value));
}

/// Extra slack around the painted box. The stroke straddles the path, and a rounded line cap adds
/// half a stroke past each end, so the box grows by the stroke and then by this.
constexpr int kBoundsPadding = 4;

void Include(RECT& box, LONG x, LONG y)
{
    box.left = std::min<LONG>(box.left, x);
    box.top = std::min<LONG>(box.top, y);
    box.right = std::max<LONG>(box.right, x);
    box.bottom = std::max<LONG>(box.bottom, y);
}

} // namespace

std::array<POINT, 3> ArrowHead(POINT from, POINT to, int strokeWidth)
{
    const double dx = static_cast<double>(to.x) - static_cast<double>(from.x);
    const double dy = static_cast<double>(to.y) - static_cast<double>(from.y);
    const double length = std::hypot(dx, dy);
    if (length < 1.0)
    {
        // A zero-length arrow has no direction to build a head from; collapsing it keeps the
        // caller from having to special-case the drag that never moved.
        return { to, to, to };
    }

    const double head = std::max(12.0, static_cast<double>(strokeWidth) * 4.5);
    const double half = head * 0.42;

    const double ux = dx / length;
    const double uy = dy / length;

    // The base sits a head-length behind the tip, so the tip lands exactly where the user let go
    // of the mouse - which is the point they were aiming at.
    const double baseX = static_cast<double>(to.x) - ux * head;
    const double baseY = static_cast<double>(to.y) - uy * head;

    const POINT left{ Round(baseX - uy * half), Round(baseY + ux * half) };
    const POINT right{ Round(baseX + uy * half), Round(baseY - ux * half) };
    return { to, left, right };
}

bool IsDegenerate(const Annotation& annotation)
{
    switch (annotation.tool)
    {
        case AnnotationTool::Pen:
        case AnnotationTool::Mosaic:
            return annotation.points.size() < 2;

        case AnnotationTool::Text:
            return annotation.text.empty();

        case AnnotationTool::Arrow:
        case AnnotationTool::Rectangle:
        case AnnotationTool::Ellipse:
            return std::abs(annotation.to.x - annotation.from.x) < 3
                && std::abs(annotation.to.y - annotation.from.y) < 3;
    }

    return true;
}

RECT AnnotationBounds(const Annotation& annotation)
{
    RECT box{ annotation.from.x, annotation.from.y, annotation.from.x, annotation.from.y };

    switch (annotation.tool)
    {
        case AnnotationTool::Pen:
        case AnnotationTool::Mosaic:
            if (!annotation.points.empty())
            {
                box = RECT{ annotation.points.front().x, annotation.points.front().y,
                    annotation.points.front().x, annotation.points.front().y };
                for (const POINT& point : annotation.points)
                {
                    Include(box, point.x, point.y);
                }
            }
            break;

        case AnnotationTool::Text:
            box.right = box.left + annotation.textExtent.cx;
            box.bottom = box.top + annotation.textExtent.cy;
            break;

        default:
            Include(box, annotation.to.x, annotation.to.y);
            break;
    }

    const int grow = std::max(annotation.strokeWidth, 1) + kBoundsPadding;
    ::InflateRect(&box, grow, grow);
    return box;
}

} // namespace wintools::core
