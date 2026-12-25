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

#include "linkage_config.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <limits>

#include "linkage_validator.h"
#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
namespace {
int64_t ReadIntProp(const xmlNodePtr& node, const char* name, bool& ok)
{
    ok = false;
    xmlChar* prop = xmlGetProp(node, BAD_CAST name);
    if (prop == nullptr) {
        return 0;
    }
    const std::string text(reinterpret_cast<char*>(prop));
    xmlFree(prop);
    if (text.empty()) {
        return 0;
    }
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != '\0') {
        return 0;
    }
    ok = true;
    return static_cast<int64_t>(value);
}

std::string ReadStringProp(const xmlNodePtr& node, const char* name)
{
    xmlChar* prop = xmlGetProp(node, BAD_CAST name);
    if (prop == nullptr) {
        return "";
    }
    const std::string text(reinterpret_cast<char*>(prop));
    xmlFree(prop);
    return text;
}

int64_t ReadIntPropOr(const xmlNodePtr& node, const char* name, int64_t fallback)
{
    bool ok = false;
    const int64_t value = ReadIntProp(node, name, ok);
    return ok ? value : fallback;
}

// Map a perf_cap / perf_policy child element name onto its compute resource. Shared by both
// parsers so the four tag names are spelled once.
LinkageResource ResourceOfNodeName(const xmlNodePtr& node)
{
    if (!xmlStrcmp(node->name, BAD_CAST"cpu_big")) {
        return LinkageResource::CPU_BIG;
    }
    if (!xmlStrcmp(node->name, BAD_CAST"cpu_med")) {
        return LinkageResource::CPU_MED;
    }
    if (!xmlStrcmp(node->name, BAD_CAST"cpu_lit")) {
        return LinkageResource::CPU_LIT;
    }
    if (!xmlStrcmp(node->name, BAD_CAST"gpu")) {
        return LinkageResource::GPU;
    }
    return LinkageResource::RESOURCE_COUNT;
}
} // namespace

void LinkageConfigParser::Sanitize(LinkageConfig& config)
{
    SanitizeTiming(config);
    SanitizeLevelTables(config);
    SanitizeFanTunables(config);
    SanitizeFanTables(config);
    SanitizePerfCap(config);
    SanitizePerfPolicy(config);
}

void LinkageConfigParser::SanitizeTiming(LinkageConfig& config)
{
    config.leaseMs = std::min<int64_t>(std::max<int64_t>(config.leaseMs, 1000), 600000);
    // Safety: renewal must happen well before the lease expires, otherwise a protection claim would
    // age out between two renewals and thermal limiting would flap off periodically.
    config.renewMs = std::min<int64_t>(std::max<int64_t>(config.renewMs, 1000), config.leaseMs / 2);
    config.cooldownMs = std::min<int64_t>(std::max<int64_t>(config.cooldownMs, 0), 60000);
    if (config.suspendMinPwm < 0 || config.suspendMinPwm > LINKAGE_FAN_DUTY_MAX) {
        config.suspendMinPwm = -1;
    }
}

void LinkageConfigParser::SanitizeLevelTables(LinkageConfig& config)
{
    // Drop out of range levels instead of letting them reach the arbiter.
    for (auto it = config.chargeCurrentByLevel.begin(); it != config.chargeCurrentByLevel.end();) {
        if (it->first > LINKAGE_LEVEL_MAX) {
            it = config.chargeCurrentByLevel.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = config.chargeVoltageByLevel.begin(); it != config.chargeVoltageByLevel.end();) {
        if (it->first > LINKAGE_LEVEL_MAX) {
            it = config.chargeVoltageByLevel.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = config.fanDutyByLevel.begin(); it != config.fanDutyByLevel.end();) {
        if (it->first > LINKAGE_LEVEL_MAX || it->second < 0 || it->second > LINKAGE_FAN_DUTY_MAX) {
            it = config.fanDutyByLevel.erase(it);
        } else {
            ++it;
        }
    }
}

void LinkageConfigParser::SanitizeFanTunables(LinkageConfig& config)
{
    // SR-10: clamp the fan tunables so a bad tuning value cannot stall the motor (start duty),
    // flap the speed (step interval) or fabricate stall verdicts (ratio). Levels stay inside 0..7.
    config.fanStartDuty = std::min<int32_t>(std::max<int32_t>(config.fanStartDuty, 0),
        LINKAGE_FAN_DUTY_MAX);
    config.fanUpLeadMilli = std::min<int32_t>(std::max<int32_t>(config.fanUpLeadMilli, 0), 20000);
    config.fanChargeUpLeadMilli =
        std::min<int32_t>(std::max<int32_t>(config.fanChargeUpLeadMilli, 0), 20000);
    config.fanDownHystMilli = std::min<int32_t>(std::max<int32_t>(config.fanDownHystMilli, 0), 20000);
    config.fanStepIntervalMs = std::min<int64_t>(std::max<int64_t>(config.fanStepIntervalMs, 1000), 60000);
    config.fanVerifyDelayMs = std::min<int64_t>(std::max<int64_t>(config.fanVerifyDelayMs, 1000), 60000);
    config.fanStallRatioPercent = std::min<int32_t>(std::max<int32_t>(config.fanStallRatioPercent, 1), 100);
    config.fanMaxLevel = std::min<int32_t>(std::max<int32_t>(config.fanMaxLevel, 0),
        static_cast<int32_t>(LINKAGE_LEVEL_MAX));
    config.fanPowerSaveMaxLevel = std::min<int32_t>(std::max<int32_t>(config.fanPowerSaveMaxLevel, 0),
        static_cast<int32_t>(LINKAGE_LEVEL_MAX));
    config.fanExtremeMaxLevel = std::min<int32_t>(std::max<int32_t>(config.fanExtremeMaxLevel, 0),
        static_cast<int32_t>(LINKAGE_LEVEL_MAX));
    config.fanSuspendKeepTempMilli =
        std::min<int32_t>(std::max<int32_t>(config.fanSuspendKeepTempMilli, 0), 100000);
}

void LinkageConfigParser::SanitizeFanTables(LinkageConfig& config)
{
    for (auto it = config.fanRpmByLevel.begin(); it != config.fanRpmByLevel.end();) {
        if (it->first > LINKAGE_LEVEL_MAX || it->second <= 0) {
            it = config.fanRpmByLevel.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = config.fanThresholdByLevel.begin(); it != config.fanThresholdByLevel.end();) {
        if (it->first > LINKAGE_LEVEL_MAX || it->second <= 0) {
            it = config.fanThresholdByLevel.erase(it);
        } else {
            ++it;
        }
    }
    // SR-07 IR-04: clamp each per-mode threshold offset so a bad tuning value cannot shift the alarm
    // line by an absurd amount. The sign is preserved (positive = performance raises the line).
    for (auto& item : config.modeThresholdOffset) {
        item.second = std::min<int32_t>(std::max<int32_t>(item.second, -LINKAGE_MODE_OFFSET_LIMIT),
            LINKAGE_MODE_OFFSET_LIMIT);
    }
}

void LinkageConfigParser::SanitizePerfCap(LinkageConfig& config)
{
    // SR-08: a limit tag must be a positive socperf resId and the fallback (the legacy action's
    // "no limit" value) must be non-negative. Illegal entries are dropped, never defaulted: a wrong
    // tag would write a cap onto an unrelated socperf resource.
    for (auto it = config.perfResId.begin(); it != config.perfResId.end();) {
        if (it->second <= 0) {
            config.perfFallback.erase(it->first);
            it = config.perfResId.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = config.perfFallback.begin(); it != config.perfFallback.end();) {
        if (it->second < 0 || config.perfResId.find(it->first) == config.perfResId.end()) {
            it = config.perfFallback.erase(it);
        } else {
            ++it;
        }
    }
}

void LinkageConfigParser::SanitizePerfPolicy(LinkageConfig& config)
{
    // SR-08 policy extension: a policy cap must be a positive in-range value on a MAPPED resource;
    // unmapped resources keep the legacy path and must not grow a policy demand. Modes left empty
    // after filtering are dropped so "absent mode" stays "no policy cap".
    for (auto modeIt = config.perfPolicyByMode.begin(); modeIt != config.perfPolicyByMode.end();) {
        // Sanitize must be self-contained: a caller that builds a config by hand and only runs
        // Sanitize (tests / future hot reload) must not keep illegal modes behind.
        if (!LinkageValidator::IsValidPowerMode(modeIt->first)) {
            modeIt = config.perfPolicyByMode.erase(modeIt);
            continue;
        }
        auto& caps = modeIt->second;
        for (auto it = caps.begin(); it != caps.end();) {
            if (it->second <= 0 || it->second > std::numeric_limits<int32_t>::max() ||
                config.perfResId.find(it->first) == config.perfResId.end()) {
                it = caps.erase(it);
            } else {
                ++it;
            }
        }
        if (caps.empty()) {
            modeIt = config.perfPolicyByMode.erase(modeIt);
        } else {
            ++modeIt;
        }
    }
}

bool LinkageConfigParser::ParseLinkageNode(const xmlNodePtr& node, LinkageConfig& config)
{
    // Failure is reported through config.valid / config.enable, NEVER through the return value.
    config.valid = false;
    config.enable = false;
    if (node == nullptr) {
        THERMAL_HILOGE(COMP_SVC, "linkage: null config node, feature stays off");
        return true;
    }

    bool ok = false;
    const int64_t enable = ReadIntProp(node, "enable", ok);
    if (!ok) {
        THERMAL_HILOGE(COMP_SVC, "linkage: enable attribute missing or illegal, feature stays off");
        return true;
    }

    config.leaseMs = ReadIntPropOr(node, "lease_ms", LINKAGE_LEASE_MS);
    config.renewMs = ReadIntPropOr(node, "renew_ms", LINKAGE_RENEW_MS);
    config.cooldownMs = ReadIntPropOr(node, "cooldown_ms", LINKAGE_COOLDOWN_MS);
    config.snapshotPath = ReadStringProp(node, "snapshot_path");
    config.chargeProtocol = ReadStringProp(node, "charge_protocol");

    size_t skipped = 0;
    ParseLinkageChildren(node, config, skipped);
    if (skipped > 0) {
        THERMAL_HILOGW(COMP_SVC, "linkage: skipped %{public}zu illegal config entries, degraded not blocked",
            skipped);
    }

    Sanitize(config);
    config.valid = true;
    config.enable = (enable != 0);
    // SR-08: the cap arbitration only takes over the write exit when at least one resource is
    // mapped. Without a mapping the legacy ActionSocPerfResource path keeps writing directly, so
    // an uncalibrated board never loses frequency protection.
    config.perfValid = !config.perfResId.empty();
    THERMAL_HILOGI(COMP_SVC, "linkage: config parsed, enable=%{public}d currentLevels=%{public}zu",
        config.enable ? 1 : 0, config.chargeCurrentByLevel.size());
    return true;
}

void LinkageConfigParser::ParseLinkageChildren(const xmlNodePtr& node, LinkageConfig& config,
    size_t& skipped)
{
    for (xmlNodePtr cur = node->xmlChildrenNode; cur != nullptr; cur = cur->next) {
        if (!xmlStrcmp(cur->name, BAD_CAST"charge_limit")) {
            ParseChargeLimitChild(cur, config, skipped);
        } else if (!xmlStrcmp(cur->name, BAD_CAST"mode_offset")) {
            ParseModeOffsetChild(cur, config, skipped);
        } else if (!xmlStrcmp(cur->name, BAD_CAST"perf_cap")) {
            ParsePerfCapChild(cur, config, skipped);
        } else if (!xmlStrcmp(cur->name, BAD_CAST"perf_policy")) {
            ParsePerfPolicyChild(cur, config, skipped);
        }
        // Unknown children are ignored so a newer config stays readable by an older build.
    }
}

void LinkageConfigParser::ParseChargeLimitChild(const xmlNodePtr& cur, LinkageConfig& config,
    size_t& skipped)
{
    bool levelOk = false;
    const int64_t level = ReadIntProp(cur, "level", levelOk);
    if (!levelOk || level < 0 || level > static_cast<int64_t>(LINKAGE_LEVEL_MAX)) {
        skipped++;
        return;
    }
    bool currentOk = false;
    const int64_t current = ReadIntProp(cur, "current", currentOk);
    if (currentOk) {
        config.chargeCurrentByLevel[static_cast<uint32_t>(level)] = static_cast<int32_t>(current);
    }
    bool voltageOk = false;
    const int64_t voltage = ReadIntProp(cur, "voltage", voltageOk);
    if (voltageOk) {
        config.chargeVoltageByLevel[static_cast<uint32_t>(level)] = static_cast<int32_t>(voltage);
    }
}

void LinkageConfigParser::ParseModeOffsetChild(const xmlNodePtr& cur, LinkageConfig& config,
    size_t& skipped)
{
    bool modeOk = false;
    const int64_t mode = ReadIntProp(cur, "mode", modeOk);
    bool offsetOk = false;
    const int64_t offset = ReadIntProp(cur, "offset", offsetOk);
    if (modeOk && offsetOk) {
        config.modeThresholdOffset[static_cast<int32_t>(mode)] = static_cast<int32_t>(offset);
    } else {
        skipped++;
    }
}

void LinkageConfigParser::ParsePerfCapChild(const xmlNodePtr& cur, LinkageConfig& config, size_t& skipped)
{
    // SR-08: map each compute resource to its socperf limit tag and the legacy action's "no limit"
    // fallback. Absent resources simply keep the legacy direct write path.
    for (xmlNodePtr res = cur->xmlChildrenNode; res != nullptr; res = res->next) {
        const LinkageResource resource = ResourceOfNodeName(res);
        if (resource == LinkageResource::RESOURCE_COUNT) {
            continue;
        }
        bool resIdOk = false;
        const int64_t resId = ReadIntProp(res, "res_id", resIdOk);
        // Bounds both ways before the narrowing cast: a tag above INT32_MAX would wrap to a small
        // positive int32 and slip past the <= 0 check, writing a cap onto an unrelated resource.
        if (!resIdOk || resId <= 0 || resId > std::numeric_limits<int32_t>::max()) {
            skipped++;
            continue;
        }
        config.perfResId[resource] = static_cast<int32_t>(resId);
        bool fallbackOk = false;
        const int64_t fallback = ReadIntProp(res, "fallback", fallbackOk);
        if (fallbackOk && fallback >= 0) {
            config.perfFallback[resource] = fallback;
        }
    }
}

void LinkageConfigParser::ParsePerfPolicyChild(const xmlNodePtr& cur, LinkageConfig& config,
    size_t& skipped)
{
    // SR-08 policy extension: per power mode, the frequency caps a cold device should still honour
    // for power policy (e.g. power save). Values are validated in Sanitize against the perf_cap
    // mapping, so node order in the XML does not matter.
    for (xmlNodePtr mode = cur->xmlChildrenNode; mode != nullptr; mode = mode->next) {
        if (xmlStrcmp(mode->name, BAD_CAST"mode")) {
            continue;
        }
        bool modeOk = false;
        const int64_t modeId = ReadIntProp(mode, "id", modeOk);
        if (!modeOk || modeId < std::numeric_limits<int32_t>::min() ||
            modeId > std::numeric_limits<int32_t>::max() ||
            !LinkageValidator::IsValidPowerMode(static_cast<int32_t>(modeId))) {
            skipped++;
            continue;
        }
        auto& caps = config.perfPolicyByMode[static_cast<int32_t>(modeId)];
        for (xmlNodePtr res = mode->xmlChildrenNode; res != nullptr; res = res->next) {
            const LinkageResource resource = ResourceOfNodeName(res);
            if (resource == LinkageResource::RESOURCE_COUNT) {
                continue;
            }
            bool capOk = false;
            const int64_t cap = ReadIntProp(res, "cap", capOk);
            if (capOk) {
                caps[resource] = cap;
            } else {
                skipped++;
            }
        }
    }
}

bool LinkageConfigParser::ParseFanControlNode(const xmlNodePtr& node, LinkageConfig& config)
{
    // Table 53: a fan_control parse failure MUST close the fan feature, never default it to on.
    config.fanValid = false;
    config.fanEnable = false;
    if (node == nullptr) {
        THERMAL_HILOGE(COMP_SVC, "linkage: null fan_control node, fan stays off");
        return true;
    }

    bool ok = false;
    const int64_t enable = ReadIntProp(node, "enable", ok);
    if (!ok) {
        THERMAL_HILOGE(COMP_SVC, "linkage: fan_control enable missing or illegal, fan stays off");
        return true;
    }

    config.fanOwner = ReadStringProp(node, "owner");
    if (config.fanOwner != "user" && config.fanOwner != "kernel") {
        // Table 54: when ownership cannot be determined the fan feature is closed, because writing
        // a node the kernel already owns would fight the in-kernel thermal governor.
        THERMAL_HILOGE(COMP_SVC, "linkage: fan owner undeterminable (%{public}s), fan stays off",
            config.fanOwner.c_str());
        config.fanOwner = "unknown";
        return true;
    }
    ReadFanScalars(node, config);
    ParseFanChildren(node, config);

    Sanitize(config);
    if (config.fanDutyByLevel.empty()) {
        // AR-29: without a calibrated start duty the feature is closed.
        THERMAL_HILOGE(COMP_SVC, "linkage: fan start duty not calibrated, fan stays off");
        return true;
    }
    config.fanValid = true;
    config.fanEnable = (enable != 0);
    THERMAL_HILOGI(COMP_SVC, "linkage: fan_control parsed, enable=%{public}d owner=%{public}s",
        config.fanEnable ? 1 : 0, config.fanOwner.c_str());
    return true;
}

void LinkageConfigParser::ReadFanScalars(const xmlNodePtr& node, LinkageConfig& config)
{
    config.suspendMinPwm = static_cast<int32_t>(ReadIntPropOr(node, "suspend_min_pwm", -1));
    // SR-10 tunables, all optional: absent attributes keep the design doc 4.6.3 defaults.
    config.fanStartDuty = static_cast<int32_t>(ReadIntPropOr(node, "start_duty", config.fanStartDuty));
    config.fanUpLeadMilli = static_cast<int32_t>(ReadIntPropOr(node, "up_lead", config.fanUpLeadMilli));
    config.fanChargeUpLeadMilli =
        static_cast<int32_t>(ReadIntPropOr(node, "charge_up_lead", config.fanChargeUpLeadMilli));
    config.fanDownHystMilli = static_cast<int32_t>(ReadIntPropOr(node, "down_hyst", config.fanDownHystMilli));
    config.fanStepIntervalMs = ReadIntPropOr(node, "step_interval", config.fanStepIntervalMs);
    config.fanVerifyDelayMs = ReadIntPropOr(node, "verify_delay", config.fanVerifyDelayMs);
    config.fanStallRatioPercent =
        static_cast<int32_t>(ReadIntPropOr(node, "stall_ratio", config.fanStallRatioPercent));
    config.fanMaxLevel = static_cast<int32_t>(ReadIntPropOr(node, "max_level", config.fanMaxLevel));
    config.fanPowerSaveMaxLevel =
        static_cast<int32_t>(ReadIntPropOr(node, "powersave_max_level", config.fanPowerSaveMaxLevel));
    config.fanExtremeMaxLevel =
        static_cast<int32_t>(ReadIntPropOr(node, "extreme_max_level", config.fanExtremeMaxLevel));
    config.fanSuspendKeepTempMilli =
        static_cast<int32_t>(ReadIntPropOr(node, "suspend_keep_temp", config.fanSuspendKeepTempMilli));
}

void LinkageConfigParser::ParseFanChildren(const xmlNodePtr& node, LinkageConfig& config)
{
    for (xmlNodePtr cur = node->xmlChildrenNode; cur != nullptr; cur = cur->next) {
        if (!xmlStrcmp(cur->name, BAD_CAST"curve")) {
            ParseCurveChild(cur, config);
        } else if (!xmlStrcmp(cur->name, BAD_CAST"threshold")) {
            ParseThresholdChild(cur, config);
        }
    }
}

void LinkageConfigParser::ParseCurveChild(const xmlNodePtr& cur, LinkageConfig& config)
{
    bool levelOk = false;
    const int64_t level = ReadIntProp(cur, "level", levelOk);
    bool dutyOk = false;
    const int64_t duty = ReadIntProp(cur, "duty", dutyOk);
    if (!levelOk || !dutyOk || level < 0 || level > static_cast<int64_t>(LINKAGE_LEVEL_MAX)) {
        return;
    }
    config.fanDutyByLevel[static_cast<uint32_t>(level)] = static_cast<int32_t>(duty);
    // Optional expected rpm for the readback verification (AR-31). A curve without rpm keeps the
    // fan OPEN LOOP: writes happen, no fault is ever judged.
    bool rpmOk = false;
    const int64_t rpm = ReadIntProp(cur, "rpm", rpmOk);
    if (rpmOk && rpm > 0) {
        config.fanRpmByLevel[static_cast<uint32_t>(level)] = static_cast<int32_t>(rpm);
    }
}

void LinkageConfigParser::ParseThresholdChild(const xmlNodePtr& cur, LinkageConfig& config)
{
    // Optional per-level rise threshold (milli-degrees) for the 3C lead / hysteresis.
    bool levelOk = false;
    const int64_t level = ReadIntProp(cur, "level", levelOk);
    bool tempOk = false;
    const int64_t temp = ReadIntProp(cur, "temp", tempOk);
    if (levelOk && tempOk && level >= 0 && level <= static_cast<int64_t>(LINKAGE_LEVEL_MAX)) {
        config.fanThresholdByLevel[static_cast<uint32_t>(level)] = static_cast<int32_t>(temp);
    }
}
} // namespace PowerMgr
} // namespace OHOS
