# thermal_manager API实体知识

按API组组织，每组一张五维表：**接口定义、语义与场景、规格与约束、知识关联、代码与符号**。路径相对仓根；docs/knowledge/ 存在（含 architecture/business-context/coding-standards/glossary/Entity/Technology），机制细节以源码为准，本页聚焦"对外契约"。

> 源码基线：`9ee022218df983e6cc95c89691f283fc1c707f90` | 生成日期：2026-12-01 | 代码路径均相对仓根解析
> API分组与总览见 [api-inventory.md](api-inventory.md)；只摘录本模块**对外承诺**的方法，内部辅助函数不入本页。

## ThermalMgrClient（热管理服务客户端门面）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/inner_api/native/include/thermal_mgr_client.h`（thermalsrv_client，产物 libthermalsrv_client.z.so） |
| 关键方法 | SubscribeThermalTempCallback(const std::vector\<std::string\>& typeList, const sptr\<IThermalTempCallback\>& callback) — 按传感器类型列表订阅温度变化；UnSubscribeThermalTempCallback(callback) — 退订；SubscribeThermalLevelCallback(callback, bool isSync=true) — 订阅档位变化（同步/异步）；UnSubscribeThermalLevelCallback(callback) — 退订；SubscribeThermalActionCallback(actionList, desc, callback) — 按动作列表订阅降温动作变化；UnSubscribeThermalActionCallback(callback) — 退订；GetThermalSensorTemp(SensorType type) — 取指定传感器温度（int32_t）；GetThermalLevel() — 取当前热档位（ThermalLevel）；SetScene(const std::string& scene) — 设置业务场景标签；UpdateThermalPolicy() — 触发策略刷新（拉取一次 HDI 热信息）；UpdateThermalState(tag, val, bool isImmed=false) — 更新状态量并可选立即执行策略；Dump(const std::vector\<std::string\>& args) — 透传 dump 参数取诊断文本 |
| 数据类型 | SensorType（见热管理数据类型组）；ThermalLevel（同上）；内部持有 sptr\<IThermalSrv\> thermalSrv_ 代理、DeathRecipient、std::mutex mutex_ |
| 获取方式 | DelayedRefSingleton 单例，`ThermalMgrClient::GetInstance()` 取实例（DECLARE_DELAYED_REF_SINGLETON 宏生成） |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 客户端门面，封装"取代理→IPC→错误兜底"。**受理≠执行完成**：六个 Subscribe/UnSubscribe 方法的 IDL 契约为 void，客户端 bool 返回值只反映"callback 非空且 Connect 成功"，不反映服务端权限校验或执行结果——服务端 Permission::IsSystem() 失败时客户端仍返回 true。SetScene/UpdateThermalState/UpdateThermalPolicy 的 IDL 返回 int，客户端以 `ret == ERR_OK` 判定，故这三者能反映服务端权限失败。GetThermalSensorTemp 在连接失败时返回默认 0（非真实温度），GetThermalLevel 在连接失败时返回 ThermalLevel::COOL |
| 典型调用流程 | GetInstance() → 首次调用触发 Connect()：sam.GetSystemAbilityManager() → CheckSystemAbility(POWER_MANAGER_THERMAL_SERVICE_ID) → AddDeathRecipient → iface_cast\<IThermalSrv\> 缓存 thermalSrv_ → 调 Proxy 方法（同步 IPC）→ 返回 |
| 前置条件 | 热管理 SA（ID 3303）已在 powermgr 进程注册并运行；调用方为系统进程（受门面侧无强制，但服务端按方法分别校验 Permission::IsSystem()） |
| 后置状态 | 订阅成功后服务端 observer_/actionMgr_ 持有 callback sptr，温度/档位/动作变化时经反向 IPC 回调；服务死亡时 ThermalMgrDeathRecipient::OnRemoteDied → ResetProxy 置空 thermalSrv_，后续调用重新 Connect |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 门面侧无权限校验；服务端按方法区分：SubscribeThermalTempCallback / UnSubscribeThermalTempCallback / SubscribeThermalActionCallback / UnSubscribeThermalActionCallback / SetScene / UpdateThermalState / ShellDump / Dump 需 Permission::IsSystem()（系统调用方）；SubscribeThermalLevelCallback / UnSubscribeThermalLevelCallback / GetThermalLevel / GetThermalSrvSensorInfo / GetThermalInfo（UpdateThermalPolicy 对应）无系统权限要求 |
| 错误码 | Connect() 内部错误（不直接外抛）：E_GET_SYSTEM_ABILITY_MANAGER_FAILED_THERMAL、E_GET_THERMAL_SERVICE_FAILED、E_ADD_DEATH_RECIPIENT_FAILED_THERMAL、ERR_NO_MEMORY，定义于 `utils/native/include/thermal_mgr_errors.h`；ShellDump 客户端侧 args.size() >= 10（PARAM_MAX_NUM）时直接返回 "remote error" 不发起 IPC |
| 线程与并发 | DelayedRefSingleton 懒初始化线程安全；Connect()/ResetProxy 由 mutex_ 互斥保护；回调所在线程取决于服务端发起反向 IPC 的线程（observer/policy 模块） |
| 容量与配额 | Dump 参数数量上限 10（PARAM_MAX_NUM）；其余无客户端侧配额 |
| 稳定性等级 | Inner API 自由演进（innerapi_tags = platformsdk）；详见 [api-conventions.md](api-conventions.md) |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | samgr（CheckSystemAbility 取 SA 3303 代理）、ipc（iface_cast/DeathRecipient）；服务端依赖 HDI thermal_interface（drivers_interface_thermal）取温度 |
| 下游影响 | 订阅类调用使服务端持有客户端 callback 远程对象；场景/状态控制改变服务端策略执行；UpdateThermalPolicy 触发一次 HDI 拉取与策略重算 |
| 平级关联 | ThermalMgrListener 是本组档位订阅的高层封装（封装 Stub+事件），见下文 ThermalMgrListener 组 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/inner_api/native/include/thermal_mgr_client.h` |
| 实现入口 | `frameworks/native/thermal_mgr_client.cpp`（Connect/ResetProxy/各方法包装） |
| IPC接口码/协议 | 经 `services/zidl/IThermalSrv.idl` 生成的 IThermalSrv Proxy；SA ID 3303 |
| 测试参考 | `test/unittest/src/thermal_client_api_test.cpp`（Dump/GetThermalLevel/UpdateThermalPolicy 标准用法）；`test/fuzztest/thermalmgrclient_fuzzer` |

## IThermalTempCallback（温度变化回调 Broker）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/inner_api/native/include/ithermal_temp_callback.h`（thermalsrv_client） |
| 关键方法 | OnThermalTempChanged(TempCallbackMap& tempCbMap) = 0 — 纯虚，服务端在订阅的传感器温度变化时经 Proxy 调用 |
| 数据类型 | TempCallbackMap = std::map\<std::string, int32_t\>（键为传感器类型字符串、值为温度，单位待核实）；接口描述符 u"ohos.powermgr.IThermalTempCallback" |
| 获取方式 | 消费方继承 IThermalTempCallback 实现 OnThermalTempChanged，构造 sptr 实例传入 SubscribeThermalTempCallback；服务端持有并经 ThermalTempCallbackProxy 反向调用 |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 服务→客户端反向 IPC 回调 Broker。订阅时按 typeList 过滤，仅订阅的类型温度变化才回调。返回 bool 由实现决定，服务端未强制语义 |
| 典型调用流程 | 客户端实现回调类 → SubscribeThermalTempCallback(typeList, callback) → 服务端 observer_ 登记 → HDI 温度上报触发 → 服务端 ThermalTempCallbackProxy::OnThermalTempChanged 封包 IPC 码 THERMAL_TEMPERATURE_CHANGED → 客户端 Stub OnRemoteRequest 分发到实现 |
| 前置条件 | 已 SubscribeThermalTempCallback 且服务端 Permission::IsSystem() 通过；callback 对象生命周期需覆盖订阅期 |
| 后置状态 | UnSubscribeThermalTempCallback 后服务端移除持有，不再回调 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 订阅/退订需服务端 Permission::IsSystem()（见 ThermalMgrClient 组权限表） |
| 错误码 | 回调 IPC 失败由 Stub 侧 ReadFromParcel 处理（THERMAL_READ_PARCEL_* 宏，定义于 `utils/native/include/thermal_common.h`） |
| 线程与并发 | 回调在服务端发起反向 IPC 的线程执行（observer 模块）；多类型变更一次性投递 |
| 容量与配额 | typeList 内容为传感器类型字符串；单次回调 map 大小取决于活跃订阅类型数，无硬上限 |
| 稳定性等级 | Broker 接口与 IPC 码冻结（THERMAL_TEMPERATURE_CHANGED=0 禁删改） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | IRemoteBroker 框架；服务端 ThermalObserver 模块分发 |
| 下游影响 | 消费方据此调整自身温控策略（如限频、降亮） |
| 平级关联 | IThermalLevelCallback（档位聚合视图）、IThermalActionCallback（动作视图）；三者回调粒度递进：原始温度→档位→动作 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/inner_api/native/include/ithermal_temp_callback.h` |
| 实现入口 | Stub：`services/zidl/src/thermal_temp_callback_stub.cpp`；Proxy：`services/zidl/src/thermal_temp_callback_proxy.cpp` |
| IPC接口码/协议 | `interfaces/inner_api/native/include/thermal_temp_callback_ipc_interface_code.h`（ThermalTempCallbackInterfaceCode::THERMAL_TEMPERATURE_CHANGED = 0） |
| 测试参考 | `test/unittest/src/thermal_mock_proxy_test.cpp`、`test/fuzztest/thermaltempcallback_fuzzer` |

## IThermalLevelCallback（档位变化回调 Broker，含 Stub）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/inner_api/native/include/ithermal_level_callback.h`（thermalsrv_client）；配套 Stub 基类 `interfaces/inner_api/native/include/thermal_level_callback_stub.h` |
| 关键方法 | OnThermalLevelChanged(ThermalLevel level) = 0 — 同步档位变化通知；OnAsyncThermalLevelChanged(ThermalLevel level) — 异步档位变化通知（默认实现返回 true，可覆盖）；ThermalLevelCallbackStub::OnRemoteRequest(code, data, reply, option) — IPC 入口分发两路码 |
| 数据类型 | ThermalLevel（见热管理数据类型组）；接口描述符 u"ohos.powermgr.IThermalLevelCallback" |
| 获取方式 | 消费方继承 ThermalLevelCallbackStub（已实现 OnRemoteRequest 分发，默认两个 OnXxx 返回 true）并覆盖 OnThermalLevelChanged/OnAsyncThermalLevelChanged，构造 sptr 传入 SubscribeThermalLevelCallback(callback, isSync) |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 服务→客户端反向 IPC，分同步/异步两路：isSync=true 时服务端用 THERMAL_LEVEL_CHANGED（同步），isSync=false 用 ASYNC_THERMAL_LEVEL_CHANGED（异步）。档位是温度聚合后的离散等级，非原始温度 |
| 典型调用流程 | 继承 ThermalLevelCallbackStub 覆盖回调 → SubscribeThermalLevelCallback(callback, isSync) → 服务端 actionMgr_ 登记 → 温度变化触发档位重算 → 服务端 LevelCallbackProxy 按 isSync 选码封包 → 客户端 Stub OnRemoteRequest → OnThermalLevelChangedStub / OnAsyncThermalLevelChangedStub 反序列化 → 实现方法 |
| 前置条件 | 已 SubscribeThermalLevelCallback（无系统权限要求，开放订阅）；callback 生命周期覆盖订阅期 |
| 后置状态 | UnSubscribeThermalLevelCallback 后服务端 actionMgr_ 移除，不再回调 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | **无系统权限要求**：SubscribeThermalLevelCallback / UnSubscribeThermalLevelCallback 服务端未调 Permission::IsSystem()（源码 thermal_service.cpp 第 481-497 行确认），对全部调用方开放 |
| 错误码 | Stub 反序列化失败由 THERMAL_READ_PARCEL_* 宏处理；ThermalMgrListener::SubscribeLevelEvent 在 levelEvent 为空时返回 ERR_INVALID_VALUE |
| 线程与并发 | 同步路回调在服务端调用线程；异步路回调线程待核实（默认实现直接转调 OnThermalLevelResult） |
| 容量与配额 | 无显式订阅数量上限（待核实是否有服务端 observer/actionMgr_ 内部上限） |
| 稳定性等级 | Broker 接口与两路 IPC 码冻结（THERMAL_LEVEL_CHANGED=0、ASYNC_THERMAL_LEVEL_CHANGED=1 禁删改重排） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | IRemoteBroker / IRemoteStub 框架；服务端 ThermalActionManager 分发 |
| 下游影响 | 消费方据档位切换自身工作模式（如降频、降亮、限充） |
| 平级关联 | ThermalMgrListener 是本组的高层封装（封装 Stub+事件回调，见下文）；IThermalTempCallback（原始温度粒度） |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/inner_api/native/include/ithermal_level_callback.h`、`interfaces/inner_api/native/include/thermal_level_callback_stub.h` |
| 实现入口 | Stub 实现：`services/zidl/src/thermal_level_callback_stub.cpp`；Proxy：`services/zidl/src/thermal_level_callback_proxy.cpp`；frameworks 侧 Stub 转发：`frameworks/native/thermal_level_callback_stub.cpp` |
| IPC接口码/协议 | `interfaces/inner_api/native/include/thermal_level_callback_ipc_interface_code.h`（ThermalLevelCallbackInterfaceCode：THERMAL_LEVEL_CHANGED=0、ASYNC_THERMAL_LEVEL_CHANGED=1） |
| 测试参考 | `test/unittest/src/thermal_listener_test.cpp`、`test/unittest/src/thermal_level_event_test.cpp`、`test/fuzztest/thermallevelcallbackstub_fuzzer` |

## IThermalActionCallback（动作变化回调 Broker）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/inner_api/native/include/ithermal_action_callback.h`（thermalsrv_client） |
| 关键方法 | OnThermalActionChanged(ActionCallbackMap& actionCbMap) = 0 — 纯虚，服务端在订阅的降温动作值变化时经 Proxy 调用 |
| 数据类型 | ActionCallbackMap = std::map\<std::string, std::string\>（键为动作名、值为动作值字符串）；接口描述符 u"ohos.powermgr.IThermalActionCallback" |
| 获取方式 | 消费方继承 IThermalActionCallback 实现 OnThermalActionChanged，构造 sptr 传入 SubscribeThermalActionCallback(actionList, desc, callback) |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 服务→客户端反向 IPC，通知策略执行的具体动作值变化（如 cpu 频率、亮度、充电限值）。desc 为订阅描述符，actionList 过滤关注动作 |
| 典型调用流程 | 实现回调类 → SubscribeThermalActionCallback(actionList, desc, callback) → 服务端 Permission::IsSystem() 校验 → observer_ 登记 → 策略执行产生动作值变化 → ActionCallbackProxy::OnThermalActionChanged 封包 IPC 码 THERMAL_ACTION_CHANGED → 客户端 Stub 分发到实现 |
| 前置条件 | 已 SubscribeThermalActionCallback 且服务端 Permission::IsSystem() 通过；callback 生命周期覆盖订阅期 |
| 后置状态 | UnSubscribeThermalActionCallback 后服务端移除，不再回调 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 订阅/退订需服务端 Permission::IsSystem()（系统调用方） |
| 错误码 | 回调 IPC 反序列化失败由 THERMAL_READ_PARCEL_* 宏处理 |
| 线程与并发 | 回调在服务端策略执行线程（observer 模块） |
| 容量与配额 | actionList 为动作名字符串列表；map 大小取决于活跃动作数，无硬上限 |
| 稳定性等级 | Broker 接口与 IPC 码冻结（THERMAL_ACTION_CHANGED=0 禁删改） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | IRemoteBroker 框架；服务端 ThermalObserver 分发动作值 |
| 下游影响 | 消费方据动作值执行协同控制（如 soc_perf、display_manager、audio_framework） |
| 平级关联 | IThermalLevelCallback（档位聚合视图，粒度更粗）；本组是最细动作粒度 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/inner_api/native/include/ithermal_action_callback.h` |
| 实现入口 | Stub：`services/zidl/src/thermal_action_callback_stub.cpp`；Proxy：`services/zidl/src/thermal_action_callback_proxy.cpp` |
| IPC接口码/协议 | `interfaces/inner_api/native/include/thermal_action_callback_ipc_interface_code.h`（ThermalActionCallbackInterfaceCode::THERMAL_ACTION_CHANGED = 0） |
| 测试参考 | `test/unittest/src/thermal_action_test.cpp`、`test/fuzztest/thermalactioncallback_fuzzer` |

## ThermalMgrListener（档位订阅高层封装）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/inner_api/native/include/thermal_mgr_listener.h`（thermalmgr_listener，产物 libthermalmgr_listener.z.so） |
| 关键方法 | SubscribeLevelEvent(const std::shared_ptr\<ThermalLevelEvent\>& levelEvent, bool isSync=true) -> int32_t — 注册档位事件回调；UnSubscribeLevelEvent() -> int32_t — 注销；GetThermalLevel() -> ThermalLevel — 透传查询当前档位 |
| 数据类型 | 内部类 ThermalLevelEvent（纯虚 OnThermalLevelResult(const ThermalLevel&)，消费方实现）；内部类 ThermalLevelCallback : ThermalLevelCallbackStub（桥接 Stub 回调到 levelEvent_）；ChargeIdleEventCode 枚举（EVENT_CODE_CHARGE_IDLE_STATE=0） |
| 获取方式 | std::make_shared\<ThermalMgrListener\>() 构造（继承 std::enable_shared_from_this） |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 对 IThermalLevelCallback + ThermalLevelCallbackStub + ThermalMgrClient 订阅的封装：消费方只需实现 ThermalLevelEvent::OnThermalLevelResult，无需自建 Stub。SubscribeLevelEvent 返回 ERR_OK 或 ERR_INVALID_VALUE（levelEvent 为空） |
| 典型调用流程 | make_shared\<ThermalMgrListener\>() → 实现 ThermalLevelEvent → SubscribeLevelEvent(event) 内部 RegisterServiceEvent：new ThermalLevelCallback(shared_from_this()) → ThermalMgrClient::GetInstance().SubscribeThermalLevelCallback(callback_, isSync) → 档位变化时 Stub::OnThermalLevelChanged → 桥接到 levelEvent_->OnThermalLevelResult |
| 前置条件 | listener 以 shared_ptr 持有（enable_shared_from_this 要求）；ThermalLevelCallback 内部以 weak_ptr 持有 listener，listener 析构后回调返回 false 不崩溃 |
| 后置状态 | UnSubscribeLevelEvent 调 ThermalMgrClient::UnSubscribeThermalLevelCallback(callback_)；callback_ 为空时返回 ERR_INVALID_VALUE |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 档位订阅无系统权限要求（透传 IThermalLevelCallback 的开放性） |
| 错误码 | SubscribeLevelEvent / UnSubscribeLevelEvent 在空参时返回 ERR_INVALID_VALUE；成功返回 ERR_OK |
| 线程与并发 | 回调经 ThermalLevelCallback 桥接，weak_ptr::lock 防悬空；listener 生命周期由 shared_ptr 管理 |
| 容量与配额 | 单 listener 单 levelEvent；多订阅需多实例 |
| 稳定性等级 | Inner API 自由演进（依赖 IThermalLevelCallback 契约） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | ThermalMgrClient（GetInstance + 订阅/退订/查询）、ThermalLevelCallbackStub |
| 下游影响 | 为不便自建 Stub 的消费方提供最小接入路径 |
| 平级关联 | IThermalLevelCallback（本组是其封装）；不覆盖温度/动作回调 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/inner_api/native/include/thermal_mgr_listener.h` |
| 实现入口 | `frameworks/native/thermal_mgr_listener.cpp` |
| IPC接口码/协议 | 复用 IThermalLevelCallback 的两路 IPC 码 |
| 测试参考 | `test/unittest/src/thermal_listener_test.cpp`（ThermalListenerTest001：SubscribeLevelEvent + 模拟档位变更回调，标准用法范例） |

## 热管理数据类型与枚举

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `interfaces/inner_api/native/include/thermal_level_info.h`、`interfaces/inner_api/native/include/thermal_srv_sensor_info.h`（thermalsrv_client） |
| 关键方法 | ThermalSrvSensorInfo：GetType()/GetTemp()/SetType()/SetTemp()；ReadFromParcel(Parcel&)、Marshalling(Parcel&) const、static Unmarshalling(Parcel*) |
| 数据类型 | ThermalLevel（int32_t 枚举）：COOL=0、NORMAL、WARM、HOT、OVERHEATED、WARNING、EMERGENCY、ESCAPE（共 8 级）；ThermalCommonEventCode（uint32_t）：CODE_THERMAL_LEVEL_CHANGED=0；SensorType（uint32_t）：SOC=0、BATTERY、SHELL、SENSOR1、SENSOR2、SENSOR3、SENSOR4、SENSOR5、SENSOR6、SENSOR7（共 10 类）；ThermalSrvSensorInfo : Parcelable（成员 type_ std::string、temp_ int32_t）；ChargeIdleEventCode（thermal_mgr_listener.h 内）：EVENT_CODE_CHARGE_IDLE_STATE=0 |
| 获取方式 | 枚举/结构体直接使用；ThermalSrvSensorInfo 默认构造或 ThermalSrvSensorInfo(std::string& type, int32_t& temp) |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 跨 IPC 与跨模块的共享数据契约。ThermalLevel 是温度策略聚合后的离散档位（从冷到危急递增）；SensorType 标识温度来源传感器；ThermalSrvSensorInfo 是传感器温度的序列化载体（IDL 声明 sequenceable） |
| 典型调用流程 | GetThermalSensorTemp(SensorType) → 客户端 GetThermalSrvSensorInfo → 服务端 observer_ 查 ThermalSrvSensorInfo → Marshalling 回传 → 客户端取 GetTemp() |
| 前置条件 | SensorType 取值在枚举范围内；ThermalLevel 用于档位回调与查询 |
| 后置状态 | 无状态副作用（纯数据类型） |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 无（数据类型） |
| 错误码 | 无 |
| 线程与并发 | 无（纯数据；ThermalSrvSensorInfo 非线程安全容器，按值/引用传递） |
| 容量与配额 | SensorType 枚举 10 项；ThermalLevel 8 级 |
| 稳定性等级 | 枚举值追加兼容（禁删改已有项，新增只追加末尾）；ThermalSrvSensorInfo 序列化结构变更需 Proxy/Stub 两侧同步 |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | Parcel 框架（ThermalSrvSensorInfo : Parcelable）、ability_info.h（include） |
| 下游影响 | ThermalLevel 贯穿档位回调/查询/公共事件；SensorType 贯穿温度查询/温度回调 typeList |
| 平级关联 | 无 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `interfaces/inner_api/native/include/thermal_level_info.h`、`interfaces/inner_api/native/include/thermal_srv_sensor_info.h` |
| 实现入口 | `frameworks/native/thermal_srv_sensor_info.cpp`（Marshalling/Unmarshalling） |
| IPC接口码/协议 | ThermalSrvSensorInfo 经 IDL 声明 sequenceable 跨 IPC 传输 |
| 测试参考 | `test/fuzztest/thermalsrvsensorinfo_fuzzer` |

## ThermalHookMgr（热插件配置解密钩子）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `utils/hookmgr/include/thermal_hookmgr.h`（thermal_hookmgr，产物 libthermal_hookmgr.z.so） |
| 关键方法 | GetThermalHookMgr() -> HOOK_MGR* — 取热管理专属钩子管理器实例 |
| 数据类型 | ThermalHookStage（int32_t 枚举）：THERMAL_DECRYPT_CONFIG=0、THERMAL_HOOK_STAGE_MAX=1000；struct DecryptConfigContext { int32_t configIndex; std::string result; } |
| 获取方式 | GetThermalHookMgr() 取单例 HOOK_MGR*；插件经 HookMgr 框架（hookmgr.h / modulemgr.h）注册钩子到指定 stage |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 基于 init 的 hookmgr/modulemgr 框架，为热插件提供配置解密扩展点：插件在 THERMAL_DECRYPT_CONFIG stage 注入解密逻辑，主流程按 configIndex 调用注入的 hook 产出解密后 result。THERMAL_HOOK_STAGE_MAX=1000 为 stage 值域上界（自定义 stage 须小于此值） |
| 典型调用流程 | thermalplugin 动态库（/system/lib/thermalplugin/autorun）加载 → 调 GetThermalHookMgr() → HookMgrAddHook 注册到 THERMAL_DECRYPT_CONFIG → 热服务/守护读取加密配置时按 configIndex 触发 hook → 取 result |
| 前置条件 | hookmgr/modulemgr 框架已初始化；插件已加载并注册 |
| 后置状态 | 注册的 hook 在配置解密流程中被调用 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 无显式权限（插件进程内调用） |
| 错误码 | 待核实（hookmgr 框架返回码） |
| 线程与并发 | 待核实（HOOK_MGR 内部并发模型） |
| 容量与配额 | stage 值域 0..1000；自定义 stage 须 < THERMAL_HOOK_STAGE_MAX |
| 稳定性等级 | Inner API 自由演进（依赖 hookmgr 框架契约） |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | init 的 hookmgr（hookmgr.h）、modulemgr（modulemgr.h）框架 |
| 下游影响 | 影响热配置（thermal_service_config.xml / thermal_kernel_config.xml）解密结果 |
| 平级关联 | 无（本仓唯一插件扩展点） |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `utils/hookmgr/include/thermal_hookmgr.h` |
| 实现入口 | `utils/hookmgr/src/thermal_hookmgr.cpp` |
| IPC接口码/协议 | 无（进程内钩子） |
| 测试参考 | `test/unittest/src/thermal_hookmgr_test.cpp` |

## IThermalSrv SA IPC契约（SA ID 3303）

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | `services/zidl/IThermalSrv.idl`（idl_tool 生成 IThermalSrv Proxy/Stub，头 ithermal_srv.h 在构建 ${target_gen_dir}）；Proxy 源集 thermalmgr_proxy、Stub 源集 thermalmgr_stub（`services/zidl/BUILD.gn`）；服务实现 lib thermalservice（libthermalservice.z.so） |
| 关键方法 | SubscribeThermalTempCallback([in] String[] typeList, [in] IThermalTempCallback callbackParam)；UnSubscribeThermalTempCallback([in] IThermalTempCallback callbackParam)；SubscribeThermalLevelCallback([in] IThermalLevelCallback callbackParam, [in] boolean isSync)；UnSubscribeThermalLevelCallback([in] IThermalLevelCallback callbackParam)；SubscribeThermalActionCallback([in] String[] actionList, [in] String desc, [in] IThermalActionCallback callbackParam)；UnSubscribeThermalActionCallback([in] IThermalActionCallback callbackParam)；GetThermalSrvSensorInfo([in] int type, [out] ThermalSrvSensorInfo sensorInfo, [out] boolean sensorInfoRet)；GetThermalLevel([out] int level)；GetThermalInfo()；SetScene([in] String scene)；UpdateThermalState([in] String tag, [in] String val, [in] boolean isImmed)；ShellDump([in] String[] args, [in] unsigned int argc, [out] String dumpShell) |
| 数据类型 | 声明 interface IThermalActionCallback / IThermalLevelCallback / IThermalTempCallback、sequenceable ThermalSrvSensorInfo；首方法标 `[ipccode 0]`，其余顺序追加 |
| 获取方式 | 客户端 sam.CheckSystemAbility(POWER_MANAGER_THERMAL_SERVICE_ID=3303) → iface_cast\<IThermalSrv\>；服务端 ThermalService : SystemAbility(3303, true) 继承生成的 thermal_srv_stub |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 热管理 SA 对外 IPC 总契约，12 个方法覆盖订阅/查询/控制/dump。方法返回值：void 型（6 个订阅退订 + GetThermalInfo）不可向客户端回传错误；int 型（SetScene/UpdateThermalState/GetThermalInfo/GetThermalSrvSensorInfo 内部/ShellDump）可回传 ERR_OK/ERR_FAIL。[out] 参数经 Parcel 回写 |
| 典型调用流程 | 客户端取代理 → Proxy 封包（写接口描述符 token + 参数）→ IPC → ThermalService（thermal_srv_stub OnRemoteRequest 分发）→ Permission::IsSystem() 校验（按方法）→ observer_/actionMgr_/state_/policy_ 执行 → 回写 [out] 或返回码 |
| 前置条件 | SA 3303 已注册（sa_profile/3303.json run-on-create=true）；powermgr 进程运行；ShellDump/Dump 额外要求 isBootCompleted_ 为真 |
| 后置状态 | 订阅类改变服务端 callback 注册表；SetScene 改 scene_；UpdateThermalState 改 state_ 并可触发 ExecutePolimmediately；GetThermalInfo 触发一次 HDI 拉取与档位重算 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | Permission::IsSystem()（系统调用方）门控：SubscribeThermalTempCallback / UnSubscribeThermalTempCallback / SubscribeThermalActionCallback / UnSubscribeThermalActionCallback / SetScene / UpdateThermalState / ShellDump / Dump；**未门控（开放）**：SubscribeThermalLevelCallback / UnSubscribeThermalLevelCallback / GetThermalLevel / GetThermalSrvSensorInfo / GetThermalInfo。Permission 类来自插件头 permission.h（待核实具体系统身份判定方式） |
| 错误码 | 服务端统一用 ERR_FAIL(-1) 表示失败、ERR_OK(0) 表示成功；Dump 返回 ERR_PERMISSION_DENIED / ERR_NO_INIT（未启动）；客户端 Connect 错误见 thermal_mgr_errors.h |
| 线程与并发 | 服务端各方法以 std::mutex（mutex_/sceneMutex_）保护；档位/温度/动作分发经 FFRTQueue（g_queue "thermal_service"） |
| 容量与配额 | ShellDump argc 透传，客户端 PARAM_MAX_NUM=10；回调注册表无显式上限（待核实） |
| 稳定性等级 | 接口码冻结：IDL 方法顺序即接口码，首方法 `[ipccode 0]`，禁删改重排，新增追加末尾；序列化结构（ThermalSrvSensorInfo）变更需两侧同步 |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | samgr（SA 注册与查询）、safwk（SystemAbility 承载）、HDI thermal_interface（drivers_interface_thermal v1_1，温度数据源） |
| 下游影响 | 三类回调 Broker 的反向 IPC；HiSysEvent（thermalmgr.yaml）上报温度/档位/动作/风扇故障 |
| 平级关联 | battery_manager、power_manager 同属 powermgr 子系统，共享 SA 注册体系但 SA ID 不同 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `services/zidl/IThermalSrv.idl` |
| 实现入口 | 服务实现：`services/native/src/thermal_service.cpp`（ThermalService）、`services/native/include/thermal_service.h`；Stub/Proxy 生成：`services/zidl/BUILD.gn`（thermalmgr_interface / thermalmgr_proxy / thermalmgr_stub） |
| IPC接口码/协议 | IDL 接口码由 idl_tool 顺序分配；反向回调码见三组 `thermal_*_callback_ipc_interface_code.h`；SA 声明 `sa_profile/3303.json`（SA ID 3303、进程 powermgr、libpath libthermalservice.z.so、min_hdi_proxy_version 含 libthermal_proxy_1.1.z.so / libbattery_proxy_2.0.z.so） |
| 测试参考 | `test/unittest/src/thermal_service_test.cpp`、`test/unittest/src/thermal_service_interface_test.cpp`、`test/fuzztest/thermalservice_fuzzer` |

## 配置与声明格式

### 接口定义

| 子维度 | 内容 |
|---|---|
| 头文件与目标库 | 无单一头文件；格式文件散布于 `application/init/`、`sa_profile/`、仓根、`application/protector/profile/` |
| 关键方法 | （声明格式，无方法）各格式由对应解析方读取 |
| 数据类型 | init cfg JSON、init rc、SA 能力 JSON、HiSysEvent YAML、gni 声明、bundle.json 部件配置、热策略 XML |
| 获取方式 | 构建期安装到设备指定路径；运行期由解析方读取 |

### 语义与场景

| 子维度 | 内容 |
|---|---|
| 接口语义 | 对外可写/可扩展的声明面：init 服务声明（thermal_protector 进程）、SA 能力声明（3303）、DFX 事件定义、编译特性开关、部件 syscap/inner_kits 声明、非运行态热策略阈值表 |
| 典型调用流程 | 构建期 bundle.json/sa_profile/gni 参与编译装配 → 设备启动 init 读 thermal_protector.cfg 启动守护进程 → samgr/safwk 读 sa_profile/3303.json 注册 SA → 服务运行期写 HiSysEvent（thermalmgr.yaml 定义）→ thermal_protector 读 thermal_kernel_config.xml 执行非运行态策略 |
| 前置条件 | 各格式文件安装到约定路径（如 /system/etc/thermal_config/thermal_service_config.xml、/vendor/etc/thermal_config/thermal_service_config.xml） |
| 后置状态 | 配置变更影响进程启动、SA 注册、DFX 上报、策略行为 |

### 规格与约束

| 子维度 | 内容 |
|---|---|
| 权限与授权 | 配置文件由系统分区安装；运行期 thermal_protector 以 uid/gid=thermal、secon=u:r:thermal:s0 运行 |
| 错误码 | 解析失败由各解析方处理（thermal_srv_config_parser、thermal_kernel_config_file） |
| 线程与并发 | 配置解析在服务/守护启动期完成 |
| 容量与配额 | bundle.json 声明 rom 1024KB、ram 2048KB |
| 稳定性等级 | SA ID 3303、syscap SystemCapability.PowerManager.ThermalManager 为冻结面；特性开关（thermal_manager_audio_framework_enable）随部件存在性动态；热策略 XML 自由演进 |

### 知识关联

| 子维度 | 内容 |
|---|---|
| 上游依赖 | init（cfg/rc）、samgr/safwk（SA JSON）、HiSysEvent（yaml）、构建系统（gni/bundle.json） |
| 下游影响 | 决定 SA 注册、进程启动、特性编译、DFX 上报、非运行态策略 |
| 平级关联 | 无 |

### 代码与符号

| 子维度 | 内容 |
|---|---|
| 接口定义 | `application/init/thermal_protector.cfg`、`application/init/thermal_protector.rc`、`sa_profile/3303.json`、`thermalmgr.yaml`、`thermalmgr.gni`、`bundle.json`、`application/protector/profile/thermal_kernel_config.xml` |
| 实现入口 | 解析方：`services/native/src/thermal_policy/thermal_srv_config_parser.cpp`（运行态配置）、`application/protector/src/policy/thermal_kernel_config_file.cpp`（非运行态配置） |
| IPC接口码/协议 | 无 |
| 测试参考 | `test/unittest/src/thermal_config_file_parser.cpp`、`test/systemtest` |
