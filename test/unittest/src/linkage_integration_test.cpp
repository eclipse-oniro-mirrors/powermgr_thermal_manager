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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <libxml/parser.h>

#include "linkage_types.h"
#include "power_mode_info.h"
#include "thermal_mgr_errors.h"

#ifdef THERMAL_GTEST
#define private public
#define protected public
#endif
#include "action_charger.h"
#include "action_socperf_resource.h"
#include "action_voltage.h"
#include "charge_arbiter.h"
#include "constants.h"
#include "fan_speed_arbiter.h"
#include "linkage_config.h"
#include "linkage_manager.h"
#include "linkage_state_store.h"
#include "perf_cap_arbiter.h"
#include "thermal_config_sensor_cluster.h"
#include "thermal_mgr_dumper.h"
#include "thermal_policy.h"
#include "thermal_srv_config_parser.h"
#ifdef THERMAL_GTEST
#undef private
#undef protected
#endif

using namespace testing::ext;

namespace OHOS {
namespace PowerMgr {
namespace {
constexpr int32_t MODE_NORMAL = 600;
constexpr int32_t MODE_POWER_SAVE = 601;
constexpr int32_t MODE_PERFORMANCE = 602;

LinkageConfig& MutableLinkageConfig()
{
    return LinkageManager::GetInstance().GetMutableConfig();
}

std::shared_ptr<ThermalConfigSensorCluster> MakeCluster()
{
    std::vector<LevelItem> levels;
    LevelItem l1;
    l1.threshold = 40000;
    l1.thresholdClr = 38000;
    l1.level = 1;
    LevelItem l2;
    l2.threshold = 43000;
    l2.thresholdClr = 41000;
    l2.level = 2;
    LevelItem l3;
    l3.threshold = 46000;
    l3.thresholdClr = 44000;
    l3.level = 3;
    levels.push_back(l1);
    levels.push_back(l2);
    levels.push_back(l3);

    SensorInfoMap sensorInfo;
    sensorInfo["soc"] = levels;
    auto cluster = std::make_shared<ThermalConfigSensorCluster>();
    cluster->SetSensorLevelInfo(sensorInfo);
    return cluster;
}

void SetupPolicy(ThermalPolicy& policy, int32_t temp)
{
    TypeTempMap temps;
    temps["soc"] = temp;
    policy.typeTempMap_ = temps;
    SensorClusterMap clusters;
    clusters["c0"] = MakeCluster();
    policy.SetSensorClusterMap(clusters);
}

class RecordingSocPerfAction : public ActionSocPerfResource {
public:
    explicit RecordingSocPerfAction(const std::string& actionName)
        : ActionSocPerfResource(actionName) {}
    std::vector<std::pair<int32_t, int64_t>> direct_;

protected:
    void SocLimitRequest(int32_t tag, int64_t value) override
    {
        direct_.emplace_back(tag, value);
    }
};

class LinkageIntegrationTest : public testing::Test {
public:
    void SetUp() override
    {
        ChargeArbiter::GetInstance().Clear();
        PerfCapArbiter::GetInstance().Reset();
        PerfCapArbiter::GetInstance().SetConfig(nullptr);
        PerfCapArbiter::GetInstance().SetWriter(nullptr);
        FanSpeedArbiter::GetInstance().Reset();
        FanSpeedArbiter::GetInstance().SetConfig(nullptr);
        FanSpeedArbiter::GetInstance().SetWriteFn(nullptr);
        LinkageStateStore::GetInstance().Reset();
        MutableLinkageConfig() = LinkageConfig();
        perfWrites_.clear();
    }

    void TearDown() override
    {
        ChargeArbiter::GetInstance().Clear();
        PerfCapArbiter::GetInstance().Reset();
        PerfCapArbiter::GetInstance().SetConfig(nullptr);
        PerfCapArbiter::GetInstance().SetWriter(nullptr);
        FanSpeedArbiter::GetInstance().Reset();
        FanSpeedArbiter::GetInstance().SetConfig(nullptr);
        FanSpeedArbiter::GetInstance().SetWriteFn(nullptr);
        LinkageStateStore::GetInstance().Reset();
        MutableLinkageConfig() = LinkageConfig();
    }

protected:
    std::vector<std::pair<int32_t, int64_t>> perfWrites_;
};
} // namespace

/*
 * @tc.name: ActionChargerFallbackNotIntervene_001
 * @tc.desc: No active charger claim means "not intervene" (-1), never 0 (which the driver reads as
 *           cut-off charging).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, ActionChargerFallbackNotIntervene_001, TestSize.Level1)
{
    ActionCharger charger("current_sc");
    charger.InitParams("proto_sc");
    EXPECT_EQ(charger.GetActionValue(), FALLBACK_VALUE_UINT_NOT_INTERVENE);

    ActionVoltage voltage("voltage");
    voltage.InitParams("proto_sc");
    EXPECT_EQ(voltage.GetActionValue(), FALLBACK_VALUE_UINT_NOT_INTERVENE);
}

#if defined(DRIVERS_INTERFACE_BATTERY_ENABLE)
/*
 * @tc.name: ActionChargerAndVoltageRegisterClaims_001
 * @tc.desc: SR-09a - with linkage on the legacy charger/voltage actions only register claims on the
 *           shared protocol channel; the legacy direct-write list stays empty and one merged claim
 *           entry carries both current and voltage.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, ActionChargerAndVoltageRegisterClaims_001, TestSize.Level1)
{
    ActionCharger charger("current_sc");
    charger.InitParams("proto_sc");
    ActionVoltage voltage("voltage");
    voltage.InitParams("proto_sc");

    EXPECT_EQ(charger.ChargerRequest(1200), ERR_OK);
    EXPECT_EQ(voltage.SetVoltage(4000), ERR_OK);
    EXPECT_TRUE(ActionCharger::chargeLimitList_.empty());
    EXPECT_TRUE(ActionVoltage::chargeLimitList_.empty());

    std::string dump;
    ChargeArbiter::GetInstance().Dump(dump);
    EXPECT_NE(dump.find("protocol=proto_sc"), std::string::npos);
    EXPECT_NE(dump.find("src=THERMAL current=1200 currentSeq=0 voltage=4000 voltageSeq=0"),
        std::string::npos);
    EXPECT_TRUE(dump.find("src=THERMAL_LINKAGE") == std::string::npos);
}
#endif

/*
 * @tc.name: ActionSocPerfResourceMappedToArbiter_001
 * @tc.desc: SR-08 - a mapped resId registers a demand on the arbiter instead of writing socperf
 *           directly, multiple action instances on one resId merge by strictness, and the legacy
 *           fallback value revokes the demand instead of submitting it.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, ActionSocPerfResourceMappedToArbiter_001, TestSize.Level1)
{
    LinkageConfig& cfg = MutableLinkageConfig();
    cfg.valid = true;
    cfg.enable = true;
    cfg.perfValid = true;
    cfg.perfResId[LinkageResource::CPU_BIG] = 100;
    cfg.perfFallback[LinkageResource::CPU_BIG] = 2400000;
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    perf.SetConfig(&cfg);
    perf.SetWriter([this](int32_t resId, int64_t value) -> int32_t {
        perfWrites_.emplace_back(resId, value);
        return ERR_OK;
    });

    RecordingSocPerfAction action1("res_a");
    action1.InitParams("100|2400000");
    action1.SetStrict(true);
    action1.AddActionValue(0, "1800000");
    action1.ExecuteInner();
    EXPECT_TRUE(action1.direct_.empty());

    RecordingSocPerfAction action2("res_b");
    action2.InitParams("100|2400000");
    action2.SetStrict(true);
    action2.AddActionValue(0, "1500000");
    action2.ExecuteInner();
    EXPECT_TRUE(action2.direct_.empty());

    std::string dump;
    perf.Dump(dump);
    EXPECT_NE(dump.find("resId=100 demands=2 thermalDemands=2"), std::string::npos);

    // Open the fan-first ladder gate (level >= WARM, fan at ceiling, held two evaluations), then
    // the single Submit writes the strictest demand.
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, true, 1000);
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, true, 1200);
    ASSERT_TRUE(perf.IsLadderOpen());
    ASSERT_EQ(perf.Submit(2000), ERR_OK);
    ASSERT_FALSE(perfWrites_.empty());
    EXPECT_EQ(perfWrites_.back().first, 100);
    EXPECT_EQ(perfWrites_.back().second, 1500000);

    // Reporting the action fallback value revokes the demand, never submits the fallback as a cap.
    action1.AddActionValue(0, "2400000");
    action1.ExecuteInner();
    EXPECT_TRUE(action1.direct_.empty());
    dump.clear();
    perf.Dump(dump);
    EXPECT_NE(dump.find("demands=1 thermalDemands=1"), std::string::npos);
}

/*
 * @tc.name: ActionSocPerfResourceUnmappedStaysLegacy_001
 * @tc.desc: An uncalibrated resId, or the feature disabled, keeps the legacy direct socperf write so
 *           the board never loses frequency protection.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, ActionSocPerfResourceUnmappedStaysLegacy_001, TestSize.Level1)
{
    LinkageConfig& cfg = MutableLinkageConfig();
    cfg.valid = true;
    cfg.enable = true;
    cfg.perfValid = true;
    cfg.perfResId[LinkageResource::CPU_BIG] = 100;
    cfg.perfFallback[LinkageResource::CPU_BIG] = 2400000;
    PerfCapArbiter::GetInstance().SetConfig(&cfg);

    RecordingSocPerfAction unmapped("res_unmapped");
    unmapped.InitParams("999|2400000");
    unmapped.SetStrict(true);
    unmapped.AddActionValue(0, "1500000");
    unmapped.ExecuteInner();
    ASSERT_EQ(unmapped.direct_.size(), 1u);
    EXPECT_EQ(unmapped.direct_[0].first, 999);
    EXPECT_EQ(unmapped.direct_[0].second, 1500000);

    // Linkage disabled: even a mapped resId falls back to the legacy direct write.
    cfg.enable = false;
    RecordingSocPerfAction disabled("res_disabled");
    disabled.InitParams("100|2400000");
    disabled.SetStrict(true);
    disabled.AddActionValue(0, "1400000");
    disabled.ExecuteInner();
    ASSERT_EQ(disabled.direct_.size(), 1u);
    EXPECT_EQ(disabled.direct_[0].first, 100);
    EXPECT_EQ(disabled.direct_[0].second, 1400000);
}

/*
 * @tc.name: PolicyLevelDecisionModeOffset_001
 * @tc.desc: SR-07 IR-04 - the current power mode's threshold offset shifts only the temperature
 *           copy used by the level decision: performance raises the alarm line, power save lowers
 *           it, and the reported temperature map stays untouched. Disabled linkage or an absent
 *           mode applies no offset.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, PolicyLevelDecisionModeOffset_001, TestSize.Level1)
{
    LinkageConfig& cfg = MutableLinkageConfig();
    cfg.valid = true;
    cfg.enable = true;
    cfg.modeThresholdOffset[MODE_PERFORMANCE] = 6000;
    cfg.modeThresholdOffset[MODE_POWER_SAVE] = -6000;
    LinkageStateStore& store = LinkageStateStore::GetInstance();

    // NORMAL mode: no offset, 45000 -> level 2.
    ThermalPolicy normalPolicy;
    SetupPolicy(normalPolicy, 45000);
    normalPolicy.LevelDecision();
    EXPECT_EQ(normalPolicy.clusterLevelMap_["c0"], 2u);
    EXPECT_EQ(normalPolicy.typeTempMap_["soc"], 45000);

    // PERFORMANCE (+6000 raises the line, reads cooler): 45000 - 6000 = 39000 -> level 1.
    store.UpdatePowerMode(MODE_PERFORMANCE);
    ThermalPolicy perfPolicy;
    SetupPolicy(perfPolicy, 45000);
    perfPolicy.LevelDecision();
    EXPECT_EQ(perfPolicy.clusterLevelMap_["c0"], 1u);
    EXPECT_EQ(perfPolicy.typeTempMap_["soc"], 45000);

    // POWER_SAVE (-6000 lowers the line, reads hotter): 42000 - (-6000) = 48000 -> level 3.
    store.UpdatePowerMode(MODE_POWER_SAVE);
    ThermalPolicy savePolicy;
    SetupPolicy(savePolicy, 42000);
    savePolicy.LevelDecision();
    EXPECT_EQ(savePolicy.clusterLevelMap_["c0"], 3u);
    EXPECT_EQ(savePolicy.typeTempMap_["soc"], 42000);

    // Disabled feature: the mode offset is ignored even in performance mode.
    cfg.enable = false;
    store.UpdatePowerMode(MODE_PERFORMANCE);
    ThermalPolicy disabledPolicy;
    SetupPolicy(disabledPolicy, 45000);
    disabledPolicy.LevelDecision();
    EXPECT_EQ(disabledPolicy.clusterLevelMap_["c0"], 2u);
}

/*
 * @tc.name: PolicyLevelDecisionFanCompensation_001
 * @tc.desc: SR-10 AR-32 - a failed fan adds one hysteresis band to the decision temperature copy,
 *           lowering the alarm line by one level; a healthy fan applies no compensation.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, PolicyLevelDecisionFanCompensation_001, TestSize.Level1)
{
    LinkageConfig& cfg = MutableLinkageConfig();
    cfg.valid = true;
    cfg.enable = true;
    cfg.fanValid = true;
    cfg.fanEnable = true;
    cfg.fanOwner = "user";
    cfg.fanStartDuty = 25;
    cfg.fanDownHystMilli = 5000;
    cfg.fanVerifyDelayMs = 3000;
    cfg.fanStepIntervalMs = 0;
    cfg.fanDutyByLevel[2] = 30;
    cfg.fanDutyByLevel[3] = 45;
    cfg.fanRpmByLevel[2] = 3000;
    cfg.fanRpmByLevel[3] = 4000;

    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    fan.SetConfig(&cfg);
    fan.SetWriteFn([](int32_t) -> int32_t { return ERR_OK; });

    ThermalPolicy healthyPolicy;
    SetupPolicy(healthyPolicy, 45000);
    healthyPolicy.LevelDecision();
    EXPECT_EQ(healthyPolicy.clusterLevelMap_["c0"], 2u);
    EXPECT_EQ(LinkageManager::GetInstance().GetFanCompensationTempMilli(), 0);

    // Drive the fan to level 2, then fail the readback twice (initial + retry) to mark it failed.
    FanScene scene;
    int64_t now = 1000;
    for (int32_t i = 0; i < 6 && fan.GetFanLevel() < 2; ++i) {
        fan.Evaluate(2, 0, scene, now);
        now += 10;
    }
    ASSERT_EQ(fan.GetFanLevel(), 2u);
    ASSERT_EQ(fan.Submit(30, now), ERR_OK);
    fan.SetMeasuredRpm(1000, now);
    const int64_t firstVerifyAt = now + cfg.fanVerifyDelayMs;
    fan.ProcessVerify(firstVerifyAt);
    ASSERT_TRUE(fan.HasPendingDuty(firstVerifyAt));
    ASSERT_EQ(fan.Submit(fan.PendingDuty(), firstVerifyAt), ERR_OK);
    fan.SetMeasuredRpm(1000, firstVerifyAt);
    fan.ProcessVerify(firstVerifyAt + cfg.fanVerifyDelayMs);
    ASSERT_TRUE(fan.IsFailed());
    EXPECT_EQ(LinkageManager::GetInstance().GetFanCompensationTempMilli(), cfg.fanDownHystMilli);

    // 45000 + 5000 = 50000 crosses the level 3 threshold (46000).
    ThermalPolicy failedPolicy;
    SetupPolicy(failedPolicy, 45000);
    failedPolicy.LevelDecision();
    EXPECT_EQ(failedPolicy.clusterLevelMap_["c0"], 3u);
    EXPECT_EQ(failedPolicy.typeTempMap_["soc"], 45000);
}

/*
 * @tc.name: ConfigParserLinkageFaultTolerance_001
 * @tc.desc: Table 53 - the new linkage / fan_control root nodes always return true from the main
 *           parser so a bad node degrades the feature instead of failing ThermalService::Init; a
 *           bad fan_control node must close the fan feature rather than leave it on.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, ConfigParserLinkageFaultTolerance_001, TestSize.Level1)
{
    ThermalSrvConfigParser parser;
    LinkageConfig& cfg = MutableLinkageConfig();

    const char* badLinkage = "<linkage enable=\"not_a_number\"/>";
    xmlDocPtr doc = xmlReadMemory(badLinkage, static_cast<int>(strlen(badLinkage)), "ut.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    EXPECT_TRUE(parser.ParseRootNode(xmlDocGetRootElement(doc)));
    xmlFreeDoc(doc);
    EXPECT_FALSE(cfg.valid);
    EXPECT_FALSE(cfg.enable);

    const char* badOwner = "<fan_control enable=\"1\" owner=\"nobody\"/>";
    doc = xmlReadMemory(badOwner, static_cast<int>(strlen(badOwner)), "ut.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    EXPECT_TRUE(parser.ParseRootNode(xmlDocGetRootElement(doc)));
    xmlFreeDoc(doc);
    EXPECT_FALSE(cfg.fanValid);
    EXPECT_FALSE(cfg.fanEnable);
    EXPECT_EQ(cfg.fanOwner, "unknown");

    const char* validLinkage =
        "<linkage enable=\"1\"><charge_limit level=\"2\" current=\"1500\" voltage=\"4000\"/>"
        "<mode_offset mode=\"601\" offset=\"-3000\"/></linkage>";
    doc = xmlReadMemory(validLinkage, static_cast<int>(strlen(validLinkage)), "ut.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    EXPECT_TRUE(parser.ParseRootNode(xmlDocGetRootElement(doc)));
    xmlFreeDoc(doc);
    EXPECT_TRUE(cfg.valid);
    EXPECT_TRUE(cfg.enable);
    EXPECT_EQ(cfg.chargeCurrentByLevel[2], 1500);
    EXPECT_EQ(cfg.chargeVoltageByLevel[2], 4000);
    EXPECT_EQ(cfg.modeThresholdOffset[MODE_POWER_SAVE], -3000);
}

/*
 * @tc.name: DumperLinkageOptions_001
 * @tc.desc: The six linkage dump options are handled before the sim_tz-gated policy dump and the
 *           usage text documents them.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageIntegrationTest, DumperLinkageOptions_001, TestSize.Level1)
{
    struct DumpCase {
        const char* arg;
        const char* expect;
    };
    const DumpCase cases[] = {
        { "-lp", "LinkageOverview(-lp):" },
        { "-ls", "LinkageState(-ls):" },
        { "-lt", "LinkageThermal(-lt):" },
        { "-lk", "Linkage worker:" },
        { "-lf", "Linkage fan:" },
        { "-lc", "Linkage perf caps:" },
    };
    for (const auto& item : cases) {
        std::vector<std::string> args = {item.arg};
        std::string result;
        EXPECT_TRUE(ThermalMgrDumper::Dump(args, result)) << item.arg;
        EXPECT_NE(result.find(item.expect), std::string::npos) << item.arg;
    }

    // Multiple linkage options accumulate in one call.
    std::vector<std::string> multi = { "-lp", "-ls" };
    std::string multiResult;
    EXPECT_TRUE(ThermalMgrDumper::Dump(multi, multiResult));
    EXPECT_NE(multiResult.find("LinkageOverview(-lp):"), std::string::npos);
    EXPECT_NE(multiResult.find("LinkageState(-ls):"), std::string::npos);

    std::vector<std::string> help = { "-h" };
    std::string usage;
    EXPECT_TRUE(ThermalMgrDumper::Dump(help, usage));
    for (const auto& item : cases) {
        EXPECT_NE(usage.find(item.arg), std::string::npos) << item.arg;
    }
    EXPECT_NE(usage.find("thermal/power linkage:"), std::string::npos);
}
} // namespace PowerMgr
} // namespace OHOS
