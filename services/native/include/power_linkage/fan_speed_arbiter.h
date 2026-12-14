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

#ifndef THERMAL_LINKAGE_FAN_SPEED_ARBITER_H
#define THERMAL_LINKAGE_FAN_SPEED_ARBITER_H

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "linkage_config.h"
#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Scene snapshot for the fan evaluation, copied from LinkageStateStore by the worker. powerMode is
// a plain int32_t so this header stays free of the parcel/IPC headers power_mode_info.h needs;
// the mode constants live in the .cpp next to the evaluation logic.
struct FanScene {
    bool charging {false};
    bool screenOff {false};
    int32_t powerMode {600}; // PowerMode::NORMAL_MODE
};

// SR-10 (AR-29..AR-33): level based fan speed control and the SINGLE fan write exit.
//
// The write path goes down through the thermal HDI v1_1 SetFanSpeed(duty) method: the driver owns
// the PWM node path and full-scale value (fan_info_config), user space only passes a 0..100
// percentage. The actual HDI call lives behind an injected std::function seam (SetWriteFn) so this
// translation unit stays free of HDI headers and remains host testable; fan_hdi_writer.cpp is the
// production implementation. When the kernel cooling device already owns the fan (owner="kernel")
// this class NEVER writes: two writers on one node produce speed jitter that is almost invisible
// in logs. Ownership undeterminable means the feature stays off (config parse already enforces
// this).
//
// Behaviour, all tunables from config with design doc 4.6.3 defaults:
//  - AR-29 level -> duty from the calibrated curve; an absent level falls back to the built-in
//    default curve and the fallback is counted for dump. Any non-zero duty is floored at the
//    configured start duty (below it the motor stalls and hums).
//  - AR-30 rise lead (3C, charging 5C) sustained one evaluation cycle, drop hysteresis (5C)
//    sustained two cycles, single level steps at least 1s apart.
//  - AR-31 readback 3s after a write: rpm below 60% of expected at level >= 2 bumps one level and
//    retries once; no rpm signal at all means OPEN LOOP, never a fault verdict.
//  - AR-32 a retry that still fails marks the fan failed: the alarm line is lowered by one level
//    (GetCompensationTempMilli, consumed by ThermalPolicy::LevelDecision as an equivalent temp
//    rise of one hysteresis band) and a fault event is raised; three normal cycles exit compensation.
//  - AR-33 a fan write that fails DISABLES the feature (no retry log spam) and the caller falls
//    back to the existing frequency-only protection. The single exception is startup: while the
//    HDI proxy is not up yet (LINKAGE_FAN_HDI_UNAVAILABLE) the duty stays pending and is retried
//    every LINKAGE_FAN_HDI_RETRY_MS instead of closing the feature. Duty never exceeds 100.
//
// Threading: Evaluate / ProcessVerify run on the worker loop and are pure memory. Submit performs
// the HDI IPC OUTSIDE mutex_ (two-phase, so the fan callback thread is never blocked behind a
// driver round-trip) and is serialized by the worker submitMutex_ against the aging timer.
// SetMeasuredRpm arrives from the HDI fan callback thread. All state is under mutex_.
class FanSpeedArbiter {
public:
    static FanSpeedArbiter& GetInstance();

    // Injected by LinkageManager. May stay null (feature absent): Evaluate then returns -1.
    void SetConfig(const LinkageConfig* config);

    // The fan write seam. Takes duty 0..100, returns ERR_OK or a LINKAGE_FAN_HDI_* code. Injected
    // by LinkageManager (FanHdiWrite); host tests inject a fake. Kept as std::function so this
    // header pulls no HDI dependency.
    using FanWriteFn = std::function<int32_t(int32_t)>;
    void SetWriteFn(FanWriteFn fn);

    // Decide the target duty (0..100) for the current external level, hottest measured temperature
    // (milli-degrees) and scene. Applies lead/hysteresis/step/scene corrections and advances the
    // internal fan level by at most one step. Returns -1 when the feature is off or disabled.
    int32_t Evaluate(uint32_t level, int32_t maxTempMilli, const FanScene& scene, int64_t now);

    // The one and only fan write. duty is 0..100; owner=kernel returns ERR_OK without writing.
    // A real write failure disables the feature (AR-33); HDI-not-up-yet keeps the duty pending.
    // Arms the 3s readback verification on success.
    int32_t Submit(int32_t duty, int64_t now);

    // True when a deferred write (HDI not up yet, or a stall retry) is due for retry at now. The
    // worker re-submits PendingDuty() under submitMutex_ so lastFanDuty_ dedup never strands it.
    bool HasPendingDuty(int64_t now) const;
    int32_t PendingDuty() const;

    // Latest rpm from the HDI fan callback ("fan" sensor). Negative means no signal.
    void SetMeasuredRpm(int32_t rpm, int64_t now);

    // Readback verification state machine, driven by the worker loop (never sleeps).
    void ProcessVerify(int64_t now);

    // AR-32 compensation: equivalent temperature rise (milli-degrees) lowering the alarm line by
    // one level while the fan is failed. Zero otherwise. Consumed by ThermalPolicy::LevelDecision.
    int32_t GetCompensationTempMilli() const;
    bool IsFailed() const;
    bool IsOpenLoop() const;

    // SR-08 ladder gate input: true when the fan has no headroom left in the GIVEN scene (the
    // worker passes the current store scene, never a stale one). "no fan" (feature absent/off/
    // disabled) and "failed fan compensating" both count as at the ceiling, so fan-less platforms
    // keep their frequency protection (design doc 4.4.1).
    bool IsAtSceneCeiling(const FanScene& scene) const;

    // Rising-edge fault notification for the caller to write as a hisysevent (this class keeps a
    // small include set and never pulls hisysevent in). Returns true once per failure entry.
    bool ConsumeFaultEvent(std::string& info);

    void Reset();
    void Dump(std::string& result) const;

    // Observability for tests and dump.
    uint32_t GetFanLevel() const;
    int32_t GetSubmittedDuty() const;

private:
    FanSpeedArbiter() = default;
    ~FanSpeedArbiter() = default;
    FanSpeedArbiter(const FanSpeedArbiter&) = delete;
    FanSpeedArbiter& operator=(const FanSpeedArbiter&) = delete;

    int32_t ThresholdOfLocked(uint32_t level) const;
    int32_t DutyOfLocked(uint32_t level);
    int32_t RpmOfLocked(uint32_t level) const;
    uint32_t MaxLevelOfSceneLocked(const FanScene& scene, uint32_t level) const;
    void DisableLocked(const char* reason);
    // Evaluate split: the level state machine, then the duty shaping. Both under mutex_.
    void UpdateFanLevelLocked(uint32_t level, int32_t maxTempMilli, const FanScene& scene,
        int64_t now);
    void ApplyAnticipatoryRiseLocked(uint32_t& target, int32_t maxTempMilli, const FanScene& scene);
    void ApplyDropHysteresisLocked(uint32_t& target, int32_t maxTempMilli);
    void ApplyStepLocked(uint32_t& target, int64_t now);
    int32_t ComputeDutyLocked(int32_t maxTempMilli, const FanScene& scene);
    // WriteViaHdi split: the two result branches, both under mutex_.
    void OnWriteSucceededLocked(int32_t duty, uint32_t level, int64_t now, int64_t verifyDelay,
        int32_t pendingBefore);
    int32_t OnWriteFailedLocked(int32_t duty, int64_t now, int32_t ret);
    // ProcessVerify split: the stall and healthy readback branches, both under mutex_.
    void HandleStallLocked(int64_t now, int32_t expected);
    void RetryAboveStallLocked(int64_t now);
    void HandleHealthyLocked();
    int32_t WriteViaHdi(int32_t duty, int64_t now);

    mutable std::mutex mutex_;
    const LinkageConfig* config_ {nullptr};
    FanWriteFn writeFn_;

    uint32_t fanLevel_ {0};
    int64_t lastStepMs_ {0};
    int32_t riseHold_ {0};
    int32_t dropHold_ {0};
    // Last Evaluate level, kept for the SR-08 ceiling query's P0 full-speed override.
    uint32_t lastLevel_ {0};

    int32_t submittedDuty_ {-1};
    uint32_t submittedLevel_ {0};
    // Timestamp of the last PWM write: a readback only verifies the write if its rpm sample was
    // taken AFTER this moment (AR-31). A stale pre-write sample must not fabricate a stall.
    int64_t submittedAtMs_ {0};
    int64_t verifyAtMs_ {0};
    bool verifyPending_ {false};
    // Deferred write: duty waiting for the HDI proxy to come up (or a stall retry), retried by the
    // worker once now >= pendingRetryAtMs_. -1 means nothing pending.
    int32_t pendingDuty_ {-1};
    int64_t pendingRetryAtMs_ {0};
    // Consecutive LINKAGE_FAN_HDI_UNAVAILABLE results, reset on any successful write. Reaching
    // LINKAGE_FAN_HDI_UNAVAILABLE_MAX disables the feature so the ladder gate stops waiting.
    int32_t unavailableCount_ {0};
    bool retried_ {false};
    int32_t stallCount_ {0};
    int32_t recoverCount_ {0};

    int32_t measuredRpm_ {-1};
    int64_t measuredRpmMs_ {0};
    bool openLoop_ {false};
    bool failed_ {false};
    bool faultPending_ {false};
    std::string faultInfo_;

    bool disabled_ {false};
    std::string disableReason_;
    bool defaultCurveUsed_ {false};
    int64_t writeCount_ {0};
    int64_t verifyCount_ {0};
    int64_t retryCount_ {0};
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_FAN_SPEED_ARBITER_H
