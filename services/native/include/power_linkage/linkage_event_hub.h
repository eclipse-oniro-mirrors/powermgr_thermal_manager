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

#ifndef THERMAL_LINKAGE_EVENT_HUB_H
#define THERMAL_LINKAGE_EVENT_HUB_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "linkage_types.h"

namespace OHOS {
namespace PowerMgr {
// Bounded event queue and normalization point (AR-01 / AR-02).
//
// Threading contract: producer (callback) threads ONLY fill a LinkageEvent and call Post().
// Post() is pure memory work under a short mutex, well inside the 1ms decide budget, and never
// performs IPC, file IO or policy computation. All real work happens on the worker side.
//
// Overflow policy: the queue is bounded at LINKAGE_QUEUE_DEPTH. When full, the oldest NON safety
// event is evicted. Safety events (thermal level, takeover, sleep/wakeup) are never dropped in
// favour of an experience class event, because losing them would silently release protection.
class LinkageEventHub {
public:
    // Monotonic sequence shared by all producers. Atomic only, safe on a callback thread.
    uint64_t NextSeq();

    // Enqueue one event. Fills timestamp/seq when the producer left them empty.
    // Returns false only when a non safety event had to be rejected because the queue is full
    // of safety events.
    bool Post(LinkageEvent event);

    // Worker side blocking pop. timeoutMs < 0 waits indefinitely. Returns false on timeout.
    bool WaitPop(LinkageEvent& event, int64_t timeoutMs);

    // Worker side non blocking batch pop, at most maxCount events.
    size_t Drain(std::vector<LinkageEvent>& out, size_t maxCount);

    size_t Size() const;
    void Clear();
    // Wake every waiter so a stopping worker can leave WaitPop() promptly. A bare notify_all is
    // not enough: WaitPop waits on a non-empty predicate, so without a latch the waiter would
    // re-check the still empty queue and go back to sleep for the rest of its timeout.
    void WakeAll();

    // Recent processing trace, newest last, bounded. This is the first batch substitute for a
    // HiSysEvent trail: adding event names to thermalmgr.yaml needs a DFX review, so the trail is
    // exposed through dump plus hilog instead.
    void RecordTrace(const LinkageEvent& event, const std::string& stage, const std::string& detail);

    void Dump(std::string& result) const;

private:
    struct TraceItem {
        LinkageEventType type {LinkageEventType::POWER_MODE};
        LinkageSource source {LinkageSource::POWER};
        uint64_t seq {0};
        int64_t timestampMs {0};
        int32_t intValue {0};
        bool flag {false};
        std::string stage;
        std::string detail;
    };

    static bool IsSafetyEvent(const LinkageEvent& event);

    static constexpr size_t TRACE_CAPACITY = 16;
    static constexpr size_t TRACE_DETAIL_MAX = 96;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<LinkageEvent> queue_;
    std::deque<TraceItem> trace_;
    std::atomic<uint64_t> seq_ {0};
    // Set by WakeAll under mutex_ so the wait predicate can observe it, consumed by the waiter
    // that finds the queue empty. Guarded by mutex_, not atomic: it is only read inside the wait.
    bool wakeFlag_ = false;
    int64_t postedCount_ = 0;
    int64_t poppedCount_ = 0;
    int64_t droppedNonSafety_ = 0;
    int64_t droppedSafety_ = 0;
    int64_t overflowCount_ = 0;
    size_t highWatermark_ = 0;
};
} // namespace PowerMgr
} // namespace OHOS
#endif // THERMAL_LINKAGE_EVENT_HUB_H
