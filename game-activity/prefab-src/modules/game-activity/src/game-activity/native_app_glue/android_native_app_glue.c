/*
 * Copyright (C) 2021 The Android Open Source Project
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

#include "game-activity/native_app_glue/android_native_app_glue.h"

#include <android/log.h>
#include <assert.h>
#include <errno.h>
#include <jni.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../GameActivity_internal.h"

#define NATIVE_APP_GLUE_MOTION_EVENTS_DEFAULT_BUF_SIZE 16
#define NATIVE_APP_GLUE_KEY_EVENTS_DEFAULT_BUF_SIZE 4

/*
 * Maximum cumulative UI-thread wait across an entire backgrounding transition
 * (onPause, onNativeWindowDestroyed, onSaveInstanceState, and onStop combined).
 *
 * Only actual blocked pthread_cond_timedwait time is charged against this
 * budget so idle paused states (e.g. translucent dialogs, PiP, split-screen)
 * do not starve later surface teardown or state saving, while stalled native
 * threads stay 3,000 ms below Android's 5,000 ms input dispatching ANR limit.
 */
#define NATIVE_APP_GLUE_BACKGROUND_WAIT_BUDGET_MS 2000ULL

/*
 * Maximum UI-thread wait in onDestroy (android_app_free) for the native game
 * thread to handle APP_CMD_DESTROY and exit android_main.
 *
 * 2,000 ms breaks two-thread deadlocks when native teardown synchronously
 * awaits a UI-thread callback while keeping worst-case cumulative blocking
 * across an immediate RESUMED -> DESTROYED transition at <= 4,000 ms (below
 * the 5,000 ms ANR threshold), and allowing slow (> 3,000 ms) APP_CMD_PAUSE
 * callbacks during Activity recreation to log diagnostics before teardown
 * completes.
 */
#define NATIVE_APP_GLUE_DESTROY_WAIT_TIMEOUT_MS 2000ULL

/*
 * Callback duration thresholds for diagnostic slow-callback logging in
 * process_cmd.
 */
#define NATIVE_APP_GLUE_SLOW_CALLBACK_WARN_MS 1000.0
#define NATIVE_APP_GLUE_SLOW_CALLBACK_ERROR_MS 3000.0

#define NATIVE_APP_GLUE_NS_PER_MS 1000000ULL
#define NATIVE_APP_GLUE_NS_PER_SEC 1000000000ULL

#define LOGI(...) ((void)__android_log_print(ANDROID_LOG_INFO, "threaded_app", __VA_ARGS__))
#define LOGE(...) ((void)__android_log_print(ANDROID_LOG_ERROR, "threaded_app", __VA_ARGS__))
#define LOGW(...) ((void)__android_log_print(ANDROID_LOG_WARN, "threaded_app", __VA_ARGS__))
#define LOGW_ONCE(...)                 \
    do {                               \
        static bool alogw_once = true; \
        if (alogw_once) {              \
            alogw_once = false;        \
            LOGW(__VA_ARGS__);         \
        }                              \
    } while (0)

/* For debug builds, always enable the debug traces in this library */
#ifndef NDEBUG
#define LOGV(...) ((void)__android_log_print(ANDROID_LOG_VERBOSE, "threaded_app", __VA_ARGS__))
#else
#define LOGV(...) ((void)0)
#endif

/*
 * Private extension of `struct android_app`. Embedding `struct android_app`
 * as the initial member preserves exact sizeof and field offsets for binary
 * compatibility with all callers of `android_native_app_glue.h`.
 */
struct android_app_impl {
    struct android_app app;

    /* Clock backing app.cond (CLOCK_MONOTONIC when supported by pthread). */
    clockid_t condClockId;

    /* Ownership refcount (protected by app.mutex): 1 for UI thread + 1 for
     * the detached native game thread. */
    int refCount;

    /* Cumulative UI-thread blocked duration (in nanoseconds of condClockId)
     * spent across a backgrounding sequence (onPause, onNativeWindowDestroyed,
     * onSaveInstanceState, onStop). Cleared on START, RESUME, and INIT_WINDOW
     * once the native thread catches up. Protected by app.mutex. */
    uint64_t backgroundWaitSpentNs;

    /* Records a deferred reset of backgroundWaitSpentNs when START, RESUME,
     * or INIT_WINDOW runs while completedSyncSeq < enqueuedSyncSeq. Cleared
     * when the native thread catches up or a new background wait starts.
     * Protected by app.mutex. */
    bool resetBackgroundBudgetOnCatchup;

    /* Monotonic FIFO sequence counters for synced background commands
     * (PAUSE, STOP, TERM_WINDOW, SAVE_STATE). Protected by app.mutex. */
    uint64_t enqueuedSyncSeq;
    uint64_t completedSyncSeq;

    /* Unread APP_CMD_INIT_WINDOW bytes in msgpipe and how many were cancelled
     * by surface destruction before native read them. app.pendingWindow holds
     * the UI-retained ref to the live surface. Protected by app.mutex. */
    uint32_t unreadInits;
    uint32_t cancelledInits;

    /* True while onSaveInstanceState is actively awaiting APP_CMD_SAVE_STATE
     * so post_exec_cmd can free unawaited late payloads immediately. */
    bool saveStateWaiting;

    /* Set by android_app_free before waking g_android_main_cond so a
     * destroyed queued generation wakes immediately and skips android_main.
     * Protected by g_android_main_mutex. */
    bool destroyPending;
};

#if defined(__cplusplus)
static_assert(offsetof(struct android_app_impl, app) == 0,
              "android_app must be the first member of android_app_impl");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(struct android_app_impl, app) == 0,
               "android_app must be the first member of android_app_impl");
#else
typedef char android_app_impl_offset_check[(offsetof(struct android_app_impl, app) == 0) ? 1 : -1];
#endif

/*
 * Serializes process-wide android_main generations on the native game thread
 * so Activity recreation after a timed-out onDestroy wait never runs two
 * android_main bodies concurrently. Waiting generations block on
 * g_android_main_cond rather than holding g_android_main_mutex across
 * android_main, so android_app_free wakes destroyed queued generations
 * immediately. Never nest g_android_main_mutex with android_app->mutex.
 */
static pthread_mutex_t g_android_main_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_android_main_cond = PTHREAD_COND_INITIALIZER;
static bool g_android_main_running = false;

static inline struct android_app_impl* to_impl(struct android_app* app) {
    return (struct android_app_impl*)app;
}

static uint64_t get_clock_now_ns(clockid_t clock_id) {
    struct timespec ts;
    clock_gettime(clock_id, &ts);
    return (uint64_t)ts.tv_sec * NATIVE_APP_GLUE_NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

static uint64_t get_now_ns(void) {
    return get_clock_now_ns(CLOCK_MONOTONIC);
}

static struct timespec ns_to_timespec(uint64_t ns) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / NATIVE_APP_GLUE_NS_PER_SEC);
    ts.tv_nsec = (long)(ns % NATIVE_APP_GLUE_NS_PER_SEC);
    return ts;
}

static const char* android_app_get_cmd_name(int8_t cmd);

/*
 * Resets backgroundWaitSpentNs to 0 when completedSyncSeq == enqueuedSyncSeq.
 * Otherwise sets resetBackgroundBudgetOnCatchup so the reset runs once the
 * native thread finishes all enqueued synchronous commands. The caller must
 * hold impl->app.mutex.
 */
static void request_background_budget_reset_locked(struct android_app_impl* impl) {
    if (impl->completedSyncSeq == impl->enqueuedSyncSeq) {
        impl->backgroundWaitSpentNs = 0;
        impl->resetBackgroundBudgetOnCatchup = false;
    } else {
        impl->resetBackgroundBudgetOnCatchup = true;
    }
}

/*
 * Advances completedSyncSeq after a synchronous command finishes. Clears
 * backgroundWaitSpentNs and resetBackgroundBudgetOnCatchup if a deferred
 * foreground reset is pending and completedSyncSeq == enqueuedSyncSeq. The
 * caller must hold impl->app.mutex.
 */
static void complete_sync_cmd_locked(struct android_app_impl* impl) {
    impl->completedSyncSeq++;
    if (impl->resetBackgroundBudgetOnCatchup && impl->completedSyncSeq == impl->enqueuedSyncSeq) {
        impl->backgroundWaitSpentNs = 0;
        impl->resetBackgroundBudgetOnCatchup = false;
    }
}

/*
 * Writes a synchronous lifecycle command and waits for the native thread to
 * complete it in FIFO order (completedSyncSeq >= targetSeq). Clears any
 * pending resetBackgroundBudgetOnCatchup before writing. Wait time shares
 * NATIVE_APP_GLUE_BACKGROUND_WAIT_BUDGET_MS (2,000 ms) and charges only actual
 * blocked wait time to backgroundWaitSpentNs, clamped to the budget. The caller
 * must hold impl->app.mutex, which pthread_cond_timedwait temporarily releases.
 * Returns true if the command completed. Returns false if the write failed,
 * app.destroyed was set before completion, or the budget was exhausted. Logs a
 * warning on timeout or skipped wait unless app.destroyed is set.
 */
static bool write_cmd_and_wait_locked(struct android_app_impl* impl, int8_t cmd) {
    impl->resetBackgroundBudgetOnCatchup = false;
    if (!android_app_write_cmd(&impl->app, cmd)) {
        return false;
    }
    const uint64_t targetSeq = ++impl->enqueuedSyncSeq;
    const uint64_t budgetNs = NATIVE_APP_GLUE_BACKGROUND_WAIT_BUDGET_MS * NATIVE_APP_GLUE_NS_PER_MS;
    if (impl->backgroundWaitSpentNs < budgetNs && !impl->app.destroyed) {
        const uint64_t startNs = get_clock_now_ns(impl->condClockId);
        const struct timespec ts =
                ns_to_timespec(startNs + (budgetNs - impl->backgroundWaitSpentNs));
        while (impl->completedSyncSeq < targetSeq && !impl->app.destroyed) {
            if (pthread_cond_timedwait(&impl->app.cond, &impl->app.mutex, &ts) == ETIMEDOUT) {
                break;
            }
        }
        const uint64_t nowNs = get_clock_now_ns(impl->condClockId);
        if (nowNs > startNs) {
            const uint64_t elapsedNs = nowNs - startNs;
            if (elapsedNs >= budgetNs - impl->backgroundWaitSpentNs) {
                impl->backgroundWaitSpentNs = budgetNs;
            } else {
                impl->backgroundWaitSpentNs += elapsedNs;
            }
        }
    }
    if (impl->completedSyncSeq >= targetSeq) {
        return true;
    }
    if (!impl->app.destroyed) {
        LOGW("UI wait for %s timed out/skipped (shared %llu ms background budget exhausted)",
             android_app_get_cmd_name(cmd),
             (unsigned long long)NATIVE_APP_GLUE_BACKGROUND_WAIT_BUDGET_MS);
    }
    return false;
}

/*
 * Frees android_app->savedState if non-NULL, clears savedState to NULL, and
 * resets savedStateSize to 0. The caller must hold android_app->mutex, or call
 * this after impl->refCount reaches 0 during final teardown.
 */
static void free_saved_state_locked(struct android_app* android_app) {
    if (android_app->savedState != NULL) {
        free(android_app->savedState);
        android_app->savedState = NULL;
        android_app->savedStateSize = 0;
    }
}

static void free_saved_state(struct android_app* android_app) {
    pthread_mutex_lock(&android_app->mutex);
    free_saved_state_locked(android_app);
    pthread_mutex_unlock(&android_app->mutex);
}

/*
 * Reads the next deliverable command from android_app->msgread into *out_cmd,
 * retrying on EINTR and applying read-time window and saved-state transitions.
 * Because msgread is blocking and ALooper_pollOnce() guarantees only the first
 * byte, retries after dropping a stale window command run a zero-timeout
 * poll(POLLIN) to avoid blocking. Returns true after writing *out_cmd,
 * preserving -1 for custom commands. Returns false on read or poll failure,
 * EOF, or an empty pipe after a drop, leaving *out_cmd unchanged.
 */
static bool android_app_try_read_cmd(struct android_app* android_app, int8_t* out_cmd) {
    struct android_app_impl* impl = to_impl(android_app);
    bool checkReady = false;
    for (;;) {
        if (checkReady) {
            struct pollfd pfd = {android_app->msgread, POLLIN, 0};
            if (poll(&pfd, 1, 0) <= 0) {
                return false;
            }
        }
        int8_t cmd;
        ssize_t bytes_read;
        do {
            bytes_read = read(android_app->msgread, &cmd, sizeof(cmd));
        } while (bytes_read < 0 && errno == EINTR);

        if (bytes_read != (ssize_t)sizeof(cmd)) {
            LOGE("No data on command pipe!");
            return false;
        }

        if (cmd == APP_CMD_INIT_WINDOW) {
            /*
             * Match each read INIT_WINDOW against unreadInits and
             * cancelledInits in FIFO order. Skip it when cancelledInits > 0
             * because an earlier queued surface was destroyed before read.
             * Otherwise acquire pendingWindow under android_app->mutex and
             * release any previous window ref after unlocking so teardown
             * never runs under the lock.
             */
            ANativeWindow* staleWindow = NULL;
            bool skipped = false;
            pthread_mutex_lock(&android_app->mutex);
            if (impl->unreadInits > 0) {
                --impl->unreadInits;
            }
            if (impl->cancelledInits > 0) {
                --impl->cancelledInits;
                skipped = true;
            } else {
                staleWindow = android_app->window;
                android_app->window = android_app->pendingWindow;
                if (android_app->window != NULL) {
                    ANativeWindow_acquire(android_app->window);
                }
            }
            pthread_mutex_unlock(&android_app->mutex);
            if (staleWindow != NULL) {
                ANativeWindow_release(staleWindow);
            }
            if (skipped) {
                checkReady = true;
                continue;
            }
        } else if ((cmd == APP_CMD_WINDOW_RESIZED || cmd == APP_CMD_WINDOW_REDRAW_NEEDED) &&
                   android_app->window == NULL) {
            // These commands were queued for a surface that was destroyed before this thread
            // read its APP_CMD_INIT_WINDOW. There is no window to resize or redraw, so drop them.
            checkReady = true;
            continue;
        } else if (cmd == APP_CMD_SAVE_STATE) {
            free_saved_state(android_app);
        }

        *out_cmd = cmd;
        return true;
    }
}

int8_t android_app_read_cmd(struct android_app* android_app) {
    int8_t cmd = -1;
    if (!android_app_try_read_cmd(android_app, &cmd)) {
        return -1;
    }
    return cmd;
}

static void print_cur_config(struct android_app* android_app) {
    char lang[2], country[2];
    AConfiguration_getLanguage(android_app->config, lang);
    AConfiguration_getCountry(android_app->config, country);

    LOGV("Config: mcc=%d mnc=%d lang=%c%c cnt=%c%c orien=%d touch=%d dens=%d "
         "keys=%d nav=%d keysHid=%d navHid=%d sdk=%d size=%d long=%d "
         "modetype=%d modenight=%d",
         AConfiguration_getMcc(android_app->config), AConfiguration_getMnc(android_app->config),
         lang[0], lang[1], country[0], country[1],
         AConfiguration_getOrientation(android_app->config),
         AConfiguration_getTouchscreen(android_app->config),
         AConfiguration_getDensity(android_app->config),
         AConfiguration_getKeyboard(android_app->config),
         AConfiguration_getNavigation(android_app->config),
         AConfiguration_getKeysHidden(android_app->config),
         AConfiguration_getNavHidden(android_app->config),
         AConfiguration_getSdkVersion(android_app->config),
         AConfiguration_getScreenSize(android_app->config),
         AConfiguration_getScreenLong(android_app->config),
         AConfiguration_getUiModeType(android_app->config),
         AConfiguration_getUiModeNight(android_app->config));
}

void android_app_pre_exec_cmd(struct android_app* android_app, int8_t cmd) {
    switch (cmd) {
        case UNUSED_APP_CMD_INPUT_CHANGED:
            LOGV("UNUSED_APP_CMD_INPUT_CHANGED");
            // Do nothing. This can be used in the future to handle AInputQueue
            // natively, like done in NativeActivity.
            break;

        case APP_CMD_INIT_WINDOW:
            LOGV("APP_CMD_INIT_WINDOW");
            break;

        case APP_CMD_TERM_WINDOW:
            LOGV("APP_CMD_TERM_WINDOW");
            break;

        case APP_CMD_RESUME:
        case APP_CMD_START:
        case APP_CMD_PAUSE:
        case APP_CMD_STOP:
            LOGV("activityState=%d", cmd);
            pthread_mutex_lock(&android_app->mutex);
            android_app->activityState = cmd;
            pthread_mutex_unlock(&android_app->mutex);
            break;

        case APP_CMD_CONFIG_CHANGED:
            LOGV("APP_CMD_CONFIG_CHANGED");
            AConfiguration_fromAssetManager(android_app->config,
                                            android_app->activity->assetManager);
            print_cur_config(android_app);
            break;

        case APP_CMD_DESTROY:
            LOGV("APP_CMD_DESTROY");
            pthread_mutex_lock(&android_app->mutex);
            android_app->destroyRequested = 1;
            pthread_mutex_unlock(&android_app->mutex);
            break;

        case APP_CMD_LOW_MEMORY:
            LOGV("APP_CMD_LOW_MEMORY");
            pthread_mutex_lock(&android_app->mutex);
            android_app->trimMemoryLevel = android_app->pendingTrimMemoryLevel;
            pthread_mutex_unlock(&android_app->mutex);
            break;
    }
}

void android_app_post_exec_cmd(struct android_app* android_app, int8_t cmd) {
    struct android_app_impl* impl = to_impl(android_app);
    switch (cmd) {
        case APP_CMD_TERM_WINDOW: {
            LOGV("APP_CMD_TERM_WINDOW");
            ANativeWindow* windowToRelease = NULL;
            pthread_mutex_lock(&android_app->mutex);
            windowToRelease = android_app->window;
            android_app->window = NULL;
            complete_sync_cmd_locked(impl);
            pthread_cond_broadcast(&android_app->cond);
            pthread_mutex_unlock(&android_app->mutex);
            if (windowToRelease != NULL) {
                ANativeWindow_release(windowToRelease);
            }
            break;
        }

        case APP_CMD_SAVE_STATE:
            LOGV("APP_CMD_SAVE_STATE");
            pthread_mutex_lock(&android_app->mutex);
            complete_sync_cmd_locked(impl);
            if (!impl->saveStateWaiting || impl->completedSyncSeq != impl->enqueuedSyncSeq) {
                free_saved_state_locked(android_app);
            }
            pthread_cond_broadcast(&android_app->cond);
            pthread_mutex_unlock(&android_app->mutex);
            break;

        case APP_CMD_PAUSE:
        case APP_CMD_STOP:
            pthread_mutex_lock(&android_app->mutex);
            complete_sync_cmd_locked(impl);
            pthread_cond_broadcast(&android_app->cond);
            pthread_mutex_unlock(&android_app->mutex);
            break;

        case APP_CMD_RESUME:
            free_saved_state(android_app);
            break;
    }
}

void app_dummy(void) {}

static void android_app_release_ref(struct android_app_impl* impl) {
    pthread_mutex_lock(&impl->app.mutex);
    int remaining = --impl->refCount;
    pthread_mutex_unlock(&impl->app.mutex);
    if (remaining > 0) {
        return;
    }

    if (impl->app.window != NULL) {
        ANativeWindow_release(impl->app.window);
        impl->app.window = NULL;
    }
    if (impl->app.pendingWindow != NULL) {
        ANativeWindow_release(impl->app.pendingWindow);
        impl->app.pendingWindow = NULL;
    }
    free_saved_state_locked(&impl->app);

    for (int i = 0; i < NATIVE_APP_GLUE_MAX_INPUT_BUFFERS; ++i) {
        struct android_input_buffer* buf = &impl->app.inputBuffers[i];
        if (buf->motionEvents != NULL) {
            android_app_clear_motion_events(buf);
            free(buf->motionEvents);
            buf->motionEvents = NULL;
        }
        if (buf->keyEvents != NULL) {
            free(buf->keyEvents);
            buf->keyEvents = NULL;
        }
    }

    if (impl->app.msgread >= 0) {
        close(impl->app.msgread);
        impl->app.msgread = -1;
    }
    if (impl->app.msgwrite >= 0) {
        close(impl->app.msgwrite);
        impl->app.msgwrite = -1;
    }
    pthread_cond_destroy(&impl->app.cond);
    pthread_mutex_destroy(&impl->app.mutex);
    free(impl);
}

static void android_app_destroy(struct android_app* android_app) {
    LOGV("android_app_destroy!");
    ANativeWindow* windowToRelease = NULL;
    pthread_mutex_lock(&android_app->mutex);
    free_saved_state_locked(android_app);

    windowToRelease = android_app->window;
    android_app->window = NULL;

    if (android_app->config != NULL) {
        AConfiguration_delete(android_app->config);
        android_app->config = NULL;
    }
    android_app->looper = NULL;
    android_app->destroyed = 1;
    pthread_cond_broadcast(&android_app->cond);
    pthread_mutex_unlock(&android_app->mutex);

    if (windowToRelease != NULL) {
        ANativeWindow_release(windowToRelease);
    }
}

static const char* android_app_get_cmd_name(int8_t cmd) {
    switch (cmd) {
        case UNUSED_APP_CMD_INPUT_CHANGED:
            return "UNUSED_APP_CMD_INPUT_CHANGED";
        case APP_CMD_INIT_WINDOW:
            return "APP_CMD_INIT_WINDOW";
        case APP_CMD_TERM_WINDOW:
            return "APP_CMD_TERM_WINDOW";
        case APP_CMD_WINDOW_RESIZED:
            return "APP_CMD_WINDOW_RESIZED";
        case APP_CMD_WINDOW_REDRAW_NEEDED:
            return "APP_CMD_WINDOW_REDRAW_NEEDED";
        case APP_CMD_CONTENT_RECT_CHANGED:
            return "APP_CMD_CONTENT_RECT_CHANGED";
        case APP_CMD_SOFTWARE_KB_VIS_CHANGED:
            return "APP_CMD_SOFTWARE_KB_VIS_CHANGED";
        case APP_CMD_GAINED_FOCUS:
            return "APP_CMD_GAINED_FOCUS";
        case APP_CMD_LOST_FOCUS:
            return "APP_CMD_LOST_FOCUS";
        case APP_CMD_CONFIG_CHANGED:
            return "APP_CMD_CONFIG_CHANGED";
        case APP_CMD_LOW_MEMORY:
            return "APP_CMD_LOW_MEMORY";
        case APP_CMD_START:
            return "APP_CMD_START";
        case APP_CMD_RESUME:
            return "APP_CMD_RESUME";
        case APP_CMD_SAVE_STATE:
            return "APP_CMD_SAVE_STATE";
        case APP_CMD_PAUSE:
            return "APP_CMD_PAUSE";
        case APP_CMD_STOP:
            return "APP_CMD_STOP";
        case APP_CMD_DESTROY:
            return "APP_CMD_DESTROY";
        case APP_CMD_WINDOW_INSETS_CHANGED:
            return "APP_CMD_WINDOW_INSETS_CHANGED";
        case APP_CMD_EDITOR_ACTION:
            return "APP_CMD_EDITOR_ACTION";
        case APP_CMD_KEY_EVENT:
            return "APP_CMD_KEY_EVENT";
        case APP_CMD_TOUCH_EVENT:
            return "APP_CMD_TOUCH_EVENT";
        default:
            return "UNKNOWN";
    }
}

static void process_cmd(struct android_app* app, struct android_poll_source* source) {
    (void)source;
    int8_t cmd = -1;
    if (!android_app_try_read_cmd(app, &cmd)) {
        return;
    }
    android_app_pre_exec_cmd(app, cmd);
    if (app->onAppCmd != NULL) {
        uint64_t start = get_now_ns();

        app->onAppCmd(app, cmd);

        double duration_ms = (get_now_ns() - start) / (double)NATIVE_APP_GLUE_NS_PER_MS;

        if (duration_ms > NATIVE_APP_GLUE_SLOW_CALLBACK_ERROR_MS) {
            LOGE("Application callback for event %s took %.1f ms", android_app_get_cmd_name(cmd),
                 duration_ms);
        } else if (duration_ms > NATIVE_APP_GLUE_SLOW_CALLBACK_WARN_MS) {
            LOGW("Application callback for event %s took %.1f ms", android_app_get_cmd_name(cmd),
                 duration_ms);
        }
    }
    android_app_post_exec_cmd(app, cmd);
}

// This is run on a separate thread (i.e: not the main thread).
static void* android_app_entry(void* param) {
    struct android_app* android_app = (struct android_app*)param;
    struct android_app_impl* impl = to_impl(android_app);
    GameActivity* activity = android_app->activity;

    LOGV("android_app_entry called");
    android_app->config = AConfiguration_new();
    LOGV("android_app = %p", android_app);
    LOGV("config = %p", android_app->config);
    LOGV("activity = %p", android_app->activity);
    LOGV("assetmanager = %p", android_app->activity->assetManager);
    AConfiguration_fromAssetManager(android_app->config, android_app->activity->assetManager);

    print_cur_config(android_app);

    android_app->cmdPollSource.id = LOOPER_ID_MAIN;
    android_app->cmdPollSource.app = android_app;
    android_app->cmdPollSource.process = process_cmd;

    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ALooper_addFd(looper, android_app->msgread, LOOPER_ID_MAIN, ALOOPER_EVENT_INPUT, NULL,
                  &android_app->cmdPollSource);

    pthread_mutex_lock(&android_app->mutex);
    android_app->looper = looper;
    android_app->running = 1;
    pthread_cond_broadcast(&android_app->cond);
    pthread_mutex_unlock(&android_app->mutex);

    pthread_mutex_lock(&g_android_main_mutex);
    while (g_android_main_running && !impl->destroyPending) {
        pthread_cond_wait(&g_android_main_cond, &g_android_main_mutex);
    }
    const bool shouldRunMain = !impl->destroyPending;
    if (shouldRunMain) {
        g_android_main_running = true;
    }
    pthread_mutex_unlock(&g_android_main_mutex);

    if (shouldRunMain) {
        android_main(android_app);
        pthread_mutex_lock(&g_android_main_mutex);
        g_android_main_running = false;
        pthread_cond_broadcast(&g_android_main_cond);
        pthread_mutex_unlock(&g_android_main_mutex);
    }

    GameActivity_releaseInternal(activity);
    android_app_destroy(android_app);
    android_app_release_ref(impl);
    return NULL;
}

// Codes from https://developer.android.com/reference/android/view/KeyEvent
#define KEY_EVENT_KEYCODE_VOLUME_DOWN 25
#define KEY_EVENT_KEYCODE_VOLUME_MUTE 164
#define KEY_EVENT_KEYCODE_VOLUME_UP 24
#define KEY_EVENT_KEYCODE_CAMERA 27
#define KEY_EVENT_KEYCODE_ZOOM_IN 168
#define KEY_EVENT_KEYCODE_ZOOM_OUT 169

// Double-buffer the key event filter to avoid race condition.
static bool default_key_filter(const GameActivityKeyEvent* event) {
    // Ignore camera, volume, etc. buttons
    return !(event->keyCode == KEY_EVENT_KEYCODE_VOLUME_DOWN ||
             event->keyCode == KEY_EVENT_KEYCODE_VOLUME_MUTE ||
             event->keyCode == KEY_EVENT_KEYCODE_VOLUME_UP ||
             event->keyCode == KEY_EVENT_KEYCODE_CAMERA ||
             event->keyCode == KEY_EVENT_KEYCODE_ZOOM_IN ||
             event->keyCode == KEY_EVENT_KEYCODE_ZOOM_OUT);
}

// See
// https://developer.android.com/reference/android/view/InputDevice#SOURCE_TOUCHSCREEN
#define SOURCE_TOUCHSCREEN 0x00001002

static bool default_motion_filter(const GameActivityMotionEvent* event) {
    // Ignore any non-touch events.
    return (event->source & SOURCE_TOUCHSCREEN) != 0;
}

// --------------------------------------------------------------------
// Native activity interaction (called from main thread)
// --------------------------------------------------------------------

static struct android_app* android_app_create(GameActivity* activity, void* savedState,
                                              size_t savedStateSize) {
    struct android_app_impl* impl =
            (struct android_app_impl*)calloc(1, sizeof(struct android_app_impl));
    if (impl == NULL) {
        LOGE("Out of memory allocating android_app");
        return NULL;
    }

    struct android_app* android_app = &impl->app;
    android_app->activity = activity;
    android_app->msgread = -1;
    android_app->msgwrite = -1;
    impl->refCount = 2; // 1 for UI thread + 1 for spawned native game thread.

    pthread_mutex_init(&android_app->mutex, NULL);

    pthread_condattr_t cond_attr;
    pthread_condattr_init(&cond_attr);
    if (pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC) == 0) {
        impl->condClockId = CLOCK_MONOTONIC;
    } else {
        impl->condClockId = CLOCK_REALTIME;
    }
    pthread_cond_init(&android_app->cond, &cond_attr);
    pthread_condattr_destroy(&cond_attr);

    if (savedState != NULL && savedStateSize > 0) {
        android_app->savedState = malloc(savedStateSize);
        if (android_app->savedState != NULL) {
            android_app->savedStateSize = savedStateSize;
            memcpy(android_app->savedState, savedState, savedStateSize);
        }
    }

    for (int i = 0; i < NATIVE_APP_GLUE_MAX_INPUT_BUFFERS; ++i) {
        struct android_input_buffer* buf = &android_app->inputBuffers[i];
        buf->motionEventsBufferSize = NATIVE_APP_GLUE_MOTION_EVENTS_DEFAULT_BUF_SIZE;
        buf->motionEvents = (GameActivityMotionEvent*)calloc(buf->motionEventsBufferSize,
                                                             sizeof(GameActivityMotionEvent));
        buf->keyEventsBufferSize = NATIVE_APP_GLUE_KEY_EVENTS_DEFAULT_BUF_SIZE;
        buf->keyEvents = (GameActivityKeyEvent*)calloc(buf->keyEventsBufferSize,
                                                       sizeof(GameActivityKeyEvent));
        if (buf->motionEvents == NULL || buf->keyEvents == NULL) {
            LOGE("Out of memory allocating input buffers");
            impl->refCount = 1;
            android_app_release_ref(impl);
            return NULL;
        }
    }

    int msgpipe[2];
    if (pipe(msgpipe) != 0) {
        LOGE("could not create pipe: %s", strerror(errno));
        impl->refCount = 1;
        android_app_release_ref(impl);
        return NULL;
    }
    android_app->msgread = msgpipe[0];
    android_app->msgwrite = msgpipe[1];

    android_app->keyEventFilter = default_key_filter;
    android_app->motionEventFilter = default_motion_filter;

    GameActivity_retainInternal(activity);

    LOGV("Launching android_app_entry in a thread");
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int create_err = pthread_create(&android_app->thread, &attr, android_app_entry, android_app);
    pthread_attr_destroy(&attr);
    if (create_err != 0) {
        LOGE("could not create native app thread: %s", strerror(create_err));
        GameActivity_releaseInternal(activity);
        impl->refCount = 1;
        android_app_release_ref(impl);
        return NULL;
    }

    return android_app;
}

bool android_app_write_cmd(struct android_app* android_app, int8_t cmd) {
    if (write(android_app->msgwrite, &cmd, sizeof(cmd)) != sizeof(cmd)) {
        LOGE("Failure writing android_app cmd: %s", strerror(errno));
        return false;
    }
    return true;
}

static void android_app_set_window(struct android_app* android_app, ANativeWindow* window) {
    LOGV("android_app_set_window called");
    struct android_app_impl* impl = to_impl(android_app);
    ANativeWindow* windowToRelease = NULL;

    if (window != NULL) {
        ANativeWindow_acquire(window);
    }

    pthread_mutex_lock(&android_app->mutex);
    if (android_app->pendingWindow != NULL) {
        windowToRelease = android_app->pendingWindow;
        android_app->pendingWindow = NULL;
        if (impl->unreadInits > impl->cancelledInits) {
            ++impl->cancelledInits;
        } else {
            write_cmd_and_wait_locked(impl, APP_CMD_TERM_WINDOW);
        }
    }

    if (window != NULL) {
        if (android_app_write_cmd(android_app, APP_CMD_INIT_WINDOW)) {
            request_background_budget_reset_locked(impl);
            android_app->pendingWindow = window;
            ++impl->unreadInits;
            window = NULL;
        }
    }
    pthread_mutex_unlock(&android_app->mutex);

    if (windowToRelease != NULL) {
        ANativeWindow_release(windowToRelease);
    }
    if (window != NULL) {
        ANativeWindow_release(window);
    }
}

static void android_app_set_activity_state(struct android_app* android_app, int8_t cmd) {
    struct android_app_impl* impl = to_impl(android_app);
    pthread_mutex_lock(&android_app->mutex);
    if (cmd == APP_CMD_START || cmd == APP_CMD_RESUME) {
        if (android_app_write_cmd(android_app, cmd)) {
            request_background_budget_reset_locked(impl);
        }
    } else if (cmd == APP_CMD_PAUSE || cmd == APP_CMD_STOP) {
        write_cmd_and_wait_locked(impl, cmd);
    } else {
        android_app_write_cmd(android_app, cmd);
    }
    pthread_mutex_unlock(&android_app->mutex);
}

static void android_app_free(struct android_app* android_app) {
    if (android_app == NULL) {
        return;
    }
    struct android_app_impl* impl = to_impl(android_app);

    pthread_mutex_lock(&g_android_main_mutex);
    impl->destroyPending = true;
    pthread_cond_broadcast(&g_android_main_cond);
    pthread_mutex_unlock(&g_android_main_mutex);

    pthread_mutex_lock(&android_app->mutex);
    if (!android_app->destroyed) {
        uint64_t deadlineNs = get_clock_now_ns(impl->condClockId) +
                NATIVE_APP_GLUE_DESTROY_WAIT_TIMEOUT_MS * NATIVE_APP_GLUE_NS_PER_MS;
        struct timespec ts = ns_to_timespec(deadlineNs);
        if (!android_app_write_cmd(android_app, APP_CMD_DESTROY)) {
            android_app->destroyRequested = 1;
            if (android_app->looper != NULL) {
                ALooper_wake(android_app->looper);
            }
        }
        while (!android_app->destroyed) {
            if (pthread_cond_timedwait(&android_app->cond, &android_app->mutex, &ts) == ETIMEDOUT) {
                if (!android_app->destroyed) {
                    LOGW("Timed out after %llu ms waiting for APP_CMD_DESTROY; "
                         "deferring android_app teardown until native thread exits",
                         (unsigned long long)NATIVE_APP_GLUE_DESTROY_WAIT_TIMEOUT_MS);
                }
                break;
            }
        }
    }
    pthread_mutex_unlock(&android_app->mutex);

    android_app_release_ref(impl);
}

static inline struct android_app* ToApp(GameActivity* activity) {
    return (struct android_app*)activity->instance;
}

static void onDestroy(GameActivity* activity) {
    LOGV("Destroy: %p", activity);
    android_app_free(ToApp(activity));
}

static void onStart(GameActivity* activity) {
    LOGV("Start: %p", activity);
    android_app_set_activity_state(ToApp(activity), APP_CMD_START);
}

static void onResume(GameActivity* activity) {
    LOGV("Resume: %p", activity);
    android_app_set_activity_state(ToApp(activity), APP_CMD_RESUME);
}

static void onSaveInstanceState(GameActivity* activity, SaveInstanceStateRecallback recallback,
                                void* context) {
    LOGV("SaveInstanceState: %p", activity);

    struct android_app* android_app = ToApp(activity);
    struct android_app_impl* impl = to_impl(android_app);
    void* savedState = NULL;
    size_t savedStateSize = 0;

    pthread_mutex_lock(&android_app->mutex);
    impl->saveStateWaiting = true;
    if (write_cmd_and_wait_locked(impl, APP_CMD_SAVE_STATE)) {
        savedState = android_app->savedState;
        savedStateSize = android_app->savedStateSize;
        android_app->savedState = NULL;
        android_app->savedStateSize = 0;
    }
    impl->saveStateWaiting = false;
    pthread_mutex_unlock(&android_app->mutex);

    if (savedState != NULL) {
        // Tell the Java side about our state while SaveInstanceLocals is still on stack.
        recallback((const char*)savedState, (int)savedStateSize, context);
        free(savedState);
    }
}

static void onPause(GameActivity* activity) {
    LOGV("Pause: %p", activity);
    android_app_set_activity_state(ToApp(activity), APP_CMD_PAUSE);
}

static void onStop(GameActivity* activity) {
    LOGV("Stop: %p", activity);
    android_app_set_activity_state(ToApp(activity), APP_CMD_STOP);
}

static void onConfigurationChanged(GameActivity* activity) {
    LOGV("ConfigurationChanged: %p", activity);
    android_app_write_cmd(ToApp(activity), APP_CMD_CONFIG_CHANGED);
}

static void onTrimMemory(GameActivity* activity, int level) {
    LOGV("TrimMemory: %p %d", activity, level);

    struct android_app* android_app = ToApp(activity);

    pthread_mutex_lock(&android_app->mutex);
    android_app->pendingTrimMemoryLevel = level;

    android_app_write_cmd(android_app, APP_CMD_LOW_MEMORY);
    pthread_mutex_unlock(&android_app->mutex);
}

static void onWindowFocusChanged(GameActivity* activity, bool focused) {
    LOGV("WindowFocusChanged: %p -- %d", activity, focused);
    android_app_write_cmd(ToApp(activity), focused ? APP_CMD_GAINED_FOCUS : APP_CMD_LOST_FOCUS);
}

static void onNativeWindowCreated(GameActivity* activity, ANativeWindow* window) {
    LOGV("NativeWindowCreated: %p -- %p", activity, window);
    android_app_set_window(ToApp(activity), window);
}

static void onNativeWindowDestroyed(GameActivity* activity, ANativeWindow* window) {
    (void)window;
    LOGV("NativeWindowDestroyed: %p -- %p", activity, window);
    android_app_set_window(ToApp(activity), NULL);
}

static void onNativeWindowRedrawNeeded(GameActivity* activity, ANativeWindow* window) {
    (void)window;
    LOGV("NativeWindowRedrawNeeded: %p -- %p", activity, window);
    android_app_write_cmd(ToApp(activity), APP_CMD_WINDOW_REDRAW_NEEDED);
}

static void onNativeWindowResized(GameActivity* activity, ANativeWindow* window, int32_t width,
                                  int32_t height) {
    (void)window;
    (void)width;
    (void)height;
    LOGV("NativeWindowResized: %p -- %p ( %d x %d )", activity, window, width, height);
    android_app_write_cmd(ToApp(activity), APP_CMD_WINDOW_RESIZED);
}

void android_app_set_motion_event_filter(struct android_app* app,
                                         android_motion_event_filter filter) {
    pthread_mutex_lock(&app->mutex);
    app->motionEventFilter = filter;
    pthread_mutex_unlock(&app->mutex);
}

static bool onTouchEvent(GameActivity* activity, const GameActivityMotionEvent* event) {
    struct android_app* android_app = ToApp(activity);
    pthread_mutex_lock(&android_app->mutex);

    if (android_app->motionEventFilter != NULL && !android_app->motionEventFilter(event)) {
        pthread_mutex_unlock(&android_app->mutex);
        return false;
    }

    struct android_input_buffer* inputBuffer =
            &android_app->inputBuffers[android_app->currentInputBuffer];

    // Add to the list of active motion events
    if (inputBuffer->motionEventsCount >= inputBuffer->motionEventsBufferSize) {
        inputBuffer->motionEventsBufferSize *= 2;
        inputBuffer->motionEvents =
                (GameActivityMotionEvent*)realloc(inputBuffer->motionEvents,
                                                  sizeof(GameActivityMotionEvent) *
                                                          inputBuffer->motionEventsBufferSize);

        if (inputBuffer->motionEvents == NULL) {
            LOGE("onTouchEvent: out of memory");
            abort();
        }
    }

    int new_ix = inputBuffer->motionEventsCount;
    memcpy(&inputBuffer->motionEvents[new_ix], event, sizeof(GameActivityMotionEvent));
    ++inputBuffer->motionEventsCount;

    android_app_write_cmd(android_app, APP_CMD_TOUCH_EVENT);
    pthread_mutex_unlock(&android_app->mutex);
    return true;
}

struct android_input_buffer* android_app_swap_input_buffers(struct android_app* android_app) {
    pthread_mutex_lock(&android_app->mutex);

    struct android_input_buffer* inputBuffer =
            &android_app->inputBuffers[android_app->currentInputBuffer];

    if (inputBuffer->motionEventsCount == 0 && inputBuffer->keyEventsCount == 0) {
        inputBuffer = NULL;
    } else {
        android_app->currentInputBuffer =
                (android_app->currentInputBuffer + 1) % NATIVE_APP_GLUE_MAX_INPUT_BUFFERS;
    }

    pthread_mutex_unlock(&android_app->mutex);

    return inputBuffer;
}

void android_app_clear_motion_events(struct android_input_buffer* inputBuffer) {
    // We do not need to lock here if the inputBuffer has already been swapped
    // as is handled by the game loop thread
    while (inputBuffer->motionEventsCount > 0) {
        GameActivityMotionEvent_destroy(
                &inputBuffer->motionEvents[inputBuffer->motionEventsCount - 1]);

        inputBuffer->motionEventsCount--;
    }
    assert(inputBuffer->motionEventsCount == 0);
}

void android_app_set_key_event_filter(struct android_app* app, android_key_event_filter filter) {
    pthread_mutex_lock(&app->mutex);
    app->keyEventFilter = filter;
    pthread_mutex_unlock(&app->mutex);
}

static bool onKey(GameActivity* activity, const GameActivityKeyEvent* event) {
    struct android_app* android_app = ToApp(activity);
    pthread_mutex_lock(&android_app->mutex);

    if (android_app->keyEventFilter != NULL && !android_app->keyEventFilter(event)) {
        pthread_mutex_unlock(&android_app->mutex);
        return false;
    }

    struct android_input_buffer* inputBuffer =
            &android_app->inputBuffers[android_app->currentInputBuffer];

    // Add to the list of active key down events
    if (inputBuffer->keyEventsCount >= inputBuffer->keyEventsBufferSize) {
        inputBuffer->keyEventsBufferSize = inputBuffer->keyEventsBufferSize * 2;
        inputBuffer->keyEvents =
                (GameActivityKeyEvent*)realloc(inputBuffer->keyEvents,
                                               sizeof(GameActivityKeyEvent) *
                                                       inputBuffer->keyEventsBufferSize);

        if (inputBuffer->keyEvents == NULL) {
            LOGE("onKey: out of memory");
            abort();
        }
    }

    int new_ix = inputBuffer->keyEventsCount;
    memcpy(&inputBuffer->keyEvents[new_ix], event, sizeof(GameActivityKeyEvent));
    ++inputBuffer->keyEventsCount;

    android_app_write_cmd(android_app, APP_CMD_KEY_EVENT);
    pthread_mutex_unlock(&android_app->mutex);
    return true;
}

void android_app_clear_key_events(struct android_input_buffer* inputBuffer) {
    inputBuffer->keyEventsCount = 0;
}

static void onTextInputEvent(GameActivity* activity, const GameTextInputState* state) {
    (void)state;
    struct android_app* android_app = ToApp(activity);
    pthread_mutex_lock(&android_app->mutex);

    android_app->textInputState = 1;
    pthread_mutex_unlock(&android_app->mutex);
}

static void onWindowInsetsChanged(GameActivity* activity) {
    LOGV("WindowInsetsChanged: %p", activity);
    android_app_write_cmd(ToApp(activity), APP_CMD_WINDOW_INSETS_CHANGED);
}

static void onContentRectChanged(GameActivity* activity, const ARect* rect) {
    LOGV("ContentRectChanged: %p -- (%d %d) (%d %d)", activity, rect->left, rect->top, rect->right,
         rect->bottom);

    struct android_app* android_app = ToApp(activity);

    pthread_mutex_lock(&android_app->mutex);
    android_app->contentRect = *rect;

    android_app_write_cmd(android_app, APP_CMD_CONTENT_RECT_CHANGED);
    pthread_mutex_unlock(&android_app->mutex);
}

static void onSoftwareKeyboardVisibilityChanged(GameActivity* activity, bool visible) {
    LOGV("SoftwareKeyboardVisibilityChanged: %p -- %d", activity, (int)visible);

    struct android_app* android_app = ToApp(activity);

    pthread_mutex_lock(&android_app->mutex);
    android_app->softwareKeyboardVisible = visible;

    android_app_write_cmd(android_app, APP_CMD_SOFTWARE_KB_VIS_CHANGED);
    pthread_mutex_unlock(&android_app->mutex);
}

static bool onEditorAction(GameActivity* activity, int action) {
    LOGV("EditorAction: %p -- %d", activity, action);

    struct android_app* android_app = ToApp(activity);

    pthread_mutex_lock(&android_app->mutex);
    android_app->editorAction = action;

    android_app_write_cmd(android_app, APP_CMD_EDITOR_ACTION);
    pthread_mutex_unlock(&android_app->mutex);
    return true;
}

JNIEXPORT
void GameActivity_onCreate(GameActivity* activity, void* savedState, size_t savedStateSize) {
    LOGV("Creating: %p", activity);
    activity->callbacks->onDestroy = onDestroy;
    activity->callbacks->onStart = onStart;
    activity->callbacks->onResume = onResume;
    activity->callbacks->onSaveInstanceState = onSaveInstanceState;
    activity->callbacks->onPause = onPause;
    activity->callbacks->onStop = onStop;
    activity->callbacks->onTouchEvent = onTouchEvent;
    activity->callbacks->onKeyDown = onKey;
    activity->callbacks->onKeyUp = onKey;
    activity->callbacks->onTextInputEvent = onTextInputEvent;
    activity->callbacks->onConfigurationChanged = onConfigurationChanged;
    activity->callbacks->onTrimMemory = onTrimMemory;
    activity->callbacks->onWindowFocusChanged = onWindowFocusChanged;
    activity->callbacks->onNativeWindowCreated = onNativeWindowCreated;
    activity->callbacks->onNativeWindowDestroyed = onNativeWindowDestroyed;
    activity->callbacks->onNativeWindowRedrawNeeded = onNativeWindowRedrawNeeded;
    activity->callbacks->onNativeWindowResized = onNativeWindowResized;
    activity->callbacks->onWindowInsetsChanged = onWindowInsetsChanged;
    activity->callbacks->onContentRectChanged = onContentRectChanged;
    activity->callbacks->onSoftwareKeyboardVisibilityChanged = onSoftwareKeyboardVisibilityChanged;
    activity->callbacks->onEditorAction = onEditorAction;
    LOGV("Callbacks set: %p", activity->callbacks);

    activity->instance = android_app_create(activity, savedState, savedStateSize);
}
