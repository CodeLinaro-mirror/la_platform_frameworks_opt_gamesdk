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

import androidx.lifecycle.Lifecycle;
import androidx.test.core.app.ActivityScenario;
import androidx.test.ext.junit.runners.AndroidJUnit4;
import androidx.test.platform.app.InstrumentationRegistry;
import com.google.androidgamesdk.gametextinput.State;
import java.util.concurrent.atomic.AtomicBoolean;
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
