# thermal_manager API设计与变更约束

新增或修改本模块API前必读。本页是**API层面的模块铁律**；docs/knowledge/ 存在（含 architecture/business-context/coding-standards/glossary/Entity/Technology），通用编码约束以源码与 `thermalmgr.gni`、`bundle.json` 实际约定为准。

> 源码基线：`9ee022218df983e6cc95c89691f283fc1c707f90` | 生成日期：2026-12-01 | 代码路径均相对仓根解析
> 本页规则必须从当前代码/构建配置中核实得出；社区通用规范仅在与本仓实际一致时引用。

## 命名与风格

- 命名空间统一 `OHOS::PowerMgr`（注意：`utils/native/include/thermal_mgr_errors.h` 闭合花括号处误写为 `namespace ThermalMgr`，属源码笔误，新增代码勿沿用）。
- 接口码枚举命名：回调反向 IPC 码用 `ThermalXxxCallbackInterfaceCode`（如 `ThermalTempCallbackInterfaceCode`），置于 `interfaces/inner_api/native/include/thermal_*_callback_ipc_interface_code.h`；主服务 IPC 由 `services/zidl/IThermalSrv.idl` 经 idl_tool 自动生成。
- 回调 Broker 命名 `IThermalXxxCallback`（IRemoteBroker 派生），接口描述符 `u"ohos.powermgr.IThermalXxxCallback"`；对应 Stub 命名 `ThermalXxxCallbackStub`（IRemoteStub 派生）。
- 头文件放置：对外 Inner API 头文件置 `interfaces/inner_api/native/include/`；IDL 置 `services/zidl/`；客户端实现置 `frameworks/native/`；服务实现置 `services/native/`；工具/钩子置 `utils/` 对应子目录。内部辅助头不入 `interfaces/`。
- 公开头集以 `bundle.json` 的 `inner_kits.header_files` 声明为准：thermalsrv_client 声明 `thermal_mgr_client.h`、`ithermal_temp_callback.h`、`ithermal_level_callback.h`、`thermal_srv_sensor_info.h`；thermalmgr_listener 声明 `thermal_mgr_listener.h`、`thermal_level_callback_stub.h`。其余头（`ithermal_action_callback.h`、`thermal_level_info.h`、IPC 码头）经传递包含可用，但未单列为公开头——新增对外承诺须同步 `bundle.json` 声明。

## 错误码

- 错误码定义头：`utils/native/include/thermal_mgr_errors.h`。
- 服务侧错误码基于偏移：`THERMALFWK_SERVICE_ERR_OFFSET = ErrCodeOffset(SUBSYS_POWERMNG, THERMAL_MODULE_TYPE_SERVICE)`，枚举 `E_WRITE_PARCEL_ERROR_THERMAL`、`E_READ_PARCEL_ERROR_THERMAL`、`E_GET_SYSTEM_ABILITY_MANAGER_FAILED_THERMAL`、`E_GET_THERMAL_SERVICE_FAILED`、`E_ADD_DEATH_RECIPIENT_FAILED_THERMAL`、`E_INNER_ERR_THERMAL`、`E_EXCEED_PARAM_LIMIT`（顺序追加，禁复用已有值）。
- 对外错误码 `ThermalErrors`（enum class int32_t）：ERR_OK=0、ERR_PERMISSION_DENIED=201、ERR_PARAM_INVALID=401、ERR_CONNECTION_FAIL=4800101（与公共错误码 201/401 对齐）。
- 服务实现统一用 `ERR_OK`(0) / `ERR_FAIL`(-1) 作为 IPC 返回；`Dump` 返回 `ERR_PERMISSION_DENIED` / `ERR_NO_INIT`。
- 新增错误码规则：服务侧偏移枚举末尾追加，不复用；对外错误码新增须评审（201/401/4800101 为冻结面）。

## 权限与安全

- 系统调用方门控统一经 `Permission::IsSystem()`（插件头 `permission.h` 提供，待核实具体系统身份判定方式），在服务端 Stub 方法入口校验。门控方法：SubscribeThermalTempCallback / UnSubscribeThermalTempCallback / SubscribeThermalActionCallback / UnSubscribeThermalActionCallback / SetScene / UpdateThermalState / ShellDump / Dump。
- **未门控（开放）**：SubscribeThermalLevelCallback / UnSubscribeThermalLevelCallback / GetThermalLevel / GetThermalSrvSensorInfo / GetThermalInfo（UpdateThermalPolicy 对应）。新增 API 须明确是否需系统权限并在服务端入口加 `Permission::IsSystem()`。
- ShellDump / Dump 额外要求 `isBootCompleted_` 为真（启动未完成时拒绝）。
- 敏感信息约束：温度/档位/动作值可在 HiLog 与 HiSysEvent 中输出（含 `%{public}` 标注）；调用方 uid/pid 在日志中可输出用于审计。
- IPC 序列化统一经 Parcel，读写失败用 `THERMAL_READ_PARCEL_*` / `THERMAL_WRITE_PARCEL_*` 宏（`utils/native/include/thermal_common.h`）兜底返回。

## 兼容性与版本

- **IPC 与序列化**：`services/zidl/IThermalSrv.idl` 由 idl_tool 生成 Proxy/Stub，接口码按方法声明顺序分配（首方法 `[ipccode 0]`）——**禁删改重排已有方法，新增方法只追加末尾**。三组回调 IPC 码枚举（`ThermalTempCallbackInterfaceCode` / `ThermalLevelCallbackInterfaceCode` / `ThermalActionCallbackInterfaceCode`）同样冻结，新增只追加。`ThermalSrvSensorInfo` 的 Marshalling 序列化结构变更须 Proxy/Stub 两侧同步。
- **枚举与 ID**：`ThermalLevel`（8 级）、`SensorType`（10 类）枚举值禁删改，新增只追加末尾并评估档位/传感器语义影响。SA ID 3303（`POWER_MANAGER_THERMAL_SERVICE_ID`）定义在跨仓 `system_ability_definition.h`，本仓 `sa_profile/3303.json` 与客户端 `CheckSystemAbility` 调用必须与之一致——变更 SA ID 属跨仓同步点。
- **HDI 版本化**：本仓消费 HDI `drivers_interface_thermal`（v1_1 `ithermal_interface.h`），非本仓对外面；`sa_profile/3303.json` 的 `min_hdi_proxy_version` 声明 `libthermal_proxy_1.1.z.so` / `libbattery_proxy_2.0.z.so`，HDI 版本升级须同步此声明。
- **NDK/公共API**：本仓无 NDK/CAPI 头；@ohos.thermal d.ts 在跨仓 interface/sdk_c，本仓仅提供 CJ FFI（`frameworks/cj`）与 Taihe ANI（`frameworks/ets/taihe`）原生绑定，d.ts 评审走跨仓流程。

## syscap与产品适配

- syscap 声明：`bundle.json` 声明 `SystemCapability.PowerManager.ThermalManager`（冻结面，新增 API 须评估 syscap 归属）。
- 适配范围：`adapted_system_type` 仅 `standard`（不支持 mini/small）。
- 特性开关：`thermalmgr.gni` 声明 `thermal_manager_audio_framework_enable`（默认 false）及若干部件存在性开关（`has_thermal_display_manager_part` / `has_thermal_config_policy_part` / `has_thermal_airplane_manager_part` / `has_thermal_audio_framework_part`）。特性开关影响条件编译（如 `HAS_THERMAL_DISPLAY_MANAGER_PART` define），新增 API 行为依赖特性时须在 gni 声明并 guarded。
- 部件资源：bundle.json 声明 rom 1024KB、ram 2048KB，新增 API 须评估资源增量。

## DFX要求

- HiSysEvent：事件定义在 `thermalmgr.yaml`（domain `THERMAL`），含 `POWER_TEMPERATURE`（STATISTIC）、`LEVEL_CHANGED`（STATISTIC）、`ACTION_TRIGGERED`（STATISTIC）、`FAN_FAULT`（FAULT）。新增温度/档位/动作相关 API 须评估是否需新增事件并在此 yaml 追加。`bundle.json` 的 `hisysevent_config` 已指向本文件。
- HiLog：日志 domain 范围 `0xD002940`..`0xD002960`（保留 32），标签 `ThermalApp` / `ThermalFwk` / `ThermalSvc` / `ThermalProtector`（`utils/native/include/thermal_log.h`）；IDL 生成的 Proxy/Stub 用 `log_domainid = "0xD002942"`、`log_tag = "ThermalSvc"`（`services/zidl/BUILD.gn`）。新增 API 用对应组件标签的 `THERMAL_HILOG*` 宏。
- dump 支持：服务实现 `Dump(int fd, const std::vector<std::u16string>&)` 与 `ShellDump`（经客户端 `Dump` 透传），需系统权限且 boot 完成。新增可观测状态须在 `ThermalMgrDumper` 增补输出。

## 变更检查清单

### 新增API

- [ ] 头文件置于 `interfaces/inner_api/native/include/`（Inner API）或 `services/zidl/`（IDL）；`bundle.json` 的 `inner_kits.header_files` 已同步声明
- [ ] 错误码已在 `utils/native/include/thermal_mgr_errors.h` 追加（不复用已有值）
- [ ] 权限评估完成：需系统权限的服务端入口加 `Permission::IsSystem()`；syscap/适配范围已声明
- [ ] 模块特有同步点：IDL 方法追加末尾（接口码顺序）；回调 IPC 码枚举追加末尾；`ThermalSrvSensorInfo` 序列化变更两侧同步；SA ID 3303 跨仓一致
- [ ] 特性依赖已在 `thermalmgr.gni` 声明并 guarded
- [ ] 单测/fuzz 已新增（标注测试目标名，置于 `test/unittest` 或 `test/fuzztest`）
- [ ] [api-inventory.md](api-inventory.md) 与 [thermal_manager-Api.md](thermal_manager-Api.md) 已同步新条目
- [ ] DFX：HiSysEvent 事件（`thermalmgr.yaml`）、HiLog 标签、dump 输出已评估

### 修改API

- [ ] 签名/语义/返回值变化的影响域已核对（消费者视图中的已知消费方：power_manager、display_manager、battery_manager、audio_framework、soc_perf、window_manager 等）
- [ ] 兼容性评估完成：IDL 方法禁删改重排（接口码冻结）；序列化结构变更两侧同步；枚举值禁删改
- [ ] Proxy/Stub 两侧（`services/zidl` 生成物 + `services/native` 实现）已同步
- [ ] 相关知识条目已更新到新语义

### 删除/废弃API

- [ ] 消费方已确认（无消费或已迁移）；deprecated 标注与替代说明已给出
- [ ] IDL 方法/回调 IPC 码不可删除（冻结面），只能标记废弃并保留实现
- [ ] [api-inventory.md](api-inventory.md) 稳定性边界声明未违反
