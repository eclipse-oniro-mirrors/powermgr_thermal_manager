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

#ifndef THERMAL_LINKAGE_CONFIG_H
#define THERMAL_LINKAGE_CONFIG_H

#include <cstdint>
#include <map>
#include <string>

#include <libxml/tree.h>

#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Tunables for the linkage feature, all coming from the new config nodes (AR-09).
//
// Failure direction is fixed by design doc table 53: a missing or malformed node degrades the
// feature, it never blocks the main config. fanEnable in particular MUST stay false when parsing
// fails or when the start duty is not calibrated, and an undeterminable node owner also means off.
struct LinkageConfig {
    bool valid {false};
    bool enable {false};
    bool fanValid {false};
    bool fanEnable {false};
    // "user", "kernel" or "unknown". Unknown means the fan feature stays off.
    std::string fanOwner {"unknown"};
    int64_t leaseMs {LINKAGE_LEASE_MS};
    int64_t renewMs {LINKAGE_RENEW_MS};
    int64_t cooldownMs {LINKAGE_COOLDOWN_MS};
    int32_t suspendMinPwm {-1};
    std::string snapshotPath;
    // Charging protocol channel used by linkage originated claims. Empty means the default channel.
    // The existing action path keeps passing its own protocol, so several channels may coexist;
    // ChargeArbiter merges per channel and still writes through one single exit.
    std::string chargeProtocol;
    // Level -> charging limit. Current in mA, voltage in mV. Absent level means no claim.
    std::map<uint32_t, int32_t> chargeCurrentByLevel;
    std::map<uint32_t, int32_t> chargeVoltageByLevel;
    // Power mode -> threshold offset in milli-degrees, consumed by SR-07 IR-04 in
    // ThermalPolicy::LevelDecision. Positive raises the alarm line (performance), negative lowers it
    // (power save). Clamped to +/- LINKAGE_MODE_OFFSET_LIMIT in Sanitize; absent mode means no offset.
    std::map<int32_t, int32_t> modeThresholdOffset;
    // Level -> fan duty percent. Consumed by SR-10 FanSpeedArbiter; absent levels fall back to the
    // built-in default curve (and the fallback is traced, AR-29).
    std::map<uint32_t, int32_t> fanDutyByLevel;
    // SR-10 (AR-29..AR-33) fan speed control tunables. Defaults follow design doc 4.6.3; every
    // value is overridable from the fan_control node and clamped in Sanitize. The PWM node path and
    // raw full-scale value are owned by the driver-side HDI config (fan_info_config), not here.
    int32_t fanStartDuty {25};              // start duty floor: any non-zero level >= this
    int32_t fanUpLeadMilli {3000};          // rise lead before the next level threshold
    int32_t fanChargeUpLeadMilli {5000};    // charging is a sustained heat source: larger lead
    int32_t fanDownHystMilli {5000};        // drop hysteresis below the current level threshold
    int64_t fanStepIntervalMs {1000};       // min interval between two single-level steps
    int64_t fanVerifyDelayMs {3000};        // rpm readback delay after a PWM write
    int32_t fanStallRatioPercent {60};      // rpm below this fraction of expected = stall
    int32_t fanMaxLevel {5};                // normal ceiling; performance raises it by one
    int32_t fanPowerSaveMaxLevel {3};
    int32_t fanExtremeMaxLevel {2};
    int32_t fanSuspendKeepTempMilli {45000}; // screen-off: keep min duty above this temp
    // Level -> expected rpm. Empty (or a level without rpm) means OPEN LOOP: no fault verdict.
    std::map<uint32_t, int32_t> fanRpmByLevel;
    // Level -> rise threshold in milli-degrees. Empty means the built-in default thresholds.
    std::map<uint32_t, int32_t> fanThresholdByLevel;
    // SR-08 (AR-22..AR-25): resource -> socperf limit tag. The legacy ActionSocPerfResource path
    // carries board specific resIds; this mapping tells PerfCapArbiter which LinkageResource a
    // resId belongs to so every demand merges into ONE effective cap per resource. Empty means
    // the feature is absent and the legacy direct write path stays in charge (degraded, never
    // blocks thermal protection).
    bool perfValid {false};
    std::map<LinkageResource, int32_t> perfResId;
    // Per-resource "no limit" value of the legacy action (its configured fallback). When an action
    // reports this value the demand is REVOKED, not submitted: SOC fallback is INT_MAX semantics,
    // submitting it as a cap would be wrong and submitting 0 would pin the lowest frequency.
    std::map<LinkageResource, int64_t> perfFallback;

    // SR-08 policy extension (non-thermal scenario): power mode -> per-resource policy cap.
    // Registered by the worker as POWER sourced demands on mode change; they bypass the
    // fan-first ladder gate because they are performance policy, not heat protection. A mode
    // absent from the map means "no policy cap"; resources absent from a mode's entry are
    // revoked when that mode becomes active. Sanitize drops unmapped resources and bad values.
    std::map<int32_t, std::map<LinkageResource, int64_t>> perfPolicyByMode;
};

// Independent, fault tolerant parsing of the two new root nodes.
//
// IMPORTANT: both entry points ALWAYS return true, even on a parse failure. ThermalSrvConfigParser::
// ParseRootNode propagates a false return to ParseXmlFile, which fails Init and prevents Publish,
// taking down the other system abilities in the same process (power, battery, display). A linkage
// config problem must never be able to do that, so failures are reported through config.valid /
// config.enable instead of through the return value.
class LinkageConfigParser {
public:
    static bool ParseLinkageNode(const xmlNodePtr& node, LinkageConfig& config);
    static bool ParseFanControlNode(const xmlNodePtr& node, LinkageConfig& config);

    // Clamp tunables into sane ranges after parsing, so a bad value cannot break the timers.
    static void Sanitize(LinkageConfig& config);

    // Sanitize split: one themed clamp group per helper, so no single function owns the table.
    static void SanitizeTiming(LinkageConfig& config);
    static void SanitizeLevelTables(LinkageConfig& config);
    static void SanitizeFanTunables(LinkageConfig& config);
    static void SanitizeFanTables(LinkageConfig& config);
    static void SanitizePerfCap(LinkageConfig& config);
    static void SanitizePerfPolicy(LinkageConfig& config);

    // Parse split: one dispatcher per root node, one helper per child element.
    static void ParseLinkageChildren(const xmlNodePtr& node, LinkageConfig& config, size_t& skipped);
    static void ParseChargeLimitChild(const xmlNodePtr& cur, LinkageConfig& config, size_t& skipped);
    static void ParseModeOffsetChild(const xmlNodePtr& cur, LinkageConfig& config, size_t& skipped);
    static void ParsePerfCapChild(const xmlNodePtr& cur, LinkageConfig& config, size_t& skipped);
    static void ParsePerfPolicyChild(const xmlNodePtr& cur, LinkageConfig& config, size_t& skipped);
    static void ReadFanScalars(const xmlNodePtr& node, LinkageConfig& config);
    static void ParseFanChildren(const xmlNodePtr& node, LinkageConfig& config);
    static void ParseCurveChild(const xmlNodePtr& cur, LinkageConfig& config);
    static void ParseThresholdChild(const xmlNodePtr& cur, LinkageConfig& config);
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_CONFIG_H
