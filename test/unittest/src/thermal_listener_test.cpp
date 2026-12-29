/*
 * Copyright (c) 2022-2023 Huawei Device Co., Ltd.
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

#include "thermal_listener_test.h"

#include "mock_permission.h"
#include "mock_thermal_mgr_client.h"
#include "thermal_log.h"
#include "thermal_mgr_client.h"

#define private   public
#define protected public
#include "thermal_service.h"
#include "thermal_srv_config_parser.h"
#include "v1_1/ithermal_interface.h"
#include "v1_1/thermal_types.h"
#undef private
#undef protected

using namespace testing::ext;
using namespace OHOS::PowerMgr;
using namespace OHOS;
using namespace std;
using namespace OHOS::HDI::Thermal::V1_1;

namespace {
static ThermalLevel g_thermalLevel = ThermalLevel::COOL;
const std::string SYSTEM_THERMAL_SERVICE_CONFIG_PATH = "/system/etc/thermal_config/thermal_service_config.xml";
sptr<ThermalService> g_service = nullptr;
}

void ThermalListenerTest::ThermalLevelTestEvent::OnThermalLevelResult(const ThermalLevel& level)
{
    THERMAL_HILOGI(LABEL_TEST, "OnThermalLevelResult Enter");
    g_thermalLevel = level;
}

void ThermalListenerTest::SetUpTestCase()
{
    g_service = ThermalService::GetInstance();
    g_service->InitSystemTestModules();
    g_service->OnStart();
    g_service->InitStateMachine();
}

void ThermalListenerTest::TearDownTestCase()
{
    g_service->OnStop();
}

void ThermalListenerTest::TearDown()
{
    g_service->SetScene("");
    g_thermalLevel = ThermalLevel::COOL;
}

namespace {
/**
 * @tc.name: ThermalListenerTest001
 * @tc.desc: test class ThermalMgrListener function(thermal level event is not nullptr)
 * @tc.type: FUNC
 * @tc.require: issueI63SZ4
 */
HWTEST_F(ThermalListenerTest, ThermalListenerTest001, TestSize.Level0)
{
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest001 function start!");
    std::shared_ptr<ThermalMgrListener> thermalListener = std::make_shared<ThermalMgrListener>();
    ASSERT_NE(thermalListener, nullptr);
    const std::shared_ptr<ThermalMgrListener::ThermalLevelEvent> thermalEvent =
        std::make_shared<ThermalListenerTest::ThermalLevelTestEvent>();
    ASSERT_NE(thermalEvent, nullptr);
    int32_t ret = thermalListener->SubscribeLevelEvent(thermalEvent);
    EXPECT_EQ(ret, ERR_OK);

    sptr<IThermalLevelCallback> callback = new ThermalMgrListener::ThermalLevelCallback(thermalListener);
    g_service->SubscribeThermalLevelCallback(callback, false);

    HdfThermalCallbackInfo event;
    ThermalZoneInfo info1;
    info1.type = "battery";
    info1.temp = 46100;
    event.info.push_back(info1);
    g_service->HandleThermalCallbackEvent(event);
    EXPECT_TRUE(g_thermalLevel == ThermalLevel::HOT);

    thermalListener->UnSubscribeLevelEvent();
    g_service->UnSubscribeThermalLevelCallback(callback);

    thermalListener->GetThermalLevel();
    int32_t levelValue = 0;
    g_service->GetThermalLevel(levelValue);
    ThermalLevel level = static_cast<ThermalLevel>(levelValue);
    EXPECT_EQ(g_thermalLevel, level);
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest001 function end!");
}

/**
 * @tc.name: ThermalListenerTest002
 * @tc.desc: test class ThermalMgrListener function(thermal level event is nullptr)
 * @tc.type: FUNC
 * @tc.require: issueI63SZ4
 */
HWTEST_F(ThermalListenerTest, ThermalListenerTest002, TestSize.Level0)
{
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest002 function start!");
    std::shared_ptr<ThermalMgrListener> thermalListener = std::make_shared<ThermalMgrListener>();
    ASSERT_NE(thermalListener, nullptr);

    int32_t ret = thermalListener->SubscribeLevelEvent(nullptr);
    EXPECT_EQ(true, ret == ERR_INVALID_VALUE);
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest002 function end!");
}

/**
 * @tc.name: ThermalListenerTest003
 * @tc.desc: test class ThermalMgrListener function(on async thermal level changed)
 * @tc.type: FUNC
 * @tc.require: issueI63SZ4
 */
HWTEST_F(ThermalListenerTest, ThermalListenerTest003, TestSize.Level0)
{
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest003 function start!");
    std::shared_ptr<ThermalMgrListener> thermalListener = std::make_shared<ThermalMgrListener>();
    ASSERT_NE(thermalListener, nullptr);
    const std::shared_ptr<ThermalMgrListener::ThermalLevelEvent> thermalEvent =
        std::make_shared<ThermalListenerTest::ThermalLevelTestEvent>();
    ASSERT_NE(thermalEvent, nullptr);
    int32_t ret = thermalListener->SubscribeLevelEvent(thermalEvent);

    ThermalLevel level = ThermalLevel::COOL;
    sptr<IThermalLevelCallback> callback = new ThermalMgrListener::ThermalLevelCallback(nullptr);
    bool result = callback->OnAsyncThermalLevelChanged(level);
    EXPECT_EQ(result, false);
    sptr<IThermalLevelCallback> callback2 = new ThermalMgrListener::ThermalLevelCallback(thermalListener);
    result = callback2->OnAsyncThermalLevelChanged(level);
    thermalListener->UnSubscribeLevelEvent();
    EXPECT_EQ(result, true);
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest003 function end!");
}

/**
 * @tc.name: ThermalListenerTest004
 * @tc.desc: test HAP caller sync callback downgrade to async
 * @tc.type: FUNC
 */
HWTEST_F(ThermalListenerTest, ThermalListenerTest004, TestSize.Level0)
{
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest004 function start!");
    auto actionThermalLevel = std::static_pointer_cast<ActionThermalLevel>(
        g_service->GetActionManagerObj()->GetActionMap().at(THERMAL_LEVEL_NAME));
    ASSERT_NE(actionThermalLevel, nullptr);
    sptr<ThermalLevelCallbackStub> callback = new ThermalLevelCallbackStub();
    ASSERT_NE(callback, nullptr);
    size_t asyncBefore = actionThermalLevel->GetThermalLevelListeners(false).size();
    size_t syncBefore = actionThermalLevel->GetThermalLevelListeners(true).size();
    SetMockIsHap(true);
    int32_t ret = g_service->SubscribeThermalLevelCallback(callback, true);
    EXPECT_EQ(ret, ERR_OK);
    EXPECT_EQ(actionThermalLevel->GetThermalLevelListeners(true).size(), syncBefore);
    EXPECT_EQ(actionThermalLevel->GetThermalLevelListeners(false).size(), asyncBefore + 1);
    g_service->UnSubscribeThermalLevelCallback(callback);
    EXPECT_EQ(actionThermalLevel->GetThermalLevelListeners(false).size(), asyncBefore);
    SetMockIsHap(false);
    THERMAL_HILOGI(LABEL_TEST, "ThermalListenerTest004 function end!");
}
} // namespace
