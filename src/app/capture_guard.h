#pragma once

namespace wintools::app::detail
{

/// One capture at a time, shared by the region picker and the annotation editor.
///
/// Both run a modal message loop on the UI thread and both keep their state in a single global, so
/// a second capture starting from inside the first would take that state away and leave the first
/// window deaf: no repaint, no mouse, and no answer to Esc. The user reaches this by pressing the
/// shortcut again, or by opening the tray menu while the picker is up - the picker's own message
/// loop dispatches the request.
inline bool g_captureActive = false;

/// Holds the flag for exactly the scope it lives in, on every return path.
struct CaptureScope
{
    CaptureScope()
    {
        g_captureActive = true;
    }

    ~CaptureScope()
    {
        g_captureActive = false;
    }

    CaptureScope(const CaptureScope&) = delete;
    CaptureScope& operator=(const CaptureScope&) = delete;
};

} // namespace wintools::app::detail
