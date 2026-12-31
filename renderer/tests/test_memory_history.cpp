// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#include "video_core/renderer_vulkan/memory_history.h"

using namespace Vulkan::MemoryLog;

TEST(MemoryHistory, EmptyHoldsNothing) {
    const History history;
    EXPECT_FALSE(history.Before(1000, 0));
    EXPECT_EQ(history.Worst().at_ms, 0u);
}

TEST(MemoryHistory, FindsTheSampleOfAnAge) {
    History history;
    for (u64 at = 250; at <= 10'000; at += 250) history.Note({.at_ms = at, .game_mb = u32(at)});
    EXPECT_EQ(history.Before(10'000, 0)->game_mb, 10'000u);
    EXPECT_EQ(history.Before(10'100, 1000)->game_mb, 9000u);
    EXPECT_EQ(history.Before(10'000, 9750)->game_mb, 250u);
    EXPECT_FALSE(history.Before(10'000, 9751));
}

TEST(MemoryHistory, KeepsAMinuteAndForgetsWhatIsOlder) {
    History history;
    u64 at = 0;
    for (u32 i = 0; i < History::Slots * 3; ++i) history.Note({.at_ms = at += History::PeriodMs, .ram_free_mb = i + 1, .waiting = 5000 - i});
    EXPECT_TRUE(history.Before(at, 60'000));
    EXPECT_FALSE(history.Before(at, History::Slots * History::PeriodMs));
    EXPECT_EQ(history.Worst().ram_free_mb, History::Slots * 2 + 1);
    EXPECT_EQ(history.Worst().waiting, 5000 - History::Slots * 2);
}

TEST(MemoryHistory, LowWhenRamOrCommitRunsOut) {
    EXPECT_FALSE(Low({}));
    EXPECT_FALSE(Low({.at_ms = 1, .ram_free_mb = 1024, .commit_left_mb = 2048}));
    EXPECT_TRUE(Low({.at_ms = 1, .ram_free_mb = 1023, .commit_left_mb = 16'000}));
    EXPECT_TRUE(Low({.at_ms = 1, .ram_free_mb = 8000, .commit_left_mb = 2047}));
}

TEST(MemoryHistory, DescribesVideoMemoryOnlyWhenKnown) {
    char text[320];
    Describe({.at_ms = 1, .game_mb = 11900, .ram_free_mb = 1800, .commit_left_mb = 16100, .video_used_mb = 3400, .video_budget_mb = 4200,
              .video_age_ms = 1200, .building = 4, .waiting = 670}, text, sizeof(text));
    EXPECT_EQ(std::string{text}, "game and driver 11900 MB, RAM free 1800 MB, commit left 16100 MB, video 3400 of 4200 MB (1.2 s old), "
                                 "builds 4 running, 670 waiting");
    Describe({.at_ms = 1}, text, sizeof(text));
    EXPECT_NE(std::string{text}.find("video not known"), std::string::npos);
    char tight[16];
    Describe({.at_ms = 1}, tight, sizeof(tight));
    EXPECT_EQ(std::string{tight}.size(), sizeof(tight) - 1);
}

TEST(MemoryHistory, NeverShowsAHalfWrittenSample) {
    History history;
    std::atomic<bool> stop{false};
    std::thread noting{[&] {
        for (u32 i = 1; !stop.load(std::memory_order_relaxed); ++i) {
            history.Note({.at_ms = i, .game_mb = i, .ram_free_mb = i, .commit_left_mb = i, .video_used_mb = i, .video_budget_mb = i,
                          .video_age_ms = i, .building = i, .waiting = i});
        }
    }};
    u32 seen = 0;
    for (u32 i = 0; i < 20'000; ++i) {
        const auto sample = history.Before(~u64{0} >> 1, 0);
        if (!sample) continue;
        ++seen;
        ASSERT_EQ(sample->at_ms, sample->game_mb);
        ASSERT_EQ(sample->at_ms, sample->waiting);
        ASSERT_EQ(sample->at_ms, sample->commit_left_mb);
    }
    stop.store(true);
    noting.join();
    EXPECT_GT(seen, 0u);
}
