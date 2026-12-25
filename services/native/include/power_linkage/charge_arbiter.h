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

#ifndef THERMAL_LINKAGE_CHARGE_ARBITER_H
#define THERMAL_LINKAGE_CHARGE_ARBITER_H

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Single hardware write exit for charging limits, SR-09a stage of AR-26 / AR-28.
//
// The live code has TWO write exits for the same actuator: ActionCharger::ChargerRequest calls
// IThermalInterface::SetBatteryCurrent while ActionCharger::ExecuteCurrentLimit and
// ActionVoltage::ExecuteVoltageLimit each call IBatteryInterface::SetChargingLimit. This class
// collapses them into one SetChargingLimit call carrying both current and voltage.
//
// Revocation semantics: "not intervene" is -1 and MUST still be submitted. Skipping the entry
// would leave the previous limit latched in the driver, so a revoke would never take effect.
// ChargingLimit::value is a signed int in the HDI IDL, so -1 survives the trip.
//
// KNOWN GAP, deliberately not faked: AR-28 asks for a readback 200ms after submit with a 10%
// deviation retry. IBatteryInterface v2_0 exposes no GetChargingLimit. GetCurrentNow returns the
// instantaneous battery current and GetVoltage returns the cell voltage, neither is the programmed
// limit, so neither can serve as a readback of the setpoint. Extending the HDI is forbidden by
// AGENTS.md, therefore readback verification is NOT implemented in this batch and is reported as
// unsupported in dump. Failure handling below (retry once, keep the stricter limit, report) is
// implemented.
class ChargeArbiter {
public:
    static ChargeArbiter& GetInstance();

    // Register a claim. Pure memory work, fits the 5ms local registration budget of OnSyncSleep.
    // A negative value means "not intervene" and replaces any previous claim of that source.
    void SetCurrent(const std::string& protocol, int32_t value, LinkageSource source, uint64_t seq);
    void SetVoltage(const std::string& protocol, int32_t value, LinkageSource source, uint64_t seq);

    // Drop every claim of a source. The next Submit sends -1 for the channels it owned.
    void Revoke(LinkageSource source);

    // Drop one channel of one source. Used when a lease ages out in ClaimRegistry, so the expiry
    // actually reaches the driver instead of leaving the old limit latched.
    void RevokeChannel(const std::string& protocol, LinkageSource source, bool current);
    void Clear();

    // The one and only hardware write. Called from the asynchronous Submit stage, never from
    // Decide and never from a synchronous sleep callback. Returns ERR_OK when nothing had to be
    // written because no effective value changed (unchanged keys are only renewed).
    // Internally serialized across every caller: legacy action paths and LinkageWorker all submit
    // through the same singleton, and an older target must never land after a newer one.
    int32_t Submit();

    void Dump(std::string& result) const;

private:
    struct ChannelRequest {
        int32_t current {static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE)};
        int32_t voltage {static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE)};
        uint64_t currentSeq {0};
        uint64_t voltageSeq {0};
    };

    struct ChannelTarget {
        int32_t current {static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE)};
        int32_t voltage {static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE)};
    };

    // Merge all sources of one protocol by taking the strictest (smallest) real limit.
    static int32_t MergeStrictest(int32_t lhs, int32_t rhs);
    void BuildTargetsLocked(std::map<std::string, ChannelTarget>& targets) const;
    // True as soon as one channel of one protocol differs from what the driver already holds.
    bool HasChangedLocked(const std::map<std::string, ChannelTarget>& targets) const;
    // Write exits, one per platform so neither stage outgrows the length bound.
#ifndef DRIVERS_INTERFACE_BATTERY_ENABLE
    int32_t SubmitWithoutHdi(const std::map<std::string, ChannelTarget>& targets);
#else
    int32_t SubmitViaBatteryHdi(const std::map<std::string, ChannelTarget>& targets);
    // Accounting shared by the success and failure paths of the HDI exit.
    int32_t FinishSubmit(const std::map<std::string, ChannelTarget>& targets, int32_t ret);
#endif

    mutable std::mutex mutex_;
    // Serializes the whole Submit path (snapshot targets -> HDI write -> FinishSubmit) across all
    // callers. The legacy ActionCharger/ActionVoltage paths call Submit() directly while the
    // linkage worker calls it under LinkageWorker::submitMutex_; without this lock the two paths
    // can interleave and a stale target that snapshotted old voltage/current can finish last,
    // overwriting both submitted_ and the driver nodes. Lock order: submitMutex_ -> mutex_.
    // mutex_ is released before the HDI IPC so claim registration stays non-blocking.
    std::mutex submitMutex_;
    std::map<std::string, std::map<LinkageSource, ChannelRequest>> requests_;
    std::map<std::string, ChannelTarget> submitted_;
    int64_t submitCount_ = 0;
    int64_t skipCount_ = 0;
    int64_t retryCount_ = 0;
    int64_t failCount_ = 0;
    int64_t consecutiveFailures_ = 0;
    int64_t revokeCount_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_CHARGE_ARBITER_H
