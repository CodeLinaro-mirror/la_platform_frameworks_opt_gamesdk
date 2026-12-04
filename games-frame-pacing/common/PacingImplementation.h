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

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>

#include "PacingTypes.h"
#include "RefreshPeriodSet.h"

namespace swappy {

// Platform refresh-rate voting path and currently reported refresh periods.
struct VotableRefreshPeriods {
    // Non-owning pointer; null until the platform reports refresh periods.
    const RefreshPeriodMap* periods = nullptr;
    // True when ANativeWindow_setFrameRate is active on a bound window; false
    // selects physical Display.Modes via preferredDisplayModeId.
    bool usesSetFrameRate = false;
};

struct RefreshRateVote {
    // Frame rate (in Hz) for ANativeWindow_setFrameRate when outside the deadband.
    std::optional<float> frameRateHz;
    // Display.Mode ID for WindowManager preferredDisplayModeId when the mode changes.
    std::optional<int> displayModeId;
    // Value recorded on the "preferredRefreshPeriod" trace counter when a vote
    // path is active (rounded Hz for setFrameRate, period in ns for Display.Mode).
    std::optional<int64_t> traceValue;

    [[nodiscard]] bool emitted() const noexcept {
        return frameRateHz.has_value() || displayModeId.has_value();
    }
};

struct TimingChange {
    std::chrono::nanoseconds oldRefreshPeriod{0};
    std::chrono::nanoseconds newRefreshPeriod{0};
    std::chrono::nanoseconds swapDuration{0};
    std::chrono::nanoseconds autoSwapIntervalThreshold{DEFAULT_AUTO_SWAP_INTERVAL_THRESHOLD};
    bool swapDurationChanged = false;
    bool autoSwapIntervalThresholdChanged = false;
    bool autoSwapIntervalEnabled = true;
};

// Strategy-controlled pacing configuration applied by SwappyCommon to pace
// subsequent frames. Kept separate from one-shot side effects in PacingResult
// so callers can store and replace it as a unit.
struct PacingState {
    int32_t swapInterval = 1;
    PipelineMode pipelineMode = PipelineMode::On;

    bool operator==(const PacingState& other) const noexcept {
        return swapInterval == other.swapInterval && pipelineMode == other.pipelineMode;
    }
    bool operator!=(const PacingState& other) const noexcept {
        return !(*this == other);
    }
};

struct PacingResult {
    PacingState state;
    bool configChanged = false;
    RefreshRateVote vote;
};

class PacingImplementation {
public:
    virtual ~PacingImplementation() = default;

    // Factory method: returns the active pacing strategy instance.
    static std::unique_ptr<PacingImplementation> create();

    // Records a raw per-frame timing measurement from waitForNextFrame().
    virtual void onFrameCompleted(const FrameSample& sample) = 0;

    // Resets per-window frame-rate vote state when a new ANativeWindow is bound.
    virtual void onWindowChanged() = 0;

    // Clears sample history and remembered pacing state when auto swap interval
    // mode is toggled on or off.
    virtual void onAutoSwapIntervalChanged() = 0;

    // Evaluates a direct refresh-period vote (such as on frame-pacing reset).
    [[nodiscard]] virtual RefreshRateVote voteRefreshPeriod(
            std::chrono::nanoseconds targetPeriod, std::chrono::nanoseconds minSwapDuration,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) = 0;

    // Resets pacing state and evaluates the reset refresh-rate vote. Votes
    // minSwapDuration when positive, or the fastest period in
    // votableRefreshPeriods (falling back to refreshPeriod).
    // votableRefreshPeriods.periods must stay valid for the duration of the
    // call.
    virtual PacingResult onFramePacingReset(
            std::chrono::nanoseconds refreshPeriod, std::chrono::nanoseconds minSwapDuration,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) = 0;

    // Sets configChanged when an auto-swap threshold change re-clamps the swap
    // interval, so the caller notifies swapIntervalChanged listeners.
    // votableRefreshPeriods.periods must stay valid for the duration of the call.
    virtual PacingResult onDisplayTimingsChanged(
            int32_t currentSwapInterval, PipelineMode currentPipelineMode,
            const TimingChange& change,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) = 0;

    // votableRefreshPeriods.periods must stay valid for the duration of the call.
    virtual PacingResult updateSwapInterval(
            int32_t currentSwapInterval, PipelineMode currentPipelineMode,
            std::chrono::nanoseconds refreshPeriod, std::chrono::nanoseconds swapDuration,
            std::chrono::nanoseconds autoSwapIntervalThreshold, bool pipelineModeAutoMode,
            const VotableRefreshPeriods& votableRefreshPeriods = {}) = 0;
};

} // namespace swappy
