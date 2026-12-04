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
using TimePoint = std::chrono::steady_clock::time_point;

namespace {

constexpr nanoseconds k60Hz = 16666667ns;
constexpr nanoseconds k40Hz = 25000000ns;
constexpr nanoseconds k30Hz = 33333334ns;
constexpr nanoseconds k120Hz = 8333333ns;
constexpr VotableRefreshPeriods kSetFrameRateVotable{.usesSetFrameRate = true};

// Enough 60 Hz frames to span strictly more than FrameDurations' 2 s sample
// window (> 120 intervals), so the window is full.
constexpr int kFramesToFillWindow = 130;

TimePoint feed(PacingImplementation& pacing, TimePoint start, int count, nanoseconds spacing,
               nanoseconds cpu, nanoseconds gpu = 0ns, bool miss = false) {
    TimePoint now = start;
    for (int i = 0; i < count; ++i) {
        pacing.onFrameCompleted(FrameSample{
                .timestamp = now,
                .cpuTime = cpu,
                .gpuTime = gpu,
                .pipelineMode = PipelineMode::Off,
                .frameMissed = miss,
        });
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

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, k60Hz, 0ns, 50ms,
                                      true, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::Off);
    EXPECT_FALSE(result.vote.emitted());
}

TEST(ClassicPacingImplTest, OverBudgetAdvancesIntervalAndClearsDurations) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::On};
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, k60Hz, 0ns, 50ms,
                                      true, kSetFrameRateVotable);

    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);

    // The miss window was reset, so an immediate follow-up decision is empty.
    pacing.onWindowChanged();
    const PacingResult followUp =
            pacing.updateSwapInterval(result.state.swapInterval, result.state.pipelineMode, k60Hz,
                                      0ns, 50ms, true, kSetFrameRateVotable);
    EXPECT_FALSE(followUp.configChanged);
    EXPECT_EQ(followUp.state.swapInterval, 2);
    EXPECT_FALSE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, SteadyStatePreservesDurations) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::Off};
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 8ms);

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, k60Hz, 0ns, 50ms,
                                      true, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 1);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::Off);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 9'000'000.f, 0.05f);

    // Samples remain populated: rearming the window vote still produces a decision.
    pacing.onWindowChanged();
    const PacingResult followUp =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, k60Hz, 0ns, 50ms,
                                      true, kSetFrameRateVotable);
    ASSERT_TRUE(followUp.vote.frameRateHz.has_value());
    EXPECT_NEAR(*followUp.vote.frameRateHz, 1e9f / 9'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, MissedFramesWithinBudgetRestoresPipeliningWithoutClearingDurations) {
    ClassicPacingImplementation pacing;
    LadderState state = {2, PipelineMode::Off};
    // 22ms + 1ms FRAME_MARGIN <= 2 * 16.67ms upper bound: swapSlower restores
    // PipelineMode::On without changing autoSwapInterval or setting configChanged.
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result =
            pacing.updateSwapInterval(state.autoSwapInterval, state.pipelineMode, k60Hz, 0ns, 50ms,
                                      true, kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);

    // Samples were retained, so a follow-up decision still sees the full window.
    pacing.onWindowChanged();
    const PacingResult followUp =
            pacing.updateSwapInterval(result.state.swapInterval, result.state.pipelineMode, k60Hz,
                                      0ns, 50ms, true, kSetFrameRateVotable);
    EXPECT_TRUE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeUsesMeasuredPipelineFrameTimeAndInitialVote) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::On};
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms);

    TimingChange change;
    change.newRefreshPeriod = k120Hz;
    change.swapDuration = k120Hz;

    const PacingResult result =
            pacing.onDisplayTimingsChanged(state.autoSwapInterval, state.pipelineMode, change,
                                           kSetFrameRateVotable);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 3);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);

    // Samples remain populated after a passive timing change.
    pacing.onWindowChanged();
    const PacingResult followUp =
            pacing.updateSwapInterval(result.state.swapInterval, result.state.pipelineMode, k120Hz,
                                      k120Hz, 50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(followUp.vote.frameRateHz.has_value());
    EXPECT_NEAR(*followUp.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, DisplayTimingChangeFallsBackWhenNoSamples) {
    ClassicPacingImplementation pacing;
    LadderState state = {1, PipelineMode::Off};

    TimingChange change;
    change.newRefreshPeriod = k60Hz;
    change.swapDuration = 33333334ns;

    const PacingResult result =
            pacing.onDisplayTimingsChanged(state.autoSwapInterval, state.pipelineMode, change);

    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    EXPECT_EQ(result.state.pipelineMode, PipelineMode::On);
    EXPECT_FALSE(result.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeClampsLongStallToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);

    TimingChange change;
    change.newRefreshPeriod = k60Hz;
    change.swapDuration = k120Hz;
    change.autoSwapIntervalThreshold = 50ms;

    const PacingResult timingResult = pacing.onDisplayTimingsChanged(6, PipelineMode::On, change);

    // 76ms pipelined implies interval 5 on 60Hz (83.3ms), clamped to 3 (50.0ms).
    EXPECT_EQ(timingResult.state.swapInterval, 3);
    EXPECT_EQ(timingResult.state.pipelineMode, PipelineMode::On);

    // Samples were retained (not cleared by passive display timing change).
    const PacingResult followUp =
            pacing.updateSwapInterval(timingResult.state.swapInterval,
                                      timingResult.state.pipelineMode, k60Hz, k120Hz, 50ms, true,
                                      kSetFrameRateVotable);
    EXPECT_TRUE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, ThresholdOnlyChangeReportsReclampAsConfigChange) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);

    // Tightening the ceiling to 60fps re-clamps interval 4 to 2 on 120Hz.
    TimingChange tightened;
    tightened.oldRefreshPeriod = k120Hz;
    tightened.newRefreshPeriod = k120Hz;
    tightened.swapDuration = k60Hz;
    tightened.autoSwapIntervalThreshold = k60Hz;
    tightened.autoSwapIntervalThresholdChanged = true;
    const PacingResult reclamped = pacing.onDisplayTimingsChanged(4, PipelineMode::On, tightened);
    EXPECT_EQ(reclamped.state.swapInterval, 2);
    EXPECT_TRUE(reclamped.configChanged);

    // Already within the new ceiling: nothing to report.
    const PacingResult unchanged = pacing.onDisplayTimingsChanged(2, PipelineMode::On, tightened);
    EXPECT_EQ(unchanged.state.swapInterval, 2);
    EXPECT_FALSE(unchanged.configChanged);

    // A same-frame app floor change owns the update, so it is not reported.
    TimingChange withFloorChange = tightened;
    withFloorChange.swapDurationChanged = true;
    const PacingResult floorChanged =
            pacing.onDisplayTimingsChanged(4, PipelineMode::On, withFloorChange);
    EXPECT_EQ(floorChanged.state.swapInterval, 2);
    EXPECT_FALSE(floorChanged.configChanged);
}

TEST(ClassicPacingImplTest, UpdateSwapIntervalClampsRefreshRateVoteToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 75ms, 75ms, 0ns, /*miss=*/true);

    const PacingResult downshiftResult =
            pacing.updateSwapInterval(1, PipelineMode::On, k120Hz, k120Hz, 50ms, true,
                                      kSetFrameRateVotable);

    EXPECT_TRUE(downshiftResult.configChanged);
    EXPECT_EQ(downshiftResult.state.swapInterval, 6);
    ASSERT_TRUE(downshiftResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*downshiftResult.vote.frameRateHz, 40.0f, 0.05f);
}

TEST(ClassicPacingImplTest, UnpacedAutoSwapThresholdVotesRequestedFloorInsteadOfStallDuration) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 40ms, 40ms, 0ns, /*miss=*/true);

    const PacingResult unpacedResult = pacing.updateSwapInterval(2, PipelineMode::On, k120Hz, k60Hz,
                                                                 0ns, true, kSetFrameRateVotable);

    EXPECT_FALSE(unpacedResult.configChanged);
    EXPECT_EQ(unpacedResult.state.swapInterval, 2);
    ASSERT_TRUE(unpacedResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*unpacedResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, SlowRefreshPeriodWithoutAppFloorVotesUpToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 50ms, 45ms, 0ns, /*miss=*/true);

    const PacingResult recoveryResult =
            pacing.updateSwapInterval(1, PipelineMode::On, 50ms, 0ns, 33'333'333ns, true,
                                      kSetFrameRateVotable);

    EXPECT_FALSE(recoveryResult.configChanged);
    EXPECT_EQ(recoveryResult.state.swapInterval, 1);
    ASSERT_TRUE(recoveryResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*recoveryResult.vote.frameRateHz, 30.0f, 0.05f);
}

TEST(ClassicPacingImplTest, UnpacedAutoSwapThresholdWithoutAppFloorEmitsNoVote) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, 40ms, 40ms, 0ns, /*miss=*/true);

    const PacingResult unpacedResult = pacing.updateSwapInterval(1, PipelineMode::On, k120Hz, 0ns,
                                                                 0ns, true, kSetFrameRateVotable);

    EXPECT_FALSE(unpacedResult.configChanged);
    EXPECT_EQ(unpacedResult.state.swapInterval, 1);
    EXPECT_FALSE(unpacedResult.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeWithoutAppFloorVotesUpToAutoSwapThreshold) {
    ClassicPacingImplementation pacing;
    const TimingChange slowStartupChange{
            .oldRefreshPeriod = 50ms,
            .newRefreshPeriod = 50ms,
            .swapDuration = 0ns,
            .autoSwapIntervalThreshold = 33'333'333ns,
    };

    // Initial timing setup (!hasVoted()): votes immediately to 30 Hz limit.
    const PacingResult startupResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, slowStartupChange,
                                           kSetFrameRateVotable);
    EXPECT_EQ(startupResult.state.swapInterval, 1);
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
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, passiveDropChange,
                                           kSetFrameRateVotable);
    EXPECT_EQ(passiveDropResult.state.swapInterval, 1);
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
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, unpacedDropChange,
                                           kSetFrameRateVotable);
    EXPECT_FALSE(unpacedDropResult.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangeSelectsLegacyDisplayModeAndWindowChangeRearmsVote) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods legacyVotable{.periods = &periods, .usesSetFrameRate = false};

    TimingChange change{
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .swapDurationChanged = true,
    };
    const PacingResult modeResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, change, legacyVotable);
    EXPECT_EQ(modeResult.state.swapInterval, 2);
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

    // Verify polymorphic onFrameCompleted() and updateSwapInterval()
    LadderState state = {1, PipelineMode::On};
    feed(*impl, TimePoint{}, kFramesToFillWindow, k60Hz, 22ms, 0ns, /*miss=*/true);

    const PacingResult result = impl->updateSwapInterval(state.autoSwapInterval, state.pipelineMode,
                                                         k60Hz, 0ns, 50ms, true);
    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);

    // Verify polymorphic onWindowChanged(), onAutoSwapIntervalChanged(),
    // voteRefreshPeriod(), and onDisplayTimingsChanged()
    impl->onWindowChanged();
    // Refill the window that the step above cleared, so the check observes the hook.
    feed(*impl, TimePoint{} + 3s, kFramesToFillWindow, k60Hz, 22ms);
    impl->onAutoSwapIntervalChanged();
    EXPECT_FALSE(impl->updateSwapInterval(2, PipelineMode::On, k60Hz, 0ns, 50ms, true,
                                          kSetFrameRateVotable)
                         .vote.emitted());
    EXPECT_TRUE(impl->voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    TimingChange change;
    change.newRefreshPeriod = k60Hz;
    change.swapDuration = 33333334ns;

    const PacingResult timingResult =
            impl->onDisplayTimingsChanged(state.autoSwapInterval, state.pipelineMode, change);
    EXPECT_EQ(timingResult.state.swapInterval, 2);
    EXPECT_EQ(timingResult.state.pipelineMode, PipelineMode::On);
}

TEST(ClassicPacingImplTest, DisplayTimingChangeTreatsSubMicrosecond120HzMultipleAsValidFloor) {
    ClassicPacingImplementation pacing;
    // Seed a prior vote (40 Hz) so hasVoted() is true and only !swapIntervalValid
    // would emit a recovery vote to swapDuration (60 Hz).
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 15ms);

    // 2 * 8,333,333ns = 16,666,666ns, 1ns shy of k60Hz (16,666,667ns) due to
    // integer nanosecond truncation; DURATION_ROUNDING_MARGIN absorbs the 1ns gap.
    const TimingChange changeTo120Hz{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult validResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, changeTo120Hz,
                                           kSetFrameRateVotable);
    EXPECT_EQ(validResult.state.swapInterval, 2);
    EXPECT_FALSE(validResult.vote.emitted());

    // A genuine undercut (6ms -> interval 1 = 8.33ms < 16.67ms) still clamps to
    // floorInterval (2) and votes back to the 60 Hz floor.
    ClassicPacingImplementation fastPacing;
    ASSERT_TRUE(fastPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());
    feed(fastPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 6ms);

    const PacingResult undercutResult =
            fastPacing.onDisplayTimingsChanged(1, PipelineMode::On, changeTo120Hz,
                                               kSetFrameRateVotable);
    EXPECT_EQ(undercutResult.state.swapInterval, 2);
    ASSERT_TRUE(undercutResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*undercutResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetClearsSamplesRestoresPipelineAndVotesFastestWhenUnset) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};

    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 8ms);

    const PacingResult resetResult = pacing.onFramePacingReset(k60Hz, 0ns, votable);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 1);
    EXPECT_EQ(resetResult.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 120.0f, 0.05f);

    // Samples were cleared, so an immediate ladder call produces no decision.
    pacing.onWindowChanged();
    EXPECT_FALSE(pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, 0ns, 50ms, true, votable)
                         .vote.emitted());
}

TEST(ClassicPacingImplTest, FramePacingResetVotesMinSwapDurationFloorWhenCapped) {
    ClassicPacingImplementation pacing;

    const PacingResult resetResult = pacing.onFramePacingReset(k120Hz, k60Hz, kSetFrameRateVotable);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 2);
    EXPECT_EQ(resetResult.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, FramePacingResetWithoutFloorVotesFastestWithinTwoPercentOfLastVote) {
    ClassicPacingImplementation pacing;
    const RefreshPeriodMap periods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods votable{.periods = &periods, .usesSetFrameRate = true};
    // A measured 118 Hz vote under a 120 Hz floor, before frame pacing is disabled.
    ASSERT_TRUE(pacing.voteRefreshPeriod(8'474'576ns, k120Hz, votable).frameRateHz.has_value());

    const PacingResult resetResult = pacing.onFramePacingReset(k120Hz, 0ns, votable);

    // The 120 Hz reset target is exact, so the 2% measured-frame-time margin of the
    // 118 Hz vote must not absorb it.
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest,
     FramePacingResetWithoutFloorOrSupportedPeriodsVotesActiveRefreshPeriod) {
    ClassicPacingImplementation pacing;

    // No app floor and no reported refresh periods: vote the active 60 Hz period.
    const PacingResult resetResult = pacing.onFramePacingReset(k60Hz, 0ns, kSetFrameRateVotable);

    EXPECT_TRUE(resetResult.configChanged);
    EXPECT_EQ(resetResult.state.swapInterval, 1);
    EXPECT_EQ(resetResult.state.pipelineMode, PipelineMode::On);
    ASSERT_TRUE(resetResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*resetResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeRetainsSamplesAndClearsMissesFittingLoosenedBudget) {
    ClassicPacingImplementation pacing;
    TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 20ms);
    feed(pacing, now, 20, k60Hz, 20ms, 0ns, /*miss=*/true);

    const TimingChange passiveChange{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k40Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult passiveResult =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On, passiveChange);
    EXPECT_EQ(passiveResult.state.swapInterval, 1);

    // Samples remain populated (emitting a vote for the 21 ms hint) and the
    // resolved 20 ms misses were cleared, so the ladder holds interval 1.
    const PacingResult nextDecision = pacing.updateSwapInterval(1, PipelineMode::On, k40Hz, k60Hz,
                                                                50ms, false, kSetFrameRateVotable);
    EXPECT_FALSE(nextDecision.configChanged);
    EXPECT_EQ(nextDecision.state.swapInterval, 1);
    ASSERT_TRUE(nextDecision.vote.frameRateHz.has_value());
    EXPECT_NEAR(*nextDecision.vote.frameRateHz, 1e9f / 21'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, ExplicitSwapDurationChangeClearsSamples) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k40Hz, 20ms);

    const TimingChange explicitSwapDurationChange{
            .oldRefreshPeriod = k40Hz,
            .newRefreshPeriod = k40Hz,
            .swapDuration = k30Hz,
            .swapDurationChanged = true,
    };
    (void)pacing.onDisplayTimingsChanged(2, PipelineMode::On, explicitSwapDurationChange);

    // Samples were cleared, so updateSwapInterval() makes no decision yet.
    const PacingResult followUp = pacing.updateSwapInterval(2, PipelineMode::On, k40Hz, k30Hz, 50ms,
                                                            true, kSetFrameRateVotable);
    EXPECT_FALSE(followUp.configChanged);
    EXPECT_FALSE(followUp.vote.emitted());
}

TEST(ClassicPacingImplTest, DisplayTimingChangePreservesActiveDownshiftWhenSamplesCleared) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);

    const PacingResult downshift = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                             50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Immediately after updateSwapInterval() steps 1 -> 3 (39ms pipelined frame
    // cost) and restarts the miss window, SurfaceFlinger switches 60Hz -> 120Hz:
    // adopt interval 5 (41.67ms on 120Hz) without voting back to 60Hz.
    const TimingChange downshifted60To120{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult preservedResult =
            pacing.onDisplayTimingsChanged(downshift.state.swapInterval,
                                           downshift.state.pipelineMode, downshifted60To120,
                                           kSetFrameRateVotable);
    EXPECT_EQ(preservedResult.state.swapInterval, 5);
    EXPECT_FALSE(preservedResult.vote.emitted());

    // Rebinding an ANativeWindow rearms the per-window vote without dropping the
    // frame cost (matching live FrameDurations across window swaps) and re-votes
    // the active downshifted target rather than snapping back to 60 Hz.
    pacing.onWindowChanged();
    const TimingChange windowAttach{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult windowResult =
            pacing.onDisplayTimingsChanged(3, PipelineMode::On, windowAttach, kSetFrameRateVotable);
    EXPECT_EQ(windowResult.state.swapInterval, 3);
    ASSERT_TRUE(windowResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*windowResult.vote.frameRateHz, 2e9f / 39'000'000.f, 0.05f);

    // Startup from a slow 30Hz mode with no prior config change adopts the 60Hz
    // floor (interval 1) instead of carrying 33.3ms onto the 60Hz panel.
    ClassicPacingImplementation freshPacing;
    const TimingChange boot30To60{
            .oldRefreshPeriod = k30Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
    };
    const PacingResult bootResult =
            freshPacing.onDisplayTimingsChanged(1, PipelineMode::On, boot30To60,
                                                kSetFrameRateVotable);
    EXPECT_EQ(bootResult.state.swapInterval, 1);
}

TEST(ClassicPacingImplTest, FramePacingResetAndSwapDurationChangeForgetFrameCost) {
    const TimingChange switchTo120Hz{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
    };

    // A 1 -> 3 downshift keeps a 39ms pipelined frame cost, which a later
    // 60 -> 120Hz switch would turn into interval 5 (41.67ms).
    ClassicPacingImplementation resetPacing;
    feed(resetPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult resetDownshift =
            resetPacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz, 50ms, true,
                                           kSetFrameRateVotable);
    ASSERT_TRUE(resetDownshift.configChanged);

    // A frame-pacing reset forgets it, so the switch adopts the 60Hz floor
    // (interval 2) instead.
    const PacingResult resetResult =
            resetPacing.onFramePacingReset(k60Hz, k60Hz, kSetFrameRateVotable);
    const PacingResult afterReset =
            resetPacing.onDisplayTimingsChanged(resetResult.state.swapInterval, PipelineMode::On,
                                                switchTo120Hz, kSetFrameRateVotable);
    EXPECT_EQ(afterReset.state.swapInterval, 2);

    // So does an app swap-duration change, which clears the frame cost without
    // returning early.
    ClassicPacingImplementation floorPacing;
    feed(floorPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult floorDownshift =
            floorPacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz, 50ms, true,
                                           kSetFrameRateVotable);
    ASSERT_TRUE(floorDownshift.configChanged);

    TimingChange floorChange = switchTo120Hz;
    floorChange.swapDurationChanged = true;
    const PacingResult afterFloorChange =
            floorPacing.onDisplayTimingsChanged(floorDownshift.state.swapInterval,
                                                floorDownshift.state.pipelineMode, floorChange,
                                                kSetFrameRateVotable);
    EXPECT_EQ(afterFloorChange.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, AutoSwapDisabledTimingChangeForgetsFrameCost) {
    // A 1 -> 3 downshift keeps a 39ms pipelined frame cost. A timing update
    // while auto swap interval is disabled forgets it, so once auto mode is back
    // a 60 -> 120Hz switch during the refill adopts the 60Hz floor (interval 2),
    // not interval 5 (41.67ms).
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                             50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);

    TimingChange autoOff{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
    };
    autoOff.autoSwapIntervalEnabled = false;
    const PacingResult manual = pacing.onDisplayTimingsChanged(downshift.state.swapInterval,
                                                               downshift.state.pipelineMode,
                                                               autoOff, kSetFrameRateVotable);
    ASSERT_EQ(manual.state.swapInterval, 1);

    const PacingResult afterReenable =
            pacing.onDisplayTimingsChanged(manual.state.swapInterval, manual.state.pipelineMode,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(afterReenable.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, AutoSwapThresholdChangePreservesFrameTimeAcrossImmediateTimingSwitch) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);

    const TimingChange loosenThreshold{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k60Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 50ms,
            .autoSwapIntervalThresholdChanged = true,
    };
    const PacingResult loosened =
            pacing.onDisplayTimingsChanged(2, PipelineMode::On, loosenThreshold,
                                           kSetFrameRateVotable);
    ASSERT_EQ(loosened.state.swapInterval, 3);

    // The threshold change restarts the miss window while keeping the 39 ms
    // rolling cost: a follow-up update with headroom above interval 3 makes no
    // step during cooldown, and the immediate 60 -> 120 Hz switch sizes 5.
    const PacingResult duringCooldown =
            pacing.updateSwapInterval(loosened.state.swapInterval, loosened.state.pipelineMode,
                                      k60Hz, k60Hz, 100ms, true, kSetFrameRateVotable);
    EXPECT_FALSE(duringCooldown.configChanged);
    EXPECT_EQ(duringCooldown.state.swapInterval, 3);
    const TimingChange switchTo120Hz{
            .oldRefreshPeriod = k60Hz,
            .newRefreshPeriod = k120Hz,
            .swapDuration = k60Hz,
            .autoSwapIntervalThreshold = 50ms,
    };
    const PacingResult afterSwitch =
            pacing.onDisplayTimingsChanged(loosened.state.swapInterval, loosened.state.pipelineMode,
                                           switchTo120Hz, kSetFrameRateVotable);
    EXPECT_EQ(afterSwitch.state.swapInterval, 5);
    EXPECT_FALSE(afterSwitch.vote.emitted());
}

TEST(ClassicPacingImplTest, SteadyStateFrameMarginDoesNotVoteDisplaySlowerThanActivePacedPeriod) {
    ClassicPacingImplementation pacing;
    ASSERT_TRUE(pacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    // 16.2ms + 1ms FRAME_MARGIN = 17.2ms (~58.14Hz), outside the 2% vote margin
    // below 60Hz, yet 0% of frames missed: must not vote slower than k60Hz.
    feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16200us);

    const PacingResult tightFitResult = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                                  50ms, true, kSetFrameRateVotable);
    EXPECT_FALSE(tightFitResult.configChanged);
    EXPECT_EQ(tightFitResult.state.swapInterval, 1);
    EXPECT_FALSE(tightFitResult.vote.emitted());

    // When an ARR panel previously downshifted to 40Hz (interval 1 = 25ms) and
    // pipelined frames recover to 12ms CPU / 12ms GPU (13ms < 25ms, while 25ms
    // non-pipelined keeps pipelining on), LadderAction::None still votes back
    // up to the 60Hz floor.
    ClassicPacingImplementation recoveredPacing;
    ASSERT_TRUE(recoveredPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());
    feed(recoveredPacing, TimePoint{}, kFramesToFillWindow, k40Hz, 12ms, 12ms);

    const PacingResult recoveryResult =
            recoveredPacing.updateSwapInterval(1, PipelineMode::On, k40Hz, k60Hz, 50ms, true,
                                               kSetFrameRateVotable);
    EXPECT_FALSE(recoveryResult.configChanged);
    EXPECT_EQ(recoveryResult.state.swapInterval, 1);
    ASSERT_TRUE(recoveryResult.vote.frameRateHz.has_value());
    EXPECT_NEAR(*recoveryResult.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, LateFramesWithinDropThresholdDoNotVoteSlowerThanPacedPeriod) {
    // 17ms of CPU work (18ms hint, ~55.6Hz) at 60Hz misses 2% of deadlines,
    // under FRAME_DROP_THRESHOLD, so the ladder holds interval 1. The vote stays
    // at the paced 60Hz: only a step slower moves the panel down.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 3, k60Hz, 17ms);
    feed(pacing, now, 3, k60Hz, 17ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz, 50ms,
                                                          false, kSetFrameRateVotable);
    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 1);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, StepSlowerHeldAtCeilingStillVotesMeasuredFrameTime) {
    // 16.2ms of work (17.2ms hint) misses 15% of 120Hz x 2 deadlines, so the
    // ladder steps slower, but the 20ms threshold holds interval 2 (16.67ms).
    // The step slower keeps the measured 58.1Hz vote rather than the paced 60Hz.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, 2 * k120Hz, 16'200us);
    feed(pacing, now, 20, 2 * k120Hz, 16'200us, 0ns, /*miss=*/true);

    const PacingResult result = pacing.updateSwapInterval(2, PipelineMode::On, k120Hz, k60Hz, 20ms,
                                                          false, kSetFrameRateVotable);
    EXPECT_FALSE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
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
        feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 24'300us);

        const TimingChange change{
                .oldRefreshPeriod = oldRefreshPeriod,
                .newRefreshPeriod = k40Hz,
                .swapDuration = k60Hz,
        };
        const PacingResult result =
                pacing.onDisplayTimingsChanged(oldSwapInterval, PipelineMode::On, change);
        EXPECT_EQ(result.state.swapInterval, 1);
    }
}

TEST(ClassicPacingImplTest, PassiveTimingChangeKeepsHealthyPacedPeriodDespiteHitchInflatedMean) {
    // Five 60 ms hitches lift the 2 s mean to ~17.2 ms while 96% of frames meet
    // the 60 FPS cadence. A passive switch between 60 Hz and 120 Hz keeps
    // 16.67 ms instead of re-deriving 25 ms or 33.3 ms from the mean.
    const auto feedHitchedWindow = [](ClassicPacingImplementation& impl) {
        const TimePoint now = feed(impl, TimePoint{}, kFramesToFillWindow - 5, k60Hz, 15'500us);
        feed(impl, now, 5, k60Hz, 60ms, 0ns, /*miss=*/true);
    };

    ClassicPacingImplementation to120Hz;
    feedHitchedWindow(to120Hz);
    const PacingResult upResult =
            to120Hz.onDisplayTimingsChanged(1, PipelineMode::On,
                                            TimingChange{
                                                    .oldRefreshPeriod = k60Hz,
                                                    .newRefreshPeriod = k120Hz,
                                                    .swapDuration = k60Hz,
                                            });
    EXPECT_EQ(upResult.state.swapInterval, 2);

    ClassicPacingImplementation to60Hz;
    feedHitchedWindow(to60Hz);
    const PacingResult downResult =
            to60Hz.onDisplayTimingsChanged(2, PipelineMode::On,
                                           TimingChange{
                                                   .oldRefreshPeriod = k120Hz,
                                                   .newRefreshPeriod = k60Hz,
                                                   .swapDuration = k60Hz,
                                           });
    EXPECT_EQ(downResult.state.swapInterval, 1);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeSizesIntervalFromFrameWorkWhenCadenceMisses) {
    // With 15% of frames missing the 60 FPS cadence, the measured work, not the
    // old paced period, sizes the interval on the new panel.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 15'500us);
    feed(pacing, now, 20, k60Hz, 60ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k60Hz,
                                                                       .newRefreshPeriod = k120Hz,
                                                                       .swapDuration = k60Hz,
                                                               });
    // (110 * 15.5 ms + 20 * 60 ms) / 130 = 22.3 ms of work needs 3 periods (25 ms).
    EXPECT_EQ(result.state.swapInterval, 3);
}

TEST(ClassicPacingImplTest, PassiveTimingChangeKeepsPacedPeriodMeasuredJustAboveRefreshMultiple) {
    // A 60 Hz period measured 0.7 us long (16,667,367 ns) still paces
    // 2 * 8,333,333 ns within DURATION_ROUNDING_MARGIN, so a switch to 120 Hz
    // keeps 16.67 ms despite a hitch-inflated 17.2 ms mean.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 5, k60Hz, 15'500us);
    feed(pacing, now, 5, k60Hz, 60ms, 0ns, /*miss=*/true);

    const PacingResult result =
            pacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                           TimingChange{
                                                   .oldRefreshPeriod = 16'667'367ns,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           });
    EXPECT_EQ(result.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, TimingChangeKeepsFrameMarginForCadencesFasterThanOldPacedPeriod) {
    // 16.5 ms frames (17.5 ms hint) paced at 33.3 ms after a step slower meet
    // every deadline there. A timing change must not size the faster cadence
    // they were stepped off from the margin-free 16.5 ms: 120 Hz sizes 3
    // (25 ms) rather than 2, and re-applying 60 Hz keeps 2 rather than 1.
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k30Hz, 16'500us);

    const PacingResult to120Hz = pacing.onDisplayTimingsChanged(2, PipelineMode::On,
                                                                TimingChange{
                                                                        .oldRefreshPeriod = k60Hz,
                                                                        .newRefreshPeriod = k120Hz,
                                                                        .swapDuration = k60Hz,
                                                                });
    EXPECT_EQ(to120Hz.state.swapInterval, 3);

    const PacingResult reapply = pacing.onDisplayTimingsChanged(2, PipelineMode::On,
                                                                TimingChange{
                                                                        .oldRefreshPeriod = k60Hz,
                                                                        .newRefreshPeriod = k60Hz,
                                                                        .swapDuration = k60Hz,
                                                                });
    EXPECT_EQ(reapply.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, TimingChangeKeepsFrameMarginWhileFramesMiss) {
    // 33 ms of work misses 15% of 33.3 ms deadlines. Re-applying 60 Hz sizes
    // 34 ms with FRAME_MARGIN (interval 3) instead of keeping the 33.3 ms
    // cadence the frames miss until the ladder steps.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, 2 * k60Hz, 33ms);
    feed(pacing, now, 20, 2 * k60Hz, 33ms, 0ns, /*miss=*/true);

    const PacingResult result = pacing.onDisplayTimingsChanged(2, PipelineMode::On,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k60Hz,
                                                                       .newRefreshPeriod = k60Hz,
                                                                       .swapDuration = k60Hz,
                                                               });
    EXPECT_EQ(result.state.swapInterval, 3);
}

TEST(ClassicPacingImplTest, TimingReapplyKeepsIntervalForFramesWithinFrameMarginOfVsync) {
    // 16.2 ms frames meet a 60 Hz cadence, but their 17.2 ms pipelined time
    // used to re-derive interval 2 (30 FPS) whenever timings were re-applied at
    // the same refresh period: on a window rebind or a max auto-swap change.
    ClassicPacingImplementation windowPacing;
    feed(windowPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    const PacingResult windowResult =
            windowPacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                                 TimingChange{
                                                         .oldRefreshPeriod = k60Hz,
                                                         .newRefreshPeriod = k60Hz,
                                                         .swapDuration = k60Hz,
                                                 });
    EXPECT_EQ(windowResult.state.swapInterval, 1);

    ClassicPacingImplementation thresholdPacing;
    feed(thresholdPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    const PacingResult thresholdResult =
            thresholdPacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                                    TimingChange{
                                                            .oldRefreshPeriod = k60Hz,
                                                            .newRefreshPeriod = k60Hz,
                                                            .swapDuration = k60Hz,
                                                            .autoSwapIntervalThreshold = k30Hz,
                                                            .autoSwapIntervalThresholdChanged =
                                                                    true,
                                                    });
    EXPECT_EQ(thresholdResult.state.swapInterval, 1);
    EXPECT_FALSE(thresholdResult.configChanged);
}

TEST(ClassicPacingImplTest, TimingChangeDuringLadderCooldownKeepsFrameMargin) {
    // 16.5 ms frames (17.5 ms pipelined hint) miss 15% of 60 FPS deadlines, so
    // the ladder steps 60 Hz from interval 1 to 2 and restarts the miss window.
    // Its vote moves the panel to 120 Hz before the window refills. Sizing from
    // the frame cost keeps the 1 ms margin the ladder stepped on: interval 3
    // (25 ms), not interval 2 (16.67 ms), which just missed.
    ClassicPacingImplementation pacing;
    const TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow - 20, k60Hz, 16'500us);
    feed(pacing, now, 20, k60Hz, 16'500us, 0ns, /*miss=*/true);

    const PacingResult downshift = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                             50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 2);

    const PacingResult result = pacing.onDisplayTimingsChanged(downshift.state.swapInterval,
                                                               downshift.state.pipelineMode,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k60Hz,
                                                                       .newRefreshPeriod = k120Hz,
                                                                       .swapDuration = k60Hz,
                                                               },
                                                               kSetFrameRateVotable);
    EXPECT_EQ(result.state.swapInterval, 3);
}

TEST(ClassicPacingImplTest, WindowRebindWhileDownshiftedRevotesActiveTargetInsteadOfAppFloor) {
    // Live samples downshifted at 40 Hz (24 ms work -> 25 ms hint): rebinding
    // a window holds 40 Hz instead of voting the 60 Hz app floor.
    ClassicPacingImplementation downshiftedPacing;
    feed(downshiftedPacing, TimePoint{}, kFramesToFillWindow, k40Hz, 24ms);
    ASSERT_TRUE(downshiftedPacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    downshiftedPacing.onWindowChanged();
    const PacingResult downshiftedRebind =
            downshiftedPacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                                      TimingChange{
                                                              .oldRefreshPeriod = k40Hz,
                                                              .newRefreshPeriod = k40Hz,
                                                              .swapDuration = k60Hz,
                                                      },
                                                      kSetFrameRateVotable);
    EXPECT_EQ(downshiftedRebind.state.swapInterval, 1);
    ASSERT_TRUE(downshiftedRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*downshiftedRebind.vote.frameRateHz, 40.0f, 0.05f);

    // Live samples meeting healthy 60 FPS on 60 Hz (16.2 ms work -> 17.2 ms hint):
    // capping at the active paced period keeps the rebind vote at 60 Hz.
    ClassicPacingImplementation steadyPacing;
    feed(steadyPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 16'200us);
    ASSERT_TRUE(steadyPacing.voteRefreshPeriod(k60Hz, k60Hz, kSetFrameRateVotable).emitted());

    steadyPacing.onWindowChanged();
    const PacingResult steadyRebind =
            steadyPacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                                 TimingChange{
                                                         .oldRefreshPeriod = k60Hz,
                                                         .newRefreshPeriod = k60Hz,
                                                         .swapDuration = k60Hz,
                                                 },
                                                 kSetFrameRateVotable);
    EXPECT_EQ(steadyRebind.state.swapInterval, 1);
    ASSERT_TRUE(steadyRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*steadyRebind.vote.frameRateHz, 60.0f, 0.05f);

    // Frame cost kept through the 2 s cooldown after a downshift on discrete
    // {60, 120} Hz: rebinding keeps the 120 Hz harmonic vote (5 * 8.33 ms = 41.67 ms)
    // instead of voting back to 60 Hz.
    const RefreshPeriodMap discretePeriods = makePhysical60And120HzPeriods();
    const VotableRefreshPeriods discreteVotable{
            .periods = &discretePeriods,
            .usesSetFrameRate = true,
    };
    ClassicPacingImplementation refillPacing;
    feed(refillPacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift =
            refillPacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz, 50ms, true,
                                            discreteVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    refillPacing.onWindowChanged();
    const PacingResult refillRebind =
            refillPacing.onDisplayTimingsChanged(downshift.state.swapInterval,
                                                 downshift.state.pipelineMode,
                                                 TimingChange{
                                                         .oldRefreshPeriod = k60Hz,
                                                         .newRefreshPeriod = k60Hz,
                                                         .swapDuration = k60Hz,
                                                 },
                                                 discreteVotable);
    EXPECT_EQ(refillRebind.state.swapInterval, 3);
    ASSERT_TRUE(refillRebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*refillRebind.vote.frameRateHz, 120.0f, 0.05f);
}

TEST(ClassicPacingImplTest, WindowRebindWithSwapDurationChangeStillVotesNewAppFloor) {
    ClassicPacingImplementation pacing;
    feed(pacing, TimePoint{}, kFramesToFillWindow, k40Hz, 22ms);
    ASSERT_TRUE(pacing.voteRefreshPeriod(k40Hz, k60Hz, kSetFrameRateVotable).emitted());

    pacing.onWindowChanged();
    const PacingResult rebind = pacing.onDisplayTimingsChanged(1, PipelineMode::On,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k40Hz,
                                                                       .newRefreshPeriod = k40Hz,
                                                                       .swapDuration = k30Hz,
                                                                       .swapDurationChanged = true,
                                                               },
                                                               kSetFrameRateVotable);
    ASSERT_TRUE(rebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*rebind.vote.frameRateHz, 30.0f, 0.05f);

    // Samples were cleared by the explicit swap-duration change.
    pacing.onWindowChanged();
    EXPECT_FALSE(pacing.updateSwapInterval(1, PipelineMode::On, k40Hz, k30Hz, 50ms, true,
                                           kSetFrameRateVotable)
                         .vote.emitted());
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
    const TimePoint next = feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 5ms);
    feed(pacing, next, 5, k60Hz, 5ms, 0ns, /*miss=*/true);

    pacing.onWindowChanged();
    const PacingResult rebind = pacing.onDisplayTimingsChanged(2, PipelineMode::On,
                                                               TimingChange{
                                                                       .oldRefreshPeriod = k90Hz,
                                                                       .newRefreshPeriod = k90Hz,
                                                                       .swapDuration = k60Hz,
                                                               },
                                                               votable);
    EXPECT_EQ(rebind.state.swapInterval, 2);
    ASSERT_TRUE(rebind.vote.frameRateHz.has_value());
    EXPECT_NEAR(*rebind.vote.frameRateHz, 60.0f, 0.05f);
}

TEST(ClassicPacingImplTest, AutoSwapIntervalChangeForgetsSamplesAndCost) {
    // Toggling auto swap interval clears live samples and preserved frame cost,
    // so a subsequent timing change adopts the app floor.
    ClassicPacingImplementation pacing;
    const TimePoint afterDownshift =
            feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                             50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Toggling during the post-step cooldown discards the preserved cost.
    pacing.onAutoSwapIntervalChanged();
    const PacingResult afterCooldownToggle =
            pacing.onDisplayTimingsChanged(downshift.state.swapInterval, PipelineMode::On,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(afterCooldownToggle.state.swapInterval, 2);

    // Toggling with a full live window clears samples and cost alike.
    feed(pacing, afterDownshift, kFramesToFillWindow, k60Hz, 22ms);
    pacing.onAutoSwapIntervalChanged();
    EXPECT_FALSE(pacing.updateSwapInterval(3, PipelineMode::On, k60Hz, k60Hz, 50ms, true,
                                           kSetFrameRateVotable)
                         .vote.emitted());

    const PacingResult afterSwitch =
            pacing.onDisplayTimingsChanged(downshift.state.swapInterval, PipelineMode::On,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(afterSwitch.state.swapInterval, 2);
}

TEST(ClassicPacingImplTest, OnFrameCompletedAttachesPipelinedGpuDurationAndMissToPreviousFrame) {
    ClassicPacingImplementation pacing;
    TimePoint now{};

    // Pipelined GPU-bound frames: CPU is fast (4 ms, on time) while each next
    // frame reports the previous frame's 22 ms GPU overrun + miss.
    for (int i = 0; i < kFramesToFillWindow; ++i) {
        pacing.onFrameCompleted(FrameSample{
                .timestamp = now,
                .cpuTime = 4ms,
                .gpuTime = i == 0 ? -1ns : 22ms,
                .pipelineMode = PipelineMode::On,
                .frameMissed = false,
                .previousFrameMissed = i > 0,
        });
        now += k60Hz;
    }

    const PacingResult result = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz, 50ms,
                                                          true, kSetFrameRateVotable);
    EXPECT_TRUE(result.configChanged);
    EXPECT_EQ(result.state.swapInterval, 2);
    ASSERT_TRUE(result.vote.frameRateHz.has_value());
    EXPECT_NEAR(*result.vote.frameRateHz, 1e9f / 23'000'000.f, 0.05f);
}

TEST(ClassicPacingImplTest, RollingCostUpdatesDuringLadderCooldownWithoutPrematureStep) {
    // After a downshift, the 2 s cooldown suppresses ladder decisions while the
    // rolling cost estimator keeps incorporating new frames.
    ClassicPacingImplementation pacing;
    TimePoint now = feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                             50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Feed 1.5 s of lighter 10 ms frames during the 2 s cooldown.
    feed(pacing, now, 30, 50ms, 10ms);
    const PacingResult duringCooldown = pacing.updateSwapInterval(3, PipelineMode::On, k60Hz, k60Hz,
                                                                  50ms, true, kSetFrameRateVotable);
    EXPECT_FALSE(duringCooldown.configChanged);
    EXPECT_EQ(duringCooldown.state.swapInterval, 3);
    EXPECT_FALSE(duringCooldown.vote.emitted());

    // The rolling cost window retains 33 frames of 38 ms and 30 frames of 10 ms
    // (mean CPU = 24,666,666 ns, pipelined = 25,666,666 ns -> interval 4 on
    // 120 Hz), instead of a frozen pre-step scalar (39 ms -> interval 5).
    const PacingResult timingSwitch =
            pacing.onDisplayTimingsChanged(3, PipelineMode::On,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(timingSwitch.state.swapInterval, 4);
}

TEST(ClassicPacingImplTest, LongPauseDuringCooldownDropsPreservedCostForTimingSwitch) {
    ClassicPacingImplementation pacing;
    const TimePoint now =
            feed(pacing, TimePoint{}, kFramesToFillWindow, k60Hz, 38ms, 0ns, /*miss=*/true);
    const PacingResult downshift = pacing.updateSwapInterval(1, PipelineMode::On, k60Hz, k60Hz,
                                                             50ms, true, kSetFrameRateVotable);
    ASSERT_TRUE(downshift.configChanged);
    ASSERT_EQ(downshift.state.swapInterval, 3);

    // Resuming after a > 2 s pause discards the pre-pause cost, so a subsequent
    // display switch adopts the 60 Hz app floor (interval 2 on 120 Hz).
    pacing.onFrameCompleted(FrameSample{
            .timestamp = now + 10s,
            .cpuTime = 4ms,
            .gpuTime = 4ms,
            .pipelineMode = PipelineMode::Off,
            .frameMissed = false,
    });
    const PacingResult afterPause =
            pacing.onDisplayTimingsChanged(3, PipelineMode::On,
                                           TimingChange{
                                                   .oldRefreshPeriod = k60Hz,
                                                   .newRefreshPeriod = k120Hz,
                                                   .swapDuration = k60Hz,
                                           },
                                           kSetFrameRateVotable);
    EXPECT_EQ(afterPause.state.swapInterval, 2);
}
