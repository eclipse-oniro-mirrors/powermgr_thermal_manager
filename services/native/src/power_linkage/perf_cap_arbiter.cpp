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

#include "perf_cap_arbiter.h"

#include <algorithm>
#include <limits>
#include <vector>

#include "thermal_log.h"
#include "thermal_mgr_errors.h"
#ifdef SOC_PERF_ENABLE
#include "socperf_client.h"
#endif

namespace OHOS {
namespace PowerMgr {
namespace {
// Same client id the legacy SocActionBase uses for thermal limit requests, so socperf attributes
// the merged cap to the thermal channel exactly as before the collapse.
constexpr int32_t ACTION_TYPE_THERMAL_ID = 2;
// Fixed submit order: big -> med -> lit -> gpu (design doc 4.4.2), avoiding a transient compute
// hole when several resources change in the same round.
constexpr LinkageResource CAP_ORDER[] = {
    LinkageResource::CPU_BIG, LinkageResource::CPU_MED, LinkageResource::CPU_LIT, LinkageResource::GPU
};

} // namespace

PerfCapArbiter& PerfCapArbiter::GetInstance()
{
    static PerfCapArbiter instance;
    return instance;
}

void PerfCapArbiter::SetConfig(const LinkageConfig* config)
{
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
}

void PerfCapArbiter::SetWriter(CapWriter writer)
{
    std::lock_guard<std::mutex> lock(mutex_);
    writer_ = std::move(writer);
}

void PerfCapArbiter::SetCap(LinkageResource resource, int64_t value, LinkageSource source, uint64_t seq,
    uint64_t channel)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_ == nullptr || !config_->perfValid ||
        config_->perfResId.find(resource) == config_->perfResId.end()) {
        // Unmapped resource: the legacy action keeps its direct write for that tag.
        return;
    }
    const DemandKey key {source, channel};
    auto resIt = demands_.find(resource);
    if (value < 0) {
        // "not intervene" removes this channel's demand instead of competing with a fake cap
        // (AR-25). A stale revoke (seq older than the stored demand) must not erase a newer cap.
        if (resIt != demands_.end()) {
            auto slotIt = resIt->second.find(key);
            if (slotIt != resIt->second.end() && seq >= slotIt->second.seq) {
                resIt->second.erase(slotIt);
            }
        }
        return;
    }
    if (resIt == demands_.end()) {
        resIt = demands_.emplace(resource, std::map<DemandKey, Demand> {}).first;
    }
    Demand& slot = resIt->second[key];
    if (seq < slot.seq) {
        // Stale registration from a delayed action thread: keep the newer demand (4.4.2). Equal
        // seq is accepted so a renewed registration of the same value still refreshes the slot.
        return;
    }
    slot = Demand {value, seq};
}

void PerfCapArbiter::Revoke(LinkageSource source)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : demands_) {
        for (auto it = entry.second.begin(); it != entry.second.end();) {
            if (it->first.source == source) {
                it = entry.second.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void PerfCapArbiter::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    demands_.clear();
}

LinkageResource PerfCapArbiter::ResourceOfResId(int32_t resId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_ != nullptr) {
        for (const auto& entry : config_->perfResId) {
            if (entry.second == resId) {
                return entry.first;
            }
        }
    }
    return LinkageResource::RESOURCE_COUNT;
}

int64_t PerfCapArbiter::FallbackOf(LinkageResource resource) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return FallbackOfLocked(resource);
}

int64_t PerfCapArbiter::FallbackOfLocked(LinkageResource resource) const
{
    if (config_ != nullptr) {
        auto found = config_->perfFallback.find(resource);
        if (found != config_->perfFallback.end()) {
            return found->second;
        }
    }
    // SOC "no limit" semantics: INT_MAX, never 0 (0 would pin the lowest frequency).
    return static_cast<int64_t>(std::numeric_limits<int32_t>::max());
}

void PerfCapArbiter::UpdateLadder(uint32_t level, bool fanAtCeiling, int64_t now)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (level < LINKAGE_LEVEL_WARM) {
        // Exit condition: temperature fell below the warm line. Caps relax FIRST; the fan keeps
        // its own drop hysteresis, so the downshift order stays "caps first, fan last".
        ladderHold_ = 0;
        ladderOpen_ = false;
        return;
    }
    if (ladderOpen_) {
        // Stay open while the level is warm: re-requiring the fan ceiling here would flap the
        // gate every time the fan steps down one level during a slow cool-down.
        return;
    }
    if (fanAtCeiling) {
        ladderHold_ = std::min(ladderHold_ + 1, LINKAGE_LADDER_HOLD_EVALS);
    } else {
        // Fan still has headroom: demands stay a pending mark, the frequency is untouched.
        ladderHold_ = 0;
    }
    ladderOpen_ = (ladderHold_ >= LINKAGE_LADDER_HOLD_EVALS);
}

bool PerfCapArbiter::IsLadderOpen() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ladderOpen_;
}

int64_t PerfCapArbiter::EffectiveOfLocked(LinkageResource resource) const
{
    if (!ladderOpen_) {
        // Gate closed: THERMAL protection caps stay pending, but POLICY demands (non-thermal
        // sources, e.g. power save) still take effect: capping a cold device for power policy
        // is safe and intended, so the gate must not swallow it (SR-08 policy extension).
        bool hasPolicy = false;
        int64_t policyBest = 0;
        auto policyIt = demands_.find(resource);
        if (policyIt != demands_.end()) {
            for (const auto& entry : policyIt->second) {
                if (entry.second.value < 0 || IsThermalSource(entry.first.source)) {
                    continue;
                }
                if (!hasPolicy || entry.second.value < policyBest) {
                    hasPolicy = true;
                    policyBest = entry.second.value;
                }
            }
        }
        return hasPolicy ? policyBest : FallbackOfLocked(resource);
    }
    bool hasActive = false;
    int64_t best = 0;
    auto resIt = demands_.find(resource);
    if (resIt != demands_.end()) {
        for (const auto& entry : resIt->second) {
            if (entry.second.value < 0) {
                continue;
            }
            // Strictest (smallest) wins over priority (AR-23).
            if (!hasActive || entry.second.value < best) {
                hasActive = true;
                best = entry.second.value;
            }
        }
    }
    return hasActive ? best : FallbackOfLocked(resource);
}

int32_t PerfCapArbiter::Submit(int64_t now)
{
    std::vector<PlannedWrite> plan;
    CapWriter writer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (config_ == nullptr || !config_->perfValid) {
            return ERR_OK;
        }
        writer = writer_;
        PlanWritesLocked(plan, now);
    }
    if (writer) {
        return SubmitViaWriter(plan, writer);
    }
#ifdef SOC_PERF_ENABLE
    return SubmitViaSocPerf(plan);
#else
    return SubmitWithoutExit(plan);
#endif
}

void PerfCapArbiter::PlanWritesLocked(std::vector<PlannedWrite>& plan, int64_t now)
{
    for (LinkageResource resource : CAP_ORDER) {
        if (config_->perfResId.find(resource) == config_->perfResId.end()) {
            continue;
        }
        PlanOneLocked(resource, now, plan);
    }
}

void PerfCapArbiter::PlanOneLocked(LinkageResource resource, int64_t now,
    std::vector<PlannedWrite>& plan)
{
    CapState& state = states_[resource];
    const int64_t eff = EffectiveOfLocked(resource);
    if (state.staging && !FinishStagedLocked(resource, state, eff, now, plan)) {
        return;
    }
    PlanFreshLocked(resource, state, eff, now, plan);
}

bool PerfCapArbiter::FinishStagedLocked(LinkageResource resource, CapState& state, int64_t eff,
    int64_t now, std::vector<PlannedWrite>& plan)
{
    if (eff <= state.submitted) {
        // A tightening (or a return to the current value) cancels the relaxation.
        state.staging = false;
        return true;
    }
    if (eff != state.stagedFinal) {
        // A different relaxation target supersedes the staged one EVEN IF the second stage is due
        // this round: completing the old final here would overshoot the new strictest demand
        // (AR-23). Fall through and re-plan toward eff.
        state.staging = false;
        return true;
    }
    if (now >= state.stageDueMs) {
        plan.push_back(PlannedWrite{resource, state.stagedFinal, state.submitted, false, true});
        state.submitted = state.stagedFinal;
        state.staging = false;
    }
    // Either the second stage was written now or it is still waiting for stageDueMs; both end this
    // resource's round.
    return false;
}

void PerfCapArbiter::PlanFreshLocked(LinkageResource resource, CapState& state, int64_t eff,
    int64_t now, std::vector<PlannedWrite>& plan)
{
    if (eff == state.submitted) {
        // AR-24: an unchanged effective value is only renewed, never re-written.
        skipCount_++;
        return;
    }
    if (state.submitted < 0 && eff == FallbackOfLocked(resource)) {
        // Nothing was ever limited on this resource: do not write "no limit" at boot.
        state.submitted = eff;
        bootSkipCount_++;
        return;
    }
    PlanChangeLocked(resource, state, eff, now, plan);
}

void PerfCapArbiter::PlanChangeLocked(LinkageResource resource, CapState& state, int64_t eff,
    int64_t now, std::vector<PlannedWrite>& plan)
{
    const bool tightening = (state.submitted < 0) || (eff < state.submitted);
    // Relaxation beyond 20%: two steps one second apart (4.4.1). The new value must exceed 120% of
    // the submitted one; widen before comparing so kHz-scale values cannot overflow.
    const bool bigRelax = !tightening && state.submitted > 0 &&
        (eff * 100 > state.submitted * (100 + LINKAGE_CAP_STAGE_PERCENT));
    if (!bigRelax) {
        plan.push_back(PlannedWrite{resource, eff, state.submitted, false, false});
        state.submitted = eff;
        return;
    }
    const int64_t mid = state.submitted + (eff - state.submitted) / 2;
    plan.push_back(PlannedWrite{resource, mid, state.submitted, true, false});
    state.submitted = mid;
    state.stagedFinal = eff;
    state.stageDueMs = now + LINKAGE_CAP_STAGE_INTERVAL_MS;
    state.staging = true;
    stageCount_++;
}

int32_t PerfCapArbiter::SubmitViaWriter(const std::vector<PlannedWrite>& plan,
    const CapWriter& writer)
{
    // Injected seam (host tests): one call per planned write so a test can fail one resource.
    int32_t result = ERR_OK;
    for (const auto& item : plan) {
        int32_t resId = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto found = config_->perfResId.find(item.resource);
            if (found == config_->perfResId.end()) {
                continue;
            }
            resId = found->second;
        }
        const int32_t ret = writer(resId, item.value);
        std::lock_guard<std::mutex> lock(mutex_);
        if (ret != ERR_OK) {
            failCount_++;
            result = ret;
            // Roll back to the previous value: a failed relaxation must not release a limit that is
            // still in effect, and the next round retries the same target.
            RollbackWrite(item);
            THERMAL_HILOGE(COMP_SVC, "linkage: perf cap write failed resId=%{public}d ret=%{public}d",
                resId, ret);
            continue;
        }
        writeCount_++;
        states_[item.resource].everWritten = true;
    }
    return result;
}

#ifdef SOC_PERF_ENABLE
int32_t PerfCapArbiter::SubmitViaSocPerf(const std::vector<PlannedWrite>& plan)
{
    // Production exit: ONE LimitRequest carries the whole plan. socperf takes parallel tag/config
    // vectors, so four resources cost one IPC instead of four and the batch reaches socperf as a
    // whole (AR-02 single exit). LimitRequest is fire-and-forget (void): a tag dropped by
    // IsValidResId is only visible on the socperf side, which is why the hardware readback stays
    // the acceptance evidence.
    std::vector<int32_t> tags;
    std::vector<int64_t> configs;
    std::vector<const PlannedWrite*> batch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& item : plan) {
            auto found = config_->perfResId.find(item.resource);
            if (found == config_->perfResId.end()) {
                continue;
            }
            tags.push_back(found->second);
            configs.push_back(item.value);
            batch.push_back(&item);
        }
    }
    if (batch.empty()) {
        return ERR_OK;
    }
    OHOS::SOCPERF::SocPerfClient::GetInstance().LimitRequest(ACTION_TYPE_THERMAL_ID, tags, configs, "");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        writeCount_ += static_cast<int64_t>(batch.size());
        for (const PlannedWrite* item : batch) {
            states_[item->resource].everWritten = true;
        }
    }
    return ERR_OK;
}
#else
int32_t PerfCapArbiter::SubmitWithoutExit(const std::vector<PlannedWrite>& plan)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        THERMAL_HILOGW(COMP_SVC, "linkage: perf cap submit skipped, no writer and socperf not enabled");
        for (const auto& item : plan) {
            failCount_++;
            RollbackWrite(item);
        }
    }
    return plan.empty() ? ERR_OK : E_INNER_ERR_THERMAL;
}
#endif

void PerfCapArbiter::RollbackWrite(const PlannedWrite& item)
{
    auto& state = states_[item.resource];
    state.submitted = item.prev;
    if (item.startsStage) {
        state.staging = false;
    } else if (item.completesStage) {
        // Keep the stage armed so the next Submit retries the final value.
        state.staging = true;
    }
}

int64_t PerfCapArbiter::GetEffective(LinkageResource resource) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return EffectiveOfLocked(resource);
}

int64_t PerfCapArbiter::GetSubmitted(LinkageResource resource) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = states_.find(resource);
    return found == states_.end() ? LINKAGE_VALUE_NOT_INTERVENE : found->second.submitted;
}

int64_t PerfCapArbiter::GetPendingCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ladderOpen_) {
        return 0;
    }
    int64_t count = 0;
    for (const auto& entry : demands_) {
        for (const auto& demand : entry.second) {
            // Only gated THERMAL demands are "pending"; policy demands are effective even now.
            if (demand.second.value >= 0 && IsThermalSource(demand.first.source)) {
                count++;
            }
        }
    }
    return count;
}

bool PerfCapArbiter::IsThermalSource(LinkageSource source)
{
    return source == LinkageSource::THERMAL || source == LinkageSource::THERMAL_LINKAGE;
}

void PerfCapArbiter::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    demands_.clear();
    states_.clear();
    ladderOpen_ = false;
    ladderHold_ = 0;
    writeCount_ = 0;
    skipCount_ = 0;
    bootSkipCount_ = 0;
    stageCount_ = 0;
    failCount_ = 0;
}

void PerfCapArbiter::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("PerfCapArbiter:\n");
    result.append("  singleExit=socperf LimitRequest ladder=");
    result.append(ladderOpen_ ? "open" : "closed");
    result.append(" hold=").append(std::to_string(ladderHold_));
    // Pending = gated THERMAL demands only; with the gate closed a non-fallback effective value
    // must be readable as POLICY bypass, not as a gate leak (review observability).
    result.append(" pending=").append(std::to_string(CountPendingLocked())).append("\n");
    result.append("  writes=").append(std::to_string(writeCount_));
    result.append(" skips=").append(std::to_string(skipCount_));
    result.append(" bootSkips=").append(std::to_string(bootSkipCount_));
    result.append(" stages=").append(std::to_string(stageCount_));
    result.append(" fails=").append(std::to_string(failCount_)).append("\n");
    if (config_ == nullptr || !config_->perfValid) {
        result.append("  perf_cap mapping absent, legacy direct write stays in charge\n");
        return;
    }
    DumpResourcesLocked(result);
}

int64_t PerfCapArbiter::CountPendingLocked() const
{
    if (ladderOpen_) {
        return 0;
    }
    int64_t pending = 0;
    for (const auto& entry : demands_) {
        for (const auto& demand : entry.second) {
            // Only gated THERMAL demands are "pending"; policy demands are effective even now.
            if (demand.second.value >= 0 && IsThermalSource(demand.first.source)) {
                pending++;
            }
        }
    }
    return pending;
}

void PerfCapArbiter::DumpResourcesLocked(std::string& result) const
{
    for (LinkageResource resource : CAP_ORDER) {
        if (config_->perfResId.find(resource) == config_->perfResId.end()) {
            continue;
        }
        AppendResourceLocked(resource, result);
    }
}

void PerfCapArbiter::AppendResourceLocked(LinkageResource resource, std::string& result) const
{
    int64_t demandCount = 0;
    int64_t thermalDemands = 0;
    int64_t policyDemands = 0;
    auto found = demands_.find(resource);
    if (found != demands_.end()) {
        for (const auto& entry : found->second) {
            if (entry.second.value >= 0) {
                demandCount++;
                if (IsThermalSource(entry.first.source)) {
                    thermalDemands++;
                } else {
                    policyDemands++;
                }
            }
        }
    }
    auto stateIt = states_.find(resource);
    const int64_t submitted = (stateIt == states_.end()) ? LINKAGE_VALUE_NOT_INTERVENE
                                                        : stateIt->second.submitted;
    result.append("  resId=").append(std::to_string(config_->perfResId.find(resource)->second));
    result.append(" demands=").append(std::to_string(demandCount));
    result.append(" thermalDemands=").append(std::to_string(thermalDemands));
    result.append(" policyDemands=").append(std::to_string(policyDemands));
    result.append(" effective=").append(std::to_string(EffectiveOfLocked(resource)));
    result.append(" submitted=").append(std::to_string(submitted));
    if (stateIt != states_.end() && !stateIt->second.everWritten) {
        // Adopted at boot without a write (AR-24): the hardware still holds its own default.
        result.append("(unwritten)");
    }
    if (stateIt != states_.end() && stateIt->second.staging) {
        result.append(" stagingTo=").append(std::to_string(stateIt->second.stagedFinal));
    }
    result.append("\n");
}
} // namespace PowerMgr
} // namespace OHOS
