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

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "file_operation.h"
#include "linkage_state_store.h"
#include "linkage_types.h"
#include "power_mode_info.h"
#include "thermal_mgr_errors.h"

using namespace testing::ext;

namespace OHOS {
namespace PowerMgr {
namespace {
const std::string TEST_DIR = "/data/thermaltest/";

std::string TestPath(const std::string& name)
{
    return TEST_DIR + name;
}

void RemoveFileAndTmp(const std::string& path)
{
    (void)std::remove(path.c_str());
    (void)std::remove((path + ".tmp").c_str());
}

int64_t WallClockMs()
{
    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec) / 1000000;
}

void WriteRawFile(const std::string& path, const std::string& content)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
}

std::string DumpState()
{
    std::string result;
    LinkageStateStore::GetInstance().DumpState(result);
    return result;
}
} // namespace

class LinkageStoreTest : public testing::Test {
public:
    void SetUp() override
    {
        (void)FileOperation::CreateNodeDir(TEST_DIR);
        LinkageStateStore::GetInstance().Reset();
    }

    void TearDown() override
    {
        LinkageStateStore::GetInstance().Reset();
    }
};

/*
 * @tc.name: Store_UpdateNormalizes_001
 * @tc.desc: AR-03/AR-21 - illegal levels and power modes are normalized at the store boundary, never
 *           stored raw and never turned into "not hot"; detail lists are bounded.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_UpdateNormalizes_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.UpdateLevel(99, LinkageLevelSource::MEASURED);
    ThermalLinkageState state = store.GetState();
    EXPECT_TRUE(state.valid);
    EXPECT_EQ(state.level, LINKAGE_LEVEL_HOT);
    EXPECT_EQ(state.levelSource, LinkageLevelSource::MEASURED);
    EXPECT_GT(state.updatedMs, 0);

    store.UpdatePowerMode(999);
    EXPECT_EQ(store.GetState().powerMode, static_cast<int32_t>(PowerMode::NORMAL_MODE));
    store.UpdateChargeState(true);
    store.UpdateScreenState(true);
    store.UpdateTakeover(true);
    EXPECT_TRUE(store.GetState().charging);
    EXPECT_TRUE(store.GetState().screenOff);
    EXPECT_TRUE(store.GetState().takeoverActive);

    std::vector<uint32_t> clusters(20, 1);
    std::vector<std::pair<std::string, int32_t>> sensors;
    for (int32_t i = 0; i < 30; ++i) {
        sensors.emplace_back("sensor" + std::to_string(i), 40000 + i);
    }
    store.UpdateThermalDetail(clusters, sensors);
    state = store.GetState();
    EXPECT_EQ(state.clusterLevels.size(), 8u);
    EXPECT_EQ(state.sensorTemps.size(), 16u);

    store.Invalidate();
    state = store.GetState();
    EXPECT_FALSE(state.valid);
    EXPECT_EQ(state.level, LINKAGE_LEVEL_HOT);
    EXPECT_EQ(state.levelSource, LinkageLevelSource::CONSERVATIVE);
}

/*
 * @tc.name: Store_SaveLoadRoundTrip_001
 * @tc.desc: AR-08 - the atomically persisted snapshot round-trips every field and refreshes the
 *           monotonic timestamp to this boot.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_SaveLoadRoundTrip_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = TestPath("store_roundtrip_001.snap");
    RemoveFileAndTmp(path);
    store.SetSnapshotPath(path);
    store.SetLinkageEnabled(true);
    store.UpdateLevel(4, LinkageLevelSource::MEASURED);
    store.UpdatePowerMode(static_cast<int32_t>(PowerMode::POWER_SAVE_MODE));
    store.UpdateChargeState(true);
    store.UpdateScreenState(true);
    store.UpdateTakeover(true);
    std::vector<uint32_t> clusters = {1, 2, 3};
    std::vector<std::pair<std::string, int32_t>> sensors = {{"soc", 42000}, {"shell", 38000}};
    store.UpdateThermalDetail(clusters, sensors);

    EXPECT_EQ(store.SaveSnapshot(), ERR_OK);
    EXPECT_EQ(access(path.c_str(), F_OK), 0);

    ThermalLinkageState loaded;
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::OK);
    EXPECT_TRUE(loaded.valid);
    EXPECT_TRUE(loaded.linkageEnabled);
    EXPECT_EQ(loaded.level, 4u);
    EXPECT_EQ(loaded.levelSource, LinkageLevelSource::MEASURED);
    EXPECT_EQ(loaded.powerMode, static_cast<int32_t>(PowerMode::POWER_SAVE_MODE));
    EXPECT_TRUE(loaded.charging);
    EXPECT_TRUE(loaded.screenOff);
    EXPECT_TRUE(loaded.takeoverActive);
    ASSERT_EQ(loaded.clusterLevels.size(), 3u);
    EXPECT_EQ(loaded.clusterLevels[0], 1u);
    EXPECT_EQ(loaded.clusterLevels[1], 2u);
    EXPECT_EQ(loaded.clusterLevels[2], 3u);
    ASSERT_EQ(loaded.sensorTemps.size(), 2u);
    EXPECT_EQ(loaded.sensorTemps[0].first, "soc");
    EXPECT_EQ(loaded.sensorTemps[0].second, 42000);
    EXPECT_EQ(loaded.sensorTemps[1].first, "shell");
    EXPECT_EQ(loaded.sensorTemps[1].second, 38000);
    EXPECT_GT(loaded.snapshotWallMs, 0);
    EXPECT_GT(loaded.updatedMs, 0);

    const std::string dump = DumpState();
    EXPECT_NE(dump.find("lastSave=ok"), std::string::npos);
    EXPECT_NE(dump.find("lastLoad=ok"), std::string::npos);
    EXPECT_NE(dump.find("saves=1"), std::string::npos);
    EXPECT_NE(dump.find("oversizeRejects=0"), std::string::npos);
    RemoveFileAndTmp(path);
}

/*
 * @tc.name: Store_LoadMissing_001
 * @tc.desc: A missing file reports MISSING and leaves the caller's output untouched; a fresh
 *           Reset reports NEVER, not MISSING.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_LoadMissing_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.Reset();
    EXPECT_NE(DumpState().find("lastLoad=never"), std::string::npos);
    const std::string path = TestPath("store_missing_001.snap");
    RemoveFileAndTmp(path);
    store.SetSnapshotPath(path);

    ThermalLinkageState loaded;
    loaded.level = 6;
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::MISSING);
    EXPECT_EQ(loaded.level, 6u);
    EXPECT_NE(DumpState().find("lastLoad=missing"), std::string::npos);
}

/*
 * @tc.name: Store_LoadCorrupt_001
 * @tc.desc: Garbage or a snapshot missing its mandatory level line is rejected as CORRUPT instead
 *           of being trusted; the caller degrades to the conservative level.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_LoadCorrupt_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = TestPath("store_corrupt_001.snap");
    RemoveFileAndTmp(path);
    store.SetSnapshotPath(path);

    WriteRawFile(path, "not a snapshot at all\n");
    ThermalLinkageState loaded;
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::CORRUPT);
    EXPECT_NE(DumpState().find("lastLoad=corrupt"), std::string::npos);

    WriteRawFile(path, "linkage_snapshot_v1\nwallMs=123\n");
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::CORRUPT);

    WriteRawFile(path, "linkage_snapshot_v1\nwallMs=123\nlevel=99\n");
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::CORRUPT);
    RemoveFileAndTmp(path);
}

/*
 * @tc.name: Store_LoadExpired_001
 * @tc.desc: A snapshot older than 24h, or with a future wall clock (time was reset), is EXPIRED and
 *           never used for recovery.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_LoadExpired_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = TestPath("store_expired_001.snap");
    RemoveFileAndTmp(path);
    store.SetSnapshotPath(path);

    WriteRawFile(path, "linkage_snapshot_v1\nwallMs=1\nlevel=2\nlevelSource=1\n");
    ThermalLinkageState loaded;
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::EXPIRED);
    EXPECT_NE(DumpState().find("lastLoad=expired"), std::string::npos);

    const std::string future =
        "linkage_snapshot_v1\nwallMs=" + std::to_string(WallClockMs() + 3600000) + "\nlevel=2\n";
    WriteRawFile(path, future);
    EXPECT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::EXPIRED);
    RemoveFileAndTmp(path);
}

/*
 * @tc.name: Store_SaveTooLarge_001
 * @tc.desc: AR-08 - a serialized snapshot above 4096 bytes is rejected as TOO_LARGE and never
 *           touches the file.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_SaveTooLarge_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = TestPath("store_too_large_001.snap");
    RemoveFileAndTmp(path);
    store.SetSnapshotPath(path);
    std::vector<std::pair<std::string, int32_t>> sensors;
    const std::string longName(300, 's');
    for (int32_t i = 0; i < 16; ++i) {
        sensors.emplace_back(longName + std::to_string(i), 40000 + i);
    }
    store.UpdateThermalDetail({}, sensors);

    EXPECT_NE(store.SaveSnapshot(), ERR_OK);
    const std::string dump = DumpState();
    EXPECT_NE(dump.find("lastSave=tooLarge"), std::string::npos);
    EXPECT_NE(dump.find("oversizeRejects=1"), std::string::npos);
    EXPECT_NE(access(path.c_str(), F_OK), 0);
}

/*
 * @tc.name: Store_SaveWriteFail_001
 * @tc.desc: AR-11 - an unwritable snapshot path reports WRITE_FAILED without crashing or blocking
 *           the caller.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_SaveWriteFail_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string blocker = TestPath("store_write_fail_blocker_001");
    RemoveFileAndTmp(blocker);
    WriteRawFile(blocker, "not a directory");
    store.SetSnapshotPath(blocker + "/snapshot");

    EXPECT_NE(store.SaveSnapshot(), ERR_OK);
    const std::string dump = DumpState();
    EXPECT_NE(dump.find("lastSave=writeFailed"), std::string::npos);
    EXPECT_NE(dump.find("saveFails=1"), std::string::npos);
    RemoveFileAndTmp(blocker);
}

/*
 * @tc.name: Store_DumpViews_001
 * @tc.desc: The three store dump views (-lp / -ls / -lt) expose the fields operators rely on.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_DumpViews_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.SetLinkageEnabled(true);
    store.UpdateLevel(3, LinkageLevelSource::MEASURED);
    store.UpdateThermalDetail({1, 2}, {{"soc", 42000}});

    std::string overview;
    store.DumpOverview(overview);
    EXPECT_NE(overview.find("LinkageOverview(-lp):"), std::string::npos);
    EXPECT_NE(overview.find("levelSource=measured"), std::string::npos);

    std::string state;
    store.DumpState(state);
    EXPECT_NE(state.find("LinkageState(-ls):"), std::string::npos);
    EXPECT_NE(state.find("snapshotPath="), std::string::npos);
    EXPECT_NE(state.find("atomicWrite="), std::string::npos);

    std::string thermal;
    store.DumpThermal(thermal);
    EXPECT_NE(thermal.find("LinkageThermal(-lt):"), std::string::npos);
    EXPECT_NE(thermal.find("clusters=1,2"), std::string::npos);
    EXPECT_NE(thermal.find("sensor=soc temp=42000"), std::string::npos);
}

/*
 * @tc.name: Store_Reset_001
 * @tc.desc: Reset clears state and counters and reports lastLoad=never (not missing).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, Store_Reset_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = TestPath("store_reset_001.snap");
    RemoveFileAndTmp(path);
    store.SetSnapshotPath(path);
    store.UpdateLevel(4, LinkageLevelSource::MEASURED);
    ASSERT_EQ(store.SaveSnapshot(), ERR_OK);
    ThermalLinkageState loaded;
    ASSERT_EQ(store.LoadSnapshot(loaded), LinkageSnapshotStatus::OK);

    store.Reset();
    const ThermalLinkageState state = store.GetState();
    EXPECT_FALSE(state.valid);
    EXPECT_EQ(state.level, LINKAGE_LEVEL_HOT);
    const std::string dump = DumpState();
    EXPECT_NE(dump.find("saves=0"), std::string::npos);
    EXPECT_NE(dump.find("lastSave=missing"), std::string::npos);
    EXPECT_NE(dump.find("lastLoad=never"), std::string::npos);
    RemoveFileAndTmp(path);
}

/*
 * @tc.name: FileOpAtomic_SuccessAndOverwrite_001
 * @tc.desc: AR-08/AR-43 - WriteFileAtomic writes through a temp file + rename, leaves no temp file
 *           behind, exposes a success counter and overwrites existing content atomically.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, FileOpAtomic_SuccessAndOverwrite_001, TestSize.Level1)
{
    const std::string path = TestPath("atomic_success_001.txt");
    RemoveFileAndTmp(path);
    const int32_t before = FileOperation::GetAtomicSuccessCount();

    EXPECT_EQ(FileOperation::WriteFileAtomic(path, "hello", 64), ERR_OK);
    EXPECT_EQ(FileOperation::GetAtomicSuccessCount(), before + 1);
    EXPECT_NE(access((path + ".tmp").c_str(), F_OK), 0);
    char buf[64] = {0};
    EXPECT_EQ(FileOperation::ReadFile(path.c_str(), buf, sizeof(buf)), ERR_OK);
    EXPECT_STREQ(buf, "hello");

    EXPECT_EQ(FileOperation::WriteFileAtomic(path, "world!!", 64), ERR_OK);
    EXPECT_EQ(FileOperation::GetAtomicSuccessCount(), before + 2);
    (void)memset(buf, 0, sizeof(buf));
    EXPECT_EQ(FileOperation::ReadFile(path.c_str(), buf, sizeof(buf)), ERR_OK);
    EXPECT_STREQ(buf, "world!!");
    EXPECT_NE(access((path + ".tmp").c_str(), F_OK), 0);
    RemoveFileAndTmp(path);
}

/*
 * @tc.name: FileOpAtomic_RejectsBadInput_001
 * @tc.desc: Empty path and oversize payload are rejected before any file is created; an empty
 *           payload with a zero limit is still a valid boundary write.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, FileOpAtomic_RejectsBadInput_001, TestSize.Level1)
{
    EXPECT_NE(FileOperation::WriteFileAtomic("", "x", 8), ERR_OK);

    const std::string path = TestPath("atomic_oversize_001.txt");
    RemoveFileAndTmp(path);
    EXPECT_NE(FileOperation::WriteFileAtomic(path, std::string(9, 'a'), 8), ERR_OK);
    EXPECT_NE(access(path.c_str(), F_OK), 0);

    const std::string emptyPath = TestPath("atomic_empty_001.txt");
    RemoveFileAndTmp(emptyPath);
    EXPECT_EQ(FileOperation::WriteFileAtomic(emptyPath, "", 0), ERR_OK);
    EXPECT_EQ(access(emptyPath.c_str(), F_OK), 0);
    char buf[8] = {0};
    EXPECT_EQ(FileOperation::ReadFile(emptyPath.c_str(), buf, sizeof(buf)), ERR_OK);
    EXPECT_STREQ(buf, "");
    RemoveFileAndTmp(emptyPath);
}

/*
 * @tc.name: FileOpAtomic_TmpOpenFail_001
 * @tc.desc: When the temp file cannot be created the write fails without touching the target path.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, FileOpAtomic_TmpOpenFail_001, TestSize.Level1)
{
    const std::string blocker = TestPath("atomic_blocker_001");
    RemoveFileAndTmp(blocker);
    WriteRawFile(blocker, "file");
    EXPECT_NE(FileOperation::WriteFileAtomic(blocker + "/snap", "data", 64), ERR_OK);
    RemoveFileAndTmp(blocker);
}

/*
 * @tc.name: FileOpAtomic_RenameFailCleansTmp_001
 * @tc.desc: A rename failure that is not a policy denial (target is a directory) fails the write,
 *           counts the rename failure and removes the temp file instead of leaving garbage behind.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageStoreTest, FileOpAtomic_RenameFailCleansTmp_001, TestSize.Level1)
{
    if (FileOperation::IsAtomicRenameUnsupported()) {
        return;
    }
    const std::string dirPath = TestPath("atomic_rename_target_dir_001");
    (void)rmdir(dirPath.c_str());
    ASSERT_EQ(mkdir(dirPath.c_str(), 0700), 0);
    const int32_t beforeFail = FileOperation::GetAtomicRenameFailCount();

    EXPECT_NE(FileOperation::WriteFileAtomic(dirPath, "data", 64), ERR_OK);
    EXPECT_EQ(FileOperation::GetAtomicRenameFailCount(), beforeFail + 1);
    EXPECT_FALSE(FileOperation::IsAtomicRenameUnsupported());
    EXPECT_NE(access((dirPath + ".tmp").c_str(), F_OK), 0);
    (void)rmdir(dirPath.c_str());
}
} // namespace PowerMgr
} // namespace OHOS
