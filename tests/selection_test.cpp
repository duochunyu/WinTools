#include "test_framework.h"

#include "core/selection.h"

using namespace wintools::core;

namespace
{

/// A selection with room to spare around it, so the reaches are not clipped by the half-width rule.
RECT Wide()
{
    return RECT{ 100, 100, 400, 300 };
}

} // namespace

WINTOOLS_TEST(Selection_CornersWinOverTheEdges)
{
    const RECT box = Wide();

    CHECK(SelectionGrabAt(box, POINT{ 100, 100 }) == SelectionGrab::TopLeft);
    CHECK(SelectionGrabAt(box, POINT{ 400, 100 }) == SelectionGrab::TopRight);
    CHECK(SelectionGrabAt(box, POINT{ 100, 300 }) == SelectionGrab::BottomLeft);
    CHECK(SelectionGrabAt(box, POINT{ 400, 300 }) == SelectionGrab::BottomRight);

    // Just outside the corner: still the corner, which is what a user aiming at it actually hits.
    CHECK(SelectionGrabAt(box, POINT{ 96, 96 }) == SelectionGrab::TopLeft);
}

WINTOOLS_TEST(Selection_EdgesAreGrabbableAlongTheirWholeLength)
{
    const RECT box = Wide();

    // The middle of each line, where the drawn handle sits.
    CHECK(SelectionGrabAt(box, POINT{ 250, 100 }) == SelectionGrab::Top);
    CHECK(SelectionGrabAt(box, POINT{ 250, 300 }) == SelectionGrab::Bottom);
    CHECK(SelectionGrabAt(box, POINT{ 100, 200 }) == SelectionGrab::Left);
    CHECK(SelectionGrabAt(box, POINT{ 400, 200 }) == SelectionGrab::Right);

    // And far from it: the line itself is the target, not only the square in its middle. This is
    // the case that used to fall through to "start a new selection" and throw the frame away.
    CHECK(SelectionGrabAt(box, POINT{ 150, 100 }) == SelectionGrab::Top);
    CHECK(SelectionGrabAt(box, POINT{ 380, 300 }) == SelectionGrab::Bottom);
    CHECK(SelectionGrabAt(box, POINT{ 100, 130 }) == SelectionGrab::Left);
    CHECK(SelectionGrabAt(box, POINT{ 400, 270 }) == SelectionGrab::Right);

    // A few pixels outside the line still counts; a press further out is not on the frame at all.
    CHECK(SelectionGrabAt(box, POINT{ 96, 200 }) == SelectionGrab::Left);
    CHECK(SelectionGrabAt(box, POINT{ 250, 96 }) == SelectionGrab::Top);
    CHECK(SelectionGrabAt(box, POINT{ 90, 200 }) == SelectionGrab::None);
    CHECK(SelectionGrabAt(box, POINT{ 250, 80 }) == SelectionGrab::None);
}

WINTOOLS_TEST(Selection_InteriorCarriesTheWholeRectangle)
{
    const RECT box = Wide();

    CHECK(SelectionGrabAt(box, POINT{ 250, 200 }) == SelectionGrab::Move);
    // Inside, but past the edge bands: the size stays, the position follows.
    CHECK(SelectionGrabAt(box, POINT{ 130, 130 }) == SelectionGrab::Move);
    CHECK(SelectionGrabAt(box, POINT{ 380, 280 }) == SelectionGrab::Move);

    CHECK(SelectionGrabAt(box, POINT{ 10, 10 }) == SelectionGrab::None);
}

WINTOOLS_TEST(Selection_SmallestSelectionStillCarries)
{
    // The picker refuses anything under 8 px. At that size the nominal reaches would cover the
    // whole rectangle, and a selection that cannot be moved is a selection that has to be redrawn.
    const RECT box{ 0, 0, 8, 8 };

    CHECK(SelectionGrabAt(box, POINT{ 4, 4 }) == SelectionGrab::Move);
    CHECK(SelectionGrabAt(box, POINT{ 0, 0 }) == SelectionGrab::TopLeft);
    CHECK(SelectionGrabAt(box, POINT{ 8, 8 }) == SelectionGrab::BottomRight);
}

WINTOOLS_TEST(Selection_DegenerateBoxHasNoGrips)
{
    // A press that never became a drag leaves a zero-size rectangle. It has no grips at all: the
    // reaches would all be mirrored onto the same point.
    CHECK(SelectionGrabAt(RECT{ 50, 50, 50, 50 }, POINT{ 50, 50 }) == SelectionGrab::None);
    CHECK(SelectionGrabAt(RECT{ 50, 50, 50, 50 }, POINT{ 60, 60 }) == SelectionGrab::None);
}

WINTOOLS_TEST(Selection_HitIncludesTheFrameLine)
{
    const RECT box = Wide();

    // The frame is drawn centred on the boundary, so a click on the line is a click on the
    // selection: this is what decides whether a double click confirms.
    CHECK(SelectionHit(box, POINT{ 100, 200 }));
    CHECK(SelectionHit(box, POINT{ 400, 300 }));
    CHECK(SelectionHit(box, POINT{ 250, 200 }));
    CHECK(SelectionHit(box, POINT{ 99, 200 }) == false);
    CHECK(SelectionHit(box, POINT{ 401, 200 }) == false);
}
