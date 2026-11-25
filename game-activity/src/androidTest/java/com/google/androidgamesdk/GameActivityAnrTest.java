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

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import androidx.lifecycle.Lifecycle;
import androidx.test.core.app.ActivityScenario;
import androidx.test.ext.junit.runners.AndroidJUnit4;
import androidx.test.platform.app.InstrumentationRegistry;
import com.google.androidgamesdk.gametextinput.State;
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

    // Latch timeout for synchronous runOnUiThread work posted from APP_CMD_DESTROY; exceeds the
    // 5,000 ms ANR threshold to prove two-thread deadlock while escaping cleanly afterwards.
    private static final int DESTROY_UI_CALLBACK_LATCH_TIMEOUT_MS = 5_500;

    // Maximum acceptable cumulative UI-thread block budget across backgrounding or destroy, safely
    // under Android's 5,000 ms input-dispatch ANR threshold.
    private static final long MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS = 3_500L;

    // The glue waits at most 2,000 ms for the native thread to acknowledge APP_CMD_RESUME.
    // 3,000 ms adds 1,000 ms for UI-thread scheduling.
    private static final long LIFECYCLE_ACK_WAIT_MAX_MS = 3_000L;

    // A stalled native thread makes that wait last the full 2,000 ms, so a block shorter than
    // 1,500 ms means that the stall did not take effect.
    private static final long MIN_STALLED_LIFECYCLE_WAIT_MS = 1_500L;

    // Stall of the native APP_CMD_PAUSE handler. A wait without a working timeout lasts until the
    // stall ends: 1,000 ms more than LIFECYCLE_ACK_WAIT_MAX_MS and 1,000 ms less than the
    // 5,000 ms ANR threshold.
    private static final int NATIVE_PAUSE_HANDLER_STALL_MS = 4_000;

    // A UI-thread call that does not wait for the native thread returns within a few
    // milliseconds. 500 ms tolerates a busy device and is 4x below the 2,000 ms wait bounds.
    private static final long NON_WAITING_UI_CALL_MAX_MS = 500L;

    // Synchronization timeouts for test harness setup and teardown.
    private static final int NATIVE_READY_TIMEOUT_MS = 5_000;
    private static final int NATIVE_DESTROY_EXIT_TIMEOUT_MS = 5_000;

    // Deterministic text payload used to verify OwnedGameTextInputState copies.
    private static final String EXPECTED_TEXT_INPUT_PROBE = "text-input-probe";

    @Before
    public void setUp() {
        TestGameActivity.resetNativeTestState();
        TestGameActivity.resetUiBlockMetrics();
    }

    @After
    public void tearDown() {
        TestGameActivity.releaseNativeDestroyGate();
        TestGameActivity.waitForNativeMainExit(NATIVE_DESTROY_EXIT_TIMEOUT_MS);
        TestGameActivity.resetNativeTestState();
        TestGameActivity.resetUiBlockMetrics();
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

            assertTrue("UI thread blocked in onDestroy for " + blockedMs
                            + " ms (>= " + ANDROID_INPUT_DISPATCH_ANR_TIMEOUT_MS
                            + " ms ANR threshold; budget < " + MAX_LIFECYCLE_UI_BLOCK_BUDGET_MS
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
    public void onResume_whenNativeThreadStalledInPauseHandler_returnsWithinAckWaitBound() {
        try (ActivityScenario<TestGameActivity> scenario =
                        ActivityScenario.launch(TestGameActivity.class)) {
            assertTrue("Native game thread did not reach resumed window-ready state",
                    TestGameActivity.waitForNativeWindowReady(NATIVE_READY_TIMEOUT_MS));

            // The native thread acknowledges APP_CMD_PAUSE and then stalls in its handler, so it
            // cannot acknowledge APP_CMD_RESUME before the stall ends. The activity stays
            // visible, so no surface callback waits in between.
            TestGameActivity.setOnPauseSleepDurationMs(NATIVE_PAUSE_HANDLER_STALL_MS);
            TestGameActivity.resetUiBlockMetrics();
            try {
                scenario.moveToState(Lifecycle.State.STARTED);
                scenario.moveToState(Lifecycle.State.RESUMED);
            } finally {
                // The pause at scenario close must not stall the native thread again.
                TestGameActivity.setOnPauseSleepDurationMs(0);
            }

            long blockedMs = TestGameActivity.getLastOnResumeBlockedMs();
            assertTrue("UI thread blocked in onResume for " + blockedMs + " ms while the native"
                            + " thread was stalled for " + NATIVE_PAUSE_HANDLER_STALL_MS
                            + " ms (expected " + MIN_STALLED_LIFECYCLE_WAIT_MS + " ms <= block < "
                            + LIFECYCLE_ACK_WAIT_MAX_MS + " ms)",
                    blockedMs >= MIN_STALLED_LIFECYCLE_WAIT_MS
                            && blockedMs < LIFECYCLE_ACK_WAIT_MAX_MS);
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
}
