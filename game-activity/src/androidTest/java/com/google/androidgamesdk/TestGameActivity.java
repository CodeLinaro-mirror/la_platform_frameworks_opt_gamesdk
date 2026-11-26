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

import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.SurfaceHolder;
import android.view.View;
import androidx.annotation.Keep;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

public class TestGameActivity extends GameActivity {
    // Matches GameActivity.KEY_NATIVE_SAVED_STATE so tests can inspect the serialized native state.
    private static final String KEY_NATIVE_SAVED_STATE = "android:native_state";

    private static volatile TestGameActivity sLastCreatedInstance;

    private static final AtomicLong sCompletedUiCallbackBlockedMs = new AtomicLong(0L);
    private static final AtomicLong sCurrentUiCallStartUptimeMs = new AtomicLong(0L);
    private static final AtomicLong sLastOnDestroyBlockedMs = new AtomicLong(0L);

    private static final AtomicBoolean sOnStartCalled = new AtomicBoolean(false);
    private static final AtomicBoolean sOnResumeCalled = new AtomicBoolean(false);
    private static final AtomicBoolean sOnPauseCalled = new AtomicBoolean(false);
    private static final AtomicBoolean sSurfaceDestroyedCalled = new AtomicBoolean(false);
    private static final AtomicBoolean sOnSaveInstanceStateCalled = new AtomicBoolean(false);
    private static final AtomicBoolean sOnStopCalled = new AtomicBoolean(false);
    private static final AtomicBoolean sOnDestroyCalled = new AtomicBoolean(false);
    private static final AtomicReference<byte[]> sLastSavedNativeState = new AtomicReference<>();

    // Numbers of surfaceChanged and surfaceRedrawNeeded calls. Guarded by sSurfaceCallbackLock.
    private static final Object sSurfaceCallbackLock = new Object();
    private static int sSurfaceChangedCount = 0;
    private static int sSurfaceRedrawNeededCount = 0;

    private int mUiCallbackDepth = 0;

    static {
        System.loadLibrary("gameactivity_test_native");
    }

    public static native void setOnPauseSleepDurationMs(int durationMs);

    /** Returns the trim level seen by the last APP_CMD_LOW_MEMORY handler, or -1. */
    public static native int getLastTrimMemoryLevel();

    /** Returns the GameActivityTrimMemoryLevel values, from RUNNING_MODERATE to COMPLETE. */
    public static native int[] getTrimMemoryLevels();

    /** Returns the key code of the last key event seen by the native thread, or -1. */
    public static native int getLastKeyCode();

    /** Makes the native key event filter reject AKEYCODE_BACK when reject is true. */
    public static native void setRejectBackKey(boolean reject);

    /**
     * Enables AMOTION_EVENT_AXIS_GESTURE_PINCH_SCALE_FACTOR, reads it from a pointer that holds
     * value on that axis, disables the axis and returns the value read.
     */
    public static native float getPinchScaleFactorAxisValue(float value);

    public static native void resetNativeTestState();

    public static native boolean waitForNativeWindowReady(int timeoutMs);

    /**
     * Waits up to timeoutMs for an active native app at generation >= minGeneration to be resumed
     * with a window. Returns true if satisfied before timeout.
     */
    public static native boolean waitForNativeGenerationWindowReady(
            int minGeneration, int timeoutMs);

    /** Returns true if the native thread currently has a non-null android_app.window. */
    public static native boolean hasNativeWindow();

    /**
     * Resets stall and window-command counters, requests a native-loop stall of durationMs, wakes
     * the looper, and waits up to startTimeoutMs for the stall to start. Returns false if no native
     * app is active or the start wait times out.
     */
    public static native boolean startNativeLoopStall(int durationMs, int startTimeoutMs);

    /** Cancels any pending or active native-loop stall and wakes the stalled thread. */
    public static native void abortNativeStall();

    /**
     * Waits up to timeoutMs for the latest native-loop stall to finish and for subsequent queued
     * commands to drain.
     */
    public static native boolean waitForNativeStallCompletion(int timeoutMs);

    /**
     * Returns how many positive-dimension ANativeWindow width and height probes ran on the native
     * thread during the latest stall.
     */
    public static native int getWindowQueriesDuringStall();

    /**
     * Window commands received by the native thread since the last startNativeLoopStall or
     * resetNativeTestState.
     */
    public static final class WindowCommandCounts {
        public final int init;
        public final int term;
        public final int resized;
        public final int redrawNeeded;
        /** Init, resize and redraw commands that arrived while android_app.window was NULL. */
        public final int withNullWindow;
        /** Resize and redraw commands that arrived after the latest APP_CMD_INIT_WINDOW. */
        public final int resizedSinceInit;
        public final int redrawNeededSinceInit;

        // The order of the values matches nativeGetWindowCommandCounts in gameactivity_test.cpp.
        WindowCommandCounts(int[] values) {
            init = values[0];
            term = values[1];
            resized = values[2];
            redrawNeeded = values[3];
            withNullWindow = values[4];
            resizedSinceInit = values[5];
            redrawNeededSinceInit = values[6];
        }

        @Override
        public String toString() {
            return "init=" + init + " term=" + term + " resized=" + resized + " redrawNeeded="
                    + redrawNeeded + " withNullWindow=" + withNullWindow + " resizedSinceInit="
                    + resizedSinceInit + " redrawNeededSinceInit=" + redrawNeededSinceInit;
        }
    }

    /**
     * Returns a snapshot of window commands received by the native thread since the last
     * startNativeLoopStall or resetNativeTestState.
     */
    public static WindowCommandCounts getWindowCommandCounts() {
        return new WindowCommandCounts(nativeGetWindowCommandCounts());
    }

    private static native int[] nativeGetWindowCommandCounts();

    public static native void configureDestroySyncUiWork(boolean enabled, int latchTimeoutMs);

    public static native boolean didNativeDestroyUiWorkComplete();

    public static native boolean waitForNativeMainExit(int timeoutMs);

    /** Makes android_main return before APP_CMD_DESTROY, with its window still set. */
    public static native void requestNativeMainReturn();

    /** Returns true if android_main had a window when requestNativeMainReturn made it return. */
    public static native boolean didNativeMainReturnWithWindow();

    /** Probes GameTextInput handle, IME insets, and state copy on the currently active Activity. */
    public static native boolean probeActiveGameTextInputState(String expectedText);

    /**
     * Parks the next APP_CMD_DESTROY handler on a native gate and probes GameTextInput after the
     * gate is released.
     */
    public static native void configureDestroyTextInputProbe(boolean enabled, String expectedText);

    /** Waits until the native APP_CMD_DESTROY handler has entered the destroy gate. */
    public static native boolean waitForNativeDestroyGateEntered(int timeoutMs);

    /** Releases the native APP_CMD_DESTROY gate. */
    public static native void releaseNativeDestroyGate();

    /** Returns true if the post-destroy-timeout GameTextInput probe succeeded on the app thread. */
    public static native boolean didDestroyTextInputProbeSucceed();

    /** Parks the next APP_CMD_DESTROY handler on a native gate until released. */
    public static native void configureDestroyGate(boolean enabled);

    /** Returns how many Activity generations have entered android_main since reset. */
    public static native int getAndroidMainGenerationsEntered();

    /** Returns the peak number of concurrent android_main executions observed since reset. */
    public static native int getMaxConcurrentAndroidMain();

    public static void resetUiBlockMetrics() {
        sCompletedUiCallbackBlockedMs.set(0L);
        sCurrentUiCallStartUptimeMs.set(0L);
        sLastOnDestroyBlockedMs.set(0L);
        sOnStartCalled.set(false);
        sOnResumeCalled.set(false);
        sOnPauseCalled.set(false);
        sSurfaceDestroyedCalled.set(false);
        sOnSaveInstanceStateCalled.set(false);
        sOnStopCalled.set(false);
        sOnDestroyCalled.set(false);
        sLastSavedNativeState.set(null);
    }

    /**
     * Returns cumulative UI-thread time in milliseconds spent in measured lifecycle callbacks
     * since the last resetUiBlockMetrics(), including elapsed time of an in-flight callback.
     */
    public static long getCurrentTotalUiBlockedMs() {
        long totalMs = sCompletedUiCallbackBlockedMs.get();
        long activeStartMs = sCurrentUiCallStartUptimeMs.get();
        if (activeStartMs > 0L) {
            totalMs += Math.max(0L, SystemClock.uptimeMillis() - activeStartMs);
        }
        return totalMs;
    }

    public static long getLastOnDestroyBlockedMs() {
        return sLastOnDestroyBlockedMs.get();
    }

    /** Returns true if onStart() ran since the last resetUiBlockMetrics(). */
    public static boolean wasOnStartCalled() {
        return sOnStartCalled.get();
    }

    /** Returns true if onResume() ran since the last resetUiBlockMetrics(). */
    public static boolean wasOnResumeCalled() {
        return sOnResumeCalled.get();
    }

    /** Returns true if onPause() ran since the last resetUiBlockMetrics(). */
    public static boolean wasOnPauseCalled() {
        return sOnPauseCalled.get();
    }

    public static boolean wasSurfaceDestroyedCalled() {
        return sSurfaceDestroyedCalled.get();
    }

    /** Returns true if onSaveInstanceState() ran since the last resetUiBlockMetrics(). */
    public static boolean wasOnSaveInstanceStateCalled() {
        return sOnSaveInstanceStateCalled.get();
    }

    /** Returns true if onStop() ran since the last resetUiBlockMetrics(). */
    public static boolean wasOnStopCalled() {
        return sOnStopCalled.get();
    }

    /** Returns true if onDestroy() ran since the last resetUiBlockMetrics(). */
    public static boolean wasOnDestroyCalled() {
        return sOnDestroyCalled.get();
    }

    /** Returns the number of surfaceChanged callbacks received by TestGameActivity. */
    public static int getSurfaceChangedCount() {
        synchronized (sSurfaceCallbackLock) {
            return sSurfaceChangedCount;
        }
    }

    /**
     * Waits up to timeoutMs for a surfaceChanged callback newer than previousCount. Returns false
     * on timeout.
     */
    public static boolean waitForSurfaceChangedAfter(int previousCount, long timeoutMs)
            throws InterruptedException {
        final long deadlineMs = SystemClock.uptimeMillis() + timeoutMs;
        synchronized (sSurfaceCallbackLock) {
            while (sSurfaceChangedCount <= previousCount) {
                long remainingMs = deadlineMs - SystemClock.uptimeMillis();
                if (remainingMs <= 0) {
                    return false;
                }
                sSurfaceCallbackLock.wait(remainingMs);
            }
        }
        return true;
    }

    /**
     * Returns a defensive copy of the native state saved by the latest onSaveInstanceState()
     * since resetUiBlockMetrics(), or null if none was saved.
     */
    public static byte[] getLastSavedNativeState() {
        byte[] saved = sLastSavedNativeState.get();
        return saved != null ? saved.clone() : null;
    }

    /**
     * Invoked via JNI from the native game thread during APP_CMD_DESTROY to simulate an engine
     * shutdown path that posts cleanup work to the UI thread via runOnUiThread and waits for
     * completion.
     */
    @Keep
    public static boolean runSyncUiWorkFromNativeDestroy(int timeoutMs) {
        final CountDownLatch uiWorkLatch = new CountDownLatch(1);
        final Runnable uiCleanupRunnable = uiWorkLatch::countDown;
        TestGameActivity instance = sLastCreatedInstance;
        if (instance != null) {
            instance.runOnUiThread(uiCleanupRunnable);
        } else {
            new Handler(Looper.getMainLooper()).post(uiCleanupRunnable);
        }
        try {
            return uiWorkLatch.await(timeoutMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /**
     * Shows or hides the SurfaceView on the UI thread, which creates or destroys its surface.
     * Returns the time the UI thread spent in that call, or -1 if the call did not return within
     * timeoutMs.
     */
    public long setSurfaceViewVisibleOnUiThread(boolean visible, long timeoutMs)
            throws InterruptedException {
        final CountDownLatch returned = new CountDownLatch(1);
        final AtomicLong elapsedMs = new AtomicLong(-1L);
        runOnUiThread(() -> {
            long startMs = SystemClock.uptimeMillis();
            mSurfaceView.setVisibility(visible ? View.VISIBLE : View.GONE);
            elapsedMs.set(SystemClock.uptimeMillis() - startMs);
            returned.countDown();
        });
        return returned.await(timeoutMs, TimeUnit.MILLISECONDS) ? elapsedMs.get() : -1L;
    }

    /**
     * Gives the SurfaceView a buffer of 1/divisor of its layout size and makes the view visible,
     * on the UI thread. A buffer size that differs from the last one makes the native side queue
     * APP_CMD_WINDOW_RESIZED. Waits until the platform has reported the surface change and the
     * redraw request that follow. Returns false if they did not arrive within timeoutMs.
     */
    public boolean showSurfaceWithBufferDivisorOnUiThread(int divisor, long timeoutMs)
            throws InterruptedException {
        final int changedBefore;
        final int redrawNeededBefore;
        synchronized (sSurfaceCallbackLock) {
            changedBefore = sSurfaceChangedCount;
            redrawNeededBefore = sSurfaceRedrawNeededCount;
        }
        runOnUiThread(() -> {
            mSurfaceView.getHolder().setFixedSize(
                    mSurfaceView.getWidth() / divisor, mSurfaceView.getHeight() / divisor);
            mSurfaceView.setVisibility(View.VISIBLE);
        });
        final long deadlineMs = SystemClock.uptimeMillis() + timeoutMs;
        synchronized (sSurfaceCallbackLock) {
            while (sSurfaceChangedCount == changedBefore
                    || sSurfaceRedrawNeededCount == redrawNeededBefore) {
                long remainingMs = deadlineMs - SystemClock.uptimeMillis();
                if (remainingMs <= 0) {
                    return false;
                }
                sSurfaceCallbackLock.wait(remainingMs);
            }
        }
        return true;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        sLastCreatedInstance = this;
        super.onCreate(savedInstanceState);
    }

    @Override
    protected void onStart() {
        measureUiCallback(sOnStartCalled, super::onStart);
    }

    @Override
    protected void onResume() {
        measureUiCallback(sOnResumeCalled, super::onResume);
    }

    @Override
    protected void onPause() {
        measureUiCallback(sOnPauseCalled, super::onPause);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        super.surfaceChanged(holder, format, width, height);
        synchronized (sSurfaceCallbackLock) {
            ++sSurfaceChangedCount;
            sSurfaceCallbackLock.notifyAll();
        }
    }

    @Override
    public void surfaceRedrawNeeded(SurfaceHolder holder) {
        super.surfaceRedrawNeeded(holder);
        synchronized (sSurfaceCallbackLock) {
            ++sSurfaceRedrawNeededCount;
            sSurfaceCallbackLock.notifyAll();
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        measureUiCallback(sSurfaceDestroyedCalled, () -> super.surfaceDestroyed(holder));
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        measureUiCallback(sOnSaveInstanceStateCalled, () -> super.onSaveInstanceState(outState));
        byte[] saved = outState.getByteArray(KEY_NATIVE_SAVED_STATE);
        sLastSavedNativeState.set(saved != null ? saved.clone() : null);
    }

    @Override
    protected void onStop() {
        measureUiCallback(sOnStopCalled, super::onStop);
    }

    @Override
    protected void onDestroy() {
        long destroyStartMs = SystemClock.uptimeMillis();
        try {
            measureUiCallback(sOnDestroyCalled, super::onDestroy);
        } finally {
            sLastOnDestroyBlockedMs.set(SystemClock.uptimeMillis() - destroyStartMs);
            if (sLastCreatedInstance == this) {
                sLastCreatedInstance = null;
            }
        }
    }

    protected final void measureUiCallback(AtomicBoolean calledFlag, Runnable call) {
        if (calledFlag != null) {
            calledFlag.set(true);
        }
        long outerStartMs = enterUiCallback();
        try {
            call.run();
        } finally {
            exitUiCallback(outerStartMs);
        }
    }

    private long enterUiCallback() {
        if (mUiCallbackDepth++ == 0) {
            long nowMs = SystemClock.uptimeMillis();
            sCurrentUiCallStartUptimeMs.set(nowMs);
            return nowMs;
        }
        return 0L;
    }

    private void exitUiCallback(long outerStartMs) {
        if (--mUiCallbackDepth == 0) {
            long elapsedMs = Math.max(0L, SystemClock.uptimeMillis() - outerStartMs);
            sCurrentUiCallStartUptimeMs.set(0L);
            sCompletedUiCallbackBlockedMs.addAndGet(elapsedMs);
        }
    }
}
