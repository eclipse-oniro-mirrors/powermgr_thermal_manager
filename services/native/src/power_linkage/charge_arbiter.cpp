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

#include "charge_arbiter.h"

#include "thermal_log.h"
#include "thermal_mgr_errors.h"
#ifdef DRIVERS_INTERFACE_BATTERY_ENABLE
#include "v2_0/ibattery_interface.h"
#include "v2_0/types.h"
#endif

namespace OHOS {
namespace PowerMgr {
#ifdef DRIVERS_INTERFACE_BATTERY_ENABLE
using namespace OHOS::HDI::Battery::V2_0;
#endif

ChargeArbiter& ChargeArbiter::GetInstance()
{
    static ChargeArbiter instance;
    return instance;
}

int32_t ChargeArbiter::MergeStrictest(int32_t lhs, int32_t rhs)
{
    // A negative value is "not intervene" and must never win: it is the loosest possible limit.
    if (lhs < 0) {
        return rhs;
    }
    if (rhs < 0) {
        return lhs;
    }
    return lhs < rhs ? lhs : rhs;
}

void ChargeArbiter::SetCurrent(const std::string& protocol, int32_t value, LinkageSource source,
    uint64_t seq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto& request = requests_[protocol][source];
    request.current = value;
    request.currentSeq = seq;
}

void ChargeArbiter::SetVoltage(const std::string& protocol, int32_t value, LinkageSource source,
    uint64_t seq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto& request = requests_[protocol][source];
    request.voltage = value;
    request.voltageSeq = seq;
}

void ChargeArbiter::Revoke(LinkageSource source)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = requests_.begin(); it != requests_.end();) {
        it->second.erase(source);
        if (it->second.empty()) {
            it = requests_.erase(it);
        } else {
            ++it;
        }
    }
    revokeCount_++;
    // submitted_ is intentionally kept: BuildTargetsLocked turns those channels into -1 so the
    // revoke is actually written to the driver instead of leaving the old limit latched.
}

void ChargeArbiter::RevokeChannel(const std::string& protocol, LinkageSource source, bool current)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto protocolFound = requests_.find(protocol);
    if (protocolFound == requests_.end()) {
        return;
    }
    auto sourceFound = protocolFound->second.find(source);
    if (sourceFound == protocolFound->second.end()) {
        return;
    }
    // Set the revoked half back to "not intervene". The next Submit still writes -1 for it, because
    // submitted_ keeps the channel, so the driver is told to release the limit.
    if (current) {
        sourceFound->second.current = static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE);
        sourceFound->second.currentSeq = 0;
    } else {
        sourceFound->second.voltage = static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE);
        sourceFound->second.voltageSeq = 0;
    }
    revokeCount_++;
}

void ChargeArbiter::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    requests_.clear();
    submitted_.clear();
    submitCount_ = 0;
    skipCount_ = 0;
    retryCount_ = 0;
    failCount_ = 0;
    consecutiveFailures_ = 0;
    revokeCount_ = 0;
}

void ChargeArbiter::BuildTargetsLocked(std::map<std::string, ChannelTarget>& targets) const
{
    targets.clear();
    for (const auto& protocolEntry : requests_) {
        ChannelTarget target;
        for (const auto& sourceEntry : protocolEntry.second) {
            target.current = MergeStrictest(target.current, sourceEntry.second.current);
            target.voltage = MergeStrictest(target.voltage, sourceEntry.second.voltage);
        }
        targets[protocolEntry.first] = target;
    }
    // Every channel that was ever written must keep appearing, otherwise revoking its last claim
    // would drop it from the target set and the driver would keep the old limit forever.
    for (const auto& entry : submitted_) {
        if (targets.find(entry.first) == targets.end()) {
            targets[entry.first] = ChannelTarget();
        }
    }
}

int32_t ChargeArbiter::Submit()
{
    // Serialize every caller, not only LinkageWorker. ActionCharger::ExecuteCurrentLimit and
    // ActionVoltage::ExecuteVoltageLimit call Submit() directly from the policy thread, so a
    // worker submit and a policy submit could otherwise snapshot different targets and the older
    // HDI call could complete last, overwriting a newer relaxation with a stale limit.
    // mutex_ is only held while snapshotting and accounting, never across the HDI IPC, so claim
    // registration (SetCurrent/SetVoltage/Revoke) remains non-blocking.
    std::lock_guard<std::mutex> submitLock(submitMutex_);
    std::map<std::string, ChannelTarget> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        BuildTargetsLocked(targets);
        if (!HasChangedLocked(targets)) {
            // Unchanged keys are only renewed, never re-submitted (AR-24 / AR-28).
            skipCount_++;
            return ERR_OK;
        }
    }
#ifndef DRIVERS_INTERFACE_BATTERY_ENABLE
    return SubmitWithoutHdi(targets);
#else
    return SubmitViaBatteryHdi(targets);
#endif
}

bool ChargeArbiter::HasChangedLocked(const std::map<std::string, ChannelTarget>& targets) const
{
    for (const auto& entry : targets) {
        auto previous = submitted_.find(entry.first);
        if (previous == submitted_.end()) {
            // Never written before: only a real limit needs a write, an all -1 channel does not.
            if (entry.second.current >= 0 || entry.second.voltage >= 0) {
                return true;
            }
        } else if (previous->second.current != entry.second.current ||
            previous->second.voltage != entry.second.voltage) {
            return true;
        }
    }
    return false;
}

#ifndef DRIVERS_INTERFACE_BATTERY_ENABLE
int32_t ChargeArbiter::SubmitWithoutHdi(const std::map<std::string, ChannelTarget>& targets)
{
    // No battery HDI on this platform. Record the intent so dump still shows the arbitrated value.
    std::lock_guard<std::mutex> lock(mutex_);
    submitted_ = targets;
    skipCount_++;
    THERMAL_HILOGW(COMP_SVC, "linkage: charge submit skipped, battery HDI not enabled");
    return ERR_OK;
}
#else
int32_t ChargeArbiter::SubmitViaBatteryHdi(const std::map<std::string, ChannelTarget>& targets)
{
    std::vector<ChargingLimit> limits;
    limits.reserve(targets.size() * 2);
    for (const auto& entry : targets) {
        ChargingLimit currentLimit;
        currentLimit.type = TYPE_CURRENT;
        currentLimit.protocol = entry.first;
        currentLimit.value = entry.second.current;
        limits.push_back(currentLimit);

        ChargingLimit voltageLimit;
        voltageLimit.type = TYPE_VOLTAGE;
        voltageLimit.protocol = entry.first;
        voltageLimit.value = entry.second.voltage;
        limits.push_back(voltageLimit);
    }

    // The IPC happens outside mutex_ so claim registration (SetCurrent/SetVoltage/Revoke) never
    // blocks. It stays inside Submit's submitMutex_ so two callers cannot have overlapping HDI
    // writes; a newer submit therefore always starts after the previous write finished. The call
    // has no enforced timeout (LINKAGE_IPC_TIMEOUT_MS is a budget target only); a hung call is
    // caught by the worker heartbeat, which freezes P0/P1 claim aging.
    sptr<IBatteryInterface> batteryInterface = IBatteryInterface::Get();
    if (batteryInterface == nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        failCount_++;
        consecutiveFailures_++;
        THERMAL_HILOGE(COMP_SVC, "linkage: charge submit failed, battery interface is nullptr");
        // E_INNER_ERR_THERMAL, not the IPC ERR_FLATTEN_OBJECT the action files return: this
        // translation unit keeps a small include set and never pulls in the IPC headers that define
        // it. Callers only distinguish ERR_OK from failure, so the thermal domain code is the
        // correct one to report here.
        return E_INNER_ERR_THERMAL;
    }

    int32_t ret = batteryInterface->SetChargingLimit(limits);
    for (int32_t attempt = 0; ret != ERR_OK && attempt < LINKAGE_SUBMIT_RETRY; ++attempt) {
        // Bounded retry (AR-28): every retry is counted here, then the stricter limit is kept and
        // the failure reported. No sleep: the worker loop must never block, and a fast-failing HDI
        // answers immediately (a hung one never returns from the first call).
        {
            std::lock_guard<std::mutex> lock(mutex_);
            retryCount_++;
        }
        ret = batteryInterface->SetChargingLimit(limits);
    }
    return FinishSubmit(targets, ret);
}

int32_t ChargeArbiter::FinishSubmit(const std::map<std::string, ChannelTarget>& targets, int32_t ret)
{
    std::lock_guard<std::mutex> lock(mutex_);
    submitCount_++;
    if (ret != ERR_OK) {
        failCount_++;
        consecutiveFailures_++;
        // Do NOT advance submitted_: the driver still holds the previous value. Keeping it means the
        // next round retries the same target, and a failed relaxation never releases a limit that is
        // already in effect. A failed tightening leaves protection weaker than intended, which is
        // why it is logged at error level and counted for dump.
        THERMAL_HILOGE(COMP_SVC,
            "linkage: charge submit failed ret=%{public}d consecutive=%{public}lld, keep previous limit",
            ret, static_cast<long long>(consecutiveFailures_));
        return ret;
    }
    consecutiveFailures_ = 0;
    submitted_ = targets;
    THERMAL_HILOGI(COMP_SVC, "linkage: charge limits submitted via single exit, channels=%{public}zu",
        targets.size());
    return ERR_OK;
}
#endif

void ChargeArbiter::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("ChargeArbiter:\n");
    result.append("  singleExit=SetChargingLimit readback=unsupported(no GetChargingLimit in HDI v2_0)\n");
    result.append("  submits=").append(std::to_string(submitCount_));
    result.append(" skips=").append(std::to_string(skipCount_));
    result.append(" retries=").append(std::to_string(retryCount_));
    result.append(" fails=").append(std::to_string(failCount_));
    result.append(" consecutiveFails=").append(std::to_string(consecutiveFailures_));
    result.append(" revokes=").append(std::to_string(revokeCount_)).append("\n");
    for (const auto& protocolEntry : requests_) {
        result.append("  protocol=").append(protocolEntry.first.empty() ? "(default)" : protocolEntry.first);
        result.append("\n");
        for (const auto& sourceEntry : protocolEntry.second) {
            result.append("    src=").append(LinkageSourceName(sourceEntry.first));
            result.append(" current=").append(std::to_string(sourceEntry.second.current));
            result.append(" currentSeq=").append(std::to_string(sourceEntry.second.currentSeq));
            result.append(" voltage=").append(std::to_string(sourceEntry.second.voltage));
            result.append(" voltageSeq=").append(std::to_string(sourceEntry.second.voltageSeq));
            result.append("\n");
        }
    }
    result.append("  submitted:\n");
    for (const auto& entry : submitted_) {
        result.append("    protocol=").append(entry.first.empty() ? "(default)" : entry.first);
        result.append(" current=").append(std::to_string(entry.second.current));
        result.append(" voltage=").append(std::to_string(entry.second.voltage)).append("\n");
    }
}
} // namespace PowerMgr
} // namespace OHOS
