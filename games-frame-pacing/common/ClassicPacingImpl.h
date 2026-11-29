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

#pragma once

#if defined(__ANDROID__)
#ifndef LOG_TAG
#define LOG_TAG "SwappyCommon"
#endif
#include "SwappyLog.h"
#else
#ifndef SWAPPY_LOGV
#define SWAPPY_LOGV(...)
#endif
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

#include "DisplayRateController.h"
#include "FrameDurations.h"
#include "PacingImplementation.h"
#include "SwapIntervalLadder.h"

namespace swappy {

class ClassicPacingImplementation final : public PacingImplementation {
public:
    void onFrameCompleted(const FrameSample& sample) override {
        mDurations.recordFrame(sample);
    }

    void onWindowChanged() override {
        mDisplayRateController.onWindowChanged();
    }

    void onAutoSwapIntervalChanged() override {
        forgetSamples();
    }

    RefreshRateVote voteRefreshPeriod(
            std::chrono::nanoseconds targetPeriod, std::chrono::nanoseconds minSwapDuration,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) override {
        if (votableRefreshPeriods.usesSetFrameRate) {
            const auto votedHz =
                    mDisplayRateController.voteFrameRateHz(targetPeriod, minSwapDuration,
                                                           votableRefreshPeriods.periods);
            const int64_t traceHz = (mDisplayRateController.lastVotedMillihertz() + 500) / 1000;
            return RefreshRateVote{
                    .frameRateHz = votedHz,
                    .traceValue = traceHz,
            };
        }
        if (votableRefreshPeriods.periods == nullptr) {
            return RefreshRateVote{};
        }
        const auto selection =
                mDisplayRateController.selectDisplayMode(votableRefreshPeriods.periods,
                                                         targetPeriod, minSwapDuration);
        return RefreshRateVote{
                .displayModeId =
                        selection.changed ? std::optional<int>(selection.modeId) : std::nullopt,
                .traceValue = selection.refreshPeriod.count(),
        };
    }

    PacingResult onFramePacingReset(
            std::chrono::nanoseconds refreshPeriod, std::chrono::nanoseconds minSwapDuration,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) override {
        using namespace std::chrono_literals;
        forgetSamples();
        std::chrono::nanoseconds resetTarget = minSwapDuration;
        if (resetTarget <= 0ns) {
            resetTarget = refreshPeriod;
            if (votableRefreshPeriods.periods != nullptr) {
                const auto fastestIt = votableRefreshPeriods.periods->upper_bound(0ns);
                if (fastestIt != votableRefreshPeriods.periods->end()) {
                    resetTarget = fastestIt->first;
                }
            }
        }
        // The reset target is exact even without an app floor, so it is passed as its
        // own floor to keep the 0.1 Hz vote margin rather than the measured 2%.
        return PacingResult{
                .autoSwapInterval = calculateSwapInterval(minSwapDuration, refreshPeriod),
                .pipelineMode = PipelineMode::On,
                .configChanged = true,
                .vote = voteRefreshPeriod(resetTarget, resetTarget, votableRefreshPeriods),
        };
    }

    PacingResult updateSwapInterval(
            int32_t currentSwapInterval, PipelineMode currentPipelineMode,
            std::chrono::nanoseconds refreshPeriod, std::chrono::nanoseconds swapDuration,
            std::chrono::nanoseconds autoSwapIntervalThreshold, bool pipelineModeAutoMode,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) override {
        using namespace std::chrono_literals;

        const auto input = makeLadderInput(mDurations, refreshPeriod, swapDuration,
                                           autoSwapIntervalThreshold, pipelineModeAutoMode);
        if (!input) {
            return PacingResult{
                    .autoSwapInterval = currentSwapInterval,
                    .pipelineMode = currentPipelineMode,
                    .configChanged = false,
            };
        }

        const LadderState current = {currentSwapInterval, currentPipelineMode};
        const LadderDecision decision = decideSwapInterval(current, *input);

        SWAPPY_LOGV("mPipelineMode = %d", static_cast<int>(currentPipelineMode));
        SWAPPY_LOGV("Average cpu frame time = %.2f",
                    (input->averageFrameTime.getCpuTime().count()) / 1e6f);
        SWAPPY_LOGV("Average gpu frame time = %.2f",
                    (input->averageFrameTime.getGpuTime().count()) / 1e6f);
        SWAPPY_LOGV("upperBound = %.2f", decision.upperBound.count() / 1e6f);
        SWAPPY_LOGV("lowerBound = %.2f", decision.lowerBound.count() / 1e6f);
        SWAPPY_LOGV("frame missed = %d%%", input->missedFramesPercent);
        SWAPPY_LOGV("pipelineFrameTime = %.2f", decision.preferredRefreshPeriodHint.count() / 1e6f);

        switch (decision.action) {
            case LadderAction::SwapSlower:
                SWAPPY_LOGV("Rendering takes too much time for the given config");
                break;
            case LadderAction::SwapFaster:
                SWAPPY_LOGV("Rendering is much shorter for the given config");
                break;
            case LadderAction::PipelineOff:
                SWAPPY_LOGV("Rendering time fits the current swap interval without pipelining");
                break;
            case LadderAction::None:
                break;
        }

        if (decision.next.autoSwapInterval != currentSwapInterval) {
            SWAPPY_LOGV("Changing Swap interval to %d from %d", decision.next.autoSwapInterval,
                        currentSwapInterval);
        }
        if (decision.next.pipelineMode != currentPipelineMode) {
            SWAPPY_LOGV("Turning %s pipelining",
                        decision.next.pipelineMode == PipelineMode::On ? "on" : "off");
        }

        const AutoSwapBounds bounds =
                autoSwapBounds(refreshPeriod, swapDuration, autoSwapIntervalThreshold);
        // Vote no slower than the paced period unless the ladder steps slower.
        // The hint carries FRAME_MARGIN, so on-time frames within 1 ms of VSYNC
        // read longer than the paced period. Late frames that miss no more than
        // FRAME_DROP_THRESHOLD percent of deadlines are held too: a slower vote
        // can drop clocks with the panel rate and lock pacing in there, so only
        // the ladder's miss check moves the panel slower. A step slower keeps the
        // measured hint, since the ladder already found that the frames miss.
        const auto pacedPeriod = refreshPeriod * decision.next.autoSwapInterval;
        const auto targetRefreshPeriod =
                (decision.action == LadderAction::SwapSlower || pacedPeriod <= 0ns)
                ? decision.preferredRefreshPeriodHint
                : std::min(decision.preferredRefreshPeriodHint, pacedPeriod);
        const RefreshRateVote vote =
                voteClampedRefreshPeriod(decision.next.autoSwapInterval, bounds,
                                         targetRefreshPeriod, swapDuration,
                                         autoSwapIntervalThreshold, votableRefreshPeriods);

        if (decision.configChanged) {
            restartSamples(decision.preferredRefreshPeriodHint);
        } else {
            mLastClearedPipelineFrameTime = 0ns;
        }

        return PacingResult{
                .autoSwapInterval = decision.next.autoSwapInterval,
                .pipelineMode = decision.next.pipelineMode,
                .configChanged = decision.configChanged,
                .vote = vote,
        };
    }

    PacingResult onDisplayTimingsChanged(
            int32_t currentSwapInterval, PipelineMode currentPipelineMode,
            const TimingChange& change,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) override {
        using namespace std::chrono_literals;
        if (!change.autoSwapIntervalEnabled) {
            forgetSamples();
            const int32_t autoSwapInterval =
                    calculateSwapInterval(change.swapDuration, change.newRefreshPeriod);
            return PacingResult{
                    .autoSwapInterval = autoSwapInterval,
                    .pipelineMode = PipelineMode::On,
                    .configChanged = false,
                    .vote = voteRefreshPeriod(change.swapDuration, change.swapDuration,
                                              votableRefreshPeriods),
            };
        }

        if (change.swapDurationChanged) {
            forgetSamples();
        }

        const auto oldPacedPeriod = change.oldRefreshPeriod * currentSwapInterval;
        const auto livePipelineFrameTime =
                mDurations.getAverageFrameTime().getTime(PipelineMode::On);
        const auto rememberedPipelineFrameTime = livePipelineFrameTime != 0ns
                ? livePipelineFrameTime
                : mLastClearedPipelineFrameTime;
        const auto targetDuration = rememberedPipelineFrameTime != 0ns ? rememberedPipelineFrameTime
                                                                       : change.swapDuration;
        // Size from the frame time with FRAME_MARGIN, as the ladder does. A
        // remembered hint is the frame time the ladder just stepped on.
        int32_t autoSwapInterval = calculateSwapInterval(targetDuration, change.newRefreshPeriod);
        // The 2 s mean includes hitches of up to 100 ms, so trust the miss rate,
        // as the ladder does.
        if (livePipelineFrameTime != 0ns &&
            mDurations.getMissedFramePercent() <= FRAME_DROP_THRESHOLD) {
            const auto keptInterval =
                    swapIntervalForPacedPeriod(oldPacedPeriod, change.newRefreshPeriod);
            if (keptInterval.has_value()) {
                // Keep a cadence that meets its deadlines rather than stepping
                // slower. A faster cadence keeps FRAME_MARGIN, as the ladder's
                // SwapFaster does, so a timing change cannot undo a step slower.
                autoSwapInterval = std::min(autoSwapInterval, *keptInterval);
            } else {
                // The new refresh period cannot pace the old one, as when the
                // platform serves a 39.5 Hz vote at 40 Hz. That vote already
                // added FRAME_MARGIN, and adding it again would step one interval
                // past the served rate, so size from the frame work alone.
                autoSwapInterval = calculateSwapInterval(livePipelineFrameTime - FRAME_MARGIN,
                                                         change.newRefreshPeriod);
            }
        }

        const auto floorTolerance =
                std::max(DURATION_ROUNDING_MARGIN, swapIntervalRoundingMargin(change.swapDuration));
        const bool swapIntervalValid =
                change.newRefreshPeriod * autoSwapInterval + floorTolerance >= change.swapDuration;
        const AutoSwapBounds bounds = autoSwapBounds(change.newRefreshPeriod, change.swapDuration,
                                                     change.autoSwapIntervalThreshold);
        autoSwapInterval = bounds.clamp(swapIntervalValid ? autoSwapInterval : bounds.floor);

        RefreshRateVote vote;
        bool configChanged = false;
        if (change.autoSwapIntervalThresholdChanged && !change.swapDurationChanged) {
            restartSamples(rememberedPipelineFrameTime);
            // Report the re-clamp so the caller notifies swapIntervalChanged
            // listeners.
            configChanged = autoSwapInterval != currentSwapInterval;
            vote = voteClampedRefreshPeriod(autoSwapInterval, bounds, targetDuration,
                                            change.swapDuration, change.autoSwapIntervalThreshold,
                                            votableRefreshPeriods);
        } else {
            const auto newPacedPeriod = change.newRefreshPeriod * autoSwapInterval;
            const bool budgetLoosened =
                    newPacedPeriod > oldPacedPeriod + DURATION_ROUNDING_MARGIN ||
                    currentPipelineMode == PipelineMode::Off;
            if (budgetLoosened) {
                mDurations.clearMissesFittingBudget(newPacedPeriod, PipelineMode::On);
            }
            const bool floorOrRecoveryVote = change.swapDurationChanged || !swapIntervalValid ||
                    autoSwapInterval > bounds.ceiling;
            if (floorOrRecoveryVote || !mDisplayRateController.hasVoted()) {
                std::chrono::nanoseconds voteTarget = change.swapDuration;
                // On a window re-bind without a floor or recovery trigger, re-vote
                // the active pacing target rather than kicking a downshifted panel
                // back to the app floor.
                if (!floorOrRecoveryVote && rememberedPipelineFrameTime != 0ns) {
                    voteTarget = newPacedPeriod > 0ns
                            ? std::min(rememberedPipelineFrameTime, newPacedPeriod)
                            : rememberedPipelineFrameTime;
                }
                vote = voteClampedRefreshPeriod(autoSwapInterval, bounds, voteTarget,
                                                change.swapDuration,
                                                change.autoSwapIntervalThreshold,
                                                votableRefreshPeriods);
            }
        }

        return PacingResult{
                .autoSwapInterval = autoSwapInterval,
                .pipelineMode = PipelineMode::On,
                .configChanged = configChanged,
                .vote = vote,
        };
    }

private:
    // Sample clears go through forgetSamples() or restartSamples(), so each one
    // decides whether mLastClearedPipelineFrameTime survives it.
    void forgetSamples() {
        mDurations.clear();
        mLastClearedPipelineFrameTime = std::chrono::nanoseconds(0);
    }

    // Clears samples while keeping `pipelineFrameTime` until new samples or an
    // explicit reset arrive.
    void restartSamples(std::chrono::nanoseconds pipelineFrameTime) {
        mDurations.clear();
        mLastClearedPipelineFrameTime = pipelineFrameTime;
    }

    // Returns the swap interval that paces pacedPeriod on refreshPeriod within
    // DURATION_ROUNDING_MARGIN, or nullopt when no multiple of refreshPeriod
    // does (for example, 33.3 ms on a 25 ms panel).
    [[nodiscard]] static std::optional<int32_t> swapIntervalForPacedPeriod(
            std::chrono::nanoseconds pacedPeriod, std::chrono::nanoseconds refreshPeriod) {
        using namespace std::chrono_literals;
        if (pacedPeriod <= 0ns || refreshPeriod <= 0ns) {
            return std::nullopt;
        }
        // Round to the nearest multiple: calculateSwapInterval() rounds up once
        // the remainder passes swapIntervalRoundingMargin(), which would reject
        // paced periods up to DURATION_ROUNDING_MARGIN above a multiple.
        const int64_t interval = (pacedPeriod + refreshPeriod / 2) / refreshPeriod;
        if (interval < 1 || interval > INT32_MAX ||
            std::chrono::abs(refreshPeriod * interval - pacedPeriod) > DURATION_ROUNDING_MARGIN) {
            return std::nullopt;
        }
        return static_cast<int32_t>(interval);
    }

    RefreshRateVote voteClampedRefreshPeriod(int32_t swapInterval, const AutoSwapBounds& bounds,
                                             std::chrono::nanoseconds targetPeriod,
                                             std::chrono::nanoseconds minSwapDuration,
                                             std::chrono::nanoseconds autoSwapIntervalThreshold,
                                             const VotableRefreshPeriods& votableRefreshPeriods) {
        using namespace std::chrono_literals;
        if (swapInterval > bounds.ceiling) {
            const auto recoveryPeriod =
                    minSwapDuration > 0ns ? minSwapDuration : autoSwapIntervalThreshold;
            return recoveryPeriod > 0ns
                    ? voteRefreshPeriod(recoveryPeriod, minSwapDuration, votableRefreshPeriods)
                    : RefreshRateVote{};
        }
        if (targetPeriod <= 0ns) {
            return votableRefreshPeriods.usesSetFrameRate
                    ? RefreshRateVote{}
                    : voteRefreshPeriod(0ns, minSwapDuration, votableRefreshPeriods);
        }
        const auto maxPreferredPeriod = std::max(minSwapDuration, autoSwapIntervalThreshold);
        return voteRefreshPeriod(std::min(targetPeriod, maxPreferredPeriod), minSwapDuration,
                                 votableRefreshPeriods);
    }

    FrameDurations mDurations;
    DisplayRateController mDisplayRateController;
    // Pipelined frame time of the last cleared window that preserves pacing,
    // read by onDisplayTimingsChanged() while samples refill; zero when unknown.
    std::chrono::nanoseconds mLastClearedPipelineFrameTime{0};
};

} // namespace swappy
