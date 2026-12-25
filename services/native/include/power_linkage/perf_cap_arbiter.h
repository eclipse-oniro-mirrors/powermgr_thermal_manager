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

#ifndef THERMAL_LINKAGE_PERF_CAP_ARBITER_H
#define THERMAL_LINKAGE_PERF_CAP_ARBITER_H

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "linkage_config.h"
#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// SR-08 (AR-22..AR-25): ONE effective frequency cap per compute resource, and the fan-first
// cooling ladder gate in front of it.
//
// Write exit: the legacy ActionSocPerfResource already reaches socperf through
// SocPerfClient::LimitRequest (SOC_PERF_ENABLE is defined on this product). With linkage on and a
// perf_cap mapping present, the action only REGISTERS a demand here; the single LimitRequest write
// happens in Submit, mirroring the SR-09a ChargeArbiter collapse. Without a mapping the legacy
// direct write stays in charge, so an uncalibrated board never loses frequency protection.
//
// Ladder gate (design doc 3.5 / 4.4.1, written at the arbitration ENTRY, not in the action classes):
// a THERMAL protection cap may only take effect when the fan has reached the scene ceiling (or the
// platform has no fan, or the fan is failed and compensating) AND the thermal level has stayed at
// WARM or above for two consecutive evaluations. While the fan still has headroom the demands stay
// registered as a pending mark and the actual frequency is untouched. On the way down the gate
// closes as soon as the level drops below WARM, so caps relax FIRST; the fan downshift is already
// delayed by its own drop hysteresis, which keeps the "relax caps first, fan last" order without
// extra timers.
//
// Policy extension (non-thermal scenario): the gate applies to THERMAL protection sources only
// (THERMAL / THERMAL_LINKAGE). Policy demands from non-thermal sources (POWER / BATTERY / USER,
// e.g. a power-save frequency cap registered by the worker from the perf_policy config) bypass
// the gate: capping a cold device for power policy reduces heat and is safe, while waiting for
// the fan ceiling would make the policy meaningless. When the gate is closed the effective value
// is the strictest POLICY demand (or the fallback when none); when open, all sources merge.
//
// Merge rule: effective value = smallest active demand of a resource, strictness over priority
// (AR-23). Revocation removes the demand; when none is left the configured fallback ("no limit",
// INT_MAX semantics for SOC) is submitted so the platform default is restored instead of latching
// the last cap. Unchanged effective values are never re-written (AR-24).
//
// Two-stage relaxation (4.4.1): a relaxation larger than 20% is applied in two steps one second
// apart to avoid a frequency step the user can feel. Tightening is always immediate: protection
// must never wait.
//
// The LimitRequest exit is injectable so the whole state machine stays host testable without the
// socperf client library; the default writer is compiled only under SOC_PERF_ENABLE.
class PerfCapArbiter {
public:
    using CapWriter = std::function<int32_t(int32_t resId, int64_t value)>;

    static PerfCapArbiter& GetInstance();

    // Injected by LinkageManager. May stay null (feature absent): SetCap then does nothing and the
    // legacy action path keeps writing directly.
    void SetConfig(const LinkageConfig* config);
    void SetWriter(CapWriter writer);

    // Register one demand. Pure memory work. value < 0 means "not intervene" and removes the
    // previous demand of that (source, channel). Same (resource, source, channel) keeps only the
    // newest entry: a registration whose seq is older than the stored one is dropped so a delayed
    // action thread cannot overwrite a newer value (4.4.2). channel distinguishes multiple action
    // instances aimed at one resource so they merge by strictness instead of overwriting (AR-23);
    // it defaults to 0 for the single-channel callers (tests / framework).
    void SetCap(LinkageResource resource, int64_t value, LinkageSource source, uint64_t seq,
        uint64_t channel = 0);
    void Revoke(LinkageSource source);
    void Clear();

    // Map a legacy action resId back to its resource. Returns RESOURCE_COUNT when unmapped, which
    // tells the action to keep its legacy direct write for that tag.
    LinkageResource ResourceOfResId(int32_t resId) const;
    // The configured "no limit" value of a resource; the action revokes instead of submitting it.
    int64_t FallbackOf(LinkageResource resource) const;

    // Ladder gate input, fed by the worker every loop iteration. fanAtCeiling must already treat
    // "no fan" and "failed fan" as true (design doc 4.4.1). The gate opens after the level has
    // stayed >= WARM for two evaluations with the fan at its ceiling, and closes immediately when
    // the level drops below WARM.
    void UpdateLadder(uint32_t level, bool fanAtCeiling, int64_t now);
    bool IsLadderOpen() const;

    // The one and only socperf write stage. Computes the effective cap per mapped resource,
    // applies the two-stage relaxation and writes only what changed, in the fixed order
    // big -> med -> lit -> gpu (4.4.2). Returns ERR_OK when nothing had to be written.
    int32_t Submit(int64_t now);

    void Reset();
    void Dump(std::string& result) const;

    // Observability for tests and dump.
    int64_t GetEffective(LinkageResource resource) const;
    int64_t GetSubmitted(LinkageResource resource) const;
    int64_t GetPendingCount() const;

private:
    PerfCapArbiter() = default;
    ~PerfCapArbiter() = default;
    PerfCapArbiter(const PerfCapArbiter&) = delete;
    PerfCapArbiter& operator=(const PerfCapArbiter&) = delete;

    // Demand key: a logical source plus a per-instance channel. Two action instances on the same
    // resource use the same source (THERMAL) but different channels, so they are separate demands
    // merged by strictness rather than one overwriting the other (AR-23).
    struct DemandKey {
        LinkageSource source {LinkageSource::THERMAL};
        uint64_t channel {0};
        bool operator<(const DemandKey& other) const
        {
            if (source != other.source) {
                return source < other.source;
            }
            return channel < other.channel;
        }
    };

    struct Demand {
        int64_t value {LINKAGE_VALUE_NOT_INTERVENE};
        uint64_t seq {0};
    };

    struct CapState {
        int64_t submitted {LINKAGE_VALUE_NOT_INTERVENE};
        // Two-stage relaxation: the final value waits here until stageDueMs.
        int64_t stagedFinal {LINKAGE_VALUE_NOT_INTERVENE};
        int64_t stageDueMs {0};
        bool staging {false};
        // False until the first real write: at boot submitted is set to the fallback WITHOUT a
        // write (AR-24), and the dump must be able to tell "never written" from "written".
        bool everWritten {false};
    };

    // One planned socperf write for this round. Declared here rather than in the .cpp so the
    // planning and submitting stages can be split into helpers that share the same type.
    struct PlannedWrite {
        LinkageResource resource {LinkageResource::RESOURCE_COUNT};
        int64_t value {0};
        int64_t prev {LINKAGE_VALUE_NOT_INTERVENE};
        bool startsStage {false};
        bool completesStage {false};
    };

    // Planning stage, lock held: turn the merged demands into the writes needed this round.
    void PlanWritesLocked(std::vector<PlannedWrite>& plan, int64_t now);
    void PlanOneLocked(LinkageResource resource, int64_t now, std::vector<PlannedWrite>& plan);
    // Two-stage relaxation state machine. Returns true when fresh planning must continue, false
    // when this resource's round is over (second stage completed now, or still waiting).
    bool FinishStagedLocked(LinkageResource resource, CapState& state, int64_t eff, int64_t now,
        std::vector<PlannedWrite>& plan);
    void PlanFreshLocked(LinkageResource resource, CapState& state, int64_t eff, int64_t now,
        std::vector<PlannedWrite>& plan);
    void PlanChangeLocked(LinkageResource resource, CapState& state, int64_t eff, int64_t now,
        std::vector<PlannedWrite>& plan);

    // Submitting stages, lock released: one function per write exit so neither outgrows the
    // length bound, and the injected test seam stays free of the socperf dependency.
    int32_t SubmitViaWriter(const std::vector<PlannedWrite>& plan, const CapWriter& writer);
#ifdef SOC_PERF_ENABLE
    int32_t SubmitViaSocPerf(const std::vector<PlannedWrite>& plan);
#else
    int32_t SubmitWithoutExit(const std::vector<PlannedWrite>& plan);
#endif
    void RollbackWrite(const PlannedWrite& item);

    int64_t CountPendingLocked() const;
    void DumpResourcesLocked(std::string& result) const;
    void AppendResourceLocked(LinkageResource resource, std::string& result) const;

    int64_t EffectiveOfLocked(LinkageResource resource) const;
    int64_t FallbackOfLocked(LinkageResource resource) const;
    // The fan-first ladder gates heat protection only; policy sources bypass it (see class note).
    static bool IsThermalSource(LinkageSource source);

    mutable std::mutex mutex_;
    const LinkageConfig* config_ {nullptr};
    CapWriter writer_;

    std::map<LinkageResource, std::map<DemandKey, Demand>> demands_;
    std::map<LinkageResource, CapState> states_;

    bool ladderOpen_ {false};
    int32_t ladderHold_ {0};
    int64_t writeCount_ {0};
    // skipCount_: effective value unchanged (includes thermal demands held back by a closed
    // ladder, see "pending=" in Dump). bootSkipCount_: fallback adopted at boot without a write.
    int64_t skipCount_ {0};
    int64_t bootSkipCount_ {0};
    int64_t stageCount_ {0};
    int64_t failCount_ {0};
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_PERF_CAP_ARBITER_H
