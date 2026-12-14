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

#ifndef THERMAL_LINKAGE_VALIDATOR_H
#define THERMAL_LINKAGE_VALIDATOR_H

#include <mutex>
#include <string>

#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Input validation and conservative degradation (AR-03 / AR-21).
// The governing rule: an invalid or unavailable value must NEVER be treated as "not hot".
// Illegal levels degrade to HOT(3), stale events are dropped and counted.
class LinkageValidator {
public:
    // Clamp a raw level into 0..7. INT_MIN / negative / >7 are illegal and become HOT(3).
    // valid reports whether the raw value was legal, so callers can record a degradation.
    static uint32_t NormalizeLevel(int32_t raw, bool& valid);
    static uint32_t NormalizeLevel(int32_t raw);

    // PowerMode enum: NORMAL=600, POWER_SAVE=601, PERFORMANCE=602, EXTREME_POWER_SAVE=603,
    // CUSTOM_POWER_SAVE=650. Anything else is illegal and degrades to NORMAL_MODE.
    static bool IsValidPowerMode(int32_t mode);
    static int32_t NormalizePowerMode(int32_t raw);

    // Validate one event: value range, monotonic sequence per type, and timestamp freshness.
    // Returns false when the event must be dropped; reason is filled for dump/diagnostics.
    bool Validate(const LinkageEvent& event, std::string& reason);

    // Conservative level used when linkage data is invalid or linkage is disabled (AR-21).
    static uint32_t ConservativeLevel();

    void Reset();
    void Dump(std::string& result) const;

private:
    static constexpr int64_t EVENT_MAX_AGE_MS = 5000;
    // Validate split: freshness, then the per-type value check. Both run under mutex_.
    bool CheckFreshnessLocked(const LinkageEvent& event, int64_t now, std::string& reason);
    bool CheckValueLocked(const LinkageEvent& event, std::string& reason, bool& degraded);
    mutable std::mutex mutex_;
    uint64_t lastSeq_[static_cast<size_t>(LinkageEventType::TYPE_COUNT)] = {};
    bool seqInitialized_[static_cast<size_t>(LinkageEventType::TYPE_COUNT)] = {};
    int64_t invalidCount_ = 0;
    int64_t staleCount_ = 0;
    int64_t outOfOrderCount_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_VALIDATOR_H
