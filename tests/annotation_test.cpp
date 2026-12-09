#include "test_framework.h"

#include "core/annotation.h"

using namespace wintools::core;

WINTOOLS_TEST(Annotation_ArrowHeadPointsFromTailToTip)
{
    // A horizontal arrow pointing right: the head sits behind the tip, symmetric about the shaft.
    const auto head = ArrowHead(POINT{ 0, 100 }, POINT{ 200, 100 }, 3);

    CHECK_EQ(head[0].x, 200);
    CHECK_EQ(head[0].y, 100);
    CHECK(head[1].x < head[0].x);
    CHECK(head[2].x < head[0].x);
    CHECK(head[1].y > head[0].y);
    CHECK(head[2].y < head[0].y);

    // Mirrored about the shaft, so the arrow does not lean.
    CHECK_EQ(head[1].x, head[2].x);
    CHECK_EQ(head[1].y - head[0].y, head[0].y - head[2].y);
}

WINTOOLS_TEST(Annotation_ArrowHeadGrowsWithTheStroke)
{
    const auto thin = ArrowHead(POINT{ 0, 0 }, POINT{ 300, 0 }, 2);
    const auto thick = ArrowHead(POINT{ 0, 0 }, POINT{ 300, 0 }, 10);

    const int thinLength = thin[0].x - thin[1].x;
    const int thickLength = thick[0].x - thick[1].x;
    CHECK(thickLength > thinLength);
    // The floor keeps a hairline from growing a pin head.
    CHECK(thinLength >= 12);
}

WINTOOLS_TEST(Annotation_ArrowHeadOfAZeroLengthDragCollapses)
{
    const auto head = ArrowHead(POINT{ 50, 50 }, POINT{ 50, 50 }, 3);
    CHECK_EQ(head[0].x, 50);
    CHECK_EQ(head[1].x, 50);
    CHECK_EQ(head[2].y, 50);
}

WINTOOLS_TEST(Annotation_AClickIsDegenerateButAShortLineIsNot)
{
    Annotation arrow;
    arrow.tool = AnnotationTool::Arrow;
    arrow.from = POINT{ 10, 10 };
    arrow.to = POINT{ 11, 12 };
    CHECK(IsDegenerate(arrow));

    // Two pixels tall but 300 wide is a line the user drew on purpose.
    arrow.to = POINT{ 310, 12 };
    CHECK(!IsDegenerate(arrow));
}

WINTOOLS_TEST(Annotation_EmptyTextAndSinglePointPenAreDegenerate)
{
    Annotation text;
    text.tool = AnnotationTool::Text;
    CHECK(IsDegenerate(text));

    text.text = L"标注";
    CHECK(!IsDegenerate(text));

    Annotation pen;
    pen.tool = AnnotationTool::Pen;
    pen.points.push_back(POINT{ 5, 5 });
    CHECK(IsDegenerate(pen));

    pen.points.push_back(POINT{ 6, 6 });
    CHECK(!IsDegenerate(pen));
}

WINTOOLS_TEST(Annotation_BoundsCoverTheStrokeAndBothCorners)
{
    Annotation box;
    box.tool = AnnotationTool::Rectangle;
    box.from = POINT{ 100, 100 };
    box.to = POINT{ 40, 60 };
    box.strokeWidth = 6;

    const RECT bounds = AnnotationBounds(box);

    // Both corners are inside, whichever way the user dragged.
    CHECK(bounds.left <= 40);
    CHECK(bounds.top <= 60);
    CHECK(bounds.right >= 100);
    CHECK(bounds.bottom >= 100);

    // Grown by the stroke so the frame is never clipped by its own repaint rectangle.
    CHECK(bounds.left <= 40 - 6);
    CHECK(bounds.right >= 100 + 6);
}

WINTOOLS_TEST(Annotation_MosaicStrokeIsMeasuredLikeAFreehandOne)
{
    Annotation mosaic;
    mosaic.tool = AnnotationTool::Mosaic;
    mosaic.strokeWidth = 24;
    mosaic.points = { POINT{ 50, 50 }, POINT{ 150, 90 } };

    CHECK(!IsDegenerate(mosaic));

    const RECT bounds = AnnotationBounds(mosaic);
    // The brush is wide, and the repaint rectangle has to cover all of it or the pixelation is
    // left behind as a smear when the stroke moves.
    CHECK(bounds.left <= 50 - 24);
    CHECK(bounds.right >= 150 + 24);
    CHECK(bounds.top <= 50 - 24);
    CHECK(bounds.bottom >= 90 + 24);

    mosaic.points.pop_back();
    CHECK(IsDegenerate(mosaic));
}

WINTOOLS_TEST(Annotation_TextBoundsUseTheMeasuredExtent)
{
    Annotation text;
    text.tool = AnnotationTool::Text;
    text.from = POINT{ 20, 30 };
    text.textExtent = SIZE{ 120, 26 };
    text.strokeWidth = 2;

    const RECT bounds = AnnotationBounds(text);
    CHECK(bounds.left <= 20);
    CHECK(bounds.top <= 30);
    CHECK(bounds.right >= 140);
    CHECK(bounds.bottom >= 56);
}
