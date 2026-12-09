#pragma once

#include <Windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace wintools::core
{

/// One top-level window that is worth remembering the position of.
///
/// Everything here is captured in the process's own coordinate space, which is DPI-unaware by
/// manifest (no dpiAware entry). That choice is deliberate: it makes every monitor share one
/// logical coordinate system, so a window can be moved between displays with different scaling
/// factors using plain pixel arithmetic. Declaring Per-Monitor V2 would return physical pixels
/// and force a DPI conversion at every boundary, which is where the PowerToys original needed
/// DPIAware::Convert and still had bugs around mixed-DPI arrangements.
struct WindowEntry
{
    HWND handle{};
    std::wstring exePath;
    std::wstring appName;
    std::wstring title;

    /// Restored geometry in screen coordinates.
    ///
    /// For a maximized window this is the rectangle it would shrink to, and for a minimized one
    /// the rectangle it was minimized from. Capturing GetWindowRect for those would store the
    /// maximized frame as the window's "normal" size and leave it stuck full-screen later.
    ///
    /// For a window that is neither, this is the live frame. Aero Snap leaves WINDOWPLACEMENT
    /// untouched, so rcNormalPosition still describes the shape the window had before the snap -
    /// reading it would store a snapped pair as two full-screen windows.
    RECT rect{};
    bool minimized{};
    bool maximized{};

    /// True when the window is in an application's own full-screen mode.
    ///
    /// Such a window is borderless and covers its whole display. It must stay in the enumeration:
    /// it is a real window on the taskbar, and dropping it makes a restore report "not running"
    /// and never touch it. What it cannot do is be *placed* from outside - the app rewrites its
    /// bounds back to the display - so callers have to ask the user before sending its own
    /// full-screen toggle (see PlacementPlan::needsFullscreenExit).
    bool appFullscreen{};
};

/// True when the window is a top-level window in an application's own full-screen mode.
///
/// The test is "borderless, covers its display, and belongs to a class whose full-screen mode is
/// toggled by F11". Nothing in Windows records full screen as a window state - it is what the app
/// does to its own window - so it has to be inferred from what the app leaves behind: the caption
/// and sizing frame are gone, and the frame covers the monitor rather than the work area.
///
/// The class whitelist matters as much as the geometry. The broader rule "any borderless window
/// covering a display" also catches full-screen games and video players, and those deliberately
/// stay out: WinTools only takes a window out of full screen by sending F11, and in a game that
/// key is a command of the game's own. An unnamed class keeps the old behaviour and is dropped as
/// a splash screen, so it never enters a layout at all.
///
/// A minimized full-screen window still answers yes: its style keeps losing the frame, and its
/// restore-down rectangle is the full-screen one, which is exactly the case a user produces by
/// pressing F11 and then minimizing.
[[nodiscard]] bool IsAppFullscreenWindow(HWND window);

/// Every top-level, user-facing window of every other process, in z-order.
///
/// EnumWindows already walks in z-order, so the index within one exe is stable enough to serve
/// as a fallback pairing key.
[[nodiscard]] std::vector<WindowEntry> EnumerateWindows();

/// True when the window looks like something a user would expect to be put back in place.
///
/// Exposed separately from EnumerateWindows so the rules can be reasoned about (and partially
/// tested) without a desktop full of real windows.
[[nodiscard]] bool ShouldManageWindow(HWND window);

namespace detail
{
/// Pure form of the visibility test inside ShouldManageWindow, so the minimized-but-hidden case
/// can be covered without a desktop full of real windows.
[[nodiscard]] bool IsPresentOnScreen(bool hasVisibleStyle, bool isWindowVisible, bool minimized);

/// Pure form of the full-screen test, split out so the borderless-splash and borderless-full-screen
/// cases can be told apart in a test rather than on a live desktop.
///
/// rect is the window's frame in screen coordinates - for a minimized window, its restore-down
/// rectangle, because GetWindowRect reports the icon position instead.
[[nodiscard]] bool LooksLikeAppFullscreen(
    LONG_PTR style, const RECT& rect, const RECT& monitorRect, bool maximized);

/// True when the window class belongs to an application whose full-screen mode is an F11 toggle.
///
/// Split out because it is the one part of the full-screen test that decides whether WinTools may
/// press a key in somebody else's window at all, and it has to be reviewable on its own. Browsers
/// and Electron shells share Chrome_WidgetWin; Firefox uses MozillaWindowClass. Everything else -
/// games, players, emulators - is deliberately not on the list.
[[nodiscard]] bool IsFullscreenToggleClass(std::wstring_view windowClass);
} // namespace detail

/// Full exe path of the process that owns the window, or empty when it cannot be read.
///
/// Fails for elevated processes when we run unelevated; that is a permission reality, not a bug,
/// and such windows are simply left alone.
[[nodiscard]] std::wstring GetProcessPathForWindow(HWND window);

/// The shell's monitor device path ("\\\\?\\DISPLAY#...") that contains the window.
[[nodiscard]] std::wstring GetMonitorPathForWindow(HWND window);

/// Converts an HMONITOR to the same device path form IDesktopWallpaper reports.
[[nodiscard]] std::wstring GetMonitorPath(HMONITOR monitor);

/// True when the window is minimized (IsIconic) / maximized (IsZoomed).
[[nodiscard]] bool IsWindowMinimized(HWND window);
[[nodiscard]] bool IsWindowMaximized(HWND window);

} // namespace wintools::core
