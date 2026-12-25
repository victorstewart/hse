/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2026 The HSE authors
 */

#include <stdint.h>

#include <hse/util/platform.h>

#include <hse/test/mtf/framework.h>

#include "cn/cn_metrics.h"

MTF_BEGIN_UTEST_COLLECTION(cn_metrics_test);

/* Most operations take less than a millisecond, but many of them take long. */
MTF_DEFINE_UTEST(cn_metrics_test, merge_stats_time)
{
    struct cn_merge_stats_ops ops = { 0 }, before, diff;

    for (int i = 0; i < 10000; i++)
        count_ops(&ops, 1, 4096, 300000);

    ASSERT_EQ(10000, ops.op_cnt);
    ASSERT_EQ(10000 * 4096ul, ops.op_size);
    ASSERT_EQ(3000, cn_merge_stats_ops_ms(&ops));

    before = ops;
    count_ops(&ops, 2, 100, 7000000);
    cn_merge_stats_ops_diff(&diff, &ops, &before);
    ASSERT_EQ(2, diff.op_cnt);
    ASSERT_EQ(100, diff.op_size);
    ASSERT_EQ(7, cn_merge_stats_ops_ms(&diff));

    /* 100 days do not overflow. */
    count_ops(&ops, 1, 0, 100 * 86400 * 1000000000ul);
    ASSERT_EQ(100 * 86400 * 1000ul + 3007, cn_merge_stats_ops_ms(&ops));
}

MTF_END_UTEST_COLLECTION(cn_metrics_test)
