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

#include "linkage_worker_io.h"

#include <algorithm>

#include "constants.h"
#include "linkage_validator.h"
#include "thermal_log.h"
#include "thermal_mgr_errors.h"
#include "thermal_service.h"
#include "thermal_srv_sensor_info.h"

namespace OHOS {
namespace PowerMgr {
namespace {
// The protection relevant sensors. A spike on any of them is handled the same way.
const SensorType PROTECTION_SENSORS[] = {SensorType::SOC, SensorType::BATTERY, SensorType::SHELL};
} // namespace

namespace LinkageWorkerIo {
bool PollThermalInfo()
{
    auto tms = ThermalService::GetInstance();
    if (tms == nullptr || !tms->IsServiceReady()) {
        return false;
    }
    return tms->GetThermalInfo() == ERR_OK;
}

void ReevaluatePolicy()
{
    auto tms = ThermalService::GetInstance();
    if (tms != nullptr) {
        tms->ReevaluatePolicyForModeChange();
    }
}

bool ReadClusterLevels(std::vector<uint32_t>& out, uint32_t& maxLevel)
{
    out.clear();
    maxLevel = LINKAGE_LEVEL_HOT;
    auto tms = ThermalService::GetInstance();
    if (tms == nullptr) {
        return false;
    }
    auto policy = tms->GetPolicy();
    if (policy == nullptr) {
        return false;
    }
    const std::map<std::string, uint32_t> levels = policy->GetClusterLevelMap();
    if (levels.empty()) {
        return false;
    }
    uint32_t maxValue = LINKAGE_LEVEL_MIN;
    for (const auto& item : levels) {
        const uint32_t normalized = LinkageValidator::NormalizeLevel(static_cast<int32_t>(item.second));
        out.push_back(normalized);
        maxValue = std::max(maxValue, normalized);
    }
    maxLevel = maxValue;
    return true;
}

size_t ReadSensorTemps(std::map<std::string, int32_t>& out)
{
    out.clear();
    auto tms = ThermalService::GetInstance();
    if (tms == nullptr) {
        return 0;
    }
    auto observer = tms->GetObserver();
    if (observer == nullptr) {
        return 0;
    }
    size_t valid = 0;
    for (const SensorType type : PROTECTION_SENSORS) {
        ThermalSrvSensorInfo info;
        // The bool is the whole point: GetTemp() discards it and returns INVALID_TEMP for a missing
        // sensor, which would be indistinguishable from a real temperature swing.
        if (!observer->GetThermalSrvSensorInfo(type, info)) {
            continue;
        }
        const int32_t temp = info.GetTemp();
        if (temp == INVALID_TEMP) {
            continue;
        }
        out[info.GetType()] = temp;
        valid++;
    }
    return valid;
}
} // namespace LinkageWorkerIo
} // namespace PowerMgr
} // namespace OHOS
