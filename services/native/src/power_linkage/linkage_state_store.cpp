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

#include "linkage_state_store.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "file_operation.h"
#include "linkage_validator.h"
#include "thermal_log.h"
#include "thermal_mgr_errors.h"

namespace OHOS {
namespace PowerMgr {
namespace {
// Wall clock is used ONLY for snapshot age across reboots. The monotonic clock restarts at boot,
// so it cannot express "older than 24 hours" for a file written by a previous boot.
int64_t WallClockMs()
{
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec) / 1000000;
}

bool ParseInt64(const std::string& text, int64_t& out)
{
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != '\0') {
        return false;
    }
    out = static_cast<int64_t>(value);
    return true;
}

std::string ParentDir(const std::string& path)
{
    const size_t pos = path.find_last_of('/');
    if (pos == std::string::npos) {
        return ".";
    }
    if (pos == 0) {
        return "/";
    }
    return path.substr(0, pos);
}
} // namespace

const char* LinkageLevelSourceName(LinkageLevelSource source)
{
    switch (source) {
        case LinkageLevelSource::MEASURED:
            return "measured";
        case LinkageLevelSource::SNAPSHOT_FLOOR:
            return "snapshotFloor";
        case LinkageLevelSource::SNAPSHOT_ESCALATED:
            return "snapshotEscalated";
        case LinkageLevelSource::CONSERVATIVE:
            return "conservative";
        default:
            return "unknown";
    }
}

const char* LinkageSnapshotStatusName(LinkageSnapshotStatus status)
{
    switch (status) {
        case LinkageSnapshotStatus::NEVER:
            return "never";
        case LinkageSnapshotStatus::OK:
            return "ok";
        case LinkageSnapshotStatus::MISSING:
            return "missing";
        case LinkageSnapshotStatus::CORRUPT:
            return "corrupt";
        case LinkageSnapshotStatus::EXPIRED:
            return "expired";
        case LinkageSnapshotStatus::TOO_LARGE:
            return "tooLarge";
        case LinkageSnapshotStatus::WRITE_FAILED:
            return "writeFailed";
        default:
            return "unknown";
    }
}

LinkageStateStore& LinkageStateStore::GetInstance()
{
    static LinkageStateStore instance;
    return instance;
}

void LinkageStateStore::SetSnapshotPath(const std::string& path)
{
    if (path.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    snapshotPath_ = path;
    // Create the directory once here, not inside SaveSnapshot: the synchronous sleep path has a
    // 25ms budget and must not pay for directory creation.
    const std::string dir = ParentDir(path);
    if (FileOperation::CreateNodeDir(dir) != ERR_OK) {
        THERMAL_HILOGW(COMP_SVC, "linkage: snapshot dir unavailable, dir=%{public}s", dir.c_str());
    }
}

std::string LinkageStateStore::GetSnapshotPath() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshotPath_;
}

ThermalLinkageState LinkageStateStore::GetState() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

void LinkageStateStore::SetLinkageEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.linkageEnabled = enabled;
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::UpdateLevel(uint32_t level, LinkageLevelSource source)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // Defensive clamp: an illegal level degrades to HOT, never to "not hot" (AR-03 / AR-21).
    state_.level = LinkageValidator::NormalizeLevel(static_cast<int32_t>(level));
    state_.levelSource = source;
    state_.valid = true;
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::UpdatePowerMode(int32_t mode)
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.powerMode = LinkageValidator::NormalizePowerMode(mode);
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::UpdateChargeState(bool charging)
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.charging = charging;
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::UpdateTakeover(bool active)
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.takeoverActive = active;
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::UpdateScreenState(bool screenOff)
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.screenOff = screenOff;
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::UpdateThermalDetail(const std::vector<uint32_t>& clusterLevels,
    const std::vector<std::pair<std::string, int32_t>>& sensorTemps)
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.clusterLevels.assign(clusterLevels.begin(),
        clusterLevels.begin() + std::min(clusterLevels.size(), MAX_SNAPSHOT_CLUSTERS));
    state_.sensorTemps.assign(sensorTemps.begin(),
        sensorTemps.begin() + std::min(sensorTemps.size(), MAX_SNAPSHOT_SENSORS));
    state_.updatedMs = LinkageNowMs();
}

void LinkageStateStore::Invalidate()
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_.valid = false;
    state_.level = LINKAGE_LEVEL_HOT;
    state_.levelSource = LinkageLevelSource::CONSERVATIVE;
    state_.updatedMs = LinkageNowMs();
}

std::string LinkageStateStore::SerializeLocked() const
{
    std::string text;
    text.reserve(512);
    text.append(SNAPSHOT_MAGIC).append("\n");
    text.append("wallMs=").append(std::to_string(state_.snapshotWallMs)).append("\n");
    text.append("level=").append(std::to_string(state_.level)).append("\n");
    text.append("levelSource=").append(std::to_string(static_cast<uint32_t>(state_.levelSource))).append("\n");
    text.append("powerMode=").append(std::to_string(state_.powerMode)).append("\n");
    text.append("charging=").append(state_.charging ? "1" : "0").append("\n");
    text.append("takeover=").append(state_.takeoverActive ? "1" : "0").append("\n");
    text.append("screenOff=").append(state_.screenOff ? "1" : "0").append("\n");
    text.append("clusters=");
    for (size_t i = 0; i < state_.clusterLevels.size(); ++i) {
        if (i > 0) {
            text.append(",");
        }
        text.append(std::to_string(state_.clusterLevels[i]));
    }
    text.append("\n");
    for (const auto& sensor : state_.sensorTemps) {
        // A sensor name must not contain the separators, otherwise the snapshot cannot be parsed
        // back unambiguously. Skip such names instead of writing a corrupt file.
        if (sensor.first.find(':') != std::string::npos || sensor.first.find('=') != std::string::npos ||
            sensor.first.find('\n') != std::string::npos) {
            continue;
        }
        text.append("sensor=").append(sensor.first).append(":").append(std::to_string(sensor.second)).append("\n");
    }
    return text;
}

int32_t LinkageStateStore::SaveSnapshot()
{
    const int64_t startMs = LinkageNowMs();
    std::string text;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.snapshotWallMs = WallClockMs();
        text = SerializeLocked();
        path = snapshotPath_;
    }

    if (text.size() > LINKAGE_SNAPSHOT_MAX_SIZE) {
        std::lock_guard<std::mutex> lock(mutex_);
        oversizeRejectCount_++;
        saveFailCount_++;
        lastSaveStatus_ = LinkageSnapshotStatus::TOO_LARGE;
        THERMAL_HILOGE(COMP_SVC, "linkage: snapshot rejected, size=%{public}zu limit=%{public}zu",
            text.size(), LINKAGE_SNAPSHOT_MAX_SIZE);
        return ERR_INVALID_VALUE;
    }

    // Atomic write: temp file + fsync + rename + dir fsync (AR-08 / AR-43).
    const int32_t ret = FileOperation::WriteFileAtomic(path, text, LINKAGE_SNAPSHOT_MAX_SIZE);
    const int64_t costMs = LinkageNowMs() - startMs;
    std::lock_guard<std::mutex> lock(mutex_);
    saveCount_++;
    lastSaveCostMs_ = costMs;
    maxSaveCostMs_ = std::max(maxSaveCostMs_, costMs);
    if (ret != ERR_OK) {
        saveFailCount_++;
        lastSaveStatus_ = LinkageSnapshotStatus::WRITE_FAILED;
        // Non fatal: the caller must continue suspend (AR-11).
        THERMAL_HILOGE(COMP_SVC, "linkage: snapshot save failed ret=%{public}d cost=%{public}lld ms",
            ret, static_cast<long long>(costMs));
        return ret;
    }
    lastSaveStatus_ = LinkageSnapshotStatus::OK;
    if (costMs > LINKAGE_SNAPSHOT_BUDGET_MS) {
        THERMAL_HILOGW(COMP_SVC, "linkage: snapshot save over budget, cost=%{public}lld ms",
            static_cast<long long>(costMs));
    }
    return ERR_OK;
}

bool LinkageStateStore::Parse(const std::string& text, ThermalLinkageState& out) const
{
    const size_t firstLineEnd = text.find('\n');
    if (firstLineEnd == std::string::npos || text.substr(0, firstLineEnd) != SNAPSHOT_MAGIC) {
        return false;
    }

    ThermalLinkageState parsed;
    bool hasLevel = false;
    bool hasWall = false;
    size_t pos = firstLineEnd + 1;
    while (pos < text.size()) {
        size_t lineEnd = text.find('\n', pos);
        if (lineEnd == std::string::npos) {
            lineEnd = text.size();
        }
        const std::string line = text.substr(pos, lineEnd - pos);
        pos = lineEnd + 1;
        if (!ParseLine(parsed, line, hasLevel, hasWall)) {
            return false;
        }
    }
    if (!hasLevel || !hasWall) {
        return false;
    }
    parsed.valid = true;
    out = std::move(parsed);
    return true;
}

bool LinkageStateStore::ParseLine(ThermalLinkageState& parsed, const std::string& line, bool& hasLevel,
    bool& hasWall) const
{
    const size_t eq = line.find('=');
    if (eq == std::string::npos || eq == 0) {
        return true;
    }
    const std::string key = line.substr(0, eq);
    const std::string value = line.substr(eq + 1);
    if (key == "sensor") {
        return ParseSensorLine(parsed, value);
    }
    if (key == "clusters") {
        return ParseClustersLine(parsed, value);
    }
    int64_t number = 0;
    if (!ParseInt64(value, number)) {
        return false;
    }
    return ApplyScalar(parsed, key, number, hasLevel, hasWall);
}

bool LinkageStateStore::ParseSensorLine(ThermalLinkageState& parsed, const std::string& value) const
{
    const size_t colon = value.find(':');
    if (colon == std::string::npos || colon == 0) {
        return false;
    }
    int64_t temp = 0;
    if (!ParseInt64(value.substr(colon + 1), temp)) {
        return false;
    }
    if (parsed.sensorTemps.size() < MAX_SNAPSHOT_SENSORS) {
        parsed.sensorTemps.emplace_back(value.substr(0, colon), static_cast<int32_t>(temp));
    }
    return true;
}

bool LinkageStateStore::ParseClustersLine(ThermalLinkageState& parsed, const std::string& value) const
{
    size_t start = 0;
    while (start <= value.size() && parsed.clusterLevels.size() < MAX_SNAPSHOT_CLUSTERS) {
        const size_t comma = value.find(',', start);
        const std::string item = value.substr(start, comma == std::string::npos ? std::string::npos
                                                                               : comma - start);
        if (!item.empty()) {
            int64_t number = 0;
            if (!ParseInt64(item, number) || number < 0 || number > LINKAGE_LEVEL_MAX) {
                return false;
            }
            parsed.clusterLevels.push_back(static_cast<uint32_t>(number));
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return true;
}

bool LinkageStateStore::ApplyScalar(ThermalLinkageState& parsed, const std::string& key, int64_t number,
    bool& hasLevel, bool& hasWall) const
{
    if (key == "wallMs") {
        parsed.snapshotWallMs = number;
        hasWall = true;
    } else if (key == "level") {
        if (number < 0 || number > LINKAGE_LEVEL_MAX) {
            return false;
        }
        parsed.level = static_cast<uint32_t>(number);
        hasLevel = true;
    } else if (key == "levelSource") {
        if (number < 0 || number > static_cast<int64_t>(LinkageLevelSource::CONSERVATIVE)) {
            return false;
        }
        parsed.levelSource = static_cast<LinkageLevelSource>(number);
    } else if (key == "powerMode") {
        parsed.powerMode = LinkageValidator::NormalizePowerMode(static_cast<int32_t>(number));
    } else if (key == "charging") {
        parsed.charging = (number != 0);
    } else if (key == "takeover") {
        parsed.takeoverActive = (number != 0);
    } else if (key == "screenOff") {
        parsed.screenOff = (number != 0);
    }
    // Unknown keys are ignored so a newer snapshot stays readable by an older build.
    return true;
}

LinkageSnapshotStatus LinkageStateStore::LoadSnapshot(ThermalLinkageState& out)
{
    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        path = snapshotPath_;
    }

    // ReadFile terminates buf[size-1], not the end of the data it read, so the buffer must be
    // zeroed first or a short file would expose uninitialized bytes to the parser.
    char buf[LINKAGE_SNAPSHOT_MAX_SIZE + 1];
    (void)memset(buf, 0, sizeof(buf));
    const int32_t ret = FileOperation::ReadFile(path.c_str(), buf, sizeof(buf));
    if (ret != ERR_OK) {
        std::lock_guard<std::mutex> lock(mutex_);
        lastLoadStatus_ = LinkageSnapshotStatus::MISSING;
        return LinkageSnapshotStatus::MISSING;
    }

    ThermalLinkageState parsed;
    if (!Parse(std::string(buf), parsed)) {
        std::lock_guard<std::mutex> lock(mutex_);
        lastLoadStatus_ = LinkageSnapshotStatus::CORRUPT;
        THERMAL_HILOGE(COMP_SVC, "linkage: snapshot corrupt, degrade instead of trusting it");
        return LinkageSnapshotStatus::CORRUPT;
    }

    const int64_t nowWall = WallClockMs();
    if (nowWall <= 0 || parsed.snapshotWallMs <= 0 || parsed.snapshotWallMs > nowWall ||
        (nowWall - parsed.snapshotWallMs) > LINKAGE_SNAPSHOT_MAX_AGE_MS) {
        std::lock_guard<std::mutex> lock(mutex_);
        lastLoadStatus_ = LinkageSnapshotStatus::EXPIRED;
        THERMAL_HILOGW(COMP_SVC, "linkage: snapshot expired or clock skewed, not used for recovery");
        return LinkageSnapshotStatus::EXPIRED;
    }

    // The monotonic timestamp of a previous boot is meaningless now.
    parsed.updatedMs = LinkageNowMs();
    out = std::move(parsed);
    std::lock_guard<std::mutex> lock(mutex_);
    lastLoadStatus_ = LinkageSnapshotStatus::OK;
    return LinkageSnapshotStatus::OK;
}

void LinkageStateStore::DumpOverview(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("LinkageOverview(-lp):\n");
    result.append("  enabled=").append(state_.linkageEnabled ? "1" : "0");
    result.append(" valid=").append(state_.valid ? "1" : "0");
    result.append(" level=").append(std::to_string(state_.level));
    result.append(" levelSource=").append(LinkageLevelSourceName(state_.levelSource)).append("\n");
    result.append("  powerMode=").append(std::to_string(state_.powerMode));
    result.append(" charging=").append(state_.charging ? "1" : "0");
    result.append(" screenOff=").append(state_.screenOff ? "1" : "0");
    result.append(" takeover=").append(state_.takeoverActive ? "1" : "0").append("\n");
    result.append("  syncBudgetMs=").append(std::to_string(LINKAGE_SYNC_BUDGET_MS));
    result.append(" decideBudgetUs=").append(std::to_string(LINKAGE_DECIDE_BUDGET_US));
    result.append(" ipcBudgetMs=").append(std::to_string(LINKAGE_IPC_TIMEOUT_MS));
    result.append(" chainAlarmMs=").append(std::to_string(LINKAGE_CHAIN_ALARM_MS)).append("\n");
    result.append("  note=ownership and clipped claims are in -lk, fan view in -lf\n");
}

void LinkageStateStore::DumpState(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("LinkageState(-ls):\n");
    result.append("  valid=").append(state_.valid ? "1" : "0");
    result.append(" enabled=").append(state_.linkageEnabled ? "1" : "0");
    result.append(" updatedMs=").append(std::to_string(state_.updatedMs));
    result.append(" ageMs=").append(std::to_string(LinkageNowMs() - state_.updatedMs)).append("\n");
    result.append("  powerMode=").append(std::to_string(state_.powerMode));
    result.append(" charging=").append(state_.charging ? "1" : "0");
    result.append(" screenOff=").append(state_.screenOff ? "1" : "0");
    result.append(" takeover=").append(state_.takeoverActive ? "1" : "0").append("\n");
    result.append("  snapshotPath=").append(snapshotPath_).append("\n");
    result.append("  snapshotWallMs=").append(std::to_string(state_.snapshotWallMs));
    result.append(" maxAgeMs=").append(std::to_string(LINKAGE_SNAPSHOT_MAX_AGE_MS));
    result.append(" maxSize=").append(std::to_string(LINKAGE_SNAPSHOT_MAX_SIZE)).append("\n");
    result.append("  lastSave=").append(LinkageSnapshotStatusName(lastSaveStatus_));
    result.append(" lastLoad=").append(LinkageSnapshotStatusName(lastLoadStatus_));
    result.append(" saves=").append(std::to_string(saveCount_));
    result.append(" saveFails=").append(std::to_string(saveFailCount_));
    result.append(" oversizeRejects=").append(std::to_string(oversizeRejectCount_)).append("\n");
    // A fallback write is durable but NOT atomic; printing it keeps saveFails == 0 from being
    // read as "the atomic path works".
    // Three states on purpose: "ok" must mean a rename really succeeded, not "we have not tried".
    const char* atomicMode = "untested";
    if (FileOperation::IsAtomicRenameUnsupported()) {
        atomicMode = "degraded";
    } else if (FileOperation::GetAtomicSuccessCount() > 0) {
        atomicMode = "ok";
    }
    result.append("  atomicWrite=").append(atomicMode);
    result.append(" renameFails=").append(std::to_string(FileOperation::GetAtomicRenameFailCount()));
    result.append(" directFallbacks=")
        .append(std::to_string(FileOperation::GetDirectFallbackCount())).append("\n");
    result.append("  lastSaveCostMs=").append(std::to_string(lastSaveCostMs_));
    result.append(" maxSaveCostMs=").append(std::to_string(maxSaveCostMs_));
    result.append(" budgetMs=").append(std::to_string(LINKAGE_SNAPSHOT_BUDGET_MS)).append("\n");
}

void LinkageStateStore::DumpThermal(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("LinkageThermal(-lt):\n");
    result.append("  level=").append(std::to_string(state_.level));
    result.append(" levelSource=").append(LinkageLevelSourceName(state_.levelSource));
    result.append(" valid=").append(state_.valid ? "1" : "0").append("\n");
    result.append("  clusters=");
    for (size_t i = 0; i < state_.clusterLevels.size(); ++i) {
        if (i > 0) {
            result.append(",");
        }
        result.append(std::to_string(state_.clusterLevels[i]));
    }
    result.append("\n");
    for (const auto& sensor : state_.sensorTemps) {
        result.append("  sensor=").append(sensor.first);
        result.append(" temp=").append(std::to_string(sensor.second)).append("\n");
    }
}

void LinkageStateStore::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = ThermalLinkageState();
    lastSaveStatus_ = LinkageSnapshotStatus::MISSING;
    // NEVER, not MISSING: nothing has been loaded yet, which is not the same as a failed load.
    lastLoadStatus_ = LinkageSnapshotStatus::NEVER;
    saveCount_ = 0;
    saveFailCount_ = 0;
    lastSaveCostMs_ = 0;
    maxSaveCostMs_ = 0;
    oversizeRejectCount_ = 0;
}
} // namespace PowerMgr
} // namespace OHOS
