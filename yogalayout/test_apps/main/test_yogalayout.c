/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "sdkconfig.h"
#include "unity.h"
#include "unity_test_runner.h"

#include "yoga/Yoga.h"
#include "esp_yogalayout.h"

static float measured_text_width = 0.0f;
static char captured_log[256];
static size_t captured_log_length = 0;

static YGSize measure_text_width(YGNodeConstRef node, float width, YGMeasureMode width_mode,
                                 float height, YGMeasureMode height_mode)
{
    (void)node;
    (void)width;
    (void)width_mode;
    (void)height;
    (void)height_mode;
    return (YGSize) {
        .width = measured_text_width,
        .height = 14.0f,
    };
}

static YGSize measure_invalid(YGNodeConstRef node, float width, YGMeasureMode width_mode,
                              float height, YGMeasureMode height_mode)
{
    (void)node;
    (void)width;
    (void)width_mode;
    (void)height;
    (void)height_mode;
    return (YGSize) {
        .width = -1.0f,
        .height = -1.0f,
    };
}

static float fixed_baseline(YGNodeConstRef node, float width, float height)
{
    (void)width;
    (void)height;
    const float *offset = (const float *)YGNodeGetContext(node);
    return *offset;
}

static void reset_log_capture(void)
{
    captured_log[0] = '\0';
    captured_log_length = 0;
}

static int capture_log(const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    const int written = vsnprintf(captured_log, sizeof(captured_log), format, copy);
    va_end(copy);

    if (written > 0) {
        const size_t length = (size_t)written;
        const size_t max_length = sizeof(captured_log) - 1;
        captured_log_length = length < max_length ? length : max_length;
        captured_log[captured_log_length] = '\0';
    } else {
        captured_log_length = 0;
        captured_log[0] = '\0';
    }
    return written;
}

static void emit_yoga_warning(YGConfigRef config)
{
    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 100);
    YGNodeStyleSetHeight(root, 100);
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionRow);

    YGNodeRef leaf = YGNodeNewWithConfig(config);
    YGNodeSetMeasureFunc(leaf, measure_invalid);
    YGNodeInsertChild(root, leaf, 0);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    YGNodeFreeRecursive(root);
}

static size_t emit_and_capture_yoga_warning(YGConfigRef config)
{
    reset_log_capture();
    const vprintf_like_t previous = esp_log_set_vprintf(capture_log);
    emit_yoga_warning(config);
    esp_log_set_vprintf(previous);
    return captured_log_length;
}

TEST_CASE("yogalayout: a row with padding, gap and a flex child matches the expected rectangles",
          "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 240);
    YGNodeStyleSetHeight(root, 120);
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionRow);
    YGNodeStyleSetPadding(root, YGEdgeAll, 8);
    YGNodeStyleSetGap(root, YGGutterAll, 8);

    YGNodeRef sidebar = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(sidebar, 64);
    YGNodeInsertChild(root, sidebar, 0);

    YGNodeRef content = YGNodeNewWithConfig(config);
    YGNodeStyleSetFlexGrow(content, 1);
    YGNodeInsertChild(root, content, 1);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);

    const float root_left = YGNodeLayoutGetLeft(root);
    const float root_top = YGNodeLayoutGetTop(root);
    const float root_width = YGNodeLayoutGetWidth(root);
    const float root_height = YGNodeLayoutGetHeight(root);

    const float sidebar_left = YGNodeLayoutGetLeft(sidebar);
    const float sidebar_top = YGNodeLayoutGetTop(sidebar);
    const float sidebar_width = YGNodeLayoutGetWidth(sidebar);
    const float sidebar_height = YGNodeLayoutGetHeight(sidebar);

    const float content_left = YGNodeLayoutGetLeft(content);
    const float content_top = YGNodeLayoutGetTop(content);
    const float content_width = YGNodeLayoutGetWidth(content);
    const float content_height = YGNodeLayoutGetHeight(content);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_EQUAL_FLOAT(0.0f, root_left);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, root_top);
    TEST_ASSERT_EQUAL_FLOAT(240.0f, root_width);
    TEST_ASSERT_EQUAL_FLOAT(120.0f, root_height);

    TEST_ASSERT_EQUAL_FLOAT(8.0f, sidebar_left);
    TEST_ASSERT_EQUAL_FLOAT(8.0f, sidebar_top);
    TEST_ASSERT_EQUAL_FLOAT(64.0f, sidebar_width);
    TEST_ASSERT_EQUAL_FLOAT(104.0f, sidebar_height);

    /* 240 - 2 * 8 (padding) - 64 (sidebar) - 8 (gap) */
    TEST_ASSERT_EQUAL_FLOAT(80.0f, content_left);
    TEST_ASSERT_EQUAL_FLOAT(8.0f, content_top);
    TEST_ASSERT_EQUAL_FLOAT(152.0f, content_width);
    TEST_ASSERT_EQUAL_FLOAT(104.0f, content_height);
}

TEST_CASE("yogalayout: percentages, centering and margins are resolved against the parent", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 200);
    YGNodeStyleSetHeight(root, 100);
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionRow);
    YGNodeStyleSetJustifyContent(root, YGJustifyCenter);
    YGNodeStyleSetAlignItems(root, YGAlignCenter);

    YGNodeRef child = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidthPercent(child, 50);
    YGNodeStyleSetHeight(child, 40);
    YGNodeStyleSetMargin(child, YGEdgeLeft, 10);
    YGNodeInsertChild(root, child, 0);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);

    const float child_width = YGNodeLayoutGetWidth(child);
    const float child_height = YGNodeLayoutGetHeight(child);
    const float child_left = YGNodeLayoutGetLeft(child);
    const float child_top = YGNodeLayoutGetTop(child);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    /* The 50% width is 100 px; centering puts the 100 + 10 (left margin) box
     * at (200 - 110) / 2, so the child starts after its margin. */
    TEST_ASSERT_EQUAL_FLOAT(100.0f, child_width);
    TEST_ASSERT_EQUAL_FLOAT(40.0f, child_height);
    TEST_ASSERT_EQUAL_FLOAT(55.0f, child_left);
    TEST_ASSERT_EQUAL_FLOAT(30.0f, child_top);
}

TEST_CASE("yogalayout: a flex child fills the space the root gives it", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 320);
    YGNodeStyleSetHeight(root, 240);
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionColumn);

    YGNodeRef child = YGNodeNewWithConfig(config);
    YGNodeStyleSetFlexGrow(child, 1);
    YGNodeInsertChild(root, child, 0);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const float child_width = YGNodeLayoutGetWidth(child);
    const float child_height = YGNodeLayoutGetHeight(child);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_EQUAL_FLOAT(320.0f, child_width);
    TEST_ASSERT_EQUAL_FLOAT(240.0f, child_height);
}

TEST_CASE("yogalayout: a measured leaf asks its measure function only when it changes", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();
    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 320);
    YGNodeStyleSetHeight(root, 240);
    /* A row lays the leaf out on the main axis, so its width is the one the
     * measure callback reports rather than a stretch to the root's width. */
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionRow);

    YGNodeRef leaf = YGNodeNewWithConfig(config);
    YGNodeSetMeasureFunc(leaf, measure_text_width);
    YGNodeInsertChild(root, leaf, 0);

    measured_text_width = 40.0f;
    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const float initial_width = YGNodeLayoutGetWidth(leaf);

    /* The cache answers while nothing is marked dirty. */
    measured_text_width = 120.0f;
    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const float cached_width = YGNodeLayoutGetWidth(leaf);

    /* Marking the node dirty is what makes the new width visible. */
    YGNodeSetHasNewLayout(leaf, false);
    YGNodeMarkDirty(leaf);
    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const float updated_width = YGNodeLayoutGetWidth(leaf);
    const bool has_new_layout = YGNodeGetHasNewLayout(leaf);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_EQUAL_FLOAT(40.0f, initial_width);
    TEST_ASSERT_EQUAL_FLOAT(40.0f, cached_width);
    TEST_ASSERT_EQUAL_FLOAT(120.0f, updated_width);
    TEST_ASSERT_TRUE(has_new_layout);
}

TEST_CASE("yogalayout: a style setter marks the tree dirty, a repeated one does not", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();
    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 100);
    YGNodeStyleSetHeight(root, 100);
    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const bool dirty_after_first_layout = YGNodeIsDirty(root);

    YGNodeStyleSetWidth(root, 200);
    const bool dirty_after_change = YGNodeIsDirty(root);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const bool dirty_after_second_layout = YGNodeIsDirty(root);

    /* Yoga compares before marking: the same value again costs nothing. */
    YGNodeStyleSetWidth(root, 200);
    const bool dirty_after_repeat = YGNodeIsDirty(root);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_FALSE(dirty_after_first_layout);
    TEST_ASSERT_TRUE(dirty_after_change);
    TEST_ASSERT_FALSE(dirty_after_second_layout);
    TEST_ASSERT_FALSE(dirty_after_repeat);
}

TEST_CASE("yogalayout: the ESP-IDF logger forwards Yoga diagnostics and honors the tag level",
          "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();
    YGConfigSetLogger(config, esp_yogalayout_logger);

    esp_log_level_set("yoga", ESP_LOG_VERBOSE);
    const size_t forwarded = emit_and_capture_yoga_warning(config);
    const bool has_message =
        strstr(captured_log, "Measure function returned an invalid dimension") != NULL;

#ifndef CONFIG_LOG_TAG_LEVEL_IMPL_NONE
    esp_log_level_set("yoga", ESP_LOG_ERROR);
    const size_t filtered = emit_and_capture_yoga_warning(config);

    esp_log_level_set("yoga", ESP_LOG_WARN);
    const size_t enabled = emit_and_capture_yoga_warning(config);
#endif

    esp_log_level_set("yoga", ESP_LOG_VERBOSE);
    YGConfigFree(config);

    TEST_ASSERT_GREATER_THAN_UINT(0, (unsigned)forwarded);
    TEST_ASSERT_TRUE(has_message);

#ifndef CONFIG_LOG_TAG_LEVEL_IMPL_NONE
    TEST_ASSERT_EQUAL_UINT(0, (unsigned)filtered);
    TEST_ASSERT_GREATER_THAN_UINT(0, (unsigned)enabled);
#endif
}

TEST_CASE("yogalayout: web defaults enable row direction and flexShrink", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();
    YGConfigSetUseWebDefaults(config, true);

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 100);
    YGNodeStyleSetHeight(root, 40);

    YGNodeRef first = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(first, 80);
    YGNodeStyleSetHeight(first, 40);
    YGNodeInsertChild(root, first, 0);

    YGNodeRef second = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(second, 80);
    YGNodeStyleSetHeight(second, 40);
    YGNodeInsertChild(root, second, 1);

    /* Without setting flexDirection or flexShrink explicitly, web defaults lay
     * the items out in a row and shrink both equally from 80 to 50. */
    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);

    const float first_left = YGNodeLayoutGetLeft(first);
    const float first_top = YGNodeLayoutGetTop(first);
    const float first_width = YGNodeLayoutGetWidth(first);
    const float first_height = YGNodeLayoutGetHeight(first);

    const float second_left = YGNodeLayoutGetLeft(second);
    const float second_top = YGNodeLayoutGetTop(second);
    const float second_width = YGNodeLayoutGetWidth(second);
    const float second_height = YGNodeLayoutGetHeight(second);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_EQUAL_FLOAT(0.0f, first_left);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, first_top);
    TEST_ASSERT_EQUAL_FLOAT(50.0f, first_width);
    TEST_ASSERT_EQUAL_FLOAT(40.0f, first_height);

    TEST_ASSERT_EQUAL_FLOAT(50.0f, second_left);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, second_top);
    TEST_ASSERT_EQUAL_FLOAT(50.0f, second_width);
    TEST_ASSERT_EQUAL_FLOAT(40.0f, second_height);
}

TEST_CASE("yogalayout: flexWrap wraps items and absolute children ignore flow", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 100);
    YGNodeStyleSetHeight(root, 80);
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionRow);
    YGNodeStyleSetFlexWrap(root, YGWrapWrap);

    YGNodeRef first = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(first, 60);
    YGNodeStyleSetHeight(first, 20);
    YGNodeInsertChild(root, first, 0);

    YGNodeRef second = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(second, 60);
    YGNodeStyleSetHeight(second, 20);
    YGNodeInsertChild(root, second, 1);

    YGNodeRef badge = YGNodeNewWithConfig(config);
    YGNodeStyleSetPositionType(badge, YGPositionTypeAbsolute);
    YGNodeStyleSetPosition(badge, YGEdgeTop, 4);
    YGNodeStyleSetPosition(badge, YGEdgeRight, 4);
    YGNodeStyleSetWidth(badge, 16);
    YGNodeStyleSetHeight(badge, 12);
    YGNodeInsertChild(root, badge, 2);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);

    const float first_left = YGNodeLayoutGetLeft(first);
    const float first_top = YGNodeLayoutGetTop(first);

    const float second_left = YGNodeLayoutGetLeft(second);
    const float second_top = YGNodeLayoutGetTop(second);

    const float badge_left = YGNodeLayoutGetLeft(badge);
    const float badge_top = YGNodeLayoutGetTop(badge);
    const float badge_width = YGNodeLayoutGetWidth(badge);
    const float badge_height = YGNodeLayoutGetHeight(badge);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_EQUAL_FLOAT(0.0f, first_left);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, first_top);

    /* 60 + 60 > 100, so the second item wraps to the next line. */
    TEST_ASSERT_EQUAL_FLOAT(0.0f, second_left);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, second_top);

    /* Anchored 4 px from top and right: left = 100 - 4 - 16 = 80. */
    TEST_ASSERT_EQUAL_FLOAT(80.0f, badge_left);
    TEST_ASSERT_EQUAL_FLOAT(4.0f, badge_top);
    TEST_ASSERT_EQUAL_FLOAT(16.0f, badge_width);
    TEST_ASSERT_EQUAL_FLOAT(12.0f, badge_height);
}

TEST_CASE("yogalayout: pointScaleFactor snaps layout results to the pixel grid", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();
    YGConfigSetPointScaleFactor(config, 2.0f);

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 20);
    YGNodeStyleSetHeight(root, 20);

    YGNodeRef child = YGNodeNewWithConfig(config);
    YGNodeStyleSetMargin(child, YGEdgeLeft, 0.3f);
    YGNodeStyleSetMargin(child, YGEdgeTop, 0.7f);
    YGNodeStyleSetWidth(child, 10.2f);
    YGNodeStyleSetHeight(child, 10.3f);
    YGNodeInsertChild(root, child, 0);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);

    const float child_left = YGNodeLayoutGetLeft(child);
    const float child_top = YGNodeLayoutGetTop(child);
    const float child_width = YGNodeLayoutGetWidth(child);
    const float child_height = YGNodeLayoutGetHeight(child);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    /* At 2 px/pt the grid step is 0.5 pt:
     *   left   = round(0.3 * 2) / 2 = 0.5, right  = round(10.5 * 2) / 2 = 10.5 -> width  = 10.0
     *   top    = round(0.7 * 2) / 2 = 0.5, bottom = round(11.0 * 2) / 2 = 11.0 -> height = 10.5 */
    TEST_ASSERT_EQUAL_FLOAT(0.5f, child_left);
    TEST_ASSERT_EQUAL_FLOAT(0.5f, child_top);
    TEST_ASSERT_EQUAL_FLOAT(10.0f, child_width);
    TEST_ASSERT_EQUAL_FLOAT(10.5f, child_height);
}

TEST_CASE("yogalayout: baseline alignment lines items up on their reported baseline",
          "[yogalayout]")
{
    float first_baseline = 30.0f;
    float second_baseline = 10.0f;

    YGConfigRef config = YGConfigNew();

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 200);
    YGNodeStyleSetHeight(root, 100);
    YGNodeStyleSetFlexDirection(root, YGFlexDirectionRow);
    YGNodeStyleSetAlignItems(root, YGAlignBaseline);

    YGNodeRef first = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(first, 40);
    YGNodeStyleSetHeight(first, 40);
    YGNodeSetContext(first, &first_baseline);
    YGNodeSetBaselineFunc(first, fixed_baseline);
    YGNodeInsertChild(root, first, 0);

    YGNodeRef second = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(second, 40);
    YGNodeStyleSetHeight(second, 20);
    YGNodeSetContext(second, &second_baseline);
    YGNodeSetBaselineFunc(second, fixed_baseline);
    YGNodeInsertChild(root, second, 1);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);

    const float first_top = YGNodeLayoutGetTop(first);
    const float second_top = YGNodeLayoutGetTop(second);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    /* Both baselines align at y = 30: first starts at 0, second at 30 - 10 = 20. */
    TEST_ASSERT_EQUAL_FLOAT(0.0f, first_top);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, second_top);
}
