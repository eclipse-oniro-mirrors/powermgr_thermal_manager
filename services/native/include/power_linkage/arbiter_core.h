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

#ifndef THERMAL_LINKAGE_ARBITER_CORE_H
#define THERMAL_LINKAGE_ARBITER_CORE_H

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "linkage_claim_registry.h"
#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Pure in-memory arbitration, the Decide half of the Decide/Submit split (AR-06 / AR-23,
// design doc 4.10.2). Decide must finish within LINKAGE_DECIDE_BUDGET_US and may not do file IO,
// IPC or long lock waits. Submit is a separate asynchronous stage owned by the worker.
//
// Two rules that are easy to get wrong and are safety critical:
//   * AR-23: the STRICTEST value wins, and strictness takes precedence over priority. Priority is
//     only used to pick the owner when several claims are equally strict.
//   * "not intervene" (-1) is the LOOSEST value, not the smallest one. Comparing raw values would
//     let a revoked claim win every arbitration and silently release all limits.
//
// On budget overrun the whole round is abandoned and the previous effective values are returned
// with changed=false, so a partial submit can never happen (AR-06).
class ArbiterCore {
public:
    // Platform default restored when a resource has no active claim left (AR-25). For the charge
    // channels the default is "not intervene"; for cpu/gpu caps it is the boot time platform cap,
    // which the second batch (SR-08) reads from socperf.
    void SetPlatformDefault(LinkageResource resource, int64_t value);
    int64_t GetPlatformDefault(LinkageResource resource) const;

    // True for upper-bound resources (cpu/gpu caps, charge current and voltage): smaller is
    // stricter. Fan duty is the opposite, a larger duty means more cooling.
    static bool IsCapResource(LinkageResource resource);

    // Map a raw value into a comparable strictness key, turning "not intervene" into the loosest
    // possible key for that resource direction.
    static int64_t StrictnessKey(LinkageResource resource, int64_t value);

    // Decide one resource key. Updates the stored last decision and reports changed.
    bool Decide(LinkageResource resource, const std::vector<LinkageClaim>& claims, LinkageDecision& out);

    // Decide every resource key in one timed round. Returns false on budget overrun, in which case
    // out holds the previous effective values with changed=false for every key.
    bool DecideAll(const LinkageClaimRegistry& registry, std::vector<LinkageDecision>& out);

    void Reset();
    void Dump(std::string& result) const;

private:
    bool DecideLocked(LinkageResource resource, const std::vector<LinkageClaim>& claims,
        LinkageDecision& out);
    void CollectLastLocked(std::vector<LinkageDecision>& out) const;
    // Claim selection split out of DecideLocked: strictness wins, priority only breaks a tie
    // (AR-23). Returns false when no active claim exists.
    bool SelectWinner(LinkageResource resource, const std::vector<LinkageClaim>& claims,
        LinkageClaim& winner) const;
    int64_t PlatformDefaultLocked(LinkageResource resource) const;
    static void CollectClipped(const std::vector<LinkageClaim>& claims, LinkageDecision& out);
    bool MarkChanged(LinkageResource resource, LinkageDecision& out);

    mutable std::mutex mutex_;
    std::map<LinkageResource, int64_t> defaults_;
    std::map<LinkageResource, LinkageDecision> last_;
    int64_t decideCount_ = 0;
    int64_t timeoutCount_ = 0;
    int64_t maxDecideUs_ = 0;
    int64_t changedCount_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_ARBITER_CORE_H
