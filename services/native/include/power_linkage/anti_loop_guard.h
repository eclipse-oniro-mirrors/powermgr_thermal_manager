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

#ifndef THERMAL_LINKAGE_ANTI_LOOP_GUARD_H
#define THERMAL_LINKAGE_ANTI_LOOP_GUARD_H

#include <mutex>
#include <string>

#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Three gates against linkage feedback loops (AR-04):
//   1. source marker  - a THERMAL sourced claim never blocks itself, but it must never trigger an
//                       upstream power mode switch in the reverse direction;
//   2. cooldown window- the same source triggering the same action within 5s executes only once.
//                       Scope is limited to POWER_MODE and BATTERY_STATE. Sleep/wakeup, screen-off
//                       pre-warning and takeover are state transitions and must never be swallowed;
//                       a THERMAL_LEVEL rise is always exempt so protection is never delayed;
//   3. idempotent seq - a repeated sequence number is dropped.
// Additionally, applying a threshold offset must not change the power mode, and changing the mode
// inside a mode callback is forbidden: PowerModeModule::EnableMode silently drops re-entrant calls
// (started_ guard), so a 5s cooldown alone is not sufficient protection.
class AntiLoopGuard {
public:
    // Gate for an inbound event. Returns true when the event may proceed.
    bool AllowEvent(const LinkageEvent& event);

    // A THERMAL_LEVEL fall that landed inside the cooldown window is refused above, but it must
    // not be lost: the stored level and charge claims would stay at the hot value while policy
    // demands have already dropped. The guard keeps the latest refused fall and the worker
    // commits it once the cooldown window ends. Returns true and clears the pending entry when
    // the window has elapsed.
    bool TakeDuePendingThermalLevel(int64_t now, uint32_t& level, uint64_t& seq);

    // An accepted commit from any path supersedes an older refused fall (e.g. a rise or a
    // measured recompute), so the pending downgrade must be discarded.
    void ClearPendingThermalLevel();

    // Gate for a reverse action: THERMAL originating requests must not switch the power mode.
    // Returns false and fills reason when the reverse trigger is forbidden.
    bool AllowReverseModeSwitch(LinkageSource source, std::string& reason) const;

    // Gate for applying a threshold offset: it must not carry a mode change.
    bool AllowThresholdOffset(LinkageSource source, bool carriesModeChange, std::string& reason) const;

    void Reset();
    void Dump(std::string& result) const;

private:
    struct GateState {
        int64_t lastTriggerMs = 0;
        uint64_t lastSeq = 0;
        bool seqInitialized = false;
    };

    // Latest THERMAL_LEVEL fall refused by the cooldown gate, per source. Collapsing repeated
    // falls into one entry means the final level after the window matches the newest policy
    // decision rather than replaying a burst.
    struct PendingFall {
        bool valid = false;
        uint32_t level = 0;
        uint64_t seq = 0;
        int64_t dueAtMs = 0;
    };
    PendingFall pendingFall_[static_cast<size_t>(LinkageSource::SOURCE_COUNT)];

    // Last accepted level per source. A rise (or the first sample) bypasses the cooldown gate.
    uint32_t lastLevel_[static_cast<size_t>(LinkageSource::SOURCE_COUNT)] = {};
    bool levelInitialized_[static_cast<size_t>(LinkageSource::SOURCE_COUNT)] = {};

    mutable std::mutex mutex_;
    GateState gates_[static_cast<size_t>(LinkageSource::SOURCE_COUNT)]
                    [static_cast<size_t>(LinkageEventType::TYPE_COUNT)];
    // Diagnostic counters. AllowReverseModeSwitch and AllowThresholdOffset are logically const
    // gates - they never mutate gate state - yet they still record why a request was refused, so
    // the two counters they touch must be mutable.
    mutable int64_t blockedByCooldown_ = 0;
    int64_t blockedBySeq_ = 0;
    mutable int64_t blockedReverse_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_ANTI_LOOP_GUARD_H
