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

#include "linkage_types.h"

#include <ctime>

namespace OHOS {
namespace PowerMgr {
namespace {
const char* const EVENT_TYPE_NAMES[] = {
    "POWER_MODE", "SLEEP_WAKEUP", "TAKEOVER_SUSPEND", "THERMAL_LEVEL", "BATTERY_STATE", "POWER_REMOVED"
};
const char* const SOURCE_NAMES[] = { "POWER", "THERMAL", "BATTERY", "USER", "THERMAL_LINKAGE" };
const char* const RESOURCE_NAMES[] = {
    "cpu_big", "cpu_med", "cpu_lit", "gpu", "charge_current", "charge_voltage", "fan_duty"
};
const char* const PRIORITY_NAMES[] = { "P0", "P1", "P2" };

const char* NameAt(const char* const* table, size_t count, uint32_t index)
{
    return (index < count) ? table[index] : "UNKNOWN";
}
} // namespace

const char* LinkageEventTypeName(LinkageEventType type)
{
    return NameAt(EVENT_TYPE_NAMES, static_cast<size_t>(LinkageEventType::TYPE_COUNT), static_cast<uint32_t>(type));
}

const char* LinkageSourceName(LinkageSource source)
{
    return NameAt(SOURCE_NAMES, static_cast<size_t>(LinkageSource::SOURCE_COUNT), static_cast<uint32_t>(source));
}

const char* LinkageResourceName(LinkageResource resource)
{
    return NameAt(RESOURCE_NAMES, static_cast<size_t>(LinkageResource::RESOURCE_COUNT),
        static_cast<uint32_t>(resource));
}

const char* LinkagePriorityName(LinkagePriority priority)
{
    return NameAt(PRIORITY_NAMES, static_cast<size_t>(LinkagePriority::PRIORITY_COUNT),
        static_cast<uint32_t>(priority));
}

int64_t LinkageNowMs()
{
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

int64_t LinkageNowUs()
{
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}
} // namespace PowerMgr
} // namespace OHOS
