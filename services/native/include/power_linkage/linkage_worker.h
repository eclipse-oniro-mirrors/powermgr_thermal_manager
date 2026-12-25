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

#ifndef THERMAL_LINKAGE_WORKER_H
#define THERMAL_LINKAGE_WORKER_H

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "anti_loop_guard.h"
#include "arbiter_core.h"
#include "charge_arbiter.h"
#include "fan_speed_arbiter.h"
#include "linkage_claim_registry.h"
#include "linkage_config.h"
#include "linkage_event_hub.h"
#include "linkage_event_subscriber.h"
#include "linkage_state_store.h"
#include "linkage_types.h"
#include "linkage_validator.h"
#include "perf_cap_arbiter.h"

namespace OHOS {
namespace PowerMgr {
// Serial worker: the only place where linkage computation and submission happen (AR-12 / AR-41).
//
// Why a dedicated thread instead of the shared thermal FFRT queue: the shared queue is also used by
// the periodic thermal loop, so a long thermal task would delay linkage work AND stop the heartbeat,
// which would then be misread as a stuck worker. A dedicated thread keeps the heartbeat honest.
//
// The loop never sleeps for a retry backoff. Wakeup retries and spike rechecks are driven by a small
// state machine checked every iteration, so the heartbeat keeps beating during the 3x500ms retry
// sequence and the AR-42 stuck detection is not triggered by normal operation.
//
// Lease renewal (30s), aging scan (1s) and registration retry (1s) are NOT done here: they run on
// independent light timers owned by LinkageManager, so a busy worker cannot stop renewing leases.
//
// Architecture invariant honoured: the wakeup recompute reuses ThermalService::GetThermalInfo(),
// which pulls the HDI temperatures and feeds the existing callback chain. Level arbitration still
// goes through ThermalPolicy and actions still go through ThermalActionManager; this class never
// computes a level itself nor writes an action node directly.
class LinkageWorker {
public:
    LinkageWorker(LinkageEventHub& hub, LinkageEventSubscriber& subscriber);
    ~LinkageWorker();

    bool Start();
    void Stop();
    bool IsRunning() const;

    // Injected by LinkageManager. May stay null when the linkage config node is absent, in which
    // case level based claims are simply not registered (degrade, never block).
    void SetConfig(const LinkageConfig* config);

    // Independent timer entry points, called by LinkageManager.
    void RenewLeases();
    void ScanAging();

    void Dump(std::string& result) const;

private:
    void Loop();
    void HandleEvent(const LinkageEvent& event);
    void HandlePowerMode(const LinkageEvent& event);
    void HandleSleep(const LinkageEvent& event);
    void HandleWakeup(const LinkageEvent& event);
    void HandleThermalLevel(const LinkageEvent& event);
    void HandleBatteryState(const LinkageEvent& event);
    void HandlePowerRemoved(const LinkageEvent& event);

    // One measured-temperature attempt through the existing entry point. Returns true on success.
    bool TryMeasuredRecompute();
    void ProcessWakeupRetry(int64_t now);
    void ApplyWakeupFallback();
    void ProcessSpikeRecheck(int64_t now);
    // SR-10: fan evaluation + readback verification state machine, driven every loop iteration.
    void ProcessFan(int64_t now);
    // SR-08: ladder gate update + single socperf cap write, driven every loop iteration.
    void ProcessPerfCaps(int64_t now);
    void ArbitrateAndSubmit();
    void SubmitDecisions(const std::vector<LinkageDecision>& decisions);
    uint32_t ReadPolicyLevel() const;
    // Read the cluster level map once and derive both the detail vector and the external level.
    bool ReadClusterLevels(std::vector<uint32_t>& out, uint32_t& maxLevel) const;
    // Read the protection relevant sensors, returning how many samples are VALID.
    // ThermalObserver::GetTemp must NOT be used here: it drops the success flag of
    // GetThermalSrvSensorInfo and hands back INVALID_TEMP for an unavailable sensor, which would
    // be indistinguishable from a real temperature swing and would fabricate spike detections.
    size_t ReadSensorTemps(std::map<std::string, int32_t>& out) const;
    // Single funnel for measured levels so the post-spike "rises only" window is always honoured.
    void CommitLevel(uint32_t level, int64_t now, uint64_t seq = 0,
        LinkageLevelSource source = LinkageLevelSource::MEASURED);
    // A THERMAL_LEVEL fall refused by the cooldown gate (held in AntiLoopGuard) or by the
    // post-spike rise-only window (held here) must still be applied when its window ends.
    // Otherwise the stored level and charge claims stay stale at the hot value while the
    // policy demands have already dropped.
    void ProcessDeferredLevel(int64_t now);
    // The registry holds one claim per (resource, source), and the THERMAL_LINKAGE source carries
    // the P0 protection floor. Keeping the level driven claims on their own source means the
    // strictest value still wins (AR-23) while the P0 floor stays frozen when the worker is stuck
    // (AR-42).
    void RegisterChargeClaims(uint32_t level, LinkagePriority priority, uint64_t seq,
        LinkageSource source = LinkageSource::THERMAL_LINKAGE);
    void RevokeChargeClaims(LinkageSource source);
    // SR-08 policy extension: register the active mode's policy caps as POWER sourced demands
    // (gate-bypassing), revoking resources the mode does not list. Poll driven so boot and
    // missed mode events are covered; worker thread only.
    void ApplyPerfPolicy(int32_t mode);

    // HandleEvent split: the dispatch table, then the 500ms chain-cost accounting.
    void DispatchEvent(const LinkageEvent& event);
    void AccountChainCost(const LinkageEvent& event, int64_t startMs);
    // TryMeasuredRecompute split: the spike guard owns the pre-spike baseline.
    bool UpdateThermalWithSpikeGuard(const std::map<std::string, int32_t>& temps, int64_t now,
        bool& spike);
    // Wakeup retry state machine split (AR-12 / AR-41).
    void EscalateSnapshotLevel();
    void RunWakeupAttempt();
    bool RecordWakeupResultLocked(bool ok, bool& fallback);
    // ProcessSpikeRecheck split: confirmation under mutex_, then the level commit.
    bool ConfirmSpike(const std::map<std::string, int32_t>& temps, size_t valid);
    void CommitRecheckResult(const std::map<std::string, int32_t>& temps, size_t valid, uint32_t level,
        bool confirmed);
    // ProcessFan split (SR-10).
    static FanScene MakeFanScene(const ThermalLinkageState& state);
    static int32_t MaxSensorTemp(const ThermalLinkageState& state);
    bool SubmitFanDutyIfChanged(int32_t duty);
    void SubmitPendingFanDuty(int64_t now);
    void ReportFanFaultIfAny();
    // Dump split: snapshot the counters under mutex_, render them outside it, because the
    // sub-object renderers take their own locks and must never run under mutex_.
    struct WorkerCounters {
        int64_t handled {0};
        int64_t dropped {0};
        int64_t blocked {0};
        int64_t chainAlarm {0};
        int64_t maxChain {0};
        int64_t chargeSubmit {0};
        int64_t perfSubmit {0};
        int64_t fanSubmit {0};
        int64_t aging {0};
        int64_t renew {0};
        int64_t recompute {0};
        int64_t retry {0};
        int64_t fallback {0};
        int64_t wakeupCost {0};
        int64_t spike {0};
        int64_t deferred {0};
        int32_t lastFanDuty {-1};
        int64_t fanFault {0};
        bool pending {false};
        bool spikePending {false};
        bool onSnapshot {false};
    };
    void SnapshotCountersLocked(WorkerCounters& counters) const;
    static void AppendEventCounters(std::string& result, const WorkerCounters& counters);
    static void AppendSubmitCounters(std::string& result, const WorkerCounters& counters);
    static void AppendWakeupCounters(std::string& result, const WorkerCounters& counters);
    static void AppendFanCounters(std::string& result, const WorkerCounters& counters);

    static constexpr int64_t WORKER_POLL_MS = 200;

    LinkageEventHub& hub_;
    LinkageEventSubscriber& subscriber_;
    LinkageStateStore& store_;
    ChargeArbiter& charge_;
    FanSpeedArbiter& fan_;
    PerfCapArbiter& perf_;
    const LinkageConfig* config_ {nullptr};
    LinkageValidator validator_;
    AntiLoopGuard guard_;
    LinkageClaimRegistry registry_;
    ArbiterCore arbiter_;

    std::atomic<bool> running_ {false};
    std::thread thread_;

    mutable std::mutex mutex_;
    // Serializes the hardware write. ScanAging runs on an independent timer thread while the loop
    // runs on the worker thread, and both can reach Submit; without this lock two SetChargingLimit
    // calls could interleave and the "single exit" would no longer be a single ordered writer.
    // Lock order: submitMutex_ -> ChargeArbiter::mutex_. mutex_ is NEVER held while taking it.
    std::mutex submitMutex_;
    // Wakeup retry state machine (AR-12: 3 attempts, 500ms apart, no blocking sleep).
    bool wakeupPending_ = false;
    int32_t wakeupAttempts_ = 0;
    int64_t wakeupNextAttemptMs_ = 0;
    int64_t wakeupStartedMs_ = 0;
    // Non zero while the snapshot FLOOR is in effect after three failed attempts (set when the
    // snapshot loaded OK, cleared when there is none). The loop keeps trying to recover a
    // measured level and escalates once if that takes longer than 10s.
    int64_t snapshotFloorSinceMs_ = 0;
    bool snapshotEscalated_ = false;
    uint32_t snapshotLevel_ = LINKAGE_LEVEL_HOT;
    int64_t wakeupRecomputeCount_ = 0;
    int64_t wakeupRetryCount_ = 0;
    int64_t wakeupFallbackCount_ = 0;
    int64_t lastWakeupCostMs_ = 0;

    // Spike handling (design doc 4.10.3 last row). Temperatures are in milli-degrees.
    std::map<std::string, int32_t> lastTemps_;
    bool spikePending_ = false;
    int64_t spikeRecheckAtMs_ = 0;
    int64_t spikeRiseOnlyUntilMs_ = 0;
    int64_t spikeCount_ = 0;
    // Deferred thermal level drop refused by the post-spike rise-only window. Worker thread only.
    bool deferredLevelValid_ = false;
    uint32_t deferredLevel_ = 0;
    uint64_t deferredLevelSeq_ = 0;
    int64_t deferredLevelDueAtMs_ = 0;
    int64_t deferredLevelCount_ = 0;

    // SR-10 fan state: last duty registered as a FAN_DUTY claim (-1 = none), monotonic claim seq
    // and the count of fan fault events raised (AR-32).
    int32_t lastFanDuty_ {-1};
    uint64_t fanClaimSeq_ {0};
    // Monotonic fallback sequence for CommitLevel callers that carry no producer seq (spike
    // recheck, wakeup fallback, escalation). A constant 0 disables the stale-registration
    // guard in ChargeArbiter / PerfCapArbiter and lets a delayed value overwrite a newer one.
    uint64_t levelSeq_ {0};
    int64_t fanFaultCount_ {0};
    // SR-08 policy extension: last mode whose policy caps were registered, and their claim seq.
    // Worker thread only (ProcessPerfCaps); reset on Stop so a restart re-applies the mode.
    int32_t lastPolicyMode_ {-1};
    uint64_t policyCapSeq_ {0};
    int64_t handledCount_ = 0;
    int64_t droppedCount_ = 0;
    int64_t blockedCount_ = 0;
    int64_t chainAlarmCount_ = 0;
    int64_t maxChainCostMs_ = 0;
    // Per-exit write counters. A single submitCount_ used to cover charge writes only, so a
    // dump reading "submit=0" could not tell whether perf or fan had ever been written.
    int64_t chargeSubmitCount_ = 0;
    int64_t perfSubmitCount_ = 0;
    int64_t fanSubmitCount_ = 0;
    int64_t agingRemoved_ = 0;
    int64_t renewCount_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_WORKER_H
