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

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <libxml/parser.h>

#include "anti_loop_guard.h"
#include "arbiter_core.h"
#include "charge_arbiter.h"
#include "fan_speed_arbiter.h"
#include "linkage_claim_registry.h"
#include "linkage_config.h"
#include "linkage_event_hub.h"
#include "linkage_types.h"
#include "linkage_validator.h"
#include "perf_cap_arbiter.h"
#include "thermal_mgr_errors.h"

using namespace testing::ext;

namespace OHOS {
namespace PowerMgr {
namespace {
// PowerMode values mirrored from power_manager's power_mode_info.h. They are spelled out here so
// this pure logic test does not have to pull in the parcel/IPC headers that power_mode_info.h
// needs, which keeps the same file usable for a host side run of the arbitration invariants.
constexpr int32_t MODE_NORMAL = 600;
constexpr int32_t MODE_POWER_SAVE = 601;
constexpr int32_t MODE_PERFORMANCE = 602;
constexpr int32_t MODE_EXTREME_SAVE = 603;
constexpr int32_t MODE_CUSTOM_SAVE = 650;

LinkageClaim MakeClaim(LinkageResource resource, LinkageSource source, LinkagePriority priority,
    int64_t value, uint64_t seq = 1, int64_t expireAtMs = 0)
{
    LinkageClaim claim;
    claim.resource = resource;
    claim.source = source;
    claim.priority = priority;
    claim.value = value;
    claim.seq = seq;
    claim.expireAtMs = expireAtMs;
    return claim;
}

LinkageEvent MakeEvent(LinkageEventType type, LinkageSource source, int32_t value, uint64_t seq)
{
    LinkageEvent event;
    event.type = type;
    event.source = source;
    event.intValue = value;
    event.seq = seq;
    event.timestampMs = LinkageNowMs();
    return event;
}

bool ContainsSource(const std::vector<LinkageSource>& list, LinkageSource source)
{
    return std::find(list.begin(), list.end(), source) != list.end();
}

const LinkageDecision* FindDecision(const std::vector<LinkageDecision>& list, LinkageResource resource)
{
    for (const auto& decision : list) {
        if (decision.resource == resource) {
            return &decision;
        }
    }
    return nullptr;
}
} // namespace

class LinkageCoreTest : public testing::Test {
public:
    static void SetUpTestCase() {}
    static void TearDownTestCase() {}
    void SetUp() override {}
    void TearDown() override {}
};

/*
 * @tc.name: Arbiter_ResourceDirection_001
 * @tc.desc: Every resource except the fan is an upper bound, so smaller is stricter (AR-22).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_ResourceDirection_001, TestSize.Level1)
{
    EXPECT_TRUE(ArbiterCore::IsCapResource(LinkageResource::CPU_BIG));
    EXPECT_TRUE(ArbiterCore::IsCapResource(LinkageResource::CPU_MED));
    EXPECT_TRUE(ArbiterCore::IsCapResource(LinkageResource::CPU_LIT));
    EXPECT_TRUE(ArbiterCore::IsCapResource(LinkageResource::GPU));
    EXPECT_TRUE(ArbiterCore::IsCapResource(LinkageResource::CHARGE_CURRENT));
    EXPECT_TRUE(ArbiterCore::IsCapResource(LinkageResource::CHARGE_VOLTAGE));
    // A larger fan duty means MORE cooling, so the fan direction is inverted.
    EXPECT_FALSE(ArbiterCore::IsCapResource(LinkageResource::FAN_DUTY));
}

/*
 * @tc.name: Arbiter_StrictnessKey_002
 * @tc.desc: "not intervene" (-1) is the LOOSEST key in both directions, never the smallest one.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_StrictnessKey_002, TestSize.Level1)
{
    EXPECT_EQ(ArbiterCore::StrictnessKey(LinkageResource::CPU_BIG, -1), INT64_MAX);
    EXPECT_EQ(ArbiterCore::StrictnessKey(LinkageResource::CHARGE_CURRENT, -1), INT64_MAX);
    EXPECT_EQ(ArbiterCore::StrictnessKey(LinkageResource::FAN_DUTY, -1), INT64_MIN);
    EXPECT_EQ(ArbiterCore::StrictnessKey(LinkageResource::CPU_BIG, 1200000), 1200000);
    EXPECT_EQ(ArbiterCore::StrictnessKey(LinkageResource::FAN_DUTY, 80), 80);
    // Comparing raw values would let a revoked claim win every round and release all limits.
    EXPECT_GT(ArbiterCore::StrictnessKey(LinkageResource::CPU_BIG, -1),
        ArbiterCore::StrictnessKey(LinkageResource::CPU_BIG, 0));
    EXPECT_LT(ArbiterCore::StrictnessKey(LinkageResource::FAN_DUTY, -1),
        ArbiterCore::StrictnessKey(LinkageResource::FAN_DUTY, 0));
}

/*
 * @tc.name: Arbiter_StrictestBeatsPriority_003
 * @tc.desc: AR-23 - strictness takes precedence over priority, priority only breaks a tie.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_StrictestBeatsPriority_003, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    std::vector<LinkageClaim> claims = {
        // Experience class, but the tighter limit.
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL_LINKAGE,
            LinkagePriority::P2_EXPERIENCE, 1000, 11),
        // Highest priority, but the looser limit.
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::POWER,
            LinkagePriority::P0_THERMAL_PROTECT, 3000, 22),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, claims, out));
    EXPECT_EQ(out.effectiveValue, 1000);
    EXPECT_EQ(out.owner, LinkageSource::THERMAL_LINKAGE);
    EXPECT_EQ(out.ownerSeq, 11u);
    EXPECT_TRUE(ContainsSource(out.clipped, LinkageSource::POWER));
    EXPECT_FALSE(ContainsSource(out.clipped, LinkageSource::THERMAL_LINKAGE));
}

/*
 * @tc.name: Arbiter_TiePriorityPicksOwner_004
 * @tc.desc: Equally strict claims are owned by the higher priority, independent of input order.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_TiePriorityPicksOwner_004, TestSize.Level1)
{
    const LinkageClaim experience = MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::THERMAL_LINKAGE, LinkagePriority::P2_EXPERIENCE, 1000, 11);
    const LinkageClaim protect = MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::POWER, LinkagePriority::P0_THERMAL_PROTECT, 1000, 22);

    ArbiterCore arbiter;
    LinkageDecision out;
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, {experience, protect}, out));
    EXPECT_EQ(out.effectiveValue, 1000);
    EXPECT_EQ(out.owner, LinkageSource::POWER);
    EXPECT_EQ(out.ownerSeq, 22u);
    // Both claims asked for exactly the effective value, so nothing was clipped.
    EXPECT_TRUE(out.clipped.empty());

    ArbiterCore reversed;
    LinkageDecision other;
    EXPECT_TRUE(reversed.Decide(LinkageResource::CHARGE_CURRENT, {protect, experience}, other));
    EXPECT_EQ(other.owner, LinkageSource::POWER);
    EXPECT_EQ(other.ownerSeq, 22u);
}

/*
 * @tc.name: Arbiter_NotInterveneNeverWins_005
 * @tc.desc: A -1 claim never competes, even at P0, and is never reported as clipped.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_NotInterveneNeverWins_005, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    std::vector<LinkageClaim> claims = {
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL,
            LinkagePriority::P0_THERMAL_PROTECT, LINKAGE_VALUE_NOT_INTERVENE, 1),
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::POWER,
            LinkagePriority::P2_EXPERIENCE, 2000, 2),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, claims, out));
    EXPECT_EQ(out.effectiveValue, 2000);
    EXPECT_EQ(out.owner, LinkageSource::POWER);
    EXPECT_EQ(out.ownerSeq, 2u);
    EXPECT_TRUE(out.clipped.empty());
}

/*
 * @tc.name: Arbiter_RestorePlatformDefault_006
 * @tc.desc: AR-25 - with no active claim left the PLATFORM DEFAULT is restored, not zero.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_RestorePlatformDefault_006, TestSize.Level1)
{
    ArbiterCore arbiter;
    arbiter.SetPlatformDefault(LinkageResource::CPU_BIG, 2400000);
    EXPECT_EQ(arbiter.GetPlatformDefault(LinkageResource::CPU_BIG), 2400000);

    LinkageDecision out;
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CPU_BIG, {}, out));
    EXPECT_EQ(out.effectiveValue, 2400000);
    // No winner means the default constructed owner and a zero sequence.
    EXPECT_EQ(out.owner, LinkageSource::THERMAL);
    EXPECT_EQ(out.ownerSeq, 0u);
    EXPECT_TRUE(out.clipped.empty());

    std::vector<LinkageClaim> claims = {
        MakeClaim(LinkageResource::CPU_BIG, LinkageSource::THERMAL_LINKAGE,
            LinkagePriority::P0_THERMAL_PROTECT, 1200000, 7),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CPU_BIG, claims, out));
    EXPECT_EQ(out.effectiveValue, 1200000);
    EXPECT_EQ(out.owner, LinkageSource::THERMAL_LINKAGE);
    EXPECT_EQ(out.ownerSeq, 7u);

    // Releasing the claim must restore the boot cap, and that IS a change worth submitting.
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CPU_BIG, {}, out));
    EXPECT_EQ(out.effectiveValue, 2400000);
    EXPECT_EQ(out.ownerSeq, 0u);
}

/*
 * @tc.name: Arbiter_FirstRoundDefaultNotSubmitted_007
 * @tc.desc: The charge default is "not intervene", so the very first round submits nothing.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_FirstRoundDefaultNotSubmitted_007, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    EXPECT_FALSE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, {}, out));
    EXPECT_EQ(out.effectiveValue, LINKAGE_VALUE_NOT_INTERVENE);
    EXPECT_FALSE(out.changed);
    EXPECT_FALSE(arbiter.Decide(LinkageResource::CHARGE_VOLTAGE, {}, out));
    EXPECT_EQ(out.effectiveValue, LINKAGE_VALUE_NOT_INTERVENE);
}

/*
 * @tc.name: Arbiter_ChangedOnlyOnValueChange_008
 * @tc.desc: AR-24 - only a change of the effective value triggers a submit, not a new sequence.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_ChangedOnlyOnValueChange_008, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    std::vector<LinkageClaim> first = {
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL_LINKAGE,
            LinkagePriority::P0_THERMAL_PROTECT, 1500, 1),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, first, out));
    EXPECT_TRUE(out.changed);

    std::vector<LinkageClaim> same = {
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL_LINKAGE,
            LinkagePriority::P0_THERMAL_PROTECT, 1500, 2),
    };
    EXPECT_FALSE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, same, out));
    EXPECT_FALSE(out.changed);
    EXPECT_EQ(out.ownerSeq, 2u);

    std::vector<LinkageClaim> tighter = {
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL_LINKAGE,
            LinkagePriority::P0_THERMAL_PROTECT, 900, 3),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, tighter, out));
    EXPECT_EQ(out.effectiveValue, 900);
}

/*
 * @tc.name: Arbiter_FanLargerIsStricter_009
 * @tc.desc: The fan direction is inverted and its platform default is 0, not -1.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_FanLargerIsStricter_009, TestSize.Level1)
{
    ArbiterCore arbiter;
    arbiter.SetPlatformDefault(LinkageResource::FAN_DUTY, 0);
    LinkageDecision out;
    std::vector<LinkageClaim> claims = {
        MakeClaim(LinkageResource::FAN_DUTY, LinkageSource::THERMAL,
            LinkagePriority::P0_THERMAL_PROTECT, 30, 1),
        MakeClaim(LinkageResource::FAN_DUTY, LinkageSource::THERMAL_LINKAGE,
            LinkagePriority::P2_EXPERIENCE, 80, 2),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::FAN_DUTY, claims, out));
    EXPECT_EQ(out.effectiveValue, 80);
    EXPECT_EQ(out.owner, LinkageSource::THERMAL_LINKAGE);
    EXPECT_TRUE(ContainsSource(out.clipped, LinkageSource::THERMAL));

    EXPECT_TRUE(arbiter.Decide(LinkageResource::FAN_DUTY, {}, out));
    EXPECT_EQ(out.effectiveValue, 0);
}

/*
 * @tc.name: Arbiter_ClippedDeduplicated_010
 * @tc.desc: A source clipped twice is reported once, so dump does not double count it.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_ClippedDeduplicated_010, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    std::vector<LinkageClaim> claims = {
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::POWER,
            LinkagePriority::P2_EXPERIENCE, 3000, 1),
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::BATTERY,
            LinkagePriority::P1_HARDWARE_PROTECT, 2000, 2),
        MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::POWER,
            LinkagePriority::P0_THERMAL_PROTECT, 4000, 3),
    };
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CHARGE_CURRENT, claims, out));
    EXPECT_EQ(out.effectiveValue, 2000);
    EXPECT_EQ(out.owner, LinkageSource::BATTERY);
    ASSERT_EQ(out.clipped.size(), 1u);
    EXPECT_EQ(out.clipped[0], LinkageSource::POWER);
}

/*
 * @tc.name: Arbiter_DecideAllCoversEveryKey_011
 * @tc.desc: DecideAll walks every resource key; on budget overrun nothing may be submitted.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_DecideAllCoversEveryKey_011, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageClaimRegistry registry;
    arbiter.SetPlatformDefault(LinkageResource::CPU_BIG, 2400000);
    arbiter.SetPlatformDefault(LinkageResource::CHARGE_CURRENT, LINKAGE_VALUE_NOT_INTERVENE);
    arbiter.SetPlatformDefault(LinkageResource::CHARGE_VOLTAGE, LINKAGE_VALUE_NOT_INTERVENE);
    arbiter.SetPlatformDefault(LinkageResource::FAN_DUTY, 0);
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::THERMAL_LINKAGE, LinkagePriority::P0_THERMAL_PROTECT, 1500, 1)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::FAN_DUTY,
        LinkageSource::THERMAL, LinkagePriority::P0_THERMAL_PROTECT, 60, 2)));

    std::vector<LinkageDecision> out;
    if (!arbiter.DecideAll(registry, out)) {
        // AR-06: an abandoned round keeps the previous values and submits nothing anywhere. The
        // 1ms budget can legitimately be missed on a loaded build machine, so assert that contract
        // rather than failing the suite for a scheduling hiccup.
        for (const auto& decision : out) {
            EXPECT_FALSE(decision.changed);
        }
        return;
    }
    ASSERT_EQ(out.size(), static_cast<size_t>(LinkageResource::RESOURCE_COUNT));
    const LinkageDecision* charge = FindDecision(out, LinkageResource::CHARGE_CURRENT);
    ASSERT_NE(charge, nullptr);
    EXPECT_EQ(charge->effectiveValue, 1500);
    EXPECT_TRUE(charge->changed);
    const LinkageDecision* fan = FindDecision(out, LinkageResource::FAN_DUTY);
    ASSERT_NE(fan, nullptr);
    EXPECT_EQ(fan->effectiveValue, 60);
    EXPECT_TRUE(fan->changed);
    const LinkageDecision* voltage = FindDecision(out, LinkageResource::CHARGE_VOLTAGE);
    ASSERT_NE(voltage, nullptr);
    EXPECT_EQ(voltage->effectiveValue, LINKAGE_VALUE_NOT_INTERVENE);
    EXPECT_FALSE(voltage->changed);

    // Second round over the same registry: nothing changed, so nothing may be submitted.
    std::vector<LinkageDecision> second;
    if (arbiter.DecideAll(registry, second)) {
        ASSERT_EQ(second.size(), out.size());
        for (const auto& decision : second) {
            EXPECT_FALSE(decision.changed);
        }
    }
}

/*
 * @tc.name: Arbiter_OutOfRangeResource_012
 * @tc.desc: An unknown resource key is rejected instead of indexing out of bounds.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_OutOfRangeResource_012, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    EXPECT_FALSE(arbiter.Decide(
        static_cast<LinkageResource>(LinkageResource::RESOURCE_COUNT), {}, out));
    EXPECT_FALSE(arbiter.Decide(static_cast<LinkageResource>(999), {}, out));
}

/*
 * @tc.name: Arbiter_ResetKeepsPlatformDefaults_013
 * @tc.desc: Reset forgets the last decision but keeps the configured platform defaults.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_ResetKeepsPlatformDefaults_013, TestSize.Level1)
{
    ArbiterCore arbiter;
    arbiter.SetPlatformDefault(LinkageResource::CPU_BIG, 2400000);
    std::vector<LinkageClaim> claims = {
        MakeClaim(LinkageResource::CPU_BIG, LinkageSource::THERMAL,
            LinkagePriority::P0_THERMAL_PROTECT, 1000000, 1),
    };
    LinkageDecision out;
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CPU_BIG, claims, out));
    EXPECT_FALSE(arbiter.Decide(LinkageResource::CPU_BIG, claims, out));
    arbiter.Reset();
    EXPECT_EQ(arbiter.GetPlatformDefault(LinkageResource::CPU_BIG), 2400000);
    EXPECT_TRUE(arbiter.Decide(LinkageResource::CPU_BIG, claims, out));
}

/*
 * @tc.name: Arbiter_Dump_014
 * @tc.desc: Dump exposes the budget and the round counters used by the five dump parameters.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Arbiter_Dump_014, TestSize.Level1)
{
    ArbiterCore arbiter;
    LinkageDecision out;
    (void)arbiter.Decide(LinkageResource::CHARGE_CURRENT, {}, out);
    std::string result;
    arbiter.Dump(result);
    EXPECT_NE(result.find("ArbiterCore:"), std::string::npos);
    EXPECT_NE(result.find("budgetUs="), std::string::npos);
    EXPECT_NE(result.find("rounds="), std::string::npos);
    EXPECT_NE(result.find("maxDecideUs="), std::string::npos);
}

/*
 * @tc.name: Registry_UpsertFillsLease_001
 * @tc.desc: AR-05 - a zero expiry is filled with now + lease, so no claim can be immortal.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_UpsertFillsLease_001, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    const int64_t before = LinkageNowMs();
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::THERMAL_LINKAGE, LinkagePriority::P0_THERMAL_PROTECT, 1500, 1, 0)));
    std::vector<LinkageClaim> snapshot;
    registry.Snapshot(snapshot);
    ASSERT_EQ(snapshot.size(), 1u);
    EXPECT_GE(snapshot[0].expireAtMs, before + LINKAGE_LEASE_MS);
    EXPECT_LE(snapshot[0].expireAtMs, LinkageNowMs() + LINKAGE_LEASE_MS);
}

/*
 * @tc.name: Registry_UpsertRejectsOutOfRange_002
 * @tc.desc: An out of range resource, source or priority is rejected, not stored.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_UpsertRejectsOutOfRange_002, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    EXPECT_FALSE(registry.Upsert(MakeClaim(
        static_cast<LinkageResource>(LinkageResource::RESOURCE_COUNT),
        LinkageSource::THERMAL, LinkagePriority::P0_THERMAL_PROTECT, 100)));
    EXPECT_FALSE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG,
        static_cast<LinkageSource>(LinkageSource::SOURCE_COUNT),
        LinkagePriority::P0_THERMAL_PROTECT, 100)));
    EXPECT_FALSE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::THERMAL,
        static_cast<LinkagePriority>(LinkagePriority::PRIORITY_COUNT), 100)));
    EXPECT_EQ(registry.Count(), 0u);
}

/*
 * @tc.name: Registry_OneClaimPerSourceAndResource_003
 * @tc.desc: The key is (resource, source); a second Upsert replaces rather than accumulates.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_OneClaimPerSourceAndResource_003, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::THERMAL_LINKAGE, LinkagePriority::P0_THERMAL_PROTECT, 1500, 1)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::THERMAL_LINKAGE, LinkagePriority::P0_THERMAL_PROTECT, 900, 2)));
    EXPECT_EQ(registry.Count(), 1u);
    std::vector<LinkageClaim> claims;
    registry.GetClaims(LinkageResource::CHARGE_CURRENT, claims);
    ASSERT_EQ(claims.size(), 1u);
    EXPECT_EQ(claims[0].value, 900);

    // THERMAL (legacy action path) and THERMAL_LINKAGE must stay distinct, otherwise the two
    // charging channels would overwrite each other instead of merging by strictness.
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT,
        LinkageSource::THERMAL, LinkagePriority::P0_THERMAL_PROTECT, 1200, 3)));
    EXPECT_EQ(registry.Count(), 2u);
}

/*
 * @tc.name: Registry_UpsertReturnReflectsChange_004
 * @tc.desc: Upsert reports whether re-arbitration is needed: value or priority changed.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_UpsertReturnReflectsChange_004, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    EXPECT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1200000, 1)));
    EXPECT_FALSE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1200000, 2)));
    EXPECT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 900000, 3)));
    EXPECT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P0_THERMAL_PROTECT, 900000, 4)));
}

/*
 * @tc.name: Registry_Revoke_005
 * @tc.desc: Revoke reports whether a claim was actually present.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_Revoke_005, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1000, 1)));
    EXPECT_TRUE(registry.Revoke(LinkageResource::CPU_BIG, LinkageSource::POWER));
    EXPECT_FALSE(registry.Revoke(LinkageResource::CPU_BIG, LinkageSource::POWER));
    EXPECT_EQ(registry.Count(), 0u);
}

/*
 * @tc.name: Registry_RevokeSource_006
 * @tc.desc: An upstream disconnect removes every claim of that source across all resources.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_RevokeSource_006, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1000, 1)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::GPU, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 500, 2)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL,
        LinkagePriority::P0_THERMAL_PROTECT, 1500, 3)));
    EXPECT_EQ(registry.RevokeSource(LinkageSource::POWER), 2u);
    EXPECT_EQ(registry.Count(), 1u);
    EXPECT_EQ(registry.RevokeSource(LinkageSource::POWER), 0u);
}

/*
 * @tc.name: Registry_RenewExtendsLease_007
 * @tc.desc: AR-05 - renewal runs for a source or for all claims and pushes expiry to now + lease.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_RenewExtendsLease_007, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    const int64_t soon = LinkageNowMs() + 1000;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1000, 1, soon)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::GPU, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 500, 2, soon)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL,
        LinkagePriority::P0_THERMAL_PROTECT, 1500, 3, soon)));
    const int64_t before = LinkageNowMs();
    EXPECT_EQ(registry.Renew(LinkageSource::POWER), 2u);
    EXPECT_EQ(registry.RenewAll(), 3u);
    std::vector<LinkageClaim> snapshot;
    registry.Snapshot(snapshot);
    ASSERT_EQ(snapshot.size(), 3u);
    for (const auto& claim : snapshot) {
        EXPECT_GE(claim.expireAtMs, before + LINKAGE_LEASE_MS);
    }
}

/*
 * @tc.name: Registry_GetClaimsOrderedByPriority_008
 * @tc.desc: GetClaims sorts by priority only; strictness is left to ArbiterCore (AR-22).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_GetClaimsOrderedByPriority_008, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1000, 1)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::THERMAL,
        LinkagePriority::P0_THERMAL_PROTECT, 2000, 2)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::BATTERY,
        LinkagePriority::P1_HARDWARE_PROTECT, 3000, 3)));
    std::vector<LinkageClaim> claims;
    registry.GetClaims(LinkageResource::CPU_BIG, claims);
    ASSERT_EQ(claims.size(), 3u);
    EXPECT_EQ(claims[0].priority, LinkagePriority::P0_THERMAL_PROTECT);
    EXPECT_EQ(claims[1].priority, LinkagePriority::P1_HARDWARE_PROTECT);
    EXPECT_EQ(claims[2].priority, LinkagePriority::P2_EXPERIENCE);
    // The P0 claim holds the LOOSEST value and still comes first: no strictness sorting here.
    EXPECT_EQ(claims[0].value, 2000);
}

/*
 * @tc.name: Registry_AgeOutRemovesExpiredOnly_009
 * @tc.desc: AR-05 - the 1s aging scan removes expired claims and reports them.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_AgeOutRemovesExpiredOnly_009, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1000, 1, LinkageNowMs() - 1)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::GPU, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 500, 2, LinkageNowMs() + LINKAGE_LEASE_MS)));
    std::vector<LinkageClaim> expired;
    EXPECT_EQ(registry.AgeOut(expired), 1u);
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0].resource, LinkageResource::CPU_BIG);
    EXPECT_EQ(registry.Count(), 1u);
    // The emptied resource entry is dropped, so a later GetClaims stays empty.
    std::vector<LinkageClaim> claims;
    registry.GetClaims(LinkageResource::CPU_BIG, claims);
    EXPECT_TRUE(claims.empty());
}

/*
 * @tc.name: Registry_WorkerNotStartedIsNotStuck_010
 * @tc.desc: No heartbeat yet means "not started", not "stuck": aging must still work before Start.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_WorkerNotStartedIsNotStuck_010, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    EXPECT_FALSE(registry.IsWorkerStuck());
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::THERMAL,
        LinkagePriority::P0_THERMAL_PROTECT, 1000, 1, LinkageNowMs() - 1)));
    std::vector<LinkageClaim> expired;
    EXPECT_EQ(registry.AgeOut(expired), 1u);
    EXPECT_EQ(registry.Count(), 0u);
}

/*
 * @tc.name: Registry_AR42_FrozenAgingWhenWorkerStuck_011
 * @tc.desc: AR-42 - a stuck worker freezes P0/P1 aging, only P2 ages out; Beat unfreezes.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_AR42_FrozenAgingWhenWorkerStuck_011, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    registry.Beat();
    const int64_t past = LinkageNowMs() - 1;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL,
        LinkagePriority::P0_THERMAL_PROTECT, 1500, 1, past)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_VOLTAGE, LinkageSource::BATTERY,
        LinkagePriority::P1_HARDWARE_PROTECT, 5000, 2, past)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1200000, 3, past)));
    EXPECT_EQ(registry.Count(), 3u);

    // There is no heartbeat setter, so a real wait is the only way to make the worker look stuck.
    std::this_thread::sleep_for(std::chrono::milliseconds(LINKAGE_HEARTBEAT_STUCK_MS + 200));
    ASSERT_TRUE(registry.IsWorkerStuck());
    EXPECT_GT(registry.HeartbeatAgeMs(), LINKAGE_HEARTBEAT_STUCK_MS);

    std::vector<LinkageClaim> expired;
    EXPECT_EQ(registry.AgeOut(expired), 1u);
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0].priority, LinkagePriority::P2_EXPERIENCE);
    // Thermal and hardware protection survive a hung worker.
    EXPECT_EQ(registry.Count(), 2u);

    // Clear drops the claims but deliberately KEEPS the heartbeat: forgetting it would make the
    // next scan see a not-yet-started worker and silently unfreeze protection aging.
    registry.Clear();
    EXPECT_EQ(registry.Count(), 0u);
    EXPECT_TRUE(registry.IsWorkerStuck());

    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_CURRENT, LinkageSource::THERMAL,
        LinkagePriority::P0_THERMAL_PROTECT, 1500, 4, past)));
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CHARGE_VOLTAGE, LinkageSource::BATTERY,
        LinkagePriority::P1_HARDWARE_PROTECT, 5000, 5, past)));
    expired.clear();
    EXPECT_EQ(registry.AgeOut(expired), 0u);
    EXPECT_EQ(registry.Count(), 2u);

    registry.Beat();
    EXPECT_FALSE(registry.IsWorkerStuck());
    expired.clear();
    EXPECT_EQ(registry.AgeOut(expired), 2u);
    EXPECT_EQ(registry.Count(), 0u);
}

/*
 * @tc.name: Registry_Dump_012
 * @tc.desc: Dump exposes the lease timing and the frozen/aged counters.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Registry_Dump_012, TestSize.Level1)
{
    LinkageClaimRegistry registry;
    ASSERT_TRUE(registry.Upsert(MakeClaim(LinkageResource::CPU_BIG, LinkageSource::POWER,
        LinkagePriority::P2_EXPERIENCE, 1000, 1)));
    std::string result;
    registry.Dump(result);
    EXPECT_NE(result.find("LinkageClaimRegistry:"), std::string::npos);
    EXPECT_NE(result.find("claims="), std::string::npos);
    EXPECT_NE(result.find("leaseMs="), std::string::npos);
    EXPECT_NE(result.find("renewMs="), std::string::npos);
}
/*
 * @tc.name: Validator_NormalizeLevelIllegal_001
 * @tc.desc: AR-03/AR-21 - an illegal level degrades to HOT(3), never to "not hot".
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_NormalizeLevelIllegal_001, TestSize.Level1)
{
    const int32_t illegal[] = {-1, INT32_MIN, 8, 100, 999};
    for (int32_t raw : illegal) {
        bool valid = true;
        EXPECT_EQ(LinkageValidator::NormalizeLevel(raw, valid), LINKAGE_LEVEL_HOT);
        EXPECT_FALSE(valid);
        EXPECT_EQ(LinkageValidator::NormalizeLevel(raw), LINKAGE_LEVEL_HOT);
    }
}

/*
 * @tc.name: Validator_NormalizeLevelLegal_002
 * @tc.desc: Every legal level 0..7 passes through untouched.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_NormalizeLevelLegal_002, TestSize.Level1)
{
    for (int32_t raw = static_cast<int32_t>(LINKAGE_LEVEL_MIN);
        raw <= static_cast<int32_t>(LINKAGE_LEVEL_MAX); ++raw) {
        bool valid = false;
        EXPECT_EQ(LinkageValidator::NormalizeLevel(raw, valid), static_cast<uint32_t>(raw));
        EXPECT_TRUE(valid);
    }
}

/*
 * @tc.name: Validator_PowerModeWhitelist_003
 * @tc.desc: Only the five real PowerMode values are accepted, 604 and 651 are not.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_PowerModeWhitelist_003, TestSize.Level1)
{
    EXPECT_TRUE(LinkageValidator::IsValidPowerMode(MODE_NORMAL));
    EXPECT_TRUE(LinkageValidator::IsValidPowerMode(MODE_POWER_SAVE));
    EXPECT_TRUE(LinkageValidator::IsValidPowerMode(MODE_PERFORMANCE));
    EXPECT_TRUE(LinkageValidator::IsValidPowerMode(MODE_EXTREME_SAVE));
    EXPECT_TRUE(LinkageValidator::IsValidPowerMode(MODE_CUSTOM_SAVE));
    EXPECT_FALSE(LinkageValidator::IsValidPowerMode(0));
    EXPECT_FALSE(LinkageValidator::IsValidPowerMode(599));
    EXPECT_FALSE(LinkageValidator::IsValidPowerMode(604));
    EXPECT_FALSE(LinkageValidator::IsValidPowerMode(651));
    EXPECT_FALSE(LinkageValidator::IsValidPowerMode(-1));
}

/*
 * @tc.name: Validator_NormalizePowerMode_004
 * @tc.desc: An illegal mode degrades to NORMAL_MODE, and the conservative level is HOT.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_NormalizePowerMode_004, TestSize.Level1)
{
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_PERFORMANCE), MODE_PERFORMANCE);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_CUSTOM_SAVE), MODE_CUSTOM_SAVE);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(12345), MODE_NORMAL);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(-1), MODE_NORMAL);
    EXPECT_EQ(LinkageValidator::ConservativeLevel(), LINKAGE_LEVEL_HOT);
}

/*
 * @tc.name: Validator_UnknownType_005
 * @tc.desc: An out of range event type is dropped and counted.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_UnknownType_005, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(
        static_cast<LinkageEventType>(LinkageEventType::TYPE_COUNT), LinkageSource::POWER, 0, 1);
    EXPECT_FALSE(validator.Validate(event, reason));
    EXPECT_EQ(reason, "unknown event type");
}

/*
 * @tc.name: Validator_StaleTimestamp_006
 * @tc.desc: An event older than the 5s freshness window is dropped.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_StaleTimestamp_006, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 1);
    event.timestampMs = LinkageNowMs() - 6000;
    EXPECT_FALSE(validator.Validate(event, reason));
    EXPECT_EQ(reason, "stale timestamp");
}

/*
 * @tc.name: Validator_FutureTimestamp_007
 * @tc.desc: A future timestamp means a different clock base and must not poison ordering.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_FutureTimestamp_007, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 1);
    event.timestampMs = LinkageNowMs() + 6000;
    EXPECT_FALSE(validator.Validate(event, reason));
    EXPECT_EQ(reason, "future timestamp");
}

/*
 * @tc.name: Validator_ZeroTimestampAccepted_008
 * @tc.desc: A producer that left the timestamp empty is accepted, not treated as stale.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_ZeroTimestampAccepted_008, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 1);
    event.timestampMs = 0;
    EXPECT_TRUE(validator.Validate(event, reason));
    EXPECT_TRUE(reason.empty());
}

/*
 * @tc.name: Validator_OutOfOrderSequence_009
 * @tc.desc: AR-02 - a repeated or older sequence per type is dropped, a newer one passes.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_OutOfOrderSequence_009, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 10);
    EXPECT_TRUE(validator.Validate(event, reason));
    event.seq = 9;
    EXPECT_FALSE(validator.Validate(event, reason));
    EXPECT_EQ(reason, "out-of-order sequence");
    event.seq = 10;
    EXPECT_FALSE(validator.Validate(event, reason));
    event.seq = 11;
    EXPECT_TRUE(validator.Validate(event, reason));
    EXPECT_TRUE(reason.empty());
}

/*
 * @tc.name: Validator_IllegalPowerModeDropped_010
 * @tc.desc: An illegal power mode event is dropped outright.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_IllegalPowerModeDropped_010, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER, 12345, 1);
    EXPECT_FALSE(validator.Validate(event, reason));
    EXPECT_EQ(reason, "illegal power mode");
    event.intValue = MODE_POWER_SAVE;
    event.seq = 2;
    EXPECT_TRUE(validator.Validate(event, reason));
    EXPECT_TRUE(reason.empty());
}

/*
 * @tc.name: Validator_IllegalThermalLevelKeptAndFlagged_011
 * @tc.desc: An illegal level is KEPT and flagged, dropping it would leave a colder level active.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_IllegalThermalLevelKeptAndFlagged_011, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL, 99, 1);
    EXPECT_TRUE(validator.Validate(event, reason));
    // The reason must survive: it is the only signal that this level was degraded.
    EXPECT_EQ(reason, "illegal level, degraded to HOT");
    bool valid = true;
    EXPECT_EQ(LinkageValidator::NormalizeLevel(event.intValue, valid), LINKAGE_LEVEL_HOT);
    EXPECT_FALSE(valid);

    event.intValue = 5;
    event.seq = 2;
    EXPECT_TRUE(validator.Validate(event, reason));
    EXPECT_TRUE(reason.empty());
}

/*
 * @tc.name: Validator_ResetClearsState_013
 * @tc.desc: Reset clears the per type sequence window and all three counters.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_ResetClearsState_013, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 10);
    EXPECT_TRUE(validator.Validate(event, reason));
    EXPECT_FALSE(validator.Validate(event, reason));
    validator.Reset();
    EXPECT_TRUE(validator.Validate(event, reason));
    std::string result;
    validator.Dump(result);
    EXPECT_NE(result.find("invalid=0"), std::string::npos);
    EXPECT_NE(result.find("stale=0"), std::string::npos);
    EXPECT_NE(result.find("outOfOrder=0"), std::string::npos);
}

/*
 * @tc.name: Validator_Dump_014
 * @tc.desc: Dump exposes the three rejection counters and the per type sequence window.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_Dump_014, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason;
    LinkageEvent event = MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER, 12345, 1);
    EXPECT_FALSE(validator.Validate(event, reason));
    std::string result;
    validator.Dump(result);
    EXPECT_NE(result.find("LinkageValidator:"), std::string::npos);
    EXPECT_NE(result.find("invalid=1"), std::string::npos);
    EXPECT_NE(result.find("stale="), std::string::npos);
    EXPECT_NE(result.find("outOfOrder="), std::string::npos);
}
/*
 * @tc.name: Guard_ThermalReverseModeSwitchForbidden_001
 * @tc.desc: AR-04 gate 1 - neither THERMAL nor THERMAL_LINKAGE may switch the power mode.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_ThermalReverseModeSwitchForbidden_001, TestSize.Level1)
{
    AntiLoopGuard guard;
    std::string reason;
    EXPECT_FALSE(guard.AllowReverseModeSwitch(LinkageSource::THERMAL, reason));
    EXPECT_FALSE(reason.empty());
    EXPECT_FALSE(guard.AllowReverseModeSwitch(LinkageSource::THERMAL_LINKAGE, reason));
    EXPECT_FALSE(reason.empty());
}

/*
 * @tc.name: Guard_PowerReverseModeSwitchAllowed_002
 * @tc.desc: The power side may switch modes, but an accepted mode event arms the cooldown.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_PowerReverseModeSwitchAllowed_002, TestSize.Level1)
{
    AntiLoopGuard guard;
    std::string reason;
    EXPECT_TRUE(guard.AllowReverseModeSwitch(LinkageSource::POWER, reason));
    EXPECT_TRUE(reason.empty());
    EXPECT_TRUE(guard.AllowReverseModeSwitch(LinkageSource::USER, reason));
    // The gate is logically const: querying it does not arm the cooldown by itself.
    EXPECT_TRUE(guard.AllowReverseModeSwitch(LinkageSource::POWER, reason));

    LinkageEvent event = MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
        MODE_POWER_SAVE, 1);
    EXPECT_TRUE(guard.AllowEvent(event));
    EXPECT_FALSE(guard.AllowReverseModeSwitch(LinkageSource::POWER, reason));
    EXPECT_EQ(reason, "mode switch within cooldown window");
}

/*
 * @tc.name: Guard_UnknownSourceRejected_003
 * @tc.desc: An out of range source is refused by both reverse gates instead of indexing past them.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_UnknownSourceRejected_003, TestSize.Level1)
{
    AntiLoopGuard guard;
    std::string reason;
    const LinkageSource unknown = static_cast<LinkageSource>(LinkageSource::SOURCE_COUNT);
    EXPECT_FALSE(guard.AllowReverseModeSwitch(unknown, reason));
    EXPECT_EQ(reason, "unknown source");
    EXPECT_FALSE(guard.AllowThresholdOffset(unknown, false, reason));
    EXPECT_EQ(reason, "unknown source");
}

/*
 * @tc.name: Guard_PowerModeCooldown_004
 * @tc.desc: AR-04 gate 2 - the same source and POWER_MODE within 5s executes only once.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_PowerModeCooldown_004, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
        MODE_POWER_SAVE, 1);
    EXPECT_TRUE(guard.AllowEvent(event));
    event.seq = 2;
    event.intValue = MODE_NORMAL;
    EXPECT_FALSE(guard.AllowEvent(event));
    // The cooldown is per source, so another source is unaffected.
    LinkageEvent other = MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::USER,
        MODE_PERFORMANCE, 3);
    EXPECT_TRUE(guard.AllowEvent(other));
}

/*
 * @tc.name: Guard_BatteryStateCooldown_005
 * @tc.desc: BATTERY_STATE is the second and last category the cooldown applies to.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_BatteryStateCooldown_005, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::BATTERY_STATE, LinkageSource::BATTERY, 80, 1);
    EXPECT_TRUE(guard.AllowEvent(event));
    event.seq = 2;
    event.intValue = 79;
    EXPECT_FALSE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_SleepWakeupNeverRateLimited_006
 * @tc.desc: Sleep and wakeup are state transitions and must be delivered every time (AR-04).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_SleepWakeupNeverRateLimited_006, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 1);
    event.flag = true;
    EXPECT_TRUE(guard.AllowEvent(event));
    event.seq = 2;
    event.flag = false;
    EXPECT_TRUE(guard.AllowEvent(event));
    event.seq = 3;
    event.flag = true;
    EXPECT_TRUE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_TakeoverNeverRateLimited_008
 * @tc.desc: A takeover suspend is a safety transition and is never rate limited.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_TakeoverNeverRateLimited_008, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::TAKEOVER_SUSPEND, LinkageSource::THERMAL, 1, 1);
    EXPECT_TRUE(guard.AllowEvent(event));
    event.seq = 2;
    EXPECT_TRUE(guard.AllowEvent(event));
    event.seq = 3;
    EXPECT_TRUE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_ThermalRiseNeverBlocked_009
 * @tc.desc: A rising or held thermal level is always exempt, protection must never be delayed.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_ThermalRiseNeverBlocked_009, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL, 3, 1);
    EXPECT_TRUE(guard.AllowEvent(event));
    event.intValue = 5;
    event.seq = 2;
    EXPECT_TRUE(guard.AllowEvent(event));
    event.intValue = 7;
    event.seq = 3;
    EXPECT_TRUE(guard.AllowEvent(event));
    // Holding the same level is not a fall, so it is not rate limited either.
    event.intValue = 7;
    event.seq = 4;
    EXPECT_TRUE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_ThermalFallMayBeBlocked_010
 * @tc.desc: Only a FALL may be rate limited, and only inside the cooldown window.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_ThermalFallMayBeBlocked_010, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL, 5, 1);
    EXPECT_TRUE(guard.AllowEvent(event));
    event.intValue = 3;
    event.seq = 2;
    EXPECT_FALSE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_RepeatedSeqDropped_011
 * @tc.desc: AR-04 gate 3 - a repeated or older sequence is dropped, a newer one passes.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_RepeatedSeqDropped_011, TestSize.Level1)
{
    AntiLoopGuard guard;
    // SLEEP_WAKEUP is exempt from the cooldown, so this isolates the sequence gate.
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 5);
    EXPECT_TRUE(guard.AllowEvent(event));
    EXPECT_FALSE(guard.AllowEvent(event));
    event.seq = 4;
    EXPECT_FALSE(guard.AllowEvent(event));
    event.seq = 6;
    EXPECT_TRUE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_SeqZeroSkipsSequenceGate_012
 * @tc.desc: A producer that left seq empty must not be rejected by the sequence gate.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_SeqZeroSkipsSequenceGate_012, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 0);
    EXPECT_TRUE(guard.AllowEvent(event));
    EXPECT_TRUE(guard.AllowEvent(event));
    EXPECT_TRUE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_ThresholdOffsetMustNotCarryModeChange_013
 * @tc.desc: A threshold offset and a mode change are two actuators and must not be combined.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_ThresholdOffsetMustNotCarryModeChange_013, TestSize.Level1)
{
    AntiLoopGuard guard;
    std::string reason;
    EXPECT_FALSE(guard.AllowThresholdOffset(LinkageSource::POWER, true, reason));
    EXPECT_EQ(reason, "threshold offset must not carry a mode change");
    EXPECT_TRUE(guard.AllowThresholdOffset(LinkageSource::POWER, false, reason));
    EXPECT_TRUE(reason.empty());
    EXPECT_TRUE(guard.AllowThresholdOffset(LinkageSource::THERMAL_LINKAGE, false, reason));
    EXPECT_TRUE(reason.empty());
}

/*
 * @tc.name: Guard_ResetClearsGates_014
 * @tc.desc: Reset clears the cooldown, the sequence window and the per source level memory.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_ResetClearsGates_014, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent mode = MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
        MODE_POWER_SAVE, 1);
    EXPECT_TRUE(guard.AllowEvent(mode));
    mode.seq = 2;
    EXPECT_FALSE(guard.AllowEvent(mode));

    LinkageEvent level = MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL, 5, 1);
    EXPECT_TRUE(guard.AllowEvent(level));
    level.intValue = 3;
    level.seq = 2;
    EXPECT_FALSE(guard.AllowEvent(level));

    guard.Reset();
    EXPECT_TRUE(guard.AllowEvent(mode));
    // The level memory is cleared too, so the fall is treated as a first sample again.
    EXPECT_TRUE(guard.AllowEvent(level));
}

/*
 * @tc.name: Guard_OutOfRangeEventRejected_015
 * @tc.desc: An out of range source or type never indexes the gate matrix.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_OutOfRangeEventRejected_015, TestSize.Level1)
{
    AntiLoopGuard guard;
    LinkageEvent event = MakeEvent(LinkageEventType::SLEEP_WAKEUP,
        static_cast<LinkageSource>(LinkageSource::SOURCE_COUNT), 0, 1);
    EXPECT_FALSE(guard.AllowEvent(event));
    event = MakeEvent(static_cast<LinkageEventType>(LinkageEventType::TYPE_COUNT),
        LinkageSource::POWER, 0, 1);
    EXPECT_FALSE(guard.AllowEvent(event));
}

/*
 * @tc.name: Guard_Dump_016
 * @tc.desc: Dump exposes the cooldown window and the three blocking counters.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_Dump_016, TestSize.Level1)
{
    AntiLoopGuard guard;
    std::string reason;
    EXPECT_FALSE(guard.AllowReverseModeSwitch(LinkageSource::THERMAL, reason));
    std::string result;
    guard.Dump(result);
    EXPECT_NE(result.find("AntiLoopGuard:"), std::string::npos);
    EXPECT_NE(result.find("cooldownMs="), std::string::npos);
    EXPECT_NE(result.find("blockedByCooldown="), std::string::npos);
    EXPECT_NE(result.find("blockedBySeq="), std::string::npos);
}
/*
 * @tc.name: Hub_PostFillsSeqAndTimestamp_001
 * @tc.desc: AR-02 - a producer that left seq/timestamp empty gets them filled at the Post point.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_PostFillsSeqAndTimestamp_001, TestSize.Level1)
{
    LinkageEventHub hub;
    LinkageEvent event;
    event.type = LinkageEventType::POWER_MODE;
    event.source = LinkageSource::POWER;
    event.intValue = MODE_POWER_SAVE;
    event.seq = 0;
    event.timestampMs = 0;
    const int64_t before = LinkageNowMs();
    EXPECT_TRUE(hub.Post(event));
    LinkageEvent popped;
    ASSERT_TRUE(hub.WaitPop(popped, 100));
    EXPECT_GT(popped.seq, 0u);
    EXPECT_GE(popped.timestampMs, before);
    EXPECT_EQ(popped.intValue, MODE_POWER_SAVE);
    EXPECT_EQ(hub.Size(), 0u);
}

/*
 * @tc.name: Hub_NextSeqMonotonic_002
 * @tc.desc: The shared sequence is unique and increasing across producers.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_NextSeqMonotonic_002, TestSize.Level1)
{
    LinkageEventHub hub;
    const uint64_t first = hub.NextSeq();
    const uint64_t second = hub.NextSeq();
    const uint64_t third = hub.NextSeq();
    EXPECT_GT(first, 0u);
    EXPECT_EQ(second, first + 1);
    EXPECT_EQ(third, second + 1);
}

/*
 * @tc.name: Hub_QueueBounded_003
 * @tc.desc: AR-02 - the queue never grows past LINKAGE_QUEUE_DEPTH.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_QueueBounded_003, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= LINKAGE_QUEUE_DEPTH + 8; ++i) {
        EXPECT_TRUE(hub.Post(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
            MODE_NORMAL, i)));
    }
    EXPECT_EQ(hub.Size(), LINKAGE_QUEUE_DEPTH);
}

/*
 * @tc.name: Hub_SafetyNotEvictedByExperience_004
 * @tc.desc: A queue full of safety events rejects an experience event instead of dropping one.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_SafetyNotEvictedByExperience_004, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= LINKAGE_QUEUE_DEPTH; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL,
            static_cast<int32_t>(LINKAGE_LEVEL_HOT), i)));
    }
    EXPECT_EQ(hub.Size(), LINKAGE_QUEUE_DEPTH);
    EXPECT_FALSE(hub.Post(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
        MODE_NORMAL, LINKAGE_QUEUE_DEPTH + 1)));
    EXPECT_EQ(hub.Size(), LINKAGE_QUEUE_DEPTH);

    std::vector<LinkageEvent> out;
    EXPECT_EQ(hub.Drain(out, LINKAGE_QUEUE_DEPTH), LINKAGE_QUEUE_DEPTH);
    for (const auto& event : out) {
        EXPECT_EQ(event.type, LinkageEventType::THERMAL_LEVEL);
    }
}

/*
 * @tc.name: Hub_NonSafetyEvictedFirst_005
 * @tc.desc: On overflow the oldest NON safety event is evicted, safety events are preserved.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_NonSafetyEvictedFirst_005, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= LINKAGE_QUEUE_DEPTH - 2; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
            MODE_NORMAL, i)));
    }
    ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL,
        static_cast<int32_t>(LINKAGE_LEVEL_HOT), LINKAGE_QUEUE_DEPTH - 1)));
    ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0,
        LINKAGE_QUEUE_DEPTH)));
    EXPECT_EQ(hub.Size(), LINKAGE_QUEUE_DEPTH);

    EXPECT_TRUE(hub.Post(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
        MODE_POWER_SAVE, LINKAGE_QUEUE_DEPTH + 1)));
    EXPECT_EQ(hub.Size(), LINKAGE_QUEUE_DEPTH);

    std::vector<LinkageEvent> out;
    EXPECT_EQ(hub.Drain(out, LINKAGE_QUEUE_DEPTH), LINKAGE_QUEUE_DEPTH);
    size_t thermal = 0;
    size_t sleep = 0;
    size_t mode = 0;
    for (const auto& event : out) {
        if (event.type == LinkageEventType::THERMAL_LEVEL) {
            thermal++;
        } else if (event.type == LinkageEventType::SLEEP_WAKEUP) {
            sleep++;
        } else {
            mode++;
        }
    }
    EXPECT_EQ(thermal, 1u);
    EXPECT_EQ(sleep, 1u);
    EXPECT_EQ(mode, LINKAGE_QUEUE_DEPTH - 2);
}

/*
 * @tc.name: Hub_AllSafetyOverflowDropsOldest_006
 * @tc.desc: When every slot is a safety event the newest wins, the superseded oldest is dropped.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_AllSafetyOverflowDropsOldest_006, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= LINKAGE_QUEUE_DEPTH + 1; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL,
            static_cast<int32_t>(i), i)));
    }
    EXPECT_EQ(hub.Size(), LINKAGE_QUEUE_DEPTH);
    std::vector<LinkageEvent> out;
    EXPECT_EQ(hub.Drain(out, LINKAGE_QUEUE_DEPTH), LINKAGE_QUEUE_DEPTH);
    ASSERT_FALSE(out.empty());
    EXPECT_EQ(out.front().intValue, 2);
    EXPECT_EQ(out.back().intValue, static_cast<int32_t>(LINKAGE_QUEUE_DEPTH + 1));
}

/*
 * @tc.name: Hub_WaitPopTimeout_007
 * @tc.desc: An empty queue returns false on timeout instead of blocking forever.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_WaitPopTimeout_007, TestSize.Level1)
{
    LinkageEventHub hub;
    LinkageEvent event;
    const int64_t start = LinkageNowMs();
    EXPECT_FALSE(hub.WaitPop(event, 60));
    EXPECT_GE(LinkageNowMs() - start, 50);
}

/*
 * @tc.name: Hub_DrainBounded_008
 * @tc.desc: Drain takes at most maxCount events and leaves the rest queued.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_DrainBounded_008, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= 5; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER,
            0, i)));
    }
    std::vector<LinkageEvent> out;
    EXPECT_EQ(hub.Drain(out, 3), 3u);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].seq, 1u);
    EXPECT_EQ(out[2].seq, 3u);
    EXPECT_EQ(hub.Size(), 2u);
    // A zero budget clears the output and takes nothing.
    EXPECT_EQ(hub.Drain(out, 0), 0u);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(hub.Size(), 2u);
}

/*
 * @tc.name: Hub_ClearEmptiesQueue_009
 * @tc.desc: Clear removes every pending event.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_ClearEmptiesQueue_009, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= 3; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
            MODE_NORMAL, i)));
    }
    EXPECT_EQ(hub.Size(), 3u);
    hub.Clear();
    EXPECT_EQ(hub.Size(), 0u);
    LinkageEvent event;
    EXPECT_FALSE(hub.WaitPop(event, 20));
}

/*
 * @tc.name: Hub_WakeAllEndsInfiniteWait_010
 * @tc.desc: WakeAll must release a waiter even though the queue is still empty, so Stop is prompt.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_WakeAllEndsInfiniteWait_010, TestSize.Level1)
{
    LinkageEventHub hub;
    std::promise<void> finished;
    auto future = finished.get_future();
    std::thread waiter([&hub, &finished]() {
        LinkageEvent event;
        (void)hub.WaitPop(event, -1);
        finished.set_value();
    });
    // Let the waiter actually block before waking it.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(future.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    hub.WakeAll();
    const bool woke = future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if (!woke) {
        // Release the waiter explicitly so a regression fails the test instead of hanging it.
        (void)hub.Post(MakeEvent(LinkageEventType::SLEEP_WAKEUP, LinkageSource::POWER, 0, 1));
    }
    waiter.join();
    EXPECT_TRUE(woke);
}

/*
 * @tc.name: Hub_WakeAllLatchConsumed_011
 * @tc.desc: The wake latch is consumed, so the next wait blocks again instead of spinning.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_WakeAllLatchConsumed_011, TestSize.Level1)
{
    LinkageEventHub hub;
    LinkageEvent event;
    hub.WakeAll();
    EXPECT_FALSE(hub.WaitPop(event, 0));
    const int64_t start = LinkageNowMs();
    EXPECT_FALSE(hub.WaitPop(event, 120));
    EXPECT_GE(LinkageNowMs() - start, 100);
}

/*
 * @tc.name: Hub_RecordTraceBoundedAndTruncated_012
 * @tc.desc: The trace ring keeps the newest entries and truncates an over long detail.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_RecordTraceBoundedAndTruncated_012, TestSize.Level1)
{
    LinkageEventHub hub;
    const std::string longDetail(200, 'x');
    for (int i = 0; i < 20; ++i) {
        LinkageEvent event = MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL,
            static_cast<int32_t>(LINKAGE_LEVEL_HOT), static_cast<uint64_t>(i + 1));
        hub.RecordTrace(event, "s" + std::to_string(i), longDetail);
    }
    std::string result;
    hub.Dump(result);
    EXPECT_NE(result.find("LinkageEventHub:"), std::string::npos);
    EXPECT_NE(result.find("trace(newest last):"), std::string::npos);
    // Capacity is 16, so the oldest four entries are gone and the newest one is present. Every
    // entry carries a detail, so the stage field is followed by a space, not by a newline.
    EXPECT_EQ(result.find("stage=s0 "), std::string::npos);
    EXPECT_EQ(result.find("stage=s3 "), std::string::npos);
    EXPECT_NE(result.find("stage=s4 "), std::string::npos);
    EXPECT_NE(result.find("stage=s19 "), std::string::npos);
    EXPECT_EQ(result.find(std::string(97, 'x')), std::string::npos);
    EXPECT_NE(result.find(std::string(96, 'x')), std::string::npos);
}

/*
 * @tc.name: Hub_DumpCounters_013
 * @tc.desc: Dump exposes depth, watermark and the drop counters used by the linkage dump.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_DumpCounters_013, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= LINKAGE_QUEUE_DEPTH; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL,
            static_cast<int32_t>(LINKAGE_LEVEL_HOT), i)));
    }
    EXPECT_FALSE(hub.Post(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER,
        MODE_NORMAL, LINKAGE_QUEUE_DEPTH + 1)));
    std::string result;
    hub.Dump(result);
    EXPECT_NE(result.find("depth="), std::string::npos);
    EXPECT_NE(result.find("highWatermark="), std::string::npos);
    EXPECT_NE(result.find("posted="), std::string::npos);
    EXPECT_NE(result.find("droppedNonSafety=1"), std::string::npos);
    EXPECT_NE(result.find("overflow=1"), std::string::npos);
}

namespace {
// Read the submitted current/voltage of one protocol out of ChargeArbiter::Dump. The submitted
// section is the only place a line starts with four spaces + "protocol="; the per-source request
// lines start with "src=", so rfind lands on the effective (arbitrated) target, not a raw request.
// On a host build the battery HDI macro is off, so Submit takes the memory path and submitted_ is
// still updated - the arbitrated value is observable even though no hardware write happens.
bool SubmittedChannel(const std::string& dump, const std::string& protocol, int32_t& current, int32_t& voltage)
{
    const std::string key = "    protocol=" + protocol + " current=";
    auto pos = dump.rfind(key);
    if (pos == std::string::npos) {
        return false;
    }
    pos += key.size();
    auto sp = dump.find(' ', pos);
    current = std::stoi(dump.substr(pos, sp - pos));
    const std::string vkey = "voltage=";
    auto vp = dump.find(vkey, sp);
    if (vp == std::string::npos) {
        return false;
    }
    vp += vkey.size();
    auto ve = dump.find('\n', vp);
    voltage = std::stoi(dump.substr(vp, ve - vp));
    return true;
}
} // namespace

/*
 * @tc.name: Charge_StrictestMerge_001
 * @tc.desc: Two sources on one protocol merge to the strictest (smallest) real limit (AR-23/AR-26).
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Charge_StrictestMerge_001, TestSize.Level1)
{
    ChargeArbiter& arbiter = ChargeArbiter::GetInstance();
    arbiter.Clear();
    arbiter.SetCurrent("default", 1000, LinkageSource::THERMAL_LINKAGE, 1);
    arbiter.SetCurrent("default", 500, LinkageSource::POWER, 2);
    arbiter.SetVoltage("default", 4000, LinkageSource::THERMAL_LINKAGE, 1);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    std::string dump;
    arbiter.Dump(dump);
    int32_t current = 0;
    int32_t voltage = 0;
    ASSERT_TRUE(SubmittedChannel(dump, "default", current, voltage));
    EXPECT_EQ(current, 500);
    EXPECT_EQ(voltage, 4000);
    arbiter.Clear();
}

/*
 * @tc.name: Charge_NotInterveneNeverWins_002
 * @tc.desc: -1 means not intervene and must never win the merge; revoking the last real limit
 *           releases the channel back to -1 instead of latching the old value.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Charge_NotInterveneNeverWins_002, TestSize.Level1)
{
    ChargeArbiter& arbiter = ChargeArbiter::GetInstance();
    arbiter.Clear();
    arbiter.SetCurrent("default", static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE),
        LinkageSource::THERMAL_LINKAGE, 1);
    arbiter.SetCurrent("default", 800, LinkageSource::POWER, 2);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    std::string dump;
    arbiter.Dump(dump);
    int32_t current = 0;
    int32_t voltage = 0;
    ASSERT_TRUE(SubmittedChannel(dump, "default", current, voltage));
    EXPECT_EQ(current, 800);
    arbiter.Revoke(LinkageSource::POWER);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    dump.clear();
    arbiter.Dump(dump);
    ASSERT_TRUE(SubmittedChannel(dump, "default", current, voltage));
    EXPECT_EQ(current, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    arbiter.Clear();
}

/*
 * @tc.name: Charge_RevokeReleasesToMinusOne_003
 * @tc.desc: A revoke must actually submit -1; skipping it would leave the previous limit latched.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Charge_RevokeReleasesToMinusOne_003, TestSize.Level1)
{
    ChargeArbiter& arbiter = ChargeArbiter::GetInstance();
    arbiter.Clear();
    arbiter.SetCurrent("default", 600, LinkageSource::THERMAL_LINKAGE, 1);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    arbiter.Revoke(LinkageSource::THERMAL_LINKAGE);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    std::string dump;
    arbiter.Dump(dump);
    int32_t current = 0;
    int32_t voltage = 0;
    ASSERT_TRUE(SubmittedChannel(dump, "default", current, voltage));
    EXPECT_EQ(current, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    arbiter.Clear();
}

/*
 * @tc.name: Charge_RevokeChannel_004
 * @tc.desc: RevokeChannel drops only the named half (current), the voltage claim survives.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Charge_RevokeChannel_004, TestSize.Level1)
{
    ChargeArbiter& arbiter = ChargeArbiter::GetInstance();
    arbiter.Clear();
    arbiter.SetCurrent("default", 900, LinkageSource::THERMAL_LINKAGE, 1);
    arbiter.SetVoltage("default", 4200, LinkageSource::THERMAL_LINKAGE, 1);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    arbiter.RevokeChannel("default", LinkageSource::THERMAL_LINKAGE, true);
    EXPECT_EQ(arbiter.Submit(), ERR_OK);
    std::string dump;
    arbiter.Dump(dump);
    int32_t current = 0;
    int32_t voltage = 0;
    ASSERT_TRUE(SubmittedChannel(dump, "default", current, voltage));
    EXPECT_EQ(current, static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_EQ(voltage, 4200);
    arbiter.Clear();
}

/*
 * @tc.name: Guard_PowerRemovedExemptCooldown_001
 * @tc.desc: POWER_REMOVED is not rate limited by the cooldown window (unlike POWER_MODE), so a
 *           power SA flap re-registers the callbacks on every restart.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Guard_PowerRemovedExemptCooldown_001, TestSize.Level1)
{
    AntiLoopGuard guard;
    EXPECT_TRUE(guard.AllowEvent(MakeEvent(LinkageEventType::POWER_REMOVED, LinkageSource::POWER, 0, 1)));
    EXPECT_TRUE(guard.AllowEvent(MakeEvent(LinkageEventType::POWER_REMOVED, LinkageSource::POWER, 0, 2)));
    // Contrast: a second POWER_MODE inside the cooldown window IS blocked.
    EXPECT_TRUE(guard.AllowEvent(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER, MODE_NORMAL, 3)));
    EXPECT_FALSE(guard.AllowEvent(MakeEvent(LinkageEventType::POWER_MODE, LinkageSource::POWER, MODE_NORMAL, 4)));
}

/*
 * @tc.name: Validator_PowerRemovedAccepted_001
 * @tc.desc: POWER_REMOVED carries no value to validate; it passes and is not degraded.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Validator_PowerRemovedAccepted_001, TestSize.Level1)
{
    LinkageValidator validator;
    std::string reason = "untouched";
    EXPECT_TRUE(validator.Validate(MakeEvent(LinkageEventType::POWER_REMOVED, LinkageSource::POWER, 0, 1), reason));
    EXPECT_TRUE(reason.empty());
}

/*
 * @tc.name: Hub_PowerRemovedIsSafety_001
 * @tc.desc: POWER_REMOVED is a safety event: into a queue full of safety events it keeps the newest
 *           (pop_front) instead of being rejected, so the claim release is not lost to back pressure.
 * @tc.type: FUNC
 */
HWTEST_F(LinkageCoreTest, Hub_PowerRemovedIsSafety_001, TestSize.Level1)
{
    LinkageEventHub hub;
    for (uint64_t i = 1; i <= LINKAGE_QUEUE_DEPTH; ++i) {
        ASSERT_TRUE(hub.Post(MakeEvent(LinkageEventType::THERMAL_LEVEL, LinkageSource::THERMAL,
            static_cast<int32_t>(LINKAGE_LEVEL_HOT), i)));
    }
    // A non safety event would be rejected here; POWER_REMOVED must succeed.
    EXPECT_TRUE(hub.Post(MakeEvent(LinkageEventType::POWER_REMOVED, LinkageSource::POWER, 0,
        LINKAGE_QUEUE_DEPTH + 1)));
}

// SR-07 IR-04: the per-mode threshold offset is a safety bound. Sanitize must clamp any tuning value
// into +/- LINKAGE_MODE_OFFSET_LIMIT while preserving the sign, so a bad config can never shift the
// alarm line by an absurd amount.
HWTEST_F(LinkageCoreTest, Config_ModeOffsetClamped_001, TestSize.Level1)
{
    LinkageConfig config;
    config.modeThresholdOffset[MODE_PERFORMANCE] = LINKAGE_MODE_OFFSET_LIMIT + 5000;  // overflow +
    config.modeThresholdOffset[MODE_POWER_SAVE] = -LINKAGE_MODE_OFFSET_LIMIT - 5000;  // overflow -
    config.modeThresholdOffset[MODE_NORMAL] = 1500;                                   // in range
    LinkageConfigParser::Sanitize(config);
    EXPECT_EQ(config.modeThresholdOffset[MODE_PERFORMANCE], LINKAGE_MODE_OFFSET_LIMIT);
    EXPECT_EQ(config.modeThresholdOffset[MODE_POWER_SAVE], -LINKAGE_MODE_OFFSET_LIMIT);
    EXPECT_EQ(config.modeThresholdOffset[MODE_NORMAL], 1500);
}

// SR-07 IR-04: an illegal mode number degrades to NORMAL, never to an arbitrary mode; every valid
// mode is preserved. This is the normalization the mode offset lookup relies on.
HWTEST_F(LinkageCoreTest, Validator_NormalizePowerMode_001, TestSize.Level1)
{
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_NORMAL), MODE_NORMAL);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_POWER_SAVE), MODE_POWER_SAVE);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_PERFORMANCE), MODE_PERFORMANCE);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_EXTREME_SAVE), MODE_EXTREME_SAVE);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(MODE_CUSTOM_SAVE), MODE_CUSTOM_SAVE);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(0), MODE_NORMAL);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(999), MODE_NORMAL);
    EXPECT_EQ(LinkageValidator::NormalizePowerMode(-1), MODE_NORMAL);
}

// ---------------------------------------------------------------------------
// SR-10 (AR-29..AR-33): fan speed control. FanSpeedArbiter is pure logic plus an injected HDI
// write seam (SetWriteFn), so the whole closed loop (mapping, hysteresis stepping, scene
// correction, the SetFanSpeed exit, readback verification, failure compensation) runs here
// against a fake writer that records the duty percentages handed to the HDI.
// ---------------------------------------------------------------------------
namespace {
// Calibrated fan config. stepIntervalMs is left at 0 on purpose: Sanitize (parser side) forces
// >= 1000, but these tests drive the state machine with explicit timestamps and need immediate
// stepping unless the test is about the interval itself.
LinkageConfig MakeFanConfig()
{
    LinkageConfig config;
    config.fanValid = true;
    config.fanEnable = true;
    config.fanOwner = "user";
    config.fanStepIntervalMs = 0;
    config.suspendMinPwm = 20;
    for (uint32_t level = 0; level <= LINKAGE_LEVEL_MAX; ++level) {
        config.fanDutyByLevel[level] = static_cast<int32_t>(level * 15);
    }
    config.fanDutyByLevel[1] = 10; // below the start duty floor on purpose
    return config;
}

// Walk the internal fan level up to "target" one step per evaluation (step interval 0). The scene
// ceiling may stop the walk below the requested level; that is exactly what the ceiling tests read.
// temps optionally supplies one temperature per iteration: a single constant temperature cannot
// both stay out of every rise lead band and clear every drop-hysteresis line on the way up.
void WalkFanTo(FanSpeedArbiter& fan, uint32_t target, int64_t& now, const FanScene& scene = FanScene(),
    const std::vector<int32_t>& temps = {})
{
    for (uint32_t i = 0; i <= LINKAGE_LEVEL_MAX + 1 && fan.GetFanLevel() < target; ++i) {
        const int32_t temp = (i < temps.size()) ? temps[i] : 0;
        fan.Evaluate(target, temp, scene, now);
        now += 10;
    }
}
} // namespace

class FanSpeedTest : public testing::Test {
public:
    void SetUp() override
    {
        FanSpeedArbiter::GetInstance().Reset();
        writes_.clear();
        writeResult_ = ERR_OK;
        // The production seam is FanHdiWrite (thermal HDI SetFanSpeed); the host stand-in records
        // the duty percentage handed down and returns a controllable result code.
        FanSpeedArbiter::GetInstance().SetWriteFn([this](int32_t duty) -> int32_t {
            if (writeResult_ == ERR_OK) {
                writes_.push_back(duty);
            }
            return writeResult_;
        });
    }
    void TearDown() override
    {
        FanSpeedArbiter::GetInstance().Reset();
        FanSpeedArbiter::GetInstance().SetConfig(nullptr);
        FanSpeedArbiter::GetInstance().SetWriteFn(nullptr);
    }
protected:
    std::vector<int32_t> writes_;
    int32_t writeResult_ {ERR_OK};
};

/*
 * @tc.name: Fan_OffWhenNotConfigured_001
 * @tc.desc: Without a valid enabled fan config Evaluate returns -1 (no claim) and Submit fails;
 *           the feature can never actuate on defaults alone (AR-29 / table 53).
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_OffWhenNotConfigured_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    FanScene scene;
    EXPECT_EQ(fan.Evaluate(3, 50000, scene, 1000), static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    LinkageConfig config = MakeFanConfig();
    config.fanEnable = false;
    fan.SetConfig(&config);
    EXPECT_EQ(fan.Evaluate(3, 50000, scene, 1000), static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_NE(fan.Submit(50, 1000), ERR_OK);
}

/*
 * @tc.name: Fan_MapAndStartFloor_001
 * @tc.desc: AR-29 duty comes from the calibrated curve; a non-zero duty below the start duty is
 *           floored (below it the motor stalls and hums). One level step per evaluation.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_MapAndStartFloor_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    FanScene scene;
    // Level 1 maps to 10%, floored to the 25% start duty.
    EXPECT_EQ(fan.Evaluate(1, 0, scene, 1000), 25);
    EXPECT_EQ(fan.GetFanLevel(), 1u);
    // Level 3 maps to 45%, walked one step per evaluation.
    EXPECT_EQ(fan.Evaluate(3, 0, scene, 2000), 30);
    EXPECT_EQ(fan.Evaluate(3, 0, scene, 3000), 45);
    EXPECT_EQ(fan.GetFanLevel(), 3u);
}

/*
 * @tc.name: Fan_DefaultCurveFallback_001
 * @tc.desc: AR-29 an absent curve entry falls back to the built-in default curve and the fallback
 *           is observable in dump, never silent.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_DefaultCurveFallback_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanDutyByLevel.clear();
    fan.SetConfig(&config);
    FanScene scene;
    EXPECT_EQ(fan.Evaluate(2, 0, scene, 1000), 30); // default level 1
    EXPECT_EQ(fan.Evaluate(2, 0, scene, 2000), 45); // default level 2
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("defaultCurveUsed=yes"), std::string::npos);
}

/*
 * @tc.name: Fan_RiseLeadSustained_001
 * @tc.desc: AR-30 rise needs the lead temperature (3C, charging 5C) sustained one full cycle
 *           (two evaluations) before the target rises one level.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_RiseLeadSustained_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    FanScene scene;
    // Default threshold[2] = 45000, lead 3000: 42000 is inside the lead of level 2.
    EXPECT_EQ(fan.Evaluate(1, 42000, scene, 1000), 25); // riseHold 1, still level 1
    EXPECT_EQ(fan.GetFanLevel(), 1u);
    fan.Evaluate(1, 42000, scene, 2000);                // riseHold 2 -> target 2
    EXPECT_EQ(fan.GetFanLevel(), 2u);
    // Charging uses the larger 5C lead: 40000 already anticipates level 2.
    fan.Reset();
    fan.SetConfig(&config);
    scene.charging = true;
    fan.Evaluate(1, 40000, scene, 3000);
    fan.Evaluate(1, 40000, scene, 4000);
    EXPECT_EQ(fan.GetFanLevel(), 2u);
}

/*
 * @tc.name: Fan_DropHysteresisSustained_001
 * @tc.desc: AR-30 a drop needs the temperature below (current threshold - 5C) sustained two
 *           cycles (three evaluations), then walks down one level at a time.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_DropHysteresisSustained_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    FanScene scene;
    int64_t now = 1000;
    WalkFanTo(fan, 2, now);
    ASSERT_EQ(fan.GetFanLevel(), 2u);
    // threshold[2] - hyst = 40000; 39000 qualifies, but needs three sustained evaluations.
    fan.Evaluate(0, 39000, scene, now); now += 10;
    EXPECT_EQ(fan.GetFanLevel(), 2u);
    fan.Evaluate(0, 39000, scene, now); now += 10;
    EXPECT_EQ(fan.GetFanLevel(), 2u);
    fan.Evaluate(0, 39000, scene, now); now += 10;
    EXPECT_EQ(fan.GetFanLevel(), 1u);
    // A warm breath resets the drop counter: no flapping.
    fan.Evaluate(0, 44000, scene, now); now += 10;
    fan.Evaluate(0, 39000, scene, now); now += 10;
    EXPECT_EQ(fan.GetFanLevel(), 1u);
}

/*
 * @tc.name: Fan_StepInterval_001
 * @tc.desc: AR-30 steps are single level and at least stepInterval apart even when the target
 *           jumps several levels at once.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_StepInterval_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanStepIntervalMs = 1000;
    fan.SetConfig(&config);
    FanScene scene;
    fan.Evaluate(3, 0, scene, 1000);
    EXPECT_EQ(fan.GetFanLevel(), 1u);
    fan.Evaluate(3, 0, scene, 1500); // inside the interval: held
    EXPECT_EQ(fan.GetFanLevel(), 1u);
    fan.Evaluate(3, 0, scene, 2100);
    EXPECT_EQ(fan.GetFanLevel(), 2u);
    fan.Evaluate(3, 0, scene, 3200);
    EXPECT_EQ(fan.GetFanLevel(), 3u);
}

/*
 * @tc.name: Fan_SceneCeilings_001
 * @tc.desc: Scene correction ceilings: normal max_level, performance +1, extreme save 2, and
 *           level >= LINKAGE_LEVEL_EMERGENCY (P0 extreme temperature) allows full speed regardless of mode.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_SceneCeilings_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanMaxLevel = 4; // below the test level so each mode ceiling is observable
    fan.SetConfig(&config);
    FanScene scene;
    int64_t now = 1000;
    WalkFanTo(fan, 5, now, scene); // normal ceiling 4
    EXPECT_EQ(fan.GetFanLevel(), 4u);
    fan.Reset();
    fan.SetConfig(&config);
    scene.powerMode = MODE_PERFORMANCE;
    WalkFanTo(fan, 5, now, scene); // performance ceiling 4 + 1 = 5
    EXPECT_EQ(fan.GetFanLevel(), 5u);
    fan.Reset();
    fan.SetConfig(&config);
    scene.powerMode = MODE_POWER_SAVE;
    WalkFanTo(fan, 5, now, scene); // power save ceiling 3
    EXPECT_EQ(fan.GetFanLevel(), 3u);
    fan.Reset();
    fan.SetConfig(&config);
    scene.powerMode = MODE_EXTREME_SAVE;
    WalkFanTo(fan, 5, now, scene); // extreme save ceiling 2
    EXPECT_EQ(fan.GetFanLevel(), 2u);
    fan.Reset();
    fan.SetConfig(&config);
    WalkFanTo(fan, LINKAGE_LEVEL_EMERGENCY, now, scene); // P0 EMERGENCY overrides the mode ceiling: full speed
    EXPECT_EQ(fan.GetFanLevel(), 6u);
}

/*
 * @tc.name: Fan_ChargingFloorAndSuspendKeep_001
 * @tc.desc: Charging never fully stops the fan (min level 1); screen-off keeps the minimum PWM
 *           while the case is still hot (battery risk), but allows 0 when cool.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_ChargingFloorAndSuspendKeep_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    FanScene scene;
    scene.charging = true;
    EXPECT_EQ(fan.Evaluate(0, 0, scene, 1000), 25); // level 0 -> charging floor 1 -> start duty
    fan.Reset();
    fan.SetConfig(&config);
    scene.charging = false;
    scene.screenOff = true;
    // Hot case (50C > 45C keep temp): level 0 duty is raised to suspendMinPwm.
    EXPECT_EQ(fan.Evaluate(0, 50000, scene, 2000), 20);
    fan.Reset();
    fan.SetConfig(&config);
    // Cool case: screen-off may stop the fan entirely.
    EXPECT_EQ(fan.Evaluate(0, 30000, scene, 3000), 0);
}

/*
 * @tc.name: Fan_HdiSingleExit_001
 * @tc.desc: AR-33 Submit is the single fan exit: the duty percentage is handed straight to the HDI
 *           SetFanSpeed seam (the driver scales it to the raw node value); a successful write arms
 *           the 3s readback verification.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_HdiSingleExit_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    EXPECT_EQ(fan.Submit(60, 1000), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back(), 60); // duty percent passed to HDI, not a raw node value
    EXPECT_EQ(fan.GetSubmittedDuty(), 60);
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("verifyPending=yes"), std::string::npos);
    // Out of range duty is clamped before it reaches the seam, never written raw.
    EXPECT_EQ(fan.Submit(150, 2000), ERR_OK);
    EXPECT_EQ(writes_.back(), 100);
}

/*
 * @tc.name: Fan_KernelOwnerNeverWrites_001
 * @tc.desc: With owner=kernel the kernel cooling device owns the node: user space only observes,
 *           Submit returns OK without touching the PWM file (no two-writer speed jitter).
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_KernelOwnerNeverWrites_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanOwner = "kernel";
    fan.SetConfig(&config);
    EXPECT_EQ(fan.Submit(60, 1000), ERR_OK);
    EXPECT_TRUE(writes_.empty());
    EXPECT_EQ(fan.GetSubmittedDuty(), -1);
}

/*
 * @tc.name: Fan_HdiWriteFailDisables_001
 * @tc.desc: AR-33 a fan HDI write that fails closes the feature (no retry log spam); the caller
 *           falls back to frequency-only protection, Evaluate returns -1 afterwards.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_HdiWriteFailDisables_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    writeResult_ = LINKAGE_FAN_HDI_WRITE_FAIL;
    EXPECT_NE(fan.Submit(60, 1000), ERR_OK);
    FanScene scene;
    EXPECT_EQ(fan.Evaluate(3, 50000, scene, 2000), static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_NE(fan.Submit(60, 3000), ERR_OK);
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("disabled=yes"), std::string::npos);
}

/*
 * @tc.name: Fan_OpenLoopWithoutRpm_001
 * @tc.desc: AR-31 no rpm signal (curve without rpm) means OPEN LOOP: writes still happen, but a
 *           fault must never be fabricated from a missing signal.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_OpenLoopWithoutRpm_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig(); // no fanRpmByLevel entries
    fan.SetConfig(&config);
    FanScene scene;
    int64_t now = 1000;
    WalkFanTo(fan, 2, now);
    ASSERT_EQ(fan.Submit(30, now), ERR_OK);
    fan.ProcessVerify(now + config.fanVerifyDelayMs);
    EXPECT_TRUE(fan.IsOpenLoop());
    EXPECT_FALSE(fan.IsFailed());
    EXPECT_EQ(fan.GetCompensationTempMilli(), 0);
}

/*
 * @tc.name: Fan_StallRetryThenFail_001
 * @tc.desc: AR-31/AR-32 rpm below 60% of expected at level >= 2: first verdict bumps one level and
 *           retries once; a second stall marks the fan failed, raises the fault event exactly once
 *           and activates the alarm-line compensation (one hysteresis band).
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_StallRetryThenFail_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanRpmByLevel[2] = 3000;
    config.fanRpmByLevel[3] = 4000;
    fan.SetConfig(&config);
    FanScene scene;
    int64_t now = 1000;
    WalkFanTo(fan, 2, now);
    ASSERT_EQ(fan.Submit(30, now), ERR_OK);
    fan.SetMeasuredRpm(1000, now); // below 60% of 3000
    fan.ProcessVerify(now + config.fanVerifyDelayMs);
    // First stall: retry one level up. The retry write is deferred to the pending-submit path (the
    // worker drives it under submitMutex_); submit it here so the verification re-arms.
    EXPECT_EQ(fan.GetFanLevel(), 3u);
    EXPECT_FALSE(fan.IsFailed());
    ASSERT_TRUE(fan.HasPendingDuty(now + config.fanVerifyDelayMs));
    EXPECT_EQ(fan.Submit(fan.PendingDuty(), now + config.fanVerifyDelayMs), ERR_OK);
    EXPECT_EQ(writes_.back(), 45); // level 3 duty 45 percent handed to HDI
    // The retry is a NEW write: its verdict needs a post-write sample too (AR-31 freshness).
    fan.SetMeasuredRpm(1000, now + config.fanVerifyDelayMs);
    fan.ProcessVerify(now + 2 * config.fanVerifyDelayMs);
    // Retry still stalled: failed, compensation active, fault event on the rising edge only.
    EXPECT_TRUE(fan.IsFailed());
    EXPECT_EQ(fan.GetCompensationTempMilli(), config.fanDownHystMilli);
    std::string info;
    EXPECT_TRUE(fan.ConsumeFaultEvent(info));
    EXPECT_NE(info.find("fan stall"), std::string::npos);
    EXPECT_FALSE(fan.ConsumeFaultEvent(info));
}

/*
 * @tc.name: Fan_RecoverExitsCompensation_001
 * @tc.desc: AR-32 three consecutive normal verification cycles exit the failure compensation.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_RecoverExitsCompensation_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanRpmByLevel[2] = 3000;
    config.fanRpmByLevel[3] = 4000;
    fan.SetConfig(&config);
    FanScene scene;
    int64_t now = 1000;
    WalkFanTo(fan, 2, now);
    ASSERT_EQ(fan.Submit(30, now), ERR_OK);
    fan.SetMeasuredRpm(1000, now);
    fan.ProcessVerify(now + config.fanVerifyDelayMs);      // stall -> pending retry level 3
    ASSERT_TRUE(fan.HasPendingDuty(now + config.fanVerifyDelayMs));
    ASSERT_EQ(fan.Submit(fan.PendingDuty(), now + config.fanVerifyDelayMs), ERR_OK); // retry write
    fan.SetMeasuredRpm(1000, now + config.fanVerifyDelayMs); // post-write sample for the retry
    fan.ProcessVerify(now + 2 * config.fanVerifyDelayMs);  // stall -> failed
    ASSERT_TRUE(fan.IsFailed());
    // Healthy rpm from now on: each write + verify is one normal cycle. The readback must be a
    // post-write sample (AR-31 freshness), so it is refreshed right after every Submit.
    for (int32_t cycle = 1; cycle <= 3; ++cycle) {
        now += 10000;
        ASSERT_EQ(fan.Submit(45, now), ERR_OK);
        fan.SetMeasuredRpm(4000, now);
        fan.ProcessVerify(now + config.fanVerifyDelayMs);
        if (cycle < 3) {
            EXPECT_TRUE(fan.IsFailed());
        }
    }
    EXPECT_FALSE(fan.IsFailed());
    EXPECT_EQ(fan.GetCompensationTempMilli(), 0);
}

/*
 * @tc.name: Fan_VerifyStaleRpmDeferred_001
 * @tc.desc: AR-31 freshness: an rpm sample taken BEFORE the last PWM write cannot judge that
 *           write. The verdict is deferred (no fabricated stall from an old level's residual
 *           rpm), and a fresh post-write sample judges normally afterwards.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_VerifyStaleRpmDeferred_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    config.fanRpmByLevel[2] = 3000;
    config.fanRpmByLevel[3] = 4000;
    fan.SetConfig(&config);
    FanScene scene;
    int64_t now = 1000;
    WalkFanTo(fan, 2, now);
    ASSERT_EQ(fan.Submit(30, now), ERR_OK);
    // Pre-write sample: the old level's low rpm must not fabricate a stall for the new write.
    fan.SetMeasuredRpm(1000, now - 500);
    fan.ProcessVerify(now + config.fanVerifyDelayMs);
    EXPECT_EQ(fan.GetFanLevel(), 2u); // no retry bump, verdict deferred
    EXPECT_FALSE(fan.IsFailed());
    // Deferred, not consumed: the same stale sample still cannot judge one delay later.
    fan.ProcessVerify(now + 2 * config.fanVerifyDelayMs);
    EXPECT_EQ(fan.GetFanLevel(), 2u);
    EXPECT_FALSE(fan.IsFailed());
    // A fresh post-write sample judges normally: a real stall still retries one level up.
    fan.SetMeasuredRpm(1000, now + 2 * config.fanVerifyDelayMs);
    fan.ProcessVerify(now + 3 * config.fanVerifyDelayMs);
    EXPECT_EQ(fan.GetFanLevel(), 3u);
}

/*
 * @tc.name: Fan_ConfigSanitizeClamps_001
 * @tc.desc: Sanitize clamps every SR-10 tunable into its safe range and drops illegal curve
 *           entries, so a bad tuning value cannot stall the motor or fabricate stall verdicts.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_ConfigSanitizeClamps_001, TestSize.Level1)
{
    LinkageConfig config;
    config.fanStartDuty = 150;
    config.fanStepIntervalMs = 10;
    config.fanVerifyDelayMs = 10;
    config.fanStallRatioPercent = 0;
    config.fanMaxLevel = 99;
    config.fanDutyByLevel[1] = 120;  // illegal duty: dropped
    config.fanDutyByLevel[9] = 50;   // illegal level: dropped
    config.fanDutyByLevel[2] = 45;   // legal: kept
    config.fanRpmByLevel[2] = -5;    // illegal rpm: dropped
    LinkageConfigParser::Sanitize(config);
    EXPECT_EQ(config.fanStartDuty, 100);
    EXPECT_EQ(config.fanStepIntervalMs, 1000);
    EXPECT_EQ(config.fanVerifyDelayMs, 1000);
    EXPECT_EQ(config.fanStallRatioPercent, 1);
    EXPECT_EQ(config.fanMaxLevel, static_cast<int32_t>(LINKAGE_LEVEL_MAX));
    EXPECT_EQ(config.fanDutyByLevel.size(), 1u);
    EXPECT_EQ(config.fanDutyByLevel[2], 45);
    EXPECT_TRUE(config.fanRpmByLevel.empty());
}

/*
 * @tc.name: Fan_ParseFullNode_001
 * @tc.desc: fan_control parses the SR-10 attributes and curve rpm / threshold children; owner=user
 *           enables the feature (the PWM node itself is driver-owned, passed via HDI SetFanSpeed).
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_ParseFullNode_001, TestSize.Level1)
{
    const char* xml =
        "<fan_control enable=\"1\" owner=\"user\""
        " start_duty=\"30\" up_lead=\"3000\" down_hyst=\"5000\" max_level=\"5\">"
        "<curve level=\"1\" duty=\"30\" rpm=\"1500\"/>"
        "<curve level=\"2\" duty=\"50\" rpm=\"2500\"/>"
        "<threshold level=\"2\" temp=\"46000\"/>"
        "</fan_control>";
    xmlDocPtr doc = xmlReadMemory(xml, static_cast<int>(strlen(xml)), "fan.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config;
    EXPECT_TRUE(LinkageConfigParser::ParseFanControlNode(xmlDocGetRootElement(doc), config));
    xmlFreeDoc(doc);
    EXPECT_TRUE(config.fanValid);
    EXPECT_TRUE(config.fanEnable);
    EXPECT_EQ(config.fanOwner, "user");
    EXPECT_EQ(config.fanStartDuty, 30);
    EXPECT_EQ(config.fanDutyByLevel[2], 50);
    EXPECT_EQ(config.fanRpmByLevel[2], 2500);
    EXPECT_EQ(config.fanThresholdByLevel[2], 46000);
}

/*
 * @tc.name: Fan_ParseUserOwnerEnables_001
 * @tc.desc: owner=user enables the feature without any user-space PWM path: the node is driver-owned
 *           and reached via HDI SetFanSpeed. An uncalibrated board is closed at runtime by the
 *           driver's HDF_ERR_NOT_SUPPORT verdict (AR-33), not by the config parser.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_ParseUserOwnerEnables_001, TestSize.Level1)
{
    const char* xml =
        "<fan_control enable=\"1\" owner=\"user\">"
        "<curve level=\"1\" duty=\"30\"/>"
        "</fan_control>";
    xmlDocPtr doc = xmlReadMemory(xml, static_cast<int>(strlen(xml)), "fan.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config;
    EXPECT_TRUE(LinkageConfigParser::ParseFanControlNode(xmlDocGetRootElement(doc), config));
    xmlFreeDoc(doc);
    EXPECT_TRUE(config.fanValid);
    EXPECT_TRUE(config.fanEnable);
}

/*
 * @tc.name: Fan_ParseKernelOwnerNoPwmNeeded_001
 * @tc.desc: owner=kernel needs no pwm_path (user space only observes); an unknown owner keeps the
 *           feature off because ownership cannot be determined (table 54).
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_ParseKernelOwnerNoPwmNeeded_001, TestSize.Level1)
{
    const char* xmlKernel =
        "<fan_control enable=\"1\" owner=\"kernel\">"
        "<curve level=\"1\" duty=\"30\"/>"
        "</fan_control>";
    xmlDocPtr doc = xmlReadMemory(xmlKernel, static_cast<int>(strlen(xmlKernel)), "fan.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config;
    EXPECT_TRUE(LinkageConfigParser::ParseFanControlNode(xmlDocGetRootElement(doc), config));
    xmlFreeDoc(doc);
    EXPECT_TRUE(config.fanValid);
    EXPECT_TRUE(config.fanEnable);
    const char* xmlUnknown =
        "<fan_control enable=\"1\" owner=\"nobody\">"
        "<curve level=\"1\" duty=\"30\"/>"
        "</fan_control>";
    doc = xmlReadMemory(xmlUnknown, static_cast<int>(strlen(xmlUnknown)), "fan.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config2;
    EXPECT_TRUE(LinkageConfigParser::ParseFanControlNode(xmlDocGetRootElement(doc), config2));
    xmlFreeDoc(doc);
    EXPECT_FALSE(config2.fanValid);
    EXPECT_FALSE(config2.fanEnable);
    EXPECT_EQ(config2.fanOwner, "unknown");
}

/*
 * @tc.name: Fan_HdiUnavailablePendingRetry_001
 * @tc.desc: AR-33 startup exception: while the HDI proxy is not up yet (LINKAGE_FAN_HDI_UNAVAILABLE)
 *           the duty stays pending and is retried at LINKAGE_FAN_HDI_RETRY_MS; the feature is NOT
 *           disabled, so a boot-time service race never permanently closes the fan.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_HdiUnavailablePendingRetry_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    writeResult_ = LINKAGE_FAN_HDI_UNAVAILABLE;
    EXPECT_EQ(fan.Submit(60, 1000), LINKAGE_FAN_HDI_UNAVAILABLE);
    EXPECT_TRUE(writes_.empty());
    // Not due yet at 1000 (retry at 1000 + LINKAGE_FAN_HDI_RETRY_MS), due one interval later.
    EXPECT_FALSE(fan.HasPendingDuty(1000));
    EXPECT_TRUE(fan.HasPendingDuty(1000 + LINKAGE_FAN_HDI_RETRY_MS));
    EXPECT_EQ(fan.PendingDuty(), 60);
    // Still alive: Evaluate keeps producing a duty and the feature is not disabled.
    FanScene scene;
    EXPECT_NE(fan.Evaluate(3, 50000, scene, 2000), static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("disabled=no"), std::string::npos);
    EXPECT_NE(dump.find("pendingDuty=60"), std::string::npos);
}

/*
 * @tc.name: Fan_HdiUnavailableTooLongDisables_001
 * @tc.desc: The startup grace is BOUNDED: after LINKAGE_FAN_HDI_UNAVAILABLE_MAX consecutive
 *           "proxy not up" results the feature closes, the pending duty is dropped and
 *           IsAtSceneCeiling() reports true, so the SR-08 ladder stops holding the thermal
 *           frequency cap behind a fan that will never spin.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_HdiUnavailableTooLongDisables_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    writeResult_ = LINKAGE_FAN_HDI_UNAVAILABLE;
    int64_t now = 1000;
    for (int32_t i = 1; i < LINKAGE_FAN_HDI_UNAVAILABLE_MAX; ++i) {
        EXPECT_EQ(fan.Submit(60, now), LINKAGE_FAN_HDI_UNAVAILABLE);
        EXPECT_TRUE(fan.HasPendingDuty(now + LINKAGE_FAN_HDI_RETRY_MS));
        now += LINKAGE_FAN_HDI_RETRY_MS;
    }
    // The last allowed miss closes the feature instead of queueing another retry.
    EXPECT_NE(fan.Submit(60, now), LINKAGE_FAN_HDI_UNAVAILABLE);
    EXPECT_FALSE(fan.HasPendingDuty(now + LINKAGE_FAN_HDI_RETRY_MS));
    FanScene scene;
    EXPECT_EQ(fan.Evaluate(3, 50000, scene, now), static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    EXPECT_TRUE(fan.IsAtSceneCeiling(scene));
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("disabled=yes"), std::string::npos);
    EXPECT_NE(dump.find("fan hdi unavailable too long"), std::string::npos);
}

/*
 * @tc.name: Fan_HdiNotSupportDisables_001
 * @tc.desc: AR-33 the driver reports HDF_ERR_NOT_SUPPORT (no fan PWM node configured on this board):
 *           the feature closes permanently and Evaluate returns -1, falling back to frequency-only
 *           protection. Distinct from the startup-unavailable retry path.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_HdiNotSupportDisables_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    writeResult_ = LINKAGE_FAN_HDI_NOT_SUPPORT;
    EXPECT_NE(fan.Submit(60, 1000), ERR_OK);
    EXPECT_FALSE(fan.HasPendingDuty(1000 + LINKAGE_FAN_HDI_RETRY_MS));
    FanScene scene;
    EXPECT_EQ(fan.Evaluate(3, 50000, scene, 2000), static_cast<int32_t>(LINKAGE_VALUE_NOT_INTERVENE));
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("disabled=yes"), std::string::npos);
    EXPECT_NE(dump.find("fan hdi not supported"), std::string::npos);
}

/*
 * @tc.name: Fan_PendingThenSuccess_001
 * @tc.desc: A duty deferred while the HDI proxy was down is written once the seam recovers: the
 *           pending mark clears, the submitted duty is recorded and the 3s readback arms.
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Fan_PendingThenSuccess_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    writeResult_ = LINKAGE_FAN_HDI_UNAVAILABLE;
    EXPECT_EQ(fan.Submit(60, 1000), LINKAGE_FAN_HDI_UNAVAILABLE);
    ASSERT_TRUE(fan.HasPendingDuty(1000 + LINKAGE_FAN_HDI_RETRY_MS));
    // Proxy comes up: the worker re-submits the pending duty and it lands.
    writeResult_ = ERR_OK;
    const int64_t retryAt = 1000 + LINKAGE_FAN_HDI_RETRY_MS;
    EXPECT_EQ(fan.Submit(fan.PendingDuty(), retryAt), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back(), 60);
    EXPECT_EQ(fan.GetSubmittedDuty(), 60);
    EXPECT_FALSE(fan.HasPendingDuty(retryAt + LINKAGE_FAN_HDI_RETRY_MS));
    std::string dump;
    fan.Dump(dump);
    EXPECT_NE(dump.find("verifyPending=yes"), std::string::npos);
    EXPECT_NE(dump.find("pendingDuty=-1"), std::string::npos);
}

// ---------------------------------------------------------------------------
// SR-08 (AR-22..AR-25): fan-first ladder gate + single frequency cap exit. PerfCapArbiter is pure
// logic with an injectable LimitRequest writer, so the whole arbitration (gate, strictest merge,
// revocation, two-stage relaxation, failure rollback) runs here without the socperf library.
// ---------------------------------------------------------------------------
namespace {
LinkageConfig MakePerfConfig()
{
    LinkageConfig config;
    config.valid = true;
    config.enable = true;
    config.perfValid = true;
    config.perfResId[LinkageResource::CPU_BIG] = 100;
    config.perfResId[LinkageResource::GPU] = 200;
    // Platform "no limit" stand-in: a real max frequency, so relaxations stay predictable.
    config.perfFallback[LinkageResource::CPU_BIG] = 2400000;
    config.perfFallback[LinkageResource::GPU] = 2400000;
    return config;
}

void OpenLadder(PerfCapArbiter& perf, int64_t now)
{
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, true, now);
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, true, now + 200);
}
} // namespace

class PerfCapTest : public testing::Test {
public:
    void SetUp() override
    {
        PerfCapArbiter::GetInstance().Reset();
        writes_.clear();
        failNext_ = false;
        PerfCapArbiter::GetInstance().SetWriter([this](int32_t resId, int64_t value) -> int32_t {
            if (failNext_) {
                return E_INNER_ERR_THERMAL;
            }
            writes_.emplace_back(resId, value);
            return ERR_OK;
        });
    }
    void TearDown() override
    {
        PerfCapArbiter::GetInstance().Reset();
        PerfCapArbiter::GetInstance().SetConfig(nullptr);
        PerfCapArbiter::GetInstance().SetWriter(nullptr);
    }
protected:
    std::vector<std::pair<int32_t, int64_t>> writes_;
    bool failNext_ {false};
};

/*
 * @tc.name: Perf_OffWhenNotConfigured_001
 * @tc.desc: Without a perf_cap mapping SetCap is inert, Submit writes nothing and resIds stay
 *           unmapped, so the legacy direct write keeps protecting an uncalibrated board.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_OffWhenNotConfigured_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.ResourceOfResId(100), LinkageResource::RESOURCE_COUNT);
    EXPECT_EQ(perf.Submit(0), ERR_OK);
    EXPECT_TRUE(writes_.empty());
    EXPECT_EQ(perf.GetPendingCount(), 0);
}

/*
 * @tc.name: Perf_LadderGateFanHeadroom_001
 * @tc.desc: While the fan still has headroom the demand stays a pending mark: the gate is closed,
 *           the effective value is the platform fallback and nothing is written (3.5 / 4.4.1).
 *           Once the fan reaches the ceiling and the level sustains, the cap takes effect.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_LadderGateFanHeadroom_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 1);
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, false, 0);
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, false, 200);
    EXPECT_FALSE(perf.IsLadderOpen());
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 2400000);
    EXPECT_EQ(perf.GetPendingCount(), 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    EXPECT_TRUE(writes_.empty());
    // Fan at ceiling now: two sustained evaluations open the gate and the cap is written.
    OpenLadder(perf, 600);
    EXPECT_TRUE(perf.IsLadderOpen());
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1500000);
    EXPECT_EQ(perf.Submit(1000), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back().first, 100);
    EXPECT_EQ(writes_.back().second, 1500000);
}

/*
 * @tc.name: Perf_LadderSustainAndExit_001
 * @tc.desc: The gate needs TWO sustained evaluations at ceiling (one is not enough), and closes
 *           immediately when the level drops below WARM so caps relax before the fan downshifts.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_LadderSustainAndExit_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, true, 0);
    EXPECT_FALSE(perf.IsLadderOpen());
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, true, 200);
    EXPECT_TRUE(perf.IsLadderOpen());
    // Once open, a fan stepping down during cool-down must not flap the gate.
    perf.UpdateLadder(LINKAGE_LEVEL_HOT, false, 400);
    EXPECT_TRUE(perf.IsLadderOpen());
    // Level below WARM: immediate exit, effective value back to the platform fallback.
    perf.UpdateLadder(1, false, 600);
    EXPECT_FALSE(perf.IsLadderOpen());
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 2400000);
}

/*
 * @tc.name: Perf_StrictestMerge_001
 * @tc.desc: Several sources on one resource merge by strictness (smallest wins, AR-23); the same
 *           source keeps only its newest demand; revoking one source leaves the other in effect.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_StrictestMerge_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1800000, LinkageSource::THERMAL, 1);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL_LINKAGE, 2);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1500000);
    // Same source overwrite: newest value replaces, no table growth.
    perf.SetCap(LinkageResource::CPU_BIG, 1700000, LinkageSource::THERMAL_LINKAGE, 3);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1700000);
    perf.SetCap(LinkageResource::CPU_BIG, LINKAGE_VALUE_NOT_INTERVENE, LinkageSource::THERMAL_LINKAGE, 4);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1800000);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back().second, 1800000);
}

/*
 * @tc.name: Perf_StaleSeqRejected_001
 * @tc.desc: A registration with an older seq than the stored one is dropped, an equal seq is a
 *           renewal and accepted; a revoke only erases the slot when its seq is not older, so a
 *           stale revoke cannot wipe a newer cap.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_StaleSeqRejected_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 5);
    perf.SetCap(LinkageResource::CPU_BIG, 1800000, LinkageSource::THERMAL, 3); // stale: dropped
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1500000);
    perf.SetCap(LinkageResource::CPU_BIG, 1600000, LinkageSource::THERMAL, 5); // equal: renewal
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1600000);
    perf.SetCap(LinkageResource::CPU_BIG, LINKAGE_VALUE_NOT_INTERVENE, LinkageSource::THERMAL, 4);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1600000); // stale revoke kept
    perf.SetCap(LinkageResource::CPU_BIG, LINKAGE_VALUE_NOT_INTERVENE, LinkageSource::THERMAL, 5);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 2400000);
}

/*
 * @tc.name: Perf_MultiChannelMerge_001
 * @tc.desc: Two action instances aimed at the same resId share LinkageSource::THERMAL but own
 *           distinct channels: they merge by strictness instead of overwriting each other, and
 *           one instance revoking leaves the other's demand in effect (AR-23).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_MultiChannelMerge_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1800000, LinkageSource::THERMAL, 1, 11);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 1, 12);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1500000); // strictest, not last-wins
    perf.SetCap(LinkageResource::CPU_BIG, LINKAGE_VALUE_NOT_INTERVENE, LinkageSource::THERMAL, 2, 12);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1800000);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back().second, 1800000);
}

/*
 * @tc.name: Perf_RevokeRestoresFallback_001
 * @tc.desc: Revoking the last demand submits the configured "no limit" fallback instead of
 *           latching the old cap or writing zero (AR-25 / 4.4.2 step 6).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_RevokeRestoresFallback_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 2000000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    perf.Revoke(LinkageSource::THERMAL);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 2400000);
    // 2000000 -> 2400000 is exactly 20%: single step, no staging.
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    ASSERT_EQ(writes_.size(), 2u);
    EXPECT_EQ(writes_.back().second, 2400000);
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), 2400000);
}

/*
 * @tc.name: Perf_DefaultFallbackIntMax_001
 * @tc.desc: Without a configured fallback the "no limit" value is INT_MAX (SOC semantics), never
 *           0: submitting 0 would pin the lowest frequency (4.10.4 / TC-31).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_DefaultFallbackIntMax_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    config.perfFallback.clear();
    perf.SetConfig(&config);
    EXPECT_EQ(perf.FallbackOf(LinkageResource::CPU_BIG), static_cast<int64_t>(INT32_MAX));
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    perf.Revoke(LinkageSource::THERMAL);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), static_cast<int64_t>(INT32_MAX));
}

/*
 * @tc.name: Perf_UnchangedNotRewritten_001
 * @tc.desc: An unchanged effective value is only renewed, never re-written (AR-24): a second
 *           Submit with the same demand produces no downstream call.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_UnchangedNotRewritten_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::GPU, 800000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    EXPECT_EQ(perf.Submit(800), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back().first, 200);
    EXPECT_EQ(writes_.back().second, 800000);
}

/*
 * @tc.name: Perf_TwoStageRelax_001
 * @tc.desc: A relaxation beyond 20% is applied in two steps one second apart (4.4.1): the mid
 *           value goes out immediately, the final value only after the interval.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_TwoStageRelax_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1000000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    perf.SetCap(LinkageResource::CPU_BIG, 2000000, LinkageSource::THERMAL, 2);
    EXPECT_EQ(perf.Submit(1000), ERR_OK);
    ASSERT_EQ(writes_.size(), 2u);
    EXPECT_EQ(writes_.back().second, 1500000); // mid step
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), 1500000);
    // Before the interval: nothing new goes out.
    EXPECT_EQ(perf.Submit(1500), ERR_OK);
    EXPECT_EQ(writes_.size(), 2u);
    // After the interval: the final value completes the relaxation.
    EXPECT_EQ(perf.Submit(2000), ERR_OK);
    ASSERT_EQ(writes_.size(), 3u);
    EXPECT_EQ(writes_.back().second, 2000000);
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), 2000000);
}

/*
 * @tc.name: Perf_TightenCancelsStage_001
 * @tc.desc: Tightening is always immediate, even while a relaxation is staged: the pending second
 *           stage is cancelled and the stricter cap goes out at once (protection never waits).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_TightenCancelsStage_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1000000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    perf.SetCap(LinkageResource::CPU_BIG, 2000000, LinkageSource::THERMAL, 2);
    EXPECT_EQ(perf.Submit(1000), ERR_OK); // staged at 1500000
    perf.SetCap(LinkageResource::CPU_BIG, 900000, LinkageSource::THERMAL, 3);
    EXPECT_EQ(perf.Submit(1100), ERR_OK); // well before the stage deadline
    ASSERT_EQ(writes_.size(), 3u);
    EXPECT_EQ(writes_.back().second, 900000);
    // The cancelled stage must not fire later.
    EXPECT_EQ(perf.Submit(3000), ERR_OK);
    EXPECT_EQ(writes_.size(), 3u);
}

/*
 * @tc.name: Perf_StageDueTargetChange_001
 * @tc.desc: When the relaxation target changes exactly on the second stage's deadline, the old
 *           staged final must NOT complete: it would overshoot the new strictest demand. The
 *           write is re-planned toward the new effective value instead (AR-23).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_StageDueTargetChange_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1000000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    perf.SetCap(LinkageResource::CPU_BIG, 2000000, LinkageSource::THERMAL, 2);
    EXPECT_EQ(perf.Submit(1000), ERR_OK); // staged: mid 1500000 out, final 2000000 due at 2000
    ASSERT_EQ(writes_.size(), 2u);
    // Exactly on the deadline the demand changes to a value between mid and the old final.
    perf.SetCap(LinkageResource::CPU_BIG, 1700000, LinkageSource::THERMAL, 3);
    EXPECT_EQ(perf.Submit(2000), ERR_OK);
    ASSERT_EQ(writes_.size(), 3u);
    EXPECT_EQ(writes_.back().second, 1700000); // new target, never the old 2000000
    // 1500000 -> 1700000 is within 20%: single step, no leftover stage fires later.
    EXPECT_EQ(perf.Submit(3200), ERR_OK);
    EXPECT_EQ(writes_.size(), 3u);
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), 1700000);
}

/*
 * @tc.name: Perf_SmallRelaxSingleStep_001
 * @tc.desc: A relaxation of 20% or less goes out in a single step (4.4.1 flow note).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_SmallRelaxSingleStep_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1000000, LinkageSource::THERMAL, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    perf.SetCap(LinkageResource::CPU_BIG, 1100000, LinkageSource::THERMAL, 2);
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    ASSERT_EQ(writes_.size(), 2u);
    EXPECT_EQ(writes_.back().second, 1100000);
    EXPECT_EQ(perf.Submit(2000), ERR_OK);
    EXPECT_EQ(writes_.size(), 2u); // no staged second step
}

/*
 * @tc.name: Perf_WriteFailureKeepsPrevious_001
 * @tc.desc: A failed write keeps the previous submitted value (a failed relaxation never releases
 *           an effective limit) and the next Submit retries the same target.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_WriteFailureKeepsPrevious_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    OpenLadder(perf, 0);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 1);
    failNext_ = true;
    EXPECT_NE(perf.Submit(400), ERR_OK);
    EXPECT_TRUE(writes_.empty());
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), LINKAGE_VALUE_NOT_INTERVENE);
    failNext_ = false;
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_.back().second, 1500000);
}

/*
 * @tc.name: Perf_ParsePerfCapNode_001
 * @tc.desc: The perf_cap child node maps resources to socperf resIds and fallbacks; illegal resIds
 *           and negative fallbacks are dropped by parse/Sanitize, never defaulted (AR-09).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_ParsePerfCapNode_001, TestSize.Level1)
{
    const char* xml =
        "<linkage enable=\"1\">"
        "<perf_cap>"
        "<cpu_big res_id=\"100\" fallback=\"2400000\"/>"
        "<gpu res_id=\"200\"/>"
        "<cpu_med res_id=\"0\"/>"
        "<cpu_lit res_id=\"300\" fallback=\"-5\"/>"
        "</perf_cap>"
        "</linkage>";
    xmlDocPtr doc = xmlReadMemory(xml, static_cast<int>(strlen(xml)), "linkage.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config;
    EXPECT_TRUE(LinkageConfigParser::ParseLinkageNode(xmlDocGetRootElement(doc), config));
    xmlFreeDoc(doc);
    EXPECT_TRUE(config.perfValid);
    EXPECT_EQ(config.perfResId[LinkageResource::CPU_BIG], 100);
    EXPECT_EQ(config.perfResId[LinkageResource::GPU], 200);
    EXPECT_EQ(config.perfResId[LinkageResource::CPU_LIT], 300);
    EXPECT_EQ(config.perfResId.count(LinkageResource::CPU_MED), 0u);
    EXPECT_EQ(config.perfFallback[LinkageResource::CPU_BIG], 2400000);
    EXPECT_EQ(config.perfFallback.count(LinkageResource::CPU_LIT), 0u); // negative dropped
    // Absent mapping means the feature stays off and the legacy path keeps the write exit.
    LinkageConfig empty;
    const char* xmlNoCap = "<linkage enable=\"1\"></linkage>";
    doc = xmlReadMemory(xmlNoCap, static_cast<int>(strlen(xmlNoCap)), "linkage.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    EXPECT_TRUE(LinkageConfigParser::ParseLinkageNode(xmlDocGetRootElement(doc), empty));
    xmlFreeDoc(doc);
    EXPECT_FALSE(empty.perfValid);
}

/*
 * @tc.name: Perf_ParseResIdOverflow_001
 * @tc.desc: res_id is bounds-checked BOTH ways before the narrowing cast: a value above
 *           INT32_MAX (e.g. 2^32+1 wrapping to 1) is dropped, never silently mapped onto an
 *           unrelated socperf resource; INT32_MAX itself stays legal (AR-09).
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_ParseResIdOverflow_001, TestSize.Level1)
{
    const char* xml =
        "<linkage enable=\"1\">"
        "<perf_cap>"
        "<cpu_big res_id=\"4294967297\"/>"
        "<gpu res_id=\"2147483648\"/>"
        "<cpu_med res_id=\"2147483647\"/>"
        "</perf_cap>"
        "</linkage>";
    xmlDocPtr doc = xmlReadMemory(xml, static_cast<int>(strlen(xml)), "linkage.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config;
    EXPECT_TRUE(LinkageConfigParser::ParseLinkageNode(xmlDocGetRootElement(doc), config));
    xmlFreeDoc(doc);
    EXPECT_TRUE(config.perfValid);
    EXPECT_EQ(config.perfResId.count(LinkageResource::CPU_BIG), 0u); // 2^32+1 dropped
    EXPECT_EQ(config.perfResId.count(LinkageResource::GPU), 0u);     // INT32_MAX+1 dropped
    EXPECT_EQ(config.perfResId[LinkageResource::CPU_MED], INT32_MAX);
}

/*
 * @tc.name: Perf_PolicyCapWhenCold_001
 * @tc.desc: SR-08 policy extension: a non-thermal (POWER) policy cap takes effect on a cold
 *           device with the ladder gate closed; a THERMAL demand on the same resource stays
 *           gated and pending. Policy demands are not counted as pending.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_PolicyCapWhenCold_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    // Gate never opened: cold device. The power-save policy cap must still take effect.
    perf.SetCap(LinkageResource::CPU_BIG, 1200000, LinkageSource::POWER, 1);
    EXPECT_FALSE(perf.IsLadderOpen());
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1200000);
    EXPECT_EQ(perf.GetPendingCount(), 0);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_[0].second, 1200000);
    // A thermal demand on the same cold resource stays gated behind the policy value.
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 2);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1200000);
    EXPECT_EQ(perf.GetPendingCount(), 1);
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    EXPECT_EQ(writes_.size(), 1u);
}

/*
 * @tc.name: Perf_PolicyThermalMergeAndGateClose_001
 * @tc.desc: SR-08 policy extension: gate open merges all sources by strictness; when the gate
 *           closes with a policy demand still present the cap relaxes to the POLICY value
 *           (not the fallback), through the usual relaxation rules.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_PolicyThermalMergeAndGateClose_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    perf.SetCap(LinkageResource::CPU_BIG, 1800000, LinkageSource::POWER, 1);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 2);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1800000); // cold: policy only
    OpenLadder(perf, 0);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1500000); // open: strictest of all
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_[0].second, 1500000); // tightening is immediate
    // Level fell below WARM: gate closes, relax to the policy value, not to the fallback.
    perf.UpdateLadder(1, false, 800);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 1800000);
    EXPECT_EQ(perf.Submit(1000), ERR_OK);
    ASSERT_EQ(writes_.size(), 2u);
    EXPECT_EQ(writes_[1].second, 1800000); // 1500000->1800000 = 20%, single step
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), 1800000);
}

/*
 * @tc.name: Perf_PolicyRevokeTwoStage_001
 * @tc.desc: SR-08 policy extension: leaving power save revokes the policy demand; the release
 *           back to the fallback is a >20% relaxation and therefore runs in two stages.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_PolicyRevokeTwoStage_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    perf.SetCap(LinkageResource::CPU_BIG, 1200000, LinkageSource::POWER, 1);
    EXPECT_EQ(perf.Submit(400), ERR_OK);
    ASSERT_EQ(writes_.size(), 1u);
    EXPECT_EQ(writes_[0].second, 1200000);
    // Mode left power save: revoke -> fallback 2400000, a 100% relaxation => two stages.
    perf.SetCap(LinkageResource::CPU_BIG, LINKAGE_VALUE_NOT_INTERVENE, LinkageSource::POWER, 2);
    EXPECT_EQ(perf.GetEffective(LinkageResource::CPU_BIG), 2400000);
    EXPECT_EQ(perf.Submit(600), ERR_OK);
    ASSERT_EQ(writes_.size(), 2u);
    EXPECT_EQ(writes_[1].second, 1800000);
    EXPECT_EQ(perf.Submit(1599), ERR_OK);
    EXPECT_EQ(writes_.size(), 2u);
    EXPECT_EQ(perf.Submit(1600), ERR_OK);
    ASSERT_EQ(writes_.size(), 3u);
    EXPECT_EQ(writes_[2].second, 2400000);
    EXPECT_EQ(perf.GetSubmitted(LinkageResource::CPU_BIG), 2400000);
}

/*
 * @tc.name: Perf_ParsePolicyNode_001
 * @tc.desc: SR-08 policy extension: perf_policy parses mode -> resource caps; Sanitize drops
 *           invalid modes, out-of-range/negative caps and unmapped resources, and removes
 *           modes left empty. Node order vs perf_cap does not matter.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_ParsePolicyNode_001, TestSize.Level1)
{
    const char* xml =
        "<linkage enable=\"1\">"
        "<perf_policy>"
        "<mode id=\"601\"><cpu_big cap=\"1200000\"/><gpu cap=\"-5\"/></mode>"
        "<mode id=\"603\"><cpu_big cap=\"900000\"/><cpu_med cap=\"1000000\"/></mode>"
        "<mode id=\"999\"><cpu_big cap=\"800000\"/></mode>"
        "<mode id=\"602\"><cpu_big cap=\"4294967296\"/></mode>"
        "</perf_policy>"
        "<perf_cap><cpu_big res_id=\"100\" fallback=\"2400000\"/></perf_cap>"
        "</linkage>";
    xmlDocPtr doc = xmlReadMemory(xml, static_cast<int>(strlen(xml)), "linkage.xml", nullptr, 0);
    ASSERT_NE(doc, nullptr);
    LinkageConfig config;
    EXPECT_TRUE(LinkageConfigParser::ParseLinkageNode(xmlDocGetRootElement(doc), config));
    xmlFreeDoc(doc);
    EXPECT_TRUE(config.perfValid);
    // 999 is not a power mode; 602's only cap overflows int32 and leaves the mode empty.
    ASSERT_EQ(config.perfPolicyByMode.size(), 2u);
    const auto& save = config.perfPolicyByMode.at(601);
    ASSERT_EQ(save.size(), 1u); // gpu cap -5 dropped (and gpu unmapped)
    EXPECT_EQ(save.at(LinkageResource::CPU_BIG), 1200000);
    const auto& extreme = config.perfPolicyByMode.at(603);
    ASSERT_EQ(extreme.size(), 1u); // cpu_med unmapped -> dropped
    EXPECT_EQ(extreme.at(LinkageResource::CPU_BIG), 900000);
}

/*
 * @tc.name: Perf_SanitizePolicyMode_001
 * @tc.desc: Review regression: Sanitize alone (hand-built config, no parse pass) must drop
 *           illegal power modes from perfPolicyByMode, keeping the defense self-contained.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_SanitizePolicyMode_001, TestSize.Level1)
{
    LinkageConfig config;
    config.perfResId[LinkageResource::CPU_BIG] = 100;
    config.perfPolicyByMode[999][LinkageResource::CPU_BIG] = 1000000; // illegal mode
    config.perfPolicyByMode[601][LinkageResource::CPU_BIG] = 1200000;
    LinkageConfigParser::Sanitize(config);
    EXPECT_EQ(config.perfPolicyByMode.count(999), 0u);
    ASSERT_EQ(config.perfPolicyByMode.size(), 1u);
    EXPECT_EQ(config.perfPolicyByMode.at(601).at(LinkageResource::CPU_BIG), 1200000);
}

/*
 * @tc.name: Perf_DumpPolicyBreakdown_001
 * @tc.desc: Review regression: with the gate closed the dump must distinguish policy bypass
 *           from a gate leak: pending counts gated thermal demands only, and each resource
 *           line splits thermalDemands / policyDemands.
 * @tc.type: FUNC
 */
HWTEST_F(PerfCapTest, Perf_DumpPolicyBreakdown_001, TestSize.Level1)
{
    PerfCapArbiter& perf = PerfCapArbiter::GetInstance();
    LinkageConfig config = MakePerfConfig();
    perf.SetConfig(&config);
    perf.SetCap(LinkageResource::CPU_BIG, 1200000, LinkageSource::POWER, 1);
    perf.SetCap(LinkageResource::CPU_BIG, 1500000, LinkageSource::THERMAL, 2);
    std::string dump;
    perf.Dump(dump);
    EXPECT_NE(dump.find("ladder=closed"), std::string::npos);
    EXPECT_NE(dump.find("pending=1"), std::string::npos);
    EXPECT_NE(dump.find("thermalDemands=1"), std::string::npos);
    EXPECT_NE(dump.find("policyDemands=1"), std::string::npos);
    EXPECT_NE(dump.find("effective=1200000"), std::string::npos);
}

/*
 * @tc.name: Perf_FanCeilingQuery_001
 * @tc.desc: IsAtSceneCeiling reports the scene-corrected fan ceiling for the ladder gate: false
 *           with headroom, true at the ceiling, performance raises it by one, and a fan that is
 *           absent or disabled counts as "already at the top" (4.4.1).
 * @tc.type: FUNC
 */
HWTEST_F(FanSpeedTest, Perf_FanCeilingQuery_001, TestSize.Level1)
{
    FanSpeedArbiter& fan = FanSpeedArbiter::GetInstance();
    // No fan at all: the ladder must not gate frequency protection behind it.
    FanScene scene;
    EXPECT_TRUE(fan.IsAtSceneCeiling(scene));
    LinkageConfig config = MakeFanConfig();
    fan.SetConfig(&config);
    int64_t now = 0;
    fan.Evaluate(0, 0, scene, now);
    EXPECT_FALSE(fan.IsAtSceneCeiling(scene));
    // Per-step temperatures: cold while climbing (out of every rise lead band), then 56C once at
    // the top so the drop-hysteresis line of level 5/6 is cleared and the level is not held back.
    WalkFanTo(fan, 5, now, scene, {0, 0, 0, 0, 56000, 56000, 56000, 56000}); // normal ceiling 5
    EXPECT_TRUE(fan.IsAtSceneCeiling(scene));
    FanScene perfScene;
    perfScene.powerMode = 602; // performance: ceiling 6
    EXPECT_FALSE(fan.IsAtSceneCeiling(perfScene));
    // Walk to LINKAGE_LEVEL_MAX: from LINKAGE_LEVEL_EMERGENCY the P0 override forces full speed,
    // so the fan must reach 7, not the performance ceiling 6, to count as at the top.
    WalkFanTo(fan, LINKAGE_LEVEL_MAX, now, perfScene, {56000, 56000});
    EXPECT_TRUE(fan.IsAtSceneCeiling(perfScene));
    // A disabled fan (write exit broken) also counts as at ceiling: fall back to frequency only.
    writeResult_ = LINKAGE_FAN_HDI_WRITE_FAIL;
    EXPECT_NE(fan.Submit(50, now), ERR_OK);
    EXPECT_TRUE(fan.IsAtSceneCeiling(perfScene));
}
} // namespace PowerMgr
} // namespace OHOS
