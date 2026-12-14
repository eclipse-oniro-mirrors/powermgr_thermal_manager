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

#ifndef THERMAL_LINKAGE_STATE_STORE_H
#define THERMAL_LINKAGE_STATE_STORE_H

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "linkage_types.h"
#include "power_mode_info.h"

namespace OHOS {
namespace PowerMgr {
// Where the currently effective level came from. Needed by the wakeup fallback decision table
// (design doc 4.10.3) and by dump, so a degraded level is never mistaken for a measured one.
enum class LinkageLevelSource : uint32_t {
    UNKNOWN = 0,
    MEASURED,
    SNAPSHOT_FLOOR,
    SNAPSHOT_ESCALATED,
    CONSERVATIVE
};
const char* LinkageLevelSourceName(LinkageLevelSource source);

// Process wide read only linkage state (AR-07). Consumers get a copy, never a reference into the
// store, so no caller can mutate the authoritative state or observe a half updated record.
//
// AR-21: valid=false must NEVER be interpreted as "not hot". The default level is HOT(3).
struct ThermalLinkageState {
    bool valid {false};
    bool linkageEnabled {false};
    uint32_t level {LINKAGE_LEVEL_HOT};
    LinkageLevelSource levelSource {LinkageLevelSource::CONSERVATIVE};
    int32_t powerMode {static_cast<int32_t>(PowerMode::NORMAL_MODE)};
    bool charging {false};
    bool takeoverActive {false};
    bool screenOff {false};
    // Monotonic timestamp of the last update, for freshness checks inside this boot.
    int64_t updatedMs {0};
    // Wall clock timestamp, ONLY used for the 24h snapshot expiry across reboots. Leases and
    // heartbeats must never use this clock.
    int64_t snapshotWallMs {0};
    std::vector<uint32_t> clusterLevels;
    std::vector<std::pair<std::string, int32_t>> sensorTemps;
};

enum class LinkageSnapshotStatus : uint32_t {
    // NEVER: no load has been attempted since start. MISSING means a load was attempted and the
    // file was absent, which is a different and worse fact. Reset() used to report MISSING, so a
    // freshly started service looked like a repeated failure in the dump.
    NEVER = 0,
    OK,
    MISSING,
    CORRUPT,
    EXPIRED,
    TOO_LARGE,
    WRITE_FAILED
};
const char* LinkageSnapshotStatusName(LinkageSnapshotStatus status);

// Read only view plus durable snapshot (AR-07 / AR-08 / AR-11).
//
// Snapshot rules: one file only, at most LINKAGE_SNAPSHOT_MAX_SIZE bytes, written through
// FileOperation::WriteFileAtomic (temp file + fsync + rename + dir fsync). A snapshot older than
// 24h is never used for recovery. A failed save must not block suspend, the caller records the
// failure and continues.
//
// Dump split: this class renders -lp / -ls / -lt. The -lk (claims) and -lf (fan) views are rendered
// by LinkageManager, which owns the ClaimRegistry and the fan configuration. All five options are
// handled BEFORE the sim_tz gated DumpPolicy branch, so they work on user builds without sim_tz.
class LinkageStateStore {
public:
    static LinkageStateStore& GetInstance();

    void SetSnapshotPath(const std::string& path);
    std::string GetSnapshotPath() const;

    ThermalLinkageState GetState() const;
    void SetLinkageEnabled(bool enabled);
    void UpdateLevel(uint32_t level, LinkageLevelSource source);
    void UpdatePowerMode(int32_t mode);
    void UpdateChargeState(bool charging);
    void UpdateTakeover(bool active);
    void UpdateScreenState(bool screenOff);
    void UpdateThermalDetail(const std::vector<uint32_t>& clusterLevels,
        const std::vector<std::pair<std::string, int32_t>>& sensorTemps);
    void Invalidate();

    // Serialize and atomically persist the current state. Returns ERR_OK or an error code; the
    // caller must treat a failure as non fatal for suspend (AR-11).
    int32_t SaveSnapshot();

    // Load and validate the snapshot. out is only filled when the status is OK.
    LinkageSnapshotStatus LoadSnapshot(ThermalLinkageState& out);

    void DumpOverview(std::string& result) const;
    void DumpState(std::string& result) const;
    void DumpThermal(std::string& result) const;
    void Reset();

private:
    LinkageStateStore() = default;
    std::string SerializeLocked() const;
    bool Parse(const std::string& text, ThermalLinkageState& out) const;
    // Parse split: one line dispatcher plus the two structured keys and the scalar table.
    bool ParseLine(ThermalLinkageState& parsed, const std::string& line, bool& hasLevel,
        bool& hasWall) const;
    bool ParseSensorLine(ThermalLinkageState& parsed, const std::string& value) const;
    bool ParseClustersLine(ThermalLinkageState& parsed, const std::string& value) const;
    bool ApplyScalar(ThermalLinkageState& parsed, const std::string& key, int64_t number,
        bool& hasLevel, bool& hasWall) const;

    static constexpr size_t MAX_SNAPSHOT_SENSORS = 16;
    static constexpr size_t MAX_SNAPSHOT_CLUSTERS = 8;
    static constexpr const char* SNAPSHOT_MAGIC = "linkage_snapshot_v1";
    static constexpr const char* DEFAULT_SNAPSHOT_PATH = "/data/service/el0/thermal/linkage_snapshot";

    mutable std::mutex mutex_;
    ThermalLinkageState state_;
    std::string snapshotPath_ {DEFAULT_SNAPSHOT_PATH};
    LinkageSnapshotStatus lastSaveStatus_ {LinkageSnapshotStatus::MISSING};
    LinkageSnapshotStatus lastLoadStatus_ {LinkageSnapshotStatus::NEVER};
    int64_t saveCount_ = 0;
    int64_t saveFailCount_ = 0;
    int64_t lastSaveCostMs_ = 0;
    int64_t maxSaveCostMs_ = 0;
    int64_t oversizeRejectCount_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_STATE_STORE_H
