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

#include "anti_loop_guard.h"

#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
namespace {
// Only BATTERY_STATE may be rate limited. POWER_MODE is a state transition and must be delivered
// exactly once per transition, not at most once per window: dropping the last event of a burst
// inside the cooldown window leaves the cached mode and the derived policy demand stale while the
// platform mode has already changed. Outgoing mode switches stay throttled by
// AllowReverseModeSwitch().
bool CooldownApplies(LinkageEventType type)
{
    return type == LinkageEventType::BATTERY_STATE;
}
} // namespace

bool AntiLoopGuard::AllowEvent(const LinkageEvent& event)
{
    const size_t sourceIndex = static_cast<size_t>(event.source);
    const size_t typeIndex = static_cast<size_t>(event.type);
    if (sourceIndex >= static_cast<size_t>(LinkageSource::SOURCE_COUNT) ||
        typeIndex >= static_cast<size_t>(LinkageEventType::TYPE_COUNT)) {
        return false;
    }

    const int64_t now = LinkageNowMs();
    std::lock_guard<std::mutex> lock(mutex_);
    GateState& gate = gates_[sourceIndex][typeIndex];

    // Gate 3: idempotent sequence. A seq of 0 means the producer did not fill it, so the sequence
    // gate is skipped for that event instead of rejecting every such producer.
    if (event.seq != 0) {
        if (gate.seqInitialized && event.seq <= gate.lastSeq) {
            blockedBySeq_++;
            return false;
        }
    }

    // Gate 2: cooldown, with two mandatory exemptions.
    if (CooldownApplies(event.type)) {
        if (gate.lastTriggerMs > 0 && (now - gate.lastTriggerMs) < LINKAGE_COOLDOWN_MS) {
            blockedByCooldown_++;
            THERMAL_HILOGD(COMP_SVC, "linkage: cooldown drop, source=%{public}s type=%{public}s",
                LinkageSourceName(event.source), LinkageEventTypeName(event.type));
            return false;
        }
    } else if (event.type == LinkageEventType::THERMAL_LEVEL) {
        // A rise must never be delayed by the cooldown window. Record the level so that only a
        // rise (or the very first sample) is exempt; a fall may still be rate limited upstream.
        const uint32_t level = static_cast<uint32_t>(event.intValue);
        const bool rising = !levelInitialized_[sourceIndex] || level >= lastLevel_[sourceIndex];
        lastLevel_[sourceIndex] = level;
        levelInitialized_[sourceIndex] = true;
        if (!rising && gate.lastTriggerMs > 0 && (now - gate.lastTriggerMs) < LINKAGE_COOLDOWN_MS) {
            blockedByCooldown_++;
            // Refuse the event now but remember the fall so the worker can commit it when the
            // cooldown window ends. Dropping it outright leaves the stored level and charge
            // claims stale at the hot value while the policy demands have already dropped.
            PendingFall& pending = pendingFall_[sourceIndex];
            if (!pending.valid || event.seq == 0 || event.seq >= pending.seq) {
                pending.valid = true;
                pending.level = level;
                pending.seq = event.seq;
                pending.dueAtMs = gate.lastTriggerMs + LINKAGE_COOLDOWN_MS;
            }
            return false;
        }
        // An accepted level (rise or allowed fall) supersedes any older refused fall.
        pendingFall_[sourceIndex].valid = false;
    }

    gate.lastTriggerMs = now;
    if (event.seq != 0) {
        gate.lastSeq = event.seq;
        gate.seqInitialized = true;
    }
    return true;
}

bool AntiLoopGuard::TakeDuePendingThermalLevel(int64_t now, uint32_t& level, uint64_t& seq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t s = 0; s < static_cast<size_t>(LinkageSource::SOURCE_COUNT); ++s) {
        PendingFall& pending = pendingFall_[s];
        if (!pending.valid || now < pending.dueAtMs) {
            continue;
        }
        level = pending.level;
        seq = pending.seq;
        pending = PendingFall();
        GateState& gate = gates_[s][static_cast<size_t>(LinkageEventType::THERMAL_LEVEL)];
        gate.lastTriggerMs = now;
        if (seq != 0) {
            gate.lastSeq = seq;
            gate.seqInitialized = true;
        }
        lastLevel_[s] = level;
        levelInitialized_[s] = true;
        return true;
    }
    return false;
}

void AntiLoopGuard::ClearPendingThermalLevel()
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t s = 0; s < static_cast<size_t>(LinkageSource::SOURCE_COUNT); ++s) {
        pendingFall_[s].valid = false;
    }
}

bool AntiLoopGuard::AllowReverseModeSwitch(LinkageSource source, std::string& reason) const
{
    const size_t sourceIndex = static_cast<size_t>(source);
    if (sourceIndex >= static_cast<size_t>(LinkageSource::SOURCE_COUNT)) {
        reason = "unknown source";
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    // Gate 1: the thermal side must not drive the power mode in the reverse direction. Mode driven
    // thermal admission (SR-07) and performance mode arbitration (SR-12) are later batches; until
    // they land, a THERMAL originated mode switch would close the loop with no damping at all.
    if (source == LinkageSource::THERMAL || source == LinkageSource::THERMAL_LINKAGE) {
        blockedReverse_++;
        reason = "thermal originated mode switch is forbidden";
        THERMAL_HILOGW(COMP_SVC, "linkage: blocked reverse mode switch from thermal");
        return false;
    }

    const GateState& gate = gates_[sourceIndex][static_cast<size_t>(LinkageEventType::POWER_MODE)];
    const int64_t now = LinkageNowMs();
    if (gate.lastTriggerMs > 0 && (now - gate.lastTriggerMs) < LINKAGE_COOLDOWN_MS) {
        blockedByCooldown_++;
        reason = "mode switch within cooldown window";
        return false;
    }
    reason.clear();
    return true;
}

bool AntiLoopGuard::AllowThresholdOffset(LinkageSource source, bool carriesModeChange,
    std::string& reason) const
{
    if (static_cast<size_t>(source) >= static_cast<size_t>(LinkageSource::SOURCE_COUNT)) {
        reason = "unknown source";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // A threshold offset and a mode change are two different actuators. Combining them lets one
    // decision reach the mode module twice through different paths, which the started_ guard in
    // PowerModeModule::EnableMode would then silently drop.
    if (carriesModeChange) {
        blockedReverse_++;
        reason = "threshold offset must not carry a mode change";
        return false;
    }
    reason.clear();
    return true;
}

void AntiLoopGuard::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t s = 0; s < static_cast<size_t>(LinkageSource::SOURCE_COUNT); ++s) {
        lastLevel_[s] = 0;
        levelInitialized_[s] = false;
        pendingFall_[s] = PendingFall();
        for (size_t t = 0; t < static_cast<size_t>(LinkageEventType::TYPE_COUNT); ++t) {
            gates_[s][t] = GateState();
        }
    }
    blockedByCooldown_ = 0;
    blockedBySeq_ = 0;
    blockedReverse_ = 0;
}

void AntiLoopGuard::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("AntiLoopGuard:\n");
    result.append("  cooldownMs=").append(std::to_string(LINKAGE_COOLDOWN_MS));
    result.append(" blockedByCooldown=").append(std::to_string(blockedByCooldown_));
    result.append(" blockedBySeq=").append(std::to_string(blockedBySeq_));
    result.append(" blockedReverse=").append(std::to_string(blockedReverse_)).append("\n");
    for (size_t s = 0; s < static_cast<size_t>(LinkageSource::SOURCE_COUNT); ++s) {
        result.append("  source=").append(LinkageSourceName(static_cast<LinkageSource>(s)));
        result.append(" lastLevel=").append(std::to_string(lastLevel_[s]));
        result.append(" levelInit=").append(levelInitialized_[s] ? "1" : "0").append("\n");
        for (size_t t = 0; t < static_cast<size_t>(LinkageEventType::TYPE_COUNT); ++t) {
            const GateState& gate = gates_[s][t];
            if (!gate.seqInitialized && gate.lastTriggerMs == 0) {
                continue;
            }
            result.append("    ").append(LinkageEventTypeName(static_cast<LinkageEventType>(t)));
            result.append(" lastSeq=").append(std::to_string(gate.lastSeq));
            result.append(" lastTriggerMs=").append(std::to_string(gate.lastTriggerMs)).append("\n");
        }
        if (pendingFall_[s].valid) {
            result.append("    THERMAL_LEVEL pendingFall level=")
                .append(std::to_string(pendingFall_[s].level))
                .append(" dueAtMs=").append(std::to_string(pendingFall_[s].dueAtMs)).append("\n");
        }
    }
}
} // namespace PowerMgr
} // namespace OHOS
