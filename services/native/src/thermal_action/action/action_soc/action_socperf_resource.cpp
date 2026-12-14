/*
 * Copyright (c) 2022-2025 Huawei Device Co., Ltd.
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
 
#include "action_socperf_resource.h"
 
#include "string_operation.h"
#include "thermal_hisysevent.h"
#include "thermal_service.h"
#ifdef THERMAL_POWER_LINKAGE_ENABLE
#include <atomic>
#include "linkage_manager.h"
#include "perf_cap_arbiter.h"
#endif
 
namespace OHOS {
namespace PowerMgr {
namespace {
constexpr int32_t RESID_IDX = 0;
constexpr int32_t FALLBACK_IDX = 1;
}
ActionSocPerfResource::ActionSocPerfResource(const std::string& actionName)
{
    actionName_ = actionName;
    SocActionBase::SocSet.insert(actionName_);
#ifdef THERMAL_POWER_LINKAGE_ENABLE
    // Every action instance is a distinct demand channel on its resource, so two actions targeting
    // the same resId merge by strictness instead of overwriting each other (AR-23).
    static std::atomic<uint64_t> channelCounter {0};
    capChannel_ = ++channelCounter;
#endif
}
 
void ActionSocPerfResource::InitParams(const std::string& params)
{
    std::vector<std::string> paramList;
    StringOperation::SplitString(params, paramList, "|");
    int32_t paramNum = static_cast<int32_t>(paramList.size());
    if (paramNum > FALLBACK_IDX) {
        StrToInt(paramList[RESID_IDX], resId_);
        StringOperation::StrToUint(paramList[FALLBACK_IDX].c_str(), fallbackValue_);
    } else if (paramNum > RESID_IDX) {
        StrToInt(paramList[RESID_IDX], resId_);
    }
}
 
void ActionSocPerfResource::SetStrict(bool enable)
{
    isStrict_ = enable;
}
 
void ActionSocPerfResource::SetEnableEvent(bool enable)
{
    enableEvent_ = enable;
}
 
void ActionSocPerfResource::AddActionValue(uint32_t actionId, std::string value)
{
    if (value.empty()) {
        THERMAL_HILOGD(COMP_SVC, "value empty");
        return;
    }
    uint32_t newValue = 0;
    if (!StringOperation::StrToUint(value, newValue)) {
        return;
    }
    if (actionId > 0) {
        auto iter = policyActionMap_.find(actionId);
        if (iter != policyActionMap_.end()) {
            iter->second.uintDelayValue = newValue;
        }
    } else {
        valueList_.push_back(newValue);
    }
}
 
void ActionSocPerfResource::ExecuteInner()
{
    auto tms = ThermalService::GetInstance();
    THERMAL_RETURN_IF (tms == nullptr);
    for (auto &policyAction : policyActionMap_) {
        if (policyAction.second.isCompleted) {
            valueList_.push_back(policyAction.second.uintDelayValue);
        }
    }
 
    uint32_t value = GetActionValue();
    if (value != lastValue_) {
#ifdef THERMAL_POWER_LINKAGE_ENABLE
        // SR-08: collapse the frequency write exit the same way SR-09a collapsed charging. With
        // linkage on and this resId mapped in the perf_cap config node, the action only REGISTERS
        // a demand; the single socperf LimitRequest happens in PerfCapArbiter::Submit behind the
        // fan-first ladder gate. The source is THERMAL (legacy action path) and capChannel_ keeps
        // each action instance distinct, so demands from different channels merge by strictness
        // instead of overwriting each other (AR-23). Unmapped resIds keep the legacy direct write:
        // an uncalibrated board never loses frequency protection. The "no limit" fallback is
        // REVOKED, not submitted: SOC fallback means unlimited, submitting it as a cap would be
        // wrong (4.4.1 / TC-31). Both the action's own fallbackValue_ (what GetActionValue returns
        // on revoke, default 0) and the perf_cap fallback (default INT_MAX) mark a revoke, so a
        // mismatch between the two never latches a fake 0 cap.
        LinkageResource resource = LinkageManager::GetInstance().IsEnabled()
            ? PerfCapArbiter::GetInstance().ResourceOfResId(resId_) : LinkageResource::RESOURCE_COUNT;
        if (resource != LinkageResource::RESOURCE_COUNT) {
            static std::atomic<uint64_t> capSeq {0};
            auto& perf = PerfCapArbiter::GetInstance();
            const int64_t capValue =
                (value == fallbackValue_ || static_cast<int64_t>(value) == perf.FallbackOf(resource))
                ? LINKAGE_VALUE_NOT_INTERVENE : static_cast<int64_t>(value);
            perf.SetCap(resource, capValue, LinkageSource::THERMAL, ++capSeq, capChannel_);
        } else {
            SocLimitRequest(resId_, value);
        }
#else
        SocLimitRequest(resId_, value);
#endif
        WriteActionTriggeredHiSysEvent(enableEvent_, actionName_, value);
        if (tms->GetObserver() != nullptr) {
            tms->GetObserver()->SetDecisionValue(actionName_, std::to_string(value));
        }
        lastValue_ = value;
        THERMAL_HILOGD(COMP_SVC, "action execute: {%{public}s = %{public}u}", actionName_.c_str(), lastValue_);
    }
    valueList_.clear();
}
 
void ActionSocPerfResource::ResetActionValue()
{
    lastValue_ = 0;
}
 
uint32_t ActionSocPerfResource::GetActionValue()
{
    uint32_t value = fallbackValue_;
    if (!valueList_.empty()) {
        if (isStrict_) {
            value = *min_element(valueList_.begin(), valueList_.end());
        } else {
            value = *max_element(valueList_.begin(), valueList_.end());
        }
    }
    return value;
}
} // namespace PowerMgr
} // namespace OHOS