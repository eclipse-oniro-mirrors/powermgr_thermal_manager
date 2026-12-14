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

#include "fan_hdi_writer.h"

#include <mutex>

#include "hdf_base.h"
#include "linkage_types.h"
#include "thermal_log.h"
#include "thermal_mgr_errors.h"
#include "v1_1/ithermal_interface.h"

namespace OHOS {
namespace PowerMgr {
namespace {
std::mutex g_fanProxyMutex;
sptr<HDI::Thermal::V1_1::IThermalInterface> g_fanProxy = nullptr;
} // namespace

int32_t FanHdiWrite(int32_t duty)
{
    sptr<HDI::Thermal::V1_1::IThermalInterface> proxy;
    {
        std::lock_guard<std::mutex> lock(g_fanProxyMutex);
        if (g_fanProxy == nullptr) {
            // Get() returns null until the thermal HDI service is registered. The caller treats
            // that as LINKAGE_FAN_HDI_UNAVAILABLE and retries, so a boot-time race is not fatal.
            g_fanProxy = HDI::Thermal::V1_1::IThermalInterface::Get();
        }
        proxy = g_fanProxy;
    }
    if (proxy == nullptr) {
        return LINKAGE_FAN_HDI_UNAVAILABLE;
    }
    const int32_t ret = proxy->SetFanSpeed(duty);
    if (ret == HDF_SUCCESS) {
        return ERR_OK;
    }
    if (ret == HDF_ERR_NOT_SUPPORT) {
        // The driver has no fan PWM node configured (uncalibrated board): close the feature.
        return LINKAGE_FAN_HDI_NOT_SUPPORT;
    }
    // Any other negative result (node write failure or IPC death) is a real failure -> AR-33.
    THERMAL_HILOGE(COMP_SVC, "linkage: fan hdi SetFanSpeed failed ret=%{public}d", ret);
    {
        // Drop the cached proxy: if the HDI service died, a later LinkageManager re-Init must be
        // able to pick up the restarted service instead of writing into a dead proxy forever.
        std::lock_guard<std::mutex> lock(g_fanProxyMutex);
        g_fanProxy = nullptr;
    }
    return LINKAGE_FAN_HDI_WRITE_FAIL;
}
} // namespace PowerMgr
} // namespace OHOS
