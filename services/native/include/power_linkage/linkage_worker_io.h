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

#ifndef THERMAL_LINKAGE_WORKER_IO_H
#define THERMAL_LINKAGE_WORKER_IO_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace OHOS {
namespace PowerMgr {
// The reads LinkageWorker needs from outside the linkage module (the thermal service singleton:
// measured recompute, cluster levels, protection sensor temperatures, policy re-evaluation).
//
// Declared as free functions so linkage_worker.cpp stays free of the service singleton and can be
// compiled into the unit test binary, where the tests supply controlled implementations. The
// production definitions live in linkage_worker_io.cpp.
namespace LinkageWorkerIo {
// True when the thermal service is ready and GetThermalInfo() succeeded.
bool PollThermalInfo();
// Re-run the policy after a power mode change so the mode threshold offset takes effect promptly.
void ReevaluatePolicy();
// Snapshot the policy cluster levels; false when the policy has no data.
bool ReadClusterLevels(std::vector<uint32_t>& out, uint32_t& maxLevel);
// Read the protection relevant sensor temperatures; returns the number of valid samples.
size_t ReadSensorTemps(std::map<std::string, int32_t>& out);
} // namespace LinkageWorkerIo
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_WORKER_IO_H
