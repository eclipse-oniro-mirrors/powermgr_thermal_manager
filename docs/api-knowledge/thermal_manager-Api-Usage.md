# thermal_manager API场景用法

面向SDD需求开发的场景知识：**需求场景 → API组合 → 用法骨架 → 约束检查点**。每节回答"要做X需求，用哪些API、怎么组合、坑在哪"。场景选取标准：SDD需求开发中反复出现的调用模式（档位订阅、温度/动作协同、查询与控制）。

> 源码基线：`9ee022218df983e6cc95c89691f283fc1c707f90` | 生成日期：2026-12-01 | 代码路径均相对仓根解析
> 单API契约见 [API实体知识](thermal_manager-Api.md)；新增API规范见 [api-conventions.md](api-conventions.md)。

## 场景：作为系统服务订阅热档位变化并响应

| 子维度 | 内容 |
|---|---|
| 需求描述 | 系统服务（如 display_manager、audio_framework、soc_perf）需在设备热档位变化时切换自身工作模式（降亮/降频/限充）。SDD 设计时先确定：调用方身份（任意进程均可，档位订阅无系统权限要求）、权限（无）、同步/异步边界（默认同步 isSync=true，档位变化时回调） |
| 涉及API | ThermalMgrListener.SubscribeLevelEvent / UnSubscribeLevelEvent / GetThermalLevel（见 [ThermalMgrListener](thermal_manager-Api.md#thermalmgrlistener档位订阅高层封装)）；底层 IThermalLevelCallback.OnThermalLevelChanged / OnAsyncThermalLevelChanged |
| 用法骨架 | 见下方代码块（高层路径，消费方只实现 ThermalLevelEvent） |
| 约束检查点 | ① listener 必须 shared_ptr 持有（enable_shared_from_this 要求）；② levelEvent 为空时 SubscribeLevelEvent 返回 ERR_INVALID_VALUE；③ 档位订阅无系统权限，但 SetScene/UpdateThermalState 等控制类 API 仍需系统权限；④ 回调内勿阻塞（同步路在服务端调用线程）；⑤ 退订前勿释放 listener（内部 weak_ptr 防悬空但退订需 callback_ 存在） |
| 常见错误 | 表现：析构后仍被回调 → 根因：未 UnSubscribeLevelEvent 或 listener 已释放 → 正确做法：业务退出前显式 UnSubscribeLevelEvent，listener 生命周期覆盖订阅期。表现：GetThermalLevel 在服务未启动时总返回 COOL → 根因：Connect 失败兜底默认值 → 正确做法：区分"真实 COOL"与"未连接"，结合 Dump 或重试确认服务状态 |

```cpp
#include "thermal_mgr_listener.h"
using namespace OHOS::PowerMgr;

class MyLevelEvent : public ThermalMgrListener::ThermalLevelEvent {
public:
    void OnThermalLevelResult(const ThermalLevel& level) override
    {
        // 按档位调整自身工作模式：COOL/NORMAL 放开，HOT 及以上降级
        if (level >= ThermalLevel::HOT) {
            // 进入降级模式
        }
    }
};

// 订阅
auto listener = std::make_shared<ThermalMgrListener>();
auto evt = std::make_shared<MyLevelEvent>();
int32_t ret = listener->SubscribeLevelEvent(evt);   // isSync=true 默认
if (ret != ERR_OK) { /* 处理空参等错误 */ }

// 业务期：档位变化时自动回调 MyLevelEvent::OnThermalLevelResult
ThermalLevel cur = listener->GetThermalLevel();     // 主动查询当前档位

// 退出
listener->UnSubscribeLevelEvent();
```

## 场景：作为系统调用方订阅温度/动作变化做精细化温控协同

| 子维度 | 内容 |
|---|---|
| 需求描述 | 需要原始温度（非聚合档位）或具体降温动作值（cpu 频率、充电限值等）做精细化协同的系统服务。SDD 设计时先确定：调用方身份（必须系统调用方，服务端 Permission::IsSystem() 门控）、同步/异步边界（温度/动作均经反向 IPC 同步回调）、回调 Stub 实现方式 |
| 涉及API | ThermalMgrClient.SubscribeThermalTempCallback / UnSubscribeThermalTempCallback（见 [ThermalMgrClient](thermal_manager-Api.md#thermalmgrclient热管理服务客户端门面)）；IThermalTempCallback.OnThermalTempChanged（见 [IThermalTempCallback](thermal_manager-Api.md#ithermaltempcallback温度变化回调-broker)）；ThermalMgrClient.SubscribeThermalActionCallback / UnSubscribeThermalActionCallback；IThermalActionCallback.OnThermalActionChanged |
| 用法骨架 | 见下方代码块（温度订阅；动作订阅结构同构，仅 map 类型与 actionList/desc 不同） |
| 约束检查点 | ① **系统权限**：SubscribeThermalTempCallback / SubscribeThermalActionCallback 服务端 Permission::IsSystem() 失败返回 ERR_FAIL，但客户端 bool 仍为 true（IDL void 不可回传）——无法从返回值判定权限失败，须以日志/HiSysEvent 核实；② **Stub 可得性**：公开头集仅 IThermalLevelCallback 有现成 Stub 基类（ThermalLevelCallbackStub），温度/动作 Broker 无公开 Stub——消费方须自实现 IRemoteStub\<IThermalTempCallback\> 的 OnRemoteRequest 并按 `thermal_temp_callback_ipc_interface_code.h` 分发，或依赖内部 `services/zidl/include/thermal_temp_callback_stub.h`（需依赖 thermalmgr_stub 源集）；③ callback sptr 生命周期覆盖订阅期；④ tempCbMap 键为传感器类型字符串、值为温度（单位待核实） |
| 常见错误 | 表现：客户端返回 true 但从未收到回调 → 根因：非系统调用方，服务端 Permission::IsSystem() 失败静默丢弃 → 正确做法：确认调用方系统身份，查 ThermalSvc 日志 "Permission::IsSystem() failed"。表现：回调 Stub 编译报缺少基类 → 根因：误以为有公开 temp/action Stub → 正确做法：自实现 OnRemoteRequest 或改用档位高层路径 |

```cpp
#include "thermal_mgr_client.h"
#include "ithermal_temp_callback.h"
#include "thermal_temp_callback_ipc_interface_code.h"
using namespace OHOS::PowerMgr;

// 温度回调：自实现 Stub（无公开基类，按 IPC 码分发）
class MyTempCallback : public IRemoteStub<IThermalTempCallback> {
public:
    int OnRemoteRequest(uint32_t code, MessageParcel& data, MessageParcel& reply,
                        MessageOption& option) override
    {
        if (code == static_cast<uint32_t>(ThermalTempCallbackInterfaceCode::THERMAL_TEMPERATURE_CHANGED)) {
            // 反序列化 TempCallbackMap：读长度 + 逐条 type/temp
            // 调 OnThermalTempChanged
            return ERR_OK;
        }
        return IPCObjectStub::OnRemoteRequest(code, data, reply, option);
    }
    bool OnThermalTempChanged(TempCallbackMap& tempCbMap) override
    {
        for (auto& [type, temp] : tempCbMap) { /* 精细化协同 */ }
        return true;
    }
};

sptr<MyTempCallback> cb = new MyTempCallback();
auto& client = ThermalMgrClient::GetInstance();
// 订阅 battery / soc 温度；系统调用方才生效
client.SubscribeThermalTempCallback({"battery", "soc"}, cb);
// 业务期：温度变化时服务端反向 IPC 回调
int32_t batTemp = client.GetThermalSensorTemp(SensorType::BATTERY);  // 主动查询单点
// 退出
client.UnSubscribeThermalTempCallback(cb);
```

## 场景：查询温度档位并按场景触发策略控制

| 子维度 | 内容 |
|---|---|
| 需求描述 | 业务进入特定场景（如游戏、通话）需设置场景标签影响热策略，或外部状态变化（如充电状态、飞行模式）需同步给热服务并立即重算策略，同时查询当前温度/档位作为决策输入。SDD 设计时先确定：调用方身份（SetScene/UpdateThermalState 需系统调用方；GetThermalSensorTemp/GetThermalLevel/UpdateThermalPolicy 无系统权限要求）、同步/异步边界（均为同步返回） |
| 涉及API | ThermalMgrClient.GetThermalLevel / GetThermalSensorTemp（见 [ThermalMgrClient](thermal_manager-Api.md#thermalmgrclient热管理服务客户端门面)）；数据类型 ThermalLevel / SensorType（见 [热管理数据类型与枚举](thermal_manager-Api.md#热管理数据类型与枚举)）；ThermalMgrClient.SetScene / UpdateThermalState / UpdateThermalPolicy |
| 用法骨架 | 见下方代码块 |
| 约束检查点 | ① **返回值语义差异**：GetThermalSensorTemp/GetThermalLevel 在连接失败返回默认值（0/COOL），非真实读数——须结合 Connect 可用性判断；SetScene/UpdateThermalState/UpdateThermalPolicy 返回 bool 反映服务端 ret==ERR_OK（含权限失败），与订阅类不同；② SetScene/UpdateThermalState 需系统调用方，非系统调用方返回 false；③ UpdateThermalState 的 isImmed=true 会立即触发 policy_->ExecutePolicy()，频繁调用有性能影响；④ UpdateThermalPolicy 触发一次 HDI 拉取（GetThermalInfo），非纯本地查询；⑤ Dump args 数量上限 10 |
| 常见错误 | 表现：GetThermalSensorTemp 恒为 0 → 根因：服务未启动或 Connect 失败兜底 → 正确做法：先确认 SA 3303 已注册运行。表现：SetScene 返回 false → 根因：非系统调用方 → 正确做法：确认调用方系统身份。表现：策略未即时生效 → 根因：UpdateThermalState 用了 isImmed=false（默认）→ 正确做法：需立即生效时显式传 true |

```cpp
#include "thermal_mgr_client.h"
#include "thermal_srv_sensor_info.h"
using namespace OHOS::PowerMgr;

auto& client = ThermalMgrClient::GetInstance();

// 1. 查询当前温度与档位作为决策输入（无系统权限要求）
ThermalLevel level = client.GetThermalLevel();
int32_t batteryTemp = client.GetThermalSensorTemp(SensorType::BATTERY);
int32_t socTemp = client.GetThermalSensorTemp(SensorType::SOC);

// 2. 进入业务场景，设置场景标签（系统调用方）
bool ok = client.SetScene("game");
if (!ok) { /* 非系统调用方或服务失败 */ }

// 3. 外部状态变化同步给热服务并立即重算策略（系统调用方）
client.UpdateThermalState("charge_state", "1", true);  // isImmed=true 立即 ExecutePolicy

// 4. 主动触发一次策略刷新（拉取 HDI 热信息）
client.UpdateThermalPolicy();

// 5. 退出场景
client.SetScene("");
```
