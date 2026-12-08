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

#include "Settings.h"

#include <algorithm>
#include <utility>

namespace swappy {

Settings* Settings::getInstance() {
    static auto* const instance = new Settings();
    return instance;
}

void Settings::reset() {
    getInstance()->resetInstance();
}

void Settings::resetInstance() {
    std::vector<std::shared_ptr<ListenerEntry>> removed;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        removed.swap(mListeners);
        mActiveSessions = 0;
        resetValuesLocked();
    }
    for (const auto& entry : removed) {
        deactivateListener(entry);
    }
}

Settings::ListenerId Settings::addListener(Listener listener) {
    std::lock_guard<std::mutex> lock(mMutex);
    const ListenerId listenerId = ++mNextListenerId;
    mListeners.push_back(std::make_shared<ListenerEntry>(listenerId, std::move(listener)));
    return listenerId;
}

void Settings::deactivateListener(const std::shared_ptr<ListenerEntry>& entry) {
    ListenerEntry& listenerEntry = *entry;
    std::lock_guard<std::mutex> dispatchLock(listenerEntry.dispatchMutex);
    listenerEntry.listener = nullptr;
}

void Settings::removeListener(ListenerId listenerId) {
    if (listenerId == 0) {
        return;
    }
    std::shared_ptr<ListenerEntry> removed;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto it = std::find_if(mListeners.begin(), mListeners.end(),
                                     [listenerId](const std::shared_ptr<ListenerEntry>& entry) {
                                         return entry->id == listenerId;
                                     });
        if (it == mListeners.end()) {
            return;
        }
        removed = std::move(*it);
        mListeners.erase(it);
    }
    deactivateListener(removed);
}

void Settings::onSessionStarted() {
    std::lock_guard<std::mutex> lock(mMutex);
    ++mActiveSessions;
}

void Settings::onSessionEnded() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mActiveSessions > 0 && --mActiveSessions == 0) {
        resetValuesLocked();
    }
}

void Settings::resetValuesLocked() {
    mDisplayTimings = {};
    mSwapDuration = kDefaultSwapDuration;
    mUseAffinity = true;
}

void Settings::setDisplayTimings(const DisplayTimings& displayTimings) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mDisplayTimings = displayTimings;
    }
    // Notify the listeners without the lock held
    notifyListeners();
}
void Settings::setSwapDuration(uint64_t swapNs) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mSwapDuration = std::chrono::nanoseconds(swapNs);
    }
    // Notify the listeners without the lock held
    notifyListeners();
}

void Settings::setUseAffinity(bool tf) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mUseAffinity = tf;
    }
    // Notify the listeners without the lock held
    notifyListeners();
}

Settings::DisplayTimings Settings::getDisplayTimings() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mDisplayTimings;
}

std::chrono::nanoseconds Settings::getSwapDuration() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mSwapDuration;
}

bool Settings::getUseAffinity() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mUseAffinity;
}

void Settings::notifyListeners() {
    // Grab a local snapshot of the listener entries
    std::vector<std::shared_ptr<ListenerEntry>> listeners;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mListeners.empty()) {
            return;
        }
        listeners = mListeners;
    }

    // Call the listeners without mMutex held
    for (const auto& entry : listeners) {
        ListenerEntry& listenerEntry = *entry;
        std::lock_guard<std::mutex> dispatchLock(listenerEntry.dispatchMutex);
        if (listenerEntry.listener) {
            listenerEntry.listener();
        }
    }
}

} // namespace swappy
