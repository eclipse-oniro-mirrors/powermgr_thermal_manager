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

#include "linkage_event_subscriber.h"

#include <algorithm>

#include "linkage_state_store.h"
#include "linkage_validator.h"
#include "power_mgr_client.h"
#include "thermal_log.h"
#include "thermal_mgr_errors.h"

namespace OHOS {
namespace PowerMgr {
// Thin forwarders. The stubs already implement OnRemoteRequest, so only the business virtuals are
// overridden here. A nested class may access the private members of its enclosing class through an
// instance reference, which is why each stub keeps owner_.
class LinkageEventSubscriber::SleepCallback : public SyncSleepCallbackStub {
public:
    explicit SleepCallback(LinkageEventSubscriber& owner) : owner_(owner) {}
    ~SleepCallback() override = default;

    void OnSyncSleep(bool onForceSleep) override
    {
        owner_.HandleSyncSleep(onForceSleep);
    }

    void OnSyncWakeup(bool onForceSleep) override
    {
        owner_.HandleSyncWakeup(onForceSleep);
    }

private:
    LinkageEventSubscriber& owner_;
};

class LinkageEventSubscriber::TakeoverCallback : public TakeOverSuspendCallbackStub {
public:
    explicit TakeoverCallback(LinkageEventSubscriber& owner) : owner_(owner) {}
    ~TakeoverCallback() override = default;

    bool OnTakeOverSuspend(SuspendDeviceType type) override
    {
        return owner_.HandleTakeover(type);
    }

private:
    LinkageEventSubscriber& owner_;
};

class LinkageEventSubscriber::ModeCallback : public PowerModeCallbackStub {
public:
    explicit ModeCallback(LinkageEventSubscriber& owner) : owner_(owner) {}
    ~ModeCallback() override = default;

    void OnPowerModeChanged(PowerMode mode) override
    {
        owner_.HandlePowerMode(mode);
    }

private:
    LinkageEventSubscriber& owner_;
};

const char* LinkageEventSubscriber::KindName(CallbackKind kind)
{
    switch (kind) {
        case CallbackKind::SLEEP: return "syncSleep";
        case CallbackKind::TAKEOVER: return "takeoverSuspend";
        case CallbackKind::MODE: return "powerMode";
        default: return "unknown";
    }
}

LinkageEventSubscriber::LinkageEventSubscriber(LinkageEventHub& hub) : hub_(hub)
{
    sleepCb_ = new SleepCallback(*this);
    takeoverCb_ = new TakeoverCallback(*this);
    modeCb_ = new ModeCallback(*this);
}

LinkageEventSubscriber::~LinkageEventSubscriber()
{
    UnregisterAll();
}

void LinkageEventSubscriber::SetTakeoverEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    takeoverEnabled_ = enabled;
}

void LinkageEventSubscriber::NoteSuccess(CallbackKind kind)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t index = static_cast<size_t>(kind);
    registered_[index] = true;
    retryCount_[index] = 0;
    givenUp_[index] = false;
    THERMAL_HILOGI(COMP_SVC, "linkage: %{public}s callback registered", KindName(kind));
}

void LinkageEventSubscriber::NoteFailure(CallbackKind kind, const std::string& reason)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t index = static_cast<size_t>(kind);
    registered_[index] = false;
    failCount_[index]++;
    retryCount_[index]++;
    // AR-10: the first attempt plus 5 backoff retries, then close that linkage and report.
    if (retryCount_[index] > MAX_RETRY && !givenUp_[index]) {
        givenUp_[index] = true;
        THERMAL_HILOGE(COMP_SVC,
            "linkage: %{public}s registration gave up after %{public}d failures, linkage closed, reason=%{public}s",
            KindName(kind), retryCount_[index], reason.c_str());
        return;
    }
    THERMAL_HILOGW(COMP_SVC, "linkage: %{public}s registration failed (%{public}d), reason=%{public}s",
        KindName(kind), retryCount_[index], reason.c_str());
}

bool LinkageEventSubscriber::RegisterSleep()
{
    if (sleepCb_ == nullptr) {
        return false;
    }
    // Thermal takes DEFAULT and must not preempt HIGH (design doc 4.10.1).
    const bool ok = PowerMgrClient::GetInstance().RegisterSyncSleepCallback(sleepCb_, SleepPriority::DEFAULT);
    if (ok) {
        NoteSuccess(CallbackKind::SLEEP);
    } else {
        NoteFailure(CallbackKind::SLEEP, "RegisterSyncSleepCallback returned false");
    }
    return ok;
}

bool LinkageEventSubscriber::RegisterTakeover()
{
    if (takeoverCb_ == nullptr) {
        return false;
    }
    const bool ok = PowerMgrClient::GetInstance().RegisterSuspendTakeoverCallback(
        takeoverCb_, TakeOverSuspendPriority::DEFAULT);
    if (ok) {
        NoteSuccess(CallbackKind::TAKEOVER);
    } else {
        // AR-10: the power side gn switch being off makes this return false. Only path B is
        // closed, the other three categories keep working.
        NoteFailure(CallbackKind::TAKEOVER, "RegisterSuspendTakeoverCallback returned false, path B closed");
    }
    return ok;
}

bool LinkageEventSubscriber::RegisterMode()
{
    if (modeCb_ == nullptr) {
        return false;
    }
    const bool ok = PowerMgrClient::GetInstance().RegisterPowerModeCallback(modeCb_);
    if (ok) {
        NoteSuccess(CallbackKind::MODE);
    } else {
        NoteFailure(CallbackKind::MODE, "RegisterPowerModeCallback returned false");
    }
    return ok;
}

bool LinkageEventSubscriber::RegisterAll()
{
    bool takeoverEnabled = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        takeoverEnabled = takeoverEnabled_;
    }
    bool allOk = RegisterSleep();
    if (takeoverEnabled) {
        allOk = RegisterTakeover() && allOk;
    } else {
        THERMAL_HILOGI(COMP_SVC, "linkage: suspend takeover path B not enabled in this batch, skipped");
    }
    allOk = RegisterMode() && allOk;
    return allOk;
}

void LinkageEventSubscriber::RetryPending()
{
    bool needSleep = false;
    bool needTakeover = false;
    bool needMode = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        needSleep = !registered_[static_cast<size_t>(CallbackKind::SLEEP)] &&
            !givenUp_[static_cast<size_t>(CallbackKind::SLEEP)];
        needTakeover = takeoverEnabled_ && !registered_[static_cast<size_t>(CallbackKind::TAKEOVER)] &&
            !givenUp_[static_cast<size_t>(CallbackKind::TAKEOVER)];
        needMode = !registered_[static_cast<size_t>(CallbackKind::MODE)] &&
            !givenUp_[static_cast<size_t>(CallbackKind::MODE)];
    }
    // Registration is IPC, so it must happen outside the lock.
    if (needSleep) {
        (void)RegisterSleep();
    }
    if (needTakeover) {
        (void)RegisterTakeover();
    }
    if (needMode) {
        (void)RegisterMode();
    }
}

void LinkageEventSubscriber::UnregisterAll()
{
    bool takeoverEnabled = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        takeoverEnabled = takeoverEnabled_;
    }
    auto& client = PowerMgrClient::GetInstance();
    if (sleepCb_ != nullptr) {
        (void)client.UnRegisterSyncSleepCallback(sleepCb_);
    }
    if (takeoverEnabled && takeoverCb_ != nullptr) {
        (void)client.UnRegisterSuspendTakeoverCallback(takeoverCb_);
    }
    if (modeCb_ != nullptr) {
        (void)client.UnRegisterPowerModeCallback(modeCb_);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < static_cast<size_t>(CallbackKind::COUNT); ++i) {
        registered_[i] = false;
    }
}

void LinkageEventSubscriber::InvalidateForRestart()
{
    std::lock_guard<std::mutex> lock(mutex_);
    // A new power instance deserves a fresh retry budget; the old give-up verdict is void.
    for (size_t i = 0; i < static_cast<size_t>(CallbackKind::COUNT); ++i) {
        registered_[i] = false;
        givenUp_[i] = false;
        retryCount_[i] = 0;
    }
    THERMAL_HILOGW(COMP_SVC, "linkage: power service removed, registrations marked stale for restart");
}

void LinkageEventSubscriber::HandleSyncSleep(bool onForceSleep)
{
    const int64_t startMs = LinkageNowMs();
    auto& store = LinkageStateStore::GetInstance();
    store.UpdateScreenState(true);

    // AR-11: the snapshot must be durable before this callback returns. Forcing the fan to the
    // scene maximum and submitting an extra charge claim belong to AR-15 (FanSpeedArbiter, second
    // batch) and are deliberately not done here. No temperature pull, no IPC, no async wait.
    const int32_t saveRet = store.SaveSnapshot();

    LinkageEvent event;
    event.type = LinkageEventType::SLEEP_WAKEUP;
    event.source = LinkageSource::POWER;
    event.flag = true; // true means sleep, false means wakeup
    event.intValue = onForceSleep ? 1 : 0;
    event.timestampMs = startMs;
    (void)hub_.Post(event);

    const int64_t costMs = LinkageNowMs() - startMs;
    std::lock_guard<std::mutex> lock(mutex_);
    sleepCount_++;
    lastSyncSleepCostMs_ = costMs;
    maxSyncSleepCostMs_ = std::max(maxSyncSleepCostMs_, costMs);
    if (saveRet != ERR_OK) {
        // A failed snapshot must not block suspend (AR-11).
        snapshotFailCount_++;
        THERMAL_HILOGE(COMP_SVC, "linkage: snapshot save failed in OnSyncSleep, suspend continues");
    }
    if (costMs > LINKAGE_SYNC_BUDGET_MS) {
        syncBudgetOverrun_++;
        THERMAL_HILOGE(COMP_SVC, "linkage: OnSyncSleep over budget, cost=%{public}lld ms limit=%{public}lld ms",
            static_cast<long long>(costMs), static_cast<long long>(LINKAGE_SYNC_BUDGET_MS));
    }
}

void LinkageEventSubscriber::HandleSyncWakeup(bool onForceSleep)
{
    // AR-41: single flight. More than six trigger points may fire for one physical wakeup.
    bool expected = false;
    if (!wakeupInFlight_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lock(mutex_);
        wakeupDedupCount_++;
        return;
    }

    const int64_t now = LinkageNowMs();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lastWakeupMs_ > 0 && (now - lastWakeupMs_) < WAKEUP_DEDUP_WINDOW_MS) {
            wakeupDedupCount_++;
            wakeupInFlight_.store(false, std::memory_order_release);
            return;
        }
        lastWakeupMs_ = now;
        wakeupCount_++;
    }

    LinkageEvent event;
    event.type = LinkageEventType::SLEEP_WAKEUP;
    event.source = LinkageSource::POWER;
    event.flag = false; // wakeup
    event.intValue = onForceSleep ? 1 : 0;
    event.timestampMs = now;
    if (!hub_.Post(event)) {
        // Release the latch on failure, otherwise every later wakeup would be blocked forever.
        wakeupInFlight_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex_);
        wakeupDedupCount_++;
        THERMAL_HILOGE(COMP_SVC, "linkage: wakeup event rejected by queue, recompute skipped");
    }
}

void LinkageEventSubscriber::FinishWakeup()
{
    wakeupInFlight_.store(false, std::memory_order_release);
}

bool LinkageEventSubscriber::HandleTakeover(SuspendDeviceType type)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        takeoverCount_++;
    }
    LinkageEvent event;
    event.type = LinkageEventType::TAKEOVER_SUSPEND;
    event.source = LinkageSource::POWER;
    event.intValue = static_cast<int32_t>(type);
    (void)hub_.Post(event);
    // R-07b is not implemented yet, and it is additionally gated on active cooling by the manager.
    // Returning false never intercepts suspend, which is the correct answer for a fanless device:
    // the power side proceeds with the original SuspendDeviceType and the charging limit set by path
    // A keeps doing the work while the device sleeps.
    return false;
}

void LinkageEventSubscriber::HandlePowerMode(PowerMode mode)
{
    const int32_t raw = static_cast<int32_t>(mode);
    // AR-18: an illegal mode number is treated as NORMAL and reported, not propagated raw.
    const int32_t normalized = LinkageValidator::NormalizePowerMode(raw);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        modeCount_++;
    }
    LinkageEvent event;
    event.type = LinkageEventType::POWER_MODE;
    event.source = LinkageSource::POWER;
    event.intValue = normalized;
    (void)hub_.Post(event);
    // AR-04: never switch the mode from inside a mode callback. EnableMode's started_ guard would
    // silently drop the re-entrant call, so the only safe action here is to enqueue.
}

void LinkageEventSubscriber::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("LinkageEventSubscriber:\n");
    for (size_t i = 0; i < static_cast<size_t>(CallbackKind::COUNT); ++i) {
        const CallbackKind kind = static_cast<CallbackKind>(i);
        result.append("  ").append(KindName(kind));
        result.append(" registered=").append(registered_[i] ? "1" : "0");
        result.append(" retries=").append(std::to_string(retryCount_[i]));
        result.append(" fails=").append(std::to_string(failCount_[i]));
        // fails is the lifetime total while retryCount_ is the current consecutive streak and
        // is cleared by NoteSuccess(). Dumping both stops "registered=1 fails=1" from reading
        // as a live registration failure.
        result.append(" failStreak=").append(std::to_string(retryCount_[i]));
        result.append(" givenUp=").append(givenUp_[i] ? "1" : "0").append("\n");
    }
    result.append("  takeoverEnabled=").append(takeoverEnabled_ ? "1" : "0");
    result.append(" sleepPriority=DEFAULT takeoverPriority=DEFAULT\n");
    result.append("  sleepCount=").append(std::to_string(sleepCount_));
    result.append(" wakeupCount=").append(std::to_string(wakeupCount_));
    result.append(" wakeupDedup=").append(std::to_string(wakeupDedupCount_));
    result.append(" wakeupInFlight=").append(wakeupInFlight_.load(std::memory_order_acquire) ? "1" : "0");
    result.append("\n");
    result.append("  takeoverCount=").append(std::to_string(takeoverCount_));
    result.append(" modeCount=").append(std::to_string(modeCount_)).append("\n");
    result.append("  lastSyncSleepCostMs=").append(std::to_string(lastSyncSleepCostMs_));
    result.append(" maxSyncSleepCostMs=").append(std::to_string(maxSyncSleepCostMs_));
    result.append(" budgetMs=").append(std::to_string(LINKAGE_SYNC_BUDGET_MS));
    result.append(" overruns=").append(std::to_string(syncBudgetOverrun_));
    result.append(" snapshotFails=").append(std::to_string(snapshotFailCount_)).append("\n");
}
} // namespace PowerMgr
} // namespace OHOS
