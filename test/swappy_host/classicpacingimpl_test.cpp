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

#include "ClassicPacingImpl.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <utility>

using namespace swappy;
using namespace std::chrono_literals;

using std::chrono::nanoseconds;
using TimePoint = FrameDurations::TimePoint;

namespace {

constexpr nanoseconds k60Hz = 16666667ns;
constexpr nanoseconds k40Hz = 25000000ns;
constexpr nanoseconds k30Hz = 33333334ns;
constexpr nanoseconds k120Hz = 8333333ns;
constexpr VotableRefreshPeriods kSetFrameRateVotable{.usesSetFrameRate = true};

// Enough 60 Hz frames to span strictly more than FrameDurations' 2 s sample
// window (> 120 intervals), so hasEnoughSamples() is satisfied.
constexpr int kFramesToFillWindow = 130;

TimePoint feed(FrameDurations& durations, TimePoint start, int count, nanoseconds spacing,
               nanoseconds cpu, nanoseconds gpu = 0ns, bool miss = false) {
    TimePoint now = start;
    for (int i = 0; i < count; ++i) {
        durations.add(FrameDuration(cpu, gpu, miss), now);
        now += spacing;
    }
    return now;
}

RefreshPeriodMap makePhysical60And120HzPeriods() {
    RefreshPeriodMap periods;
    insertRefreshPeriod(periods, k120Hz, 1);
    insertRefreshPeriod(periods, k60Hz, 2);
    return periods;
}

} // namespace

TEST(ClassicPacingImplTest, InsufficientSamplesReturnsEmptyDecision) {
    ClassicPacingImplementation pacing;
    LadderState state = {2, PipelineMode::Off};
    FrameDurations durations;
    ASSERT_FALSE(durations.hasEnoughSamples());

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, durations, k60Hz,
                                      0ns, 50ms, true, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 2);
    EXPECT_EQ(result.pipelineMode, PipelineMode::Off);
    EXPECT_FALSE(result.vote.emitted());
    EXPECT_FALSE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, OverBudgetAdvancesIntervalAndClearsDurations) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::On};
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, durations, k60Hz,
                                      0ns, 50ms, true, kSetFrameRateVotable);

    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 2);
    EXPECT_EQ(result.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
    EXPECT_FALSE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, SteadyStatePreservesDurations) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::Off};
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 8ms);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, durations, k60Hz,
                                      0ns, 50ms, true, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 1);
    EXPECT_EQ(result.pipelineMode, PipelineMode::Off);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 9'000'000.f, 0.05f);
    EXPECT_TRUE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, MissedFramesWithinBudgetRestoresPipeliningWithoutClearingDurations) {
    ClassicPacingImplementation pacing;
    LadderState state = {2, PipelineMode::Off};
    FrameDurations durations;
    // 22ms + 1ms FRAME_MARGIN <= 2 * 16.67ms upper bound: swapSlower restores
    // PipelineMode::On without changing autoSwapInterval or setting configChanged.
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, durations, k60Hz,
                                      0ns, 50ms, true, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 2);
    EXPECT_EQ(result.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
    EXPECT_TRUE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeUsesMeasuredPipelineFrameTimeAndInitialVote) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::On};
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms);
    ASSERT_TRUE(durations.hasEnoughSamples());
    EXPECT_GT(durations.getAverageFrameTime().getTime(PipelineMode::On), 0ns);

    TimingChange change;
    change.newRefreshPeriod = k120Hz;
    change.swapDuration = k120Hz;

    const PacingResult result =
            pacing.onDisplayTimingsChanged(state.autoSwapInterval, state.pipelineMode, durations,
                                           change, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 3);
    EXPECT_EQ(result.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
    EXPECT_TRUE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeFallsBackWhenNoSamples) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::Off};
    FrameDurations durations;
    ASSERT_FALSE(durations.hasEnoughSamples());

    TimingChange change;
    change.newRefreshPeriod = k60Hz;
    change.swapDuration = 33333334ns;

    const PacingResult result =
            pacing.onDisplayTimingsChanged(state.autoSwapInterval, state.pipelineMode, durations,
                                           change);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 2);
    EXPECT_EQ(result.pipelineMode, PipelineMode::On);
    EXPECT_FALSE(result.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeClampsLongStallToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    TimingChange change;
    change.newRefreshPeriod = k60Hz;
    change.swapDuration = k120Hz;
    change.autoSwapIntervalThreshold = 50ms;

    const PacingResult timingResult =
            pacing.onDisplayTimingsChanged(6, PipelineMode::On, durations, change);

    // 76ms pipelined implies interval 5 on 60Hz (83.3ms), clamped to 3 (50.0ms).
    EXPECT_EQ(timingResult.autoSwapInterval, 3);
    EXPECT_EQ(timingResult.pipelineMode, PipelineMode::On);
    EXPECT_TRUE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, ThresholdOnlyChangeReportsReclampAsConfigChange) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    // Tightening the ceiling to 60fps re-clamps interval 4 to 2 on 120Hz.
    TimingChange tightened;
    tightened.oldRefreshPeriod = k120Hz;
    tightened.newRefreshPeriod = k120Hz;
    tightened.swapDuration = k60Hz;
    tightened.autoSwapIntervalThreshold = k60Hz;
    tightened.autoSwapIntervalThresholdChanged = true;
    const PacingResult reclamped =
            pacing.onDisplayTimingsChanged(4, PipelineMode::On, durations, tightened);
    EXPECT_EQ(reclamped.autoSwapInterval, 2);
    EXPECT_TRUE(reclamped.configChanged);

    // Already within the new ceiling: nothing to report.
    const PacingResult unchanged =
            pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations, tightened);
    EXPECT_EQ(unchanged.autoSwapInterval, 2);
    EXPECT_FALSE(unchanged.configChanged);

    // A same-frame app floor change owns the update, so it is not reported.
    TimingChange withFloorChange = tightened;
    withFloorChange.swapDurationChanged = true;
    const PacingResult floorChanged =
            pacing.onDisplayTimingsChanged(4, PipelineMode::On, durations, withFloorChange);
    EXPECT_EQ(floorChanged.autoSwapInterval, 2);
    EXPECT_FALSE(floorChanged.configChanged);
}

TEST(ClassicPacingImplTest, UpdateSwapIntervalClampsRefreshRateVoteToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult downshiftResult =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, k120Hz, k120Hz, 50ms, true,
                                      kSetFrameRateVotable);

    EXPECT_TRUE(downshiftResult.configChanged);
    EXPECT_EQ(downshiftResult.autoSwapInterval, 6);
    ASSERT_TRUE(downshiftResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*downshiftResult.vote.frameRateHz, 40.0f, 0.05f);
}

TEST(ClassicPacingImplTest, UnpacedAutoSwapThresholdVotesRequestedFloorInsteadOfStallDuration) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, 40ms, 40ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult unpacedResult =
            pacing.updateSwapInterval(2, PipelineMode::On, durations, k120Hz, k60Hz, 0ns, true,
                                      kSetFrameRateVotable);

    EXPECT_FALSE(unpacedResult.configChanged);
    EXPECT_EQ(unpacedResult.autoSwapInterval, 2);
    ASSERT_TRUE(unpacedResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*unpacedResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, SlowRefreshPeriodWithoutAppFloorVotesUpToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, 50ms, 45ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult recoveryResult =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, 50ms, 0ns, 33'333'333ns, true,
                                      kSetFrameRateVotable);

    EXPECT_FALSE(recoveryResult.configChanged);
    EXPECT_EQ(recoveryResult.autoSwapInterval, 1);
    ASSERT_TRUE(recoveryResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*recoveryResult.vote.frameRateHz, 30.0f, 0.05f);
}

TEST(ClassicPacingImplTest, UnpacedAutoSwapThresholdWithoutAppFloorEmitsNoVote) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, 40ms, 40ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult unpacedResult =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, k120Hz, 0ns, 0ns, true,
                                      kSetFrameRateVotable);

    EXPECT_FALSE(unpacedResult.configChanged);
    EXPECT_EQ(unpacedResult.autoSwapInterval, 1);
    EXPECT_FALSE(unpacedResult.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeWithoutAppFloorVotesUpToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    FrameDurations emptyDurations;
    const TimingChange slowStartupChange{
            .oldRefreshPeriod = 50ms,
            .newRefreshPeriod = 50ms,
            .swapDuration = 0ns,
            .autoSwapIntervalThreshold = 33'333'333ns,
    };

    // Initial timing setup (!hasVoted()): votes immediately to 30 Hz limit.
    const PacingResult startupResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, emptyDurations, slowStartupChange,
                                           kSetFrameRateVotable);
    EXPECT_EQ(startupResult.autoSwapInterval, 1);
    ASSERT_TRUE(startupResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*startupResult.vote.frameRateHz, 30.0f, 0.05f);

    // Seed a 60 Hz vote so hasVoted() is true, then drop passively to 20 Hz
    // (50 ms): autoSwapInterval (1) > ceiling (0) triggers immediate 30 Hz
    // recovery without waiting for a full sample window.
    ASSERT_TRUE(pacing.voteRefreshPeriod(k60Hz, 0ns, kSetFrameRateVotable).emitted());
    const TimingChange passiveDropChange{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = 50ms,
            .swapDuration = 0ns,
            .autoSwapIntervalThreshold = 33'333'333ns,
    };
    const PacingResult passiveDropResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, emptyDurations, passiveDropChange,
                                           kSetFrameRateVotable);
    EXPECT_EQ(passiveDropResult.autoSwapInterval, 1);
    ASSERT_TRUE(passiveDropResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*passiveDropResult.vote.frameRateHz, 30.0f, 0.05f);

    // Explicit unpaced opt-out (threshold == 0ns) with unset floor emits no vote.
    const TimingChange unpacedDropChange{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = 50ms,
            .swapDuration = 0ns,
            .autoSwapIntervalThreshold = 0ns,
    };
    const PacingResult unpacedDropResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, emptyDurations, unpacedDropChange,
                                           kSetFrameRateVotable);
    EXPECT_FALSE(unpacedDropResult.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeSelectsLegacyDisplayModeAndWindowChangeRearmsVote) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods legacyVotable{.periods = &periods, .usesSetFrameRate = false};

    FrameDurations durations;
    TimingChange change{
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .swapDurationChanged = true,
    };
    const PacingResult modeResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, durations, change, legacyVotable);
    EXPECT_EQ(modeResult.autoSwapInterval, 2);
    ASSERT_TRUE(modeResult.vote.displayModeId.has_value());
    EXPECT_EQ(*modeResult.vote.displayModeId, 2);

    const RefreshRateVote firstArrVote =
            pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable);
    ASSERT_TRUE(firstArrVote.frameRateHz.has_value());
    EXPECT_EQ(firstArrVote.traceValue, 60);
    EXPECT_FALSE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    pacing.onWindowChanged();
    EXPECT_TRUE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());
}

TEST(ClassicPacingImplTest, PolymorphicInvocationThroughPacingImplementation) {
    std::unique_ptr<PacingImplementation> impl = std::make_unique<ClassicPacingImplementation>();

    // Verify polymorphic updateSwapInterval()
    LadderState state = {1, PipelineMode::On};
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result = impl->updateSwapInterval(state.autoSwapInterval, state.pipelineMode,
                                                         durations, k60Hz, 0ns, 50ms, true);
    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 2);

    // Verify polymorphic onWindowChanged(), onAutoSwapIntervalChanged(),
    // voteRefreshPeriod(), and onDisplayTimingsChanged()
    impl->onWindowChanged();
    // Refill the window that the step above cleared, so the check observes the hook.
    feed(durations, TimePoint{} + 3s, kFramesToFillWindow, k60Hz, 22ms);
    ASSERT_TRUE(durations.hasEnoughSamples());
    impl->onAutoSwapIntervalChanged(durations);
    EXPECT_FALSE(durations.hasEnoughSamples());
    EXPECT_TRUE(impl->voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    TimingChange change;
    change.newRefreshPeriod = k60Hz;
    change.swapDuration = 33333334ns;
    FrameDurations emptyDurations;

    const PacingResult timingResult =
            impl->onDisplayTimingsChanged(state.autoSwapInterval, state.pipelineMode,
                                          emptyDurations, change);
    EXPECT_EQ(timingResult.autoSwapInterval, 2);
    EXPECT_EQ(timingResult.pipelineMode, PipelineMode::On);
}

TEST(ClassicPacingImplTest, DisplayTimingChangeTreatsSubMicrosecond120HzMultipleAsValidFloor) {
    ClassicPacingImplementation pacing;
    // Seed a prior vote (40 Hz) so hasVoted() is true and only !swapIntervalValid
    // would emit a recovery vote to swapDuration (60 Hz).
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 15ms);
    ASSERT_TRUE(durations.hasEnoughSamples());

    // 2 * 8,333,333ns = 16,666,666ns, 1ns shy of k60Hz (16,666,667ns) due to
    // integer nanosecond truncation; DURATION_ROUNDING_MARGIN absorbs the 1ns gap.
    const TimingChange changeTo120Hz{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult validResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, durations, changeTo120Hz,
                                           kSetFrameRateVotable);
    EXPECT_EQ(validResult.autoSwapInterval, 2);
    EXPECT_FALSE(validResult.vote.emitted());

    // A genuine undercut (6ms -> interval 1 = 8.33ms < 16.67ms) still clamps to
    // floorInterval (2) and votes back to the 60 Hz floor.
    FrameDurations fastDurations;
    feed(fastDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 6ms);
    ASSERT_TRUE(fastDurations.hasEnoughSamples());

    const PacingResult undercutResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, fastDurations, changeTo120Hz,
                                           kSetFrameRateVotable);
    EXPECT_EQ(undercutResult.autoSwapInterval, 2);
    ASSERT_TRUE(undercutResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*undercutResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetClearsSamplesRestoresPipelineAndVotesFastestWhenUnset) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};

    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 8ms);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult resetResult = pacing.onFramePacingReset(durations, k60Hz, 0ns, votable);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.autoSwapInterval, 1);
    EXPECT_EQ(resetResult.pipelineMode, PipelineMode::On);
    EXPECT_FALSE(durations.hasEnoughSamples());
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetVotesMinSwapDurationFloorWhenCapped) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;

    const PacingResult resetResult =
            pacing.onFramePacingReset(durations, k120Hz, k60Hz, kSetFrameRateVotable);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.autoSwapInterval, 2);
    EXPECT_EQ(resetResult.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetWithoutFloorVotesFastestWithinTwoPercentOfLastVote) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};
    // A measured 118 Hz vote under a 120 Hz floor, before frame pacing is disabled.
    ASSERT_TRUE(pacing.voteRefreshPeriod(8'474'576ns, k120Hz, votable).frameRateHz.has_value());

    FrameDurations durations;
    const PacingResult resetResult = pacing.onFramePacingReset(durations, k120Hz, 0ns, votable);

    // The 120 Hz reset target is exact, so the 2% measured-frame-time margin of the
    // 118 Hz vote must not absorb it.
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest,
     FramePacingResetWithoutFloorOrSupportedPeriodsVotesActiveRefreshPeriod) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;

    // No app floor and no reported refresh periods: vote the active 60 Hz period.
    const PacingResult resetResult =
            pacing.onFramePacingReset(durations, k60Hz, 0ns, kSetFrameRateVotable);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.autoSwapInterval, 1);
    EXPECT_EQ(resetResult.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeRetainsSamplesAndClearsMissesFittingLoosenedBudget) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    TimePoint now = feed(durations, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 20ms);
    feed(durations, now, 20, k60Hz, 20ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());
    ASSERT_GT(durations.getMissedFramePercent(), 10);

    const TimingChange passiveChange{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k40Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult passiveResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, durations, passiveChange);
    EXPECT_EQ(passiveResult.autoSwapInterval, 1);
    EXPECT_TRUE(durations.hasEnoughSamples());
    EXPECT_EQ(durations.getMissedFramePercent(), 0);
}

TEST(ClassicPacingImplTest, ExplicitSwapDurationChangeClearsSamples) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k40Hz, 20ms);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const TimingChange explicitSwapDurationChange{
            .oldRefreshPeriod = k40Hz,
            .newRefreshPeriod = k40Hz,
            .swapDuration = k30Hz,
            .swapDurationChanged = true,
    };
    (void)pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations,
                                         explicitSwapDurationChange);
    EXPECT_FALSE(durations.hasEnoughSamples());
}

TEST(ClassicPacingImplTest, DisplayTimingChangePreservesActiveDownshiftWhenSamplesCleared) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult downshift =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, k60Hz, k60Hz, 50ms, true,
                                      kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.autoSwapInterval, 3);
    ASSERT_FALSE(durations.hasEnoughSamples());

    // Immediately after updateSwapInterval() steps 1 -> 3 (39ms pipelined hint)
    // and clears samples, SurfaceFlinger switches 60Hz -> 120Hz: adopt interval
    // 5 (41.67ms on 120Hz) without voting back to 60Hz.
    const TimingChange downshifted60To120{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult preservedResult =
            pacing.onDisplayTimingsChanged(downshift.autoSwapInterval, downshift.pipelineMode,
                                           durations, downshifted60To120, kSetFrameRateVotable);
    EXPECT_EQ(preservedResult.autoSwapInterval, 5);
    EXPECT_FALSE(preservedResult.vote.emitted());

    // Rebinding an ANativeWindow rearms the per-window vote without dropping the
    // remembered frame-time hint (matching live FrameDurations across window swaps)
    // and re-votes the active downshifted target rather than snapping back to 60 Hz.
    pacing.onWindowChanged();
    const TimingChange windowAttach{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult windowResult =
            pacing.onDisplayTimingsChanged(3, PipelineMode::On, durations, windowAttach,
                                           kSetFrameRateVotable);
    EXPECT_EQ(windowResult.autoSwapInterval, 3);
    ASSERT_TRUE(windowResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*windowResult.vote.frameRateHz, 2e9f / 39'000'000.f, 0.05f);

    // Startup from a slow 30Hz mode with no prior config change adopts the 60Hz
    // floor (interval 1) instead of carrying 33.3ms onto the 60Hz panel.
    ClassicPacingImplementation freshPacing;
    FrameDurations emptyDurations;
    const TimingChange boot30To60{
            .oldRefreshPeriod = k30Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult bootResult =
            freshPacing.onDisplayTimingsChanged(1, PipelineMode::On, emptyDurations, boot30To60,
                                                kSetFrameRateVotable);
    EXPECT_EQ(bootResult.autoSwapInterval, 1);
}

TEST(ClassicPacingImplTest, FramePacingResetAndSwapDurationChangeForgetClearedFrameTime) {
    const TimingChange switchTo120Hz{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
    };

    // A 1 -> 3 downshift remembers a 39ms pipelined frame time, which a later
    // 60 -> 120Hz switch would turn into interval 5 (41.67ms).
    ClassicPacingImplementation resetPacing;
    FrameDurations resetDurations;
    feed(resetDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult resetDownshift =
            resetPacing.updateSwapInterval(1, PipelineMode::On, resetDurations, k60Hz, k60Hz, 50ms,
                                           true, kSetFrameRateVotable);
    ASSERT_TRUE(resetDownshift.configChanged);

    // A frame-pacing reset forgets it, so the switch adopts the 60Hz floor
    // (interval 2) instead.
    const PacingResult resetResult =
            resetPacing.onFramePacingReset(resetDurations, k60Hz, k60Hz, kSetFrameRateVotable);
    const PacingResult afterReset =
            resetPacing.onDisplayTimingsChanged(resetResult.autoSwapInterval, PipelineMode::On,
                                                resetDurations, switchTo120Hz,
                                                kSetFrameRateVotable);
    EXPECT_EQ(afterReset.autoSwapInterval, 2);

    // So does an app swap-duration change, which clears samples without
    // returning early.
    ClassicPacingImplementation floorPacing;
    FrameDurations floorDurations;
    feed(floorDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult floorDownshift =
            floorPacing.updateSwapInterval(1, PipelineMode::On, floorDurations, k60Hz, k60Hz, 50ms,
                                           true, kSetFrameRateVotable);
    ASSERT_TRUE(floorDownshift.configChanged);

    TimingChange floorChange = switchTo120Hz;
    floorChange.swapDurationChanged = true;
    const PacingResult afterFloorChange =
            floorPacing.onDisplayTimingsChanged(floorDownshift.autoSwapInterval,
                                                floorDownshift.pipelineMode, floorDurations,
                                                floorChange, kSetFrameRateVotable);
    EXPECT_EQ(afterFloorChange.autoSwapInterval, 2);
}

TEST(ClassicPacingImplTest, AutoSwapDisabledTimingChangeForgetsClearedFrameTime) {
    // A 1 -> 3 downshift remembers a 39ms pipelined frame time. A timing update
    // while auto swap interval is disabled forgets it, so once auto mode is back
    // a 60 -> 120Hz switch during the refill adopts the 60Hz floor (interval 2),
    // not interval 5 (41.67ms).
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, k60Hz, k60Hz, 50ms, true,
                                      kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);

    TimingChange autoOff{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
    };
    autoOff.autoSwapIntervalEnabled = false;
    const PacingResult manual =
            pacing.onDisplayTimingsChanged(downshift.autoSwapInterval, downshift.pipelineMode,
                                           durations, autoOff, kSetFrameRateVotable);
    ASSERT_EQ(manual.autoSwapInterval, 1);

    const PacingResult afterReenable =
            pacing.onDisplayTimingsChanged(manual.autoSwapInterval, manual.pipelineMode, durations,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(afterReenable.autoSwapInterval, 2);
}

TEST(ClassicPacingImplTest, AutoSwapThresholdChangePreservesFrameTimeAcrossImmediateTimingSwitch) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const TimingChange loosenThreshold{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 50ms,
            .autoSwapIntervalThresholdChanged = true,
    };
    const PacingResult loosened =
            pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations, loosenThreshold,
                                           kSetFrameRateVotable);
    ASSERT_EQ(loosened.autoSwapInterval, 3);
    ASSERT_FALSE(durations.hasEnoughSamples());

    const TimingChange switchTo120Hz{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 50ms,
    };
    const PacingResult afterSwitch =
            pacing.onDisplayTimingsChanged(loosened.autoSwapInterval, loosened.pipelineMode,
                                           durations, switchTo120Hz, kSetFrameRateVotable);
    EXPECT_EQ(afterSwitch.autoSwapInterval, 5);
    EXPECT_FALSE(afterSwitch.vote.emitted());
}

TEST(ClassicPacingImplTest, SteadyStateFrameMarginDoesNotVoteDisplaySlowerThanActivePacedPeriod) {
    ClassicPacingImplementation pacing;
    ASSERT_TRUE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    // 16.2ms + 1ms FRAME_MARGIN = 17.2ms (~58.14Hz), outside the 2% vote margin
    // below 60Hz, yet 0% of frames missed: must not vote slower than k60Hz.
    FrameDurations tightFitDurations;
    feed(tightFitDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 16200us);
    ASSERT_TRUE(tightFitDurations.hasEnoughSamples());

    const PacingResult tightFitResult =
            pacing.updateSwapInterval(1, PipelineMode::On, tightFitDurations, k60Hz, k60Hz, 50ms,
                                      true, kSetFrameRateVotable);
    EXPECT_FALSE(tightFitResult.configChanged);
    EXPECT_EQ(tightFitResult.autoSwapInterval, 1);
    EXPECT_FALSE(tightFitResult.vote.emitted());

    // When an ARR panel previously downshifted to 40Hz (interval 1 = 25ms) and
    // pipelined frames recover to 12ms CPU / 12ms GPU (13ms < 25ms, while 25ms
    // non-pipelined keeps pipelining on), LadderAction::None still votes back
    // up to the 60Hz floor.
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());
    FrameDurations recoveredDurations;
    feed(recoveredDurations, TimePoint{}, kFramesToFillWindow, k40Hz, 12ms, 12ms);
    ASSERT_TRUE(recoveredDurations.hasEnoughSamples());

    const PacingResult recoveryResult =
            pacing.updateSwapInterval(1, PipelineMode::On, recoveredDurations, k40Hz, k60Hz, 50ms,
                                      true, kSetFrameRateVotable);
    EXPECT_FALSE(recoveryResult.configChanged);
    EXPECT_EQ(recoveryResult.autoSwapInterval, 1);
    ASSERT_TRUE(recoveryResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*recoveryResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, LateFramesWithinDropThresholdDoNotVoteSlowerThanPacedPeriod) {
    // 17ms of CPU work (18ms hint, ~55.6Hz) at 60Hz misses 2% of deadlines,
    // under FRAME_DROP_THRESHOLD, so the ladder holds interval 1. The vote stays
    // at the paced 60Hz: only a step slower moves the panel down.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint now = feed(durations, TimePoint{}, kFramesToFillWindow - 3, k60Hz, 17ms);
    feed(durations, now, 3, k60Hz, 17ms, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());
    ASSERT_EQ(durations.getMissedFramePercent(), 2);

    const PacingResult result = pacing.updateSwapInterval(1, PipelineMode::On, durations, k60Hz,
                                                          k60Hz, 50ms, false, kSetFrameRateVotable);
    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 1);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, StepSlowerHeldAtCeilingStillVotesMeasuredFrameTime) {
    // 16.2ms of work (17.2ms hint) misses 15% of 120Hz x 2 deadlines, so the
    // ladder steps slower, but the 20ms threshold holds interval 2 (16.67ms).
    // The step slower keeps the measured 58.1Hz vote rather than the paced 60Hz.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint now =
            feed(durations, TimePoint{}, kFramesToFillWindow - 20, 2 * k120Hz, 16'200us);
    feed(durations, now, 20, 2 * k120Hz, 16'200us, 0ns, /*miss=*/true);
    ASSERT_TRUE(durations.hasEnoughSamples());

    const PacingResult result = pacing.updateSwapInterval(2, PipelineMode::On, durations, k120Hz,
                                                          k60Hz, 20ms, false, kSetFrameRateVotable);
    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.autoSwapInterval, 2);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 17'200'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeSizesIntervalFromFrameWorkWithoutFrameMargin) {
    // 24.3 ms frames fit a 40 Hz (25 ms) period. Their pipelined time adds the
    // 1 ms FRAME_MARGIN (25.3 ms), which used to size interval 2 (50 ms).
    for (const auto& [oldRefreshPeriod, oldSwapInterval] :
         {std::pair{k60Hz, 2}, std::pair{k30Hz, 1}}) {
        SCOPED_TRACE(oldRefreshPeriod.count());
        ClassicPacingImplementation pacing;
        FrameDurations durations;
        feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 24'300us);
        ASSERT_TRUE(durations.hasEnoughSamples());

        const TimingChange change{
                .oldRefreshPeriod = oldRefreshPeriod,
                .newRefreshPeriod = k40Hz,
                .swapDuration = k60Hz,
        };
        const PacingResult result =
                pacing.onDisplayTimingsChanged(oldSwapInterval, PipelineMode::On, durations,
                                               change);
        EXPECT_EQ(result.autoSwapInterval, 1);
    }
}

TEST(ClassicPacingImplTest, PassiveTimingChangeKeepsHealthyPacedPeriodDespiteHitchInflatedMean) {
    // Five 60 ms hitches lift the 2 s mean to ~17.2 ms while 96% of frames meet
    // the 60 FPS cadence. A passive switch between 60 Hz and 120 Hz keeps
    // 16.67 ms instead of re-deriving 25 ms or 33.3 ms from the mean.
    const auto feedHitchedWindow = [](FrameDurations& durations) {
        const TimePoint now =
                feed(durations, TimePoint{}, kFramesToFillWindow - 5, k60Hz, 15'500us);
        feed(durations, now, 5, k60Hz, 60ms, 0ns, /*miss=*/true);
    };
    ClassicPacingImplementation pacing;

    FrameDurations to120Hz;
    feedHitchedWindow(to120Hz);
    ASSERT_LE(to120Hz.getMissedFramePercent(), FRAME_DROP_THRESHOLD);
    ASSERT_GT(to120Hz.getAverageFrameTime().getCpuTime(), k60Hz);
    const PacingResult upResult = pacing.onDisplayTimingsChanged(1, PipelineMode::On, to120Hz,
                                                                 TimingChange{
                                                                         .oldRefreshPeriod = k60Hz,
                                                                         .newRefreshPeriod = k120Hz,
                                                                         .swapDuration = k60Hz,
                                                                 });
    EXPECT_EQ(upResult.autoSwapInterval, 2);

    FrameDurations to60Hz;
    feedHitchedWindow(to60Hz);
    const PacingResult downResult =
            pacing.onDisplayTimingsChanged(2, PipelineMode::On, to60Hz,
                                           TimingChange{
                                                   .oldRefreshPeriod = k120Hz,
                                                   .newRefreshPeriod = k60Hz,
                                                   .swapDuration = k60Hz,
                                           });
    EXPECT_EQ(downResult.autoSwapInterval, 1);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeSizesIntervalFromFrameWorkWhenCadenceMisses) {
    // With 15% of frames missing the 60 FPS cadence, the measured work, not the
    // old paced period, sizes the interval on the new panel.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint now = feed(durations, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 15'500us);
    feed(durations, now, 20, k60Hz, 60ms, 0ns, /*miss=*/true);
    ASSERT_GT(durations.getMissedFramePercent(), FRAME_DROP_THRESHOLD);

    const PacingResult result = pacing.onDisplayTimingsChanged(1, PipelineMode::On, durations,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k60Hz,
                                                                       .newRefreshPeriod = k120Hz,
                                                                       .swapDuration = k60Hz,
                                                               });
    // (110 * 15.5 ms + 20 * 60 ms) / 130 = 22.3 ms of work needs 3 periods (25 ms).
    EXPECT_EQ(result.autoSwapInterval, 3);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeKeepsPacedPeriodMeasuredJustAboveRefreshMultiple) {
    // A 60 Hz period measured 0.7 us long (16,667,367 ns) still paces
    // 2 * 8,333,333 ns within DURATION_ROUNDING_MARGIN, so a switch to 120 Hz
    // keeps 16.67 ms despite a hitch-inflated 17.2 ms mean.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint now = feed(durations, TimePoint{}, kFramesToFillWindow - 5, k60Hz, 15'500us);
    feed(durations, now, 5, k60Hz, 60ms, 0ns, /*miss=*/true);

    const PacingResult result =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, durations,
                                           TimingChange{
                                                   .oldRefreshPeriod = 16'667'367ns,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           });
    EXPECT_EQ(result.autoSwapInterval, 2);
}

TEST(ClassicPacingImplTest, TimingChangeKeepsFrameMarginForCadencesFasterThanOldPacedPeriod) {
    // 16.5 ms frames (17.5 ms hint) paced at 33.3 ms after a step slower meet
    // every deadline there. A timing change must not size the faster cadence
    // they were stepped off from the margin-free 16.5 ms: 120 Hz sizes 3
    // (25 ms) rather than 2, and re-applying 60 Hz keeps 2 rather than 1.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k30Hz, 16'500us);
    ASSERT_EQ(durations.getMissedFramePercent(), 0);

    const PacingResult to120Hz = pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations,
                                                                TimingChange{
                                                                        .oldRefreshPeriod = k60Hz,
                                                                        .newRefreshPeriod = k120Hz,
                                                                        .swapDuration = k60Hz,
                                                                });
    EXPECT_EQ(to120Hz.autoSwapInterval, 3);

    const PacingResult reapply = pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations,
                                                                TimingChange{
                                                                        .oldRefreshPeriod = k60Hz,
                                                                        .newRefreshPeriod = k60Hz,
                                                                        .swapDuration = k60Hz,
                                                                });
    EXPECT_EQ(reapply.autoSwapInterval, 2);
}

TEST(ClassicPacingImplTest, TimingChangeKeepsFrameMarginWhileFramesMiss) {
    // 33 ms of work misses 15% of 33.3 ms deadlines. Re-applying 60 Hz sizes
    // 34 ms with FRAME_MARGIN (interval 3) instead of keeping the 33.3 ms
    // cadence the frames miss until the ladder steps.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint now = feed(durations, TimePoint{}, kFramesToFillWindow - 20, 2 * k60Hz, 33ms);
    feed(durations, now, 20, 2 * k60Hz, 33ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k60Hz,
                                                                       .newRefreshPeriod = k60Hz,
                                                                       .swapDuration = k60Hz,
                                                               });
    EXPECT_EQ(result.autoSwapInterval, 3);
}

TEST(ClassicPacingImplTest, TimingReapplyKeepsIntervalForFramesWithinFrameMarginOfVsync) {
    // 16.2 ms frames meet a 60 Hz cadence, but their 17.2 ms pipelined time
    // used to re-derive interval 2 (30 FPS) whenever timings were re-applied at
    // the same refresh period: on a window rebind or a max auto-swap change.
    ClassicPacingImplementation pacing;

    FrameDurations windowDurations;
    feed(windowDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    const PacingResult windowResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, windowDurations,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k60Hz,
                                                   .swapDuration = k60Hz,
                                           });
    EXPECT_EQ(windowResult.autoSwapInterval, 1);

    FrameDurations thresholdDurations;
    feed(thresholdDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    const PacingResult thresholdResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, thresholdDurations,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k60Hz,
                                                   .swapDuration = k60Hz,
                                                   .autoSwapIntervalThreshold = k30Hz,
                                                   .autoSwapIntervalThresholdChanged = true,
                                           });
    EXPECT_EQ(thresholdResult.autoSwapInterval, 1);
    EXPECT_FALSE(thresholdResult.configChanged);
}

TEST(ClassicPacingImplTest, TimingChangeAfterLadderDownshiftKeepsFrameMarginOfRememberedHint) {
    // 16.5 ms frames (17.5 ms pipelined hint) miss 15% of 60 FPS deadlines, so
    // the ladder steps 60 Hz from interval 1 to 2 and clears the samples. Its
    // vote moves the panel to 120 Hz before new samples arrive. Sizing from the
    // remembered hint keeps the 1 ms margin the ladder stepped on: interval 3
    // (25 ms), not interval 2 (16.67 ms), which just missed.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint now = feed(durations, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 16'500us);
    feed(durations, now, 20, k60Hz, 16'500us, 0ns, /*miss=*/true);
    ASSERT_GT(durations.getMissedFramePercent(), FRAME_DROP_THRESHOLD);

    const PacingResult downshift =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, k60Hz, k60Hz, 50ms, true,
                                      kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.autoSwapInterval, 2);
    ASSERT_FALSE(durations.hasEnoughSamples());

    const PacingResult result = pacing.onDisplayTimingsChanged(downshift.autoSwapInterval,
                                                               downshift.pipelineMode, durations,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k60Hz,
                                                                       .newRefreshPeriod = k120Hz,
                                                                       .swapDuration = k60Hz,
                                                               },
                                                               kSetFrameRateVotable);
    EXPECT_EQ(result.autoSwapInterval, 3);
}

TEST(ClassicPacingImplTest, WindowRebindWhileDownshiftedRevotesActiveTargetInsteadOfAppFloor) {
    // Live samples downshifted at 40 Hz (24 ms work -> 25 ms hint): rebinding
    // a window holds 40 Hz instead of voting the 60 Hz app floor.
    ClassicPacingImplementation downshiftedPacing;
    FrameDurations downshiftedDurations;
    feed(downshiftedDurations, TimePoint{}, kFramesToFillWindow, k40Hz, 24ms);
    ASSERT_TRUE(
            downshiftedPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    downshiftedPacing.onWindowChanged();
    const PacingResult downshiftedRebind =
            downshiftedPacing.onDisplayTimingsChanged(1, PipelineMode::On, downshiftedDurations,
                                                      TimingChange{
                                                              .oldRefreshPeriod = k40Hz,
                                                              .newRefreshPeriod = k40Hz,
                                                              .swapDuration = k60Hz,
                                                      },
                                                      kSetFrameRateVotable);
    EXPECT_EQ(downshiftedRebind.autoSwapInterval, 1);
    ASSERT_TRUE(downshiftedRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*downshiftedRebind.vote.frameRateHz, 40.0f, 0.05f);

    // Live samples meeting healthy 60 FPS on 60 Hz (16.2 ms work -> 17.2 ms hint):
    // capping at the active paced period keeps the rebind vote at 60 Hz.
    ClassicPacingImplementation steadyPacing;
    FrameDurations steadyDurations;
    feed(steadyDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    ASSERT_TRUE(steadyPacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    steadyPacing.onWindowChanged();
    const PacingResult steadyRebind =
            steadyPacing.onDisplayTimingsChanged(1, PipelineMode::On, steadyDurations,
                                                 TimingChange{
                                                         .oldRefreshPeriod = k60Hz,
                                                         .newRefreshPeriod = k60Hz,
                                                         .swapDuration = k60Hz,
                                                 },
                                                 kSetFrameRateVotable);
    EXPECT_EQ(steadyRebind.autoSwapInterval, 1);
    ASSERT_TRUE(steadyRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*steadyRebind.vote.frameRateHz, 60.0f, 0.05f);

    // Remembered cleared hint during the 2 s refill after a downshift on discrete
    // {60, 120} Hz: rebinding keeps the 120 Hz harmonic vote (5 * 8.33 ms = 41.67 ms)
    // instead of voting back to 60 Hz.
    const RefreshPeriodMap discretePeriods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods discreteVotable{
            .periods = &discretePeriods,
            .usesSetFrameRate = true,
    };
    ClassicPacingImplementation refillPacing;
    FrameDurations refillDurations;
    feed(refillDurations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift =
            refillPacing.updateSwapInterval(1, PipelineMode::On, refillDurations, k60Hz, k60Hz,
                                            50ms, true, discreteVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.autoSwapInterval, 3);
    ASSERT_FALSE(refillDurations.hasEnoughSamples());

    refillPacing.onWindowChanged();
    const PacingResult refillRebind =
            refillPacing.onDisplayTimingsChanged(downshift.autoSwapInterval, downshift.pipelineMode,
                                                 refillDurations,
                                                 TimingChange{
                                                         .oldRefreshPeriod = k60Hz,
                                                         .newRefreshPeriod = k60Hz,
                                                         .swapDuration = k60Hz,
                                                 },
                                                 discreteVotable);
    EXPECT_EQ(refillRebind.autoSwapInterval, 3);
    ASSERT_TRUE(refillRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*refillRebind.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest, WindowRebindWithSwapDurationChangeStillVotesNewAppFloor) {
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k40Hz, 22ms);
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    pacing.onWindowChanged();
    const PacingResult rebind = pacing.onDisplayTimingsChanged(1, PipelineMode::On, durations,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k40Hz,
                                                                       .newRefreshPeriod = k40Hz,
                                                                       .swapDuration = k30Hz,
                                                                       .swapDurationChanged = true,
                                                               },
                                                               kSetFrameRateVotable);
    EXPECT_FALSE(durations.hasEnoughSamples());
    ASSERT_TRUE(rebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*rebind.vote.frameRateHz, 30.0f, 0.05f);
}

TEST(ClassicPacingImplTest, WindowRebindWithFloorUndercutStillVotesAppFloor) {
    // 5 ms of work under a 60 FPS floor on 90 Hz sizes interval 1 (11.1 ms),
    // which undercuts the floor, so the rebind votes the 60 Hz floor rather than
    // the 22.2 ms paced target (45 Hz).
    constexpr nanoseconds k90Hz = 11'111'111ns;
    RefreshPeriodMap periods;
    insertRefreshPeriod(periods, k90Hz, 1);
    insertRefreshPeriod(periods, k60Hz, 2);
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    const TimePoint next = feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 5ms);
    feed(durations, next, 5, k60Hz, 5ms, 0ns, /*miss=*/true);

    pacing.onWindowChanged();
    const PacingResult rebind = pacing.onDisplayTimingsChanged(2, PipelineMode::On, durations,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k90Hz,
                                                                       .newRefreshPeriod = k90Hz,
                                                                       .swapDuration = k60Hz,
                                                               },
                                                               votable);
    EXPECT_EQ(rebind.autoSwapInterval, 2);
    ASSERT_TRUE(rebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*rebind.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, AutoSwapIntervalChangeForgetsSamplesAndRememberedHint) {
    // Toggling auto swap interval clears live samples and forgets any remembered
    // cleared frame-time hint, so a subsequent timing change adopts the app floor.
    ClassicPacingImplementation pacing;
    FrameDurations durations;
    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift =
            pacing.updateSwapInterval(1, PipelineMode::On, durations, k60Hz, k60Hz, 50ms, true,
                                      kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.autoSwapInterval, 3);

    feed(durations, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms);
    ASSERT_TRUE(durations.hasEnoughSamples());
    pacing.onAutoSwapIntervalChanged(durations);
    EXPECT_FALSE(durations.hasEnoughSamples());

    const PacingResult afterSwitch =
            pacing.onDisplayTimingsChanged(downshift.autoSwapInterval, PipelineMode::On, durations,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(afterSwitch.autoSwapInterval, 2);
}
