#include "app/capture_editor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <objidl.h> // IUnknown before gdiplus.h, or GdiplusImaging.h loses its base class
#include <windowsx.h>
#include <gdiplus.h>

#include "app/capture_guard.h"
#include "core/annotation.h"
#include "util/file.h"
#include "util/i18n.h"
#include "util/log.h"
#include "util/path.h"

namespace wintools::app
{

namespace
{

constexpr wchar_t kEditorClass[] = L"WinTools.CaptureEditor.7c1d3e90";
constexpr wchar_t kBarClass[] = L"WinTools.CaptureBar.4f8a2c61";

// --- chrome -----------------------------------------------------------------------------------
//
// The picture window is exactly the captured pixels and nothing else: the editor has no title bar,
// no strip above the image, no frame that pushes the picture away from where the user selected it.
// The toolbar is a separate translucent window floating over the bottom-right corner, because
// every pixel of chrome that is opaque is a pixel of the user's own screen that they can no
// longer see - which is the one thing a screenshot tool must not do.
//
// Sizes are design units at 96 dpi, multiplied by the window's own DPI, so the bar keeps its
// proportions on a scaled display while the picture stays 1:1 with its pixels.
constexpr COLORREF kPlateInk = RGB(0x2A, 0x2A, 0x33);
constexpr COLORREF kBarInk = RGB(0xE9, 0xE9, 0xEE);
constexpr COLORREF kAccent = RGB(0xE8, 0xC0, 0x6A);
constexpr COLORREF kAccentInk = RGB(0x18, 0x18, 0x1C);
constexpr COLORREF kDanger = RGB(0xE8, 0x45, 0x3C);
constexpr COLORREF kButtonPlate = RGB(0x3A, 0x3A, 0x45);

/// The bar's own translucency. Opaque enough for a 1 px icon to stay crisp, sheer enough that the
/// picture underneath is still readable - which is what makes a floating toolbar acceptable at all.
constexpr BYTE kBarAlpha = 0xD8;
constexpr BYTE kButtonAlpha = 0xF0;

constexpr int kBarHeight = 34;
constexpr int kBarPadding = 6;
/// Vertical padding is smaller than the horizontal one: the bar is one row of 26-unit buttons, and
/// 6 on all four sides would make it noticeably taller than the buttons need.
constexpr int kBarVPadding = 4;
/// Below this picture width, wrapping would cost more rows than the bar has groups, so the single
/// row wins and simply overhangs the picture.
constexpr int kBarWrapMinimum = 220;
constexpr int kButtonSize = 26;
constexpr int kIconSize = 15;
constexpr int kColorButtonWidth = 30;
constexpr int kItemGap = 2;
constexpr int kGroupGap = 8;
constexpr int kSwatchPlate = 20;
constexpr int kSwatchChip = 12;
constexpr int kBarInset = 8;
/// Distance between the picture and a toolbar that sits outside it.
constexpr int kBarGap = 6;
constexpr int kAnnotationFontHeight = 22;

/// Mosaic geometry, in image pixels: the block that one sample stands for, and how wide the brush
/// that lays it down is. Both are deliberately coarse - a redaction that can be read through is
/// worse than no redaction, because it looks like one.
constexpr int kMosaicBlock = 9;
constexpr int kMosaicBrush = 26;

/// The ink the user can pick. Red first: it is what a "look here" mark is expected to be, and it
/// is the colour the tools start with.
constexpr std::array<std::uint32_t, 6> kPalette{
    0xE8453C, // red
    0xE8A33C, // amber
    0x3FB950, // green
    0x3B82F6, // blue
    0xF4F4F7, // white, for dark screenshots
    0x141418, // black, for light ones
};

enum : int
{
    kIdNone = 0,
    kIdArrow = 1,
    kIdRectangle = 2,
    kIdEllipse = 3,
    kIdPen = 4,
    kIdText = 5,
    kIdMosaic = 6,
    /// Carries the whole picture. The default tool, because the first thing a user wants after
    /// selecting is usually to nudge the frozen frame somewhere it is not in the way - and a
    /// drawing tool that starts armed means the first drag leaves an accidental arrow.
    kIdMove = 7,
    kIdSwatchBase = 20, // 20..25, one per palette entry
    kIdColor = 30,
    kIdUndo = 40,
    kIdCopy = 41,
    kIdSave = 42,
    kIdClose = 43,
};

struct HitItem
{
    int id{};
    RECT box{};
    /// Tooltip text; empty for the colour chips, which need none.
    std::wstring label;
};

struct EditorState
{
    HWND window{}; // the picture
    HWND bar{};    // the floating toolbar
    HWND tooltip{};

    int dpi{ 96 };
    int barWidth{};
    int barHeight{};

    std::vector<HitItem> items;

    std::vector<core::Annotation> annotations;
    int tool{ kIdMove };
    int colorIndex{ 0 };
    int strokeWidth{ 3 };
    bool paletteOpen{};

    bool dragging{};
    bool draggingPicture{};
    POINT pictureAnchor{};
    POINT pictureOrigin{};
    int editing{ -1 };
    int hover{ kIdNone };
    int pressed{ kIdNone };

    /// The toolbar's own position, in the picture window's client coordinates. Set once it has
    /// been dragged somewhere the user prefers.
    bool barMoved{};
    POINT barPos{};
    POINT barScreen{};
    bool draggingBar{};
    POINT barGrabAnchor{};
    POINT barGrabOrigin{};

    const CapturedImage* base{};
    HBITMAP baseBitmap{};
    HDC baseDc{};

    HFONT textFont{};
    int textHeight{};
    int textLineHeight{};

    /// The pixelated copy of the capture the mosaic brush paints with. Built the first time the
    /// brush is used, because a screenshot that is never redacted should never pay for it.
    std::unique_ptr<Gdiplus::Bitmap> mosaic;

    bool finished{};
    bool confirmed{};
    bool copied{};
    bool saved{};
    std::filesystem::path savedPath;

    /// The picture as the marks leave it.
    CapturedImage rendered;
};

// One editor at a time, so both window procedures can find their state - the same arrangement the
// region picker uses.
EditorState* g_editor = nullptr;

int Scale(const EditorState& state, int design)
{
    return ::MulDiv(design, state.dpi, 96);
}

Gdiplus::Color ToColor(std::uint32_t rgb, BYTE alpha = 255)
{
    return Gdiplus::Color(alpha, static_cast<BYTE>((rgb >> 16) & 0xFF),
        static_cast<BYTE>((rgb >> 8) & 0xFF), static_cast<BYTE>(rgb & 0xFF));
}

Gdiplus::Color ToColor(COLORREF colour, BYTE alpha = 255)
{
    return Gdiplus::Color(alpha, GetRValue(colour), GetGValue(colour), GetBValue(colour));
}

COLORREF ToRef(std::uint32_t rgb)
{
    return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

/// GDI+ draws the chrome and the shapes: its anti-aliasing is what separates a drawn arrow from a
/// staircase of segments. Startup is process-wide and deliberately never shut down - the token has
/// to outlive every window, and process exit cleans up the rest.
bool GdiplusReady()
{
    static ULONG_PTR token = 0;
    static const bool ready = [] {
        Gdiplus::GdiplusStartupInput input;
        return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }();
    return ready;
}

HFONT MakeFont(int pixelHeight, int weight)
{
    LOGFONTW spec{};
    spec.lfHeight = -std::max(1, pixelHeight);
    spec.lfWeight = weight;
    spec.lfCharSet = DEFAULT_CHARSET;
    spec.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(spec.lfFaceName, L"Microsoft YaHei UI");

    HFONT font = ::CreateFontIndirectW(&spec);
    if (font == nullptr)
    {
        wcscpy_s(spec.lfFaceName, L"Segoe UI");
        font = ::CreateFontIndirectW(&spec);
    }

    return font;
}

void FillRound(Gdiplus::Graphics& graphics, const RECT& box, int radius,
    const Gdiplus::Color& colour)
{
    const Gdiplus::RectF plate(static_cast<Gdiplus::REAL>(box.left),
        static_cast<Gdiplus::REAL>(box.top), static_cast<Gdiplus::REAL>(box.right - box.left),
        static_cast<Gdiplus::REAL>(box.bottom - box.top));

    const Gdiplus::REAL used = std::min(static_cast<Gdiplus::REAL>(radius) * 2.0F,
        std::min(plate.Width, plate.Height));

    Gdiplus::GraphicsPath path;
    path.AddArc(plate.X, plate.Y, used, used, 180.0F, 90.0F);
    path.AddArc(plate.X + plate.Width - used, plate.Y, used, used, 270.0F, 90.0F);
    path.AddArc(plate.X + plate.Width - used, plate.Y + plate.Height - used, used, used, 0.0F, 90.0F);
    path.AddArc(plate.X, plate.Y + plate.Height - used, used, used, 90.0F, 90.0F);
    path.CloseFigure();

    Gdiplus::SolidBrush brush(colour);
    graphics.FillPath(&brush, &path);
}

SIZE MeasureText(HDC dc, HFONT font, const std::wstring& text)
{
    SIZE extent{};
    const HGDIOBJ old = ::SelectObject(dc, font);
    ::GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &extent);
    ::SelectObject(dc, old);
    return extent;
}

// --- painting ---------------------------------------------------------------------------------

/// One icon, drawn in a 24-unit square and scaled into `box`.
///
/// Every glyph is a stroke path on that same grid, the way a 24 px icon set is authored, so the
/// whole row keeps one weight and one optical size without a bitmap or an icon font in the binary.
void PaintGlyph(Gdiplus::Graphics& graphics, int id, const RECT& box, COLORREF colour)
{
    const Gdiplus::REAL size = static_cast<Gdiplus::REAL>(box.right - box.left);
    if (size <= 0.0F)
    {
        return;
    }

    const Gdiplus::GraphicsState saved = graphics.Save();
    graphics.TranslateTransform(
        static_cast<Gdiplus::REAL>(box.left), static_cast<Gdiplus::REAL>(box.top));
    graphics.ScaleTransform(size / 24.0F, size / 24.0F);

    // 2 units on the 24-unit grid is the usual icon weight; it lands near 1.3 device pixels at the
    // size this bar uses, which is thin but never a staircase thanks to the anti-aliasing.
    Gdiplus::Pen pen(ToColor(colour), 2.0F);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    switch (id)
    {
        case kIdArrow:
            graphics.DrawLine(&pen, 6.5F, 17.5F, 17.5F, 6.5F);
            graphics.DrawLine(&pen, 9.0F, 6.5F, 17.5F, 6.5F);
            graphics.DrawLine(&pen, 17.5F, 6.5F, 17.5F, 15.0F);
            break;

        case kIdRectangle:
            graphics.DrawRectangle(&pen, 4.0F, 5.5F, 16.0F, 13.0F);
            break;

        case kIdEllipse:
            graphics.DrawEllipse(&pen, 4.0F, 5.5F, 16.0F, 13.0F);
            break;

        case kIdPen:
        {
            // A freehand squiggle rather than a pencil: the tool draws a stroke, and the stroke is
            // what the icon shows.
            Gdiplus::GraphicsPath path;
            path.AddBezier(4.5F, 16.0F, 7.5F, 7.5F, 12.0F, 19.5F, 19.5F, 9.0F);
            graphics.DrawPath(&pen, &path);
            break;
        }

        case kIdText:
            graphics.DrawLine(&pen, 6.0F, 6.0F, 18.0F, 6.0F);
            graphics.DrawLine(&pen, 12.0F, 6.0F, 12.0F, 19.0F);
            break;

        case kIdMosaic:
        {
            // A 2x2 checker: the one glyph that says "this area is not what it was".
            const Gdiplus::SolidBrush solid(ToColor(colour));
            graphics.FillRectangle(&solid, 4.0F, 4.0F, 8.0F, 8.0F);
            graphics.FillRectangle(&solid, 12.0F, 12.0F, 8.0F, 8.0F);
            graphics.DrawRectangle(&pen, 4.0F, 4.0F, 16.0F, 16.0F);
            break;
        }

        case kIdMove:
        {
            // Four-way arrow, the same shape the system uses for "drag this".
            graphics.DrawLine(&pen, 12.0F, 4.0F, 12.0F, 20.0F);
            graphics.DrawLine(&pen, 4.0F, 12.0F, 20.0F, 12.0F);
            graphics.DrawLine(&pen, 9.0F, 7.0F, 12.0F, 4.0F);
            graphics.DrawLine(&pen, 12.0F, 4.0F, 15.0F, 7.0F);
            graphics.DrawLine(&pen, 9.0F, 17.0F, 12.0F, 20.0F);
            graphics.DrawLine(&pen, 12.0F, 20.0F, 15.0F, 17.0F);
            graphics.DrawLine(&pen, 7.0F, 9.0F, 4.0F, 12.0F);
            graphics.DrawLine(&pen, 4.0F, 12.0F, 7.0F, 15.0F);
            graphics.DrawLine(&pen, 17.0F, 9.0F, 20.0F, 12.0F);
            graphics.DrawLine(&pen, 20.0F, 12.0F, 17.0F, 15.0F);
            break;
        }

        case kIdUndo:
            // A back arrow. The word "undo" next to a shape tool would be a whole label column;
            // in the group after the colours it reads as "take that back".
            graphics.DrawLine(&pen, 9.0F, 5.0F, 3.0F, 11.5F);
            graphics.DrawLine(&pen, 3.0F, 11.5F, 9.0F, 18.0F);
            graphics.DrawLine(&pen, 3.0F, 11.5F, 20.0F, 11.5F);
            break;

        case kIdCopy:
            graphics.DrawRectangle(&pen, 9.0F, 9.0F, 12.0F, 12.0F);
            graphics.DrawLine(&pen, 15.0F, 4.0F, 4.0F, 4.0F);
            graphics.DrawLine(&pen, 4.0F, 4.0F, 4.0F, 15.0F);
            break;

        case kIdSave:
            graphics.DrawLine(&pen, 12.0F, 3.5F, 12.0F, 14.5F);
            graphics.DrawLine(&pen, 7.0F, 9.5F, 12.0F, 14.5F);
            graphics.DrawLine(&pen, 17.0F, 9.5F, 12.0F, 14.5F);
            graphics.DrawLine(&pen, 4.0F, 17.0F, 4.0F, 20.0F);
            graphics.DrawLine(&pen, 4.0F, 20.0F, 20.0F, 20.0F);
            graphics.DrawLine(&pen, 20.0F, 20.0F, 20.0F, 17.0F);
            break;

        case kIdClose:
            graphics.DrawLine(&pen, 7.0F, 7.0F, 17.0F, 17.0F);
            graphics.DrawLine(&pen, 17.0F, 7.0F, 7.0F, 17.0F);
            break;

        default:
            break;
    }

    graphics.Restore(saved);
}

void PaintChevron(Gdiplus::Graphics& graphics, const RECT& box, COLORREF colour)
{
    const Gdiplus::REAL size = static_cast<Gdiplus::REAL>(box.right - box.left);
    if (size <= 0.0F)
    {
        return;
    }

    const Gdiplus::GraphicsState saved = graphics.Save();
    graphics.TranslateTransform(
        static_cast<Gdiplus::REAL>(box.left), static_cast<Gdiplus::REAL>(box.top));
    graphics.ScaleTransform(size / 12.0F, size / 12.0F);

    Gdiplus::Pen pen(ToColor(colour), 1.8F);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    graphics.DrawLine(&pen, 3.0F, 5.0F, 6.0F, 8.0F);
    graphics.DrawLine(&pen, 6.0F, 8.0F, 9.0F, 5.0F);

    graphics.Restore(saved);
}

std::wstring_view TooltipOf(int id)
{
    switch (id)
    {
        case kIdArrow:
            return util::i18n::Text(L"箭头");
        case kIdRectangle:
            return util::i18n::Text(L"矩形");
        case kIdEllipse:
            return util::i18n::Text(L"椭圆");
        case kIdPen:
            return util::i18n::Text(L"画笔");
        case kIdText:
            return util::i18n::Text(L"文字");
        case kIdMosaic:
            return util::i18n::Text(L"打码");
        case kIdMove:
            return util::i18n::Text(L"移动");
        case kIdColor:
            return util::i18n::Text(L"取色");
        case kIdUndo:
            return util::i18n::Text(L"撤销");
        case kIdCopy:
            return util::i18n::Text(L"复制");
        case kIdSave:
            return util::i18n::Text(L"保存");
        case kIdClose:
            return util::i18n::Text(L"关闭");
        default:
            return {};
    }
}

bool IsTool(int id)
{
    return (id >= kIdArrow && id <= kIdMosaic) || id == kIdMove;
}

// --- toolbar layout and rendering ---------------------------------------------------------------

void LayoutBar(EditorState& state)
{
    state.items.clear();

    const int padding = Scale(state, kBarPadding);
    const int vertical = Scale(state, kBarVPadding);
    const int gap = Scale(state, kItemGap);
    const int groupGap = Scale(state, kGroupGap);
    const int button = Scale(state, kButtonSize);
    const int plate = Scale(state, kSwatchPlate);
    const int colourWidth = Scale(state, kColorButtonWidth);

    /// One button, in the order it is drawn. `groupStart` marks where a wider gap belongs.
    struct Slot
    {
        int id{};
        int width{};
        bool groupStart{};
    };

    std::vector<Slot> slots;
    slots.reserve(24);

    for (const int id : { kIdMove, kIdArrow, kIdRectangle, kIdEllipse, kIdPen, kIdText, kIdMosaic })
    {
        slots.push_back(Slot{ id, button, false });
    }

    // The palette opens *leftwards*: it is inserted before the colour button and the bar is
    // anchored by its right edge, so the button the user just pressed does not move out from under
    // the pointer. That is the whole trick behind "a dropdown" without a second window.
    if (state.paletteOpen)
    {
        for (int index = 0; index < static_cast<int>(kPalette.size()); ++index)
        {
            slots.push_back(Slot{ kIdSwatchBase + index, plate, index == 0 });
        }
    }

    slots.push_back(Slot{ kIdColor, colourWidth, true });
    slots.push_back(Slot{ kIdUndo, button, true });
    slots.push_back(Slot{ kIdCopy, button, true });
    slots.push_back(Slot{ kIdSave, button, false });
    slots.push_back(Slot{ kIdClose, button, false });

    int natural = padding;
    for (std::size_t index = 0; index < slots.size(); ++index)
    {
        natural += (slots[index].groupStart && index > 0 ? groupGap : 0) + slots[index].width
            + (index + 1 < slots.size() ? gap : 0);
    }
    natural += padding;

    // One row is what this bar wants. A picture narrower than that gets the bar wrapped at group
    // boundaries instead of a strip hanging off one side - which is what "the toolbar looks
    // awkward on a small selection" was about. Below the minimum the wrap would produce more rows
    // than bar, so the single row wins and simply overhangs.
    const int pictureWidth = state.base != nullptr ? state.base->width : 0;
    const int limit = (pictureWidth > 0 && natural > pictureWidth
                          && pictureWidth >= Scale(state, kBarWrapMinimum))
        ? pictureWidth
        : 0;

    int rows = 1;
    if (limit > 0)
    {
        int cursor = padding;
        for (const Slot& slot : slots)
        {
            const int lead = (cursor == padding) ? 0 : (slot.groupStart ? groupGap : 0);
            if (slot.groupStart && cursor > padding
                && cursor + lead + slot.width + padding > limit)
            {
                ++rows;
                cursor = padding + slot.width + gap;
            }
            else
            {
                cursor += lead + slot.width + gap;
            }
        }
    }

    state.barHeight = vertical * 2 + rows * button + (rows - 1) * gap;

    int cursor = padding;
    int row = 0;
    int widest = 0;

    for (const Slot& slot : slots)
    {
        const int lead = (cursor == padding) ? 0 : (slot.groupStart ? groupGap : 0);
        if (limit > 0 && slot.groupStart && cursor > padding
            && cursor + lead + slot.width + padding > limit)
        {
            widest = std::max(widest, cursor - gap);
            ++row;
            cursor = padding;
        }
        else
        {
            cursor += lead;
        }

        const int top = vertical + row * (button + gap);
        state.items.push_back(HitItem{ slot.id,
            RECT{ cursor, top, cursor + slot.width, top + button },
            std::wstring{ TooltipOf(slot.id) } });
        cursor += slot.width + gap;
    }

    widest = std::max(widest, cursor - gap);
    state.barWidth = widest + padding;
}

void PaintBarContent(EditorState& state, Gdiplus::Graphics& graphics)
{
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

    const int radius = Scale(state, 7);
    FillRound(graphics, RECT{ 0, 0, state.barWidth, state.barHeight }, radius,
        ToColor(kPlateInk, kBarAlpha));

    for (const HitItem& item : state.items)
    {
        if (item.id >= kIdSwatchBase && item.id < kIdSwatchBase + static_cast<int>(kPalette.size()))
        {
            const int index = item.id - kIdSwatchBase;
            const bool selected = index == state.colorIndex;

            FillRound(graphics, item.box, Scale(state, 6),
                ToColor(selected ? kAccent : kButtonPlate, kButtonAlpha));

            RECT chip = item.box;
            ::InflateRect(&chip, -Scale(state, 4), -Scale(state, 4));
            FillRound(graphics, chip, Scale(state, 4),
                ToColor(kPalette[static_cast<std::size_t>(index)]));
            continue;
        }

        const bool active = IsTool(item.id) && item.id == state.tool;
        const bool hovered = item.id == state.hover;
        const bool open = item.id == kIdColor && state.paletteOpen;

        if (active || open)
        {
            FillRound(graphics, item.box, Scale(state, 5), ToColor(kAccent));
        }
        else if (hovered)
        {
            FillRound(graphics, item.box, Scale(state, 5), ToColor(kButtonPlate, kButtonAlpha));
        }

        if (item.id == kIdColor)
        {
            RECT chip{ item.box.left + Scale(state, 5), item.box.top + Scale(state, 7),
                item.box.left + Scale(state, 5) + Scale(state, kSwatchChip),
                item.box.top + Scale(state, 7) + Scale(state, kSwatchChip) };
            FillRound(graphics, chip, Scale(state, 4),
                ToColor(kPalette[static_cast<std::size_t>(state.colorIndex)]));

            RECT chevron{ item.box.right - Scale(state, 11), item.box.top + Scale(state, 10),
                item.box.right - Scale(state, 3), item.box.top + Scale(state, 16) };
            PaintChevron(graphics, chevron, (active || open) ? kAccentInk : kBarInk);
            continue;
        }

        COLORREF ink = kBarInk;
        if (active)
        {
            ink = kAccentInk;
        }
        else if (hovered && item.id == kIdClose)
        {
            ink = kDanger;
        }

        RECT glyph = item.box;
        const int inset = (Scale(state, kButtonSize) - Scale(state, kIconSize)) / 2;
        ::InflateRect(&glyph, -inset, -inset);
        PaintGlyph(graphics, item.id, glyph, ink);
    }
}

/// Hands a premultiplied ARGB bitmap to a layered window.
///
/// UpdateLayeredWindow is the only way to get a window whose own pixels are translucent: a colour
/// key would punch the plate out entirely and leave the rounded corners fringed with the key
/// colour, and a plain alpha blend on the window DC does not exist.
bool PresentBar(HWND bar, POINT screenPosition, Gdiplus::Bitmap& canvas)
{
    const int width = static_cast<int>(canvas.GetWidth());
    const int height = static_cast<int>(canvas.GetHeight());
    if (width <= 0 || height <= 0)
    {
        return false;
    }

    Gdiplus::Rect box(0, 0, width, height);
    Gdiplus::BitmapData pixels{};
    if (canvas.LockBits(&box, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &pixels)
        != Gdiplus::Ok)
    {
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    const HDC screen = ::GetDC(nullptr);
    void* bits = nullptr;
    const HBITMAP dib = ::CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);

    bool ok = false;
    if (dib != nullptr && bits != nullptr)
    {
        // Row by row: the DIB's stride is width*4 and GDI+'s is whatever it chose.
        for (int y = 0; y < height; ++y)
        {
            std::memcpy(static_cast<BYTE*>(bits) + static_cast<std::size_t>(y) * width * 4,
                static_cast<const BYTE*>(pixels.Scan0) + static_cast<std::size_t>(y) * pixels.Stride,
                static_cast<std::size_t>(width) * 4);
        }

        const HDC memory = ::CreateCompatibleDC(screen);
        const HGDIOBJ old = ::SelectObject(memory, dib);

        POINT target{ screenPosition.x, screenPosition.y };
        SIZE size{ width, height };
        POINT source{ 0, 0 };
        BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };

        ok = ::UpdateLayeredWindow(bar, screen, &target, &size, memory, &source, 0, &blend,
                 ULW_ALPHA)
            != FALSE;

        ::SelectObject(memory, old);
        ::DeleteDC(memory);
    }

    if (dib != nullptr)
    {
        ::DeleteObject(dib);
    }

    ::ReleaseDC(nullptr, screen);
    canvas.UnlockBits(&pixels);
    return ok;
}

POINT BarScreenPosition(const EditorState& state)
{
    if (state.barMoved)
    {
        POINT where = state.barPos;
        ::ClientToScreen(state.window, &where);
        return where;
    }

    RECT frame{};
    ::GetWindowRect(state.window, &frame);

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    RECT work{ frame };
    if (::GetMonitorInfoW(::MonitorFromWindow(state.window, MONITOR_DEFAULTTONEAREST), &monitor)
        != FALSE)
    {
        work = monitor.rcWork;
    }

    const int gap = Scale(state, kBarGap);
    const int inset = Scale(state, kBarInset);

    // Under the picture, right edges aligned. Outside rather than on top of it: a floating strip
    // that covers the screenshot is the one thing this bar must not do, and on a small selection
    // an inside bar is most of the picture.
    int top = frame.bottom + gap;
    if (top + state.barHeight > work.bottom)
    {
        top = frame.top - gap - state.barHeight;
        if (top < work.top)
        {
            // Neither side has room - a selection that fills the screen height. Inside is the only
            // place left, and it is the corner the user is least likely to be reading.
            top = frame.bottom - inset - state.barHeight;
        }
    }

    const int left = std::clamp(static_cast<int>(frame.right) - state.barWidth,
        static_cast<int>(work.left),
        std::max(static_cast<int>(work.left), static_cast<int>(work.right) - state.barWidth));

    return POINT{ left, top };
}

void RenderBar(EditorState& state)
{
    LayoutBar(state);

    if (!GdiplusReady() || state.bar == nullptr)
    {
        return;
    }

    Gdiplus::Bitmap canvas(state.barWidth, state.barHeight, PixelFormat32bppPARGB);
    {
        Gdiplus::Graphics graphics(&canvas);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
        PaintBarContent(state, graphics);
    }

    POINT where = BarScreenPosition(state);
    state.barScreen = where;
    PresentBar(state.bar, where, canvas);
}

// --- painting the picture ---------------------------------------------------------------------

void PaintShapes(Gdiplus::Graphics& graphics, const std::vector<core::Annotation>& annotations,
    POINT origin, Gdiplus::Bitmap* mosaic, int imageWidth, int imageHeight)
{
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    for (const core::Annotation& mark : annotations)
    {
        if (mark.tool == core::AnnotationTool::Text)
        {
            continue; // GDI draws the text: it measures and rasterises Chinese exactly the same way
        }

        const Gdiplus::Color colour = ToColor(mark.color);
        const Gdiplus::REAL stroke = static_cast<Gdiplus::REAL>(std::max(1, mark.strokeWidth));
        const Gdiplus::REAL fromX = static_cast<Gdiplus::REAL>(origin.x + mark.from.x);
        const Gdiplus::REAL fromY = static_cast<Gdiplus::REAL>(origin.y + mark.from.y);
        const Gdiplus::REAL toX = static_cast<Gdiplus::REAL>(origin.x + mark.to.x);
        const Gdiplus::REAL toY = static_cast<Gdiplus::REAL>(origin.y + mark.to.y);

        switch (mark.tool)
        {
            case core::AnnotationTool::Arrow:
            {
                Gdiplus::Pen pen(colour, stroke);
                pen.SetStartCap(Gdiplus::LineCapRound);
                pen.SetEndCap(Gdiplus::LineCapFlat);
                graphics.DrawLine(&pen, fromX, fromY, toX, toY);

                const std::array<POINT, 3> head = core::ArrowHead(mark.from, mark.to, mark.strokeWidth);
                Gdiplus::PointF corners[3];
                for (std::size_t index = 0; index < head.size(); ++index)
                {
                    corners[index] = Gdiplus::PointF(
                        static_cast<Gdiplus::REAL>(origin.x + head[index].x),
                        static_cast<Gdiplus::REAL>(origin.y + head[index].y));
                }

                Gdiplus::SolidBrush brush(colour);
                graphics.FillPolygon(&brush, corners, 3);
                break;
            }

            case core::AnnotationTool::Rectangle:
            {
                Gdiplus::Pen pen(colour, stroke);
                pen.SetLineJoin(Gdiplus::LineJoinMiter);
                graphics.DrawRectangle(&pen, std::min(fromX, toX), std::min(fromY, toY),
                    std::abs(toX - fromX), std::abs(toY - fromY));
                break;
            }

            case core::AnnotationTool::Ellipse:
            {
                Gdiplus::Pen pen(colour, stroke);
                graphics.DrawEllipse(&pen, std::min(fromX, toX), std::min(fromY, toY),
                    std::abs(toX - fromX), std::abs(toY - fromY));
                break;
            }

            case core::AnnotationTool::Pen:
            {
                if (mark.points.size() < 2)
                {
                    break;
                }

                std::vector<Gdiplus::PointF> path;
                path.reserve(mark.points.size());
                for (const POINT& point : mark.points)
                {
                    path.emplace_back(static_cast<Gdiplus::REAL>(origin.x + point.x),
                        static_cast<Gdiplus::REAL>(origin.y + point.y));
                }

                Gdiplus::Pen pen(colour, stroke);
                pen.SetLineJoin(Gdiplus::LineJoinRound);
                pen.SetStartCap(Gdiplus::LineCapRound);
                pen.SetEndCap(Gdiplus::LineCapRound);
                graphics.DrawLines(&pen, path.data(), static_cast<INT>(path.size()));
                break;
            }

            case core::AnnotationTool::Mosaic:
            {
                if (mosaic == nullptr || mark.points.size() < 2)
                {
                    break;
                }

                std::vector<Gdiplus::PointF> path;
                path.reserve(mark.points.size());
                for (const POINT& point : mark.points)
                {
                    path.emplace_back(static_cast<Gdiplus::REAL>(origin.x + point.x),
                        static_cast<Gdiplus::REAL>(origin.y + point.y));
                }

                // The stroke is turned into an outline and used as a clip, so the pixelation only
                // lands where the brush passed. Widen is what makes a path a brush shape rather
                // than a hairline.
                Gdiplus::GraphicsPath brush;
                brush.AddLines(path.data(), static_cast<INT>(path.size()));
                Gdiplus::Pen wide(Gdiplus::Color(255, 255, 255, 255), stroke);
                wide.SetLineJoin(Gdiplus::LineJoinRound);
                wide.SetStartCap(Gdiplus::LineCapRound);
                wide.SetEndCap(Gdiplus::LineCapRound);
                const Gdiplus::Status widened = brush.Widen(&wide);
                if (widened != Gdiplus::Ok)
                {
                    util::LogError(L"capture editor: mosaic widen failed, {}", static_cast<int>(widened));
                }

                const Gdiplus::GraphicsState saved = graphics.Save();
                graphics.SetClip(&brush);
                graphics.DrawImage(mosaic, Gdiplus::RectF(static_cast<Gdiplus::REAL>(origin.x),
                                                 static_cast<Gdiplus::REAL>(origin.y),
                                                 static_cast<Gdiplus::REAL>(imageWidth),
                                                 static_cast<Gdiplus::REAL>(imageHeight)));
                graphics.Restore(saved);
                break;
            }

            case core::AnnotationTool::Text:
                break;
        }
    }
}

void PaintTexts(HDC dc, const std::vector<core::Annotation>& annotations, POINT origin, HFONT font)
{
    const HGDIOBJ oldFont = ::SelectObject(dc, font);
    ::SetBkMode(dc, TRANSPARENT);

    for (const core::Annotation& mark : annotations)
    {
        if (mark.tool != core::AnnotationTool::Text || mark.text.empty())
        {
            continue;
        }

        ::SetTextColor(dc, ToRef(mark.color));
        ::TextOutW(dc, origin.x + mark.from.x, origin.y + mark.from.y, mark.text.c_str(),
            static_cast<int>(mark.text.size()));
    }

    ::SelectObject(dc, oldFont);
}

void PaintEditor(EditorState& state, HDC dc, const RECT& clip)
{
    if (state.baseDc != nullptr && state.base != nullptr)
    {
        RECT target{};
        const RECT whole{ 0, 0, state.base->width, state.base->height };
        if (::IntersectRect(&target, &whole, &clip) != FALSE)
        {
            ::BitBlt(dc, target.left, target.top, target.right - target.left,
                target.bottom - target.top, state.baseDc, target.left, target.top, SRCCOPY);
        }
    }

    if (GdiplusReady())
    {
        Gdiplus::Graphics graphics(dc);
        PaintShapes(graphics, state.annotations, POINT{ 0, 0 }, state.mosaic.get(),
            state.base->width, state.base->height);
    }

    PaintTexts(dc, state.annotations, POINT{ 0, 0 }, state.textFont);

    // The caret for the text being typed. It does not blink: the editor is open for a few seconds,
    // and a static bar reads as "this is where the next character goes" without a timer to own.
    if (state.editing >= 0 && state.editing < static_cast<int>(state.annotations.size()))
    {
        const core::Annotation& mark = state.annotations[static_cast<std::size_t>(state.editing)];
        const int caretX = mark.from.x + mark.textExtent.cx + 1;
        const int top = mark.from.y;
        const int bottom = top + std::max(static_cast<int>(mark.textExtent.cy), state.textLineHeight);

        const HPEN pen = ::CreatePen(PS_SOLID, std::max(1, Scale(state, 2)), ToRef(mark.color));
        const HGDIOBJ oldPen = ::SelectObject(dc, pen);
        ::MoveToEx(dc, caretX, top, nullptr);
        ::LineTo(dc, caretX, bottom);
        ::SelectObject(dc, oldPen);
        ::DeleteObject(pen);
    }

    // The picker drew this frame around the rubber band. Keeping it here is what tells the user
    // that the frozen picture filling the screen is still their selection and not the desktop -
    // without it the editor is invisible until they find the toolbar.
    const RECT client{ 0, 0, state.base->width, state.base->height };
    const HBRUSH frame = ::CreateSolidBrush(kAccent);
    ::FrameRect(dc, &client, frame);
    ::DeleteObject(frame);
}

// --- actions ----------------------------------------------------------------------------------

core::AnnotationTool ToolOf(int id)
{
    switch (id)
    {
        case kIdRectangle:
            return core::AnnotationTool::Rectangle;
        case kIdEllipse:
            return core::AnnotationTool::Ellipse;
        case kIdPen:
            return core::AnnotationTool::Pen;
        case kIdText:
            return core::AnnotationTool::Text;
        case kIdMosaic:
            return core::AnnotationTool::Mosaic;
        default:
            return core::AnnotationTool::Arrow;
    }
}

void InvalidatePicture(EditorState& state, const RECT& box)
{
    if (state.window != nullptr)
    {
        ::InvalidateRect(state.window, &box, FALSE);
    }
}

void CommitText(EditorState& state)
{
    if (state.editing < 0)
    {
        return;
    }

    const int index = state.editing;
    state.editing = -1;
    if (index >= static_cast<int>(state.annotations.size()))
    {
        return;
    }

    const core::Annotation& mark = state.annotations[static_cast<std::size_t>(index)];
    if (mark.text.empty())
    {
        // An empty text box would be an invisible annotation that swallows the next undo.
        InvalidatePicture(state, core::AnnotationBounds(mark));
        state.annotations.erase(state.annotations.begin() + index);
    }
}

void CancelText(EditorState& state)
{
    if (state.editing < 0)
    {
        return;
    }

    const int index = state.editing;
    state.editing = -1;
    if (index < static_cast<int>(state.annotations.size()))
    {
        InvalidatePicture(state, core::AnnotationBounds(state.annotations[static_cast<std::size_t>(index)]));
        state.annotations.erase(state.annotations.begin() + index);
    }
}

void BeginText(EditorState& state, POINT at)
{
    CommitText(state);

    core::Annotation mark;
    mark.tool = core::AnnotationTool::Text;
    mark.color = kPalette[static_cast<std::size_t>(state.colorIndex)];
    mark.strokeWidth = state.strokeWidth;
    mark.from = at;
    mark.to = at;
    mark.textExtent = SIZE{ 0, state.textLineHeight };

    state.annotations.push_back(std::move(mark));
    state.editing = static_cast<int>(state.annotations.size()) - 1;
    InvalidatePicture(state, core::AnnotationBounds(state.annotations.back()));
}

/// The pixelated copy of the capture, built on first use.
std::unique_ptr<Gdiplus::Bitmap> BuildMosaic(const CapturedImage& base)
{
    const int width = base.width;
    const int height = base.height;
    const std::size_t bytes = static_cast<std::size_t>(width) * 4 * static_cast<std::size_t>(height);
    if (base.bgra.size() < bytes)
    {
        return nullptr;
    }

    auto full = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppPARGB);
    {
        Gdiplus::Rect box(0, 0, width, height);
        Gdiplus::BitmapData pixels{};
        if (full->LockBits(&box, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &pixels)
            != Gdiplus::Ok)
        {
            return nullptr;
        }

        for (int y = 0; y < height; ++y)
        {
            std::memcpy(static_cast<BYTE*>(pixels.Scan0) + static_cast<std::size_t>(y) * pixels.Stride,
                base.bgra.data() + static_cast<std::size_t>(y) * width * 4,
                static_cast<std::size_t>(width) * 4);
        }
        full->UnlockBits(&pixels);
    }

    // Down with a box filter, back up with nearest neighbour: averaging is what makes each block
    // the colour of what it hides, and nearest neighbour is what keeps the blocks square instead
    // of smearing the average back into a blur that a determined eye could read through.
    const int blocksWide = std::max(1, width / kMosaicBlock);
    const int blocksHigh = std::max(1, height / kMosaicBlock);

    // Not named `small`: rpcndr.h has a macro by that name, and it turns the declaration into a
    // syntax error forty lines away from the real problem.
    Gdiplus::Bitmap blocks(blocksWide, blocksHigh, PixelFormat32bppPARGB);
    {
        Gdiplus::Graphics graphics(&blocks);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        graphics.DrawImage(full.get(), 0, 0, blocksWide, blocksHigh);
    }

    auto mosaic = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppPARGB);
    {
        Gdiplus::Graphics graphics(mosaic.get());
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        graphics.DrawImage(&blocks, 0, 0, width, height);
    }

    util::LogInfo(L"capture editor: mosaic {}x{} from {}x{} blocks", width, height, blocksWide,
        blocksHigh);
    return mosaic;
}

bool RenderFinal(EditorState& state)
{
    if (state.base == nullptr || state.base->width <= 0 || state.base->height <= 0)
    {
        return false;
    }

    state.rendered = CapturedImage{};

    const int width = state.base->width;
    const int height = state.base->height;
    const std::size_t bytes = static_cast<std::size_t>(width) * 4 * static_cast<std::size_t>(height);
    if (state.base->bgra.size() < bytes)
    {
        return false;
    }

    void* bits = nullptr;
    const HBITMAP bitmap = CreateTopDownDib(nullptr, width, height, &bits);
    if (bitmap == nullptr)
    {
        util::LogError(L"capture editor: cannot allocate the output bitmap");
        return false;
    }

    std::memcpy(bits, state.base->bgra.data(), bytes);

    const HDC screen = ::GetDC(nullptr);
    const HDC memory = ::CreateCompatibleDC(screen);
    ::ReleaseDC(nullptr, screen);

    if (memory == nullptr)
    {
        ::DeleteObject(bitmap);
        return false;
    }

    const HGDIOBJ old = ::SelectObject(memory, bitmap);

    if (GdiplusReady())
    {
        Gdiplus::Graphics graphics(memory);
        PaintShapes(graphics, state.annotations, POINT{ 0, 0 }, state.mosaic.get(), width, height);
    }
    PaintTexts(memory, state.annotations, POINT{ 0, 0 }, state.textFont);

    ::GdiFlush();
    ::SelectObject(memory, old);
    ::DeleteDC(memory);

    // GDI+ blends against the alpha it finds in the destination. The capture arrives opaque, so
    // the result is too, but an anti-aliased edge is exactly where a stray zero would hide - and a
    // PNG that claims to be transparent pastes as nothing in the programs that honour it.
    auto* pixels = static_cast<std::uint32_t*>(bits);
    const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    for (std::size_t index = 0; index < count; ++index)
    {
        pixels[index] |= 0xFF000000u;
    }

    const auto* raw = static_cast<const std::uint8_t*>(bits);
    state.rendered.width = width;
    state.rendered.height = height;
    state.rendered.bgra.assign(raw, raw + bytes);
    state.rendered.screenRect = state.base->screenRect;

    const bool ok = EncodePng(bits, width, height, state.rendered.png);
    ::DeleteObject(bitmap);

    if (!ok)
    {
        state.rendered = CapturedImage{};
    }

    return ok;
}

std::wstring DefaultFileName()
{
    SYSTEMTIME now{};
    ::GetLocalTime(&now);
    // Colons are illegal in a file name, so the time is dashed instead of punctuated.
    return util::i18n::Format(L"截图 {}", std::format(L"{:04}-{:02}-{:02} {:02}-{:02}-{:02}",
                                        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
                                        now.wSecond));
}

std::optional<std::filesystem::path> AskSavePath(HWND owner)
{
    wchar_t file[1024] = {};
    wcsncpy_s(file, DefaultFileName().c_str(), _TRUNCATE);

    // A filter is a double-null-terminated list, which a std::wstring cannot hold.
    std::vector<wchar_t> filter;
    const auto append = [&filter](std::wstring_view text)
    {
        filter.insert(filter.end(), text.begin(), text.end());
        filter.push_back(L'\0');
    };
    append(util::i18n::Text(L"PNG 图片"));
    append(L"*.png");
    append(util::i18n::Text(L"所有文件"));
    append(L"*.*");
    filter.push_back(L'\0');

    const std::wstring folder = util::PicturesFolder().wstring();

    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = filter.data();
    dialog.lpstrFile = file;
    dialog.nMaxFile = ARRAYSIZE(file);
    dialog.lpstrDefExt = L"png";
    dialog.lpstrInitialDir = folder.empty() ? nullptr : folder.c_str();
    dialog.lpstrTitle = util::i18n::Cstr(L"保存截图");
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;

    if (::GetSaveFileNameW(&dialog) == FALSE)
    {
        return std::nullopt;
    }

    return std::filesystem::path{ file };
}

void Finish(EditorState& state)
{
    state.finished = true;
}

void DoCopy(EditorState& state)
{
    if (!RenderFinal(state) || !CopyImageToClipboard(state.rendered))
    {
        ::MessageBeep(MB_ICONWARNING);
        return;
    }

    state.copied = true;
    state.confirmed = true;
    Finish(state);
}

void DoSave(EditorState& state)
{
    if (!RenderFinal(state))
    {
        ::MessageBeep(MB_ICONWARNING);
        return;
    }

    const std::optional<std::filesystem::path> path = AskSavePath(state.window);
    if (!path.has_value())
    {
        // Cancelling the file dialog is not cancelling the screenshot: the user still has marks on
        // screen and gets the window back.
        ::SetForegroundWindow(state.window);
        ::SetFocus(state.window);
        return;
    }

    const std::string bytes(reinterpret_cast<const char*>(state.rendered.png.data()),
        state.rendered.png.size());
    if (!util::AtomicWriteBytes(*path, bytes))
    {
        ::MessageBeep(MB_ICONWARNING);
        return;
    }

    util::LogInfo(L"capture editor: saved {}x{} to '{}'", state.rendered.width,
        state.rendered.height, path->filename().wstring());
    state.saved = true;
    state.savedPath = *path;
    state.confirmed = true;
    Finish(state);
}

void Undo(EditorState& state)
{
    CommitText(state);

    if (state.annotations.empty())
    {
        return;
    }

    InvalidatePicture(state, core::AnnotationBounds(state.annotations.back()));
    state.annotations.pop_back();
}

void ApplyButton(EditorState& state, int id)
{
    if (IsTool(id))
    {
        CommitText(state);
        state.tool = id;
        state.paletteOpen = false;
        RenderBar(state);
        return;
    }

    if (id >= kIdSwatchBase && id < kIdSwatchBase + static_cast<int>(kPalette.size()))
    {
        state.colorIndex = id - kIdSwatchBase;
        state.paletteOpen = false;
        RenderBar(state);
        return;
    }

    switch (id)
    {
        case kIdColor:
            state.paletteOpen = !state.paletteOpen;
            RenderBar(state);
            break;

        case kIdUndo:
            Undo(state);
            break;

        case kIdCopy:
            CommitText(state);
            DoCopy(state);
            break;

        case kIdSave:
            CommitText(state);
            DoSave(state);
            break;

        case kIdClose:
            Finish(state);
            break;

        default:
            break;
    }
}

int HitTest(const EditorState& state, POINT client)
{
    for (const HitItem& item : state.items)
    {
        if (::PtInRect(&item.box, client) != FALSE)
        {
            return item.id;
        }
    }

    return kIdNone;
}

void TrackLeave(HWND window)
{
    TRACKMOUSEEVENT track{};
    track.cbSize = sizeof(track);
    track.dwFlags = TME_LEAVE;
    track.hwndTrack = window;
    ::TrackMouseEvent(&track);
}

// --- window procedures ------------------------------------------------------------------------

void MoveBarBy(EditorState& state)
{
    POINT cursor{};
    ::GetCursorPos(&cursor);

    POINT where{ state.barGrabOrigin.x + (cursor.x - state.barGrabAnchor.x),
        state.barGrabOrigin.y + (cursor.y - state.barGrabAnchor.y) };

    // Clamped to the monitor, not to the picture: the bar normally sits outside the frame, so
    // keeping it inside the frame would snap it back on the first pixel of the drag.
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    RECT work{ where.x, where.y, where.x + state.barWidth, where.y + state.barHeight };
    if (::GetMonitorInfoW(::MonitorFromWindow(state.window, MONITOR_DEFAULTTONEAREST), &monitor)
        != FALSE)
    {
        work = monitor.rcWork;
    }

    int left = where.x;
    int top = where.y;
    left = std::clamp(left, static_cast<int>(work.left),
        std::max(static_cast<int>(work.left), static_cast<int>(work.right) - state.barWidth));
    top = std::clamp(top, static_cast<int>(work.top),
        std::max(static_cast<int>(work.top), static_cast<int>(work.bottom) - state.barHeight));

    POINT client{ left, top };
    ::ScreenToClient(state.window, &client);

    state.barMoved = true;
    state.barPos = client;
    RenderBar(state);
}

LRESULT CALLBACK BarProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    EditorState* state = g_editor;
    if (state == nullptr)
    {
        return ::DefWindowProcW(window, message, wparam, lparam);
    }

    switch (message)
    {
        case WM_MOUSEMOVE:
        {
            const POINT here{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };

            if (state->draggingBar)
            {
                MoveBarBy(*state);
                return 0;
            }

            const int hover = HitTest(*state, here);
            if (hover != state->hover)
            {
                state->hover = hover;
                RenderBar(*state);
            }

            TrackLeave(window);
            return 0;
        }

        case WM_MOUSELEAVE:
            if (state->hover != kIdNone)
            {
                state->hover = kIdNone;
                RenderBar(*state);
            }
            return 0;

        case WM_LBUTTONDOWN:
        {
            const POINT here{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            const int id = HitTest(*state, here);

            if (id != kIdNone)
            {
                state->pressed = id;
                RenderBar(*state);
            }
            else
            {
                // Anywhere else on the plate drags the whole toolbar out of the way. A floating
                // strip that cannot be moved is a strip that ends up exactly over the thing the
                // user wanted to look at.
                RECT box{};
                ::GetWindowRect(window, &box);
                ::GetCursorPos(&state->barGrabAnchor);
                state->barGrabOrigin = POINT{ box.left, box.top };
                state->draggingBar = true;
                ::SetCapture(window);
            }

            ::SetFocus(state->window);
            return 0;
        }

        case WM_LBUTTONUP:
        {
            const POINT here{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };

            if (state->draggingBar)
            {
                state->draggingBar = false;
                ::ReleaseCapture();
                return 0;
            }

            const int pressed = state->pressed;
            state->pressed = kIdNone;
            if (pressed != kIdNone && HitTest(*state, here) == pressed)
            {
                ApplyButton(*state, pressed);
            }
            RenderBar(*state);
            return 0;
        }

        case WM_RBUTTONUP:
            // Right-clicking the bar is "done here", the same as it is everywhere else.
            Finish(*state);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT:
        {
            // Layered windows are presented by UpdateLayeredWindow, never by WM_PAINT; validating
            // here keeps Windows from queuing the same paint forever.
            PAINTSTRUCT paint{};
            ::BeginPaint(window, &paint);
            ::EndPaint(window, &paint);
            return 0;
        }

        case WM_DESTROY:
            return 0;

        default:
            break;
    }

    return ::DefWindowProcW(window, message, wparam, lparam);
}

void ClampToPicture(const EditorState& state, POINT& point)
{
    point.x = std::clamp<LONG>(point.x, 0, std::max<LONG>(0, state.base->width - 1));
    point.y = std::clamp<LONG>(point.y, 0, std::max<LONG>(0, state.base->height - 1));
}

/// Carries the frozen frame, and the toolbar with it.
///
/// The toolbar is a separate topmost window, so it does not follow its owner on its own; it is
/// moved by the same delta instead of being re-rendered, which would rebuild a bitmap on every
/// mouse move just to change where it sits.
void MovePictureBy(EditorState& state)
{
    POINT cursor{};
    ::GetCursorPos(&cursor);

    const int dx = cursor.x - state.pictureAnchor.x;
    const int dy = cursor.y - state.pictureAnchor.y;

    ::SetWindowPos(state.window, HWND_TOPMOST, state.pictureOrigin.x + dx,
        state.pictureOrigin.y + dy, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);

    if (state.bar != nullptr)
    {
        ::SetWindowPos(state.bar, HWND_TOPMOST, state.barScreen.x + dx, state.barScreen.y + dy, 0, 0,
            SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

LRESULT CALLBACK EditorProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    EditorState* state = g_editor;
    if (state == nullptr)
    {
        return ::DefWindowProcW(window, message, wparam, lparam);
    }

    switch (message)
    {
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT)
            {
                ::SetCursor(::LoadCursorW(
                    nullptr, state->tool == kIdMove ? IDC_SIZEALL : IDC_CROSS));
                return TRUE;
            }
            break;

        case WM_MOUSEMOVE:
        {
            if (state->draggingPicture)
            {
                MovePictureBy(*state);
                return 0;
            }

            if (state->dragging && !state->annotations.empty())
            {
                core::Annotation& mark = state->annotations.back();
                const RECT before = core::AnnotationBounds(mark);

                POINT point{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                ClampToPicture(*state, point);

                if (mark.tool == core::AnnotationTool::Pen
                    || mark.tool == core::AnnotationTool::Mosaic)
                {
                    // One point per pixel of travel would be thousands of points on a fast drag;
                    // skipping repeats keeps the path small without changing how it looks.
                    if (mark.points.empty() || mark.points.back().x != point.x
                        || mark.points.back().y != point.y)
                    {
                        mark.points.push_back(point);
                    }
                }

                mark.to = point;

                const RECT after = core::AnnotationBounds(mark);
                RECT dirty{};
                ::UnionRect(&dirty, &before, &after);
                InvalidatePicture(*state, dirty);
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        {
            const POINT here{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            ::SetFocus(window);

            if (state->base == nullptr)
            {
                return 0;
            }

            POINT anchor = here;
            ClampToPicture(*state, anchor);

            if (state->tool == kIdMove)
            {
                // The default tool: the picture itself is the handle. Nothing is drawn, so the
                // first drag after confirming a selection nudges the frozen frame instead of
                // leaving a stray arrow on it.
                CommitText(*state);
                RECT box{};
                ::GetWindowRect(window, &box);
                ::GetCursorPos(&state->pictureAnchor);
                state->pictureOrigin = POINT{ box.left, box.top };
                state->draggingPicture = true;
                ::SetCapture(window);
                return 0;
            }

            if (state->tool == kIdText)
            {
                BeginText(*state, anchor);
                return 0;
            }

            CommitText(*state);

            core::Annotation mark;
            mark.tool = ToolOf(state->tool);
            mark.color = kPalette[static_cast<std::size_t>(state->colorIndex)];
            mark.strokeWidth = mark.tool == core::AnnotationTool::Mosaic
                ? Scale(*state, kMosaicBrush)
                : state->strokeWidth;
            mark.from = anchor;
            mark.to = anchor;

            if (mark.tool == core::AnnotationTool::Mosaic && state->mosaic == nullptr)
            {
                state->mosaic = BuildMosaic(*state->base);
            }

            if (mark.tool == core::AnnotationTool::Pen || mark.tool == core::AnnotationTool::Mosaic)
            {
                mark.points.push_back(anchor);
            }

            state->annotations.push_back(std::move(mark));
            state->dragging = true;
            ::SetCapture(window);
            InvalidatePicture(*state, core::AnnotationBounds(state->annotations.back()));
            return 0;
        }

        case WM_LBUTTONUP:
        {
            if (state->draggingPicture)
            {
                state->draggingPicture = false;
                ::ReleaseCapture();
                return 0;
            }

            if (!state->dragging)
            {
                return 0;
            }

            state->dragging = false;
            ::ReleaseCapture();

            if (!state->annotations.empty() && core::IsDegenerate(state->annotations.back()))
            {
                const RECT box = core::AnnotationBounds(state->annotations.back());
                state->annotations.pop_back();
                InvalidatePicture(*state, box);
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK:
            // Double-click finishes, the way it does in every other screenshot tool. The clicks
            // that came before it left either nothing or an empty text box, and CommitText has
            // already swept the latter.
            CommitText(*state);
            state->confirmed = true;
            Finish(*state);
            return 0;

        case WM_RBUTTONDOWN:
            // No-op rather than cancel: a stray right click should not throw away five arrows.
            return 0;

        case WM_KEYDOWN:
            if (wparam == VK_ESCAPE)
            {
                if (state->editing >= 0)
                {
                    CancelText(*state);
                }
                else
                {
                    Finish(*state);
                }
                return 0;
            }

            if (wparam == VK_RETURN)
            {
                CommitText(*state);
                ::InvalidateRect(window, nullptr, FALSE);
                return 0;
            }

            if (wparam == VK_BACK && state->editing >= 0)
            {
                core::Annotation& mark = state->annotations[static_cast<std::size_t>(state->editing)];
                if (!mark.text.empty())
                {
                    const RECT before = core::AnnotationBounds(mark);
                    mark.text.pop_back();

                    const HDC dc = ::GetDC(window);
                    mark.textExtent = MeasureText(dc, state->textFont, mark.text);
                    if (mark.text.empty())
                    {
                        mark.textExtent = SIZE{ 0, state->textLineHeight };
                    }
                    ::ReleaseDC(window, dc);

                    const RECT after = core::AnnotationBounds(mark);
                    RECT dirty{};
                    ::UnionRect(&dirty, &before, &after);
                    InvalidatePicture(*state, dirty);
                }
                return 0;
            }

            if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0)
            {
                switch (wparam)
                {
                    case 'Z':
                        Undo(*state);
                        return 0;
                    case 'C':
                        CommitText(*state);
                        DoCopy(*state);
                        return 0;
                    case 'S':
                        CommitText(*state);
                        DoSave(*state);
                        return 0;
                    default:
                        break;
                }
            }
            return 0;

        case WM_CHAR:
            if (state->editing >= 0 && state->editing < static_cast<int>(state->annotations.size()))
            {
                const wchar_t typed = static_cast<wchar_t>(wparam);
                if (typed >= L' ' && typed != 0x7F)
                {
                    core::Annotation& mark =
                        state->annotations[static_cast<std::size_t>(state->editing)];
                    const RECT before = core::AnnotationBounds(mark);
                    mark.text.push_back(typed);

                    const HDC dc = ::GetDC(window);
                    mark.textExtent = MeasureText(dc, state->textFont, mark.text);
                    ::ReleaseDC(window, dc);

                    const RECT after = core::AnnotationBounds(mark);
                    RECT dirty{};
                    ::UnionRect(&dirty, &before, &after);
                    InvalidatePicture(*state, dirty);
                }
            }
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT:
        {
            PAINTSTRUCT paint{};
            const HDC dc = ::BeginPaint(window, &paint);
            PaintEditor(*state, dc, paint.rcPaint);
            ::EndPaint(window, &paint);
            return 0;
        }

        case WM_CLOSE:
            Finish(*state);
            return 0;

        case WM_DPICHANGED:
            // The picture is 1:1 with its pixels and the bar was laid out for the DPI the window
            // was created at. Following a monitor change would resize the window under the user's
            // hand for no benefit; the editor lives for seconds.
            return 0;

        case WM_DESTROY:
            state->window = nullptr;
            return 0;

        default:
            break;
    }

    return ::DefWindowProcW(window, message, wparam, lparam);
}

/// Hover labels for a bar that has no room for words.
///
/// TTF_SUBCLASS lets the tooltip control watch the mouse itself, so the editor keeps no hover
/// bookkeeping beyond the highlight it already paints. Failure is silent: an editor without
/// tooltips still works, and a modal error box over a screenshot would be worse than the missing
/// hint.
void AttachTooltips(EditorState& state)
{
    state.tooltip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, state.bar, nullptr, nullptr, nullptr);

    if (state.tooltip == nullptr)
    {
        return;
    }

    for (const HitItem& item : state.items)
    {
        if (item.label.empty())
        {
            continue;
        }

        TOOLINFOW info{};
        info.cbSize = sizeof(info);
        info.uFlags = TTF_SUBCLASS;
        info.hwnd = state.bar;
        info.uId = static_cast<UINT_PTR>(item.id);
        info.rect = item.box;
        info.lpszText = const_cast<LPWSTR>(item.label.c_str());
        ::SendMessageW(state.tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
    }
}

bool RegisterEditorClasses(HINSTANCE instance)
{
    static bool registered = false;
    if (registered)
    {
        return true;
    }

    WNDCLASSEXW editor{};
    editor.cbSize = sizeof(editor);
    // CS_DBLCLKS: without it a double click arrives as two separate presses and the "finish with a
    // double click" shortcut never fires.
    editor.style = CS_DBLCLKS;
    editor.lpfnWndProc = &EditorProc;
    editor.hInstance = instance;
    editor.hCursor = ::LoadCursorW(nullptr, IDC_CROSS);
    editor.lpszClassName = kEditorClass;

    WNDCLASSEXW bar{};
    bar.cbSize = sizeof(bar);
    bar.lpfnWndProc = &BarProc;
    bar.hInstance = instance;
    bar.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    bar.lpszClassName = kBarClass;

    for (const WNDCLASSEXW* entry : { &editor, &bar })
    {
        if (::RegisterClassExW(entry) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            util::LogError(L"capture editor: cannot register the window class");
            return false;
        }
    }

    registered = true;
    return true;
}

} // namespace

AnnotatedCapture AnnotateCapture(HINSTANCE instance, const CapturedImage& base)
{
    AnnotatedCapture outcome;

    if (base.width <= 0 || base.height <= 0 || base.bgra.empty())
    {
        return outcome;
    }

    // The editor owns the same one-at-a-time flag the picker does: a capture requested while this
    // one is open would otherwise take `g_editor` away and leave this window unresponsive.
    if (detail::g_captureActive)
    {
        util::LogWarn(L"capture editor: another capture is already on screen, ignoring this one");
        return outcome;
    }

    const detail::CaptureScope scope;

    if (!RegisterEditorClasses(instance))
    {
        return outcome;
    }

    EditorState state;
    state.base = &base;
    g_editor = &state;

    // The window is the picture: no title bar, no strip on top, nothing that moves the captured
    // pixels away from where the user selected them.
    const HWND window = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kEditorClass, L"",
        WS_POPUP, 0, 0, base.width, base.height, nullptr, nullptr, instance, nullptr);
    if (window == nullptr)
    {
        g_editor = nullptr;
        util::LogError(L"capture editor: cannot create the window");
        return outcome;
    }

    state.window = window;
    state.dpi = ::GetDpiForWindow(window);
    if (state.dpi <= 0)
    {
        state.dpi = 96;
    }

    state.barHeight = Scale(state, kBarHeight);
    state.textHeight = Scale(state, kAnnotationFontHeight);
    state.textFont = MakeFont(state.textHeight, FW_SEMIBOLD);

    const HDC measure = ::GetDC(window);
    state.textLineHeight = MeasureText(measure, state.textFont, L"Ag").cy;
    ::ReleaseDC(window, measure);

    // The frozen frame the marks are drawn on. Built once: every repaint blits from it, so dragging
    // a shape never re-grabs the screen.
    {
        const HDC screen = ::GetDC(nullptr);
        void* bits = nullptr;
        state.baseBitmap = CreateTopDownDib(screen, base.width, base.height, &bits);
        if (state.baseBitmap != nullptr)
        {
            const std::size_t bytes = static_cast<std::size_t>(base.width) * 4
                * static_cast<std::size_t>(base.height);
            if (base.bgra.size() >= bytes)
            {
                std::memcpy(bits, base.bgra.data(), bytes);
            }

            state.baseDc = ::CreateCompatibleDC(screen);
            if (state.baseDc != nullptr)
            {
                ::SelectObject(state.baseDc, state.baseBitmap);
            }
        }
        ::ReleaseDC(nullptr, screen);
    }

    // Over the pixels the user just selected, so the picture does not appear to jump somewhere
    // else. It is clamped into the monitor's work area because a selection against the top edge
    // would otherwise put the window's title off screen.
    int left = static_cast<int>(base.screenRect.left);
    int top = static_cast<int>(base.screenRect.top);

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (::GetMonitorInfoW(::MonitorFromRect(&base.screenRect, MONITOR_DEFAULTTONEAREST), &monitor)
        != FALSE)
    {
        const int workLeft = static_cast<int>(monitor.rcWork.left);
        const int workTop = static_cast<int>(monitor.rcWork.top);
        left = std::clamp(left, workLeft,
            std::max(workLeft, static_cast<int>(monitor.rcWork.right) - base.width));
        top = std::clamp(top, workTop,
            std::max(workTop, static_cast<int>(monitor.rcWork.bottom) - base.height));
    }

    ::SetWindowPos(window, HWND_TOPMOST, left, top, base.width, base.height,
        SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ::UpdateWindow(window);

    // The toolbar: a translucent popup owned by the picture window, which is what keeps it above
    // its owner without either of them fighting for the top of the z-order.
    state.bar = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kBarClass, L"",
        WS_POPUP, 0, 0, 10, 10, window, nullptr, instance, nullptr);
    if (state.bar != nullptr)
    {
        LayoutBar(state);
        AttachTooltips(state);
        RenderBar(state);
        // UpdateLayeredWindow positions and paints, but it does not make a window visible.
        ::ShowWindow(state.bar, SW_SHOWNOACTIVATE);
    }

    ::SetForegroundWindow(window);
    ::SetFocus(window);

    // A modal loop of its own, like the region picker's: the editor is one gesture, and letting it
    // interleave with the service's messages would mean every unrelated handler had to know about
    // it. The loop ends on the state flag rather than WM_QUIT, which would stop the whole app.
    MSG message{};
    while (!state.finished && ::GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }

    ::ReleaseCapture();

    if (state.confirmed)
    {
        // Rendered again rather than reused: "copy" may already have run, and a stale copy of the
        // pixels is exactly the kind of cache that goes wrong the first time two paths disagree.
        if (RenderFinal(state))
        {
            outcome.image = std::move(state.rendered);
        }
        else
        {
            state.confirmed = false;
        }
    }

    outcome.confirmed = state.confirmed;
    outcome.copied = state.copied;
    outcome.saved = state.saved;
    outcome.savedPath = std::move(state.savedPath);

    g_editor = nullptr;

    if (state.tooltip != nullptr)
    {
        ::DestroyWindow(state.tooltip);
    }
    if (state.bar != nullptr)
    {
        ::DestroyWindow(state.bar);
    }
    ::DestroyWindow(window);

    if (state.baseDc != nullptr)
    {
        ::DeleteDC(state.baseDc);
    }
    if (state.baseBitmap != nullptr)
    {
        ::DeleteObject(state.baseBitmap);
    }
    if (state.textFont != nullptr)
    {
        ::DeleteObject(state.textFont);
    }

    return outcome;
}

} // namespace wintools::app
