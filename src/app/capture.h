#pragma once

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace wintools::app
{

/// A screenshot on its way into a note or onto the clipboard: PNG bytes plus the pixel size they
/// decode to.
struct CapturedImage
{
    std::vector<std::uint8_t> png;
    int width{};
    int height{};

    /// The same picture as top-down 32-bit BGRA. Kept because the clipboard takes pixels, not a
    /// file: copying would otherwise mean decoding the PNG that the capture just encoded.
    std::vector<std::uint8_t> bgra;

    /// Where the pixels came from, in virtual-desktop coordinates. Only the annotation editor
    /// reads it, to open over the region the user just selected instead of somewhere else.
    RECT screenRect{};
};

/// Largest edge, in pixels, of a screenshot as it is stored in a note. A full 4K grab is megabytes
/// of PNG and tens of megabytes once hex-encoded into RTF, which would be rewritten to disk on
/// every autosave; a note is a few hundred pixels wide, so nothing is lost by shrinking.
///
/// Only the note path uses this. A screenshot the user asked for is delivered at native
/// resolution - shrinking it before they have decided what to do with it would be a silent loss.
inline constexpr int kCaptureMaxWidth = 960;

/// The frozen desktop a capture was cut from, kept alive after the drag.
///
/// The annotation editor works on this rather than on the rectangle the drag happened to produce:
/// the user can still move or resize the rectangle while they annotate, and the pixels for the new
/// rectangle have to come from the moment they framed, not from a second grab of a screen that has
/// moved on since. The picker owns the GDI objects and destroys them once the editor returns.
struct CaptureFrame
{
    /// The frozen desktop, top-down 32bpp, its own origin at (0,0).
    HDC dc{};
    int width{};
    int height{};

    /// What the user outlined, in frame coordinates.
    RECT selection{};

    /// Where the frame's (0,0) sits in virtual-screen coordinates.
    POINT origin{};
};

/// Releases what a frame holds. Safe on an empty one.
void DestroyCaptureFrame(CaptureFrame& frame);

/// The same drag as PickRegion, but it keeps the frozen screen instead of cropping it.
///
/// Returns false on the same cancels, and leaves `frame` empty when it does.
[[nodiscard]] bool PickFrozen(HINSTANCE instance, CaptureFrame& frame);

/// Copies a rectangle of the frame as top-down 32-bit BGRA.
///
/// Shared by the editor's first crop and by every redraw after the rectangle changes; encoding a
/// PNG here would be wasted work, because the user has not finished deciding what the picture is.
[[nodiscard]] bool CropFrame(const CaptureFrame& frame, const RECT& region, CapturedImage& image);

/// A top-down 32bpp DIB section with its pixel buffer exposed.
///
/// Shared by the picker, the annotation editor and the final render: a second copy of this would
/// be a second place to get the negative height wrong.
[[nodiscard]] HBITMAP CreateTopDownDib(HDC reference, int width, int height, void** bits);

/// What a capture ended as. Cancelling is not a failure: the user pressed Esc, and saying "failed"
/// to someone who changed their mind is its own small bug.
enum class CaptureResult
{
    Cancelled,
    Copied,
    Saved,
    Failed,
    /// A capture was already on screen, so this request did nothing. Not an error: the user
    /// pressed the shortcut twice, or picked the tray command while the picker was up.
    Busy,
};

/// True while a capture - picker or annotation editor - is on screen.
///
/// Both of them run a modal message loop on the UI thread, so a second request is dispatched from
/// inside the first one. There is exactly one selection state and one editor state per process,
/// so letting a second one start would overwrite the first one's state and leave its window deaf:
/// it would stop painting, stop responding to the mouse, and stop answering Esc.
[[nodiscard]] bool CaptureInProgress();

/// What the user did with the screenshot, and where it went when they saved it.
struct CaptureOutcome
{
    CaptureResult result{ CaptureResult::Cancelled };
    std::filesystem::path savedPath;
};

/// Puts a capture on the clipboard as a picture, in both the pixel and the PNG formats.
[[nodiscard]] bool CopyImageToClipboard(const CapturedImage& image);

/// The whole screenshot flow: drag a region, annotate the frozen frame, then copy or save.
///
/// There is one decision in the middle - the final double click - not two: releasing the drag
/// already leaves the user in the annotation editor, with the rectangle still changeable. The
/// editor hands the finished picture to the clipboard unless the user picked a file. A picture the
/// user confirmed but did not dispatch goes to the clipboard as well, because that is the one
/// destination that needs no follow-up question and is what a screenshot is usually for.
[[nodiscard]] CaptureOutcome TakeScreenshot(HINSTANCE instance);

/// Shrinks a capture so it is at most `maxWidth` wide, re-encoding the PNG. A no-op when it
/// already fits.
///
/// The note path needs this rather than a capped picker: the picture is annotated at native
/// resolution - a mark drawn on a half-size picture is a mark drawn on the wrong pixels - and only
/// shrunk on the way into the note, which stores it as hex-encoded RTF and rewrites it on every
/// autosave.
[[nodiscard]] bool ShrinkCapture(CapturedImage& image, int maxWidth);

/// Encodes a rectangle of 32-bit BGRA pixels as a PNG.
///
/// Shared with the note's paste path: RichEdit takes a picture as RTF and nothing else, so anything
/// that arrives on the clipboard as pixels has to be encoded first.
[[nodiscard]] bool EncodePng(
    const void* bits, int width, int height, std::vector<std::uint8_t>& out);

/// The registered "PNG" clipboard format, which screenshot tools publish next to the DIB.
///
/// Registered once: the id is process-wide and never changes. Zero means registration failed.
[[nodiscard]] UINT PngClipboardFormat();

} // namespace wintools::app
