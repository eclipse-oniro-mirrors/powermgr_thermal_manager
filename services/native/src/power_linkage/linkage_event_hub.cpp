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

#include "linkage_event_hub.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "thermal_log.h"

namespace OHOS {
namespace PowerMgr {
uint64_t LinkageEventHub::NextSeq()
{
    // Relaxed is enough: the sequence only needs to be unique and increasing, it is not used to
    // publish other memory to another thread.
    return seq_.fetch_add(1, std::memory_order_relaxed) + 1;
}

bool LinkageEventHub::IsSafetyEvent(const LinkageEvent& event)
{
    switch (event.type) {
        case LinkageEventType::THERMAL_LEVEL:
        case LinkageEventType::TAKEOVER_SUSPEND:
        case LinkageEventType::SLEEP_WAKEUP:
        case LinkageEventType::POWER_REMOVED:
            // Losing a POWER_REMOVED event to queue eviction would leave the callbacks marked as
            // registered against a dead service, so it must survive back pressure too.
            return true;
        default:
            return false;
    }
}

bool LinkageEventHub::Post(LinkageEvent event)
{
    if (event.timestampMs == 0) {
        event.timestampMs = LinkageNowMs();
    }
    if (event.seq == 0) {
        event.seq = NextSeq();
    }
    const bool safety = IsSafetyEvent(event);

    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= LINKAGE_QUEUE_DEPTH) {
            overflowCount_++;
            // Evict the oldest non safety event first. Dropping a thermal level or a sleep
            // snapshot to make room for a mode change would trade safety for experience.
            auto victim = std::find_if(queue_.begin(), queue_.end(),
                [](const LinkageEvent& queued) { return !IsSafetyEvent(queued); });
            if (victim != queue_.end()) {
                queue_.erase(victim);
                droppedNonSafety_++;
            } else if (!safety) {
                droppedNonSafety_++;
                THERMAL_HILOGW(COMP_SVC, "linkage: queue full of safety events, reject type=%{public}s",
                    LinkageEventTypeName(event.type));
                return false;
            } else {
                // Every slot holds a safety event. Keep the newest one: it reflects the current
                // state, while the oldest is already superseded.
                queue_.pop_front();
                droppedSafety_++;
                THERMAL_HILOGE(COMP_SVC, "linkage: safety queue overflow, dropped oldest type=%{public}s",
                    LinkageEventTypeName(queue_.empty() ? event.type : queue_.front().type));
            }
        }
        queue_.push_back(std::move(event));
        postedCount_++;
        highWatermark_ = std::max(highWatermark_, queue_.size());
        notify = true;
    }
    if (notify) {
        cv_.notify_one();
    }
    return true;
}

bool LinkageEventHub::WaitPop(LinkageEvent& event, int64_t timeoutMs)
{
    std::unique_lock<std::mutex> lock(mutex_);
    if (queue_.empty()) {
        // WakeAll must be able to end the wait even though the queue is still empty, otherwise a
        // stopping worker keeps sleeping until its poll timeout expires.
        auto ready = [this]() { return !queue_.empty() || wakeFlag_; };
        if (timeoutMs < 0) {
            cv_.wait(lock, ready);
        } else if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), ready)) {
            return false;
        }
    }
    if (queue_.empty()) {
        // Woken by WakeAll with nothing queued. Consume the latch so the next call blocks again
        // instead of spinning, and report "no event" so the caller re-checks its running flag.
        wakeFlag_ = false;
        return false;
    }
    event = std::move(queue_.front());
    queue_.pop_front();
    poppedCount_++;
    return true;
}

size_t LinkageEventHub::Drain(std::vector<LinkageEvent>& out, size_t maxCount)
{
    out.clear();
    if (maxCount == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    while (!queue_.empty() && out.size() < maxCount) {
        out.push_back(std::move(queue_.front()));
        queue_.pop_front();
        poppedCount_++;
    }
    return out.size();
}

size_t LinkageEventHub::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void LinkageEventHub::Clear()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
    }
    cv_.notify_all();
}

void LinkageEventHub::WakeAll()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wakeFlag_ = true;
    }
    cv_.notify_all();
}

void LinkageEventHub::RecordTrace(const LinkageEvent& event, const std::string& stage,
    const std::string& detail)
{
    TraceItem item;
    item.type = event.type;
    item.source = event.source;
    item.seq = event.seq;
    item.timestampMs = event.timestampMs;
    item.intValue = event.intValue;
    item.flag = event.flag;
    item.stage = stage;
    item.detail = detail.substr(0, TRACE_DETAIL_MAX);

    std::lock_guard<std::mutex> lock(mutex_);
    trace_.push_back(std::move(item));
    while (trace_.size() > TRACE_CAPACITY) {
        trace_.pop_front();
    }
}

void LinkageEventHub::Dump(std::string& result) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    result.append("LinkageEventHub:\n");
    result.append("  depth=").append(std::to_string(queue_.size()));
    result.append("/").append(std::to_string(LINKAGE_QUEUE_DEPTH));
    result.append(" highWatermark=").append(std::to_string(highWatermark_));
    result.append(" posted=").append(std::to_string(postedCount_));
    result.append(" popped=").append(std::to_string(poppedCount_));
    result.append(" overflow=").append(std::to_string(overflowCount_));
    result.append(" droppedNonSafety=").append(std::to_string(droppedNonSafety_));
    result.append(" droppedSafety=").append(std::to_string(droppedSafety_)).append("\n");
    result.append("  pending:\n");
    for (const auto& event : queue_) {
        result.append("    ").append(LinkageEventTypeName(event.type));
        result.append(" src=").append(LinkageSourceName(event.source));
        result.append(" seq=").append(std::to_string(event.seq));
        result.append(" value=").append(std::to_string(event.intValue));
        result.append(" flag=").append(event.flag ? "1" : "0").append("\n");
    }
    result.append("  trace(newest last):\n");
    for (const auto& item : trace_) {
        result.append("    t=").append(std::to_string(item.timestampMs));
        result.append(" ").append(LinkageEventTypeName(item.type));
        result.append(" src=").append(LinkageSourceName(item.source));
        result.append(" seq=").append(std::to_string(item.seq));
        result.append(" value=").append(std::to_string(item.intValue));
        result.append(" flag=").append(item.flag ? "1" : "0");
        result.append(" stage=").append(item.stage);
        if (!item.detail.empty()) {
            result.append(" detail=").append(item.detail);
        }
        result.append("\n");
    }
}
} // namespace PowerMgr
} // namespace OHOS
