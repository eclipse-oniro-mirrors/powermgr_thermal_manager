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

#include "linkage_worker.h"

#include <algorithm>

#include "constants.h"
#include "fan_fault_detect.h"
#include "linkage_worker_io.h"
#include "thermal_hisysevent.h"
#include "thermal_log.h"
#include "thermal_mgr_errors.h"

namespace OHOS {
namespace PowerMgr {
namespace {
std::string ChargeProtocolOf(const LinkageConfig* config)
{
    return (config != nullptr) ? config->chargeProtocol : std::string();
}
} // namespace

LinkageWorker::LinkageWorker(LinkageEventHub& hub, LinkageEventSubscriber& subscriber)
    : hub_(hub), subscriber_(subscriber), store_(LinkageStateStore::GetInstance()),
      charge_(ChargeArbiter::GetInstance()), fan_(FanSpeedArbiter::GetInstance()),
      perf_(PerfCapArbiter::GetInstance())
{
    // AR-25: with no active claim left the charge channels go back to "not intervene", which IS the
    // platform default for charging (not zero). cpu/gpu caps are merged and written by the
    // PerfCapArbiter (SR-08), whose "no limit" fallback restores the socperf platform default. The
    // fan platform default is 0 (stopped): a revoked fan claim means the kernel / platform takes
    // over, not "keep the last user space duty latched".
    arbiter_.SetPlatformDefault(LinkageResource::CHARGE_CURRENT, LINKAGE_VALUE_NOT_INTERVENE);
    arbiter_.SetPlatformDefault(LinkageResource::CHARGE_VOLTAGE, LINKAGE_VALUE_NOT_INTERVENE);
    arbiter_.SetPlatformDefault(LinkageResource::FAN_DUTY, 0);
}

LinkageWorker::~LinkageWorker()
{
    Stop();
}

void LinkageWorker::SetConfig(const LinkageConfig* config)
{
    // Must be called before Start() and not swapped afterwards: the aging timer thread reads it
    // without a lock, which is only safe while the pointer is immutable.
    config_ = config;
}

bool LinkageWorker::Start()
{
    if (running_.load()) {
        return true;
    }
    if (thread_.joinable()) {
        Stop();
    }
    // Seed the heartbeat before the thread exists, so the very first aging scan cannot mistake a
    // not-yet-started worker for a stuck one.
    registry_.Beat();
    running_.store(true);
    thread_ = std::thread(&LinkageWorker::Loop, this);
    THERMAL_HILOGI(COMP_SVC, "linkage: worker started");
    return true;
}

void LinkageWorker::Stop()
{
    running_.store(false);
    // Wake the loop out of WaitPop so shutdown does not wait for the poll timeout.
    hub_.WakeAll();
    if (thread_.joinable()) {
        thread_.join();
    }
    // Thread joined: safe to reset worker-thread-only policy state so a restart re-applies it.
    lastPolicyMode_ = -1;
}

bool LinkageWorker::IsRunning() const
{
    return running_.load();
}

void LinkageWorker::Loop()
{
    while (running_.load()) {
        // Heartbeat on EVERY iteration, including idle ones. AR-42 freezes P0/P1 aging when this
        // stops, so it must not depend on there being work to do.
        registry_.Beat();
        const int64_t now = LinkageNowMs();
        // Neither of these ever sleeps for a backoff: they are small state machines checked each
        // iteration, so the heartbeat keeps beating during the 3x500ms wakeup retry sequence.
        ProcessWakeupRetry(now);
        ProcessSpikeRecheck(now);
        ProcessDeferredLevel(now);
        ProcessFan(now);
        ProcessPerfCaps(now);
        if (!running_.load()) {
            break;
        }
        LinkageEvent event;
        if (hub_.WaitPop(event, WORKER_POLL_MS)) {
            HandleEvent(event);
        }
    }
    THERMAL_HILOGI(COMP_SVC, "linkage: worker loop exited");
}

void LinkageWorker::HandleEvent(const LinkageEvent& event)
{
    const int64_t startMs = LinkageNowMs();
    std::string reason;
    if (!validator_.Validate(event, reason)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            droppedCount_++;
        }
        hub_.RecordTrace(event, "validate", reason);
        return;
    }
    if (!guard_.AllowEvent(event)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            blockedCount_++;
        }
        hub_.RecordTrace(event, "antiloop", "blocked by guard");
        return;
    }

    DispatchEvent(event);
    ArbitrateAndSubmit();
    AccountChainCost(event, startMs);
}

void LinkageWorker::DispatchEvent(const LinkageEvent& event)
{
    switch (event.type) {
        case LinkageEventType::POWER_MODE:
            HandlePowerMode(event);
            break;
        case LinkageEventType::SLEEP_WAKEUP:
            if (event.flag) {
                HandleSleep(event);
            } else {
                HandleWakeup(event);
            }
            break;
        case LinkageEventType::TAKEOVER_SUSPEND:
            // SR-05 path B is a later batch. Observe only, and keep the state false: thermal never
            // actually intercepts suspend here, so reporting takeoverActive=true would be a lie.
            store_.UpdateTakeover(false);
            hub_.RecordTrace(event, "takeover", "observed, not intercepting");
            break;
        case LinkageEventType::THERMAL_LEVEL:
            HandleThermalLevel(event);
            break;
        case LinkageEventType::BATTERY_STATE:
            HandleBatteryState(event);
            break;
        case LinkageEventType::POWER_REMOVED:
            HandlePowerRemoved(event);
            break;
        default:
            break;
    }
}

void LinkageWorker::AccountChainCost(const LinkageEvent& event, int64_t startMs)
{
    const int64_t costMs = LinkageNowMs() - startMs;
    bool alarm = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handledCount_++;
        maxChainCostMs_ = std::max(maxChainCostMs_, costMs);
        if (costMs > LINKAGE_CHAIN_ALARM_MS) {
            chainAlarmCount_++;
            alarm = true;
        }
    }
    if (!alarm) {
        return;
    }
    // 500ms is an ALARM threshold for the whole chain, NOT a synchronous budget (table 49).
    THERMAL_HILOGE(COMP_SVC, "linkage: chain cost %{public}lld ms over alarm threshold",
        static_cast<long long>(costMs));
    hub_.RecordTrace(event, "chain", "over 500ms alarm threshold");
}

void LinkageWorker::HandlePowerMode(const LinkageEvent& event)
{
    const int32_t mode = LinkageValidator::NormalizePowerMode(event.intValue);
    if (mode != event.intValue) {
        // SR-07 IR-04: an illegal mode number is treated as NORMAL and recorded as an event.
        hub_.RecordTrace(event, "mode", "illegal mode degraded to NORMAL");
    }
    store_.UpdatePowerMode(mode);
    // SR-07 IR-04: apply the new mode's threshold offset immediately (<=300ms) rather than waiting
    // for the next temperature sample. ReevaluatePolicyForModeChange locks ThermalService::mutex_,
    // serializing with the sensor report path; it only re-runs the normal policy cycle.
    LinkageWorkerIo::ReevaluatePolicy();
    // This batch never answers a mode change with another mode change, so the reverse trigger
    // forbidden by AR-04 cannot happen. PowerModeModule::EnableMode silently drops re-entrant calls
    // (started_ guard), which is why a cooldown alone would not be enough if SR-12 later adds
    // mode switching here; it must go through AntiLoopGuard::AllowReverseModeSwitch.
    hub_.RecordTrace(event, "mode", "state updated, no reverse switch");
}

void LinkageWorker::HandleSleep(const LinkageEvent& event)
{
    store_.UpdateScreenState(true);
    // The snapshot was already persisted INSIDE OnSyncSleep (AR-11): the process is frozen right
    // after that callback returns, so this asynchronous path must not be the one writing it.
    // Leases use CLOCK_MONOTONIC, which does not advance during suspend, so a long sleep cannot
    // falsely age out protection claims.
    hub_.RecordTrace(event, "sleep", "screen state recorded");
}

void LinkageWorker::HandleWakeup(const LinkageEvent& event)
{
    const int64_t now = LinkageNowMs();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wakeupPending_ = true;
        wakeupAttempts_ = 0;
        wakeupStartedMs_ = now;
        // Attempt on the next loop iteration. Never pull temperature on this path directly, so a
        // burst of wakeup callbacks cannot stack up blocking HDI calls.
        wakeupNextAttemptMs_ = now;
        snapshotFloorSinceMs_ = 0;
        snapshotEscalated_ = false;
    }
    store_.UpdateScreenState(false);
    hub_.RecordTrace(event, "wakeup", "recompute scheduled");
}

void LinkageWorker::HandleThermalLevel(const LinkageEvent& event)
{
    // T55: the recomputed result of SetScene / UpdateThermalState(isImmed=true) arrives here as a
    // THERMAL sourced claim. isImmed only affects scheduling latency, never whether arbitration
    // happens, so this path is not a bypass of the arbiter.
    if (spikePending_) {
        // A temperature-spike episode owns the verdict until ProcessSpikeRecheck resolves it. The
        // policy may already have published the spike level, but committing it here would bypass the
        // measured-recompute hold, so defer to the recheck (mirrors TryMeasuredRecompute).
        hub_.RecordTrace(event, "thermal_level", "held: spike episode in flight");
        return;
    }
    bool valid = false;
    const uint32_t level = LinkageValidator::NormalizeLevel(event.intValue, valid);
    if (!valid) {
        THERMAL_HILOGE(COMP_SVC, "linkage: illegal thermal level %{public}d degraded to HOT",
            event.intValue);
        hub_.RecordTrace(event, "thermal_level", "illegal level degraded to HOT");
    }
    CommitLevel(level, LinkageNowMs(), event.seq);
}

void LinkageWorker::HandleBatteryState(const LinkageEvent& event)
{
    store_.UpdateChargeState(event.flag);
    if (event.flag) {
        // Charging resumed: re-register the protection claims for the current level.
        RegisterChargeClaims(store_.GetState().level, LinkagePriority::P0_THERMAL_PROTECT, event.seq);
        hub_.RecordTrace(event, "battery", "charging, claims refreshed");
        return;
    }
    // Not charging: a charging limit is meaningless, and leaving it registered would keep the old
    // value latched in the driver. Revoke both halves so -1 is actually submitted.
    RevokeChargeClaims(LinkageSource::THERMAL_LINKAGE);
    hub_.RecordTrace(event, "battery", "not charging, claims revoked");
}

void LinkageWorker::HandlePowerRemoved(const LinkageEvent& event)
{
    // The power callbacks must not be renewed against a dead service; the subscriber marks them
    // stale so a restart re-registers them.
    hub_.RecordTrace(event, "power_removed", "power service gone, registrations marked stale");
}

bool LinkageWorker::ReadClusterLevels(std::vector<uint32_t>& out, uint32_t& maxLevel) const
{
    return LinkageWorkerIo::ReadClusterLevels(out, maxLevel);
}

uint32_t LinkageWorker::ReadPolicyLevel() const
{
    std::vector<uint32_t> clusters;
    uint32_t level = LINKAGE_LEVEL_HOT;
    if (!ReadClusterLevels(clusters, level)) {
        // AR-21: unavailable policy data must never be interpreted as "not hot".
        return LinkageValidator::ConservativeLevel();
    }
    return level;
}

size_t LinkageWorker::ReadSensorTemps(std::map<std::string, int32_t>& out) const
{
    return LinkageWorkerIo::ReadSensorTemps(out);
}

bool LinkageWorker::TryMeasuredRecompute()
{
    if (!LinkageWorkerIo::PollThermalInfo()) {
        return false;
    }
    // Reuse the existing pull entry point. It reads the HDI thermal zones and feeds
    // HandleThermalCallbackEvent -> OnTemperatureChanged -> NotifyObserver ->
    // ThermalPolicy::OnSensorInfoReported synchronously, so level arbitration stays inside
    // ThermalPolicy and actions stay inside ThermalActionManager. This class never computes a
    // level itself and never writes an action node.
    std::map<std::string, int32_t> temps;
    if (ReadSensorTemps(temps) == 0) {
        // GetThermalInfo can return ERR_OK without recomputing anything: HandleThermalCallbackEvent
        // short circuits when the temp report switch is off, and that flag has no getter. Requiring
        // at least one valid sample is the honest way to tell "measured" from "no data", otherwise
        // the wakeup fallback table would never be reached on such a build.
        return false;
    }
    std::vector<uint32_t> clusters;
    uint32_t level = LINKAGE_LEVEL_HOT;
    if (!ReadClusterLevels(clusters, level)) {
        level = LinkageValidator::ConservativeLevel();
    }
    const int64_t now = LinkageNowMs();
    bool spike = false;
    const bool hold = UpdateThermalWithSpikeGuard(temps, now, spike);
    const std::vector<std::pair<std::string, int32_t>> detail(temps.begin(), temps.end());
    store_.UpdateThermalDetail(clusters, detail);
    if (hold) {
        if (spike) {
            THERMAL_HILOGW(COMP_SVC, "linkage: temperature spike detected, holding previous level");
        }
        return true;
    }
    CommitLevel(level, now, 0);
    return true;
}

bool LinkageWorker::UpdateThermalWithSpikeGuard(const std::map<std::string, int32_t>& temps, int64_t now,
    bool& spike)
{
    spike = false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (spikePending_) {
        // An episode is already in flight; ProcessSpikeRecheck owns the verdict.
        return true;
    }
    for (const auto& item : temps) {
        auto prev = lastTemps_.find(item.first);
        if (prev == lastTemps_.end()) {
            continue;
        }
        // Temperatures are MILLI-degrees, so the 8 degree threshold must be compared in milli units.
        // Widen first: the raw difference of two int32 samples could overflow.
        if ((static_cast<int64_t>(item.second) - prev->second) >= LINKAGE_TEMP_SPIKE_DELTA_MILLI) {
            spike = true;
            break;
        }
    }
    if (!spike) {
        lastTemps_ = temps;
        return false;
    }
    spikePending_ = true;
    spikeRecheckAtMs_ = now + LINKAGE_SPIKE_RECHECK_MS;
    spikeCount_++;
    // Keep the PRE-spike baseline. Comparing the recheck against the spike itself would make every
    // glitch look confirmed.
    return true;
}

void LinkageWorker::ProcessWakeupRetry(int64_t now)
{
    bool attempt = false;
    bool escalate = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (wakeupPending_) {
            attempt = (now >= wakeupNextAttemptMs_);
        } else if (snapshotFloorSinceMs_ != 0) {
            // Keep trying to recover a measured level while running on the snapshot floor.
            attempt = (now >= wakeupNextAttemptMs_);
            escalate = (!snapshotEscalated_ &&
                (now - snapshotFloorSinceMs_) >= LINKAGE_SNAPSHOT_ESCALATE_MS);
        }
    }
    if (escalate) {
        EscalateSnapshotLevel();
    }
    if (!attempt) {
        return;
    }
    RunWakeupAttempt();
}

void LinkageWorker::EscalateSnapshotLevel()
{
    uint32_t level = LINKAGE_LEVEL_HOT;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshotEscalated_ = true;
        // Table 50 row 4: this is the ONLY condition under which the snapshot level is raised.
        level = std::min(snapshotLevel_ + 1, LINKAGE_LEVEL_MAX);
    }
    THERMAL_HILOGE(COMP_SVC, "linkage: no measured temp 10s after snapshot fallback, escalate to %{public}u",
        level);
    CommitLevel(level, LinkageNowMs(), 0, LinkageLevelSource::SNAPSHOT_ESCALATED);
}

void LinkageWorker::RunWakeupAttempt()
{
    // Outside every lock: this pulls the HDI and may use the 200ms async budget.
    const bool ok = TryMeasuredRecompute();
    bool finished = false;
    bool fallback = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        finished = RecordWakeupResultLocked(ok, fallback);
    }
    if (fallback) {
        // File IO, so it must stay outside the lock.
        ApplyWakeupFallback();
    }
    if (finished) {
        // Release the single flight latch on EVERY terminal state, otherwise the next wakeup would
        // be blocked forever (AR-41).
        subscriber_.FinishWakeup();
    }
}

bool LinkageWorker::RecordWakeupResultLocked(bool ok, bool& fallback)
{
    const int64_t doneMs = LinkageNowMs();
    if (wakeupPending_) {
        wakeupAttempts_++;
        if (ok) {
            wakeupPending_ = false;
            snapshotFloorSinceMs_ = 0;
            snapshotEscalated_ = false;
            wakeupRecomputeCount_++;
            lastWakeupCostMs_ = doneMs - wakeupStartedMs_;
            return true;
        }
        if (wakeupAttempts_ < LINKAGE_WAKEUP_RETRY) {
            wakeupRetryCount_++;
            wakeupNextAttemptMs_ = doneMs + LINKAGE_WAKEUP_RETRY_INTERVAL_MS;
            return false;
        }
        wakeupPending_ = false;
        lastWakeupCostMs_ = doneMs - wakeupStartedMs_;
        fallback = true;
        return true;
    }
    if (snapshotFloorSinceMs_ == 0) {
        return false;
    }
    if (!ok) {
        wakeupNextAttemptMs_ = doneMs + LINKAGE_WAKEUP_RETRY_INTERVAL_MS;
        return false;
    }
    snapshotFloorSinceMs_ = 0;
    snapshotEscalated_ = false;
    wakeupRecomputeCount_++;
    lastWakeupCostMs_ = doneMs - wakeupStartedMs_;
    THERMAL_HILOGI(COMP_SVC, "linkage: measured level recovered after snapshot fallback");
    return true;
}

void LinkageWorker::ApplyWakeupFallback()
{
    ThermalLinkageState snapshot;
    const LinkageSnapshotStatus status = store_.LoadSnapshot(snapshot);
    const int64_t now = LinkageNowMs();
    uint32_t level = LINKAGE_LEVEL_HOT;
    LinkageLevelSource source = LinkageLevelSource::CONSERVATIVE;
    if (status == LinkageSnapshotStatus::OK) {
        // Table 50 row 3: the snapshot level is a FLOOR. It must never be cleared to zero just
        // because the temperature could not be read.
        level = LinkageValidator::NormalizeLevel(static_cast<int32_t>(snapshot.level));
        source = LinkageLevelSource::SNAPSHOT_FLOOR;
    } else {
        // Row 5: expired / corrupt / missing -> conservative HOT(3), never "not hot".
        level = LinkageValidator::ConservativeLevel();
        source = LinkageLevelSource::CONSERVATIVE;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshotLevel_ = level;
        snapshotEscalated_ = false;
        // Only a usable snapshot starts the 10s escalation clock; with no snapshot there is nothing
        // to escalate from and the conservative level already applies.
        snapshotFloorSinceMs_ = (status == LinkageSnapshotStatus::OK) ? now : 0;
        wakeupNextAttemptMs_ = now + LINKAGE_WAKEUP_RETRY_INTERVAL_MS;
        wakeupFallbackCount_++;
    }
    THERMAL_HILOGE(COMP_SVC, "linkage: wakeup recompute failed 3 times, snapshot=%{public}s level=%{public}u",
        LinkageSnapshotStatusName(status), level);
    CommitLevel(level, now, 0, source);
}

void LinkageWorker::ProcessSpikeRecheck(int64_t now)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!spikePending_ || now < spikeRecheckAtMs_) {
            return;
        }
    }
    const bool pulled = LinkageWorkerIo::PollThermalInfo();
    std::map<std::string, int32_t> temps;
    const size_t valid = pulled ? ReadSensorTemps(temps) : 0;
    const uint32_t level = ReadPolicyLevel();
    CommitRecheckResult(temps, valid, level, ConfirmSpike(temps, valid));
}

void LinkageWorker::ProcessDeferredLevel(int64_t now)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (spikePending_) {
            // The spike episode owns the verdict until its recheck resolves; keep the fall pending.
            return;
        }
    }
    uint32_t level = 0;
    uint64_t seq = 0;
    bool due = guard_.TakeDuePendingThermalLevel(now, level, seq);
    if (!due) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!deferredLevelValid_ || now < deferredLevelDueAtMs_) {
            return;
        }
        level = deferredLevel_;
        seq = deferredLevelSeq_;
        deferredLevelValid_ = false;
        deferredLevelDueAtMs_ = 0;
    }
    LinkageEvent event;
    event.type = LinkageEventType::THERMAL_LEVEL;
    event.source = LinkageSource::THERMAL;
    event.intValue = static_cast<int32_t>(level);
    event.seq = seq;
    const int64_t startMs = LinkageNowMs();
    HandleThermalLevel(event);
    ArbitrateAndSubmit();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deferredLevelCount_++;
    }
    AccountChainCost(event, startMs);
    hub_.RecordTrace(event, "antiloop", "deferred level applied after window");
}

bool LinkageWorker::ConfirmSpike(const std::map<std::string, int32_t>& temps, size_t valid)
{
    bool confirmed = false;
    std::lock_guard<std::mutex> lock(mutex_);
    spikePending_ = false;
    spikeRecheckAtMs_ = 0;
    if (valid > 0) {
        for (const auto& item : temps) {
            auto prev = lastTemps_.find(item.first);
            if (prev != lastTemps_.end() &&
                (static_cast<int64_t>(item.second) - prev->second) >= LINKAGE_TEMP_SPIKE_DELTA_MILLI) {
                confirmed = true;
                break;
            }
        }
        lastTemps_ = temps;
    }
    // Only a CONFIRMED rise extends the rise-only window. A glitch used to extend it too, which
    // froze a high level for 10s on a single bad reading and delayed a legitimate cool-down. The
    // window is what protects a real spike from being cancelled by the very sample that follows it,
    // so it must stay tied to the confirmation result.
    if (confirmed) {
        spikeRiseOnlyUntilMs_ = LinkageNowMs() + LINKAGE_SPIKE_RISE_ONLY_MS;
    }
    return confirmed;
}

void LinkageWorker::CommitRecheckResult(const std::map<std::string, int32_t>& temps, size_t valid,
    uint32_t level, bool confirmed)
{
    if (valid == 0) {
        // The recheck itself failed. End the episode rather than holding forever, and stay
        // conservative: CommitLevel still honours the rise-only window.
        CommitLevel(level, LinkageNowMs(), 0);
        THERMAL_HILOGE(COMP_SVC, "linkage: spike recheck got no valid sample, staying conservative");
        return;
    }
    std::vector<std::pair<std::string, int32_t>> detail(temps.begin(), temps.end());
    std::vector<uint32_t> realClusters;
    uint32_t ignored = LINKAGE_LEVEL_HOT;
    if (ReadClusterLevels(realClusters, ignored)) {
        store_.UpdateThermalDetail(realClusters, detail);
    }
    // A confirmed rise commits the higher level; a glitch tries to commit a lower one, which
    // CommitLevel blocks inside the rise-only window.
    CommitLevel(level, LinkageNowMs(), 0);
    THERMAL_HILOGW(COMP_SVC, "linkage: spike recheck done, confirmed=%{public}d", confirmed ? 1 : 0);
}

void LinkageWorker::ProcessFan(int64_t now)
{
    // SR-10 (AR-29..AR-33). Runs every loop iteration like the other state machines: the fan level
    // walks one step per second toward the scene-corrected target, and the 3s readback verification
    // is driven here without ever sleeping. Level/scene changes are picked up from the store, so no
    // event handler needs to know about the fan.
    if (config_ == nullptr || !config_->fanValid || !config_->fanEnable) {
        return;
    }
    const ThermalLinkageState state = store_.GetState();
    const FanScene scene = MakeFanScene(state);
    const int32_t duty = fan_.Evaluate(state.level, MaxSensorTemp(state), scene, now);
    const bool changed = SubmitFanDutyIfChanged(duty);
    fan_.ProcessVerify(now);
    ReportFanFaultIfAny();
    if (changed) {
        ArbitrateAndSubmit();
    } else if (fan_.HasPendingDuty(now)) {
        SubmitPendingFanDuty(now);
    }
}

FanScene LinkageWorker::MakeFanScene(const ThermalLinkageState& state)
{
    FanScene scene;
    scene.charging = state.charging;
    scene.screenOff = state.screenOff;
    scene.powerMode = state.powerMode;
    return scene;
}

int32_t LinkageWorker::MaxSensorTemp(const ThermalLinkageState& state)
{
    int32_t maxTemp = 0;
    for (const auto& item : state.sensorTemps) {
        maxTemp = std::max(maxTemp, item.second);
    }
    return maxTemp;
}

bool LinkageWorker::SubmitFanDutyIfChanged(int32_t duty)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (duty == lastFanDuty_) {
            return false;
        }
        lastFanDuty_ = duty;
    }
    if (duty < 0) {
        registry_.Revoke(LinkageResource::FAN_DUTY, LinkageSource::THERMAL_LINKAGE);
        return true;
    }
    // P0: fan cooling is thermal protection. It freezes with the other P0 claims when the worker is
    // stuck (AR-42), so a hung worker never silently stops the fan.
    LinkageClaim claim;
    claim.resource = LinkageResource::FAN_DUTY;
    claim.source = LinkageSource::THERMAL_LINKAGE;
    claim.priority = LinkagePriority::P0_THERMAL_PROTECT;
    claim.seq = ++fanClaimSeq_;
    claim.value = duty;
    claim.expireAtMs = 0;
    registry_.Upsert(claim);
    return true;
}

void LinkageWorker::SubmitPendingFanDuty(int64_t now)
{
    // A deferred write (HDI proxy not up yet at boot, or a stall retry) is due. lastFanDuty_ already
    // holds this duty, so the changed-dedup above would strand it; re-submit here under submitMutex_,
    // the same single ordered writer as every other hardware exit.
    std::lock_guard<std::mutex> submitLock(submitMutex_);
    // Re-read under the lock: the aging timer may have submitted (and cleared) the pending duty
    // between the check above and this lock. Submitting a stale -1 would clamp to 0% and stop a hot
    // fan, so guard on a non-negative value read inside the same critical section.
    const int32_t pending = fan_.PendingDuty();
    if (pending < 0 || !fan_.HasPendingDuty(now)) {
        return;
    }
    const int32_t ret = fan_.Submit(pending, now);
    if (ret != ERR_OK && ret != LINKAGE_FAN_HDI_UNAVAILABLE) {
        THERMAL_HILOGE(COMP_SVC, "linkage: fan pending submit failed ret=%{public}d", ret);
    }
}

void LinkageWorker::ReportFanFaultIfAny()
{
    std::string faultInfo;
    if (!fan_.ConsumeFaultEvent(faultInfo)) {
        return;
    }
    // AR-32: the fault event is written here (worker keeps the hisysevent include), the arbiter
    // itself stays free of that dependency so it remains host testable.
    WriteFanFaultEvent(FAN_FAULT_TOO_SLOW, faultInfo);
    std::lock_guard<std::mutex> lock(mutex_);
    fanFaultCount_++;
}

void LinkageWorker::ProcessPerfCaps(int64_t now)
{
    // SR-08 (AR-22..AR-25). Runs every loop iteration after ProcessFan so the ladder gate always
    // sees the freshest fan ceiling. Demands arrive from the legacy action path (SetCap) and from
    // any linkage source; the gate decides whether they may take effect, Submit writes only the
    // changed effective caps through the single socperf exit. Without a perf_cap mapping this is
    // a no-op and the legacy direct write keeps protecting the device.
    if (config_ == nullptr || !config_->perfValid) {
        return;
    }
    const ThermalLinkageState state = store_.GetState();
    // SR-08 policy extension: a cold device may still need a frequency cap for power policy.
    // Poll driven (like the fan/perf arbitration itself): the store mode is the truth, so boot
    // and missed POWER_MODE events are covered without touching the event handler.
    if (state.powerMode != lastPolicyMode_) {
        lastPolicyMode_ = state.powerMode;
        ApplyPerfPolicy(state.powerMode);
    }
    FanScene scene;
    scene.charging = state.charging;
    scene.screenOff = state.screenOff;
    scene.powerMode = state.powerMode;
    perf_.UpdateLadder(state.level, fan_.IsAtSceneCeiling(scene), now);
    // Serialized against the aging timer thread exactly like the fan and charge writes.
    std::lock_guard<std::mutex> submitLock(submitMutex_);
    const int32_t ret = perf_.Submit(now);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        perfSubmitCount_++;
    }
    if (ret != ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "linkage: perf cap submit failed ret=%{public}d", ret);
    }
}

void LinkageWorker::ApplyPerfPolicy(int32_t mode)
{
    // SR-08 policy extension: register the mode's policy caps as POWER sourced demands; they
    // bypass the fan-first ladder gate in PerfCapArbiter (performance policy, not heat
    // protection). Resources the mode does not list are revoked (-1) so leaving power save
    // actually releases the cap. On POWER_REMOVED the caps are deliberately KEPT: the last
    // known mode stays valid until the power service returns and reports a new one, and a
    // lingering performance cap is the conservative direction.
    if (config_ == nullptr || !config_->perfValid) {
        return;
    }
    auto modeIt = config_->perfPolicyByMode.find(mode);
    for (const auto& res : config_->perfResId) {
        int64_t value = LINKAGE_VALUE_NOT_INTERVENE;
        if (modeIt != config_->perfPolicyByMode.end()) {
            auto found = modeIt->second.find(res.first);
            if (found != modeIt->second.end()) {
                value = found->second;
            }
        }
        perf_.SetCap(res.first, value, LinkageSource::POWER, ++policyCapSeq_);
    }
}

void LinkageWorker::CommitLevel(uint32_t level, int64_t now, uint64_t seq, LinkageLevelSource source)
{
    // A zero seq means the caller has no producer sequence (spike recheck, wakeup fallback,
    // escalation). Downstream arbiters drop registrations with seq < slot.seq, so a constant 0
    // would disable that guard and let a delayed value overwrite a newer one. Fall back to a
    // worker-local monotonic counter so every commit still advances the sequence.
    if (seq == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        seq = ++levelSeq_;
    }
    const uint32_t normalized = LinkageValidator::NormalizeLevel(static_cast<int32_t>(level));
    // Read the previous level BEFORE taking the lock: store_ has its own mutex and nesting it here
    // would add an unnecessary lock order edge.
    const uint32_t previous = store_.GetState().level;
    uint32_t effective = normalized;
    bool blocked = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (now < spikeRiseOnlyUntilMs_ && normalized < previous) {
            effective = previous;
            blocked = true;
            // Remember the dropped level and apply it once the rise-only window ends. Keeping the
            // original seq is unsafe here: RegisterChargeClaims(effective) below already consumes
            // it, so let the deferred commit allocate a fresh worker-local sequence.
            deferredLevelValid_ = true;
            deferredLevel_ = normalized;
            deferredLevelSeq_ = 0;
            deferredLevelDueAtMs_ = spikeRiseOnlyUntilMs_;
        } else {
            // Any applied level supersedes older pending drops (both the cooldown-held one in the
            // guard and the rise-only-held one here).
            deferredLevelValid_ = false;
            deferredLevelDueAtMs_ = 0;
        }
    }
    store_.UpdateLevel(effective, source);
    RegisterChargeClaims(effective, LinkagePriority::P0_THERMAL_PROTECT, seq);
    if (blocked) {
        THERMAL_HILOGI(COMP_SVC, "linkage: drop to %{public}u deferred until rise-only window ends, keep %{public}u",
            normalized, effective);
    } else {
        guard_.ClearPendingThermalLevel();
    }
}

void LinkageWorker::RegisterChargeClaims(uint32_t level, LinkagePriority priority, uint64_t seq,
    LinkageSource source)
{
    if (config_ == nullptr || !config_->valid) {
        // No linkage config node: degrade by not registering, never block (AR-09 / table 53).
        return;
    }
    const uint32_t normalized = LinkageValidator::NormalizeLevel(static_cast<int32_t>(level));
    const std::string protocol = config_->chargeProtocol;

    auto current = config_->chargeCurrentByLevel.find(normalized);
    if (current != config_->chargeCurrentByLevel.end()) {
        LinkageClaim claim;
        claim.resource = LinkageResource::CHARGE_CURRENT;
        claim.source = source;
        claim.priority = priority;
        claim.seq = seq;
        claim.value = current->second;
        claim.expireAtMs = 0; // the registry fills now + lease, so no claim can be immortal
        registry_.Upsert(claim);
        charge_.SetCurrent(protocol, current->second, source, seq);
    } else {
        // An absent level means "no claim". Revoking explicitly matters: leaving the previous
        // claim in place would keep limiting for a whole lease after the device cooled down.
        registry_.Revoke(LinkageResource::CHARGE_CURRENT, source);
        charge_.SetCurrent(protocol, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE), source, seq);
    }

    auto voltage = config_->chargeVoltageByLevel.find(normalized);
    if (voltage != config_->chargeVoltageByLevel.end()) {
        LinkageClaim claim;
        claim.resource = LinkageResource::CHARGE_VOLTAGE;
        claim.source = source;
        claim.priority = priority;
        claim.seq = seq;
        claim.value = voltage->second;
        claim.expireAtMs = 0;
        registry_.Upsert(claim);
        charge_.SetVoltage(protocol, voltage->second, source, seq);
    } else {
        registry_.Revoke(LinkageResource::CHARGE_VOLTAGE, source);
        charge_.SetVoltage(protocol, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE), source, seq);
    }
}

void LinkageWorker::RevokeChargeClaims(LinkageSource source)
{
    registry_.Revoke(LinkageResource::CHARGE_CURRENT, source);
    registry_.Revoke(LinkageResource::CHARGE_VOLTAGE, source);
    const std::string protocol = ChargeProtocolOf(config_);
    charge_.RevokeChannel(protocol, source, true);
    charge_.RevokeChannel(protocol, source, false);
}

void LinkageWorker::ArbitrateAndSubmit()
{
    std::vector<LinkageDecision> decisions;
    // Decide is pure memory and must stay inside 1ms. On overrun it returns the previous effective
    // values with changed=false for every key, so a partial submit can never happen (AR-06).
    if (!arbiter_.DecideAll(registry_, decisions)) {
        THERMAL_HILOGE(COMP_SVC, "linkage: decide over budget, keeping previous effective values");
        return;
    }
    SubmitDecisions(decisions);
}

void LinkageWorker::SubmitDecisions(const std::vector<LinkageDecision>& decisions)
{
    bool chargeChanged = false;
    bool fanChanged = false;
    int32_t fanDuty = 0;
    for (const auto& decision : decisions) {
        if (!decision.changed) {
            // AR-24: an unchanged key is only renewed, never re-written.
            continue;
        }
        if (decision.resource == LinkageResource::CHARGE_CURRENT ||
            decision.resource == LinkageResource::CHARGE_VOLTAGE) {
            chargeChanged = true;
        } else if (decision.resource == LinkageResource::FAN_DUTY) {
            // SR-10: the arbitrated fan duty goes through the single PWM exit. A relaxed decision
            // (effective value -1, no claim left) maps to duty 0 = stopped, the platform default.
            fanChanged = true;
            fanDuty = (decision.effectiveValue < 0) ? 0 : static_cast<int32_t>(decision.effectiveValue);
        }
        // cpu/gpu caps are handled by PerfCapArbiter::Submit (SR-08): the ladder gate and the
        // two-stage relaxation live there, fed by ProcessPerfCaps, not by the claim registry.
    }
    if (fanChanged) {
        std::lock_guard<std::mutex> submitLock(submitMutex_);
        const int32_t ret = fan_.Submit(fanDuty, LinkageNowMs());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fanSubmitCount_++;
        }
        if (ret != ERR_OK) {
            THERMAL_HILOGE(COMP_SVC, "linkage: fan submit failed ret=%{public}d", ret);
        }
    }
    if (!chargeChanged) {
        return;
    }
    // Submit is the asynchronous half of the split: one single HDI write, outside mutex_, and
    // serialized against the aging timer thread by submitMutex_.
    std::lock_guard<std::mutex> submitLock(submitMutex_);
    const int32_t ret = charge_.Submit();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        chargeSubmitCount_++;
    }
    if (ret != ERR_OK) {
        THERMAL_HILOGE(COMP_SVC, "linkage: charge submit failed ret=%{public}d", ret);
    }
}

void LinkageWorker::RenewLeases()
{
    // Independent 30s timer. It keeps renewing even when the worker is busy or stuck, which is
    // exactly what table 52 requires; the stuck detection then freezes P0/P1 aging instead.
    const size_t renewed = registry_.RenewAll();
    std::lock_guard<std::mutex> lock(mutex_);
    renewCount_ += static_cast<int64_t>(renewed);
}

void LinkageWorker::ScanAging()
{
    std::vector<LinkageClaim> expired;
    const size_t removed = registry_.AgeOut(expired);
    if (removed == 0) {
        return;
    }
    const std::string protocol = ChargeProtocolOf(config_);
    for (const auto& claim : expired) {
        // An expired lease MUST reach the driver. Without this the old limit stays latched and
        // "aging out" would silently keep limiting forever.
        if (claim.resource == LinkageResource::CHARGE_CURRENT) {
            charge_.RevokeChannel(protocol, claim.source, true);
        } else if (claim.resource == LinkageResource::CHARGE_VOLTAGE) {
            charge_.RevokeChannel(protocol, claim.source, false);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        agingRemoved_ += static_cast<int64_t>(removed);
    }
    ArbitrateAndSubmit();
}

void LinkageWorker::Dump(std::string& result) const
{
    WorkerCounters counters;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SnapshotCountersLocked(counters);
    }
    result.append("Linkage worker:\n");
    result.append("  running=").append(running_.load() ? "yes" : "no").append("\n");
    AppendEventCounters(result, counters);
    AppendSubmitCounters(result, counters);
    AppendWakeupCounters(result, counters);
    AppendFanCounters(result, counters);
    result.append("  config=").append((config_ != nullptr && config_->valid) ? "valid" : "absent").append("\n");
    validator_.Dump(result);
    guard_.Dump(result);
    registry_.Dump(result);
    arbiter_.Dump(result);
}

void LinkageWorker::SnapshotCountersLocked(WorkerCounters& c) const
{
    c.handled = handledCount_;
    c.dropped = droppedCount_;
    c.blocked = blockedCount_;
    c.chainAlarm = chainAlarmCount_;
    c.maxChain = maxChainCostMs_;
    c.chargeSubmit = chargeSubmitCount_;
    c.perfSubmit = perfSubmitCount_;
    c.fanSubmit = fanSubmitCount_;
    c.aging = agingRemoved_;
    c.renew = renewCount_;
    c.recompute = wakeupRecomputeCount_;
    c.retry = wakeupRetryCount_;
    c.fallback = wakeupFallbackCount_;
    c.wakeupCost = lastWakeupCostMs_;
    c.spike = spikeCount_;
    c.deferred = deferredLevelCount_;
    c.lastFanDuty = lastFanDuty_;
    c.fanFault = fanFaultCount_;
    c.pending = wakeupPending_;
    c.spikePending = spikePending_;
    c.onSnapshot = (snapshotFloorSinceMs_ != 0);
}

void LinkageWorker::AppendEventCounters(std::string& result, const WorkerCounters& c)
{
    result.append("  handled=").append(std::to_string(c.handled));
    result.append(" dropped=").append(std::to_string(c.dropped));
    result.append(" blocked=").append(std::to_string(c.blocked));
    result.append(" deferred=").append(std::to_string(c.deferred)).append("\n");
    result.append("  chainAlarm=").append(std::to_string(c.chainAlarm));
    result.append(" maxChainMs=").append(std::to_string(c.maxChain)).append("\n");
}

void LinkageWorker::AppendSubmitCounters(std::string& result, const WorkerCounters& c)
{
    result.append("  chargeSubmit=").append(std::to_string(c.chargeSubmit));
    result.append(" perfSubmit=").append(std::to_string(c.perfSubmit));
    result.append(" fanSubmit=").append(std::to_string(c.fanSubmit)).append("\n");
    result.append("  agingRemoved=").append(std::to_string(c.aging));
    result.append(" renew=").append(std::to_string(c.renew)).append("\n");
}

void LinkageWorker::AppendWakeupCounters(std::string& result, const WorkerCounters& c)
{
    result.append("  wakeupRecompute=").append(std::to_string(c.recompute));
    result.append(" retry=").append(std::to_string(c.retry));
    result.append(" fallback=").append(std::to_string(c.fallback));
    result.append(" lastCostMs=").append(std::to_string(c.wakeupCost)).append("\n");
    result.append("  wakeupPending=").append(c.pending ? "yes" : "no");
    result.append(" onSnapshotFloor=").append(c.onSnapshot ? "yes" : "no");
    result.append(" spikeCount=").append(std::to_string(c.spike));
    result.append(" spikePending=").append(c.spikePending ? "yes" : "no").append("\n");
}

void LinkageWorker::AppendFanCounters(std::string& result, const WorkerCounters& c)
{
    result.append("  fanDuty=").append(std::to_string(c.lastFanDuty));
    result.append(" fanFaults=").append(std::to_string(c.fanFault)).append("\n");
}
} // namespace PowerMgr
} // namespace OHOS
