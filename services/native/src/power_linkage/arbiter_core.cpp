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

#include "arbiter_core.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
bool ArbiterCore::IsCapResource(LinkageResource resource)
{
    // Every key except fan duty is an upper bound. Fan duty is a cooling effort, so a larger
    // value is stricter there. Fan arbitration itself belongs to SR-10 (second batch).
    return resource != LinkageResource::FAN_DUTY;
}

int64_t ArbiterCore::StrictnessKey(LinkageResource resource, int64_t value)
{
    // "not intervene" must map to the LOOSEST key. Comparing the raw -1 would make a revoked
    // claim the smallest value and win every cap arbitration, releasing all protection.
    if (value < 0) {
        return IsCapResource(resource) ? std::numeric_limits<int64_t>::max()
                                       : std::numeric_limits<int64_t>::min();
    }
    return value;
}

void ArbiterCore::SetPlatformDefault(LinkageResource resource, int64_t value)
{
    if (static_cast<size_t>(resource) >= static_cast<size_t>(LinkageResource::RESOURCE_COUNT)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    defaults_[resource] = value;
}

int64_t ArbiterCore::GetPlatformDefault(LinkageResource resource) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return PlatformDefaultLocked(resource);
}

bool ArbiterCore::DecideLocked(LinkageResource resource, const std::vector<LinkageClaim>& claims,
    LinkageDecision& out)
{
    out = LinkageDecision();
    out.resource = resource;

    LinkageClaim winner;
    const bool hasActive = SelectWinner(resource, claims, winner);
    // AR-25: no active claim left means restore the platform default, not zero.
    out.effectiveValue = hasActive ? winner.value : PlatformDefaultLocked(resource);
    out.owner = winner.source;
    out.ownerSeq = hasActive ? winner.seq : 0;
    CollectClipped(claims, out);
    return MarkChanged(resource, out);
}

bool ArbiterCore::SelectWinner(LinkageResource resource, const std::vector<LinkageClaim>& claims,
    LinkageClaim& winner) const
{
    const bool cap = IsCapResource(resource);
    bool hasActive = false;
    int64_t bestKey = 0;
    for (const auto& claim : claims) {
        if (claim.value < 0) {
            // A "not intervene" claim never competes for the effective value.
            continue;
        }
        const int64_t key = StrictnessKey(resource, claim.value);
        if (!hasActive) {
            hasActive = true;
            bestKey = key;
            winner = claim;
            continue;
        }
        const bool stricter = cap ? (key < bestKey) : (key > bestKey);
        if (stricter) {
            bestKey = key;
            winner = claim;
        } else if (key == bestKey &&
            static_cast<uint32_t>(claim.priority) < static_cast<uint32_t>(winner.priority)) {
            // AR-23: strictness beats priority. Priority only breaks a tie for ownership.
            winner = claim;
        }
    }
    return hasActive;
}

int64_t ArbiterCore::PlatformDefaultLocked(LinkageResource resource) const
{
    auto found = defaults_.find(resource);
    return found == defaults_.end() ? LINKAGE_VALUE_NOT_INTERVENE : found->second;
}

void ArbiterCore::CollectClipped(const std::vector<LinkageClaim>& claims, LinkageDecision& out)
{
    for (const auto& claim : claims) {
        if (claim.value < 0 || claim.value == out.effectiveValue) {
            continue;
        }
        if (std::find(out.clipped.begin(), out.clipped.end(), claim.source) == out.clipped.end()) {
            out.clipped.push_back(claim.source);
        }
    }
}

bool ArbiterCore::MarkChanged(LinkageResource resource, LinkageDecision& out)
{
    auto previous = last_.find(resource);
    if (previous == last_.end()) {
        // First round: only a real limit needs to be submitted, the default does not.
        out.changed = (out.effectiveValue != LINKAGE_VALUE_NOT_INTERVENE);
    } else {
        out.changed = (previous->second.effectiveValue != out.effectiveValue);
    }
    return out.changed;
}

bool ArbiterCore::Decide(LinkageResource resource, const std::vector<LinkageClaim>& claims,
    LinkageDecision& out)
{
    if (static_cast<size_t>(resource) >= static_cast<size_t>(LinkageResource::RESOURCE_COUNT)) {
        return false;
    }
    const int64_t startUs = LinkageNowUs();
    std::lock_guard<std::mutex> lock(mutex_);
    const bool changed = DecideLocked(resource, claims, out);
    // Commit only after a successful computation, see DecideAll for the overrun contract.
    last_[resource] = out;
    decideCount_++;
    changedCount_ += changed ? 1 : 0;
    maxDecideUs_ = std::max(maxDecideUs_, LinkageNowUs() - startUs);
    return changed;
}

void ArbiterCore::CollectLastLocked(std::vector<LinkageDecision>& out) const
{
    out.clear();
    for (const auto& entry : last_) {
        LinkageDecision decision = entry.second;
        // Nothing may be submitted for an abandoned round (AR-06: no partial submit).
        decision.changed = false;
        out.push_back(std::move(decision));
    }
}

bool ArbiterCore::DecideAll(const LinkageClaimRegistry& registry, std::vector<LinkageDecision>& out)
{
    const int64_t startUs = LinkageNowUs();
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<LinkageDecision> fresh;
    fresh.reserve(static_cast<size_t>(LinkageResource::RESOURCE_COUNT));
    bool overrun = false;
    for (size_t i = 0; i < static_cast<size_t>(LinkageResource::RESOURCE_COUNT); ++i) {
        const LinkageResource resource = static_cast<LinkageResource>(i);
        std::vector<LinkageClaim> claims;
        registry.GetClaims(resource, claims);
        LinkageDecision decision;
        (void)DecideLocked(resource, claims, decision);
        fresh.push_back(std::move(decision));
        if ((LinkageNowUs() - startUs) > LINKAGE_DECIDE_BUDGET_US) {
            overrun = true;
            break;
        }
    }

    const int64_t elapsedUs = LinkageNowUs() - startUs;
    decideCount_++;
    maxDecideUs_ = std::max(maxDecideUs_, elapsedUs);
    if (overrun) {
        timeoutCount_++;
        // Abandon the whole round and keep the previous effective values. DecideLocked did not
        // commit anything, so last_ still holds the values that are actually in effect.
        CollectLastLocked(out);
        THERMAL_HILOGE(COMP_SVC,
            "linkage: decide overrun %{public}lld us > %{public}lld us, keep previous values",
            static_cast<long long>(elapsedUs), static_cast<long long>(LINKAGE_DECIDE_BUDGET_US));
        return false;
    }

    for (const auto& decision : fresh) {
        last_[decision.resource] = decision;
        changedCount_ += decision.changed ? 1 : 0;
    }
    out = std::move(fresh);
    return true;
}

void ArbiterCore::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    last_.clear();
    decideCount_ = 0;
    timeoutCount_ = 0;
    maxDecideUs_ = 0;
    changedCount_ = 0;
}

void ArbiterCore::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("ArbiterCore:\n");
    result.append("  budgetUs=").append(std::to_string(LINKAGE_DECIDE_BUDGET_US));
    result.append(" rounds=").append(std::to_string(decideCount_));
    result.append(" maxDecideUs=").append(std::to_string(maxDecideUs_));
    result.append(" overruns=").append(std::to_string(timeoutCount_));
    result.append(" changed=").append(std::to_string(changedCount_)).append("\n");
    for (size_t i = 0; i < static_cast<size_t>(LinkageResource::RESOURCE_COUNT); ++i) {
        const LinkageResource resource = static_cast<LinkageResource>(i);
        result.append("  ").append(LinkageResourceName(resource));
        auto defaultFound = defaults_.find(resource);
        result.append(" default=");
        result.append(std::to_string(defaultFound == defaults_.end() ? LINKAGE_VALUE_NOT_INTERVENE
                                                                    : defaultFound->second));
        auto found = last_.find(resource);
        if (found == last_.end()) {
            // Resources whose write exit lives elsewhere never appear here: cpu/gpu caps are
            // arbitrated by PerfCapArbiter, charge current/voltage by ChargeArbiter, and the
            // fan duty by FanSpeedArbiter. Say so explicitly, because an empty slot used to be
            // read as "nothing is limiting this resource" while another arbiter was capping it.
            result.append(" effective=none owner=none note=not-owned-by-ArbiterCore\n");
            continue;
        }
        const LinkageDecision& decision = found->second;
        result.append(" effective=").append(std::to_string(decision.effectiveValue));
        result.append(" owner=");
        result.append(decision.ownerSeq == 0 ? "none" : LinkageSourceName(decision.owner));
        result.append(" ownerSeq=").append(std::to_string(decision.ownerSeq));
        result.append(" clipped=[");
        for (size_t c = 0; c < decision.clipped.size(); ++c) {
            if (c > 0) {
                result.append(",");
            }
            result.append(LinkageSourceName(decision.clipped[c]));
        }
        result.append("]\n");
    }
}
} // namespace PowerMgr
} // namespace OHOS
