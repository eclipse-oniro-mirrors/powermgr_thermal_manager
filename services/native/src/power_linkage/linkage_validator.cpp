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

#include "linkage_validator.h"

#include <climits>

#include "power_mode_info.h"
#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
uint32_t LinkageValidator::NormalizeLevel(int32_t raw, bool& valid)
{
    // The live initial level can be an extremely small value before the policy has ever run, and
    // treating it as "not hot" would release protection. Degrade to HOT(3) instead (AR-03).
    if (raw < static_cast<int32_t>(LINKAGE_LEVEL_MIN) || raw > static_cast<int32_t>(LINKAGE_LEVEL_MAX)) {
        valid = false;
        return LINKAGE_LEVEL_HOT;
    }
    valid = true;
    return static_cast<uint32_t>(raw);
}

uint32_t LinkageValidator::NormalizeLevel(int32_t raw)
{
    bool valid = false;
    return NormalizeLevel(raw, valid);
}

bool LinkageValidator::IsValidPowerMode(int32_t mode)
{
    return mode == static_cast<int32_t>(PowerMode::NORMAL_MODE) ||
        mode == static_cast<int32_t>(PowerMode::POWER_SAVE_MODE) ||
        mode == static_cast<int32_t>(PowerMode::PERFORMANCE_MODE) ||
        mode == static_cast<int32_t>(PowerMode::EXTREME_POWER_SAVE_MODE) ||
        mode == static_cast<int32_t>(PowerMode::CUSTOM_POWER_SAVE_MODE);
}

int32_t LinkageValidator::NormalizePowerMode(int32_t raw)
{
    if (IsValidPowerMode(raw)) {
        return raw;
    }
    THERMAL_HILOGW(COMP_SVC, "linkage: illegal power mode %{public}d, degrade to NORMAL", raw);
    return static_cast<int32_t>(PowerMode::NORMAL_MODE);
}

uint32_t LinkageValidator::ConservativeLevel()
{
    return LINKAGE_LEVEL_HOT;
}

bool LinkageValidator::Validate(const LinkageEvent& event, std::string& reason)
{
    const size_t typeIndex = static_cast<size_t>(event.type);
    if (typeIndex >= static_cast<size_t>(LinkageEventType::TYPE_COUNT)) {
        reason = "unknown event type";
        std::lock_guard<std::mutex> lock(mutex_);
        invalidCount_++;
        return false;
    }

    const int64_t now = LinkageNowMs();
    std::lock_guard<std::mutex> lock(mutex_);

    if (!CheckFreshnessLocked(event, now, reason)) {
        return false;
    }
    if (seqInitialized_[typeIndex] && event.seq <= lastSeq_[typeIndex]) {
        outOfOrderCount_++;
        reason = "out-of-order sequence";
        return false;
    }

    // Set when an event is kept but its value was degraded. The reason must survive to the caller:
    // it is the only signal that the level in this event is not the level the producer sent.
    bool degraded = false;
    if (!CheckValueLocked(event, reason, degraded)) {
        return false;
    }
    lastSeq_[typeIndex] = event.seq;
    seqInitialized_[typeIndex] = true;
    if (!degraded) {
        reason.clear();
    }
    return true;
}

bool LinkageValidator::CheckFreshnessLocked(const LinkageEvent& event, int64_t now, std::string& reason)
{
    // A timestamp of 0 means the producer did not fill it; accept but do not treat as stale.
    if (event.timestampMs > 0 && (now - event.timestampMs) > EVENT_MAX_AGE_MS) {
        staleCount_++;
        reason = "stale timestamp";
        return false;
    }
    if (event.timestampMs > now) {
        // Future timestamp implies a producer using a different clock base: reject rather than let
        // it poison the ordering window.
        staleCount_++;
        reason = "future timestamp";
        return false;
    }
    return true;
}

bool LinkageValidator::CheckValueLocked(const LinkageEvent& event, std::string& reason, bool& degraded)
{
    switch (event.type) {
        case LinkageEventType::POWER_MODE:
            if (IsValidPowerMode(event.intValue)) {
                break;
            }
            invalidCount_++;
            reason = "illegal power mode";
            return false;
        case LinkageEventType::THERMAL_LEVEL: {
            bool valid = false;
            (void)NormalizeLevel(event.intValue, valid);
            if (valid) {
                break;
            }
            // Keep the event but flag it: the level is degraded to HOT(3) downstream, and dropping
            // it entirely would leave the previous (possibly colder) level active.
            invalidCount_++;
            reason = "illegal level, degraded to HOT";
            degraded = true;
            break;
        }
        default:
            break;
    }
    return true;
}

void LinkageValidator::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < static_cast<size_t>(LinkageEventType::TYPE_COUNT); ++i) {
        lastSeq_[i] = 0;
        seqInitialized_[i] = false;
    }
    invalidCount_ = 0;
    staleCount_ = 0;
    outOfOrderCount_ = 0;
}

void LinkageValidator::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("LinkageValidator:\n");
    result.append("  invalid=").append(std::to_string(invalidCount_));
    result.append(" stale=").append(std::to_string(staleCount_));
    result.append(" outOfOrder=").append(std::to_string(outOfOrderCount_)).append("\n");
    for (size_t i = 0; i < static_cast<size_t>(LinkageEventType::TYPE_COUNT); ++i) {
        result.append("  ").append(LinkageEventTypeName(static_cast<LinkageEventType>(i)));
        result.append(" lastSeq=").append(std::to_string(lastSeq_[i]));
        result.append(" init=").append(seqInitialized_[i] ? "1" : "0").append("\n");
    }
}
} // namespace PowerMgr
} // namespace OHOS
