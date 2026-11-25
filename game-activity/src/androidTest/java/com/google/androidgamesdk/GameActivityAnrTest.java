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

package com.google.androidgamesdk;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import androidx.lifecycle.Lifecycle;
import androidx.test.core.app.ActivityScenario;
import androidx.test.ext.junit.runners.AndroidJUnit4;
import androidx.test.platform.app.InstrumentationRegistry;
import com.google.androidgamesdk.gametextinput.State;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;

/**
 * Instrumentation tests reproducing UI-thread ANR failure modes in {@link GameActivity} when the
 * native game thread is busy (e.g., heavy shader compilation or synchronous asset loading) or
 * posts synchronous cleanup work back to the Android UI thread during shutdown.
 */
@RunWith(AndroidJUnit4.class)
public class GameActivityAnrTest {
    // Android InputDispatcher ANR timeout threshold (5 seconds).
    private static final long ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS = 5_000L;

    // Exceeds Android's 5,000 ms ANR threshold by 200 ms so the watchdog deterministically proves
    // an ANR-grade UI-thread freeze before unblocking the native stall to avoid hanging Gradle.
    private static final long WATCHDOG_ANR_PROOF_UNBLOCK_MS = 5_200L;

    // Poll cadence for the off-UI-thread watchdog monitoring UI-thread stall duration.
    private static final long WATCHDOG_POLL_INTERVAL_MS = 20L;

    // Simulated heavy native game-loop stall (6.5 s), longer than WATCHDOG_ANR_PROOF_UNBLOCK_MS so
    // unbounded UI waits cross 5,200 ms while bounded UI waits return with the stall still active.
    private static final int NATIVE_GAME_LOOP_STALL_DURATION_MS = 6_500;

    // Latch timeout for synchronous runOnUiThread work posted from APP_CMD_DESTROY; exceeds the
    // 5,000 ms ANR threshold to prove two-thread deadlock while escaping cleanly afterwards.
    private static final int DESTROY_UI_CALLBACK_LATCH_TIMEOUT_MS = 5_500;

    // Maximum acceptable cumulative UI-thread block budget across backgrounding or destroy, safely
    // under Android's 5,000 ms input-dispatch ANR threshold.
    private static final long MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS = 3_500L;

    // Lower bound on cumulative UI wait during a stalled background transition, matching the
    // 2,000 ms shared budget with 500 ms scheduling headroom.
    private static final long MIN_STALLED_LIFECYCLE_WAIT_MS = 1_500L;

    // Extended stall duration (10 s) for multi-transition tests so the stall stays active across
    // background and foreground round trips.
    private static final int MULTI_TRANSITION_STALL_DURATION_MS = 10_000;

    // Maximum acceptable UI-thread duration to enqueue a touch or mixed pointer/hover burst when
    // pipe writes are non-blocking, edge-coalesced, and bulk-half evicted at cap. Matches
    // MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS to tolerate slow emulators and coverage builds while staying
    // well below the 5,000 ms ANR limit.
    private static final long MAX_TOUCH_BURST_UI_BLOCK_BUDGET_MS = 3_500L;

    // Exceeds Linux's default 65,536-byte pipe buffer (16 pages * 4,096 bytes at 1 byte per
    // APP_CMD_TOUCH_EVENT) to deterministically saturate blocking command pipes.
    private static final int TOUCH_BURST_EVENT_COUNT = 72_000;

    // 8x the 1,024-event motion buffer cap: forces repeated HOVER_MOVE coalescing and non-MOVE
    // bulk-half evictions (which would copy ~11+ GB synchronously under per-event O(N) shifting).
    private static final int MIXED_BURST_EVENT_COUNT = 8_192;
    private static final long MOTION_EVENT_BUFFER_CAP = 1_024L;

    // 1.5x the 256-event key buffer cap: the 257th event evicts 128 oldest keys and the remaining
    // 127 events fill the buffer back to 256.
    private static final int KEY_BURST_EVENT_COUNT = 384;
    private static final long KEY_EVENT_BUFFER_CAP = 256L;

    // Auto-repeat key-down events sent after filling the key buffer to its 256-entry cap.
    private static final int KEY_REPEAT_BURST_OVERFLOW_COUNT = 128;

    // 2 MiB upper bound on uncoalesced pipe writes. Exceeds Linux pipe buffers across 4 KiB
    // (64 KiB), 16 KiB (256 KiB), and 64 KiB (1 MiB) page sizes.
    private static final int MAX_PIPE_SATURATION_WRITES = 2 * 1024 * 1024;

    // Events that the mixed burst leaves in the buffer. Without coalescing, the 8,192 events end
    // at the cap after 14 evictions of 512 events. In the 5-event cycle, a HOVER_MOVE follows a
    // HOVER_MOVE at a full buffer 7 times (zero-based indexes 1,024, 2,049, 3,074, 4,099, 5,124,
    // 6,149 and 7,174). Each of them replaces the tail, so the buffer ends 7 events below the cap.
    private static final long MIXED_BURST_DRAINED_EVENT_COUNT = 1_017L;

    // Pairs of events from two streams that follow the buffer fill. Four pairs put more than one
    // event of each stream behind the point where the buffer reaches its cap.
    private static final int INTERLEAVED_MOVE_PAIR_COUNT = 4;

    // Events with history that stay below the buffer cap, so that all of them survive.
    private static final int HISTORY_EVENT_COUNT_BELOW_CAP = 8;

    // 1.5 times the buffer cap of events that cannot coalesce: the buffer fills, evicts its
    // oldest 512 events once and fills again.
    private static final int HISTORY_EVENT_COUNT_WITH_EVICTION = 1_536;

    // Events that repeat the action of the buffer tail at the cap: each of them replaces the tail.
    private static final int HISTORY_EVENT_COUNT_COALESCED = 3;
    // Idle paused duration (> 2,000 ms shared background wait budget) simulating a translucent
    // dialog, PiP, or split-screen state before surfaceDestroyed and onSaveInstanceState arrive.
    private static final long IDLE_PAUSE_DURATION_MS = 2_500L;

    // Matches kSavedStateTestPayloadBytes and kSavedStateFillByte in gameactivity_test.cpp.
    private static final int EXPECTED_SAVED_STATE_BYTES = 64;
    private static final byte EXPECTED_SAVED_STATE_FILL_BYTE = 0x5A;

    // A UI-thread call that does not wait for the native thread returns within a few
    // milliseconds. 500 ms tolerates a busy device and is 4x below the 2,000 ms wait bounds.
    private static final long NON_WAITING_UI_CALL_MAX_MS = 500L;

    // Synchronization timeouts for test harness setup and teardown.
    private static final int NATIVE_READY_TIMEOUT_MS = 5_000;
    private static final int NATIVE_STALL_START_TIMEOUT_MS = 2_000;
    private static final int NATIVE_STALL_COMPLETION_TIMEOUT_MS = 10_000;
    private static final int NATIVE_DESTROY_EXIT_TIMEOUT_MS = 5_000;
    private static final long WATCHDOG_JOIN_TIMEOUT_MS = 2_000L;

    // Deterministic text payload used to verify OwnedGameTextInputState copies.
    private static final String EXPECTED_TEXT_INPUT_PROBE = "text-input-probe";

    @Before
    public void setUp() {
        TestGameActivity.resetNativeTestState();
        TestGameActivity.resetUiBlockMetrics();
    }

    @After
    public void tearDown() {
        TestGameActivity.abortNativeStall();
        TestGameActivity.releaseNativeDestroyGate();
        TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS);
        TestGameActivity.resetNativeTestState();
        TestGameActivity.resetUiBlockMetrics();
    }

    @Test
    public void backgroundTransition_whenNativeThreadStalled_doesNotBlockUiThreadPastAnrBudget()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog watchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                watchdog.start();
                try {
                    // Drives onPause -> surfaceDestroyed -> onStop -> onSaveInstanceState on UI
                    // thread.
                    scenario.moveToState(Lifecycle.State.CREATED);
                } finally {
                    watchdog.stopAndJoin();
                }

                long blockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();

                // When UI-thread waits are bounded (< 3,500 ms), the native thread is still inside
                // its 6,500 ms stall touching app->window and will subsequently process
                // APP_CMD_TERM_WINDOW and APP_CMD_SAVE_STATE; wait off the UI thread to verify zero
                // UAF/SIGSEGV crashes.
                assertTrue("Native stall and post-stall lifecycle commands did not finish cleanly",
                        TestGameActivity.waitForNativeStallCompletion(
                                NATIVE_STALL_COMPLETION_TIMEOUT_MS));
                InstrumentationRegistry.getInstrumentation().waitForIdleSync();

                assertTrue(
                        "Expected native stall loop to inspect non-null ANativeWindow dimensions",
                        TestGameActivity.getWindowQueriesDuringStall() > 0);
                assertTrue("Expected onPause to run", TestGameActivity.wasOnPauseCalled());
                assertTrue("Expected surfaceDestroyed to run during background transition",
                        TestGameActivity.wasSurfaceDestroyedCalled());
                assertTrue("Expected onSaveInstanceState to run during background transition",
                        TestGameActivity.wasOnSaveInstanceStateCalled());
                assertNull("Expected null saved state when background wait budget is exhausted",
                        TestGameActivity.getLastSavedNativeState());
                assertTrue("Expected onStop to run", TestGameActivity.wasOnStopCalled());

                assertTrue("UI thread blocked during background transition for " + blockedMs
                                + " ms (expected [" + MIN_STALLED_LIFECYCLE_WAIT_MS + ", "
                                + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + ") ms, ANR threshold "
                                + ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS
                                + " ms, watchdogUnblocked=" + watchdog.wasTriggered() + ")",
                        blockedMs >= MIN_STALLED_LIFECYCLE_WAIT_MS
                                && blockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS
                                && !watchdog.wasTriggered());
            } finally {
                TestGameActivity.abortNativeStall();
            }
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void idlePauseExceedingBudget_whenLaterStopped_preservesSavedStateAndWindowTeardown()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            TestGameActivity.resetUiBlockMetrics();
            // Pause while the native thread is responsive, then sit idle in STARTED past the
            // 2,000 ms background wait budget (translucent dialog / PiP / split-screen).
            scenario.moveToState(Lifecycle.State.STARTED);
            assertTrue("Expected onPause to run", TestGameActivity.wasOnPauseCalled());

            Thread.sleep(IDLE_PAUSE_DURATION_MS);

            // Moving to CREATED runs onStop, onSaveInstanceState, and surfaceDestroyed;
            // cumulative wait accounting must leave the full remaining budget intact rather than
            // starving to 0.
            scenario.moveToState(Lifecycle.State.CREATED);
            InstrumentationRegistry.getInstrumentation().waitForIdleSync();

            assertTrue("Expected surfaceDestroyed to run during stop",
                    TestGameActivity.wasSurfaceDestroyedCalled());
            assertTrue("Expected onStop to run", TestGameActivity.wasOnStopCalled());
            assertFalse("Expected APP_CMD_TERM_WINDOW to complete before stop finished",
                    TestGameActivity.hasNativeWindow());

            byte[] savedState = TestGameActivity.getLastSavedNativeState();
            assertNotNull("Expected native savedState to be preserved after > 2 s idle pause",
                    savedState);
            assertEquals("Unexpected native savedState length", EXPECTED_SAVED_STATE_BYTES,
                    savedState.length);
            for (byte b : savedState) {
                assertEquals(EXPECTED_SAVED_STATE_FILL_BYTE, b);
            }

            long blockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
            assertTrue("UI thread blocked unexpectedly long (" + blockedMs + " ms)",
                    blockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS);
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void onDestroy_whenNativeDestroyPostsSyncWorkToUiThread_doesNotDeadlock() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            TestGameActivity.resetUiBlockMetrics();
            TestGameActivity.configureDestroySyncUiWork(true, DESTROY_UI_CALLBACK_LATCH_TIMEOUT_MS);

            scenario.moveToState(Lifecycle.State.DESTROYED);

            // Ensure the queued runOnUiThread callback has a chance to run once onDestroy returns
            // and wait for android_main to exit cleanly without UAF.
            InstrumentationRegistry.getInstrumentation().waitForIdleSync();
            assertTrue("Native thread did not exit cleanly after APP_CMD_DESTROY",
                    TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));

            long blockedMs = TestGameActivity.getLastOnDestroyBlockedMs();
            boolean uiWorkCompletedInTime = TestGameActivity.didNativeDestroyUiWorkComplete();

            assertTrue("UI thread blocked in onDestroy for " + blockedMs + " ms (budget < "
                            + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + " ms, ANR threshold "
                            + ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS
                            + " ms, syncUiCallbackCompleted=" + uiWorkCompletedInTime + ")",
                    blockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS && uiWorkCompletedInTime);
        }
    }

    @Test
    public void onDestroyTimeout_nativeThreadAccessingGameTextInput_doesNotCrash() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            // Verify active Activity GameTextInput state copies cleanly both before and after text
            // state updates (OwnedGameTextInputState copy path).
            assertTrue("Expected initial active GameTextInput state probe to succeed",
                    TestGameActivity.probeActiveGameTextInputState(""));
            scenario.onActivity(activity
                    -> activity.stateChanged(new State(EXPECTED_TEXT_INPUT_PROBE, 0,
                                                     EXPECTED_TEXT_INPUT_PROBE.length(), -1, -1),
                            false));
            assertTrue("Expected updated active GameTextInput state probe to return copied text",
                    TestGameActivity.probeActiveGameTextInputState(EXPECTED_TEXT_INPUT_PROBE));

            TestGameActivity.resetUiBlockMetrics();
            TestGameActivity.configureDestroyTextInputProbe(true, EXPECTED_TEXT_INPUT_PROBE);
            try {
                // Native APP_CMD_DESTROY blocks on the destroy gate, forcing onDestroy to time out
                // after 2,000 ms and return while the native thread is still running.
                scenario.moveToState(Lifecycle.State.DESTROYED);

                assertTrue("Native APP_CMD_DESTROY handler did not enter the destroy gate",
                        TestGameActivity.waitForNativeDestroyGateEntered(NATIVE_READY_TIMEOUT_MS));

                long blockedMs = TestGameActivity.getLastOnDestroyBlockedMs();
                assertTrue("UI thread blocked in onDestroy for " + blockedMs + " ms (expected < "
                                + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + " ms)",
                        blockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS);

                // Release the native thread only after Java onDestroy() has returned, then verify
                // GameTextInput handle, IME insets, and state reads succeed cleanly.
                TestGameActivity.releaseNativeDestroyGate();
                assertTrue("Native thread did not exit cleanly after destroy gate release",
                        TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
                assertTrue("Expected GameTextInput access on native thread after onDestroy"
                                + " timeout to succeed without null handle or UAF",
                        TestGameActivity.didDestroyTextInputProbeSucceed());
            } finally {
                TestGameActivity.releaseNativeDestroyGate();
            }
        }
    }

    @Test
    public void recreate_afterTimedOutDestroy_serializesAndroidMainWithoutUiDeadlock() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            assertEquals("Expected first generation to enter android_main once", 1,
                    TestGameActivity.getAndroidMainGenerationsEntered());

            TestGameActivity.resetUiBlockMetrics();
            // Force generation 1's APP_CMD_DESTROY to post synchronous UI-thread work so
            // onDestroy times out after 2,000 ms while generation 1 is still inside android_main.
            TestGameActivity.configureDestroySyncUiWork(true, DESTROY_UI_CALLBACK_LATCH_TIMEOUT_MS);

            scenario.recreate();

            // Wait for the UI thread to run generation 1's posted cleanup runnable and for
            // generation 2 to enter android_main and reach resumed window-ready state.
            InstrumentationRegistry.getInstrumentation().waitForIdleSync();
            assertTrue("Recreated generation 2 did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeGenerationWindowReady(
                            2, NATIVE_READY_TIMEOUT_MS));

            long destroyBlockedMs = TestGameActivity.getLastOnDestroyBlockedMs();
            assertTrue("UI thread blocked in onDestroy during recreate for " + destroyBlockedMs
                            + " ms (expected < " + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + " ms)",
                    destroyBlockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS);
            assertTrue(
                    "Expected generation 1 sync UI cleanup callback to complete without deadlock",
                    TestGameActivity.didNativeDestroyUiWorkComplete());
            assertTrue("Expected at least 2 android_main generations to enter (actual="
                            + TestGameActivity.getAndroidMainGenerationsEntered() + ")",
                    TestGameActivity.getAndroidMainGenerationsEntered() >= 2);
            assertEquals("Expected android_main generations to serialize without overlap", 1,
                    TestGameActivity.getMaxConcurrentAndroidMain());
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void queuedGeneration_destroyedBeforeEnteringMain_skipsAndroidMain()
            throws InterruptedException {
        try {
            try (ActivityScenario<TestGameActivity> gen1 =
                            ActivityScenario.launch(TestGameActivity.class)) {
                assertTrue("Generation 1 did not reach resumed window-ready state",
                        TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
                assertEquals("Expected generation 1 to enter android_main once", 1,
                        TestGameActivity.getAndroidMainGenerationsEntered());

                // Hold generation 1 inside APP_CMD_DESTROY while android_main is still active so
                // its onDestroy times out after 2,000 ms.
                TestGameActivity.configureDestroyGate(true);
                gen1.moveToState(Lifecycle.State.DESTROYED);
                assertTrue("Generation 1 APP_CMD_DESTROY did not enter destroy gate",
                        TestGameActivity.waitForNativeDestroyGateEntered(NATIVE_READY_TIMEOUT_MS));
            }

            // While generation 1 still holds the android_main slot, create and destroy generation 2
            // so its native thread wakes on destroyPending and skips android_main immediately.
            try (ActivityScenario<TestGameActivity> gen2 =
                            ActivityScenario.launch(TestGameActivity.class)) {
                TestGameActivity.resetUiBlockMetrics();
                gen2.moveToState(Lifecycle.State.DESTROYED);
            }

            assertTrue("Expected generation 2 onDestroy to run",
                    TestGameActivity.wasOnDestroyCalled());
            long gen2DestroyBlockedMs = TestGameActivity.getLastOnDestroyBlockedMs();
            assertTrue("Generation 2 onDestroy blocked for " + gen2DestroyBlockedMs
                            + " ms while generation 1 held android_main (expected < "
                            + NON_WAITING_UI_CALL_MAX_MS + " ms)",
                    gen2DestroyBlockedMs < NON_WAITING_UI_CALL_MAX_MS);
            assertEquals("Destroyed queued generation must skip android_main", 1,
                    TestGameActivity.getAndroidMainGenerationsEntered());

            // Release generation 1 and verify its native thread exits cleanly.
            TestGameActivity.releaseNativeDestroyGate();
            assertTrue("Generation 1 native thread did not exit after gate release",
                    TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));

            assertEquals("Destroyed queued generation must skip android_main", 1,
                    TestGameActivity.getAndroidMainGenerationsEntered());
        } finally {
            TestGameActivity.releaseNativeDestroyGate();
        }
    }

    @Test
    public void surfaceDestroyed_afterNativeMainReturnedWithWindowSet_returnsPromptly()
            throws InterruptedException {
        ActivityScenario<TestGameActivity> scenario =
                ActivityScenario.launch(TestGameActivity.class);
        boolean uiThreadHung = false;
        try {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);

            TestGameActivity.requestNativeMainReturn();
            assertTrue("android_main did not return on request",
                    TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
            assertTrue("Expected android_main to return with its window still set",
                    TestGameActivity.didNativeMainReturnWithWindow());

            // A UI callback that has not returned after the ANR threshold counts as hung.
            long blockedMs = activityRef.get().setSurfaceViewVisibleOnUiThread(
                    false, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS);
            uiThreadHung = blockedMs < 0;

            assertFalse("Surface destroy did not return within "
                            + ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS
                            + " ms after android_main had returned",
                    uiThreadHung);
            assertTrue("Expected surfaceDestroyed to run when the SurfaceView was hidden",
                    TestGameActivity.wasSurfaceDestroyedCalled());
            assertTrue("Surface destroy blocked the UI thread for " + blockedMs
                            + " ms after android_main had returned (expected < "
                            + NON_WAITING_UI_CALL_MAX_MS + " ms)",
                    blockedMs < NON_WAITING_UI_CALL_MAX_MS);
        } finally {
            // Closing the scenario needs the UI thread. If that thread is still inside the
            // surface destroy, a close would block this test forever instead of failing it.
            if (!uiThreadHung) {
                scenario.close();
            }
        }
    }

    @Test
    public void surfaceDestroyedBeforeNativeReadsItsInit_cancelsItsCommandsWithoutWaiting()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            // Remove the first surface while the native thread still reads commands, so that the
            // stalled thread has no window.
            long firstDestroyBlockedMs = activity.setSurfaceViewVisibleOnUiThread(
                    false, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS);
            assertTrue("Destroy of the first surface did not return", firstDestroyBlockedMs >= 0);
            assertFalse("Expected APP_CMD_TERM_WINDOW to clear the native window",
                    TestGameActivity.hasNativeWindow());

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            long destroyBlockedMs;
            try {
                // Second surface: its init, resize and redraw commands stay unread.
                assertTrue("The platform did not report the second surface",
                        activity.showSurfaceWithBufferDivisorOnUiThread(
                                2, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
                destroyBlockedMs = activity.setSurfaceViewVisibleOnUiThread(
                        false, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS);
                // Third surface: the native thread must adopt this one after the stall.
                assertTrue("The platform did not report the third surface",
                        activity.showSurfaceWithBufferDivisorOnUiThread(
                                4, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
            } finally {
                TestGameActivity.abortNativeStall();
            }
            assertTrue("Native stall and post-stall commands did not finish cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));

            assertTrue("Destroy of a surface with an unread init blocked the UI thread for "
                            + destroyBlockedMs + " ms (expected 0 <= block < "
                            + NON_WAITING_UI_CALL_MAX_MS + " ms)",
                    destroyBlockedMs >= 0 && destroyBlockedMs < NON_WAITING_UI_CALL_MAX_MS);

            TestGameActivity.WindowCommandCounts counts = TestGameActivity.getWindowCommandCounts();
            assertEquals("Expected APP_CMD_INIT_WINDOW for the third surface only: " + counts, 1,
                    counts.init);
            assertEquals("Expected no APP_CMD_TERM_WINDOW for the cancelled surface: " + counts, 0,
                    counts.term);
            assertEquals("Expected no init, resize or redraw command without a window: " + counts,
                    0, counts.withNullWindow);
            assertTrue("Expected resize and redraw commands after the init of the third surface: "
                            + counts,
                    counts.resizedSinceInit >= 1 && counts.redrawNeededSinceInit >= 1);
            assertTrue("Expected the native thread to hold the third surface",
                    TestGameActivity.hasNativeWindow());
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void foregroundTransitionWhileStalled_doesNotWaitOrResetBackgroundBudget()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            MULTI_TRANSITION_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog watchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                watchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.CREATED);
                } finally {
                    watchdog.stopAndJoin();
                }
                long firstBgBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("First stalled background wait took " + firstBgBlockedMs
                                + " ms (expected [" + MIN_STALLED_LIFECYCLE_WAIT_MS + ", "
                                + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + ") ms, watchdogUnblocked="
                                + watchdog.wasTriggered() + ")",
                        firstBgBlockedMs >= MIN_STALLED_LIFECYCLE_WAIT_MS
                                && firstBgBlockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS
                                && !watchdog.wasTriggered());

                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog fgWatchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                fgWatchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.RESUMED);
                } finally {
                    fgWatchdog.stopAndJoin();
                }
                long fgBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("Expected onStart to run", TestGameActivity.wasOnStartCalled());
                assertTrue("Expected onResume to run", TestGameActivity.wasOnResumeCalled());
                assertTrue("Foreground transition blocked UI thread for " + fgBlockedMs
                                + " ms (expected < " + NON_WAITING_UI_CALL_MAX_MS
                                + " ms, watchdogUnblocked=" + fgWatchdog.wasTriggered() + ")",
                        fgBlockedMs < NON_WAITING_UI_CALL_MAX_MS && !fgWatchdog.wasTriggered());

                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog secondWatchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                secondWatchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.CREATED);
                } finally {
                    secondWatchdog.stopAndJoin();
                }
                long secondBgBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("Expected onPause to run on second background transition",
                        TestGameActivity.wasOnPauseCalled());
                assertTrue("Expected onStop to run on second background transition",
                        TestGameActivity.wasOnStopCalled());
                assertTrue("Second background transition while still stalled blocked for "
                                + secondBgBlockedMs + " ms (expected < "
                                + NON_WAITING_UI_CALL_MAX_MS + " ms, watchdogUnblocked="
                                + secondWatchdog.wasTriggered() + ")",
                        secondBgBlockedMs < NON_WAITING_UI_CALL_MAX_MS
                                && !secondWatchdog.wasTriggered());

                assertFalse("Expected native stall to stay active across both transitions",
                        TestGameActivity.waitForNativeStallCompletion(0));
            } finally {
                TestGameActivity.abortNativeStall();
            }

            assertTrue("Native stall and queued lifecycle commands did not finish cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));

            // Return to foreground once caught up so the synchronous reset restores the budget.
            scenario.moveToState(Lifecycle.State.RESUMED);
            assertTrue("Native game thread did not recover resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            assertTrue("Native game thread did not enter second simulated stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog postResetWatchdog =
                        new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                postResetWatchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.CREATED);
                } finally {
                    postResetWatchdog.stopAndJoin();
                }
                long postResetBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("Post-reset background wait took " + postResetBlockedMs
                                + " ms (expected [" + MIN_STALLED_LIFECYCLE_WAIT_MS + ", "
                                + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + ") ms, watchdogUnblocked="
                                + postResetWatchdog.wasTriggered() + ")",
                        postResetBlockedMs >= MIN_STALLED_LIFECYCLE_WAIT_MS
                                && postResetBlockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS
                                && !postResetWatchdog.wasTriggered());
            } finally {
                TestGameActivity.abortNativeStall();
            }
            assertTrue("Second native stall did not finish cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void backgroundWaitBudget_resetsAfterStalledNativeThreadCatchesUp()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            MULTI_TRANSITION_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog watchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                watchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.CREATED);
                } finally {
                    watchdog.stopAndJoin();
                }
                long firstBgBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("First stalled background wait took " + firstBgBlockedMs
                                + " ms (expected [" + MIN_STALLED_LIFECYCLE_WAIT_MS + ", "
                                + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + ") ms, watchdogUnblocked="
                                + watchdog.wasTriggered() + ")",
                        firstBgBlockedMs >= MIN_STALLED_LIFECYCLE_WAIT_MS
                                && firstBgBlockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS
                                && !watchdog.wasTriggered());

                int surfaceChangedBefore = TestGameActivity.getSurfaceChangedCount();
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog fgWatchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                fgWatchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.RESUMED);
                    assertTrue("Expected surfaceChanged while native thread remained stalled",
                            TestGameActivity.waitForSurfaceChangedAfter(
                                    surfaceChangedBefore, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
                } finally {
                    fgWatchdog.stopAndJoin();
                }
                long fgBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("Expected onStart to run", TestGameActivity.wasOnStartCalled());
                assertTrue("Expected onResume to run", TestGameActivity.wasOnResumeCalled());
                assertTrue("Foreground transition blocked UI thread for " + fgBlockedMs
                                + " ms (expected < " + NON_WAITING_UI_CALL_MAX_MS
                                + " ms, watchdogUnblocked=" + fgWatchdog.wasTriggered() + ")",
                        fgBlockedMs < NON_WAITING_UI_CALL_MAX_MS && !fgWatchdog.wasTriggered());
                assertFalse("Expected native stall to stay active when foreground callbacks queued",
                        TestGameActivity.waitForNativeStallCompletion(0));
            } finally {
                TestGameActivity.abortNativeStall();
            }

            // Native thread drains queued sync commands and applies the deferred budget reset.
            assertTrue("Native stall and queued lifecycle commands did not finish cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));
            assertTrue("Native game thread did not recover resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            assertTrue("Native game thread did not enter second simulated stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog postCatchupWatchdog =
                        new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                postCatchupWatchdog.start();
                try {
                    scenario.moveToState(Lifecycle.State.CREATED);
                } finally {
                    postCatchupWatchdog.stopAndJoin();
                }
                long postCatchupBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                assertTrue("Post-catchup background wait took " + postCatchupBlockedMs
                                + " ms (expected [" + MIN_STALLED_LIFECYCLE_WAIT_MS + ", "
                                + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS + ") ms, watchdogUnblocked="
                                + postCatchupWatchdog.wasTriggered() + ")",
                        postCatchupBlockedMs >= MIN_STALLED_LIFECYCLE_WAIT_MS
                                && postCatchupBlockedMs < MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS
                                && !postCatchupWatchdog.wasTriggered());
            } finally {
                TestGameActivity.abortNativeStall();
            }
            assertTrue("Second native stall did not finish cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void surfaceDestroyedBeforeNativeReadsItsInit_withNoReplacement_returnsWithoutBlocking()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            // Remove the first surface while responsive so the stalled thread starts with no
            // window.
            long firstDestroyBlockedMs = activity.setSurfaceViewVisibleOnUiThread(
                    false, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS);
            assertTrue("Destroy of the first surface did not return", firstDestroyBlockedMs >= 0);
            assertFalse("Expected APP_CMD_TERM_WINDOW to clear the native window",
                    TestGameActivity.hasNativeWindow());
            InstrumentationRegistry.getInstrumentation().waitForIdleSync();

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            long destroyBlockedMs;
            try {
                // Queue and cancel a single surface with no replacement so dropping its commands
                // leaves the command pipe empty.
                assertTrue("The platform did not report the second surface",
                        activity.showSurfaceWithBufferDivisorOnUiThread(
                                2, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
                destroyBlockedMs = activity.setSurfaceViewVisibleOnUiThread(
                        false, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS);
            } finally {
                TestGameActivity.abortNativeStall();
            }

            assertTrue("Native thread blocked instead of returning on empty pipe after drop",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));

            assertTrue("Destroy of a surface with an unread init blocked the UI thread for "
                            + destroyBlockedMs + " ms (expected 0 <= block < "
                            + NON_WAITING_UI_CALL_MAX_MS + " ms)",
                    destroyBlockedMs >= 0 && destroyBlockedMs < NON_WAITING_UI_CALL_MAX_MS);

            TestGameActivity.WindowCommandCounts counts = TestGameActivity.getWindowCommandCounts();
            assertEquals("Expected no APP_CMD_INIT_WINDOW delivery: " + counts, 0, counts.init);
            assertEquals("Expected no APP_CMD_TERM_WINDOW delivery: " + counts, 0, counts.term);
            assertEquals("Expected no APP_CMD_WINDOW_RESIZED delivery: " + counts, 0,
                    counts.resized);
            assertEquals("Expected no APP_CMD_WINDOW_REDRAW_NEEDED delivery: " + counts, 0,
                    counts.redrawNeeded);
            assertEquals("Expected no command with a null window: " + counts, 0,
                    counts.withNullWindow);
            assertFalse("Expected native window to remain null",
                    TestGameActivity.hasNativeWindow());

            // Confirm the native looper stays responsive by attaching a new surface afterwards.
            assertTrue("The platform did not report the recovery surface",
                    activity.showSurfaceWithBufferDivisorOnUiThread(
                            4, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
            assertTrue("Native game thread did not adopt recovery surface after empty-pipe drop",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            assertTrue("Expected the native thread to hold the recovery surface",
                    TestGameActivity.hasNativeWindow());
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void touchBurst_whenNativeThreadStalled_doesNotBlockUiThreadOnPipeWrite()
            throws InterruptedException {
        runInputBurstUnderStall(TOUCH_BURST_EVENT_COUNT, false, MOTION_EVENT_BUFFER_CAP);
    }

    @Test
    public void mixedPointerAndHoverBurst_atInputCap_doesNotBlockUiThread()
            throws InterruptedException {
        runInputBurstUnderStall(MIXED_BURST_EVENT_COUNT, true, MIXED_BURST_DRAINED_EVENT_COUNT);
    }

    @Test
    public void keyBurst_atInputCap_evictsOldestHalfAndKeepsNewest() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            final AtomicInteger acceptedCount = new AtomicInteger(0);
            runOnUiThreadDuringNativeStall(() -> {
                acceptedCount.set(activity.dispatchKeyBurstOnUiThread(KEY_BURST_EVENT_COUNT));
            });

            assertEquals("Expected all key events to pass the key filter", KEY_BURST_EVENT_COUNT,
                    acceptedCount.get());
            assertEquals("Expected key buffer to drain at cap after bulk-half eviction",
                    KEY_EVENT_BUFFER_CAP, TestGameActivity.getDrainedKeyEventCount());
            assertEquals("Expected newest key event to survive eviction", KeyEvent.KEYCODE_Z,
                    TestGameActivity.getLastKeyCode());
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void keyRepeats_atInputCap_areDroppedWithoutEvictingEarlierKeyTransitions() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            final int nonRepeatFillCount = (int) KEY_EVENT_BUFFER_CAP - 1;
            final int totalDispatched = 1 + nonRepeatFillCount + KEY_REPEAT_BURST_OVERFLOW_COUNT;
            final AtomicInteger acceptedCount = new AtomicInteger(0);
            runOnUiThreadDuringNativeStall(() -> {
                acceptedCount.set(activity.dispatchKeyTransitionAndRepeatBurstOnUiThread(
                        nonRepeatFillCount, KEY_REPEAT_BURST_OVERFLOW_COUNT));
            });

            assertEquals("Expected all key callbacks to return true", totalDispatched,
                    acceptedCount.get());
            assertEquals("Expected key buffer to stay at cap without evicting transitions",
                    KEY_EVENT_BUFFER_CAP, TestGameActivity.getDrainedKeyEventCount());
            assertEquals("Expected slot 0 key-up transition to survive auto-repeat burst",
                    KeyEvent.KEYCODE_A, TestGameActivity.getFirstDrainedKeyCode());
            assertEquals("Expected auto-repeat events to be dropped at cap", KeyEvent.KEYCODE_B,
                    TestGameActivity.getLastKeyCode());
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void commandPipeSaturation_returnsFalseWithoutBlockingUiThread()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            final AtomicInteger writtenBeforeFull = new AtomicInteger(-1);
            final long blockedMs;
            final boolean watchdogTriggered;
            try {
                TestGameActivity.resetUiBlockMetrics();
                UiStallWatchdog watchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                watchdog.start();
                try {
                    InstrumentationRegistry.getInstrumentation().runOnMainSync(() -> {
                        writtenBeforeFull.set(
                                activity.saturateCommandPipeOnUiThread(MAX_PIPE_SATURATION_WRITES));
                    });
                } finally {
                    watchdog.stopAndJoin();
                }
                blockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                watchdogTriggered = watchdog.wasTriggered();
            } finally {
                TestGameActivity.abortNativeStall();
            }

            // Wait for the native thread to drain all written bytes before teardown writes
            // APP_CMD_DESTROY.
            assertTrue("Native stall and saturated command pipe did not drain cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));

            assertTrue("Expected android_app_write_cmd to return false once pipe filled (result="
                            + writtenBeforeFull.get() + ")",
                    writtenBeforeFull.get() > 0);
            assertTrue("UI thread blocked saturating command pipe for " + blockedMs
                            + " ms (budget < " + MAX_TOUCH_BURST_UI_BLOCK_BUDGET_MS
                            + " ms, ANR threshold " + ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS
                            + " ms, watchdogUnblocked=" + watchdogTriggered + ")",
                    blockedMs < MAX_TOUCH_BURST_UI_BLOCK_BUDGET_MS && !watchdogTriggered);
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void surfaceRecreatedDuringNativeStall_deliversResizeAndRedrawForNewSurface()
            throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                // The native thread holds the first surface. A resize and a redraw command for
                // that surface stay unread.
                assertTrue("The platform did not report the resize of the first surface",
                        activity.showSurfaceWithBufferDivisorOnUiThread(
                                2, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
                // This destroy waits for the stalled thread until the 2,000 ms budget ends.
                long destroyBlockedMs = activity.setSurfaceViewVisibleOnUiThread(
                        false, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS);
                assertTrue("Destroy of the first surface did not return", destroyBlockedMs >= 0);
                assertTrue("The platform did not report the second surface",
                        activity.showSurfaceWithBufferDivisorOnUiThread(
                                4, ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS));
            } finally {
                TestGameActivity.abortNativeStall();
            }
            assertTrue("Native stall and post-stall commands did not finish cleanly",
                    TestGameActivity.waitForNativeStallCompletion(
                            NATIVE_STALL_COMPLETION_TIMEOUT_MS));

            TestGameActivity.WindowCommandCounts counts = TestGameActivity.getWindowCommandCounts();
            assertEquals("Expected APP_CMD_TERM_WINDOW for the first surface: " + counts, 1,
                    counts.term);
            assertEquals("Expected APP_CMD_INIT_WINDOW for the second surface: " + counts, 1,
                    counts.init);
            assertEquals("Expected no init, resize or redraw command without a window: " + counts,
                    0, counts.withNullWindow);
            assertTrue("Expected the resize and redraw commands of the first surface before the"
                            + " init of the second surface: " + counts,
                    counts.resized > counts.resizedSinceInit
                            && counts.redrawNeeded > counts.redrawNeededSinceInit);
            assertTrue("Expected resize and redraw commands after the init of the second surface: "
                            + counts,
                    counts.resizedSinceInit >= 1 && counts.redrawNeededSinceInit >= 1);
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void interleavedMovesAtInputCap_keepNewestSampleOfEachStream() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            final TestGameActivity.MoveStream stream =
                    new TestGameActivity.MoveStream(1, InputDevice.SOURCE_TOUCHSCREEN, 0, 0);
            assertNewestSampleOfBothStreamsKept(activity, "device", stream,
                    new TestGameActivity.MoveStream(2, InputDevice.SOURCE_TOUCHSCREEN, 0, 0));
            // default_motion_filter tests (source & SOURCE_TOUCHSCREEN) != 0, which matches
            // SOURCE_STYLUS via shared SOURCE_CLASS_POINTER (0x0002).
            assertNewestSampleOfBothStreamsKept(activity, "source", stream,
                    new TestGameActivity.MoveStream(1, InputDevice.SOURCE_STYLUS, 0, 0));
            assertNewestSampleOfBothStreamsKept(activity, "button state", stream,
                    new TestGameActivity.MoveStream(1, InputDevice.SOURCE_TOUCHSCREEN,
                            MotionEvent.BUTTON_STYLUS_PRIMARY, 0));
            assertNewestSampleOfBothStreamsKept(activity, "pointer id", stream,
                    new TestGameActivity.MoveStream(1, InputDevice.SOURCE_TOUCHSCREEN, 0, 1));
            assertNewestSampleOfBothStreamsKept(activity, "tool type",
                    new TestGameActivity.MoveStream(
                            1, InputDevice.SOURCE_STYLUS, 0, 0, MotionEvent.TOOL_TYPE_STYLUS),
                    new TestGameActivity.MoveStream(
                            1, InputDevice.SOURCE_STYLUS, 0, 0, MotionEvent.TOOL_TYPE_ERASER));
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    @Test
    public void movesWithHistory_bufferedDuringNativeStall_keepTheirHistory() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));
            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);
            final TestGameActivity activity = activityRef.get();

            // Below the cap, the glue copies each event into the buffer and keeps it.
            runOnUiThreadDuringNativeStall(() -> {
                activity.dispatchMovesWithHistoryOnUiThread(HISTORY_EVENT_COUNT_BELOW_CAP, 0);
            });
            assertDrainedHistory("below the cap", HISTORY_EVENT_COUNT_BELOW_CAP, 0,
                    HISTORY_EVENT_COUNT_BELOW_CAP - 1);

            // At the cap, the glue evicts the oldest events with their history, and each of the
            // last events replaces the buffer tail.
            runOnUiThreadDuringNativeStall(() -> {
                activity.dispatchMovesWithHistoryOnUiThread(
                        HISTORY_EVENT_COUNT_WITH_EVICTION, HISTORY_EVENT_COUNT_COALESCED);
            });
            assertDrainedHistory("at the cap", MOTION_EVENT_BUFFER_CAP,
                    HISTORY_EVENT_COUNT_WITH_EVICTION - MOTION_EVENT_BUFFER_CAP,
                    HISTORY_EVENT_COUNT_WITH_EVICTION + HISTORY_EVENT_COUNT_COALESCED - 1);
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    /** Runs action on the UI thread during a native stall, then lets the native thread drain. */
    private static void runOnUiThreadDuringNativeStall(Runnable action) {
        assertTrue("Native game thread did not enter simulated heavy frame stall",
                TestGameActivity.startNativeLoopStall(
                        NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
        try {
            InstrumentationRegistry.getInstrumentation().runOnMainSync(action);
        } finally {
            TestGameActivity.abortNativeStall();
        }
        assertTrue("Native stall and post-stall input buffer drain did not finish cleanly",
                TestGameActivity.waitForNativeStallCompletion(NATIVE_STALL_COMPLETION_TIMEOUT_MS));
    }

    /**
     * Fills the motion buffer to its cap with moves of streamA during a native stall, then
     * interleaves moves of both streams, and checks that the native thread drains the newest
     * sample of each stream.
     */
    private static void assertNewestSampleOfBothStreamsKept(TestGameActivity activity,
            String difference, TestGameActivity.MoveStream streamA,
            TestGameActivity.MoveStream streamB) {
        runOnUiThreadDuringNativeStall(() -> {
            activity.dispatchInterleavedMoveStreamsOnUiThread(
                    streamA, streamB, (int) MOTION_EVENT_BUFFER_CAP, INTERLEAVED_MOVE_PAIR_COUNT);
        });

        // The X coordinate of an event is its position in the dispatched sequence. The last pair
        // holds the newest event of each stream.
        float newestOfStreamB = MOTION_EVENT_BUFFER_CAP + 2 * INTERLEAVED_MOVE_PAIR_COUNT - 1;
        float newestOfStreamA = newestOfStreamB - 1;
        assertEquals("Newest sample of the first stream (the streams differ in " + difference + ")",
                newestOfStreamA, TestGameActivity.getNewestDrainedMotionX(0), 0.0f);
        assertEquals(
                "Newest sample of the second stream (the streams differ in " + difference + ")",
                newestOfStreamB, TestGameActivity.getNewestDrainedMotionX(1), 0.0f);
    }

    /** Checks what the native thread found in the events that it drained after the stall. */
    private static void assertDrainedHistory(String phase, long expectedEventCount,
            long expectedFirstSequence, long expectedLastSequence) {
        TestGameActivity.MotionHistoryReport report = TestGameActivity.getMotionHistoryReport();
        assertEquals("Drained motion events " + phase, expectedEventCount,
                TestGameActivity.getDrainedMotionEventCount());
        assertEquals("Events with intact history " + phase + ": " + report, expectedEventCount,
                report.matching);
        assertEquals("Events with damaged history " + phase + ": " + report, 0, report.mismatching);
        assertEquals("Oldest drained event " + phase + ": " + report, expectedFirstSequence,
                report.firstSequence);
        assertEquals("Newest drained event " + phase + ": " + report, expectedLastSequence,
                report.lastSequence);
    }

    private void runInputBurstUnderStall(int eventCount, boolean mixedPointerAndHover,
            long expectedDrainedCount) throws InterruptedException {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            final AtomicReference<TestGameActivity> activityRef = new AtomicReference<>();
            scenario.onActivity(activityRef::set);

            assertTrue("Native game thread did not enter simulated heavy frame stall",
                    TestGameActivity.startNativeLoopStall(
                            NATIVE_GAME_LOOP_STALL_DURATION_MS, NATIVE_STALL_START_TIMEOUT_MS));
            try {
                TestGameActivity.resetUiBlockMetrics();
                final AtomicLong burstBlockedMs = new AtomicLong(0L);
                UiStallWatchdog watchdog = new UiStallWatchdog(WATCHDOG_ANR_PROOF_UNBLOCK_MS);
                watchdog.start();
                try {
                    InstrumentationRegistry.getInstrumentation().runOnMainSync(() -> {
                        TestGameActivity activity = activityRef.get();
                        long elapsedMs = mixedPointerAndHover
                                ? activity.dispatchMixedPointerAndHoverBurstOnUiThread(eventCount)
                                : activity.dispatchTouchBurstOnUiThread(eventCount);
                        burstBlockedMs.set(elapsedMs);
                    });
                } finally {
                    watchdog.stopAndJoin();
                }

                long blockedMs = burstBlockedMs.get();

                // Wait off the UI thread for the remaining native stall and subsequent input buffer
                // swap/cleanup to complete naturally without crashing.
                assertTrue("Native stall and post-stall input buffer drain did not finish cleanly",
                        TestGameActivity.waitForNativeStallCompletion(
                                NATIVE_STALL_COMPLETION_TIMEOUT_MS));
                InstrumentationRegistry.getInstrumentation().waitForIdleSync();

                assertTrue("UI thread blocked during " + eventCount
                                + "-event burst (mixed=" + mixedPointerAndHover + ") for "
                                + blockedMs + " ms (budget < " + MAX_TOUCH_BURST_UI_BLOCK_BUDGET_MS
                                + " ms, ANR threshold " + ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS
                                + " ms, watchdogUnblocked=" + watchdog.wasTriggered() + ")",
                        blockedMs < MAX_TOUCH_BURST_UI_BLOCK_BUDGET_MS && !watchdog.wasTriggered());

                assertEquals("Motion events drained after the native stall (mixed="
                                + mixedPointerAndHover + ")",
                        expectedDrainedCount, TestGameActivity.getDrainedMotionEventCount());
            } finally {
                TestGameActivity.abortNativeStall();
            }
        }
        assertTrue("Native thread did not exit after scenario close",
                TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS));
    }

    /**
     * Off-UI-thread watchdog that monitors cumulative UI-thread time spent inside {@link
     * TestGameActivity} callbacks. Once UI-thread freeze duration reaches {@code unblockAfterMs}
     * (proving an ANR), it aborts the simulated native stall so instrumentation fails cleanly with
     * an assertion instead of hanging TradeFed/Gradle.
     */
    private static final class UiStallWatchdog {
        private final long mUnblockAfterMs;
        private final AtomicBoolean mRunning = new AtomicBoolean(true);
        private final AtomicBoolean mTriggered = new AtomicBoolean(false);
        private final Thread mThread;

        UiStallWatchdog(long unblockAfterMs) {
            mUnblockAfterMs = unblockAfterMs;
            mThread = new Thread(() -> {
                while (mRunning.get()) {
                    long uiBlockedMs = TestGameActivity.getCurrentTotalUiBlockedMs();
                    if (uiBlockedMs >= mUnblockAfterMs) {
                        mTriggered.set(true);
                        TestGameActivity.abortNativeStall();
                        return;
                    }
                    try {
                        Thread.sleep(WATCHDOG_POLL_INTERVAL_MS);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return;
                    }
                }
            }, "GameActivityAnrWatchdog");
            mThread.setDaemon(true);
        }

        void start() {
            mThread.start();
        }

        void stopAndJoin() throws InterruptedException {
            mRunning.set(false);
            mThread.interrupt();
            mThread.join(WATCHDOG_JOIN_TIMEOUT_MS);
        }

        boolean wasTriggered() {
            return mTriggered.get();
        }
    }
}
