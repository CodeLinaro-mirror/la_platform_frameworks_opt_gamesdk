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

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertTrue;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.graphics.PixelFormat;
import android.os.Bundle;
import android.text.InputType;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import androidx.appcompat.R;
import androidx.core.graphics.Insets;
import androidx.core.view.WindowInsetsCompat;
import com.google.androidgamesdk.gametextinput.InputConnection;
import com.google.androidgamesdk.gametextinput.State;
import dalvik.system.PathClassLoader;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.robolectric.Robolectric;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.RuntimeEnvironment;
import org.robolectric.Shadows;
import org.robolectric.android.controller.ActivityController;
import org.robolectric.annotation.Config;

@RunWith(RobolectricTestRunner.class)
@Config(sdk = 31)
public class GameActivityUnitTest {
    private final List<ActivityController<FakeNativeGameActivity>> fakeControllers =
            new ArrayList<>();
    private GameActivity activity;

    @Before
    public void setUp() {
        activity = Robolectric.buildActivity(GameActivity.class).get();
    }

    @After
    public void tearDown() {
        for (ActivityController<FakeNativeGameActivity> controller : fakeControllers) {
            controller.get().onTerminateHook = null;
        }
        for (int i = fakeControllers.size() - 1; i >= 0; i--) {
            ActivityController<FakeNativeGameActivity> controller = fakeControllers.get(i);
            if (!controller.get().isDestroyed()) {
                controller.destroy();
            }
        }
        fakeControllers.clear();
        FakeNativeGameActivity.resetSharedLog();
    }

    @Test
    public void getImeEditorInfo_defaultValuesAreSetCorrectly() {
        EditorInfo editorInfo = activity.getImeEditorInfo();

        assertNotNull("EditorInfo should not be null", editorInfo);
        assertEquals("Default inputType should be TYPE_CLASS_TEXT", InputType.TYPE_CLASS_TEXT,
                editorInfo.inputType);
        assertEquals("Default actionId should be IME_ACTION_DONE", EditorInfo.IME_ACTION_DONE,
                editorInfo.actionId);
        assertEquals("Default imeOptions should match IME_ACTION_DONE | IME_FLAG_NO_FULLSCREEN",
                EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_FULLSCREEN,
                editorInfo.imeOptions);
    }

    @Test
    public void getImeEditorInfo_returnsCachedInstance() {
        EditorInfo first = activity.getImeEditorInfo();
        EditorInfo second = activity.getImeEditorInfo();

        assertSame("Subsequent calls should return the same EditorInfo instance", first, second);
    }

    @Test
    public void setImeEditorInfo_updatesEditorInfo() {
        EditorInfo customInfo = new EditorInfo();
        customInfo.inputType = InputType.TYPE_CLASS_NUMBER;
        customInfo.actionId = EditorInfo.IME_ACTION_GO;

        activity.setImeEditorInfo(customInfo);

        EditorInfo retrieved = activity.getImeEditorInfo();
        assertEquals(InputType.TYPE_CLASS_NUMBER, retrieved.inputType);
        assertEquals(EditorInfo.IME_ACTION_GO, retrieved.actionId);
    }

    @Test
    public void setImeEditorInfoFields_whenSurfaceViewIsNull_doesNotThrow() {
        activity.mSurfaceView = null;
        activity.setImeEditorInfoFields(InputType.TYPE_CLASS_PHONE, EditorInfo.IME_ACTION_SEND,
                EditorInfo.IME_FLAG_NO_EXTRACT_UI);
    }

    @Test
    public void setTextInputState_whenSurfaceViewIsNull_doesNotThrow() {
        activity.mSurfaceView = null;
        activity.setTextInputState(new State("12345", 0, 5, -1, -1));
    }

    @Test
    public void getWindowInsets_whenSurfaceViewIsNull_returnsNull() {
        activity.mSurfaceView = null;
        Insets insets = activity.getWindowInsets(WindowInsetsCompat.Type.ime());
        assertNull("Expected null when surface view is not attached or root window insets are null",
                insets);
    }

    @Test
    public void getWaterfallInsets_whenSurfaceViewIsNull_returnsNull() {
        activity.mSurfaceView = null;
        Insets insets = activity.getWaterfallInsets();
        assertNull("Expected null waterfall insets when surface view is null", insets);
    }

    @Test
    public void getGameActivityNativeHandle_whenNativeDestroyed_returnsZero() {
        assertEquals("Expected 0 when native handle is not initialized", 0L,
                activity.getGameActivityNativeHandle());
    }

    @Test
    public void processMotionEvent_whenNativeDestroyed_returnsFalse() {
        MotionEvent event = MotionEvent.obtain(0, 0, MotionEvent.ACTION_DOWN, 0f, 0f, 0);
        assertFalse(activity.processMotionEvent(event));
        event.recycle();
    }

    @Test
    public void onKeyUp_whenNativeDestroyed_returnsFalse() {
        KeyEvent event = new KeyEvent(KeyEvent.ACTION_UP, KeyEvent.KEYCODE_A);
        assertFalse(activity.onKeyUp(KeyEvent.KEYCODE_A, event));
    }

    @Test
    public void onKeyDown_whenNativeDestroyed_returnsFalse() {
        KeyEvent event = new KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_A);
        assertFalse(activity.onKeyDown(KeyEvent.KEYCODE_A, event));
    }

    @Test
    public void stateChanged_whenNativeDestroyed_doesNotThrow() {
        activity.stateChanged(new State("test", 0, 4, -1, -1), false);
    }

    @Test
    public void onGlobalLayout_whenNativeDestroyed_doesNotThrow() {
        activity.onGlobalLayout();
    }

    @Test
    public void onImeInsetsChanged_doesNotThrow() {
        activity.onImeInsetsChanged(Insets.NONE);
    }

    @Test
    public void onTrimMemory_whenNativeDestroyed_doesNotThrow() {
        activity.onTrimMemory(10);
    }

    @Test
    public void onWindowFocusChanged_whenNativeDestroyed_doesNotThrow() {
        activity.onWindowFocusChanged(true);
        activity.onWindowFocusChanged(false);
    }

    @Test
    public void surfaceCreated_whenNativeDestroyed_doesNotThrow() {
        SurfaceHolder holder = mock(SurfaceHolder.class);
        activity.surfaceCreated(holder);
    }

    @Test
    public void surfaceChanged_whenNativeDestroyed_doesNotThrow() {
        SurfaceHolder holder = mock(SurfaceHolder.class);
        activity.surfaceChanged(holder, PixelFormat.RGB_565, 1080, 1920);
    }

    @Test
    public void surfaceRedrawNeeded_whenNativeDestroyed_doesNotThrow() {
        SurfaceHolder holder = mock(SurfaceHolder.class);
        activity.surfaceRedrawNeeded(holder);
    }

    @Test
    public void surfaceDestroyed_whenNativeDestroyed_doesNotThrow() {
        SurfaceHolder holder = mock(SurfaceHolder.class);
        activity.surfaceDestroyed(holder);
    }

    @Test
    public void onEditorAction_whenNativeDestroyed_doesNotThrow() {
        activity.onEditorAction(EditorInfo.IME_ACTION_DONE);
    }

    @Test
    public void onSoftwareKeyboardVisibilityChanged_whenNativeDestroyed_doesNotThrow() {
        activity.onSoftwareKeyboardVisibilityChanged(true);
        activity.onSoftwareKeyboardVisibilityChanged(false);
    }

    @Test
    public void onApplyWindowInsets_whenNativeDestroyed_returnsPassedInsets() {
        View view = mock(View.class);
        WindowInsetsCompat insets = new WindowInsetsCompat.Builder().build();
        WindowInsetsCompat result = activity.onApplyWindowInsets(view, insets);
        assertSame(insets, result);
    }

    @Test
    public void setWindowFlags_setsFlagsOnWindow() {
        activity.setWindowFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON,
                WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        assertEquals(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON,
                activity.getWindow().getAttributes().flags
                        & WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    @Test
    public void setWindowFormat_setsFormatOnWindow() {
        activity.setWindowFormat(PixelFormat.RGB_565);
        assertEquals(PixelFormat.RGB_565, activity.getWindow().getAttributes().format);
    }

    @Test
    public void createSurfaceView_returnsInputEnabledSurfaceView() {
        GameActivity.InputEnabledSurfaceView surfaceView = activity.createSurfaceView();
        assertNotNull(surfaceView);
        assertNotNull(surfaceView.getEditorInfo());
    }

    private ActivityController<FakeNativeGameActivity> buildFakeActivity() {
        Context appContext = RuntimeEnvironment.getApplication();
        ComponentName component = new ComponentName(appContext, FakeNativeGameActivity.class);
        ActivityInfo activityInfo = new ActivityInfo();
        activityInfo.packageName = component.getPackageName();
        activityInfo.name = component.getClassName();
        Shadows.shadowOf(appContext.getPackageManager()).addOrUpdateActivity(activityInfo);
        Intent intent = new Intent().setComponent(component);
        ActivityController<FakeNativeGameActivity> controller =
                Robolectric.buildActivity(FakeNativeGameActivity.class, intent);
        fakeControllers.add(controller);
        return controller;
    }

    @Test
    public void onDestroy_clearsHandleBeforeTeardownPreventingReentrantNativeCalls() {
        FakeNativeGameActivity.resetSharedLog();
        ActivityController<FakeNativeGameActivity> controller =
                buildFakeActivity().create().start().resume();
        FakeNativeGameActivity instance = controller.get();
        long handle = instance.getGameActivityNativeHandle();
        assertTrue("Expected positive fake handle", handle > 0L);

        SurfaceHolder holder = mock(SurfaceHolder.class);
        when(holder.getSurface()).thenReturn(mock(Surface.class));
        instance.surfaceCreated(holder);

        AtomicReference<ActivityController<FakeNativeGameActivity>> reentrantControllerRef =
                new AtomicReference<>();
        instance.onTerminateHook = () -> {
            // Reentrant callbacks arriving during teardown must see the Activity as destroyed.
            assertEquals(0L, instance.getGameActivityNativeHandle());
            MotionEvent motion = MotionEvent.obtain(0, 0, MotionEvent.ACTION_DOWN, 1f, 2f, 0);
            assertFalse(instance.processMotionEvent(motion));
            motion.recycle();
            instance.onWindowFocusChanged(false);
            instance.surfaceDestroyed(holder);

            // A reentrant Activity creation during terminateNativeCode must observe nativeHandle
            // already cleared to 0 and must not invoke terminateNativeCode(handle) a second time.
            reentrantControllerRef.set(buildFakeActivity().create());
        };

        controller.pause().stop().destroy();
        assertEquals(0L, instance.getGameActivityNativeHandle());

        ActivityController<FakeNativeGameActivity> reentrantController =
                reentrantControllerRef.get();
        assertNotNull(
                "Expected reentrant Activity to be created during teardown", reentrantController);
        long reentrantHandle = reentrantController.get().getGameActivityNativeHandle();
        assertTrue("Expected reentrant Activity to allocate a fresh live handle",
                reentrantHandle > handle);
        assertEquals(Arrays.asList("init:" + handle, "start:" + handle, "resume:" + handle,
                             "surfaceCreated:" + handle, "pause:" + handle, "stop:" + handle,
                             "surfaceDestroyed:" + handle, "terminate:" + handle,
                             "init:" + reentrantHandle),
                FakeNativeGameActivity.SHARED_LOG);
    }

    @Test
    public void overlappingActivityCreate_destroysStaleSurfaceAndIgnoresLateOldActivityCallbacks() {
        FakeNativeGameActivity.resetSharedLog();
        ActivityController<FakeNativeGameActivity> firstController =
                buildFakeActivity().create().start().resume();
        FakeNativeGameActivity first = firstController.get();
        long firstHandle = first.getGameActivityNativeHandle();

        SurfaceHolder firstHolder = mock(SurfaceHolder.class);
        when(firstHolder.getSurface()).thenReturn(mock(Surface.class));
        first.surfaceCreated(firstHolder);
        firstController.pause();

        // Launch second instance before first finishes onStop/onDestroy.
        ActivityController<FakeNativeGameActivity> secondController =
                buildFakeActivity().create().start().resume();
        FakeNativeGameActivity second = secondController.get();
        long secondHandle = second.getGameActivityNativeHandle();
        assertTrue(secondHandle > firstHandle);
        assertEquals(0L, first.getGameActivityNativeHandle());

        // Late callbacks on the superseded first Activity must be ignored.
        first.surfaceDestroyed(firstHolder);
        firstController.stop().destroy();

        assertEquals(secondHandle, second.getGameActivityNativeHandle());
        assertEquals(Arrays.asList("init:" + firstHandle, "start:" + firstHandle,
                             "resume:" + firstHandle, "surfaceCreated:" + firstHandle,
                             "pause:" + firstHandle, "surfaceDestroyed:" + firstHandle,
                             "terminate:" + firstHandle, "init:" + secondHandle,
                             "start:" + secondHandle, "resume:" + secondHandle),
                FakeNativeGameActivity.SHARED_LOG);

        secondController.pause().stop().destroy();
    }

    @Test
    public void onSaveInstanceState_persistsAndRestoresNativeStatePayload() {
        FakeNativeGameActivity.resetSharedLog();
        ActivityController<FakeNativeGameActivity> controller =
                buildFakeActivity().create().start().resume();
        FakeNativeGameActivity first = controller.get();
        first.savedStateToReturn = new byte[] {10, 20, 30, 40};

        Bundle outState = new Bundle();
        controller.pause().saveInstanceState(outState).stop().destroy();

        ActivityController<FakeNativeGameActivity> recreated = buildFakeActivity().create(outState);
        assertArrayEquals(new byte[] {10, 20, 30, 40}, recreated.get().lastRestoredSavedState);
        recreated.destroy();
    }

    public static class FakeNativeGameActivity extends GameActivity {
        private static final AtomicLong NEXT_HANDLE = new AtomicLong(100L);
        static final List<String> SHARED_LOG = new ArrayList<>();

        Runnable onTerminateHook;
        byte[] savedStateToReturn;
        byte[] lastRestoredSavedState;

        static void resetSharedLog() {
            SHARED_LOG.clear();
        }

        @Override
        protected void onCreate(Bundle savedInstanceState) {
            setTheme(R.style.Theme_AppCompat);
            super.onCreate(savedInstanceState);
        }

        @Override
        public ClassLoader getClassLoader() {
            return new PathClassLoader("", super.getClassLoader());
        }

        @Override
        protected long initializeNativeCode(String internalDataPath, String obbPath,
                String externalDataPath, AssetManager assetMgr, byte[] savedState,
                Configuration config) {
            lastRestoredSavedState = savedState;
            long handle = NEXT_HANDLE.incrementAndGet();
            SHARED_LOG.add("init:" + handle);
            return handle;
        }

        @Override
        protected String getDlError() {
            return "mock error";
        }

        @Override
        protected void terminateNativeCode(long handle) {
            SHARED_LOG.add("terminate:" + handle);
            if (onTerminateHook != null) {
                onTerminateHook.run();
            }
        }

        @Override
        protected void onStartNative(long handle) {
            SHARED_LOG.add("start:" + handle);
        }

        @Override
        protected void onResumeNative(long handle) {
            SHARED_LOG.add("resume:" + handle);
        }

        @Override
        protected byte[] onSaveInstanceStateNative(long handle) {
            SHARED_LOG.add("saveState:" + handle);
            return savedStateToReturn;
        }

        @Override
        protected void onPauseNative(long handle) {
            SHARED_LOG.add("pause:" + handle);
        }

        @Override
        protected void onStopNative(long handle) {
            SHARED_LOG.add("stop:" + handle);
        }

        @Override
        protected void onWindowFocusChangedNative(long handle, boolean focused) {
            SHARED_LOG.add("focus:" + handle + ":" + focused);
        }

        @Override
        protected void onSurfaceCreatedNative(long handle, Surface surface) {
            SHARED_LOG.add("surfaceCreated:" + handle);
        }

        @Override
        protected void onSurfaceDestroyedNative(long handle) {
            SHARED_LOG.add("surfaceDestroyed:" + handle);
        }

        @Override
        protected boolean onTouchEventNative(long handle, MotionEvent motionEvent, int pointerCount,
                int historySize, int deviceId, int source, int action, long eventTime,
                long downTime, int flags, int metaState, int actionButton, int buttonState,
                int classification, int edgeFlags, float precisionX, float precisionY) {
            SHARED_LOG.add("touch:" + handle);
            return true;
        }

        @Override
        protected void setInputConnectionNative(long handle, InputConnection c) {}

        @Override
        protected void onContentRectChangedNative(long handle, int x, int y, int w, int h) {}
    }
}
