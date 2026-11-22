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
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>

#include "FrameDurations.h"
#include "RefreshPeriodSet.h"
#include "SwapIntervalLadder.h"

namespace swappy {

// Longest display refresh period requested from the platform (~30 Hz,
// absorbing 2 * 16,666,667 ns = 33,333,334 ns). Targets slower than 30 Hz
// fold up to their smallest >= 30 Hz integer harmonic so panels do not enter
// coarse sub-30 Hz VSYNC modes.
inline constexpr std::chrono::nanoseconds kMaxVotedRefreshPeriod =
        std::chrono::nanoseconds(33'333'334);

// Folds `period` up to its smallest integer harmonic `period / k` within
// `kMaxVotedRefreshPeriod` (>= 30 Hz), leaving periods <= 33,333,334 ns and
// non-positive periods unchanged.
[[nodiscard]] constexpr std::chrono::nanoseconds promoteDisplayRefreshPeriod(
        std::chrono::nanoseconds period) noexcept {
    if (period <= kMaxVotedRefreshPeriod) {
        return period;
    }
    const int64_t periodNs = period.count();
    const int64_t harmonic = (periodNs - 1) / kMaxVotedRefreshPeriod.count() + 1;
    const int64_t roundedNs = periodNs / harmonic + ((periodNs % harmonic) * 2 >= harmonic ? 1 : 0);
    return std::chrono::nanoseconds(roundedNs);
}

// Converts a positive period to rounded integer millihertz, or returns 0 for
// non-positive periods.
[[nodiscard]] constexpr int64_t periodToMillihertz(std::chrono::nanoseconds period) {
    if (period <= std::chrono::nanoseconds::zero()) {
        return 0;
    }
    constexpr int64_t kMillihertzPerSecondNs = 1'000'000'000'000LL;
    return (kMillihertzPerSecondNs + period.count() / 2) / period.count();
}

// Tracks platform display-rate votes across ANativeWindow_setFrameRate (API 30+)
// and legacy WindowManager preferredDisplayModeId (API 28-29).
class DisplayRateController {
public:
    // A new frameRate vote for a measured frame time must differ from the last
    // vote by more than voteMarginMillihertz(): max(0.1 Hz, 2%). Swappy votes
    // its 2 s rolling-mean frame time on every frame, and frame jitter moves that
    // mean by a few tenths of a hertz, so a fixed 0.1 Hz deadband re-voted
    // several times a second while the game held a steady rate. 2% still lets
    // 1 Hz ARR steps below 50 Hz through (e.g. 32 vs 31 Hz). The 1 ms
    // FRAME_MARGIN in a measured frame time absorbs a 2% slowdown only for
    // frame times up to ~49 ms, so a held vote is also dropped once its period
    // (times the harmonic multiple, for folded sub-30 Hz targets) no longer
    // covers the frame time without FRAME_MARGIN.
    //
    // Votes clamped to minSwapDuration keep the 0.1 Hz margin, which only
    // absorbs 1 ns period rounding. The app floor is an exact target: a TE
    // divisor panel serves a 59 Hz vote at 48 Hz, so recovery must reach the
    // 60 Hz floor exactly.
    static constexpr int64_t kVoteMarginMillihertz = 100;
    static constexpr int64_t kVoteMarginPerMille = 20;

    [[nodiscard]] static constexpr int64_t voteMarginMillihertz(int64_t lastVotedMillihertz) {
        return std::max(kVoteMarginMillihertz, lastVotedMillihertz * kVoteMarginPerMille / 1000);
    }

    struct ModeSelection {
        std::chrono::nanoseconds refreshPeriod{0};
        int modeId = -1;
        bool changed = false;
    };

    [[nodiscard]] bool hasVoted() const {
        return mLastVotedMillihertz > 0 || mLastModeId >= 0;
    }

    void onWindowChanged() {
        mLastVotedMillihertz = 0;
        mLastVotedTarget = std::chrono::nanoseconds(0);
    }

    // Returns a new frameRate (in Hz) to pass to ANativeWindow_setFrameRate when
    // the resolved refresh period moves outside the vote margin of the last vote
    // (see voteMarginMillihertz()). For targets slower than 30 Hz, selects the
    // longest >= 30 Hz refresh period from `supportedPeriods` (including
    // modeId == -1 ARR entries) whose integer multiple achieves the closest valid
    // swap duration, or falls back to `promoteDisplayRefreshPeriod` when
    // `supportedPeriods` is null or has no matching >= 30 Hz entry.
    [[nodiscard]] std::optional<float> voteFrameRateHz(
            std::chrono::nanoseconds targetPeriod, std::chrono::nanoseconds minSwapDuration,
            const RefreshPeriodMap* supportedPeriods = nullptr) {
        const auto clampedTarget = std::max(targetPeriod, minSwapDuration);
        const auto effectivePeriod =
                resolveVotedRefreshPeriod(clampedTarget, minSwapDuration, supportedPeriods);
        const int64_t millihertz = periodToMillihertz(effectivePeriod);
        if (millihertz <= 0) {
            return std::nullopt;
        }
        const bool clampedToFloor = targetPeriod <= minSwapDuration;
        // Folded and map-selected votes are discrete, so a target jittering across
        // a selection boundary (the 30 Hz fold edge, or 41.67 ms between 48 Hz and
        // 40 Hz divisors) would move the vote far beyond the margin on every
        // crossing. Hold the last vote while the target stays within 2% of the one
        // that produced it and the frame time without FRAME_MARGIN still fits it.
        if (!clampedToFloor && mLastVotedMillihertz > 0 &&
            std::abs(clampedTarget.count() - mLastVotedTarget.count()) <=
                    clampedTarget.count() / 1000 * kVoteMarginPerMille &&
            targetPeriod - FRAME_MARGIN <= mLastVotedTarget) {
            return std::nullopt;
        }
        const int64_t margin =
                clampedToFloor ? kVoteMarginMillihertz : voteMarginMillihertz(mLastVotedMillihertz);
        if (mLastVotedMillihertz > 0 && std::abs(millihertz - mLastVotedMillihertz) <= margin) {
            if (clampedToFloor) {
                return std::nullopt;
            }
            // A held vote must also still cover the frame time without FRAME_MARGIN, which
            // the 2% margin stops guaranteeing above ~49 ms. A folded vote covers it across
            // `harmonic` refresh periods. effectivePeriod never exceeds clampedTarget,
            // and int64_t avoids calculateSwapInterval(), whose int result wraps for
            // the harmonics of extreme targets.
            const int64_t harmonic = clampedTarget.count() / effectivePeriod.count() +
                    (clampedTarget.count() % effectivePeriod.count() > REFRESH_RATE_MARGIN.count()
                             ? 1
                             : 0);
            if (mLastVotedMillihertz <=
                periodToMillihertz((targetPeriod - FRAME_MARGIN) / harmonic)) {
                return std::nullopt;
            }
        }
        mLastVotedMillihertz = millihertz;
        mLastVotedTarget = clampedTarget;
        return static_cast<float>(millihertz) / 1000.0f;
    }

    [[nodiscard]] int64_t lastVotedMillihertz() const {
        return mLastVotedMillihertz;
    }

    // Selects the longest physical Display.Mode period (preferring modes >= 30 Hz
    // when available) whose integer multiple accommodates targetPeriod without
    // swapping faster than minSwapDuration.
    [[nodiscard]] ModeSelection selectDisplayMode(const RefreshPeriodMap* supportedPeriods,
                                                  std::chrono::nanoseconds targetPeriod,
                                                  std::chrono::nanoseconds minSwapDuration) {
        ModeSelection result;
        if (supportedPeriods == nullptr) {
            return result;
        }

        auto bestConfig =
                findBestRefreshPeriod(*supportedPeriods, targetPeriod, minSwapDuration,
                                      kMaxVotedRefreshPeriod, PeriodFilter::PhysicalModesOnly);
        if (bestConfig.second < 0) {
            bestConfig = findBestRefreshPeriod(*supportedPeriods, targetPeriod, minSwapDuration,
                                               std::chrono::nanoseconds::max(),
                                               PeriodFilter::PhysicalModesOnly);
        }

        result.refreshPeriod = bestConfig.first;
        result.modeId = bestConfig.second;
        if (bestConfig.second >= 0 && bestConfig.second != mLastModeId) {
            mLastModeId = bestConfig.second;
            result.changed = true;
        }
        return result;
    }

private:
    enum class PeriodFilter {
        AnySupported,
        PhysicalModesOnly,
    };

    [[nodiscard]] static std::chrono::nanoseconds resolveVotedRefreshPeriod(
            std::chrono::nanoseconds clampedTarget, std::chrono::nanoseconds minSwapDuration,
            const RefreshPeriodMap* supportedPeriods) {
        using namespace std::chrono_literals;
        if (clampedTarget <= kMaxVotedRefreshPeriod) {
            return clampedTarget;
        }
        if (supportedPeriods != nullptr) {
            const auto bestConfig =
                    findBestRefreshPeriod(*supportedPeriods, clampedTarget, minSwapDuration,
                                          kMaxVotedRefreshPeriod, PeriodFilter::AnySupported);
            if (bestConfig.first > 0ns) {
                return bestConfig.first;
            }
        }
        return promoteDisplayRefreshPeriod(clampedTarget);
    }

    [[nodiscard]] static std::pair<std::chrono::nanoseconds, int> findBestRefreshPeriod(
            const RefreshPeriodMap& supportedPeriods, std::chrono::nanoseconds targetPeriod,
            std::chrono::nanoseconds minSwapDuration, std::chrono::nanoseconds maxRefreshPeriod,
            PeriodFilter filter) {
        using namespace std::chrono_literals;
        const auto effectiveTarget = std::max(targetPeriod, minSwapDuration);
        std::pair<std::chrono::nanoseconds, int> bestConfig{0ns, -1};
        std::optional<std::chrono::nanoseconds> minCandidateSwapDuration;
        for (const auto& [period, modeId] : supportedPeriods) {
            if ((filter == PeriodFilter::PhysicalModesOnly && modeId < 0) || period <= 0ns ||
                period > maxRefreshPeriod) {
                continue;
            }
            const int64_t maxSafeInterval =
                    (std::chrono::nanoseconds::max() - DURATION_ROUNDING_MARGIN) / period;
            if (effectiveTarget / period >= std::min<int64_t>(INT32_MAX, maxSafeInterval)) {
                continue;
            }
            const int interval = calculateSwapInterval(effectiveTarget, period);
            const auto candidateSwapDuration = period * interval;
            if (!minCandidateSwapDuration.has_value() ||
                candidateSwapDuration <= *minCandidateSwapDuration + DURATION_ROUNDING_MARGIN) {
                minCandidateSwapDuration = minCandidateSwapDuration.has_value()
                        ? std::min(*minCandidateSwapDuration, candidateSwapDuration)
                        : candidateSwapDuration;
                bestConfig = {period, modeId};
            }
        }
        return bestConfig;
    }

    int64_t mLastVotedMillihertz = 0;
    // Clamped target of the last frameRate vote, read only while
    // mLastVotedMillihertz > 0.
    std::chrono::nanoseconds mLastVotedTarget{0};
    int mLastModeId = -1;
};

// Platform refresh-rate voting path and currently reported refresh periods.
struct VotableRefreshPeriods {
    // Non-owning pointer; null until the platform reports refresh periods.
    const RefreshPeriodMap* periods = nullptr;
    // True when ANativeWindow_setFrameRate is active on a bound window; false
    // selects physical Display.Modes via preferredDisplayModeId.
    bool usesSetFrameRate = false;
};

} // namespace swappy
