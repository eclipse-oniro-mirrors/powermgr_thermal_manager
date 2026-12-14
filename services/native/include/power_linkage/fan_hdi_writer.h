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

#ifndef THERMAL_LINKAGE_FAN_HDI_WRITER_H
#define THERMAL_LINKAGE_FAN_HDI_WRITER_H

#include <cstdint>

namespace OHOS {
namespace PowerMgr {
// The production fan write seam injected into FanSpeedArbiter::SetWriteFn. Calls the thermal HDI
// v1_1 SetFanSpeed(duty) and maps the result onto ERR_OK / LINKAGE_FAN_HDI_* codes. This is the
// ONLY power_linkage translation unit that pulls the HDI proxy header; fan_speed_arbiter.cpp stays
// HDI-free so the host test build can compile it directly.
int32_t FanHdiWrite(int32_t duty);
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_FAN_HDI_WRITER_H
