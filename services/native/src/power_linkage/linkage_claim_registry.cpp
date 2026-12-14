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

#include "linkage_claim_registry.h"

#include <algorithm>

#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
bool LinkageClaimRegistry::Upsert(const LinkageClaim& claim)
{
    if (static_cast<size_t>(claim.resource) >= static_cast<size_t>(LinkageResource::RESOURCE_COUNT) ||
        static_cast<size_t>(claim.source) >= static_cast<size_t>(LinkageSource::SOURCE_COUNT) ||
        static_cast<size_t>(claim.priority) >= static_cast<size_t>(LinkagePriority::PRIORITY_COUNT)) {
        THERMAL_HILOGE(COMP_SVC, "linkage: reject claim with out of range key");
        return false;
    }

    const int64_t now = LinkageNowMs();
    LinkageClaim incoming = claim;
    if (incoming.expireAtMs <= 0) {
        // No immortal claims: a producer that forgets the lease still gets the default one.
        incoming.expireAtMs = now + LINKAGE_LEASE_MS;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto& list = claims_[incoming.resource];
    for (auto& existing : list) {
        if (existing.source != incoming.source) {
            continue;
        }
        const bool changed = (existing.value != incoming.value) || (existing.priority != incoming.priority);
        existing = incoming;
        return changed;
    }
    list.push_back(incoming);
    return true;
}

bool LinkageClaimRegistry::Revoke(LinkageResource resource, LinkageSource source)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = claims_.find(resource);
    if (found == claims_.end()) {
        return false;
    }
    auto& list = found->second;
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->source == source) {
            list.erase(it);
            if (list.empty()) {
                claims_.erase(found);
            }
            return true;
        }
    }
    return false;
}

size_t LinkageClaimRegistry::RevokeSource(LinkageSource source)
{
    std::lock_guard<std::mutex> lock(mutex_);
    size_t removed = 0;
    for (auto it = claims_.begin(); it != claims_.end();) {
        auto& list = it->second;
        const size_t before = list.size();
        list.erase(std::remove_if(list.begin(), list.end(),
            [source](const LinkageClaim& claim) { return claim.source == source; }), list.end());
        removed += before - list.size();
        if (list.empty()) {
            it = claims_.erase(it);
        } else {
            ++it;
        }
    }
    if (removed > 0) {
        THERMAL_HILOGI(COMP_SVC, "linkage: revoked %{public}zu claims of source=%{public}s",
            removed, LinkageSourceName(source));
    }
    return removed;
}

size_t LinkageClaimRegistry::Renew(LinkageSource source)
{
    const int64_t expireAt = LinkageNowMs() + LINKAGE_LEASE_MS;
    std::lock_guard<std::mutex> lock(mutex_);
    size_t renewed = 0;
    for (auto& entry : claims_) {
        for (auto& claim : entry.second) {
            if (claim.source == source) {
                claim.expireAtMs = expireAt;
                renewed++;
            }
        }
    }
    renewCount_ += static_cast<int64_t>(renewed);
    return renewed;
}

size_t LinkageClaimRegistry::RenewAll()
{
    const int64_t expireAt = LinkageNowMs() + LINKAGE_LEASE_MS;
    std::lock_guard<std::mutex> lock(mutex_);
    size_t renewed = 0;
    for (auto& entry : claims_) {
        for (auto& claim : entry.second) {
            claim.expireAtMs = expireAt;
            renewed++;
        }
    }
    renewCount_ += static_cast<int64_t>(renewed);
    return renewed;
}

void LinkageClaimRegistry::GetClaims(LinkageResource resource, std::vector<LinkageClaim>& out) const
{
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = claims_.find(resource);
    if (found == claims_.end()) {
        return;
    }
    out = found->second;
    std::stable_sort(out.begin(), out.end(), [](const LinkageClaim& lhs, const LinkageClaim& rhs) {
        return static_cast<uint32_t>(lhs.priority) < static_cast<uint32_t>(rhs.priority);
    });
}

void LinkageClaimRegistry::Snapshot(std::vector<LinkageClaim>& out) const
{
    out.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : claims_) {
        out.insert(out.end(), entry.second.begin(), entry.second.end());
    }
}

size_t LinkageClaimRegistry::Count() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (const auto& entry : claims_) {
        count += entry.second.size();
    }
    return count;
}

void LinkageClaimRegistry::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    claims_.clear();
    agedCount_ = 0;
    frozenCount_ = 0;
    renewCount_ = 0;
    // The heartbeat is deliberately kept: the worker is still running, clearing it would look
    // like a stuck worker on the next scan.
}

void LinkageClaimRegistry::Beat()
{
    const int64_t now = LinkageNowMs();
    std::lock_guard<std::mutex> lock(mutex_);
    lastHeartbeatMs_ = now;
    if (stuckLatch_) {
        stuckLatch_ = false;
        THERMAL_HILOGI(COMP_SVC, "linkage: worker heartbeat recovered, aging unfrozen");
    }
}

bool LinkageClaimRegistry::IsWorkerStuckLocked(int64_t now) const
{
    if (lastHeartbeatMs_ == 0) {
        // Worker has not started yet. There are no claims at that point, so do not report stuck.
        return false;
    }
    return (now - lastHeartbeatMs_) > LINKAGE_HEARTBEAT_STUCK_MS;
}

bool LinkageClaimRegistry::IsWorkerStuck() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return IsWorkerStuckLocked(LinkageNowMs());
}

int64_t LinkageClaimRegistry::HeartbeatAgeMs() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (lastHeartbeatMs_ == 0) {
        return 0;
    }
    return LinkageNowMs() - lastHeartbeatMs_;
}

size_t LinkageClaimRegistry::AgeOut(std::vector<LinkageClaim>& expired)
{
    expired.clear();
    const int64_t now = LinkageNowMs();
    std::lock_guard<std::mutex> lock(mutex_);

    const bool stuck = IsWorkerStuckLocked(now);
    if (stuck && !stuckLatch_) {
        stuckLatch_ = true;
        stuckEpisodes_++;
        THERMAL_HILOGE(COMP_SVC,
            "linkage: worker stuck for %{public}lld ms, freezing P0/P1 aging to keep protection",
            static_cast<long long>(now - lastHeartbeatMs_));
    }

    for (auto entry = claims_.begin(); entry != claims_.end();) {
        auto& list = entry->second;
        for (auto it = list.begin(); it != list.end();) {
            if (it->expireAtMs > 0 && now >= it->expireAtMs) {
                if (stuck && it->priority != LinkagePriority::P2_EXPERIENCE) {
                    // AR-42 / C9: a hung worker must never release thermal or hardware protection.
                    // Keep the claim even though its lease expired.
                    frozenCount_++;
                    ++it;
                    continue;
                }
                expired.push_back(*it);
                it = list.erase(it);
                agedCount_++;
            } else {
                ++it;
            }
        }
        if (list.empty()) {
            entry = claims_.erase(entry);
        } else {
            ++entry;
        }
    }
    return expired.size();
}

void LinkageClaimRegistry::Dump(std::string& result) const
{
    const int64_t now = LinkageNowMs();
    std::lock_guard<std::mutex> lock(mutex_);
    size_t total = 0;
    for (const auto& entry : claims_) {
        total += entry.second.size();
    }
    result.append("LinkageClaimRegistry:\n");
    result.append("  claims=").append(std::to_string(total));
    result.append(" leaseMs=").append(std::to_string(LINKAGE_LEASE_MS));
    result.append(" renewMs=").append(std::to_string(LINKAGE_RENEW_MS));
    result.append(" agingScanMs=").append(std::to_string(LINKAGE_AGING_SCAN_MS)).append("\n");
    result.append("  heartbeatAgeMs=");
    result.append(std::to_string(lastHeartbeatMs_ == 0 ? 0 : now - lastHeartbeatMs_));
    result.append(" stuck=").append(IsWorkerStuckLocked(now) ? "1" : "0");
    result.append(" stuckEpisodes=").append(std::to_string(stuckEpisodes_));
    result.append(" aged=").append(std::to_string(agedCount_));
    result.append(" frozenSkips=").append(std::to_string(frozenCount_));
    result.append(" renewed=").append(std::to_string(renewCount_)).append("\n");
    for (const auto& entry : claims_) {
        result.append("  resource=").append(LinkageResourceName(entry.first)).append("\n");
        for (const auto& claim : entry.second) {
            result.append("    src=").append(LinkageSourceName(claim.source));
            result.append(" prio=").append(LinkagePriorityName(claim.priority));
            result.append(" value=").append(std::to_string(claim.value));
            result.append(" seq=").append(std::to_string(claim.seq));
            result.append(" remainMs=").append(std::to_string(claim.expireAtMs - now)).append("\n");
        }
    }
}
} // namespace PowerMgr
} // namespace OHOS
