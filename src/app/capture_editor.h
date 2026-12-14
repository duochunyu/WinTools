#pragma once

#include <Windows.h>

#include <filesystem>

#include "app/capture.h"

namespace wintools::app
{

/// What the user did with a capture in the annotation editor.
struct AnnotatedCapture
{
    /// False when they closed it without accepting: the picture is not handed back.
    bool confirmed{};

    /// The two ways to dispatch a picture without going back to the caller first.
    bool copied{};
    bool saved{};
    std::filesystem::path savedPath;

    /// The annotated picture. Valid when `confirmed` is set.
    CapturedImage image;
};

/// Opens the annotation editor on a frozen frame, and blocks until it closes.
///
/// The editor owns the whole interaction after the drag: draw arrows, boxes, ellipses, freehand
/// strokes, text and mosaic, undo, resize or move the rectangle itself - annotations outside the
/// rectangle are simply not part of the picture - then copy, save or accept. It runs a message loop
/// of its own for the same reason the region picker does - the interaction is one gesture, and
/// threading it through the service's message loop would mean every unrelated handler had to know
/// about it.
///
/// `frame` stays owned by the caller and must outlive the call: the editor crops from it whenever
/// the rectangle changes, which is what lets the area stay editable without grabbing the screen
/// again.
///
/// Never returns an unconfirmed capture with pixels attached, so a caller that checks only
/// `confirmed` cannot accidentally deliver a picture the user cancelled.
[[nodiscard]] AnnotatedCapture AnnotateCapture(HINSTANCE instance, const CaptureFrame& frame);

} // namespace wintools::app
