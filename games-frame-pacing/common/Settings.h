/*
 * Copyright 2018 The Android Open Source Project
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
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Thread.h"

namespace swappy {

class Settings {
public:
    struct DisplayTimings {
        std::chrono::nanoseconds refreshPeriod{0};
        std::chrono::nanoseconds appOffset{0};
        std::chrono::nanoseconds sfOffset{0};
    };

    // Returns the process-wide settings. Created on first use and never
    // destroyed, because threads that Swappy does not join (such as the Java
    // display listener) can report changes concurrently with teardown.
    static Settings* getInstance();

    // Test-only: removes and drains all listeners, clears active sessions, and
    // restores default settings in place. Must not run concurrently with
    // removeListener().
    static void reset();

    using Listener = std::function<void()>;
    using ListenerId = uint64_t;
    // Callbacks must not invoke removeListener, reset, or setters on Settings
    // while executing, or dispatchMutex will deadlock.
    // Listener IDs start at 1 and removeListener(0) is a no-op, so callers can
    // use 0 to mean "not registered".
    ListenerId addListener(Listener listener);
    // Unregisters the listener with the given id and waits until any in-flight
    // notification calling it has finished.
    void removeListener(ListenerId listenerId);

    void onSessionStarted();
    void onSessionEnded();

    void setDisplayTimings(const DisplayTimings& displayTimings);
    void setSwapDuration(uint64_t swapNs);
    void setUseAffinity(bool);

    DisplayTimings getDisplayTimings() const;
    std::chrono::nanoseconds getSwapDuration() const;
    bool getUseAffinity() const;

private:
    // Only getInstance() constructs the process-lifetime singleton.
    Settings() = default;

    static constexpr std::chrono::nanoseconds kDefaultSwapDuration =
            std::chrono::nanoseconds(16'666'667L);

    struct ListenerEntry {
        ListenerEntry(ListenerId listenerId, Listener callback)
              : id(listenerId), listener(std::move(callback)) {}

        const ListenerId id;
        std::mutex dispatchMutex;
        Listener listener GUARDED_BY(dispatchMutex);
    };

    static void deactivateListener(const std::shared_ptr<ListenerEntry>& entry);
    void resetInstance();
    void resetValuesLocked() REQUIRES(mMutex);
    void notifyListeners();

    mutable std::mutex mMutex;
    ListenerId mNextListenerId GUARDED_BY(mMutex) = 0;
    std::vector<std::shared_ptr<ListenerEntry>> mListeners GUARDED_BY(mMutex);
    size_t mActiveSessions GUARDED_BY(mMutex) = 0;

    DisplayTimings mDisplayTimings GUARDED_BY(mMutex);
    std::chrono::nanoseconds mSwapDuration GUARDED_BY(mMutex) = kDefaultSwapDuration;
    bool mUseAffinity GUARDED_BY(mMutex) = true;
};

} // namespace swappy
