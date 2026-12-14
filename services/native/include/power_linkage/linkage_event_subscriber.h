/*
 * Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef THERMAL_LINKAGE_EVENT_SUBSCRIBER_H
#define THERMAL_LINKAGE_EVENT_SUBSCRIBER_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "linkage_event_hub.h"
#include "linkage_types.h"
#include "power_mode_callback_stub.h"
#include "sync_sleep_callback_stub.h"
#include "takeover_suspend_callback_stub.h"

namespace OHOS {
namespace PowerMgr {
// Registers the power manager callbacks using their REAL contracts (AR-10 / AR-39, design doc
// 4.10.1). Verified signatures, note the UnRegister spelling:
//   bool RegisterSyncSleepCallback(const sptr<ISyncSleepCallback>&, SleepPriority)
//   bool RegisterSuspendTakeoverCallback(const sptr<ITakeOverSuspendCallback>&, TakeOverSuspendPriority)
//   bool RegisterPowerModeCallback(const sptr<IPowerModeCallback>&)
//
// Thermal takes SleepPriority::DEFAULT and must not preempt HIGH.
//
// THREADING EXCEPTION, deliberate and bounded: AR-02 says callback threads only enqueue, but
// AR-11 / table 49 require the snapshot to be persisted INSIDE OnSyncSleep, because the process is
// frozen right after it returns and the worker would never get a chance to run. OnSyncSleep is
// therefore allowed to do local claim registration (<=5ms) and the atomic snapshot write (<=25ms),
// with a 50ms total budget. It must NOT pull temperature, wait for an async result or do IPC.
// Every other callback only enqueues.
//
// AR-41: OnSyncWakeup has more than six trigger points, so it is single flight plus sequence
// deduplicated: one wakeup causes exactly one recompute.
class LinkageEventSubscriber {
public:
    explicit LinkageEventSubscriber(LinkageEventHub& hub);
    ~LinkageEventSubscriber();

    // Path B (suspend takeover, SR-05) is a later batch and stays off by default. When the power
    // side gn switch is off, registration returns false: only path B is closed, the other
    // registrations are unaffected (AR-10).
    void SetTakeoverEnabled(bool enabled);

    // First registration attempt. Returns true only when every enabled category is registered.
    bool RegisterAll();

    // Called by an independent 1s timer. Each category retries at most 5 times, then its linkage
    // is closed and an event is recorded. Never blocks the caller for the backoff itself.
    void RetryPending();

    void UnregisterAll();

    // Called when the power manager SA disappears. The callbacks are now dead, but their
    // registered_ flags would otherwise stay true and RetryPending would skip them forever after
    // power restarts. Mark every category stale (pure memory, no IPC to a dead service) so the next
    // OnPowerServiceAdded re-registers them with a fresh retry budget.
    void InvalidateForRestart();

    // Called by the worker once the wakeup recompute finished, releasing the single flight latch.
    void FinishWakeup();

    void Dump(std::string& result) const;

private:
    enum class CallbackKind : size_t {
        SLEEP = 0,
        TAKEOVER,
        MODE,
        COUNT
    };
    static const char* KindName(CallbackKind kind);

    class SleepCallback;
    class TakeoverCallback;
    class ModeCallback;

    bool RegisterSleep();
    bool RegisterTakeover();
    bool RegisterMode();
    void NoteFailure(CallbackKind kind, const std::string& reason);
    void NoteSuccess(CallbackKind kind);

    // OnSyncSleep body, kept here so the stub stays a thin forwarder.
    void HandleSyncSleep(bool onForceSleep);
    void HandleSyncWakeup(bool onForceSleep);
    bool HandleTakeover(SuspendDeviceType type);
    void HandlePowerMode(PowerMode mode);

    static constexpr int32_t MAX_RETRY = 5;
    // One wakeup is deduplicated inside this window even after the latch was released.
    static constexpr int64_t WAKEUP_DEDUP_WINDOW_MS = 500;

    LinkageEventHub& hub_;
    bool takeoverEnabled_ {false};

    sptr<SleepCallback> sleepCb_;
    sptr<TakeoverCallback> takeoverCb_;
    sptr<ModeCallback> modeCb_;

    mutable std::mutex mutex_;
    bool registered_[static_cast<size_t>(CallbackKind::COUNT)] = {};
    int32_t retryCount_[static_cast<size_t>(CallbackKind::COUNT)] = {};
    bool givenUp_[static_cast<size_t>(CallbackKind::COUNT)] = {};
    int64_t failCount_[static_cast<size_t>(CallbackKind::COUNT)] = {};

    int64_t sleepCount_ = 0;
    int64_t wakeupCount_ = 0;
    int64_t wakeupDedupCount_ = 0;
    int64_t takeoverCount_ = 0;
    int64_t modeCount_ = 0;
    int64_t lastSyncSleepCostMs_ = 0;
    int64_t maxSyncSleepCostMs_ = 0;
    int64_t syncBudgetOverrun_ = 0;
    int64_t snapshotFailCount_ = 0;
    int64_t lastWakeupMs_ = 0;

    std::atomic<bool> wakeupInFlight_ {false};
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_EVENT_SUBSCRIBER_H
