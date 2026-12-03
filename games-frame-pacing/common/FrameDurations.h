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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>

#include "PacingTypes.h"

// Frame-time tracking behind Swappy's swap interval ladder and display timing
// updates. One rolling sample deque serves two independent reset lifecycles:
//   1. Deadline misses — suffix starting at mMissWindowStart, invalidated via
//                        resetForNewDeadline() whenever the active deadline
//                        changes (restarting the 2 s ladder cooldown) or pruned
//                        via clearMissesFittingBudget().
//   2. Frame cost      — full rolling window of CPU/GPU work, preserved across
//                        ladder steps and threshold changes and cleared only on
//                        clear() or pauses longer than 2 s.
//
// Kept free of platform dependencies (no JNI, ChoreographerThread, or
// SwappyDisplayManager headers) so host tests can exercise both lifecycles
// directly.

namespace swappy {

// Added to every frame time as a safety margin against the measured cost being
// an underestimate. `inline` because FrameDuration::getTime() below is an
// inline function that reads it, so all translation units must agree on one
// entity rather than each getting an internal-linkage copy.
inline constexpr std::chrono::nanoseconds FRAME_MARGIN = std::chrono::milliseconds(1);

class FrameDuration {
public:
    FrameDuration() = default;

    FrameDuration(std::chrono::nanoseconds cpuTime, std::chrono::nanoseconds gpuTime,
                  bool frameMissedDeadline)
          : mCpuTime(std::min(cpuTime, MAX_DURATION)),
            mGpuTime(gpuTime >= std::chrono::nanoseconds(0) ? std::min(gpuTime, MAX_DURATION)
                                                            : std::chrono::nanoseconds(0)),
            mHasGpuTime(gpuTime >= std::chrono::nanoseconds(0)),
            mFrameMissedDeadline(frameMissedDeadline) {}

    // Creates a pipelined sample whose CPU duration is known now and whose own
    // GPU duration will be attached on the next frame's fence wait via
    // FrameDurations::completeLastPipelinedFrame().
    [[nodiscard]] static FrameDuration withPendingGpu(std::chrono::nanoseconds cpuTime,
                                                      bool cpuMissedDeadline) {
        return FrameDuration(cpuTime, std::chrono::nanoseconds(-1), cpuMissedDeadline);
    }

    std::chrono::nanoseconds getCpuTime() const {
        return mCpuTime;
    }
    std::chrono::nanoseconds getGpuTime() const {
        return mGpuTime;
    }
    bool hasGpuTime() const {
        return mHasGpuTime;
    }

    bool frameMiss() const {
        return mFrameMissedDeadline;
    }

    void completeGpu(std::chrono::nanoseconds gpuTime) {
        if (gpuTime >= std::chrono::nanoseconds(0)) {
            mGpuTime = std::min(gpuTime, MAX_DURATION);
            mHasGpuTime = true;
        }
    }

    void markMiss() {
        mFrameMissedDeadline = true;
    }

    void clearMiss() {
        mFrameMissedDeadline = false;
    }

    std::chrono::nanoseconds getTime(PipelineMode pipeline) const {
        if (mCpuTime == std::chrono::nanoseconds(0) && mGpuTime == std::chrono::nanoseconds(0)) {
            return std::chrono::nanoseconds(0);
        }

        if (pipeline == PipelineMode::On) {
            return std::max(mCpuTime, mGpuTime) + FRAME_MARGIN;
        }

        return mCpuTime + mGpuTime + FRAME_MARGIN;
    }

private:
    std::chrono::nanoseconds mCpuTime = std::chrono::nanoseconds(0);
    std::chrono::nanoseconds mGpuTime = std::chrono::nanoseconds(0);
    bool mHasGpuTime = false;
    bool mFrameMissedDeadline = false;

    static constexpr std::chrono::nanoseconds MAX_DURATION = std::chrono::milliseconds(100);
};

// Tracks rolling CPU/GPU frame cost and active-deadline misses over one sample
// deque so each lifecycle event resets only the state it invalidates:
//   - resetForNewDeadline(): advances mMissWindowStart past existing samples,
//     clearing misses and restarting the 2 s ladder cooldown while keeping the
//     rolling frame-cost estimate intact.
//   - clear(): resets both (app floor change, reset, auto-mode toggle, or
//     pauses longer than FRAME_DURATION_SAMPLE_SECONDS).
class FrameDurations {
public:
    using TimePoint = std::chrono::time_point<std::chrono::steady_clock>;

    struct WindowSnapshot {
        FrameDuration averageFrameTime;
        int missedFramesPercent = 0;
    };

    // The caller supplies the sample timestamp rather than add() reading
    // steady_clock::now() itself, so host tests can drive a multi-minute
    // timeline in microseconds. Timestamps must be non-decreasing across
    // calls. SwappyCommon reads the clock under mMutex, which gives this
    // ordering for free on the production path.
    //
    // A gap longer than FRAME_DURATION_SAMPLE_SECONDS between consecutive
    // samples restarts both windows from the new sample so no stale pre-pause
    // sample survives outside the current window.
    void add(FrameDuration frameDuration, TimePoint now) {
        if (!mFrames.empty() && now - mFrames.back().first > FRAME_DURATION_SAMPLE_SECONDS) {
            clear();
        }
        mFrames.push_back({now, frameDuration});
        mCpuTimeSum += frameDuration.getCpuTime();
        if (frameDuration.hasGpuTime()) {
            mGpuTimeSum += frameDuration.getGpuTime();
            ++mGpuSampleCount;
        }
        if (frameDuration.frameMiss()) {
            ++mMissedFrameCount;
        }

        // Retain one sample older than FRAME_DURATION_SAMPLE_SECONDS so
        // hasEnoughSamples() stays true in steady state.
        while (mFrames.size() >= 2 &&
               now - (mFrames.begin() + 1)->first > FRAME_DURATION_SAMPLE_SECONDS) {
            const FrameDuration& evicted = mFrames.front().second;
            mCpuTimeSum -= evicted.getCpuTime();
            if (evicted.hasGpuTime()) {
                mGpuTimeSum -= evicted.getGpuTime();
                --mGpuSampleCount;
            }
            if (mMissWindowStart > 0) {
                --mMissWindowStart;
            } else if (evicted.frameMiss()) {
                --mMissedFrameCount;
            }
            mFrames.pop_front();
        }
    }

    // Records a raw per-frame measurement, attaching completed GPU time and
    // any GPU deadline miss to the prior pending sample when pipelining is on.
    void recordFrame(const FrameSample& sample) {
        if (sample.pipelineMode == PipelineMode::On) {
            completeLastPipelinedFrame(sample.gpuTime, sample.previousFrameMissed);
            add(FrameDuration::withPendingGpu(sample.cpuTime, sample.frameMissed),
                sample.timestamp);
        } else {
            add(FrameDuration(sample.cpuTime, sample.gpuTime, sample.frameMissed),
                sample.timestamp);
        }
    }

    // Returns true once the miss window, whose 2 s span is the ladder cooldown,
    // has enough history for a ladder decision. Because the miss window is a
    // suffix of mFrames with non-decreasing timestamps, this implies a full
    // frame-cost window as well.
    [[nodiscard]] bool hasEnoughSamples() const {
        return hasEnoughMissSamples();
    }

    // Returns a consistent snapshot for a ladder decision once the 2 s miss
    // window has filled (implying a full cost window), or std::nullopt
    // otherwise.
    [[nodiscard]] std::optional<WindowSnapshot> ladderSnapshot() const {
        const auto missedPercent = getMissedFramePercent();
        if (!missedPercent.has_value()) {
            return std::nullopt;
        }
        return WindowSnapshot{
                .averageFrameTime = getAverageFrameTime(),
                .missedFramesPercent = *missedPercent,
        };
    }

    // Returns the estimated mean frame cost when the cost window is full, or a
    // zero-initialised duration otherwise. Remains valid across
    // resetForNewDeadline(). Completed GPU samples are averaged over
    // mGpuSampleCount so a trailing pending pipelined sample never biases the
    // GPU mean downward.
    [[nodiscard]] FrameDuration getAverageFrameTime() const {
        if (!hasEnoughCostSamples()) {
            return {};
        }
        const auto avgCpu = mCpuTimeSum / static_cast<int64_t>(mFrames.size());
        const auto avgGpu = mGpuSampleCount > 0
                ? (mGpuTimeSum / static_cast<int64_t>(mGpuSampleCount))
                : std::chrono::nanoseconds(0);
        return FrameDuration(avgCpu, avgGpu, /*frameMissedDeadline=*/false);
    }

    // Returns the rounded percentage of missed frames when the miss window is
    // full, or std::nullopt otherwise, such as during the ladder cooldown after
    // resetForNewDeadline().
    [[nodiscard]] std::optional<int> getMissedFramePercent() const {
        if (!hasEnoughMissSamples()) {
            return std::nullopt;
        }
        const size_t missSampleCount = mFrames.size() - mMissWindowStart;
        return static_cast<int>(std::round(mMissedFrameCount * 100.0f / missSampleCount));
    }

    // Attach the newest pending pipelined sample's GPU duration (when
    // non-negative) and charge any GPU deadline miss. Ignore empty windows and
    // samples that already recorded GPU time in PipelineMode::Off.
    bool completeLastPipelinedFrame(std::chrono::nanoseconds gpuTime, bool gpuMissedDeadline) {
        if (mFrames.empty() || mFrames.back().second.hasGpuTime()) {
            return false;
        }
        FrameDuration& last = mFrames.back().second;
        if (gpuTime >= std::chrono::nanoseconds(0)) {
            last.completeGpu(gpuTime);
            mGpuTimeSum += last.getGpuTime();
            ++mGpuSampleCount;
        }
        return gpuMissedDeadline && markLastFrameMissed();
    }

    // Marks the newest sample as missed if it is on time. Does nothing when the
    // miss window is empty after clear() or resetForNewDeadline().
    bool markLastFrameMissed() {
        if (mMissWindowStart >= mFrames.size() || mFrames.back().second.frameMiss()) {
            return false;
        }
        mFrames.back().second.markMiss();
        ++mMissedFrameCount;
        return true;
    }

    // Clears deadline-miss flags whose work duration fits `budget` under
    // `pipeline`, while retaining sample timestamps, cost history, and
    // unresolved misses.
    void clearMissesFittingBudget(std::chrono::nanoseconds budget, PipelineMode pipeline) {
        for (auto it = mFrames.begin() + static_cast<std::ptrdiff_t>(mMissWindowStart);
             it != mFrames.end(); ++it) {
            if (it->second.frameMiss() && it->second.getTime(pipeline) <= budget) {
                it->second.clearMiss();
                --mMissedFrameCount;
            }
        }
    }

    // Invalidates deadline-miss tracking for a new pacing deadline, which
    // restarts the 2 s ladder cooldown, while keeping the rolling frame-cost
    // estimate.
    void resetForNewDeadline() {
        mMissWindowStart = mFrames.size();
        mMissedFrameCount = 0;
    }

    // Resets deadline-miss history, restarting the ladder cooldown, and
    // frame-cost history.
    void clear() {
        mFrames.clear();
        mMissWindowStart = 0;
        mCpuTimeSum = std::chrono::nanoseconds(0);
        mGpuTimeSum = std::chrono::nanoseconds(0);
        mGpuSampleCount = 0;
        mMissedFrameCount = 0;
    }

private:
    static constexpr std::chrono::nanoseconds FRAME_DURATION_SAMPLE_SECONDS =
            std::chrono::seconds(2);

    [[nodiscard]] bool hasEnoughCostSamples() const {
        return !mFrames.empty() &&
                (mFrames.back().first - mFrames.front().first > FRAME_DURATION_SAMPLE_SECONDS);
    }

    [[nodiscard]] bool hasEnoughMissSamples() const {
        return mMissWindowStart < mFrames.size() &&
                (mFrames.back().first - mFrames[mMissWindowStart].first >
                 FRAME_DURATION_SAMPLE_SECONDS);
    }

    std::deque<std::pair<TimePoint, FrameDuration>> mFrames;
    size_t mMissWindowStart = 0;
    std::chrono::nanoseconds mCpuTimeSum = std::chrono::nanoseconds(0);
    std::chrono::nanoseconds mGpuTimeSum = std::chrono::nanoseconds(0);
    size_t mGpuSampleCount = 0;
    int mMissedFrameCount = 0;
};

} // namespace swappy
