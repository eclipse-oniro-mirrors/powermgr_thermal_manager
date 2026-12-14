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

#include "linkage_manager.h"

#include "charge_arbiter.h"
#include "fan_hdi_writer.h"
#include "fan_speed_arbiter.h"
#include "linkage_state_store.h"
#include "perf_cap_arbiter.h"
#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
namespace {
constexpr const char* ARGS_LINKAGE_OVERVIEW = "-lp";
constexpr const char* ARGS_LINKAGE_STATE = "-ls";
constexpr const char* ARGS_LINKAGE_THERMAL = "-lt";
constexpr const char* ARGS_LINKAGE_CLAIMS = "-lk";
constexpr const char* ARGS_LINKAGE_FAN = "-lf";
constexpr const char* ARGS_LINKAGE_CAPS = "-lc";
// Registration retry tick. Each category retries at most 5 times inside the subscriber, so this
// timer is cheap and stops having an effect once every category is registered or given up.
constexpr int RETRY_INTERVAL_MS = 1000;
} // namespace

LinkageManager& LinkageManager::GetInstance()
{
    static LinkageManager instance;
    return instance;
}

LinkageManager::LinkageManager() : hub_(), subscriber_(hub_), worker_(hub_, subscriber_)
{
}

LinkageManager::~LinkageManager()
{
    Shutdown();
}

LinkageConfig& LinkageManager::GetMutableConfig()
{
    return config_;
}

const LinkageConfig& LinkageManager::GetConfig() const
{
    return config_;
}

bool LinkageManager::IsEnabled() const
{
    return config_.valid && config_.enable;
}

bool LinkageManager::Init()
{
    if (initialized_) {
        return true;
    }
    initialized_ = true;

    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.SetLinkageEnabled(IsEnabled());
    if (!config_.snapshotPath.empty()) {
        // SetSnapshotPath creates the directory once, here. Doing it inside SaveSnapshot would put
        // a mkdir on the 25ms synchronous sleep budget (AR-11 / table 49).
        store.SetSnapshotPath(config_.snapshotPath);
    }
    if (!IsEnabled()) {
        THERMAL_HILOGI(COMP_SVC, "linkage: disabled by config (valid=%{public}d), nothing started",
            config_.valid ? 1 : 0);
        return true;
    }

    worker_.SetConfig(&config_);
    // SR-10: the fan arbiter reads the same immutable config pointer. SetConfig before Start so the
    // first ProcessFan iteration already sees the calibrated curve.
    FanSpeedArbiter::GetInstance().SetConfig(&config_);
    // SR-10: wire the production HDI write seam. The arbiter itself stays HDI-header free (host
    // testable); FanHdiWrite is the only place that talks to the thermal HDI SetFanSpeed proxy.
    FanSpeedArbiter::GetInstance().SetWriteFn(&FanHdiWrite);
    // SR-08: same contract for the cap arbiter; without a perf_cap mapping it stays inert and the
    // legacy ActionSocPerfResource direct write keeps protecting the device.
    PerfCapArbiter::GetInstance().SetConfig(&config_);
    if (!worker_.Start()) {
        THERMAL_HILOGE(COMP_SVC, "linkage: worker start failed, feature degraded");
        return false;
    }
    // R-07b (suspend takeover + bounded fan hold) needs BOTH conditions to be meaningful:
    //   1. the batch has landed, and
    //   2. the device has active cooling.
    // Blocking suspend only buys time for a fan to keep spinning. On a fanless device that half of
    // the trade does not exist, so R-07b must stay off even after the batch lands: keeping the CPU
    // awake there would cost power and generate heat with nothing to remove it. R-07a (path A,
    // pre-sleep charge limiting) is independent of this gate and always active.
    constexpr bool TAKEOVER_SUSPEND_IMPLEMENTED = false;
    const bool r07bEnabled = TAKEOVER_SUSPEND_IMPLEMENTED && config_.fanEnable;
    subscriber_.SetTakeoverEnabled(r07bEnabled);
    THERMAL_HILOGI(COMP_SVC,
        "linkage: R-07b suspend takeover=%{public}d (implemented=%{public}d fan=%{public}d)",
        r07bEnabled ? 1 : 0, TAKEOVER_SUSPEND_IMPLEMENTED ? 1 : 0, config_.fanEnable ? 1 : 0);
    if (!subscriber_.RegisterAll()) {
        // The power manager service may not be up yet. This is not fatal: the independent retry
        // timer and OnPowerServiceAdded will complete the registration.
        THERMAL_HILOGW(COMP_SVC, "linkage: initial callback registration incomplete, will retry");
    }
    StartTimers();
    THERMAL_HILOGI(COMP_SVC, "linkage: initialized, lease=%{public}lld ms renew=%{public}lld ms",
        static_cast<long long>(config_.leaseMs), static_cast<long long>(config_.renewMs));
    return true;
}

void LinkageManager::Shutdown()
{
    if (!initialized_) {
        return;
    }
    // Order matters: stop the timers first so no aging/renewal runs during teardown, then stop
    // producing events, then stop the consumer.
    StopTimers();
    subscriber_.UnregisterAll();
    worker_.Stop();
    // SR-10: clear the fan state machine so a re-Init starts from level 0 instead of inheriting a
    // failed/compensating fan from the previous run.
    FanSpeedArbiter::GetInstance().Reset();
    // SR-08: drop every cap demand and the ladder state for the same reason.
    PerfCapArbiter::GetInstance().Reset();
    initialized_ = false;
    THERMAL_HILOGI(COMP_SVC, "linkage: shut down");
}

void LinkageManager::OnPowerServiceAdded()
{
    if (!initialized_ || !IsEnabled()) {
        return;
    }
    subscriber_.RetryPending();
}

void LinkageManager::OnPowerServiceRemoved()
{
    if (!initialized_ || !IsEnabled()) {
        return;
    }
    // Pure memory under the subscriber mutex, safe on the samgr listener thread (AR-02).
    subscriber_.InvalidateForRestart();
    // The claim revocation needs a Submit (HDI IPC), so it is handed to the worker via the queue
    // rather than done here. Post fills timestamp/seq from the shared monotonic counter.
    LinkageEvent event;
    event.type = LinkageEventType::POWER_REMOVED;
    event.source = LinkageSource::POWER;
    (void)hub_.Post(event);
}

void LinkageManager::PostThermalLevel(int32_t level)
{
    if (!IsEnabled()) {
        return;
    }
    LinkageEvent event;
    event.type = LinkageEventType::THERMAL_LEVEL;
    event.source = LinkageSource::THERMAL;
    event.intValue = level;
    // timestamp/seq left zero: Post fills them from the shared counter, keeping one monotonic
    // sequence across every producer so the validator/guard ordering gates stay consistent.
    (void)hub_.Post(event);
}

int32_t LinkageManager::GetModeThresholdOffset()
{
    if (!IsEnabled()) {
        return 0;
    }
    // SR-07 IR-04: the stored mode is already normalized (illegal -> NORMAL, traced in
    // HandlePowerMode), so a missing entry simply means "no offset configured for this mode".
    const int32_t mode = LinkageStateStore::GetInstance().GetState().powerMode;
    auto it = config_.modeThresholdOffset.find(mode);
    if (it == config_.modeThresholdOffset.end()) {
        return 0;
    }
    return it->second;
}

int32_t LinkageManager::GetFanCompensationTempMilli()
{
    if (!IsEnabled() || !config_.fanValid || !config_.fanEnable) {
        return 0;
    }
    return FanSpeedArbiter::GetInstance().GetCompensationTempMilli();
}

void LinkageManager::OnFanRpm(int32_t rpm)
{
    if (!IsEnabled() || !config_.fanValid || !config_.fanEnable) {
        return;
    }
    // Pure memory under the arbiter mutex: safe on the HDI callback thread (AR-02 style, no IPC).
    FanSpeedArbiter::GetInstance().SetMeasuredRpm(rpm, LinkageNowMs());
}

void LinkageManager::StartTimers()
{
    renewTask_ = [this]() { worker_.RenewLeases(); };
    agingTask_ = [this]() { worker_.ScanAging(); };
    retryTask_ = [this]() { subscriber_.RetryPending(); };
    // Sanitize already forced renewMs <= leaseMs / 2, so a protection claim can never age out
    // between two renewals.
    renewTimer_.Start(static_cast<int>(config_.renewMs), renewTask_);
    agingTimer_.Start(static_cast<int>(LINKAGE_AGING_SCAN_MS), agingTask_);
    retryTimer_.Start(RETRY_INTERVAL_MS, retryTask_);
}

void LinkageManager::StopTimers()
{
    renewTimer_.Stop();
    agingTimer_.Stop();
    retryTimer_.Stop();
}

bool LinkageManager::Dump(const std::string& option, std::string& result)
{
    if (option == ARGS_LINKAGE_OVERVIEW) {
        DumpOverview(result);
        return true;
    }
    if (option == ARGS_LINKAGE_STATE) {
        LinkageStateStore::GetInstance().DumpState(result);
        return true;
    }
    if (option == ARGS_LINKAGE_THERMAL) {
        LinkageStateStore::GetInstance().DumpThermal(result);
        return true;
    }
    if (option == ARGS_LINKAGE_CLAIMS) {
        DumpClaims(result);
        return true;
    }
    if (option == ARGS_LINKAGE_FAN) {
        DumpFan(result);
        return true;
    }
    if (option == ARGS_LINKAGE_CAPS) {
        DumpCaps(result);
        return true;
    }
    return false;
}

void LinkageManager::DumpOverview(std::string& result)
{
    result.append("Linkage config:\n");
    result.append("  valid=").append(config_.valid ? "yes" : "no");
    result.append(" enable=").append(config_.enable ? "yes" : "no");
    result.append(" initialized=").append(initialized_ ? "yes" : "no").append("\n");
    result.append("  leaseMs=").append(std::to_string(config_.leaseMs));
    result.append(" renewMs=").append(std::to_string(config_.renewMs));
    result.append(" cooldownMs=").append(std::to_string(config_.cooldownMs)).append("\n");
    result.append("  chargeProtocol=").append(config_.chargeProtocol.empty() ? "(default)" : config_.chargeProtocol);
    result.append(" currentLevels=").append(std::to_string(config_.chargeCurrentByLevel.size()));
    result.append(" voltageLevels=").append(std::to_string(config_.chargeVoltageByLevel.size())).append("\n");
    result.append("  snapshotPath=").append(LinkageStateStore::GetInstance().GetSnapshotPath()).append("\n");
    LinkageStateStore::GetInstance().DumpOverview(result);
    hub_.Dump(result);
    subscriber_.Dump(result);
}

void LinkageManager::DumpClaims(std::string& result)
{
    worker_.Dump(result);
    ChargeArbiter::GetInstance().Dump(result);
}

void LinkageManager::DumpFan(std::string& result)
{
    result.append("Linkage fan:\n");
    result.append("  valid=").append(config_.fanValid ? "yes" : "no");
    result.append(" enable=").append(config_.fanEnable ? "yes" : "no");
    result.append(" owner=").append(config_.fanOwner).append("\n");
    result.append("  suspendMinPwm=").append(std::to_string(config_.suspendMinPwm)).append("\n");
    result.append("  pwmNode=driver-owned (HDI SetFanSpeed)");
    result.append(" startDuty=").append(std::to_string(config_.fanStartDuty)).append("\n");
    result.append("  duty curve (level -> percent):\n");
    if (config_.fanDutyByLevel.empty()) {
        result.append("    (empty, fan stays off: start duty not calibrated)\n");
    }
    for (const auto& item : config_.fanDutyByLevel) {
        result.append("    ").append(std::to_string(item.first))
            .append(" -> ").append(std::to_string(item.second)).append("\n");
    }
    // SR-10 runtime state: fan level, submitted duty, verification, failure compensation, counters.
    FanSpeedArbiter::GetInstance().Dump(result);
}

void LinkageManager::DumpCaps(std::string& result)
{
    result.append("Linkage perf caps:\n");
    result.append("  perfValid=").append(config_.perfValid ? "yes" : "no").append("\n");
    // With temperature reporting stopped (-st 0) the demands legitimately fall to 0 while the
    // stored level keeps its last value; without this line that pair reads as a contradiction.
    result.append("  storeLevel=")
        .append(std::to_string(LinkageStateStore::GetInstance().GetState().level)).append("\n");
    // SR-08 runtime state: ladder gate, per-resource demands/effective/submitted, counters.
    PerfCapArbiter::GetInstance().Dump(result);
}
} // namespace PowerMgr
} // namespace OHOS
