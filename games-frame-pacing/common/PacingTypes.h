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

// Shared leaf vocabulary for Swappy's pacing boundary, tracing, and display
// refresh-period helpers. Kept free of platform headers and Classic-specific
// pacing internals (FrameDurations, SwapIntervalLadder, DisplayRateController)
// so PacingImplementation and RefreshPeriodSet remain decoupled from any
// particular pacing strategy.

namespace swappy {

// At namespace scope rather than nested in SwappyCommon, because both pacing
// interfaces and SwappyTrace reference it.
enum class PipelineMode { Off, On };

// Added when comparing a duration against a refresh-period multiple, to absorb
// the sub-microsecond error in a measured period. Distinct from FRAME_MARGIN:
// this one is about arithmetic noise, FRAME_MARGIN is a safety budget.
inline constexpr std::chrono::nanoseconds DURATION_ROUNDING_MARGIN = std::chrono::microseconds(1);

// Default auto-swap ceiling (20 fps), used until the app sets a max auto swap
// interval.
inline constexpr std::chrono::nanoseconds DEFAULT_AUTO_SWAP_INTERVAL_THRESHOLD =
        std::chrono::milliseconds(50);

// Raw per-frame timing measurement produced by SwappyCommon::waitForNextFrame()
// and delivered to PacingImplementation::onFrameCompleted().
struct FrameSample {
    std::chrono::steady_clock::time_point timestamp{};
    std::chrono::nanoseconds cpuTime{0};
    // In PipelineMode::On, GPU duration of the previous frame (-1 ns when
    // still in flight); in PipelineMode::Off, GPU duration of this frame.
    std::chrono::nanoseconds gpuTime{-1};
    PipelineMode pipelineMode = PipelineMode::On;
    bool frameMissed = false;
    bool previousFrameMissed = false;
};

} // namespace swappy
