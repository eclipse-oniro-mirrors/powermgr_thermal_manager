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

#ifndef THERMAL_LINKAGE_MANAGER_H
#define THERMAL_LINKAGE_MANAGER_H

#include <cstdint>
#include <string>

#include "linkage_config.h"
#include "linkage_event_hub.h"
#include "linkage_event_subscriber.h"
#include "linkage_worker.h"
#include "thermal_timer.h"

namespace OHOS {
namespace PowerMgr {
// Assembly point of the linkage feature: owns the config, the queue, the subscriber, the worker and
// the three independent light timers.
//
// Why the timers live here and not inside the worker (table 52): renewal must keep running even when
// the worker is busy or stuck. If the worker owned its own renewal, a hung worker would stop
// renewing AND stop beating, and the protection claims would age out - releasing thermal limiting
// exactly when the system is least able to recover. Keeping renewal on a separate timer means a
// stuck worker freezes P0/P1 aging instead (AR-42).
//
// The config is owned here because ThermalSrvConfigParser is a pure parser with no data members: it
// fills this object during ThermalService::Init, and Init() later consumes it. Both new config nodes
// are fault tolerant and can never fail the main config parse (table 53).
class LinkageManager {
public:
    static LinkageManager& GetInstance();

    // Used by the config parser. Only valid before Init(); the worker keeps a raw pointer to it.
    LinkageConfig& GetMutableConfig();
    const LinkageConfig& GetConfig() const;
    bool IsEnabled() const;

    // Called once from ThermalService::Init after the config has been parsed. Idempotent.
    bool Init();
    void Shutdown();

    // Called from ThermalService::OnAddSystemAbility when the power manager service appears, so a
    // registration that failed because power was not up yet is retried immediately instead of
    // waiting for the next 1s tick.
    void OnPowerServiceAdded();

    // Called from ThermalService::OnRemoveSystemAbility when the power manager SA disappears. Marks
    // the callback registrations stale so a restart re-registers them.
    void OnPowerServiceRemoved();

    // Producer entry for the arbitrated external thermal level, called from ActionThermalLevel when
    // the published level changes. Enqueue only (AR-02): no IPC, no temperature pull, no blocking.
    // This is what makes charging limits track runtime level changes, not only wakeup/battery events.
    void PostThermalLevel(int32_t level);

    // SR-07 IR-04: the threshold offset (milli-degrees) for the CURRENT power mode, consumed by
    // ThermalPolicy::LevelDecision. Returns 0 when the feature is off or the mode has no configured
    // offset. The mode read here is already normalized; values are clamped in config Sanitize.
    int32_t GetModeThresholdOffset();

    // SR-10 AR-32: equivalent temperature rise (milli-degrees) while the fan is failed, lowering
    // the alarm line by one level. Consumed by ThermalPolicy::LevelDecision exactly like the IR-04
    // mode offset (temperature copy, reported values stay untouched). Zero when off or healthy.
    int32_t GetFanCompensationTempMilli();

    // SR-10 AR-31: latest fan rpm from the HDI fan callback ("fan" sensor), injected into the
    // readback verification. Called on the HDI callback thread; pure memory under the arbiter lock.
    void OnFanRpm(int32_t rpm);

    // Renders one linkage dump option. Returns false when the option is not a linkage option, so the
    // caller can fall through to the existing dump handling.
    //   -lp overview   -ls state   -lt thermal detail   -lk claims   -lf fan
    // All five MUST be handled before ThermalMgrDumper::DumpPolicy, which returns false immediately
    // on a user build because of its sim_tz gate.
    bool Dump(const std::string& option, std::string& result);

private:
    LinkageManager();
    ~LinkageManager();
    LinkageManager(const LinkageManager&) = delete;
    LinkageManager& operator=(const LinkageManager&) = delete;

    void StartTimers();
    void StopTimers();
    void DumpOverview(std::string& result);
    void DumpClaims(std::string& result);
    void DumpFan(std::string& result);
    void DumpCaps(std::string& result);

    LinkageConfig config_;
    // Declaration order is the initialization order: the worker references both of these.
    LinkageEventHub hub_;
    LinkageEventSubscriber subscriber_;
    LinkageWorker worker_;

    ThermalTimerUtils renewTimer_;
    ThermalTimerUtils agingTimer_;
    ThermalTimerUtils retryTimer_;
    // ThermalTimerUtils::Start takes a NON CONST lvalue reference, so these must be named members
    // rather than temporaries. The timer thread captures the task by value, so this is safe.
    ThermalTimerUtils::NotifyTask renewTask_;
    ThermalTimerUtils::NotifyTask agingTask_;
    ThermalTimerUtils::NotifyTask retryTask_;

    bool initialized_ {false};
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_MANAGER_H
