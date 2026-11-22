/*
 * Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "DisplayRateController.h"

#include <gtest/gtest.h>

#include <chrono>

namespace {

using namespace std::chrono_literals;
using swappy::DisplayRateController;
using swappy::insertRefreshPeriod;
using swappy::periodToMillihertz;
using swappy::promoteDisplayRefreshPeriod;
using swappy::RefreshPeriodMap;

TEST(DisplayRateControllerTest, ConvertsPeriodsToRoundedIntegerMillihertzSafely) {
    EXPECT_EQ(periodToMillihertz(0ns), 0);
    EXPECT_EQ(periodToMillihertz(-10ms), 0);
    EXPECT_EQ(periodToMillihertz(4'166'667ns), 240'000);
    EXPECT_EQ(periodToMillihertz(8'333'333ns), 120'000);
    EXPECT_EQ(periodToMillihertz(12'500'000ns), 80'000);
    EXPECT_EQ(periodToMillihertz(16'666'666ns), 60'000);
    EXPECT_EQ(periodToMillihertz(16'666'667ns), 60'000);
    EXPECT_EQ(periodToMillihertz(20'833'333ns), 48'000);
    EXPECT_EQ(periodToMillihertz(24'999'995ns), 40'000);
    EXPECT_EQ(periodToMillihertz(25'000'000ns), 40'000);
    EXPECT_EQ(periodToMillihertz(29'166'667ns), 34'286);
    EXPECT_EQ(periodToMillihertz(33'333'333ns), 30'000);
    EXPECT_EQ(periodToMillihertz(41'666'667ns), 24'000);
}

TEST(DisplayRateControllerTest, PromotesSubThirtyHzPeriodsToIntegerHarmonicsSafely) {
    EXPECT_EQ(promoteDisplayRefreshPeriod(0ns), 0ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(-10ms), -10ms);
    EXPECT_EQ(promoteDisplayRefreshPeriod(16'666'667ns), 16'666'667ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(33'333'333ns), 33'333'333ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(33'333'334ns), 33'333'334ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(33'333'335ns), 16'666'668ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(40'000'000ns), 20'000'000ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(41'666'667ns), 20'833'334ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(50'000'000ns), 25'000'000ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(66'666'668ns), 33'333'334ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(100'000'000ns), 33'333'333ns);
    EXPECT_EQ(promoteDisplayRefreshPeriod(std::chrono::nanoseconds::max()), 33'333'334ns);
}

TEST(DisplayRateControllerTest, VoteFrameRateGuardsZeroAndVotesArrRates) {
    DisplayRateController controller;
    EXPECT_FALSE(controller.hasVoted());
    EXPECT_EQ(controller.lastVotedMillihertz(), 0);

    // Zero or negative effective periods never divide by zero or emit a vote.
    EXPECT_FALSE(controller.voteFrameRateHz(0ns, 0ns).has_value());
    EXPECT_FALSE(controller.voteFrameRateHz(-10ms, 0ns).has_value());
    EXPECT_FALSE(controller.hasVoted());

    // Initial 60Hz vote with zero minSwapDuration (resetFramePacing path) succeeds cleanly.
    const auto initial60 = controller.voteFrameRateHz(16'666'667ns, 0ns);
    ASSERT_TRUE(initial60.has_value());
    EXPECT_FLOAT_EQ(*initial60, 60.0f);
    EXPECT_TRUE(controller.hasVoted());
    EXPECT_EQ(controller.lastVotedMillihertz(), 60'000);

    // 1ns rounding noise stays within the vote margin and is suppressed.
    EXPECT_FALSE(controller.voteFrameRateHz(16'666'666ns, 0ns).has_value());
    EXPECT_EQ(controller.lastVotedMillihertz(), 60'000);

    // 1.0 Hz ARR steps within the >= 30 Hz band still emit votes outside the 2% margin.
    const auto vote32 = controller.voteFrameRateHz(31'250'000ns, 0ns);
    ASSERT_TRUE(vote32.has_value());
    EXPECT_FLOAT_EQ(*vote32, 32.0f);

    const auto vote31 = controller.voteFrameRateHz(32'258'065ns, 0ns);
    ASSERT_TRUE(vote31.has_value());
    EXPECT_FLOAT_EQ(*vote31, 31.0f);

    const auto vote30 = controller.voteFrameRateHz(33'333'333ns, 0ns);
    ASSERT_TRUE(vote30.has_value());
    EXPECT_FLOAT_EQ(*vote30, 30.0f);

    // minSwapDuration clamps faster target periods to the app-requested cap (40Hz -> 30Hz).
    const auto vote40 = controller.voteFrameRateHz(25'000'000ns, 0ns);
    ASSERT_TRUE(vote40.has_value());
    EXPECT_FLOAT_EQ(*vote40, 40.0f);

    const auto clamped30 = controller.voteFrameRateHz(12'500'000ns, 33'333'333ns);
    ASSERT_TRUE(clamped30.has_value());
    EXPECT_FLOAT_EQ(*clamped30, 30.0f);

    // Window replacement forces the next vote to re-issue even at the same rate.
    controller.onWindowChanged();
    EXPECT_EQ(controller.lastVotedMillihertz(), 0);
    const auto revoted30 = controller.voteFrameRateHz(33'333'333ns, 33'333'333ns);
    ASSERT_TRUE(revoted30.has_value());
    EXPECT_FLOAT_EQ(*revoted30, 30.0f);
}

TEST(DisplayRateControllerTest, SuppressesVotesWithinTwoPercentMarginAndVotesOutsideIt) {
    EXPECT_EQ(DisplayRateController::voteMarginMillihertz(50'000), 1'000);
    EXPECT_EQ(DisplayRateController::voteMarginMillihertz(16'000), 320);
    // Below 5 Hz the 0.1 Hz floor applies.
    EXPECT_EQ(DisplayRateController::voteMarginMillihertz(4'000), 100);

    DisplayRateController controller;
    ASSERT_TRUE(controller.voteFrameRateHz(20'000'000ns, 0ns).has_value()); // 50,000 mHz

    // 1,000 mHz below (49,000 mHz -> 20,408,163 ns) and above (51,000 mHz -> 19,607,843 ns)
    // stay within the 2% margin.
    EXPECT_FALSE(controller.voteFrameRateHz(20'408'163ns, 0ns).has_value());
    EXPECT_FALSE(controller.voteFrameRateHz(19'607'843ns, 0ns).has_value());
    EXPECT_EQ(controller.lastVotedMillihertz(), 50'000);

    // 1,001 mHz below (48,999 mHz -> 20,408,580 ns) crosses the margin and emits a vote.
    const auto vote = controller.voteFrameRateHz(20'408'580ns, 0ns);
    ASSERT_TRUE(vote.has_value());
    EXPECT_FLOAT_EQ(*vote, 48.999f);
    EXPECT_EQ(controller.lastVotedMillihertz(), 48'999);
}

TEST(DisplayRateControllerTest, JitteringSteadyTargetVotesOnce) {
    DisplayRateController controller;
    // A rolling-mean frame time wandering +/-0.2 ms around 22 ms (45.0-45.9 Hz)
    // re-voted on most calls with a 0.1 Hz deadband.
    int votes = 0;
    for (int i = 0; i < 600; ++i) {
        const auto jitter = std::chrono::microseconds((i * 37) % 401 - 200);
        if (controller.voteFrameRateHz(22ms + jitter, 16'666'667ns).has_value()) {
            ++votes;
        }
    }
    EXPECT_EQ(votes, 1);

    // A real rate change still votes: 22 ms -> 25 ms (40 Hz).
    const auto vote40 = controller.voteFrameRateHz(25ms, 16'666'667ns);
    ASSERT_TRUE(vote40.has_value());
    EXPECT_FLOAT_EQ(*vote40, 40.0f);
}

TEST(DisplayRateControllerTest, JitterAcrossFoldAndDivisorBoundariesVotesOnce) {
    RefreshPeriodMap physical;
    insertRefreshPeriod(physical, 8'333'333ns, 1);  // 120Hz physical mode
    insertRefreshPeriod(physical, 16'666'667ns, 2); // 60Hz physical mode
    RefreshPeriodMap teDivisors = physical;
    insertRefreshPeriod(teDivisors, 20'833'333ns, -1); // 48Hz ARR divisor
    insertRefreshPeriod(teDivisors, 25'000'000ns, -1); // 40Hz ARR divisor

    // A rolling-mean frame time wandering +/-0.2 ms across a selection boundary
    // alternated votes on every crossing: 30Hz vs a folded 120Hz (or 59.8Hz
    // without a map) around 33.33 ms, and 48Hz vs 40Hz around 41.67 ms.
    const auto countVotes = [](std::chrono::nanoseconds center, const RefreshPeriodMap* supported) {
        DisplayRateController controller;
        int votes = 0;
        for (int i = 0; i < 600; ++i) {
            const auto jitter = std::chrono::microseconds((i * 37) % 401 - 200);
            if (controller.voteFrameRateHz(center + jitter, 16'666'667ns, supported).has_value()) {
                ++votes;
            }
        }
        return votes;
    };
    EXPECT_EQ(countVotes(33'333'334ns, &physical), 1);
    EXPECT_EQ(countVotes(33'333'334ns, nullptr), 1);
    EXPECT_EQ(countVotes(41'666'667ns, &teDivisors), 1);
}

TEST(DisplayRateControllerTest, VotesAppFloorExactlyWithinTwoPercentOfLastVote) {
    DisplayRateController controller;
    // A recovering frame time approaches the 60 Hz app floor: 59.0 Hz votes.
    const auto vote59 = controller.voteFrameRateHz(16'949'153ns, 16'666'667ns);
    ASSERT_TRUE(vote59.has_value());
    EXPECT_FLOAT_EQ(*vote59, 59.0f);

    // 59.5 Hz is still a measured frame time and stays within the 2% margin.
    EXPECT_FALSE(controller.voteFrameRateHz(16'806'723ns, 16'666'667ns).has_value());

    // Once the frame time is clamped to the floor, the vote reaches 60 Hz exactly even though
    // it is within 2% of 59.0 Hz; a TE divisor panel would otherwise stay at 48 Hz.
    const auto vote60 = controller.voteFrameRateHz(12ms, 16'666'667ns);
    ASSERT_TRUE(vote60.has_value());
    EXPECT_FLOAT_EQ(*vote60, 60.0f);

    // Further frames under the floor repeat the same 60 Hz target and stay suppressed, and a
    // measured 59.5 Hz frame time stays within the 2% margin of 60 Hz.
    EXPECT_FALSE(controller.voteFrameRateHz(10ms, 16'666'667ns).has_value());
    EXPECT_FALSE(controller.voteFrameRateHz(16'806'723ns, 16'666'667ns).has_value());
}

TEST(DisplayRateControllerTest, RevotesSlowTargetOnceHeldVoteNoLongerCoversFrame) {
    DisplayRateController controller;
    // 60 ms is reachable when the app raises the auto-swap threshold, and folds
    // to its 2x harmonic: 30 ms (33,333 mHz).
    ASSERT_TRUE(controller.voteFrameRateHz(60ms, 16'666'667ns).has_value());

    // 60.6 ms (33,003 mHz folded) is within the 2% margin (666 mHz), and its frame time
    // without FRAME_MARGIN (59.6 ms) still fits two held 30 ms periods.
    EXPECT_FALSE(controller.voteFrameRateHz(60'600'000ns, 16'666'667ns).has_value());

    // 61.1 ms (32,733 mHz folded) is also within the 2% margin, but its frame time without
    // FRAME_MARGIN (60.1 ms) no longer fits two held 30 ms periods.
    const auto vote = controller.voteFrameRateHz(61'100'000ns, 16'666'667ns);
    ASSERT_TRUE(vote.has_value());
    EXPECT_FLOAT_EQ(*vote, 32.733f);
    EXPECT_EQ(controller.lastVotedMillihertz(), 32'733);
}

TEST(DisplayRateControllerTest, VoteFrameRateFoldsSubThirtyHzTargetsAndFloorsToHarmonics) {
    DisplayRateController controller;

    // 24 FPS (41.67ms) folds to 48 Hz; 20 FPS (50ms) folds to 40 Hz; 16 FPS (62.5ms)
    // folds to 32 Hz; 15 FPS (66.67ms) folds to 30 Hz.
    const auto vote24Fps = controller.voteFrameRateHz(41'666'667ns, 0ns);
    ASSERT_TRUE(vote24Fps.has_value());
    EXPECT_FLOAT_EQ(*vote24Fps, 48.0f);

    const auto vote20Fps = controller.voteFrameRateHz(50'000'000ns, 0ns);
    ASSERT_TRUE(vote20Fps.has_value());
    EXPECT_FLOAT_EQ(*vote20Fps, 40.0f);

    // An explicit 20 FPS minSwapDuration also folds to 40 Hz rather than voting 20 Hz.
    controller.onWindowChanged();
    const auto explicit20FpsFloor = controller.voteFrameRateHz(16'666'667ns, 50'000'000ns);
    ASSERT_TRUE(explicit20FpsFloor.has_value());
    EXPECT_FLOAT_EQ(*explicit20FpsFloor, 40.0f);

    const auto vote16Fps = controller.voteFrameRateHz(62'500'000ns, 0ns);
    ASSERT_TRUE(vote16Fps.has_value());
    EXPECT_FLOAT_EQ(*vote16Fps, 32.0f);

    const auto vote15Fps = controller.voteFrameRateHz(66'666'667ns, 0ns);
    ASSERT_TRUE(vote15Fps.has_value());
    EXPECT_FLOAT_EQ(*vote15Fps, 30.0f);

    // Extreme periods whose harmonic count exceeds 32-bit int must not truncate
    // to zero or overflow swap-duration arithmetic.
    controller.onWindowChanged();
    const auto extremeTarget = std::chrono::nanoseconds(33'333'334LL * (1LL << 32));
    const auto voteExtreme = controller.voteFrameRateHz(extremeTarget, 0ns);
    ASSERT_TRUE(voteExtreme.has_value());
    EXPECT_FLOAT_EQ(*voteExtreme, 30.0f);
    EXPECT_FALSE(controller.voteFrameRateHz(extremeTarget, 0ns).has_value());

    RefreshPeriodMap supported;
    insertRefreshPeriod(supported, 8'333'333ns, 1);
    insertRefreshPeriod(supported, 16'666'667ns, 2);
    controller.onWindowChanged();
    const auto voteExtremeWithMap = controller.voteFrameRateHz(extremeTarget, 0ns, &supported);
    ASSERT_TRUE(voteExtremeWithMap.has_value());
    EXPECT_FLOAT_EQ(*voteExtremeWithMap, 30.0f);
}

TEST(DisplayRateControllerTest,
     VoteFrameRateSelectsSupportedHarmonicOnDiscreteSixtyAndOneTwentyHzPanel) {
    RefreshPeriodMap supported;
    insertRefreshPeriod(supported, 8'333'333ns, 1);  // 120Hz physical mode
    insertRefreshPeriod(supported, 16'666'667ns, 2); // 60Hz physical mode

    DisplayRateController controller;

    // 34.4ms (~29.1 FPS): 120Hz * 5 = 41.67ms (24 FPS) beats 60Hz * 3 = 50.0ms (20 FPS),
    // avoiding a blind 58.14 Hz vote that would switch a 60/120Hz panel down to 60Hz.
    const auto vote29Fps = controller.voteFrameRateHz(34'400'000ns, 16'666'667ns, &supported);
    ASSERT_TRUE(vote29Fps.has_value());
    EXPECT_FLOAT_EQ(*vote29Fps, 120.0f);

    // 50.0ms (20.0 FPS): 60Hz * 3 and 120Hz * 6 both pace at 50.0ms within rounding margin,
    // preferring the longer 60Hz period over a synthetic 40Hz harmonic.
    const auto vote20Fps = controller.voteFrameRateHz(50'000'000ns, 16'666'667ns, &supported);
    ASSERT_TRUE(vote20Fps.has_value());
    EXPECT_FLOAT_EQ(*vote20Fps, 60.0f);
}

TEST(DisplayRateControllerTest, VoteFrameRateQuantizesSubThirtyHzDriftAcrossTeDivisorArrPeriods) {
    RefreshPeriodMap supported;
    insertRefreshPeriod(supported, 8'333'333ns, 1);   // 120Hz physical mode
    insertRefreshPeriod(supported, 12'500'000ns, -1); // 80Hz ARR divisor
    insertRefreshPeriod(supported, 16'666'667ns, 2);  // 60Hz physical mode
    insertRefreshPeriod(supported, 20'833'333ns, -1); // 48Hz ARR divisor
    insertRefreshPeriod(supported, 25'000'000ns, -1); // 40Hz ARR divisor
    insertRefreshPeriod(supported, 33'333'333ns, -1); // 30Hz ARR divisor
    insertRefreshPeriod(supported, 41'666'667ns, -1); // 24Hz ARR divisor (ignored: < 30Hz)

    DisplayRateController controller;

    // 34.4ms (~29.1 FPS): 80Hz * 3 = 37.5ms (26.7 FPS) beats 120Hz * 5 and 48Hz * 2 (41.67ms).
    const auto vote80Hz = controller.voteFrameRateHz(34'400'000ns, 16'666'667ns, &supported);
    ASSERT_TRUE(vote80Hz.has_value());
    EXPECT_FLOAT_EQ(*vote80Hz, 80.0f);

    // 38.0ms..41.0ms drift all snap to the 48Hz ARR divisor (2 * 20.83ms = 41.67ms),
    // emitting one 48.0 Hz vote and suppressing redundant calls across the band.
    const auto vote48Hz = controller.voteFrameRateHz(38'000'000ns, 16'666'667ns, &supported);
    ASSERT_TRUE(vote48Hz.has_value());
    EXPECT_FLOAT_EQ(*vote48Hz, 48.0f);
    EXPECT_FALSE(controller.voteFrameRateHz(39'500'000ns, 16'666'667ns, &supported).has_value());
    EXPECT_FALSE(controller.voteFrameRateHz(41'000'000ns, 16'666'667ns, &supported).has_value());
    EXPECT_EQ(controller.lastVotedMillihertz(), 48'000);
}

TEST(DisplayRateControllerTest, LegacyModeSelectionSkipsArrAndNonPositiveEntries) {
    RefreshPeriodMap supported;
    supported.emplace(0ns, 99);
    supported.emplace(-1ms, 98);
    insertRefreshPeriod(supported, 8'333'333ns, 1);   // 120Hz physical mode
    insertRefreshPeriod(supported, 11'111'111ns, 2);  // 90Hz physical mode
    insertRefreshPeriod(supported, 12'500'000ns, -1); // 80Hz ARR mode-less entry
    insertRefreshPeriod(supported, 16'666'667ns, 3);  // 60Hz physical mode
    insertRefreshPeriod(supported, 25'000'000ns, -1); // 40Hz ARR mode-less entry

    DisplayRateController controller;

    // For a 33.33ms (30fps) target, 120Hz*4, 90Hz*3, and 60Hz*2 all achieve 33.33ms;
    // 60Hz (mode 3) wins as the longest physical refresh period.
    const auto first = controller.selectDisplayMode(&supported, 33'333'333ns, 16'666'667ns);
    EXPECT_TRUE(first.changed);
    EXPECT_EQ(first.modeId, 3);
    EXPECT_EQ(first.refreshPeriod, 16'666'667ns);

    // Repeating the same selection does not re-issue a redundant mode switch.
    const auto repeat = controller.selectDisplayMode(&supported, 33'333'333ns, 16'666'667ns);
    EXPECT_FALSE(repeat.changed);
    EXPECT_EQ(repeat.modeId, 3);

    // A 25ms (40fps) target cannot select the -1 ARR entry; 120Hz*3 = 25ms (mode 1) wins.
    const auto fortyFps = controller.selectDisplayMode(&supported, 25'000'000ns, 8'333'333ns);
    EXPECT_TRUE(fortyFps.changed);
    EXPECT_EQ(fortyFps.modeId, 1);
    EXPECT_EQ(fortyFps.refreshPeriod, 8'333'333ns);
}

TEST(DisplayRateControllerTest, LegacyModeSelectionSkipsSubThirtyHzModesWhenHigherHarmonicExists) {
    RefreshPeriodMap supported;
    insertRefreshPeriod(supported, 8'333'333ns, 1);  // 120Hz physical mode
    insertRefreshPeriod(supported, 16'666'667ns, 2); // 60Hz physical mode
    insertRefreshPeriod(supported, 50'000'000ns, 3); // 20Hz physical mode

    DisplayRateController controller;
    const auto harmonicSelection =
            controller.selectDisplayMode(&supported, 50'000'000ns, 16'666'667ns);
    EXPECT_TRUE(harmonicSelection.changed);
    EXPECT_EQ(harmonicSelection.modeId, 2);
    EXPECT_EQ(harmonicSelection.refreshPeriod, 16'666'667ns);

    // A display exposing only a 24Hz physical mode still falls back to that mode.
    RefreshPeriodMap twentyFourHzOnly;
    insertRefreshPeriod(twentyFourHzOnly, 41'666'667ns, 7);
    DisplayRateController fallbackController;
    const auto fallbackSelection =
            fallbackController.selectDisplayMode(&twentyFourHzOnly, 41'666'667ns, 41'666'667ns);
    EXPECT_TRUE(fallbackSelection.changed);
    EXPECT_EQ(fallbackSelection.modeId, 7);
    EXPECT_EQ(fallbackSelection.refreshPeriod, 41'666'667ns);
}

} // namespace
