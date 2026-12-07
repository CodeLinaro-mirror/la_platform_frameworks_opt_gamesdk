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

public class TestGameActivity extends GameActivity {
    private static volatile TestGameActivity sLastCreatedInstance;

    private static final AtomicLong sCompletedUiCallbackBlockedMs = new AtomicLong(0L);
    private static final AtomicLong sCurrentUiCallStartUptimeMs = new AtomicLong(0L);
    private static final AtomicLong sLastOnDestroyBlockedMs = new AtomicLong(0L);
    private static final AtomicLong sLastOnResumeBlockedMs = new AtomicLong(0L);

    private static final AtomicBoolean sSurfaceDestroyedCalled = new AtomicBoolean(false);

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

    public static void resetUiBlockMetrics() {
        sCompletedUiCallbackBlockedMs.set(0L);
        sCurrentUiCallStartUptimeMs.set(0L);
        sLastOnDestroyBlockedMs.set(0L);
        sLastOnResumeBlockedMs.set(0L);
        sSurfaceDestroyedCalled.set(false);
    }

    public static long getLastOnDestroyBlockedMs() {
        return sLastOnDestroyBlockedMs.get();
    }

    public static long getLastOnResumeBlockedMs() {
        return sLastOnResumeBlockedMs.get();
    }

    public static boolean wasSurfaceDestroyedCalled() {
        return sSurfaceDestroyedCalled.get();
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

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        sLastCreatedInstance = this;
        super.onCreate(savedInstanceState);
    }

    @Override
    protected void onResume() {
        long resumeStartMs = SystemClock.uptimeMillis();
        try {
            measureUiCallback(null, super::onResume);
        } finally {
            sLastOnResumeBlockedMs.set(SystemClock.uptimeMillis() - resumeStartMs);
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        measureUiCallback(sSurfaceDestroyedCalled, () -> super.surfaceDestroyed(holder));
    }

    @Override
    protected void onDestroy() {
        long destroyStartMs = SystemClock.uptimeMillis();
        try {
            measureUiCallback(null, super::onDestroy);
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
