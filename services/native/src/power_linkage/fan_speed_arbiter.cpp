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

#include "fan_speed_arbiter.h"

#include <algorithm>

#include "thermal_log.h"
#include "thermal_mgr_errors.h"

namespace OHOS {
namespace PowerMgr {
namespace {
// PowerMode values mirrored from power_manager's power_mode_info.h, spelled out so this translation
// unit stays free of the parcel/IPC headers (same approach as the host side linkage core test).
constexpr int32_t FAN_MODE_NORMAL = 600;
constexpr int32_t FAN_MODE_POWER_SAVE = 601;
constexpr int32_t FAN_MODE_PERFORMANCE = 602;
constexpr int32_t FAN_MODE_EXTREME_SAVE = 603;
constexpr int32_t FAN_MODE_CUSTOM_SAVE = 650;

// Built-in default curves (design doc 4.6.1). Used ONLY when the calibrated config curve has no
// entry for a level; the fallback is counted so dump can show the curve is not fully calibrated.
constexpr int32_t DEFAULT_DUTY[] = {0, 30, 45, 60, 80, 100, 100, 100};
// Default rise thresholds in milli-degrees, 5C apart to match the default drop hysteresis band.
// Fallback thresholds must mirror the thermal policy level boundaries
// (37000 / 42000 / 46000 / 48000 / 52000 / 55000 / 60000). The previous ladder
// {40000,45000,50000,55000,...} sat on a different scale, so the drop condition
// "temp <= threshold(fanLevel) - downHyst" could never be met inside the fan's own level
// band and a hot fan never stepped down.
constexpr int32_t DEFAULT_THRESHOLD[] = {0, 37000, 42000, 46000, 48000, 52000, 55000, 60000};
// AR-31 stall verdicts only apply from this fan level up (a low speed fan is hard to distinguish
// from a stopped one by rpm alone).
constexpr uint32_t STALL_MIN_LEVEL = 2;
// AR-32: three consecutive normal verification cycles exit the failure compensation.
constexpr int32_t RECOVER_CYCLES = 3;
} // namespace

FanSpeedArbiter& FanSpeedArbiter::GetInstance()
{
    static FanSpeedArbiter instance;
    return instance;
}

void FanSpeedArbiter::SetConfig(const LinkageConfig* config)
{
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
}

void FanSpeedArbiter::SetWriteFn(FanWriteFn fn)
{
    std::lock_guard<std::mutex> lock(mutex_);
    writeFn_ = std::move(fn);
}

int32_t FanSpeedArbiter::ThresholdOfLocked(uint32_t level) const
{
    if (config_ != nullptr) {
        auto it = config_->fanThresholdByLevel.find(level);
        if (it != config_->fanThresholdByLevel.end()) {
            return it->second;
        }
    }
    return DEFAULT_THRESHOLD[std::min<uint32_t>(level, LINKAGE_LEVEL_MAX)];
}

int32_t FanSpeedArbiter::DutyOfLocked(uint32_t level)
{
    const uint32_t clamped = std::min<uint32_t>(level, LINKAGE_LEVEL_MAX);
    if (config_ != nullptr) {
        auto it = config_->fanDutyByLevel.find(clamped);
        if (it != config_->fanDutyByLevel.end()) {
            return it->second;
        }
    }
    // AR-29: absent level uses the default curve and the fallback is observable, never silent.
    defaultCurveUsed_ = true;
    return DEFAULT_DUTY[clamped];
}

int32_t FanSpeedArbiter::RpmOfLocked(uint32_t level) const
{
    if (config_ == nullptr) {
        return -1;
    }
    auto it = config_->fanRpmByLevel.find(std::min<uint32_t>(level, LINKAGE_LEVEL_MAX));
    return (it != config_->fanRpmByLevel.end()) ? it->second : -1;
}

uint32_t FanSpeedArbiter::MaxLevelOfSceneLocked(const FanScene& scene, uint32_t level) const
{
    // P0 extreme temperature (EMERGENCY/ESCAPE) allows full speed regardless of mode (4.6.5).
    if (level >= LINKAGE_LEVEL_EMERGENCY) {
        return LINKAGE_LEVEL_MAX;
    }
    int32_t maxLevel = config_->fanMaxLevel;
    if (scene.powerMode == FAN_MODE_PERFORMANCE) {
        // Performance raises the ceiling by one: the user traded noise for frame rate.
        maxLevel = std::min<int32_t>(config_->fanMaxLevel + 1, static_cast<int32_t>(LINKAGE_LEVEL_MAX));
    } else if (scene.powerMode == FAN_MODE_POWER_SAVE || scene.powerMode == FAN_MODE_CUSTOM_SAVE) {
        maxLevel = config_->fanPowerSaveMaxLevel;
    } else if (scene.powerMode == FAN_MODE_EXTREME_SAVE) {
        maxLevel = config_->fanExtremeMaxLevel;
    }
    return static_cast<uint32_t>(std::max<int32_t>(maxLevel, 0));
}

void FanSpeedArbiter::DisableLocked(const char* reason)
{
    if (!disabled_) {
        THERMAL_HILOGE(COMP_SVC, "linkage: fan disabled: %{public}s", reason);
    }
    disabled_ = true;
    disableReason_ = reason;
}

int32_t FanSpeedArbiter::Evaluate(uint32_t level, int32_t maxTempMilli, const FanScene& scene,
    int64_t now)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_ == nullptr || !config_->fanValid || !config_->fanEnable || disabled_) {
        return static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE);
    }
    // Remember the level for the SR-08 ladder ceiling query's P0 override between iterations.
    lastLevel_ = level;
    UpdateFanLevelLocked(level, maxTempMilli, scene, now);
    return ComputeDutyLocked(maxTempMilli, scene);
}

void FanSpeedArbiter::UpdateFanLevelLocked(uint32_t level, int32_t maxTempMilli, const FanScene& scene,
    int64_t now)
{
    uint32_t target = std::min<uint32_t>(level, LINKAGE_LEVEL_MAX);
    ApplyAnticipatoryRiseLocked(target, maxTempMilli, scene);
    // Scene ceiling, then scene floor: charging is a sustained heat source, never fully stop.
    target = std::min<uint32_t>(target, MaxLevelOfSceneLocked(scene, level));
    if (scene.charging) {
        target = std::max<uint32_t>(target, 1);
    }
    ApplyDropHysteresisLocked(target, maxTempMilli);
    ApplyStepLocked(target, now);
}

void FanSpeedArbiter::ApplyAnticipatoryRiseLocked(uint32_t& target, int32_t maxTempMilli,
    const FanScene& scene)
{
    // AR-30 anticipatory rise: within the lead of the NEXT level threshold, sustained one cycle.
    // The fan needs seconds to build airflow, so it must start before the alarm line is reached.
    const int32_t lead = scene.charging ? config_->fanChargeUpLeadMilli : config_->fanUpLeadMilli;
    if (target < LINKAGE_LEVEL_MAX && maxTempMilli >= ThresholdOfLocked(target + 1) - lead) {
        riseHold_++;
    } else {
        riseHold_ = 0;
    }
    if (riseHold_ >= 2 && target < LINKAGE_LEVEL_MAX) {
        target++;
    }
}

void FanSpeedArbiter::ApplyDropHysteresisLocked(uint32_t& target, int32_t maxTempMilli)
{
    // AR-30 drop hysteresis: a drop needs the temperature below (current threshold - hysteresis)
    // sustained three cycles, so a brief cool breath does not flap the speed.
    if (target >= fanLevel_) {
        dropHold_ = 0;
        return;
    }
    if (maxTempMilli <= ThresholdOfLocked(fanLevel_) - config_->fanDownHystMilli) {
        dropHold_++;
    } else {
        dropHold_ = 0;
    }
    if (dropHold_ < 3) {
        target = fanLevel_;
    }
}

void FanSpeedArbiter::ApplyStepLocked(uint32_t& target, int64_t now)
{
    if (target == fanLevel_) {
        return;
    }
    // AR-30 stepping: one level per change, at least stepInterval apart. A multi-level gap is
    // walked one step per evaluation until the target is reached.
    if (lastStepMs_ != 0 && now - lastStepMs_ < config_->fanStepIntervalMs) {
        target = fanLevel_;
        return;
    }
    target = (target > fanLevel_) ? fanLevel_ + 1 : fanLevel_ - 1;
    fanLevel_ = target;
    lastStepMs_ = now;
    // riseHold_ is deliberately NOT reset here: while the temperature stays inside the next level's
    // lead band the sustained-rise condition keeps holding, so a multi-level gap climbs one step per
    // interval. It resets only when the lead condition breaks (ApplyAnticipatoryRiseLocked).
    // dropHold_ restarts after any step.
    dropHold_ = 0;
}

int32_t FanSpeedArbiter::ComputeDutyLocked(int32_t maxTempMilli, const FanScene& scene)
{
    int32_t duty = DutyOfLocked(fanLevel_);
    // Start duty floor: below it the motor cannot spin the blades (stall hum, coil heating).
    if (duty > 0 && duty < config_->fanStartDuty) {
        duty = config_->fanStartDuty;
    }
    // Screen-off keeps the minimum speed while the case is still hot (battery risk, O-12).
    if (scene.screenOff && config_->suspendMinPwm >= 0 &&
        maxTempMilli > config_->fanSuspendKeepTempMilli) {
        duty = std::max<int32_t>(duty, config_->suspendMinPwm);
    }
    return std::min<int32_t>(std::max<int32_t>(duty, 0), LINKAGE_FAN_DUTY_MAX);
}

int32_t FanSpeedArbiter::WriteViaHdi(int32_t duty, int64_t now)
{
    FanWriteFn fn;
    int64_t verifyDelay = 0;
    uint32_t level = 0;
    int32_t pendingBefore = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (disabled_ || config_ == nullptr) {
            return E_INNER_ERR_THERMAL;
        }
        fn = writeFn_;
        verifyDelay = config_->fanVerifyDelayMs;
        // Snapshot the level and pending slot the duty belongs to: Evaluate may step fanLevel_ and
        // ProcessVerify may queue a stall retry while the IPC is in flight.
        level = fanLevel_;
        pendingBefore = pendingDuty_;
    }
    // The HDI IPC runs OUTSIDE mutex_ so the fan callback thread (SetMeasuredRpm) is never blocked
    // behind a driver round-trip. The worker serializes this against the aging timer via
    // submitMutex_. A null seam is treated as "HDI not wired yet" -> pending retry, never disable.
    const int32_t ret = fn ? fn(duty) : static_cast<int32_t>(LINKAGE_FAN_HDI_UNAVAILABLE);
    std::lock_guard<std::mutex> lock(mutex_);
    if (ret != ERR_OK) {
        return OnWriteFailedLocked(duty, now, ret);
    }
    OnWriteSucceededLocked(duty, level, now, verifyDelay, pendingBefore);
    return ERR_OK;
}

void FanSpeedArbiter::OnWriteSucceededLocked(int32_t duty, uint32_t level, int64_t now,
    int64_t verifyDelay, int32_t pendingBefore)
{
    submittedDuty_ = duty;
    submittedLevel_ = level;
    submittedAtMs_ = now;
    verifyAtMs_ = now + verifyDelay;
    verifyPending_ = true;
    writeCount_++;
    unavailableCount_ = 0;
    // Only clear the pending slot if it still holds the duty just written (or is unchanged since
    // the IPC started). A stall retry queued by ProcessVerify mid-flight must survive.
    if (pendingDuty_ == duty || pendingDuty_ == pendingBefore) {
        pendingDuty_ = -1;
        pendingRetryAtMs_ = 0;
    }
}

int32_t FanSpeedArbiter::OnWriteFailedLocked(int32_t duty, int64_t now, int32_t ret)
{
    if (ret == LINKAGE_FAN_HDI_UNAVAILABLE) {
        // Startup grace: the HDI proxy is not up yet. Keep the duty pending and retry later; this
        // is the only AR-33 exception, a missing service at boot is not a dead fan node.
        // The grace is BOUNDED: a proxy that never comes up must not hold the SR-08 ladder closed
        // forever (fanLevel_ stays 0 -> IsAtSceneCeiling() false -> thermal cap pending). After
        // LINKAGE_FAN_HDI_UNAVAILABLE_MAX consecutive misses the feature closes like any other
        // dead exit and frequency protection resumes.
        unavailableCount_++;
        if (unavailableCount_ < LINKAGE_FAN_HDI_UNAVAILABLE_MAX) {
            pendingDuty_ = duty;
            pendingRetryAtMs_ = now + LINKAGE_FAN_HDI_RETRY_MS;
            return LINKAGE_FAN_HDI_UNAVAILABLE;
        }
        DisableLocked("fan hdi unavailable too long");
        pendingDuty_ = -1;
        pendingRetryAtMs_ = 0;
        return E_INNER_ERR_THERMAL;
    }
    if (ret == LINKAGE_FAN_HDI_NOT_SUPPORT) {
        DisableLocked("fan hdi not supported");
        return E_INNER_ERR_THERMAL;
    }
    // AR-33: a real write/IPC failure closes the feature and falls back to frequency-only
    // protection. No retry loop here: retrying a dead exit would only spam the log.
    DisableLocked("fan hdi write failed");
    return E_INNER_ERR_THERMAL;
}

int32_t FanSpeedArbiter::Submit(int32_t duty, int64_t now)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (config_ == nullptr || !config_->fanValid || !config_->fanEnable || disabled_) {
            return E_INNER_ERR_THERMAL;
        }
        if (config_->fanOwner == "kernel") {
            // The kernel cooling device owns the node: user space only observes, never writes.
            return ERR_OK;
        }
    }
    const int32_t clamped = std::min<int32_t>(std::max<int32_t>(duty, 0), LINKAGE_FAN_DUTY_MAX);
    return WriteViaHdi(clamped, now);
}

bool FanSpeedArbiter::HasPendingDuty(int64_t now) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return !disabled_ && pendingDuty_ >= 0 && now >= pendingRetryAtMs_;
}

int32_t FanSpeedArbiter::PendingDuty() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return pendingDuty_;
}

void FanSpeedArbiter::SetMeasuredRpm(int32_t rpm, int64_t now)
{
    std::lock_guard<std::mutex> lock(mutex_);
    measuredRpm_ = rpm;
    measuredRpmMs_ = now;
}

void FanSpeedArbiter::ProcessVerify(int64_t now)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifyPending_ || now < verifyAtMs_ || config_ == nullptr) {
        return;
    }
    // AR-31 readback must be a POST-write sample. If the cached rpm predates the last PWM write
    // (slow or stalled sensor report), defer instead of judging a stall from an old level's rpm;
    // a residual high rpm must likewise not mask a real stall. A fan that never reported
    // (measuredRpm_ < 0) falls through to the open-loop branch below, never deferring forever.
    if (measuredRpm_ >= 0 && measuredRpmMs_ < submittedAtMs_) {
        verifyAtMs_ = now + config_->fanVerifyDelayMs;
        return;
    }
    verifyPending_ = false;
    verifyCount_++;

    const int32_t expected = RpmOfLocked(submittedLevel_);
    if (expected <= 0 || measuredRpm_ < 0) {
        // AR-31: no rpm signal (curve without rpm, or fan without tachometer) = OPEN LOOP.
        // Writing still happens; a fault must never be fabricated from a missing signal.
        openLoop_ = true;
        return;
    }
    openLoop_ = false;
    if (submittedLevel_ < STALL_MIN_LEVEL) {
        stallCount_ = 0;
        return;
    }
    // Stall: measured rpm below the configured fraction of the expected rpm.
    const bool stall = static_cast<int64_t>(measuredRpm_) * 100 <
        static_cast<int64_t>(expected) * config_->fanStallRatioPercent;
    if (!stall) {
        HandleHealthyLocked();
        return;
    }
    HandleStallLocked(now, expected);
}

void FanSpeedArbiter::HandleHealthyLocked()
{
    stallCount_ = 0;
    retried_ = false;
    if (!failed_) {
        return;
    }
    recoverCount_++;
    if (recoverCount_ < RECOVER_CYCLES) {
        return;
    }
    failed_ = false;
    recoverCount_ = 0;
    THERMAL_HILOGI(COMP_SVC, "linkage: fan recovered, compensation exited");
}

void FanSpeedArbiter::HandleStallLocked(int64_t now, int32_t expected)
{
    stallCount_++;
    if (stallCount_ == 1 && !retried_) {
        RetryAboveStallLocked(now);
        return;
    }
    if (stallCount_ < 2 || failed_) {
        return;
    }
    // AR-32: retry still failed -> fan failed. Lower the alarm line by one level (consumed as an
    // equivalent temperature rise in LevelDecision) and raise the fault event once.
    failed_ = true;
    recoverCount_ = 0;
    faultPending_ = true;
    faultInfo_ = "fan stall: level=" + std::to_string(submittedLevel_) +
        " rpm=" + std::to_string(measuredRpm_) + " expected=" + std::to_string(expected);
    THERMAL_HILOGE(COMP_SVC, "linkage: %{public}s, compensation active", faultInfo_.c_str());
}

void FanSpeedArbiter::RetryAboveStallLocked(int64_t now)
{
    // AR-31: bump one level and retry once (blow off dust / cross the dead point).
    retried_ = true;
    retryCount_++;
    fanLevel_ = std::min<uint32_t>(submittedLevel_ + 1, LINKAGE_LEVEL_MAX);
    lastStepMs_ = now;
    int32_t duty = DutyOfLocked(fanLevel_);
    if (duty > 0 && duty < config_->fanStartDuty) {
        duty = config_->fanStartDuty;
    }
    THERMAL_HILOGW(COMP_SVC, "linkage: fan stall suspected, retry one level up to %{public}u", fanLevel_);
    // Defer the retry write to the worker's pending-submit branch (under submitMutex_): this state
    // machine stays pure memory, every hardware write goes through Submit/WriteViaHdi.
    pendingDuty_ = std::min<int32_t>(duty, LINKAGE_FAN_DUTY_MAX);
    pendingRetryAtMs_ = now;
}

int32_t FanSpeedArbiter::GetCompensationTempMilli() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!failed_ || config_ == nullptr) {
        return 0;
    }
    // One alarm level is approximated by one hysteresis band (default 5C): the decision reads the
    // device hotter by that amount, so every threshold effectively drops one level.
    return config_->fanDownHystMilli;
}

bool FanSpeedArbiter::IsFailed() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return failed_;
}

bool FanSpeedArbiter::IsOpenLoop() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return openLoop_;
}

bool FanSpeedArbiter::IsAtSceneCeiling(const FanScene& scene) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_ == nullptr || !config_->fanValid || !config_->fanEnable || disabled_ || failed_) {
        // No usable fan: the ladder treats this as "already at the top" so frequency protection
        // is never gated behind a fan that cannot spin (design doc 4.4.1).
        return true;
    }
    return fanLevel_ >= MaxLevelOfSceneLocked(scene, lastLevel_);
}

bool FanSpeedArbiter::ConsumeFaultEvent(std::string& info)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!faultPending_) {
        return false;
    }
    faultPending_ = false;
    info = faultInfo_;
    return true;
}

void FanSpeedArbiter::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    fanLevel_ = 0;
    lastStepMs_ = 0;
    riseHold_ = 0;
    dropHold_ = 0;
    lastLevel_ = 0;
    submittedDuty_ = -1;
    submittedLevel_ = 0;
    submittedAtMs_ = 0;
    verifyAtMs_ = 0;
    verifyPending_ = false;
    pendingDuty_ = -1;
    pendingRetryAtMs_ = 0;
    unavailableCount_ = 0;
    retried_ = false;
    stallCount_ = 0;
    recoverCount_ = 0;
    measuredRpm_ = -1;
    measuredRpmMs_ = 0;
    openLoop_ = false;
    failed_ = false;
    faultPending_ = false;
    faultInfo_.clear();
    disabled_ = false;
    disableReason_.clear();
    defaultCurveUsed_ = false;
    writeCount_ = 0;
    verifyCount_ = 0;
    retryCount_ = 0;
}

uint32_t FanSpeedArbiter::GetFanLevel() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return fanLevel_;
}

int32_t FanSpeedArbiter::GetSubmittedDuty() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return submittedDuty_;
}

void FanSpeedArbiter::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("  fanSpeed: level=").append(std::to_string(fanLevel_));
    result.append(" submittedDuty=").append(std::to_string(submittedDuty_));
    result.append(" writes=").append(std::to_string(writeCount_));
    result.append(" verifies=").append(std::to_string(verifyCount_)).append("\n");
    result.append("  fanSpeed: rpm=").append(std::to_string(measuredRpm_));
    result.append(" openLoop=").append(openLoop_ ? "yes" : "no");
    result.append(" failed=").append(failed_ ? "yes" : "no");
    result.append(" stallCount=").append(std::to_string(stallCount_));
    result.append(" retries=").append(std::to_string(retryCount_)).append("\n");
    result.append("  fanSpeed: disabled=").append(disabled_ ? "yes" : "no");
    result.append(" unavailable=").append(std::to_string(unavailableCount_));
    if (disabled_) {
        result.append(" reason=").append(disableReason_);
    }
    result.append(" defaultCurveUsed=").append(defaultCurveUsed_ ? "yes" : "no");
    result.append(" verifyPending=").append(verifyPending_ ? "yes" : "no");
    result.append(" pendingDuty=").append(std::to_string(pendingDuty_)).append("\n");
}
} // namespace PowerMgr
} // namespace OHOS
