#include "app/capture.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <utility>

#include <windowsx.h>
#include <wincodec.h>

#include "app/capture_editor.h"
#include "app/capture_guard.h"
#include "platform/win/com.h"
#include "platform/win/wic.h"
#include "util/i18n.h"
#include "util/log.h"
#include "util/path.h"
#include "util/text.h"

namespace wintools::app
{

namespace
{

constexpr wchar_t kOverlayClass[] = L"WinTools.Capture.3a91f0d2";

constexpr COLORREF kAccent = RGB(0xE8, 0xC0, 0x6A);
constexpr COLORREF kLabelInk = RGB(0x1A, 0x1A, 0x1E);

/// Brightness of everything the selection does not cover, in 1/256ths. The selected rectangle keeps
/// the original frame, so what the user is about to capture is never tinted.
constexpr unsigned kScrim = 150;

/// Below this, the drag is a click that was meant to cancel, not a selection.
constexpr int kMinimumDrag = 8;

RECT Normalise(POINT from, POINT to)
{
    return RECT{ std::min(from.x, to.x), std::min(from.y, to.y), std::max(from.x, to.x),
        std::max(from.y, to.y) };
}

int RegionWidth(const RECT& rect)
{
    return rect.right - rect.left;
}

int RegionHeight(const RECT& rect)
{
    return rect.bottom - rect.top;
}

/// GDI leaves the alpha byte at zero, and a PNG that says "fully transparent" is a note with a hole
/// in it. A screenshot is opaque by definition, so the byte is set here rather than carrying a
/// premultiplied format through the encoder.
void MakeOpaque(void* bits, int width, int height)
{
    auto* pixels = static_cast<std::uint32_t*>(bits);
    const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    for (std::size_t index = 0; index < count; ++index)
    {
        pixels[index] |= 0xFF000000u;
    }
}

/// Copies the screen into a top-down 32bpp DIB.
///
/// CAPTUREBLT is required: without it the blit misses layered windows, and the thing being
/// captured is usually a video, a game or, in this project's own case, a widget.
HBITMAP GrabToDib(HDC screen, int x, int y, int width, int height, void** bits)
{
    const HBITMAP bitmap = CreateTopDownDib(screen, width, height, bits);
    if (bitmap == nullptr)
    {
        return nullptr;
    }

    const HDC memory = ::CreateCompatibleDC(screen);
    const HGDIOBJ old = ::SelectObject(memory, bitmap);

    const BOOL ok = ::BitBlt(
        memory, 0, 0, width, height, screen, x, y, SRCCOPY | static_cast<DWORD>(CAPTUREBLT));

    ::SelectObject(memory, old);
    ::DeleteDC(memory);

    if (!ok)
    {
        ::DeleteObject(bitmap);
        return nullptr;
    }

    MakeOpaque(*bits, width, height);
    return bitmap;
}

/// Shrinks a DIB in place when it is wider than maxWidth, keeping the aspect ratio.
HBITMAP ScaleDown(HDC screen, HBITMAP source, void* sourceBits, int width, int height, int maxWidth,
    void** bits, int& outWidth, int& outHeight)
{
    if (maxWidth <= 0 || width <= maxWidth)
    {
        *bits = sourceBits;
        outWidth = width;
        outHeight = height;
        return source;
    }

    const double factor = static_cast<double>(maxWidth) / width;
    outWidth = maxWidth;
    outHeight = std::max(1, static_cast<int>(std::lround(height * factor)));

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = outWidth;
    info.bmiHeader.biHeight = -outHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    const HBITMAP scaled = ::CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (scaled == nullptr)
    {
        *bits = sourceBits;
        outWidth = width;
        outHeight = height;
        return source;
    }

    const HDC sourceDc = ::CreateCompatibleDC(screen);
    const HGDIOBJ oldSource = ::SelectObject(sourceDc, source);

    const HDC targetDc = ::CreateCompatibleDC(screen);
    const HGDIOBJ oldTarget = ::SelectObject(targetDc, scaled);

    // HALFTONE rather than COLORONCOLOR: a screenshot shrunk by a third keeps its text legible
    // with a box filter, and turns to aliased mush without one.
    ::SetStretchBltMode(targetDc, HALFTONE);
    ::SetBrushOrgEx(targetDc, 0, 0, nullptr);
    ::StretchBlt(targetDc, 0, 0, outWidth, outHeight, sourceDc, 0, 0, width, height, SRCCOPY);

    ::SelectObject(targetDc, oldTarget);
    ::SelectObject(sourceDc, oldSource);
    ::DeleteDC(targetDc);
    ::DeleteDC(sourceDc);

    auto* pixels32 = static_cast<std::uint32_t*>(pixels);
    const auto count = static_cast<std::size_t>(outWidth) * outHeight;
    for (std::size_t index = 0; index < count; ++index)
    {
        pixels32[index] |= 0xFF000000u;
    }

    ::DeleteObject(source);

    *bits = pixels;
    return scaled;
}

bool EncodePngBits(void* bits, int width, int height, std::vector<std::uint8_t>& out)
{
    IWICImagingFactory* const factory = platform::GetWicFactory();
    if (factory == nullptr)
    {
        util::LogError(L"screen capture: WIC is unavailable");
        return false;
    }

    const UINT stride = static_cast<UINT>(width) * 4;
    platform::ComPtr<IWICBitmap> bitmap;
    HRESULT hr = factory->CreateBitmapFromMemory(static_cast<UINT>(width),
        static_cast<UINT>(height), GUID_WICPixelFormat32bppBGRA, stride,
        stride * static_cast<UINT>(height), static_cast<BYTE*>(bits),
        bitmap.GetAddressOf());
    if (FAILED(hr))
    {
        util::LogError(L"screen capture: CreateBitmapFromMemory failed, {}", util::FormatHresult(hr));
        return false;
    }

    platform::ComPtr<IStream> stream;
    hr = ::CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf());
    if (FAILED(hr))
    {
        util::LogError(L"screen capture: CreateStreamOnHGlobal failed, {}", util::FormatHresult(hr));
        return false;
    }

    platform::ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    if (FAILED(hr))
    {
        util::LogError(L"screen capture: no PNG encoder, {}", util::FormatHresult(hr));
        return false;
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr))
    {
        return false;
    }

    platform::ComPtr<IWICBitmapFrameEncode> frame;
    platform::ComPtr<IPropertyBag2> properties;
    hr = encoder->CreateNewFrame(frame.GetAddressOf(), properties.GetAddressOf());
    if (FAILED(hr))
    {
        return false;
    }

    hr = frame->Initialize(properties.Get());
    if (FAILED(hr))
    {
        return false;
    }

    hr = frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height));
    if (FAILED(hr))
    {
        return false;
    }

    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&format);
    if (FAILED(hr))
    {
        return false;
    }

    hr = frame->WriteSource(bitmap.Get(), nullptr);
    if (FAILED(hr))
    {
        return false;
    }

    hr = frame->Commit();
    if (FAILED(hr))
    {
        return false;
    }

    hr = encoder->Commit();
    if (FAILED(hr))
    {
        return false;
    }

    HGLOBAL memory = nullptr;
    hr = ::GetHGlobalFromStream(stream.Get(), &memory);
    if (FAILED(hr) || memory == nullptr)
    {
        return false;
    }

    const SIZE_T size = ::GlobalSize(memory);
    const void* data = ::GlobalLock(memory);
    if (data == nullptr || size == 0)
    {
        ::GlobalUnlock(memory);
        return false;
    }

    const auto* bytes = static_cast<const std::uint8_t*>(data);
    out.assign(bytes, bytes + size);

    ::GlobalUnlock(memory);
    return true;
}

/// The frozen screen the selector works on: the frame to cut from, and the same frame dimmed
/// everywhere the selection is not.
///
/// Freezing is what lets the overlay be an ordinary window, and an ordinary window is the only kind
/// that can receive the drag. The first version of this file keyed the overlay transparent instead
/// and therefore shipped a selector that nothing could click on: with LWA_COLORKEY the keyed pixels
/// are click-through, so every mouse event went to whatever was underneath.
struct Backdrop
{
    HBITMAP bright{};
    HBITMAP dim{};
    HDC brightDc{};
    HDC dimDc{};
    int width{};
    int height{};
};

void DestroyBackdrop(Backdrop& backdrop)
{
    // The bitmaps are still selected into their DCs; deleting the DC first is what releases them.
    if (backdrop.brightDc != nullptr)
    {
        ::DeleteDC(backdrop.brightDc);
        backdrop.brightDc = nullptr;
    }

    if (backdrop.dimDc != nullptr)
    {
        ::DeleteDC(backdrop.dimDc);
        backdrop.dimDc = nullptr;
    }

    if (backdrop.bright != nullptr)
    {
        ::DeleteObject(backdrop.bright);
        backdrop.bright = nullptr;
    }

    if (backdrop.dim != nullptr)
    {
        ::DeleteObject(backdrop.dim);
        backdrop.dim = nullptr;
    }
}

bool BuildBackdrop(int x, int y, int width, int height, Backdrop& backdrop)
{
    const HDC screen = ::GetDC(nullptr);
    if (screen == nullptr)
    {
        return false;
    }

    void* brightBits = nullptr;
    void* dimBits = nullptr;

    backdrop.bright = GrabToDib(screen, x, y, width, height, &brightBits);
    if (backdrop.bright != nullptr)
    {
        backdrop.dim = CreateTopDownDib(screen, width, height, &dimBits);
    }

    if (backdrop.bright == nullptr || backdrop.dim == nullptr
        || (backdrop.brightDc = ::CreateCompatibleDC(screen)) == nullptr
        || (backdrop.dimDc = ::CreateCompatibleDC(screen)) == nullptr)
    {
        ::ReleaseDC(nullptr, screen);
        DestroyBackdrop(backdrop);
        util::LogError(L"screen capture: BitBlt failed at ({}, {}) {}x{}", x, y, width, height);
        return false;
    }

    backdrop.width = width;
    backdrop.height = height;

    ::SelectObject(backdrop.brightDc, backdrop.bright);
    ::SelectObject(backdrop.dimDc, backdrop.dim);
    ::BitBlt(backdrop.dimDc, 0, 0, width, height, backdrop.brightDc, 0, 0, SRCCOPY);

    // Dimmed once, here, rather than per frame: the scrim never changes, so painting it is one
    // BitBlt of one rectangle however the user drags.
    auto* pixels = static_cast<std::uint32_t*>(dimBits);
    const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    for (std::size_t index = 0; index < count; ++index)
    {
        const std::uint32_t pixel = pixels[index];
        const std::uint32_t blue = ((pixel & 0xFFu) * kScrim) >> 8;
        const std::uint32_t green = (((pixel >> 8) & 0xFFu) * kScrim) >> 8;
        const std::uint32_t red = (((pixel >> 16) & 0xFFu) * kScrim) >> 8;
        pixels[index] = 0xFF000000u | (red << 16) | (green << 8) | blue;
    }

    ::ReleaseDC(nullptr, screen);
    return true;
}

/// Cuts the selected rectangle out of the frozen frame and encodes it.
///
/// No second grab of the screen: what the user outlined is what was on screen when the selection
/// started, which is also what they were looking at while they dragged it.
bool CropToPng(const Backdrop& backdrop, const RECT& region, int maxWidth, CapturedImage& image)
{
    const int width = RegionWidth(region);
    const int height = RegionHeight(region);
    if (width <= 0 || height <= 0)
    {
        return false;
    }

    void* bits = nullptr;
    HBITMAP crop = CreateTopDownDib(backdrop.brightDc, width, height, &bits);
    if (crop == nullptr)
    {
        return false;
    }

    const HDC memory = ::CreateCompatibleDC(backdrop.brightDc);
    const HGDIOBJ old = ::SelectObject(memory, crop);
    ::BitBlt(memory, 0, 0, width, height, backdrop.brightDc, region.left, region.top, SRCCOPY);
    ::SelectObject(memory, old);
    ::DeleteDC(memory);

    int finalWidth = width;
    int finalHeight = height;
    void* finalBits = nullptr;
    crop = ScaleDown(backdrop.brightDc, crop, bits, width, height, maxWidth, &finalBits, finalWidth,
        finalHeight);

    const bool ok = EncodePngBits(finalBits, finalWidth, finalHeight, image.png);
    if (ok)
    {
        image.width = finalWidth;
        image.height = finalHeight;

        // Kept alongside the PNG so the clipboard does not have to decode what this line just
        // encoded. The pixels belong to the bitmap above and die with it, hence the copy.
        const std::size_t stride = static_cast<std::size_t>(finalWidth) * 4;
        const std::size_t bytes = stride * static_cast<std::size_t>(finalHeight);
        const auto* pixels = static_cast<const std::uint8_t*>(finalBits);
        image.bgra.assign(pixels, pixels + bytes);
    }

    ::DeleteObject(crop);
    return ok;
}

/// What the pointer is doing to the rectangle.
enum class Grab
{
    None,
    /// A fresh rubber band.
    New,
    /// Carrying the whole rectangle.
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

/// The rectangle selector. One instance at a time, so the window procedure can find it.
struct SelectionState
{
    RECT rect{};
    RECT grabbed{};   // the rectangle as it was when the drag started
    POINT origin{};
    POINT anchor{};
    Grab grab{ Grab::None };
    /// False until the first drag has produced something worth adjusting.
    bool adjustable{};
    bool finished{};
    bool cancelled{ true };
    HWND window{};
    const Backdrop* backdrop{};
};

/// The eight grips on the frame. Nine pixels is about the smallest square that still reads as a
/// handle; the hit test below is more forgiving than the square itself, because hitting a 9 px
/// target with a mouse is a different task from seeing it.
constexpr int kHandleSize = 9;
constexpr int kHandleReach = kHandleSize / 2 + 3;

POINT HandleCentre(const RECT& box, Grab grab)
{
    int x = box.left;
    if (grab == Grab::Right || grab == Grab::TopRight || grab == Grab::BottomRight)
    {
        x = box.right;
    }
    else if (grab == Grab::Top || grab == Grab::Bottom)
    {
        x = (box.left + box.right) / 2;
    }

    int y = box.top;
    if (grab == Grab::Bottom || grab == Grab::BottomLeft || grab == Grab::BottomRight)
    {
        y = box.bottom;
    }
    else if (grab == Grab::Left || grab == Grab::Right)
    {
        y = (box.top + box.bottom) / 2;
    }

    return POINT{ x, y };
}

Grab GrabAt(const RECT& box, POINT at)
{
    // Corners first: they overlap the edge handles at the ends of a small selection, and the corner
    // is the one the user is aiming at when they go for a corner.
    constexpr Grab kCorners[] = { Grab::TopLeft, Grab::TopRight, Grab::BottomLeft,
        Grab::BottomRight };
    for (const Grab grab : kCorners)
    {
        const POINT centre = HandleCentre(box, grab);
        if (std::abs(at.x - centre.x) <= kHandleReach && std::abs(at.y - centre.y) <= kHandleReach)
        {
            return grab;
        }
    }

    constexpr Grab kEdges[] = { Grab::Left, Grab::Right, Grab::Top, Grab::Bottom };
    for (const Grab grab : kEdges)
    {
        const POINT centre = HandleCentre(box, grab);
        if (std::abs(at.x - centre.x) <= kHandleReach && std::abs(at.y - centre.y) <= kHandleReach)
        {
            return grab;
        }
    }

    if (at.x > box.left && at.x < box.right && at.y > box.top && at.y < box.bottom)
    {
        return Grab::Move;
    }

    return Grab::None;
}

LPWSTR CursorFor(Grab grab)
{
    switch (grab)
    {
        case Grab::Left:
        case Grab::Right:
            return IDC_SIZEWE;
        case Grab::Top:
        case Grab::Bottom:
            return IDC_SIZENS;
        case Grab::TopLeft:
        case Grab::BottomRight:
            return IDC_SIZENWSE;
        case Grab::TopRight:
        case Grab::BottomLeft:
            return IDC_SIZENESW;
        case Grab::Move:
            return IDC_SIZEALL;
        default:
            return IDC_CROSS;
    }
}

// A frame is a 2 px pen plus a label that can sit above the selection and be wider than it. The
// rectangle we dirty on each move is the union of the old and the new selection, grown enough to
// carry both frames - still a few thousand pixels instead of the whole virtual desktop.
constexpr int kFrameMarginX = 160;
constexpr int kFrameMarginY = 56;

RECT FrameDamage(const RECT& oldSelection, const RECT& newSelection)
{
    RECT dirty{};
    if (::IsRectEmpty(&oldSelection))
    {
        dirty = newSelection;
    }
    else if (::IsRectEmpty(&newSelection))
    {
        dirty = oldSelection;
    }
    else
    {
        ::UnionRect(&dirty, &oldSelection, &newSelection);
    }

    ::InflateRect(&dirty, kFrameMarginX, kFrameMarginY);
    return dirty;
}

SelectionState* g_selection = nullptr;

void DrawLabel(HDC dc, const RECT& selection)
{
    const int width = RegionWidth(selection);
    const int height = RegionHeight(selection);
    if (width < kMinimumDrag || height < kMinimumDrag)
    {
        return;
    }

    // The size and the way out, in one strip: after the first drag the rectangle is already usable,
    // and a hint that only appears in a help file is a hint nobody reads.
    const std::wstring text =
        util::i18n::Format(L"{} × {}   ·   {}   ·   {}", width, height,
            util::i18n::Text(L"拖动边角调整"), util::i18n::Text(L"双击或回车确认"));

    HDC measure = dc;
    const HGDIOBJ oldFont = ::SelectObject(measure, ::GetStockObject(DEFAULT_GUI_FONT));
    SIZE extent{};
    ::GetTextExtentPoint32W(measure, text.c_str(), static_cast<int>(text.size()), &extent);

    const int padding = 8;
    const int boxWidth = static_cast<int>(extent.cx) + padding * 2;
    const int boxHeight = static_cast<int>(extent.cy) + padding;

    // Above the selection when there is room, inside it when the selection is against the top edge
    // of the screen - a label that runs off the screen is worse than one that covers a few pixels.
    int left = selection.left;
    int top = selection.top - boxHeight - 6;
    if (top < 0)
    {
        top = selection.top + 6;
    }

    RECT box{ left, top, left + boxWidth, top + boxHeight };
    const HBRUSH brush = ::CreateSolidBrush(kAccent);
    ::FillRect(dc, &box, brush);
    ::DeleteObject(brush);

    ::SetBkMode(dc, TRANSPARENT);
    ::SetTextColor(dc, kLabelInk);
    RECT textBox = box;
    textBox.left += padding;
    ::DrawTextW(dc, text.c_str(), -1, &textBox, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    ::SelectObject(measure, oldFont);
}

void DrawHandles(HDC dc, const RECT& selection)
{
    constexpr Grab kAll[] = { Grab::TopLeft, Grab::Top, Grab::TopRight, Grab::Right, Grab::BottomRight,
        Grab::Bottom, Grab::BottomLeft, Grab::Left };

    const HBRUSH fill = ::CreateSolidBrush(kAccent);
    const HPEN edge = ::CreatePen(PS_SOLID, 1, RGB(0x1A, 0x1A, 0x1E));
    const HGDIOBJ oldBrush = ::SelectObject(dc, fill);
    const HGDIOBJ oldPen = ::SelectObject(dc, edge);

    for (const Grab grab : kAll)
    {
        const POINT centre = HandleCentre(selection, grab);
        RECT handle{ centre.x - kHandleSize / 2, centre.y - kHandleSize / 2,
            centre.x + kHandleSize / 2, centre.y + kHandleSize / 2 };
        ::Rectangle(dc, handle.left, handle.top, handle.right, handle.bottom);
    }

    ::SelectObject(dc, oldPen);
    ::SelectObject(dc, oldBrush);
    ::DeleteObject(edge);
    ::DeleteObject(fill);
}

LRESULT CALLBACK OverlayProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    SelectionState* state = g_selection;

    switch (message)
    {
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT && state != nullptr && state->adjustable)
            {
                POINT cursor{};
                ::GetCursorPos(&cursor);
                ::ScreenToClient(window, &cursor);
                ::SetCursor(::LoadCursorW(nullptr, CursorFor(GrabAt(state->rect, cursor))));
                return TRUE;
            }
            ::SetCursor(::LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;

        case WM_LBUTTONDOWN:
            if (state == nullptr)
            {
                return 0;
            }
            {
                const POINT here{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                const RECT previous = state->rect;

                // A press on a grip resizes; a press inside carries the rectangle; anywhere else
                // starts over, which is what a user does after selecting the wrong window.
                state->grab = state->adjustable ? GrabAt(state->rect, here) : Grab::New;
                if (state->grab == Grab::None)
                {
                    state->grab = Grab::New;
                }

                state->anchor = here;
                state->grabbed = state->rect;

                if (state->grab == Grab::New)
                {
                    state->adjustable = false;
                    state->rect = RECT{ here.x, here.y, here.x, here.y };
                }

                ::SetCapture(window);
                const RECT dirty = FrameDamage(previous, state->rect);
                ::InvalidateRect(window, &dirty, FALSE);
            }
            return 0;

        case WM_MOUSEMOVE:
            if (state == nullptr || state->grab == Grab::None)
            {
                return 0;
            }
            {
                const POINT here{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                const RECT previous = state->rect;

                RECT limits{ 0, 0, 0, 0 };
                if (state->backdrop != nullptr)
                {
                    limits = RECT{ 0, 0, state->backdrop->width, state->backdrop->height };
                }

                switch (state->grab)
                {
                    case Grab::New:
                        state->rect = Normalise(state->anchor, here);
                        break;

                    case Grab::Move:
                    {
                        const int dx = here.x - state->anchor.x;
                        const int dy = here.y - state->anchor.y;
                        RECT moved = state->grabbed;
                        ::OffsetRect(&moved, dx, dy);
                        // Pushed back inside rather than clamped edge by edge, so the rectangle
                        // keeps its size when it hits the side of the screen.
                        if (moved.left < limits.left)
                        {
                            ::OffsetRect(&moved, limits.left - moved.left, 0);
                        }
                        if (moved.top < limits.top)
                        {
                            ::OffsetRect(&moved, 0, limits.top - moved.top);
                        }
                        if (moved.right > limits.right)
                        {
                            ::OffsetRect(&moved, limits.right - moved.right, 0);
                        }
                        if (moved.bottom > limits.bottom)
                        {
                            ::OffsetRect(&moved, 0, limits.bottom - moved.bottom);
                        }
                        state->rect = moved;
                        break;
                    }

                    default:
                    {
                        RECT box = state->grabbed;
                        if (state->grab == Grab::Left || state->grab == Grab::TopLeft
                            || state->grab == Grab::BottomLeft)
                        {
                            box.left = std::min(here.x, box.right - kMinimumDrag);
                        }
                        if (state->grab == Grab::Right || state->grab == Grab::TopRight
                            || state->grab == Grab::BottomRight)
                        {
                            box.right = std::max(here.x, box.left + kMinimumDrag);
                        }
                        if (state->grab == Grab::Top || state->grab == Grab::TopLeft
                            || state->grab == Grab::TopRight)
                        {
                            box.top = std::min(here.y, box.bottom - kMinimumDrag);
                        }
                        if (state->grab == Grab::Bottom || state->grab == Grab::BottomLeft
                            || state->grab == Grab::BottomRight)
                        {
                            box.bottom = std::max(here.y, box.top + kMinimumDrag);
                        }

                        box.left = std::max(box.left, limits.left);
                        box.top = std::max(box.top, limits.top);
                        box.right = std::min(box.right, limits.right);
                        box.bottom = std::min(box.bottom, limits.bottom);
                        state->rect = box;
                        break;
                    }
                }

                const RECT dirty = FrameDamage(previous, state->rect);
                ::InvalidateRect(window, &dirty, FALSE);
            }
            return 0;

        case WM_LBUTTONUP:
            if (state == nullptr || state->grab == Grab::None)
            {
                return 0;
            }
            state->grab = Grab::None;
            ::ReleaseCapture();

            // A rectangle that is too small to be anything but a stray click drops back to nothing
            // and the user starts over, rather than being handed a two-pixel capture.
            state->adjustable = RegionWidth(state->rect) >= kMinimumDrag
                && RegionHeight(state->rect) >= kMinimumDrag;
            if (!state->adjustable)
            {
                state->rect = RECT{};
            }
            ::InvalidateRect(window, nullptr, FALSE);
            return 0;

        case WM_LBUTTONDBLCLK:
            // Double-click confirms. The pair of single clicks before it is harmless: with nothing
            // selected they leave an empty rectangle, which is exactly the state this returns to.
            if (state != nullptr && state->adjustable)
            {
                state->cancelled = false;
                state->finished = true;
            }
            return 0;

        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
            if (state != nullptr)
            {
                state->cancelled = true;
                state->finished = true;
            }
            return 0;

        case WM_KEYDOWN:
            if (state == nullptr)
            {
                return 0;
            }
            if (wparam == VK_ESCAPE)
            {
                state->cancelled = true;
                state->finished = true;
            }
            else if (wparam == VK_RETURN && state->adjustable)
            {
                state->cancelled = false;
                state->finished = true;
            }
            return 0;

        case WM_ERASEBKGND:
            // Everything is repainted in WM_PAINT; letting the default erase run would flash the
            // desktop white on every mouse move.
            return 1;

        case WM_PAINT:
            {
                PAINTSTRUCT paint{};
                const HDC dc = ::BeginPaint(window, &paint);

                // Only the rectangle the system says went stale. On a three-monitor desktop the
                // full frame is 3840x2640 - about 40 MB copied for every mouse move. That was the
                // flicker: the blit simply could not keep up with the pointer, and frames tore.
                // Everything outside the selection never changes, so it is painted once when the
                // window first appears and left alone afterwards.
                const RECT& clip = paint.rcPaint;
                const int clipWidth = clip.right - clip.left;
                const int clipHeight = clip.bottom - clip.top;

                if (state != nullptr && state->backdrop != nullptr && clipWidth > 0
                    && clipHeight > 0)
                {
                    const Backdrop& backdrop = *state->backdrop;
                    ::BitBlt(dc, clip.left, clip.top, clipWidth, clipHeight, backdrop.dimDc,
                        clip.left, clip.top, SRCCOPY);

                    const RECT& selection = state->rect;
                    if (RegionWidth(selection) > 0 && RegionHeight(selection) > 0)
                    {
                        // The selection keeps the untouched frame: the user has to see exactly
                        // the pixels they are about to keep, not a tinted version of them.
                        RECT bright = clip;
                        if (::IntersectRect(&bright, &clip, &selection) != FALSE)
                        {
                            ::BitBlt(dc, bright.left, bright.top, bright.right - bright.left,
                                bright.bottom - bright.top, backdrop.brightDc, bright.left,
                                bright.top, SRCCOPY);
                        }

                        const HPEN pen = ::CreatePen(PS_SOLID, 2, kAccent);
                        const HGDIOBJ oldPen = ::SelectObject(dc, pen);
                        const HGDIOBJ oldBrush = ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));
                        ::Rectangle(dc, selection.left, selection.top, selection.right,
                            selection.bottom);
                        ::SelectObject(dc, oldBrush);
                        ::SelectObject(dc, oldPen);
                        ::DeleteObject(pen);

                        DrawLabel(dc, selection);

                        if (state->adjustable && state->grab != Grab::New)
                        {
                            DrawHandles(dc, selection);
                        }
                    }
                }

                ::EndPaint(window, &paint);
            }
            return 0;

        case WM_DESTROY:
            if (state != nullptr)
            {
                state->window = nullptr;
            }
            return 0;

        default:
            break;
    }

    return ::DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

bool CaptureInProgress()
{
    return detail::g_captureActive;
}

HBITMAP CreateTopDownDib(HDC reference, int width, int height, void** bits)
{
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    // Negative height: a top-down DIB, which is the row order WIC's BGRA format and the clipboard
    // both expect. Getting this sign wrong produces a picture that is merely upside down, which is
    // exactly the kind of bug that survives a quick look.
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    const HBITMAP bitmap = ::CreateDIBSection(reference, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (bitmap == nullptr || pixels == nullptr)
    {
        if (bitmap != nullptr)
        {
            ::DeleteObject(bitmap);
        }
        return nullptr;
    }

    *bits = pixels;
    return bitmap;
}

bool EncodePng(const void* bits, int width, int height, std::vector<std::uint8_t>& out)
{
    // const_cast, not a copy: WIC reads the buffer and promises not to write to it, but its API
    // predates const and still asks for a non-const pointer.
    return EncodePngBits(const_cast<void*>(bits), width, height, out);
}

bool PickRegion(HINSTANCE instance, CapturedImage& image, int maxWidth)
{
    if (detail::g_captureActive)
    {
        util::LogWarn(L"screen capture: a selection is already on screen, ignoring this request");
        return false;
    }

    const detail::CaptureScope scope;

    const int originX = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int originY = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (width <= 0 || height <= 0)
    {
        return false;
    }

    // Snapshot first, overlay second, so the frame being selected from has no overlay in it.
    Backdrop backdrop;
    if (!BuildBackdrop(originX, originY, width, height, backdrop))
    {
        return false;
    }

    static bool registered = false;
    if (!registered)
    {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        // CS_DBLCLKS: without it a double click arrives as two separate presses and the "confirm
        // with a double click" shortcut never fires.
        windowClass.style = CS_DBLCLKS;
        windowClass.lpfnWndProc = &OverlayProc;
        windowClass.hInstance = instance;
        windowClass.hCursor = ::LoadCursorW(nullptr, IDC_CROSS);
        windowClass.lpszClassName = kOverlayClass;

        if (::RegisterClassExW(&windowClass) == 0
            && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            util::LogError(L"screen capture: cannot register the overlay class");
            return false;
        }

        registered = true;
    }

    SelectionState state;
    state.backdrop = &backdrop;
    g_selection = &state;

    // No WS_EX_LAYERED, no colour key, no WS_EX_TRANSPARENT: the overlay is an ordinary opaque
    // window showing a frozen frame, which is the only arrangement that both looks right and
    // receives the mouse.
    const HWND overlay = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kOverlayClass, L"",
        WS_POPUP, originX, originY, width, height, nullptr, nullptr, instance, nullptr);

    if (overlay == nullptr)
    {
        g_selection = nullptr;
        DestroyBackdrop(backdrop);
        util::LogError(L"screen capture: cannot create the overlay");
        return false;
    }

    state.window = overlay;

    // Paint the frozen frame synchronously before the compositor presents the window. ShowWindow
    // alone leaves one frame on screen with no pixels in it, which reads as a single bright flash
    // at the start of every capture.
    ::ShowWindow(overlay, SW_SHOWNOACTIVATE);
    ::UpdateWindow(overlay);
    ::SetForegroundWindow(overlay);
    ::SetFocus(overlay);

    // A modal-ish loop of its own: the selection is a single gesture, and letting it interleave
    // with the rest of the app's messages would mean every other handler had to know about it.
    MSG message{};
    while (!state.finished && ::GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }

    ::ReleaseCapture();

    const RECT selection = state.rect;
    const bool cancelled = state.cancelled;

    ::DestroyWindow(overlay);
    g_selection = nullptr;

    const bool ok = !cancelled && CropToPng(backdrop, selection, maxWidth, image);
    DestroyBackdrop(backdrop);

    if (ok)
    {
        // The backdrop was grabbed from the virtual screen's origin, so the selection has to be
        // shifted back into screen coordinates before anyone tries to put a window on it.
        image.screenRect = RECT{ originX + selection.left, originY + selection.top,
            originX + selection.right, originY + selection.bottom };
    }

    return ok;
}

UINT PngClipboardFormat()
{
    static const UINT id = ::RegisterClipboardFormatW(L"PNG");
    return id;
}

/// Puts a capture on the clipboard as a picture.
///
/// Two formats, because the receiving program chooses: CF_DIB for everything that pastes pixels -
/// Word, Paint, most chat clients - and the registered "PNG" format for the ones that would rather
/// have a real image. Both are built from the same pixels here instead of from `image.png`, because
/// a screenshot is opaque and the alpha byte has to say so: an image that claims to be transparent
/// pastes as nothing at all in the programs that honour it.
bool CopyImageToClipboard(const CapturedImage& image)
{
    if (image.bgra.empty() || image.width <= 0 || image.height <= 0)
    {
        return false;
    }

    std::vector<std::uint8_t> pixels = image.bgra;
    for (std::size_t index = 3; index < pixels.size(); index += 4)
    {
        pixels[index] = 0xFF;
    }

    const std::size_t bytes = static_cast<std::size_t>(image.width) * 4
        * static_cast<std::size_t>(image.height);
    const std::size_t dibSize = sizeof(BITMAPINFOHEADER) + bytes;

    HGLOBAL dib = ::GlobalAlloc(GMEM_MOVEABLE, dibSize);
    if (dib == nullptr)
    {
        util::LogError(L"screen capture: cannot allocate the clipboard bitmap");
        return false;
    }

    auto* memory = static_cast<std::uint8_t*>(::GlobalLock(dib));
    if (memory == nullptr)
    {
        ::GlobalFree(dib);
        return false;
    }

    BITMAPINFOHEADER header{};
    header.biSize = sizeof(BITMAPINFOHEADER);
    header.biWidth = image.width;
    header.biHeight = -image.height;   // top-down, which is the order the pixels are already in
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    header.biSizeImage = static_cast<DWORD>(bytes);
    std::memcpy(memory, &header, sizeof(header));
    std::memcpy(memory + sizeof(header), pixels.data(), bytes);
    ::GlobalUnlock(dib);

    std::vector<std::uint8_t> png;
    HGLOBAL picture = nullptr;
    if (EncodePngBits(pixels.data(), image.width, image.height, png) && !png.empty())
    {
        picture = ::GlobalAlloc(GMEM_MOVEABLE, png.size());
        if (picture != nullptr)
        {
            if (void* target = ::GlobalLock(picture))
            {
                std::memcpy(target, png.data(), png.size());
                ::GlobalUnlock(picture);
            }
        }
    }

    bool ok = false;
    if (::OpenClipboard(nullptr) == FALSE)
    {
        util::LogError(L"screen capture: the clipboard is locked by another program");
    }
    else
    {
        ::EmptyClipboard();

        // SetClipboardData takes ownership on success only, which is why the handles are dropped
        // as soon as each call reports one - freeing them afterwards would free the clipboard's
        // own memory.
        if (::SetClipboardData(CF_DIB, dib) != nullptr)
        {
            dib = nullptr;
            ok = true;
        }

        if (picture != nullptr && ::SetClipboardData(PngClipboardFormat(), picture) != nullptr)
        {
            picture = nullptr;
        }

        ::CloseClipboard();
    }

    if (dib != nullptr)
    {
        ::GlobalFree(dib);
    }

    if (picture != nullptr)
    {
        ::GlobalFree(picture);
    }

    if (ok)
    {
        util::LogInfo(L"capture copied to the clipboard, {}x{}", image.width, image.height);
    }

    return ok;
}

CaptureOutcome TakeScreenshot(HINSTANCE instance)
{
    CaptureOutcome outcome;

    if (CaptureInProgress())
    {
        outcome.result = CaptureResult::Busy;
        return outcome;
    }

    // Native resolution: the picture is going to be pasted or saved somewhere the user cares
    // about, and the note-sized cap only exists to keep RTF bodies small.
    CapturedImage picked;
    if (!PickRegion(instance, picked))
    {
        return outcome;
    }

    AnnotatedCapture edited = AnnotateCapture(instance, picked);
    if (!edited.confirmed)
    {
        return outcome;
    }

    if (edited.saved)
    {
        outcome.result = CaptureResult::Saved;
        outcome.savedPath = std::move(edited.savedPath);
        return outcome;
    }

    if (!edited.copied && !CopyImageToClipboard(edited.image))
    {
        outcome.result = CaptureResult::Failed;
        return outcome;
    }

    outcome.result = CaptureResult::Copied;
    return outcome;
}

} // namespace wintools::app
