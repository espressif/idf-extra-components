/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <exception>

#include "sdkconfig.h"
#include "unity.h"
#include "unity_test_runner.h"

#include "yoga/Yoga.h"

TEST_CASE("yogalayout: layout works from a C++ translation unit", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();

    YGNodeRef root = YGNodeNewWithConfig(config);
    YGNodeStyleSetWidth(root, 120);
    YGNodeStyleSetHeight(root, 60);

    YGNodeRef child = YGNodeNewWithConfig(config);
    YGNodeStyleSetFlexGrow(child, 1);
    YGNodeInsertChild(root, child, 0);

    YGNodeCalculateLayout(root, YGUndefined, YGUndefined, YGDirectionLTR);
    const float child_width = YGNodeLayoutGetWidth(child);
    const float child_height = YGNodeLayoutGetHeight(child);

    YGNodeFreeRecursive(root);
    YGConfigFree(config);

    TEST_ASSERT_EQUAL_FLOAT(120.0f, child_width);
    TEST_ASSERT_EQUAL_FLOAT(60.0f, child_height);
}

#if CONFIG_COMPILER_CXX_EXCEPTIONS
TEST_CASE("yogalayout: an invalid style is a C++ exception, not an abort", "[yogalayout]")
{
    YGConfigRef config = YGConfigNew();

    /* Yoga validates the point scale factor with assertFatal(), which throws
     * std::logic_error when the build has C++ exceptions enabled. */
    bool caught = false;
    try {
        YGConfigSetPointScaleFactor(config, -1.0f);
    } catch (const std::exception &) {
        caught = true;
    }

    YGConfigFree(config);
    TEST_ASSERT_TRUE(caught);
}
#endif // CONFIG_COMPILER_CXX_EXCEPTIONS
