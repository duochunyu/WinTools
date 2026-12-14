#include "core/selection.h"

#include <algorithm>
#include <cstdlib>

namespace wintools::core
{

namespace
{

int Width(const RECT& box)
{
    return box.right - box.left;
}

int Height(const RECT& box)
{
    return box.bottom - box.top;
}

} // namespace

bool SelectionHit(const RECT& box, POINT at)
{
    return at.x >= box.left && at.x <= box.right && at.y >= box.top && at.y <= box.bottom;
}

SelectionGrab SelectionGrabAt(const RECT& box, POINT at)
{
    if (Width(box) <= 0 || Height(box) <= 0)
    {
        return SelectionGrab::None;
    }

    // Half of the smaller side minus one is the largest reach that still leaves the middle of the
    // selection to `Move`, which is the one answer that must always exist.
    const int halfWidth = std::max(1, Width(box) / 2 - 1);
    const int halfHeight = std::max(1, Height(box) / 2 - 1);
    const int cornerX = std::min(kSelectionCornerReach, halfWidth);
    const int cornerY = std::min(kSelectionCornerReach, halfHeight);
    const int edgeX = std::min(kSelectionEdgeReach, halfWidth);
    const int edgeY = std::min(kSelectionEdgeReach, halfHeight);

    const bool nearLeft = std::abs(at.x - box.left) <= cornerX;
    const bool nearRight = std::abs(at.x - box.right) <= cornerX;
    const bool nearTop = std::abs(at.y - box.top) <= cornerY;
    const bool nearBottom = std::abs(at.y - box.bottom) <= cornerY;

    if (nearLeft && nearTop)
    {
        return SelectionGrab::TopLeft;
    }
    if (nearRight && nearTop)
    {
        return SelectionGrab::TopRight;
    }
    if (nearLeft && nearBottom)
    {
        return SelectionGrab::BottomLeft;
    }
    if (nearRight && nearBottom)
    {
        return SelectionGrab::BottomRight;
    }

    // The four lines, along their whole length and a few pixels either side of them.
    const bool withinColumns = at.x >= box.left - edgeX && at.x <= box.right + edgeX;
    const bool withinRows = at.y >= box.top - edgeY && at.y <= box.bottom + edgeY;

    if (std::abs(at.y - box.top) <= edgeY && withinColumns)
    {
        return SelectionGrab::Top;
    }
    if (std::abs(at.y - box.bottom) <= edgeY && withinColumns)
    {
        return SelectionGrab::Bottom;
    }
    if (std::abs(at.x - box.left) <= edgeX && withinRows)
    {
        return SelectionGrab::Left;
    }
    if (std::abs(at.x - box.right) <= edgeX && withinRows)
    {
        return SelectionGrab::Right;
    }

    if (SelectionHit(box, at))
    {
        return SelectionGrab::Move;
    }

    return SelectionGrab::None;
}

} // namespace wintools::core
