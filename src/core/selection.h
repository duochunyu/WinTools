#pragma once

#include <Windows.h>

namespace wintools::core
{

/// What a press on the selection rectangle does to it.
///
/// Only the geometric answers live here. Starting a brand new rectangle is the picker's decision,
/// not a place on the old one, so there is no value for it - the caller turns `None` into "start
/// over" itself.
enum class SelectionGrab : unsigned char
{
    None,
    /// Carry the whole rectangle: the size stays, the position follows.
    Move,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

/// The eight grips, in device pixels. Nine is about the smallest square that still reads as a
/// handle; the reaches below are more forgiving than the square itself, because hitting a 9 px
/// target with a mouse is a different task from seeing it.
inline constexpr int kSelectionHandleSize = 9;

/// How far from a frame line a press still grabs that line.
///
/// The whole edge is a target, not just the square at its middle: the squares are what the user
/// aims at, the line is what they reach for when they want to move one side.
inline constexpr int kSelectionEdgeReach = 5;

/// Corners get the whole handle square plus the reach, and win over the edges: a corner is what a
/// user goes for when they want to change two sides at once.
inline constexpr int kSelectionCornerReach = kSelectionHandleSize;

/// True on the frame line and inside it - the area a double click confirms from.
///
/// Inclusive on all four sides, unlike `PtInRect`, because the frame is drawn centred on the
/// boundary and a click that lands on the line is a click on the selection.
[[nodiscard]] bool SelectionHit(const RECT& box, POINT at);

/// Which grip a press at `at` takes, or `None` when it is away from the rectangle.
///
/// The reaches shrink for tiny selections: the smallest usable one is a handful of pixels across,
/// where an unclamped 9 px corner rule would cover it completely and carrying the rectangle would
/// become impossible.
[[nodiscard]] SelectionGrab SelectionGrabAt(const RECT& box, POINT at);

} // namespace wintools::core
