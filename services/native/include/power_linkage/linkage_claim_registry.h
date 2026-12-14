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

#ifndef THERMAL_LINKAGE_CLAIM_REGISTRY_H
#define THERMAL_LINKAGE_CLAIM_REGISTRY_H

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// The single lease authority for every linkage resource claim (AR-05 / AR-42).
//
// No other module may keep its own expiry timer: duplicated lease owners are exactly how a
// protection claim gets released twice or never. Renewal runs on an independent light timer so
// that a busy or stuck worker cannot stop renewing, and aging runs on a 1s scan.
//
// SAFETY RULE (AR-42 / C9, highest priority): when the worker heartbeat is older than
// LINKAGE_HEARTBEAT_STUCK_MS, aging of P0/P1 claims is FROZEN. A hung worker must never cause
// thermal or hardware protection to be silently released. Only P2 experience claims may age out.
// All timing uses the monotonic clock, never wall clock.
class LinkageClaimRegistry {
public:
    // Insert or replace the claim of (resource, source). One source holds at most one claim per
    // resource. A zero expireAtMs is filled with now + lease, so no claim can be immortal.
    // Returns true when the effective value or priority changed and re-arbitration is needed.
    bool Upsert(const LinkageClaim& claim);

    // Remove one claim. Returns true when a claim was actually present.
    bool Revoke(LinkageResource resource, LinkageSource source);

    // Remove every claim of a source, used when an upstream service disconnects.
    size_t RevokeSource(LinkageSource source);

    // Extend every claim of a source to now + lease. Returns the number of claims renewed.
    size_t Renew(LinkageSource source);

    // Extend every claim regardless of source. Used by the independent renewal timer.
    size_t RenewAll();

    // Collect the claims of one resource, ordered by priority (P0 first). Strictness is NOT
    // compared here: its direction differs per resource (a lower cpu/charge cap is stricter, a
    // higher fan duty is stricter), so only ArbiterCore may decide which claim wins.
    void GetClaims(LinkageResource resource, std::vector<LinkageClaim>& out) const;

    // Full snapshot for persistence and dump.
    void Snapshot(std::vector<LinkageClaim>& out) const;

    size_t Count() const;
    void Clear();

    // Worker heartbeat. Called once per worker loop iteration, including idle iterations.
    void Beat();
    bool IsWorkerStuck() const;
    int64_t HeartbeatAgeMs() const;

    // One aging scan. Expired claims are removed and reported in expired. When the worker is
    // stuck, P0/P1 claims are kept and counted as frozen instead.
    size_t AgeOut(std::vector<LinkageClaim>& expired);

    void Dump(std::string& result) const;

private:
    bool IsWorkerStuckLocked(int64_t now) const;

    mutable std::mutex mutex_;
    std::map<LinkageResource, std::vector<LinkageClaim>> claims_;
    int64_t lastHeartbeatMs_ = 0;
    int64_t agedCount_ = 0;
    int64_t frozenCount_ = 0;
    int64_t renewCount_ = 0;
    int64_t stuckEpisodes_ = 0;
    bool stuckLatch_ = false;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_CLAIM_REGISTRY_H
