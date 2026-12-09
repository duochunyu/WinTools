#pragma once

#include <Windows.h>

namespace wintools::platform::win
{

/// Injects a single tap of a virtual key into `window`, focusing it first and handing the focus
/// back to whatever had it.
///
/// Windows has no per-window keyboard injection: SendInput goes to the input queue of the focused
/// window, so the target has to be foreground. SetForegroundWindow alone is refused unless the
/// caller owns the current foreground, so the focus is moved with AttachThreadInput around it.
/// A minimized target is restored first, because an iconic window receives no keystrokes.
///
/// Returns false only when the injection itself failed (for example a UIPI rejection from a target
/// running at a higher integrity level). An app that ignores the key still returns true - only the
/// caller can tell whether the app acted.
bool TapKeyWhileFocused(HWND window, WORD virtualKey);

} // namespace wintools::platform::win
