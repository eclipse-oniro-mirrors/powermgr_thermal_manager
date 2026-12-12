# thermal_manager API知识库

面向SDD需求开发的API知识导航，回答四类问题：本模块**提供哪些API**、每个API的**契约与约束**、典型需求场景**如何组合API**、新增/修改API要遵守**什么规范**。thermal_manager 是 OpenHarmony 电源管理子系统的热管理模块，提供温度档位查询/订阅、原始温度与降温动作订阅、场景与状态控制等 Inner API（SA ID 3303）。

> 源码基线：`9ee022218df983e6cc95c89691f283fc1c707f90` | 生成日期：2026-12-01 | 代码路径均相对仓根解析
> 文档与源码冲突时以源码为准，并应同步更新本目录文档。

## 按问题路由

| 问题 | 先读 |
|---|---|
| 本模块对外有哪些API面？各面的消费者与稳定性？ | [API清单](api-inventory.md) |
| 某个API的签名、语义、错误码、线程与权限约束？ | [API实体知识](thermal_manager-Api.md) |
| 一类需求场景应组合哪些API？用法骨架是什么？ | [API场景用法](thermal_manager-Api-Usage.md) |
| 新增/修改API的命名、错误码、兼容性与评审要求？ | [API设计与变更约束](api-conventions.md) |

## API面概览

thermal_manager 暴露 3 类 API 面、9 个 API 组：

- **A1 Inner API（C++ inner_api，7 组）**：ThermalMgrClient 客户端门面、IThermalTempCallback / IThermalLevelCallback / IThermalActionCallback 三类回调 Broker、ThermalMgrListener 档位订阅高层封装、热管理数据类型与枚举、ThermalHookMgr 插件钩子。稳定性：自由演进（innerapi_tags = platformsdk）。
- **A2 SA IPC（1 组）**：IThermalSrv 主服务 IPC 契约（SA ID 3303，`services/zidl/IThermalSrv.idl`）+ 三组回调反向 IPC 码。稳定性：接口码冻结（禁删改重排，新码追加）。
- **A8 配置声明（1 组）**：init 服务 cfg/rc、SA 能力 JSON、HiSysEvent YAML、部件 gni/bundle.json、热策略 XML。稳定性：SA ID 与 syscap 冻结，余者视格式定。

另有 CJ FFI（`frameworks/cj`）与 Taihe ANI（`frameworks/ets/taihe`）语言绑定层以豁免方式登记（镜像 A1 客户端子集，d.ts 契约在跨仓 interface/sdk_c）。

## 与其他知识的关系

| 依赖 | 说明 |
|---|---|
| docs/knowledge/ | docs/knowledge/ 存在（含 architecture/business-context/coding-standards/glossary/Entity/Technology）；机制/术语/架构以源码与 `bundle.json`、`thermalmgr.gni` 实际约定为准 |
| AGENTS.md | 代码修改的路由入口，AGENTS.md 存在（含知识路由）；本目录可作为"API知识路由"的补充章节 |
| bundle.json / thermalmgr.gni | API面的事实来源之一；清单以 `interfaces/inner_api/native/include` 实际目录为准，`bundle.json` 声明与目录不一致时已在 [api-inventory.md](api-inventory.md) 注明 |
| 跨仓 | SA ID 3303（`POWER_MANAGER_THERMAL_SERVICE_ID`）在跨仓 system_ability_definition.h；@ohos.thermal d.ts 在跨仓 interface/sdk_c；HDI 温度接口在跨仓 drivers_interface_thermal |

## 维护规则

- **变更同步**：新增/修改/删除API（头文件、IDL、IPC接口码、配置格式）的代码合入时，同步更新对应条目；[API清单](api-inventory.md)每个大版本后复查一次。
- **基线更新**：整目录重新生成时刷新基线 commit 与生成日期。
- **禁止编造**：所有条目必须落到真实代码路径；无法定位来源的写"待核实"并说明原因，不得臆测。
- **IPC 冻结纪律**：`services/zidl/IThermalSrv.idl` 方法顺序即接口码，三组回调 IPC 码枚举禁删改重排，新增只追加末尾——详见 [api-conventions.md](api-conventions.md)。
