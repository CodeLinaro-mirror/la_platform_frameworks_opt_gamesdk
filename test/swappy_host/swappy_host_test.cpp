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

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "Settings.h"

using namespace swappy;
using namespace std::chrono_literals;

namespace {

void exerciseConcurrentSettingsReset(int resetRounds) {
    std::atomic<bool> writerReady{false};
    std::atomic<bool> startSignal{false};
    std::atomic<bool> stopSignal{false};

    std::thread writer([&writerReady, &startSignal, &stopSignal]() {
        writerReady.store(true, std::memory_order_release);
        while (!startSignal.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        uint64_t step = 0;
        while (!stopSignal.load(std::memory_order_acquire)) {
            Settings* settings = Settings::getInstance();
            const Settings::ListenerId listenerId = settings->addListener([]() {});
            const uint64_t swapNs = (step % 2 == 0) ? 20'000'000ULL : 33'333'333ULL;
            settings->setDisplayTimings({16'666'666ns, 2'000'000ns, 1'000'000ns});
            settings->setSwapDuration(swapNs);
            (void)settings->getSwapDuration();
            settings->removeListener(listenerId);
            ++step;
            std::this_thread::yield();
        }
    });

    while (!writerReady.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    startSignal.store(true, std::memory_order_release);

    for (int round = 0; round < resetRounds; ++round) {
        Settings::reset();
        std::this_thread::yield();
    }

    stopSignal.store(true, std::memory_order_release);
    writer.join();
    Settings::reset();
}

} // namespace

class SwappyHostTest : public ::testing::Test {
protected:
    void SetUp() override {
        Settings::reset();
    }

    void TearDown() override {
        Settings::reset();
    }
};

TEST_F(SwappyHostTest, DefaultSettings) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    EXPECT_EQ(settings->getSwapDuration(), 16666667ns);
    EXPECT_TRUE(settings->getUseAffinity());

    auto timings = settings->getDisplayTimings();
    EXPECT_EQ(timings.refreshPeriod, 0ns);
    EXPECT_EQ(timings.appOffset, 0ns);
    EXPECT_EQ(timings.sfOffset, 0ns);
}

TEST_F(SwappyHostTest, SetDisplayTimings) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    Settings::DisplayTimings newTimings{16666666ns, 2000000ns, 1000000ns};
    settings->setDisplayTimings(newTimings);

    auto updatedTimings = settings->getDisplayTimings();
    EXPECT_EQ(updatedTimings.refreshPeriod, 16666666ns);
    EXPECT_EQ(updatedTimings.appOffset, 2000000ns);
    EXPECT_EQ(updatedTimings.sfOffset, 1000000ns);
}

TEST_F(SwappyHostTest, SetSwapDurationAndAffinity) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    settings->setSwapDuration(33333333ULL);
    EXPECT_EQ(settings->getSwapDuration(), 33333333ns);

    settings->setUseAffinity(false);
    EXPECT_FALSE(settings->getUseAffinity());
}

TEST_F(SwappyHostTest, ListenerCallbacks) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    int firstListenerCalls = 0;
    int secondListenerCalls = 0;
    const Settings::ListenerId firstListenerId =
            settings->addListener([&firstListenerCalls]() { firstListenerCalls++; });
    const Settings::ListenerId secondListenerId =
            settings->addListener([&secondListenerCalls]() { secondListenerCalls++; });
    EXPECT_NE(firstListenerId, secondListenerId);

    settings->setSwapDuration(20000000ULL);
    EXPECT_EQ(firstListenerCalls, 1);
    EXPECT_EQ(secondListenerCalls, 1);

    settings->removeListener(firstListenerId);
    settings->setUseAffinity(true);
    EXPECT_EQ(firstListenerCalls, 1);
    EXPECT_EQ(secondListenerCalls, 2);

    settings->removeListener(secondListenerId);
    settings->setSwapDuration(10000000ULL);
    EXPECT_EQ(firstListenerCalls, 1);
    EXPECT_EQ(secondListenerCalls, 2);
}

TEST_F(SwappyHostTest, ResetRestoresDefaultsOnTheSameInstance) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    int callCount = 0;
    settings->addListener([&callCount]() { callCount++; });
    settings->setSwapDuration(33333333ULL);
    settings->setUseAffinity(false);
    settings->setDisplayTimings({16666666ns, 2000000ns, 1000000ns});
    ASSERT_EQ(callCount, 3);

    Settings::reset();

    // A thread that looked up Settings before reset keeps a valid pointer.
    EXPECT_EQ(Settings::getInstance(), settings);
    EXPECT_EQ(settings->getSwapDuration(), 16666667ns);
    EXPECT_TRUE(settings->getUseAffinity());
    EXPECT_EQ(settings->getDisplayTimings().refreshPeriod, 0ns);
    settings->setUseAffinity(false);
    EXPECT_EQ(callCount, 3);
}

TEST_F(SwappyHostTest, EndingLastSessionRestoresDefaultValues) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    settings->onSessionStarted();
    settings->onSessionStarted();
    settings->setDisplayTimings({16'666'666ns, 2'000'000ns, 1'000'000ns});
    settings->setSwapDuration(33'333'333ULL);
    settings->setUseAffinity(false);

    settings->onSessionEnded();
    EXPECT_EQ(settings->getDisplayTimings().refreshPeriod, 16'666'666ns);
    EXPECT_EQ(settings->getSwapDuration(), 33'333'333ns);
    EXPECT_FALSE(settings->getUseAffinity());

    settings->onSessionEnded();
    EXPECT_EQ(settings->getDisplayTimings().refreshPeriod, 0ns);
    EXPECT_EQ(settings->getDisplayTimings().appOffset, 0ns);
    EXPECT_EQ(settings->getDisplayTimings().sfOffset, 0ns);
    EXPECT_EQ(settings->getSwapDuration(), 16'666'667ns);
    EXPECT_TRUE(settings->getUseAffinity());
}

TEST_F(SwappyHostTest, RemoveListenerDrainsInFlightCallbackAndSkipsRemovedSnapshotEntry) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool callbackEntered = false;
    bool allowCallbackExit = false;
    bool removerStarted = false;

    // Non-atomic state mutated at the end of firstListener and read immediately
    // after removeListener returns, so TSan verifies the happens-before edge.
    int inFlightFinalState = 0;
    std::atomic<int> secondListenerCalls{0};

    const Settings::ListenerId firstId = settings->addListener([&]() {
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            callbackEntered = true;
        }
        gateCv.notify_all();

        std::unique_lock<std::mutex> lock(gateMutex);
        gateCv.wait(lock, [&]() { return allowCallbackExit; });
        lock.unlock();
        std::this_thread::yield();
        inFlightFinalState = 77;
    });
    const Settings::ListenerId secondId = settings->addListener(
            [&]() { secondListenerCalls.fetch_add(1, std::memory_order_relaxed); });

    std::thread notifier([&]() { settings->setSwapDuration(20'000'000ULL); });

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        gateCv.wait(lock, [&]() { return callbackEntered; });
    }

    // secondId is already in notifier's local snapshot; removing it before
    // firstId exits must deactivate it so notifier skips invoking it.
    settings->removeListener(secondId);

    int observedStateAfterRemove = 0;
    std::thread remover([&]() {
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            removerStarted = true;
        }
        gateCv.notify_all();
        settings->removeListener(firstId);
        observedStateAfterRemove = inFlightFinalState;
    });

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        gateCv.wait(lock, [&]() { return removerStarted; });
        allowCallbackExit = true;
    }
    gateCv.notify_all();

    remover.join();
    notifier.join();

    EXPECT_EQ(observedStateAfterRemove, 77);
    EXPECT_EQ(secondListenerCalls.load(std::memory_order_relaxed), 0);
}

TEST_F(SwappyHostTest, RemoveListenerReturnsWhileAnotherThreadKeepsNotifying) {
    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);

    std::atomic<int> callCount{0};
    std::atomic<bool> stop{false};
    std::thread writer([settings, &stop]() {
        bool useAffinity = false;
        do {
            settings->setUseAffinity(useAffinity);
            useAffinity = !useAffinity;
        } while (!stop.load(std::memory_order_acquire));
    });

    for (int i = 0; i < 200; ++i) {
        const Settings::ListenerId id = settings->addListener(
                [&callCount]() { callCount.fetch_add(1, std::memory_order_relaxed); });
        settings->removeListener(id);
        const int callsAfterRemoval = callCount.load(std::memory_order_relaxed);
        std::this_thread::yield();
        EXPECT_EQ(callCount.load(std::memory_order_relaxed), callsAfterRemoval);
    }

    stop.store(true, std::memory_order_release);
    writer.join();
}

TEST_F(SwappyHostTest, ResetConcurrentlyWithAccessAndNotificationsIsRaceFree) {
    exerciseConcurrentSettingsReset(200);

    Settings* settings = Settings::getInstance();
    ASSERT_NE(settings, nullptr);
    EXPECT_EQ(settings->getSwapDuration(), 16'666'667ns);
    EXPECT_TRUE(settings->getUseAffinity());
}
