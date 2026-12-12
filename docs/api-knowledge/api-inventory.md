# thermal_manager API清单

本模块全部对外API面的盘点。thermal_manager 暴露 3 类 API 面（A1 Inner API、A2 SA IPC、A8 配置声明），共 9 个 API 组，另有 CJ/Taihe 语言绑定层以豁免方式登记。

> 源码基线：`9ee022218df983e6cc95c89691f283fc1c707f90` | 生成日期：2026-12-01 | 代码路径均相对仓根解析
> 每组的契约详情见 [API实体知识](thermal_manager-Api.md)；本页只回答"有什么、给谁用、多稳定"。

## API分类总览

| API类别 | 覆盖内容（目录/头文件） | 主要消费者 | 稳定性 | 详细条目 |
|---|---|---|---|---|
| Inner API（C++ inner_api） | `interfaces/inner_api/native/include` 下 `thermal_mgr_client.h`、`ithermal_*_callback.h`、`thermal_mgr_listener.h`、`thermal_level_info.h`、`thermal_srv_sensor_info.h`；`utils/hookmgr/include/thermal_hookmgr.h` | 系统服务、系统应用、热插件 | 自由演进 | ThermalMgrClient；IThermalTempCallback；IThermalLevelCallback；IThermalActionCallback；ThermalMgrListener；热管理数据类型与枚举；ThermalHookMgr |
| SA IPC接口码 | `services/zidl/IThermalSrv.idl`、`thermal_*_callback_ipc_interface_code.h`、`sa_profile/3303.json` | 跨进程调用方（系统服务/应用侧 Client） | 接口码冻结（禁删改重排，新码追加） | IThermalSrv SA IPC契约 |
| 配置声明格式 | `application/init/thermal_protector.cfg`、`thermal_protector.rc`、`sa_profile/3303.json`、`thermalmgr.yaml`、`thermalmgr.gni`、`bundle.json`、`application/protector/profile/thermal_kernel_config.xml` | 配置编写者、init、HiSysEvent、构建系统 | 视格式定 | 配置与声明格式 |

## 各API面明细

### 1. Inner API（C++ inner_api）

| 头文件 | 库（BUILD.gn目标） | 接口组/类 | 用途一句话 | 条目 |
|---|---|---|---|---|
| `interfaces/inner_api/native/include/thermal_mgr_client.h` | thermalsrv_client（libthermalsrv_client.z.so） | ThermalMgrClient | 热管理服务客户端门面：查询温度档位/传感器温度、订阅与退订三类回调、场景与状态控制、dump | ThermalMgrClient |
| `interfaces/inner_api/native/include/ithermal_temp_callback.h` | thermalsrv_client | IThermalTempCallback | 温度变化回调 Broker（服务→客户端反向 IPC） | IThermalTempCallback |
| `interfaces/inner_api/native/include/ithermal_level_callback.h` | thermalsrv_client | IThermalLevelCallback | 热档位变化回调 Broker，含同步/异步两路 | IThermalLevelCallback |
| `interfaces/inner_api/native/include/thermal_level_callback_stub.h` | thermalsrv_client | ThermalLevelCallbackStub | 档位回调 Stub 基类，客户端继承即得 IPC 接收能力 | IThermalLevelCallback |
| `interfaces/inner_api/native/include/ithermal_action_callback.h` | thermalsrv_client | IThermalActionCallback | 降温动作变化回调 Broker | IThermalActionCallback |
| `interfaces/inner_api/native/include/thermal_mgr_listener.h` | thermalmgr_listener（libthermalmgr_listener.z.so） | ThermalMgrListener | 档位订阅的高层封装：封装 Stub+事件回调，一行接入档位通知 | ThermalMgrListener |
| `interfaces/inner_api/native/include/thermal_level_info.h` | thermalsrv_client | ThermalLevel / ThermalCommonEventCode | 热档位枚举（COOL…ESCAPE 八级）与公共事件码 | 热管理数据类型与枚举 |
| `interfaces/inner_api/native/include/thermal_srv_sensor_info.h` | thermalsrv_client | ThermalSrvSensorInfo / SensorType | 传感器温度信息 Parcelable 与 SensorType 枚举 | 热管理数据类型与枚举 |
| `utils/hookmgr/include/thermal_hookmgr.h` | thermal_hookmgr（libthermal_hookmgr.z.so） | ThermalHookMgr | 热插件配置解密钩子管理，供 thermalplugin 注入解密逻辑 | ThermalHookMgr |

### 2. SA IPC接口码

| 接口码枚举 / IDL | 交易（Stub分发） | 说明 | 条目 |
|---|---|---|---|
| `services/zidl/IThermalSrv.idl` | SubscribeThermalTempCallback / UnSubscribeThermalTempCallback / SubscribeThermalLevelCallback / UnSubscribeThermalLevelCallback / SubscribeThermalActionCallback / UnSubscribeThermalActionCallback / GetThermalSrvSensorInfo / GetThermalLevel / GetThermalInfo / SetScene / UpdateThermalState / ShellDump | IThermalSrv 主服务 IPC 契约（SA ID 3303），首方法 `[ipccode 0]`，其余顺序追加 | IThermalSrv SA IPC契约 |
| `interfaces/inner_api/native/include/thermal_temp_callback_ipc_interface_code.h` | ThermalTempCallbackInterfaceCode::THERMAL_TEMPERATURE_CHANGED | 温度回调反向 IPC 码（服务→客户端） | IThermalTempCallback |
| `interfaces/inner_api/native/include/thermal_level_callback_ipc_interface_code.h` | ThermalLevelCallbackInterfaceCode::THERMAL_LEVEL_CHANGED / ASYNC_THERMAL_LEVEL_CHANGED | 档位回调反向 IPC 码，同步与异步两路 | IThermalLevelCallback |
| `interfaces/inner_api/native/include/thermal_action_callback_ipc_interface_code.h` | ThermalActionCallbackInterfaceCode::THERMAL_ACTION_CHANGED | 动作回调反向 IPC 码 | IThermalActionCallback |
| `sa_profile/3303.json` | —（SA 能力声明，非交易码） | SA ID 3303、进程 powermgr、libpath `libthermalservice.z.so`、run-on-create=true | IThermalSrv SA IPC契约 |

### 3. 配置声明格式

| 格式 | 典型文件位置 | 声明对象 | 解析方 | 条目 |
|---|---|---|---|---|
| init 服务 cfg（JSON） | `application/init/thermal_protector.cfg` | 非运行态热守护进程 thermal_protector（uid/gid=thermal、importance=-20、secon=u:r:thermal:s0） | init | 配置与声明格式 |
| init 服务 rc | `application/init/thermal_protector.rc` | thermal_protector 服务启动（late-fs 阶段 start、class thermal_protector、seclabel u:r:thermal_protector:s0） | init | 配置与声明格式 |
| SA 能力 JSON | `sa_profile/3303.json` | SA ID 3303 注册（进程 powermgr、libpath、distributed=false、dump_level=1、min_hdi_proxy_version） | samgr/safwk | 配置与声明格式 |
| HiSysEvent YAML | `thermalmgr.yaml` | domain THERMAL 事件定义（POWER_TEMPERATURE / LEVEL_CHANGED / ACTION_TRIGGERED / FAN_FAULT） | HiSysEvent | 配置与声明格式 |
| 部件特性 gni | `thermalmgr.gni` | 编译特性开关（thermal_manager_audio_framework_enable 等）与部件路径常量 | 构建系统 | 配置与声明格式 |
| 部件 bundle.json | `bundle.json` | syscap、inner_kits 头文件声明、依赖部件、构建目标分组 | 构建系统/SDK | 配置与声明格式 |
| 热策略 XML | `application/protector/profile/thermal_kernel_config.xml` | 非运行态热守护的温度阈值/动作策略（thermal_zone×level 阈值表） | thermal_protector | 配置与声明格式 |

## 消费者视图

| API面 | 已知主要消费方 | 跨仓同步点（如有） |
|---|---|---|
| ThermalMgrClient / 回调 Broker | 系统服务（power_manager、display_manager、battery_manager、audio_framework、soc_perf、window_manager 等）、系统应用 | 无（仓内 inner_api，自由演进） |
| IThermalSrv SA IPC | 所有跨进程调用 ThermalMgrClient 的进程 | SA ID 3303 跨仓引用（`POWER_MANAGER_THERMAL_SERVICE_ID`，定义在跨仓 `system_ability_definition.h`） |
| 回调 IPC 接口码 | 订阅回调的客户端进程（Stub 侧） | 三组回调 IPC 码为仓内定义，但与 Proxy/Stub 序列化绑定，禁删改重排 |
| ThermalHookMgr | thermalplugin 动态库（/system/lib/thermalplugin/autorun） | 无 |
| 配置声明格式 | init（cfg/rc）、samgr/safwk（SA JSON）、HiSysEvent（yaml）、构建系统（gni/bundle.json）、thermal_protector（XML） | 无 |

### 豁免登记（已声明但不在本目录展开）

- **CJ FFI 绑定**：`bundle.json` 声明 `frameworks/cj:cj_thermal_ffi`（头文件 `frameworks/cj/cj_thermal_manager.h`），是 ThermalMgrClient 的 Cangjie 语言绑定层，仅暴露档位订阅/退订/查询子集（SubscribeThermalLevel / UnSubscribeThermalLevel / GetThermalLevel），契约镜像 A1 客户端，不构成新对外契约，故不单列 API 组。
- **Taihe/ArkTS ANI 绑定**：`bundle.json` 声明 `frameworks/ets/taihe/thermal:copy_thermal_manager`，为 ArkTS 侧 @ohos.thermal 的 ANI 原生实现（IDL 在 `frameworks/ets/taihe/thermal/idl/ohos.thermal.taihe`），对外 d.ts 契约在跨仓 interface/sdk_c，按跨仓不展开原则只登记归属。
- **HDI 接口**：thermal_manager 消费 HDI（跨仓 drivers_interface_thermal 的 v1_1/ithermal_interface.h）作为温度数据来源，非本仓对外面，不登记为 API 组。

## 稳定性与变更边界

- **自由演进**：A1 Inner API（`interfaces/inner_api/native/include` 全部头文件、`utils/hookmgr`）与 A8 配置格式可在仓内随版本变更，无对外兼容承诺；innerapi 标记为 `platformsdk`（见 `interfaces/inner_api/BUILD.gn` 的 `innerapi_tags = [ "platformsdk" ]`）。
- **IPC 码冻结**：`services/zidl/IThermalSrv.idl` 由 idl_tool 生成 Proxy/Stub，接口码顺序追加、禁删改重排；三组回调 IPC 码枚举（`thermal_*_callback_ipc_interface_code.h`）同样冻结，新增只追加。序列化结构（`ThermalSrvSensorInfo` 的 Marshalling）变更需 Proxy/Stub 两侧同步。
- **跨仓同步**：SA ID 3303（`POWER_MANAGER_THERMAL_SERVICE_ID`）在跨仓 `system_ability_definition.h` 登记，本仓 `sa_profile/3303.json` 与客户端 `CheckSystemAbility(POWER_MANAGER_THERMAL_SERVICE_ID)` 必须与之一致。
