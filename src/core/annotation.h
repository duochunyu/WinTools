#pragma once

#include <Windows.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace wintools::core
{

/// One mark drawn over a screenshot.
enum class AnnotationTool : unsigned char
{
    Arrow = 0,
    Rectangle = 1,
    Ellipse = 2,
    Pen = 3,
    Text = 4,
    /// Pixelates what it covers. The stroke is the brush: its width is how much of the picture one
    /// pass hides, and the pixels underneath are replaced by a coarse version of themselves rather
    /// than by a colour, so a redacted secret cannot be recovered by looking at the edges.
    Mosaic = 5,
};

/// A single mark, in image pixels.
///
/// Plain numbers and points rather than GDI objects: the same value has to be painted, measured
/// for its repaint rectangle, and asserted in a test with no device context in sight.
struct Annotation
{
    AnnotationTool tool{};

    /// 0xRRGGBB, for the same reason NoteTheme stores colours this way - the value travels
    /// through code that has no business knowing what a COLORREF is, and the window translates
    /// once, when it hands the value to GDI.
    std::uint32_t color{ 0xE8453C };
    int strokeWidth{ 3 };

    /// The drag, in image pixels. Text uses `from` as the top-left corner of its line box and
    /// leaves `to` alone.
    POINT from{};
    POINT to{};

    /// Freehand path. Only Pen fills this in.
    std::vector<POINT> points;

    std::wstring text;

    /// Measured size of `text`, kept up to date by the editor as the user types. Stored rather
    /// than recomputed because measuring needs the font, and the font belongs to the window.
    SIZE textExtent{};
};

/// The three corners of the arrow head at `to`, as a filled triangle.
///
/// The head is sized from the stroke instead of being a fixed number: a 2 px hairline under a
/// 30 px head reads as a lollipop, and a 10 px marker under a 12 px head reads as a blob.
[[nodiscard]] std::array<POINT, 3> ArrowHead(POINT from, POINT to, int strokeWidth);

/// True when the drag produced nothing worth keeping.
///
/// A click with no travel, or a pen stroke of one point, would otherwise leave an annotation that
/// paints nothing and silently eats the user's first Ctrl+Z.
[[nodiscard]] bool IsDegenerate(const Annotation& annotation);

/// Everything the annotation can paint on, already grown by the stroke width.
///
/// This is the rectangle the editor invalidates while a mark is being dragged, so moving the mouse
/// across a 4K screenshot repaints a few hundred pixels instead of the whole picture.
[[nodiscard]] RECT AnnotationBounds(const Annotation& annotation);

} // namespace wintools::core
