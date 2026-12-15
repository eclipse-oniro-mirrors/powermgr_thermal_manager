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

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "linkage_types.h"
#include "linkage_validator.h"
#include "thermal_mgr_errors.h"

#ifdef THERMAL_GTEST
#define private public
#define protected public
#endif
#include "charge_arbiter.h"
#include "fan_speed_arbiter.h"
#include "linkage_claim_registry.h"
#include "linkage_config.h"
#include "linkage_event_hub.h"
#include "linkage_event_subscriber.h"
#include "linkage_state_store.h"
#include "linkage_worker.h"
#include "linkage_worker_io.h"
#include "perf_cap_arbiter.h"
#ifdef THERMAL_GTEST
#undef private
#undef protected
#endif

using namespace testing::ext;

namespace OHOS {
namespace PowerMgr {
namespace {
// Controlled behaviour of the worker's external reads. The production definitions live in
// linkage_worker_io.cpp; the unit test binary provides these instead of linking the thermal
// service, so every state machine branch can be driven deterministically.
struct IoControl {
    bool pollOk {true};
    int32_t reevaluateCount {0};
    bool clustersValid {true};
    std::vector<uint32_t> clusters {1, 2};
    uint32_t maxLevel {2};
    size_t sensorCount {1};
    std::map<std::string, int32_t> sensors {{"soc", 40000}};
    int32_t sensorCalls {0};
};
IoControl g_io;

void ResetIo()
{
    g_io = IoControl();
}

constexpr int32_t MODE_NORMAL = 600;
constexpr int32_t MODE_POWER_SAVE = 601;

LinkageConfig MakeWorkerConfig()
{
    LinkageConfig config;
    config.valid = true;
    config.enable = true;
    config.chargeProtocol = "linkage_ut";
    config.chargeCurrentByLevel[2] = 1500;
    config.chargeVoltageByLevel[2] = 4000;
    config.chargeCurrentByLevel[3] = 1000;
    config.chargeVoltageByLevel[3] = 3000;
    config.leaseMs = 60000;
    config.renewMs = 30000;
    return config;
}

LinkageConfig MakeWorkerFanConfig()
{
    LinkageConfig config = MakeWorkerConfig();
    config.fanValid = true;
    config.fanEnable = true;
    config.fanOwner = "user";
    config.fanStartDuty = 25;
    config.fanDutyByLevel[0] = 0;
    config.fanDutyByLevel[1] = 10;
    config.fanDutyByLevel[2] = 30;
    config.fanDutyByLevel[3] = 45;
    config.fanDutyByLevel[4] = 60;
    config.fanStepIntervalMs = 1000;
    return config;
}

LinkageConfig MakeWorkerPerfConfig()
{
    LinkageConfig config = MakeWorkerConfig();
    config.perfValid = true;
    config.perfResId[LinkageResource::CPU_BIG] = 100;
    config.perfFallback[LinkageResource::CPU_BIG] = 2400000;
    config.perfPolicyByMode[MODE_POWER_SAVE][LinkageResource::CPU_BIG] = 1500000;
    return config;
}

LinkageEvent MakeEvent(LinkageEventType type, LinkageSource source, int32_t value, bool flag, uint64_t seq)
{
    LinkageEvent event;
    event.type = type;
    event.source = source;
    event.intValue = value;
    event.flag = flag;
    event.seq = seq;
    event.timestampMs = LinkageNowMs();
    return event;
}

bool SubmittedChannel(const std::string& dump, const std::string& protocol, int32_t& current, int32_t& voltage)
{
    const std::string key = "    protocol=" + protocol + " current=";
    auto pos = dump.rfind(key);
    if (pos == std::string::npos) {
        return false;
    }
    pos += key.size();
    auto sp = dump.find(' ', pos);
    current = std::stoi(dump.substr(pos, sp - pos));
    const std::string vkey = "voltage=";
    auto vp = dump.find(vkey, sp);
    if (vp == std::string::npos) {
        return false;
    }
    vp += vkey.size();
    auto ve = dump.find('\n', vp);
    voltage = std::stoi(dump.substr(vp, ve - vp));
    return true;
}

class LinkageWorkerTest : public testing::Test {
public:
    LinkageWorkerTest() : subscriber_(hub_), worker_(hub_, subscriber_) {}

    void SetUp() override
    {
        ResetIo();
        LinkageStateStore::GetInstance().Reset();
        ChargeArbiter::GetInstance().Clear();
        FanSpeedArbiter::GetInstance().Reset();
        PerfCapArbiter::GetInstance().Reset();
        FanSpeedArbiter::GetInstance().SetConfig(nullptr);
        FanSpeedArbiter::GetInstance().SetWriteFn(nullptr);
        PerfCapArbiter::GetInstance().SetConfig(nullptr);
        PerfCapArbiter::GetInstance().SetWriter(nullptr);
        config_ = MakeWorkerConfig();
        worker_.SetConfig(&config_);
        worker_.mutex_.lock();
        worker_.lastTemps_.clear();
        worker_.spikePending_ = false;
        worker_.spikeRecheckAtMs_ = 0;
        worker_.spikeRiseOnlyUntilMs_ = 0;
        worker_.spikeCount_ = 0;
        worker_.wakeupPending_ = false;
        worker_.wakeupAttempts_ = 0;
        worker_.wakeupNextAttemptMs_ = 0;
        worker_.wakeupStartedMs_ = 0;
        worker_.snapshotFloorSinceMs_ = 0;
        worker_.snapshotEscalated_ = false;
        worker_.snapshotLevel_ = LINKAGE_LEVEL_HOT;
        worker_.wakeupRecomputeCount_ = 0;
        worker_.wakeupRetryCount_ = 0;
        worker_.wakeupFallbackCount_ = 0;
        worker_.lastWakeupCostMs_ = 0;
        worker_.lastFanDuty_ = -1;
        worker_.fanClaimSeq_ = 0;
        worker_.levelSeq_ = 0;
        worker_.fanFaultCount_ = 0;
        worker_.lastPolicyMode_ = -1;
        worker_.policyCapSeq_ = 0;
        worker_.handledCount_ = 0;
        worker_.droppedCount_ = 0;
        worker_.blockedCount_ = 0;
        worker_.chainAlarmCount_ = 0;
        worker_.maxChainCostMs_ = 0;
        worker_.chargeSubmitCount_ = 0;
        worker_.perfSubmitCount_ = 0;
        worker_.fanSubmitCount_ = 0;
        worker_.agingRemoved_ = 0;
        worker_.renewCount_ = 0;
        worker_.mutex_.unlock();
        worker_.registry_.Clear();
        worker_.guard_.Reset();
        worker_.validator_.Reset();
        worker_.arbiter_.Reset();
        hub_.Clear();
    }

    void TearDown() override
    {
        worker_.SetConfig(nullptr);
        FanSpeedArbiter::GetInstance().Reset();
        FanSpeedArbiter::GetInstance().SetConfig(nullptr);
        FanSpeedArbiter::GetInstance().SetWriteFn(nullptr);
        PerfCapArbiter::GetInstance().Reset();
        PerfCapArbiter::GetInstance().SetConfig(nullptr);
        PerfCapArbiter::GetInstance().SetWriter(nullptr);
        ChargeArbiter::GetInstance().Clear();
        LinkageStateStore::GetInstance().Reset();
    }

protected:
    LinkageEventHub hub_;
    LinkageConfig config_;
    LinkageEventSubscriber subscriber_;
    LinkageWorker worker_;
};
} // namespace

namespace LinkageWorkerIo {
bool PollThermalInfo()
{
    return g_io.pollOk;
}

void ReevaluatePolicy()
{
    g_io.reevaluateCount++;
}

bool ReadClusterLevels(std::vector<uint32_t>& out, uint32_t& maxLevel)
{
    out.clear();
    maxLevel = LINKAGE_LEVEL_HOT;
    if (!g_io.clustersValid) {
        return false;
    }
    out = g_io.clusters;
    maxLevel = g_io.maxLevel;
    return true;
}

size_t ReadSensorTemps(std::map<std::string, int32_t>& out)
{
    g_io.sensorCalls++;
    out.clear();
    if (g_io.sensorCount == 0) {
        return 0;
    }
    out = g_io.sensors;
    return g_io.sensorCount;
}
} // namespace LinkageWorkerIo

/*
 * @tc.name: Worker_WakeupRetriesThenFallback_001
 * @tc.desc: AR-12/AR-41 - a wakeup runs 3 measured recompute attempts 500ms apart; when all fail
 *           the worker falls back to the conservative level (no snapshot), records the fallback
 *           counter and finishes the wakeup single-flight latch.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_WakeupRetriesThenFallback_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = "/data/thermaltest/worker_missing_snapshot_001";
    (void)std::remove(path.c_str());
    store.SetSnapshotPath(path);
    subscriber_.wakeupInFlight_ = true;
    g_io.pollOk = false;

    const int64_t base = LinkageNowMs();
    {
        std::lock_guard<std::mutex> lock(worker_.mutex_);
        worker_.wakeupPending_ = true;
        worker_.wakeupAttempts_ = 0;
        worker_.wakeupStartedMs_ = base;
        worker_.wakeupNextAttemptMs_ = base;
    }

    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);
    EXPECT_EQ(worker_.wakeupAttempts_, 1);
    EXPECT_EQ(worker_.wakeupRetryCount_, 1);
    EXPECT_TRUE(worker_.wakeupPending_);
    EXPECT_GT(worker_.wakeupNextAttemptMs_, base);

    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_ - 1);
    EXPECT_EQ(worker_.wakeupAttempts_, 1);

    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);
    EXPECT_EQ(worker_.wakeupAttempts_, 2);
    EXPECT_TRUE(worker_.wakeupPending_);

    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);
    EXPECT_EQ(worker_.wakeupAttempts_, 3);
    EXPECT_FALSE(worker_.wakeupPending_);
    EXPECT_EQ(worker_.wakeupFallbackCount_, 1);
    EXPECT_EQ(worker_.wakeupRecomputeCount_, 0);
    EXPECT_EQ(worker_.snapshotFloorSinceMs_, 0);
    EXPECT_FALSE(subscriber_.wakeupInFlight_.load());

    const ThermalLinkageState state = store.GetState();
    EXPECT_EQ(state.level, LINKAGE_LEVEL_HOT);
    EXPECT_EQ(state.levelSource, LinkageLevelSource::CONSERVATIVE);

    std::string dump;
    worker_.Dump(dump);
    EXPECT_NE(dump.find("retry=2"), std::string::npos);
    EXPECT_NE(dump.find("fallback=1"), std::string::npos);
    EXPECT_NE(dump.find("wakeupPending=no"), std::string::npos);
}

/*
 * @tc.name: Worker_WakeupRecomputeSuccess_001
 * @tc.desc: A successful measured recompute commits the policy cluster level, refreshes the
 *           thermal detail, counts as a recompute and releases the wakeup latch without fallback.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_WakeupRecomputeSuccess_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    g_io.pollOk = true;
    g_io.sensors = {{"soc", 44000}, {"shell", 39000}};
    g_io.sensorCount = 2;
    g_io.clusters = {1, 3};
    g_io.maxLevel = 3;
    subscriber_.wakeupInFlight_ = true;

    const int64_t base = LinkageNowMs();
    {
        std::lock_guard<std::mutex> lock(worker_.mutex_);
        worker_.wakeupPending_ = true;
        worker_.wakeupNextAttemptMs_ = base;
        worker_.wakeupStartedMs_ = base;
    }
    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);

    EXPECT_FALSE(worker_.wakeupPending_);
    EXPECT_EQ(worker_.wakeupRecomputeCount_, 1);
    EXPECT_EQ(worker_.wakeupFallbackCount_, 0);
    EXPECT_FALSE(subscriber_.wakeupInFlight_.load());
    const ThermalLinkageState state = store.GetState();
    EXPECT_TRUE(state.valid);
    EXPECT_EQ(state.level, 3u);
    EXPECT_EQ(state.levelSource, LinkageLevelSource::MEASURED);
    ASSERT_EQ(state.clusterLevels.size(), 2u);
    EXPECT_EQ(state.clusterLevels[1], 3u);
    EXPECT_EQ(state.sensorTemps.size(), 2u);
}

/*
 * @tc.name: Worker_WakeupSnapshotFloorEscalates_001
 * @tc.desc: Table 50 - when a usable snapshot exists the failed wakeup uses it as a FLOOR; if the
 *           measured level still cannot be recovered after 10s the floor is escalated once.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_WakeupSnapshotFloorEscalates_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    const std::string path = "/data/thermaltest/worker_snapshot_floor_001";
    (void)std::remove(path.c_str());
    store.SetSnapshotPath(path);
    store.UpdateLevel(2, LinkageLevelSource::MEASURED);
    ASSERT_EQ(store.SaveSnapshot(), ERR_OK);
    store.Reset();
    store.SetSnapshotPath(path);

    g_io.pollOk = false;
    const int64_t base = LinkageNowMs();
    {
        std::lock_guard<std::mutex> lock(worker_.mutex_);
        worker_.wakeupPending_ = true;
        worker_.wakeupNextAttemptMs_ = base;
        worker_.wakeupStartedMs_ = base;
    }
    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);
    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);
    worker_.ProcessWakeupRetry(worker_.wakeupNextAttemptMs_);

    EXPECT_EQ(store.GetState().level, 2u);
    EXPECT_EQ(store.GetState().levelSource, LinkageLevelSource::SNAPSHOT_FLOOR);
    EXPECT_NE(worker_.snapshotFloorSinceMs_, 0);
    EXPECT_EQ(worker_.wakeupFallbackCount_, 1);

    // Recovery keeps failing; after 10s the floor is escalated once (2 -> 3).
    const int64_t escalateAt = worker_.snapshotFloorSinceMs_ + LINKAGE_SNAPSHOT_ESCALATE_MS + 1000;
    worker_.ProcessWakeupRetry(escalateAt);
    EXPECT_EQ(store.GetState().level, 3u);
    EXPECT_EQ(store.GetState().levelSource, LinkageLevelSource::SNAPSHOT_ESCALATED);
    EXPECT_TRUE(worker_.snapshotEscalated_);
    (void)std::remove(path.c_str());
}

/*
 * @tc.name: Worker_SpikeGuardAndCommit_001
 * @tc.desc: Design 4.10.3 - a sample >= 8C above the baseline opens a spike episode which holds
 *           thermal level commits until the recheck; a confirmed rise commits the new level and
 *           opens the rise-only window that blocks drops (a glitch does not extend the window).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_SpikeGuardAndCommit_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.UpdateLevel(2, LinkageLevelSource::MEASURED);
    const std::map<std::string, int32_t> baseline = {{"soc", 40000}};
    bool spike = false;
    EXPECT_FALSE(worker_.UpdateThermalWithSpikeGuard(baseline, 1000, spike));
    EXPECT_FALSE(spike);

    const std::map<std::string, int32_t> hot = {{"soc", 49500}};
    EXPECT_TRUE(worker_.UpdateThermalWithSpikeGuard(hot, 2000, spike));
    EXPECT_TRUE(spike);
    EXPECT_TRUE(worker_.spikePending_);
    EXPECT_EQ(worker_.spikeCount_, 1);
    EXPECT_EQ(worker_.spikeRecheckAtMs_, 2000 + LINKAGE_SPIKE_RECHECK_MS);

    // While the episode is in flight a policy level event must not bypass the recheck.
    worker_.HandleThermalLevel(MakeEvent(LinkageEventType::THERMAL_LEVEL,
        LinkageSource::THERMAL, 5, false, 1));
    EXPECT_EQ(store.GetState().level, 2u);

    // Recheck before the due time does nothing.
    worker_.ProcessSpikeRecheck(2000 + LINKAGE_SPIKE_RECHECK_MS - 1);
    EXPECT_TRUE(worker_.spikePending_);

    // Recheck at due time confirms the rise (still >= 8C above the pre-spike baseline).
    g_io.pollOk = true;
    g_io.sensors = hot;
    g_io.sensorCount = 1;
    g_io.clusters = {3};
    g_io.maxLevel = 5;
    const int64_t recheckAt = 2000 + LINKAGE_SPIKE_RECHECK_MS;
    worker_.ProcessSpikeRecheck(recheckAt);
    EXPECT_FALSE(worker_.spikePending_);
    EXPECT_NE(worker_.spikeRiseOnlyUntilMs_, 0);
    EXPECT_EQ(store.GetState().level, 5u);

    // Inside the rise-only window a drop is ignored and the previous level is kept.
    worker_.CommitLevel(1, recheckAt + 100);
    EXPECT_EQ(store.GetState().level, 5u);

    // After the window expires a real drop goes through.
    worker_.CommitLevel(1, worker_.spikeRiseOnlyUntilMs_ + 1);
    EXPECT_EQ(store.GetState().level, 1u);
}

/*
 * @tc.name: Worker_SpikeGlitchNoRiseWindow_001
 * @tc.desc: A spike that settles back before the recheck is a glitch: the episode ends, the level
 *           commits normally and the rise-only window is NOT extended (so a legitimate cool-down
 *           is not frozen for 10s).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_SpikeGlitchNoRiseWindow_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.UpdateLevel(3, LinkageLevelSource::MEASURED);
    bool spike = false;
    std::map<std::string, int32_t> baseline = {{"soc", 40000}};
    ASSERT_FALSE(worker_.UpdateThermalWithSpikeGuard(baseline, 1000, spike));
    std::map<std::string, int32_t> hot = {{"soc", 49000}};
    ASSERT_TRUE(worker_.UpdateThermalWithSpikeGuard(hot, 2000, spike));
    ASSERT_TRUE(worker_.spikePending_);

    g_io.pollOk = true;
    g_io.sensors = {{"soc", 41000}};
    g_io.sensorCount = 1;
    g_io.clusters = {1};
    g_io.maxLevel = 1;
    const int64_t recheckAt = 2000 + LINKAGE_SPIKE_RECHECK_MS;
    worker_.ProcessSpikeRecheck(recheckAt);
    EXPECT_FALSE(worker_.spikePending_);
    EXPECT_EQ(worker_.spikeRiseOnlyUntilMs_, 0);
    EXPECT_EQ(store.GetState().level, 1u);
}

/*
 * @tc.name: Worker_ChargeClaimsRefreshAndRevoke_001
 * @tc.desc: Charging events refresh the level's current/voltage claims through the arbiter; a level
 *           absent from the table and a charging-stopped event both revoke the channels so -1 is
 *           submitted to the driver.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_ChargeClaimsRefreshAndRevoke_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.UpdateLevel(2, LinkageLevelSource::MEASURED);
    ChargeArbiter& arbiter = ChargeArbiter::GetInstance();

    worker_.HandleBatteryState(MakeEvent(LinkageEventType::BATTERY_STATE, LinkageSource::BATTERY, 0, true, 1));
    worker_.ArbitrateAndSubmit();
    std::string dump;
    arbiter.Dump(dump);
    EXPECT_NE(dump.find("protocol=linkage_ut"), std::string::npos);
    EXPECT_NE(dump.find("src=THERMAL_LINKAGE current=1500"), std::string::npos);
    EXPECT_NE(dump.find("voltage=4000"), std::string::npos);
    EXPECT_TRUE(store.GetState().charging);

    // Charging stopped: both channels are revoked and -1 reaches the submitted target.
    worker_.HandleBatteryState(MakeEvent(LinkageEventType::BATTERY_STATE, LinkageSource::BATTERY, 0, false, 2));
    worker_.ArbitrateAndSubmit();
    dump.clear();
    arbiter.Dump(dump);
    int32_t current = 0;
    int32_t voltage = 0;
    ASSERT_TRUE(SubmittedChannel(dump, "linkage_ut", current, voltage));
    EXPECT_EQ(current, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_EQ(voltage, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_FALSE(store.GetState().charging);

    // A level without configured limits revokes the previous claims explicitly.
    store.UpdateLevel(2, LinkageLevelSource::MEASURED);
    worker_.HandleBatteryState(MakeEvent(LinkageEventType::BATTERY_STATE, LinkageSource::BATTERY, 0, true, 3));
    worker_.ArbitrateAndSubmit();
    worker_.CommitLevel(6, LinkageNowMs(), 4);
    worker_.ArbitrateAndSubmit();
    dump.clear();
    arbiter.Dump(dump);
    ASSERT_TRUE(SubmittedChannel(dump, "linkage_ut", current, voltage));
    EXPECT_EQ(current, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_EQ(voltage, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
}

/*
 * @tc.name: Worker_ScanAgingRevokesToDriver_001
 * @tc.desc: AR-05/AR-42 - an expired charge claim is removed by the aging scan and the matching
 *           channels are revoked so the old limit does not stay latched in the driver.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_ScanAgingRevokesToDriver_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.UpdateLevel(2, LinkageLevelSource::MEASURED);
    worker_.CommitLevel(2, LinkageNowMs(), 10);
    worker_.ArbitrateAndSubmit();
    ChargeArbiter& arbiter = ChargeArbiter::GetInstance();
    std::string dump;
    arbiter.Dump(dump);
    int32_t current = 0;
    int32_t voltage = 0;
    ASSERT_TRUE(SubmittedChannel(dump, "linkage_ut", current, voltage));
    EXPECT_EQ(current, 1500);
    EXPECT_EQ(voltage, 4000);

    // Force both linkage claims to expire without waiting for the default lease.
    const int64_t expiredAt = std::max<int64_t>(LinkageNowMs() - 1, 1);
    LinkageClaim currentClaim;
    currentClaim.resource = LinkageResource::CHARGE_CURRENT;
    currentClaim.source = LinkageSource::THERMAL_LINKAGE;
    currentClaim.priority = LinkagePriority::P0_THERMAL_PROTECT;
    currentClaim.seq = 10;
    currentClaim.value = 1500;
    currentClaim.expireAtMs = expiredAt;
    worker_.registry_.Upsert(currentClaim);
    LinkageClaim voltageClaim = currentClaim;
    voltageClaim.resource = LinkageResource::CHARGE_VOLTAGE;
    voltageClaim.value = 4000;
    worker_.registry_.Upsert(voltageClaim);
    worker_.registry_.Beat();
    ASSERT_EQ(worker_.registry_.Count(), 2u);

    worker_.ScanAging();
    EXPECT_EQ(worker_.registry_.Count(), 0u);
    EXPECT_EQ(worker_.agingRemoved_, 2);

    dump.clear();
    arbiter.Dump(dump);
    ASSERT_TRUE(SubmittedChannel(dump, "linkage_ut", current, voltage));
    EXPECT_EQ(current, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_EQ(voltage, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
}

/*
 * @tc.name: Worker_FanGatingAndSubmission_001
 * @tc.desc: SR-10 - the fan loop is a no-op when the fan config is disabled; with a valid user-owned
 *           config it registers a FAN_DUTY claim and writes the duty through the single exit.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_FanGatingAndSubmission_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    store.UpdateLevel(3, LinkageLevelSource::MEASURED);
    std::vector<int32_t> writes;
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    fan.SetWriteFn([&writes](int32_t duty) -> int32_t {
        writes.push_back(duty);
        return ERR_OK;
    });

    // Disabled fan: ProcessFan returns before Evaluate/Submit and never writes.
    LinkageConfig disabled = MakeWorkerFanConfig();
    disabled.fanEnable = false;
    worker_.SetConfig(&disabled);
    fan.SetConfig(&disabled);
    worker_.ProcessFan(5000);
    EXPECT_TRUE(writes.empty());
    EXPECT_EQ(worker_.lastFanDuty_, -1);

    // Enabled fan: calls converge to the level 3 duty and register the FAN_DUTY claim.
    LinkageConfig enabled = MakeWorkerFanConfig();
    worker_.SetConfig(&enabled);
    fan.SetConfig(&enabled);
    int64_t now = 6000;
    for (int32_t i = 0; i < 6; ++i) {
        worker_.ProcessFan(now);
        now += 2000;
    }
    EXPECT_FALSE(writes.empty());
    EXPECT_EQ(writes.back(), 45);
    EXPECT_EQ(fan.GetSubmittedDuty(), 45);
    EXPECT_EQ(worker_.lastFanDuty_, 45);
    std::vector<LinkageClaim> claims;
    worker_.registry_.GetClaims(LinkageResource::FAN_DUTY, claims);
    ASSERT_EQ(claims.size(), 1u);
    EXPECT_EQ(claims[0].value, 45);
    EXPECT_EQ(claims[0].priority, LinkagePriority::P0_THERMAL_PROTECT);

    std::string dump;
    worker_.Dump(dump);
    EXPECT_NE(dump.find("fanDuty=45"), std::string::npos);
}

/*
 * @tc.name: Worker_PerfPolicyGatingBypass_001
 * @tc.desc: SR-08 policy extension - a policy cap registered from the active power mode bypasses
 *           the fan-first ladder gate and takes effect on a cold device; switching to a mode
 *           without a cap revokes it and restores the configured fallback.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageWorkerTest, Worker_PerfPolicyGatingBypass_001, TestSize.Level1)
{
    LinkageStateStore& store = LinkageStateStore::GetInstance();
    LinkageConfig perfConfig = MakeWorkerPerfConfig();
    worker_.SetConfig(&perfConfig);
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    perf.SetConfig(&perfConfig);
    std::vector<std::pair<int32_t, int64_t>> writes;
    perf.SetWriter([&writes](int32_t resId, int64_t value) -> int32_t {
        writes.emplace_back(resId, value);
        return ERR_OK;
    });

    store.UpdateLevel(LINKAGE_LEVEL_MIN, LinkageLevelSource::MEASURED);
    store.UpdatePowerMode(MODE_POWER_SAVE);
    worker_.ProcessPerfCaps(100);
    ASSERT_FALSE(writes.empty());
    EXPECT_EQ(writes.back().first, 100);
    EXPECT_EQ(writes.back().second, 1500000);
    EXPECT_GT(worker_.perfSubmitCount_, 0);

    // Leaving the power save mode revokes the policy cap and restores the fallback.
    store.UpdatePowerMode(MODE_NORMAL);
    worker_.ProcessPerfCaps(200);
    ASSERT_FALSE(writes.empty());
    EXPECT_EQ(writes.back().first, 100);
    EXPECT_EQ(writes.back().second, 2400000);

    // perfValid=false: the loop returns without touching the arbiter or writing.
    writes.clear();
    LinkageConfig noPerf = MakeWorkerConfig();
    worker_.SetConfig(&noPerf);
    perf.SetConfig(&noPerf);
    worker_.ProcessPerfCaps(300);
    EXPECT_TRUE(writes.empty());
}
} // namespace PowerMgr
} // namespace OHOS
