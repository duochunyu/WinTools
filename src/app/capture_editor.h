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

/// Opens the annotation editor on a finished capture, and blocks until it closes.
///
/// The editor owns the whole interaction: draw arrows, boxes, ellipses, freehand strokes and text,
/// undo, then copy, save or accept. It runs a message loop of its own for the same reason the
/// region picker does - the interaction is one gesture, and threading it through the service's
/// message loop would mean every unrelated handler had to know about it.
///
/// Never returns an unconfirmed capture with pixels attached, so a caller that checks only
/// `confirmed` cannot accidentally deliver a picture the user cancelled.
[[nodiscard]] AnnotatedCapture AnnotateCapture(HINSTANCE instance, const CapturedImage& base);

} // namespace wintools::app
