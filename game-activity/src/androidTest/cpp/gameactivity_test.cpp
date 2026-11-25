/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include <android/log.h>
#include <android/native_window.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>

#include "game-activity/native_app_glue/android_native_app_glue.h"

#ifdef AGDK_COVERAGE
#include "gcov_flush.h"
#endif

namespace {

// Short idle poll timeout (ms) so the native loop stays responsive without spinning at 0 ms.
constexpr int kLooperIdlePollTimeoutMs = 2;

// Slice duration (ms) during a simulated heavy frame stall between window checks and abort checks.
constexpr int kStallTickIntervalMs = 10;

// Small deterministic state payload allocated on APP_CMD_SAVE_STATE to exercise savedState
// ownership and cleanup across both normal and timed-out lifecycle transitions.
constexpr size_t kSavedStateTestPayloadBytes = 64;
constexpr int kSavedStateFillByte = 0x5A;

// Microseconds per millisecond for usleep conversion.
constexpr useconds_t kUsPerMs = 1000;

// Safety upper bound (ms) for a test-controlled destroy gate so a failed test never hangs the
// native thread. Leaves headroom for a queued generation to launch and destroy while generation 1
// runs android_main.
constexpr int kDestroyGateSafetyTimeoutMs = 15000;

// Number of event streams that a test can tell apart in the drained motion events. A test gives
// each event of stream n a Y coordinate of n.
constexpr int kMotionStreamCount = 2;

// X coordinate that is reported for a stream when no event of the stream was drained.
constexpr float kNoMotionSample = -1.0f;

// Pattern of the events that TestGameActivity.dispatchMovesWithHistoryOnUiThread sends. Event i
// has kMotionHistorySize historical samples and one current sample. Sample k has
// x = i * kMotionHistorySequenceStride + k, y = x + kMotionHistoryYOffset and
// event time kMotionHistoryBaseTimeMs + i * kMotionHistorySequenceStride + k.
constexpr int kMotionHistorySize = 2;
constexpr int64_t kMotionHistorySequenceStride = 4;
constexpr float kMotionHistoryYOffset = 0.5f;
constexpr int64_t kMotionHistoryBaseTimeMs = 1000000;
constexpr int64_t kNanosPerMs = 1000000;

// Uncoalesced custom command byte written to test non-blocking pipe saturation. Avoids -1
// (no-command sentinel) and all library APP_CMD_* values.
constexpr int8_t kTestPipeSaturationCmd = -2;

// Check cadence (in writes) for g_abort_stall_requested during pipe saturation so a blocking-pipe
// regression exits promptly once the watchdog aborts the stall.
constexpr int kPipeSaturationAbortCheckInterval = 1024;

// Return codes for nativeWriteCustomCommandsUntilPipeFull when the write loop does not hit EAGAIN.
constexpr jint kPipeSaturationNoActiveStall = -2;
constexpr jint kPipeSaturationCapOrAborted = -1;

std::atomic<int32_t> g_on_pause_sleep_duration_ms{0};
std::atomic<int> last_trim_memory_level{-1};
std::atomic<int> last_key_code{-1};
std::atomic<bool> reject_back_key{false};

bool key_event_filter(const GameActivityKeyEvent* event) {
    return !(reject_back_key && event->keyCode == AKEYCODE_BACK);
}

std::mutex g_state_mutex;
std::condition_variable g_state_cv;
struct android_app* g_current_app = nullptr;
int32_t g_current_app_generation = 0;
bool g_has_window = false;
bool g_is_resumed = false;
bool g_native_main_exited = true;

std::atomic<int32_t> g_active_android_main_count{0};
std::atomic<int32_t> g_max_concurrent_android_main{0};
std::atomic<int32_t> g_android_main_generations_entered{0};

int32_t g_pending_stall_duration_ms = 0;
bool g_stall_started = false;
bool g_stall_finished = false;
bool g_post_stall_commands_drained = false;
bool g_abort_stall = false;
// Atomic mirror of g_abort_stall updated in resetNativeTestState, startNativeLoopStall,
// abortNativeStall, and android_main so lock-free loops can observe stall cancellation.
std::atomic<bool> g_abort_stall_requested{false};
std::atomic<int32_t> g_window_queries_during_stall{0};
std::atomic<int64_t> g_drained_motion_events{0};
// Total key events drained by the native thread since the last startNativeLoopStall or
// resetNativeTestState.
std::atomic<int64_t> g_drained_key_events{0};
// Key code of the first key event drained since the last startNativeLoopStall or
// resetNativeTestState, or -1.
std::atomic<int> g_first_drained_key_code{-1};

// What drain_input_buffers found in the motion events that it drained since the last
// startNativeLoopStall or resetNativeTestState. Guarded by g_state_mutex.
struct DrainedMotionReport {
    // X coordinate of the newest drained event of each stream.
    float newest_x_by_stream[kMotionStreamCount] = {kNoMotionSample, kNoMotionSample};
    // Events with history that matches, or does not match, the kMotionHistory pattern.
    int64_t history_matching = 0;
    int64_t history_mismatching = 0;
    // Sequence numbers of the oldest and the newest event with matching history, or -1.
    int64_t history_first_sequence = -1;
    int64_t history_last_sequence = -1;
};
DrainedMotionReport g_drained_motion_report;

// Window commands that handle_cmd received since the last startNativeLoopStall or
// resetNativeTestState. Guarded by g_state_mutex.
struct WindowCommandCounts {
    int32_t init = 0;
    int32_t term = 0;
    int32_t resized = 0;
    int32_t redraw_needed = 0;
    // APP_CMD_INIT_WINDOW, APP_CMD_WINDOW_RESIZED and APP_CMD_WINDOW_REDRAW_NEEDED commands that
    // arrived while app->window was NULL.
    int32_t with_null_window = 0;
    // APP_CMD_WINDOW_RESIZED and APP_CMD_WINDOW_REDRAW_NEEDED commands that arrived after the
    // latest APP_CMD_INIT_WINDOW.
    int32_t resized_since_init = 0;
    int32_t redraw_needed_since_init = 0;
};
WindowCommandCounts g_window_command_counts;

JavaVM* g_vm = nullptr;
jclass g_test_activity_class = nullptr;
jmethodID g_run_sync_ui_work_method = nullptr;
std::atomic<bool> g_destroy_posts_sync_ui_work{false};
std::atomic<int32_t> g_destroy_ui_latch_timeout_ms{0};
std::atomic<bool> g_destroy_ui_work_completed{false};

// Set by a test to make android_main return before APP_CMD_DESTROY.
std::atomic<bool> g_main_return_requested{false};
std::atomic<bool> g_main_returned_with_window{false};

// One-shot destroy gate and post-timeout GameTextInput probe state. Guarded by g_state_mutex.
bool g_destroy_gate_enabled = false;
bool g_destroy_gate_entered = false;
bool g_destroy_gate_released = false;
bool g_destroy_probe_text_input = false;
std::string g_destroy_expected_text;
std::atomic<bool> g_destroy_text_input_probe_ok{false};

bool probe_game_text_input(GameActivity* activity, const char* expected_text) {
    if (activity == nullptr) {
        return false;
    }
    GameTextInput* text_input = GameActivity_getTextInput(activity);
    if (text_input == nullptr) {
        return false;
    }
    ARect insets = {-1, -1, -1, -1};
    GameTextInput_getImeInsets(text_input, &insets);

    struct ProbeContext {
        const char* expected;
        bool invoked;
        bool valid_text;
    } ctx{expected_text, false, false};

    GameActivity_getTextInputState(
            activity,
            [](void* context, const GameTextInputState* state) {
                auto* probe = static_cast<ProbeContext*>(context);
                probe->invoked = true;
                if (state == nullptr || state->text_UTF8 == nullptr) {
                    return;
                }
                if (probe->expected == nullptr) {
                    probe->valid_text = true;
                    return;
                }
                const size_t expected_len = strlen(probe->expected);
                probe->valid_text = (state->text_length >= 0 &&
                                     static_cast<size_t>(state->text_length) == expected_len &&
                                     memcmp(state->text_UTF8, probe->expected, expected_len) == 0 &&
                                     state->text_UTF8[expected_len] == '\0');
            },
            &ctx);
    return ctx.invoked && ctx.valid_text;
}

void invoke_sync_ui_work_on_destroy() {
    if (g_vm == nullptr) {
        return;
    }
    JNIEnv* env = nullptr;
    bool attached_here = false;
    const jint env_status = g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (env_status == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
            attached_here = true;
        }
    }
    if (env != nullptr && g_test_activity_class != nullptr &&
        g_run_sync_ui_work_method != nullptr) {
        const jboolean completed =
                env->CallStaticBooleanMethod(g_test_activity_class, g_run_sync_ui_work_method,
                                             static_cast<jint>(
                                                     g_destroy_ui_latch_timeout_ms.load()));
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        g_destroy_ui_work_completed.store(completed == JNI_TRUE);
    }
    if (attached_here) {
        g_vm->DetachCurrentThread();
    }
}

// Updates g_window_command_counts under g_state_mutex for window commands
// (INIT_WINDOW, TERM_WINDOW, WINDOW_RESIZED, and WINDOW_REDRAW_NEEDED). Counts
// non-TERM_WINDOW deliveries where app->window is null. Resets the since-init
// counters on each INIT_WINDOW. All counters reset in resetNativeTestState and
// startNativeLoopStall.
void record_window_command(const struct android_app* app, int32_t cmd) {
    if (cmd != APP_CMD_INIT_WINDOW && cmd != APP_CMD_TERM_WINDOW && cmd != APP_CMD_WINDOW_RESIZED &&
        cmd != APP_CMD_WINDOW_REDRAW_NEEDED) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    WindowCommandCounts& counts = g_window_command_counts;
    switch (cmd) {
        case APP_CMD_INIT_WINDOW:
            ++counts.init;
            counts.resized_since_init = 0;
            counts.redraw_needed_since_init = 0;
            break;
        case APP_CMD_TERM_WINDOW:
            ++counts.term;
            return;
        case APP_CMD_WINDOW_RESIZED:
            ++counts.resized;
            ++counts.resized_since_init;
            break;
        case APP_CMD_WINDOW_REDRAW_NEEDED:
            ++counts.redraw_needed;
            ++counts.redraw_needed_since_init;
            break;
        default:
            return;
    }
    if (app->window == nullptr) {
        ++counts.with_null_window;
    }
}

void handle_cmd(struct android_app* app, int32_t cmd) {
    record_window_command(app, cmd);
    switch (cmd) {
        case APP_CMD_INIT_WINDOW: {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            if (g_current_app == app) {
                g_has_window = (app->window != nullptr);
                g_state_cv.notify_all();
            }
            break;
        }
        case APP_CMD_TERM_WINDOW: {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            if (g_current_app == app) {
                g_has_window = false;
                g_state_cv.notify_all();
            }
            break;
        }
        case APP_CMD_RESUME: {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            if (g_current_app == app) {
                g_is_resumed = true;
                g_state_cv.notify_all();
            }
            break;
        }
        case APP_CMD_PAUSE: {
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                if (g_current_app == app) {
                    g_is_resumed = false;
                    g_state_cv.notify_all();
                }
            }
            const int32_t pause_sleep_ms = g_on_pause_sleep_duration_ms.load();
            if (pause_sleep_ms > 0) {
                usleep(static_cast<useconds_t>(pause_sleep_ms) * kUsPerMs);
            }
            break;
        }
        case APP_CMD_STOP: {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            if (g_current_app == app) {
                g_is_resumed = false;
                g_state_cv.notify_all();
            }
            break;
        }
        case APP_CMD_SAVE_STATE: {
            void* payload = malloc(kSavedStateTestPayloadBytes);
            if (payload != nullptr) {
                memset(payload, kSavedStateFillByte, kSavedStateTestPayloadBytes);
                app->savedState = payload;
                app->savedStateSize = kSavedStateTestPayloadBytes;
            }
            break;
        }
        case APP_CMD_DESTROY: {
            if (g_destroy_posts_sync_ui_work.exchange(false)) {
                invoke_sync_ui_work_on_destroy();
            }
            bool should_probe = false;
            std::string expected_text;
            {
                std::unique_lock<std::mutex> lock(g_state_mutex);
                if (g_destroy_gate_enabled) {
                    g_destroy_gate_enabled = false;
                    g_destroy_gate_entered = true;
                    g_state_cv.notify_all();
                    g_state_cv.wait_for(lock,
                                        std::chrono::milliseconds(kDestroyGateSafetyTimeoutMs),
                                        [] { return g_destroy_gate_released; });
                    should_probe = g_destroy_probe_text_input;
                    g_destroy_probe_text_input = false;
                    expected_text = g_destroy_expected_text;
                }
            }
            if (should_probe) {
                g_destroy_text_input_probe_ok.store(
                        probe_game_text_input(app->activity, expected_text.c_str()));
            }
            break;
        }
        default:
            break;
    }
    if (cmd == APP_CMD_LOW_MEMORY) {
        last_trim_memory_level = app->trimMemoryLevel;
    }
#ifdef AGDK_COVERAGE
    if (cmd == APP_CMD_PAUSE || cmd == APP_CMD_STOP || cmd == APP_CMD_DESTROY) {
        agdk::testing::FlushGcovCounters();
    }
#endif
}

// Runs a pending stall requested by TestGameActivity.startNativeLoopStall for
// app. Signals g_stall_started and probes ANativeWindow width and height every
// kStallTickIntervalMs until the deadline, abortNativeStall, or
// app->destroyRequested. Counts positive-dimension probes in
// g_window_queries_during_stall, then signals g_stall_finished. Returns true if
// a stall ran so android_main drains queued commands next, or false if no stall
// was pending for app.
bool run_pending_game_loop_stall(struct android_app* app) {
    int32_t stall_ms = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_pending_stall_duration_ms <= 0 || g_current_app != app) {
            return false;
        }
        stall_ms = g_pending_stall_duration_ms;
        g_pending_stall_duration_ms = 0;
        g_stall_started = true;
        g_state_cv.notify_all();
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(stall_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        // app->window is mutated only on the native thread, so inspect it directly during the
        // stall to catch any premature ANativeWindow_release UAF without touching internal locks.
        ANativeWindow* window = app->window;
        if (window != nullptr) {
            volatile int32_t width = ANativeWindow_getWidth(window);
            volatile int32_t height = ANativeWindow_getHeight(window);
            if (width > 0 && height > 0) {
                g_window_queries_during_stall.fetch_add(1);
            }
        }

        std::unique_lock<std::mutex> lock(g_state_mutex);
        if (g_abort_stall || app->destroyRequested != 0) {
            break;
        }
        g_state_cv.wait_for(lock, std::chrono::milliseconds(kStallTickIntervalMs),
                            [app] { return g_abort_stall || app->destroyRequested != 0; });
        if (g_abort_stall || app->destroyRequested != 0) {
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_stall_finished = true;
        g_state_cv.notify_all();
    }
    return true;
}

// Returns true if the history of the event matches the kMotionHistory pattern, and stores the
// sequence number of the event.
bool history_matches_pattern(const GameActivityMotionEvent& event, int64_t* sequence) {
    if (GameActivityMotionEvent_getHistorySize(&event) != kMotionHistorySize ||
        event.pointerCount != 1) {
        return false;
    }
    const float current_x = GameActivityPointerAxes_getX(&event.pointers[0]);
    const int64_t first_sample = static_cast<int64_t>(current_x) - kMotionHistorySize;
    if (first_sample < 0 || first_sample % kMotionHistorySequenceStride != 0 ||
        GameActivityPointerAxes_getY(&event.pointers[0]) != current_x + kMotionHistoryYOffset) {
        return false;
    }
    for (int h = 0; h < kMotionHistorySize; ++h) {
        const float expected_x = static_cast<float>(first_sample + h);
        const int64_t expected_time_ms = kMotionHistoryBaseTimeMs + first_sample + h;
        if (GameActivityMotionEvent_getHistoricalX(&event, 0, h) != expected_x ||
            GameActivityMotionEvent_getHistoricalY(&event, 0, h) !=
                    expected_x + kMotionHistoryYOffset ||
            event.historicalEventTimesMillis[h] != expected_time_ms ||
            event.historicalEventTimesNanos[h] != expected_time_ms * kNanosPerMs) {
            return false;
        }
    }
    *sequence = first_sample / kMotionHistorySequenceStride;
    return true;
}

// Updates g_drained_motion_report under g_state_mutex from drained motion
// events. Validates history-bearing events against the kMotionHistory pattern
// and records the first and last matching sequence numbers. For non-history
// events where Y matches a stream index, records the newest X coordinate.
// Counters reset in resetNativeTestState and startNativeLoopStall.
void inspect_drained_motion_events(const struct android_input_buffer* input_buffer) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    DrainedMotionReport& report = g_drained_motion_report;
    for (uint64_t i = 0; i < input_buffer->motionEventsCount; ++i) {
        const GameActivityMotionEvent& event = input_buffer->motionEvents[i];
        if (GameActivityMotionEvent_getHistorySize(&event) > 0) {
            int64_t sequence = -1;
            if (history_matches_pattern(event, &sequence)) {
                if (report.history_matching++ == 0) {
                    report.history_first_sequence = sequence;
                }
                report.history_last_sequence = sequence;
            } else {
                ++report.history_mismatching;
            }
        } else if (event.pointerCount > 0) {
            const float stream = GameActivityPointerAxes_getY(&event.pointers[0]);
            for (int n = 0; n < kMotionStreamCount; ++n) {
                if (stream == static_cast<float>(n)) {
                    report.newest_x_by_stream[n] = GameActivityPointerAxes_getX(&event.pointers[0]);
                }
            }
        }
    }
}

void drain_input_buffers(struct android_app* app) {
    struct android_input_buffer* input_buffer = android_app_swap_input_buffers(app);
    if (input_buffer != nullptr) {
        for (uint64_t i = 0; i < input_buffer->keyEventsCount; ++i) {
            const int key_code = input_buffer->keyEvents[i].keyCode;
            int expected = -1;
            g_first_drained_key_code.compare_exchange_strong(expected, key_code);
            last_key_code = key_code;
        }
        inspect_drained_motion_events(input_buffer);
        g_drained_motion_events.fetch_add(static_cast<int64_t>(input_buffer->motionEventsCount));
        g_drained_key_events.fetch_add(static_cast<int64_t>(input_buffer->keyEventsCount));
        android_app_clear_motion_events(input_buffer);
        android_app_clear_key_events(input_buffer);
    }
}

void mark_native_main_exited(struct android_app* app) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_current_app == app) {
        g_current_app = nullptr;
        g_has_window = false;
        g_is_resumed = false;
        g_post_stall_commands_drained = true;
        g_state_cv.notify_all();
    }
}

// Scoped guard that tracks android_main generations and concurrency. On
// construction, increments g_android_main_generations_entered (storing the
// 1-based value in generation), increments g_active_android_main_count, and
// updates the g_max_concurrent_android_main peak. On destruction, decrements
// the active count, marks g_native_main_exited when it reaches 0, and notifies
// g_state_cv.
struct ActiveAndroidMainGuard {
    int32_t generation;

    ActiveAndroidMainGuard() {
        generation = g_android_main_generations_entered.fetch_add(1) + 1;
        const int32_t active = g_active_android_main_count.fetch_add(1) + 1;
        int32_t observed = g_max_concurrent_android_main.load();
        while (active > observed &&
               !g_max_concurrent_android_main.compare_exchange_weak(observed, active)) {
        }
    }

    ~ActiveAndroidMainGuard() {
        const int32_t remaining = g_active_android_main_count.fetch_sub(1) - 1;
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (remaining == 0) {
            g_native_main_exited = true;
        }
        g_state_cv.notify_all();
    }
};

} // namespace

extern "C" {

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_setOnPauseSleepDurationMs(
        JNIEnv* /*env*/, jclass /*clazz*/, jint durationMs) {
    g_on_pause_sleep_duration_ms.store(durationMs);
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_resetNativeTestState(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    g_on_pause_sleep_duration_ms.store(0);
    last_trim_memory_level.store(-1);
    last_key_code.store(-1);
    reject_back_key.store(false);
    g_destroy_posts_sync_ui_work.store(false);
    g_destroy_ui_latch_timeout_ms.store(0);
    g_destroy_ui_work_completed.store(false);
    g_main_return_requested.store(false);
    g_main_returned_with_window.store(false);
    g_destroy_text_input_probe_ok.store(false);
    g_window_queries_during_stall.store(0);
    g_max_concurrent_android_main.store(0);
    g_android_main_generations_entered.store(0);
    g_drained_motion_events.store(0);
    g_drained_key_events.store(0);
    g_first_drained_key_code.store(-1);

    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_current_app_generation = 0;
    g_destroy_gate_enabled = false;
    g_destroy_gate_entered = false;
    g_destroy_gate_released = true;
    g_destroy_probe_text_input = false;
    g_destroy_expected_text.clear();
    g_window_command_counts = WindowCommandCounts();
    g_drained_motion_report = DrainedMotionReport();
    g_pending_stall_duration_ms = 0;
    g_abort_stall = true;
    g_abort_stall_requested.store(true);
    g_state_cv.notify_all();
}

JNIEXPORT jboolean JNICALL Java_com_google_androidgamesdk_TestGameActivity_waitForNativeWindowReady(
        JNIEnv* /*env*/, jclass /*clazz*/, jint timeoutMs) {
    std::unique_lock<std::mutex> lock(g_state_mutex);
    return g_state_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                               [] {
                                   return g_current_app != nullptr && g_has_window && g_is_resumed;
                               })
            ? JNI_TRUE
            : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_waitForNativeGenerationWindowReady(
        JNIEnv* /*env*/, jclass /*clazz*/, jint minGeneration, jint timeoutMs) {
    std::unique_lock<std::mutex> lock(g_state_mutex);
    return g_state_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                               [minGeneration] {
                                   return g_current_app != nullptr &&
                                           g_current_app_generation >= minGeneration &&
                                           g_has_window && g_is_resumed;
                               })
            ? JNI_TRUE
            : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_hasNativeWindow(JNIEnv* /*env*/, jclass /*clazz*/) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_has_window ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_google_androidgamesdk_TestGameActivity_startNativeLoopStall(
        JNIEnv* /*env*/, jclass /*clazz*/, jint durationMs, jint startTimeoutMs) {
    std::unique_lock<std::mutex> lock(g_state_mutex);
    if (g_current_app == nullptr) {
        return JNI_FALSE;
    }
    g_abort_stall = false;
    g_abort_stall_requested.store(false);
    g_stall_started = false;
    g_stall_finished = false;
    g_post_stall_commands_drained = false;
    g_window_queries_during_stall.store(0);
    g_drained_motion_events.store(0);
    g_drained_key_events.store(0);
    g_first_drained_key_code.store(-1);
    last_key_code.store(-1);
    g_window_command_counts = WindowCommandCounts();
    g_drained_motion_report = DrainedMotionReport();
    g_pending_stall_duration_ms = durationMs;
    if (g_current_app->looper != nullptr) {
        ALooper_wake(g_current_app->looper);
    }
    const bool started = g_state_cv.wait_for(lock, std::chrono::milliseconds(startTimeoutMs),
                                             [] { return g_stall_started; });
    return started ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_abortNativeStall(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_pending_stall_duration_ms = 0;
    g_abort_stall = true;
    g_abort_stall_requested.store(true);
    g_state_cv.notify_all();
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_waitForNativeStallCompletion(JNIEnv* /*env*/,
                                                                             jclass /*clazz*/,
                                                                             jint timeoutMs) {
    std::unique_lock<std::mutex> lock(g_state_mutex);
    const bool completed = g_state_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [] {
        return g_stall_finished && g_post_stall_commands_drained;
    });
    return completed ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_com_google_androidgamesdk_TestGameActivity_getWindowQueriesDuringStall(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(g_window_queries_during_stall.load());
}

// The order of the values matches the constructor of TestGameActivity.WindowCommandCounts.
JNIEXPORT jintArray JNICALL
Java_com_google_androidgamesdk_TestGameActivity_nativeGetWindowCommandCounts(JNIEnv* env,
                                                                             jclass /*clazz*/) {
    WindowCommandCounts counts;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        counts = g_window_command_counts;
    }
    const jint values[] = {
            counts.init,
            counts.term,
            counts.resized,
            counts.redraw_needed,
            counts.with_null_window,
            counts.resized_since_init,
            counts.redraw_needed_since_init,
    };
    const jsize count = sizeof(values) / sizeof(values[0]);
    jintArray result = env->NewIntArray(count);
    env->SetIntArrayRegion(result, 0, count, values);
    return result;
}

JNIEXPORT jlong JNICALL Java_com_google_androidgamesdk_TestGameActivity_getDrainedMotionEventCount(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jlong>(g_drained_motion_events.load());
}

// Returns the number of key events drained since the last startNativeLoopStall or
// resetNativeTestState.
JNIEXPORT jlong JNICALL Java_com_google_androidgamesdk_TestGameActivity_getDrainedKeyEventCount(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jlong>(g_drained_key_events.load());
}

// Returns the first key code drained since the last startNativeLoopStall or resetNativeTestState,
// or -1.
JNIEXPORT jint JNICALL Java_com_google_androidgamesdk_TestGameActivity_getFirstDrainedKeyCode(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(g_first_drained_key_code.load());
}

// Writes uncoalesced kTestPipeSaturationCmd bytes to msgwrite via android_app_write_cmd until it
// returns false or maxWrites completes. Call on the UI thread while RESUMED and stalled so
// android_app stays alive after releasing g_state_mutex. Polls g_abort_stall_requested every
// kPipeSaturationAbortCheckInterval writes. Returns the count written before false, -1 if maxWrites
// or stall abort stops the loop, or -2 if no stall is active.
JNIEXPORT jint JNICALL
Java_com_google_androidgamesdk_TestGameActivity_nativeWriteCustomCommandsUntilPipeFull(
        JNIEnv* /*env*/, jclass /*clazz*/, jint maxWrites) {
    struct android_app* app = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_current_app == nullptr || !g_stall_started || g_stall_finished) {
            return kPipeSaturationNoActiveStall;
        }
        app = g_current_app;
    }
    for (jint written = 0; written < maxWrites; ++written) {
        if ((written % kPipeSaturationAbortCheckInterval) == 0 &&
            g_abort_stall_requested.load(std::memory_order_acquire)) {
            return kPipeSaturationCapOrAborted;
        }
        if (!android_app_write_cmd(app, kTestPipeSaturationCmd)) {
            return written;
        }
    }
    return kPipeSaturationCapOrAborted;
}

JNIEXPORT jfloat JNICALL Java_com_google_androidgamesdk_TestGameActivity_getNewestDrainedMotionX(
        JNIEnv* /*env*/, jclass /*clazz*/, jint stream) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (stream < 0 || stream >= kMotionStreamCount) {
        return kNoMotionSample;
    }
    return g_drained_motion_report.newest_x_by_stream[stream];
}

// The order of the values matches the constructor of TestGameActivity.MotionHistoryReport.
JNIEXPORT jlongArray JNICALL
Java_com_google_androidgamesdk_TestGameActivity_nativeGetMotionHistoryReport(JNIEnv* env,
                                                                             jclass /*clazz*/) {
    DrainedMotionReport report;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        report = g_drained_motion_report;
    }
    const jlong values[] = {
            report.history_matching,
            report.history_mismatching,
            report.history_first_sequence,
            report.history_last_sequence,
    };
    const jsize count = sizeof(values) / sizeof(values[0]);
    jlongArray result = env->NewLongArray(count);
    env->SetLongArrayRegion(result, 0, count, values);
    return result;
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_configureDestroySyncUiWork(
        JNIEnv* env, jclass clazz, jboolean enabled, jint latchTimeoutMs) {
    if (g_vm == nullptr) {
        env->GetJavaVM(&g_vm);
    }
    if (g_test_activity_class == nullptr) {
        g_test_activity_class = static_cast<jclass>(env->NewGlobalRef(clazz));
    }
    if (g_run_sync_ui_work_method == nullptr && g_test_activity_class != nullptr) {
        g_run_sync_ui_work_method =
                env->GetStaticMethodID(g_test_activity_class, "runSyncUiWorkFromNativeDestroy",
                                       "(I)Z");
    }
    g_destroy_ui_work_completed.store(false);
    g_destroy_ui_latch_timeout_ms.store(latchTimeoutMs);
    g_destroy_posts_sync_ui_work.store(enabled == JNI_TRUE);
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_didNativeDestroyUiWorkComplete(JNIEnv* /*env*/,
                                                                               jclass /*clazz*/) {
    return g_destroy_ui_work_completed.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_google_androidgamesdk_TestGameActivity_waitForNativeMainExit(
        JNIEnv* /*env*/, jclass /*clazz*/, jint timeoutMs) {
    std::unique_lock<std::mutex> lock(g_state_mutex);
    const bool exited = g_state_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [] {
        return g_active_android_main_count.load() == 0 && g_native_main_exited;
    });
    return exited ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_requestNativeMainReturn(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    g_main_return_requested.store(true);
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_didNativeMainReturnWithWindow(JNIEnv* /*env*/,
                                                                              jclass /*clazz*/) {
    return g_main_returned_with_window.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_probeActiveGameTextInputState(
        JNIEnv* env, jclass /*clazz*/, jstring expectedText) {
    std::string expected;
    const char* expected_cstr = nullptr;
    if (expectedText != nullptr) {
        const char* chars = env->GetStringUTFChars(expectedText, nullptr);
        if (chars != nullptr) {
            expected.assign(chars);
            env->ReleaseStringUTFChars(expectedText, chars);
            expected_cstr = expected.c_str();
        }
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_current_app == nullptr || g_current_app->activity == nullptr) {
        return JNI_FALSE;
    }
    return probe_game_text_input(g_current_app->activity, expected_cstr) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_google_androidgamesdk_TestGameActivity_configureDestroyTextInputProbe(
        JNIEnv* env, jclass /*clazz*/, jboolean enabled, jstring expectedText) {
    std::string expected;
    if (expectedText != nullptr) {
        const char* chars = env->GetStringUTFChars(expectedText, nullptr);
        if (chars != nullptr) {
            expected.assign(chars);
            env->ReleaseStringUTFChars(expectedText, chars);
        }
    }
    g_destroy_text_input_probe_ok.store(false);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_destroy_gate_enabled = (enabled == JNI_TRUE);
    g_destroy_gate_entered = false;
    g_destroy_gate_released = (enabled != JNI_TRUE);
    g_destroy_probe_text_input = (enabled == JNI_TRUE);
    g_destroy_expected_text = std::move(expected);
    g_state_cv.notify_all();
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_waitForNativeDestroyGateEntered(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/,
                                                                                jint timeoutMs) {
    std::unique_lock<std::mutex> lock(g_state_mutex);
    return g_state_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                               [] { return g_destroy_gate_entered; })
            ? JNI_TRUE
            : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_releaseNativeDestroyGate(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_destroy_gate_released = true;
    g_state_cv.notify_all();
}

JNIEXPORT jboolean JNICALL
Java_com_google_androidgamesdk_TestGameActivity_didDestroyTextInputProbeSucceed(JNIEnv* /*env*/,
                                                                                jclass /*clazz*/) {
    return g_destroy_text_input_probe_ok.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_configureDestroyGate(
        JNIEnv* /*env*/, jclass /*clazz*/, jboolean enabled) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_destroy_gate_enabled = (enabled == JNI_TRUE);
    g_destroy_gate_entered = false;
    g_destroy_gate_released = (enabled != JNI_TRUE);
    g_destroy_probe_text_input = false;
    g_destroy_expected_text.clear();
    g_state_cv.notify_all();
}

JNIEXPORT jint JNICALL
Java_com_google_androidgamesdk_TestGameActivity_getAndroidMainGenerationsEntered(JNIEnv* /*env*/,
                                                                                 jclass /*clazz*/) {
    return static_cast<jint>(g_android_main_generations_entered.load());
}

JNIEXPORT jint JNICALL Java_com_google_androidgamesdk_TestGameActivity_getMaxConcurrentAndroidMain(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(g_max_concurrent_android_main.load());
}

JNIEXPORT jint JNICALL
Java_com_google_androidgamesdk_TestGameActivity_getLastTrimMemoryLevel(JNIEnv* env, jclass clazz) {
    return last_trim_memory_level;
}

JNIEXPORT jintArray JNICALL
Java_com_google_androidgamesdk_TestGameActivity_getTrimMemoryLevels(JNIEnv* env, jclass clazz) {
    const jint levels[] = {
            GAMEACTIVITY_TRIM_MEMORY_RUNNING_MODERATE, GAMEACTIVITY_TRIM_MEMORY_RUNNING_LOW,
            GAMEACTIVITY_TRIM_MEMORY_RUNNING_CRITICAL, GAMEACTIVITY_TRIM_MEMORY_UI_HIDDEN,
            GAMEACTIVITY_TRIM_MEMORY_BACKGROUND,       GAMEACTIVITY_TRIM_MEMORY_MODERATE,
            GAMEACTIVITY_TRIM_MEMORY_COMPLETE,
    };
    const jsize count = sizeof(levels) / sizeof(levels[0]);
    jintArray result = env->NewIntArray(count);
    env->SetIntArrayRegion(result, 0, count, levels);
    return result;
}

JNIEXPORT jint JNICALL
Java_com_google_androidgamesdk_TestGameActivity_getLastKeyCode(JNIEnv* env, jclass clazz) {
    return last_key_code;
}

JNIEXPORT void JNICALL Java_com_google_androidgamesdk_TestGameActivity_setRejectBackKey(
        JNIEnv* env, jclass clazz, jboolean reject) {
    reject_back_key = reject;
}

JNIEXPORT jfloat JNICALL
Java_com_google_androidgamesdk_TestGameActivity_getPinchScaleFactorAxisValue(JNIEnv* env,
                                                                             jclass clazz,
                                                                             jfloat value) {
    GameActivityPointerAxes pointer = {};
    pointer.axisValues[AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR] = value;
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR);
    float result =
            GameActivityPointerAxes_getAxisValue(&pointer,
                                                 AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR);
    GameActivityPointerAxes_disableAxis(AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR);
    return result;
}

void android_main(struct android_app* app) {
    ActiveAndroidMainGuard main_guard;
    app->onAppCmd = handle_cmd;
    android_app_set_key_event_filter(app, key_event_filter);
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_current_app = app;
        g_current_app_generation = main_guard.generation;
        g_has_window = (app->window != nullptr);
        g_is_resumed = (app->activityState == APP_CMD_RESUME);
        g_native_main_exited = false;
        g_abort_stall = false;
        g_abort_stall_requested.store(false);
        g_state_cv.notify_all();
    }

    bool just_finished_stall = false;
    while (true) {
        int events = 0;
        struct android_poll_source* source = nullptr;

        int poll_timeout_ms = kLooperIdlePollTimeoutMs;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            if (g_pending_stall_duration_ms > 0 || just_finished_stall) {
                poll_timeout_ms = 0;
            }
        }

        while (ALooper_pollOnce(poll_timeout_ms, nullptr, &events,
                                reinterpret_cast<void**>(&source)) >= 0) {
            poll_timeout_ms = 0;
            if (source != nullptr) {
                source->process(app, source);
            }
            drain_input_buffers(app);
            if (app->destroyRequested) {
#ifdef AGDK_COVERAGE
                agdk::testing::FlushGcovCounters();
#endif
                mark_native_main_exited(app);
                return;
            }
        }

        drain_input_buffers(app);

        if (just_finished_stall) {
            just_finished_stall = false;
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_post_stall_commands_drained = true;
            g_state_cv.notify_all();
        }

        if (run_pending_game_loop_stall(app)) {
            just_finished_stall = true;
        }

        // A test can make android_main return here without APP_CMD_TERM_WINDOW, so that
        // app->window stays set, as in an application that leaves its main loop early.
        const bool return_requested = g_main_return_requested.exchange(false);
        if (return_requested) {
            g_main_returned_with_window.store(app->window != nullptr);
        }

        if (app->destroyRequested || return_requested) {
#ifdef AGDK_COVERAGE
            agdk::testing::FlushGcovCounters();
#endif
            mark_native_main_exited(app);
            return;
        }
    }
}

} // extern "C"
