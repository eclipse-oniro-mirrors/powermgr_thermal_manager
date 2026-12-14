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

#ifndef THERMAL_LINKAGE_TYPES_H
#define THERMAL_LINKAGE_TYPES_H

#include <cstdint>
#include <string>
#include <vector>

namespace OHOS {
namespace PowerMgr {
// Six normalized input categories (AR-01). Sleep and wakeup share one category and are
// distinguished by LinkageEvent::flag, matching the design doc wording.
enum class LinkageEventType : uint32_t {
    POWER_MODE = 0,
    SLEEP_WAKEUP,
    TAKEOVER_SUSPEND,
    THERMAL_LEVEL,
    BATTERY_STATE,
    // The power manager SA disappeared. Not a power state change: the registered callbacks are now
    // dead and must be marked stale instead of being retried against a dead service forever.
    POWER_REMOVED,
    TYPE_COUNT
};

// Source marker used by the anti-loop guard (AR-01 / AR-04).
enum class LinkageSource : uint32_t {
    POWER = 0,
    THERMAL,
    BATTERY,
    USER,
    // Linkage framework originated claims, kept DISTINCT from THERMAL on purpose. THERMAL is the
    // legacy action path (ActionCharger / ActionVoltage). Both write charging limits through the
    // same ChargeArbiter, whose key is (protocol, source): sharing one source would make them
    // OVERWRITE each other instead of merging by strictness, breaking AR-23 whenever the linkage
    // channel and an action channel happen to use the same protocol.
    THERMAL_LINKAGE,
    SOURCE_COUNT
};

// Claim priority. P0/P1 are thermal and hardware protection: their aging is FROZEN when the
// worker is stuck, otherwise a hung worker would silently release thermal protection (AR-42).
// P2 is experience-class and may still age out.
enum class LinkagePriority : uint32_t {
    P0_THERMAL_PROTECT = 0,
    P1_HARDWARE_PROTECT,
    P2_EXPERIENCE,
    PRIORITY_COUNT
};

// Resource keys arbitrated by ArbiterCore (AR-22 / AR-26).
enum class LinkageResource : uint32_t {
    CPU_BIG = 0,
    CPU_MED,
    CPU_LIT,
    GPU,
    CHARGE_CURRENT,
    CHARGE_VOLTAGE,
    FAN_DUTY,
    RESOURCE_COUNT
};

// External thermal level is 0..7. Illegal values fall back to HOT(3), never to "not hot"
// (AR-03 / AR-21 / design doc 4.10.3).
constexpr uint32_t LINKAGE_LEVEL_MIN = 0;
constexpr uint32_t LINKAGE_LEVEL_MAX = 7;
constexpr uint32_t LINKAGE_LEVEL_WARM = 2;
constexpr uint32_t LINKAGE_LEVEL_HOT = 3;
// EMERGENCY (6) and ESCAPE (7) trigger the P0 full-speed override regardless of power mode.
constexpr uint32_t LINKAGE_LEVEL_EMERGENCY = 6;

// SR-07 IR-04: per-mode temperature threshold offset, in milli-degrees, clamped to +/- this limit.
// Sign convention: a POSITIVE offset raises the alarm line (performance mode reads cooler, protects
// later); a NEGATIVE offset lowers it (power save reads hotter, protects earlier). The offset is
// subtracted from the measured temperature inside the level decision only, never from reported temps.
//
// The offset shifts the MEASURED temperature, so its magnitude is exactly the worst-case protection
// bypass: at +10C the alarm line moves 10C later, which is the largest shift a per-mode intent should
// ever be able to cause. Design 4.3.1 forbids moving an alarm line past the hardware protection point
// and its largest configured value is 6C (extreme power save), so 10C keeps a margin while bounding
// the bypass. It used to be 20C, which was large enough to hide a genuine over-temperature.
constexpr int32_t LINKAGE_MODE_OFFSET_LIMIT = 10000;

// Time budgets, single source of truth is design doc 4.10.2. The synchronous path has a 50ms
// total budget; 200ms is only the async temperature pull timeout and 500ms is the end-to-end
// alarm threshold, neither is a synchronous budget.
constexpr int64_t LINKAGE_DECIDE_BUDGET_US = 1000;
constexpr int64_t LINKAGE_SYNC_BUDGET_MS = 50;
constexpr int64_t LINKAGE_FAN_WRITE_BUDGET_MS = 10;
constexpr int64_t LINKAGE_CLAIM_BUDGET_MS = 5;
constexpr int64_t LINKAGE_SNAPSHOT_BUDGET_MS = 25;
// Budget target ONLY: the HDI calls (SetChargingLimit / LimitRequest) are synchronous binder
// IPCs with no enforced timeout. A hung call is caught by the worker heartbeat
// (LINKAGE_HEARTBEAT_STUCK_MS), which freezes P0/P1 claim aging; it is not cut off here.
constexpr int64_t LINKAGE_IPC_TIMEOUT_MS = 200;
constexpr int64_t LINKAGE_CHAIN_ALARM_MS = 500;
// Retries after the first failed SetChargingLimit in ChargeArbiter::Submit (AR-28). The perf
// cap exit needs no retry: LimitRequest is fire-and-forget and the next loop re-plans. The fan
// exit keeps its own pending/retry state machine (LINKAGE_FAN_HDI_RETRY_MS).
constexpr int32_t LINKAGE_SUBMIT_RETRY = 3;

// Bounded queue and anti-loop window (AR-02 / AR-04).
constexpr size_t LINKAGE_QUEUE_DEPTH = 32;
constexpr int64_t LINKAGE_COOLDOWN_MS = 5000;

// Lease timing, O-03 default option A: renew every 30s, lease 60s (AR-05 / AR-42).
constexpr int64_t LINKAGE_LEASE_MS = 60000;
constexpr int64_t LINKAGE_RENEW_MS = 30000;
constexpr int64_t LINKAGE_AGING_SCAN_MS = 1000;
// Three aging scan periods without a worker heartbeat means the worker is stuck.
constexpr int64_t LINKAGE_HEARTBEAT_STUCK_MS = 3000;

// Snapshot validity (AR-08).
constexpr int64_t LINKAGE_SNAPSHOT_MAX_AGE_MS = 24LL * 60 * 60 * 1000;
constexpr size_t LINKAGE_SNAPSHOT_MAX_SIZE = 4096;

// Wakeup recompute and fallback (AR-12 / AR-41 / design doc 4.10.3).
constexpr int32_t LINKAGE_WAKEUP_RETRY = 3;
constexpr int64_t LINKAGE_WAKEUP_RETRY_INTERVAL_MS = 500;
constexpr int64_t LINKAGE_SNAPSHOT_ESCALATE_MS = 10000;
// A single sample jumping this many degrees above the previous one is treated as a spike.
// The thermal HDI and the config thresholds are in MILLI-degrees (profile threshold 40000 = 40C),
// so comparisons must use the milli variant, never the plain degree value.
constexpr int32_t LINKAGE_TEMP_SPIKE_DELTA = 8;
constexpr int32_t LINKAGE_TEMP_SPIKE_DELTA_MILLI = LINKAGE_TEMP_SPIKE_DELTA * 1000;
constexpr int64_t LINKAGE_SPIKE_RECHECK_MS = 1000;
// After a spike settles, only rises are honoured for this long (design doc 4.10.3 last row).
constexpr int64_t LINKAGE_SPIKE_RISE_ONLY_MS = 10000;

// Value meaning "not intervene". Charger/voltage use -1; the SOC channel keeps INT_MAX because
// socperf reads that as unlimited (design doc 4.10.4).
constexpr int64_t LINKAGE_VALUE_NOT_INTERVENE = -1;

// SR-10 fan HDI exit: result codes of the write seam injected via FanSpeedArbiter::SetWriteFn.
// Positive sentinels so they never collide with the negative E_INNER_ERR_* codes. The arbiter stays
// free of HDI headers (host testable); fan_hdi_writer.cpp maps the HDI/IPC result onto these.
constexpr int32_t LINKAGE_FAN_HDI_UNAVAILABLE = 1;  // proxy not up yet: keep pending and retry
constexpr int32_t LINKAGE_FAN_HDI_NOT_SUPPORT = 2;  // driver has no fan PWM node: disable (AR-33)
constexpr int32_t LINKAGE_FAN_HDI_WRITE_FAIL = 3;   // node write / IPC failed: disable (AR-33)
// Startup grace cadence: while the HDI proxy is not up the duty stays pending and is retried at
// this interval instead of closing the feature (the only AR-33 exception).
constexpr int64_t LINKAGE_FAN_HDI_RETRY_MS = 1000;
// ...and the grace is BOUNDED: after this many consecutive UNAVAILABLE results the feature is
// disabled like any other dead exit. Otherwise fanLevel_ stays 0, IsAtSceneCeiling() stays
// false and the SR-08 ladder would hold the thermal frequency cap pending forever behind a
// fan that will never spin.
constexpr int32_t LINKAGE_FAN_HDI_UNAVAILABLE_MAX = 30;
// PWM duty is a percentage: 0 stops the motor, 100 is full speed.
constexpr int32_t LINKAGE_FAN_DUTY_MAX = 100;

// SR-08 (AR-22..AR-25): a cap relaxation larger than this percentage is applied in two steps,
// one interval apart, so a frequency step cannot be felt as a jolt (design doc 4.4.1). Tightening
// is always immediate. The ladder gate needs the level sustained this many evaluations.
constexpr int32_t LINKAGE_CAP_STAGE_PERCENT = 20;
constexpr int64_t LINKAGE_CAP_STAGE_INTERVAL_MS = 1000;
constexpr int32_t LINKAGE_LADDER_HOLD_EVALS = 2;

// One normalized event. Callback threads only fill this and enqueue, they never compute (AR-02).
struct LinkageEvent {
    LinkageEventType type {LinkageEventType::POWER_MODE};
    LinkageSource source {LinkageSource::POWER};
    uint64_t seq {0};
    int64_t timestampMs {0};
    int32_t intValue {0};
    bool flag {false};
    std::string strValue;
};

// One registered claim on a resource key (AR-05).
struct LinkageClaim {
    LinkageResource resource {LinkageResource::CPU_BIG};
    LinkageSource source {LinkageSource::THERMAL};
    LinkagePriority priority {LinkagePriority::P0_THERMAL_PROTECT};
    uint64_t seq {0};
    int64_t value {LINKAGE_VALUE_NOT_INTERVENE};
    int64_t expireAtMs {0};
};

// Decide output: effective value plus ownership and the claims that were clipped (AR-23).
struct LinkageDecision {
    LinkageResource resource {LinkageResource::CPU_BIG};
    int64_t effectiveValue {LINKAGE_VALUE_NOT_INTERVENE};
    LinkageSource owner {LinkageSource::THERMAL};
    uint64_t ownerSeq {0};
    bool changed {false};
    std::vector<LinkageSource> clipped;
};

const char* LinkageEventTypeName(LinkageEventType type);
const char* LinkageSourceName(LinkageSource source);
const char* LinkageResourceName(LinkageResource resource);
const char* LinkagePriorityName(LinkagePriority priority);

// Monotonic milliseconds. Never use wall clock for leases or heartbeats: a system time jump
// would otherwise cause false aging or false stuck detection (AR-42).
int64_t LinkageNowMs();
int64_t LinkageNowUs();
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_TYPES_H
