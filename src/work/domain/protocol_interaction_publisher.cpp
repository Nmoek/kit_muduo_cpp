/**
 * @file protocol_interaction_publisher.cpp
 * @brief 协议项交互数据发布器
 * @author Kewin Li
 * @version 1.0
 * @date 2026-07-09 16:49:23
 * @copyright Copyright (c) 2026 Kewin Li
 */
#include "base/thread.h"
#include "domain/domain_log.h"
#include "domain/protocol_interaction_observation.h"
#include "domain/protocol_interaction_publisher.h"
#include "base/time_stamp.h"


#include <atomic>
#include <chrono>
#include <exception>

using namespace kit_muduo;

namespace kit_domain {


ProtocolInteractionPublisher::ProtocolInteractionPublisher(std::vector<std::shared_ptr<InteractionSink>> sinks, ProtocolInteractionPublisherConfig config)
    :sinks_(std::move(sinks))
    ,config_(std::move(config))
    ,queue_(config_.queue_capacity)
    ,worker_thread_(nullptr)
    ,is_stopping_(false)

{

}

ProtocolInteractionPublisher::~ProtocolInteractionPublisher()
{
    stop();
}

void ProtocolInteractionPublisher::start()
{
    std::lock_guard<std::mutex> lifecycle(lifecycle_mtx_);
    if(is_stopping_.load(std::memory_order_acquire))
    {
        return;
    }


    std::lock_guard<std::mutex> lock(worker_mtx_);
    if(started_) { return; }
    started_ = true;
    worker_thread_ = std::make_unique<Thread>([this](){
        workLoop();
    });
    worker_thread_->start();

}

void ProtocolInteractionPublisher::stop()
{
    std::lock_guard<std::mutex> lifecycle(lifecycle_mtx_);
    bool expect = false;
    if(!is_stopping_.compare_exchange_strong(expect, true, std::memory_order_acq_rel, std::memory_order_acq_rel))
    {
        return;
    }
    worker_cond_.notify_one();

    if(worker_thread_)
    {
        worker_thread_->join();
    }
}

size_t ProtocolInteractionPublisher::queuedRecords() const
{
    std::lock_guard<std::mutex> lock(worker_mtx_);
    return outstanding_records_;
}
uint64_t ProtocolInteractionPublisher::queuedBytes() const
{
    std::lock_guard<std::mutex> lock(worker_mtx_);
    return outstanding_bytes_;
}

void ProtocolInteractionPublisher::publish(ProtocolInteractionObservation obs)
{
    auto queue_obs = std::make_shared<QueueObservation>();
    queue_obs->retained_bytes = RetainedObservationBytes(obs);
    queue_obs->obs = std::move(obs);
    {
        std::lock_guard<std::mutex> lock(worker_mtx_);
        if(is_stopping_ || outstanding_records_ >= config_.queue_capacity
           || outstanding_bytes_ > config_.queue_max_bytes
           || queue_obs->retained_bytes > config_.queue_max_bytes - outstanding_bytes_)
        { ++dropped_count_; return; }
        ++outstanding_records_; outstanding_bytes_ += queue_obs->retained_bytes;
        try
        {
            if(!queue_.tryPush(queue_obs))
            {
                --outstanding_records_; outstanding_bytes_ -= queue_obs->retained_bytes;
                ++dropped_count_; return;
            }
        }
        catch(...)
        {
            --outstanding_records_; outstanding_bytes_ -= queue_obs->retained_bytes;
            ++failed_count_; throw;
        }
    }
    worker_cond_.notify_one();

}



void ProtocolInteractionPublisher::fillInteractionSide(InteractionRecord &record,
    InteractionSide& dst,
    const InteractionSideCapture &src,
    ProtocolSide side)
{
    dst.meta = std::move(src.meta);
    dst.head_text = std::move(src.head_text);

    InteractionPayloadHint hint;
    hint.protocol_type = record.protocol_type;
    hint.expect_body_type = src.expect_body_type;
    hint.content_meta = std::move(src.content_meta);
    hint.prefer_hex_text_for_binary = src.prefer_hex_text_for_binary;

    if(src.hasBody() && !src.wire_error_sample && !src.wire_truncated && !src.wire_over_limit)
    {
        SharedByteRanges::Ptr view = std::make_shared<const SharedByteRanges>(src.wire_bytes, src.body_ranges);
        if(view->size() != src.body_size) { throw std::invalid_argument("capture body size mismatch"); }
        if(record.protocol_type == ProtocolType::kCustomTcp && src.meta.contains("header_size"))
        {
            const uint64_t header = src.meta.at("header_size").get<uint64_t>();
            const uint64_t body = src.meta.at("body_size").get<uint64_t>();
            if(header > view->size() || body != view->size() - header)
            { throw std::invalid_argument("TCP display layout mismatch"); }
            view = view->Slice(header, body);
        }
        dst.body = InteractionBody::BuildFromView(std::move(view), hint, side,
            config_.capture_options, record.binary_sidecars);
    }
    if(src.hasWire() && (src.wire_error_sample || src.wire_truncated))
    {
        const size_t count = std::min(src.wire_bytes->size(), config_.capture_options.capture_max_hex_bytes);
        const std::vector<uint8_t> sample(src.wire_bytes->data(), src.wire_bytes->data() + count);
        dst.raw_packet = InteractionRawPacket::BuildRawPacketFromBytes(sample, side,
            config_.capture_options, record.binary_sidecars);
        dst.raw_packet->size = src.wire_bytes->size();
        dst.raw_packet->truncated = src.wire_truncated || count < src.wire_bytes->size();
    }

}


void ProtocolInteractionPublisher::workLoop()
{
    while(!is_stopping_.load(std::memory_order_acquire))
    {
        std::shared_ptr<QueueObservation> queue_obs = nullptr;
        while(queue_.tryPop(queue_obs))
        {
            queueObsHandle(queue_obs);
        }

        std::unique_lock<std::mutex> lock(worker_mtx_);
        worker_cond_.wait_for(lock, std::chrono::milliseconds(50), [this](){
            return is_stopping_.load(std::memory_order_acquire) || !queue_.empty();
        });
    }

    // 带超时回收逻辑
    drainQueueTimeOut(kit_muduo::TimeStamp::NowMs() + config_.stop_drain_timeout_ms);

}

void ProtocolInteractionPublisher::drainQueueTimeOut(int64_t will_timeout)
{
    std::shared_ptr<QueueObservation> item;
    while(queue_.tryPop(item))
    {
        if(kit_muduo::TimeStamp::NowMs() < will_timeout) { queueObsHandle(item); }
        else
        {
            const uint64_t bytes = item ? item->retained_bytes : 0;
            item.reset();
            std::lock_guard<std::mutex> lock(worker_mtx_);
            --outstanding_records_; outstanding_bytes_ -= bytes; ++dropped_count_;
        }
    }

}


InteractionRecord ProtocolInteractionPublisher::buildRecord(QueueObservation &queue_obs)
{
    ProtocolInteractionObservation obs = std::move(queue_obs.obs);

    if (obs.scope != InteractionScope::kProtocol
        && obs.scope != InteractionScope::kProject)
    {
        throw std::invalid_argument("unknown interaction scope");
    }
    if (obs.project_id <= 0)
    {
        throw std::invalid_argument("invalid interaction project_id");
    }
    if (obs.scope == InteractionScope::kProtocol && obs.protocol_id <= 0)
    {
        throw std::invalid_argument("invalid protocol interaction protocol_id");
    }

    InteractionRecord record;
    record.scope = obs.scope;
    record.project_id = obs.project_id;
    record.protocol_id = (InteractionScope::kProject == record.scope ? 0 : obs.protocol_id);
    record.cache_instance_id = obs.cache_instance_id;
    record.protocol_type = obs.protocol_type;
    record.time_ms = obs.time_ms > 0 ? obs.time_ms : TimeStamp::NowMs();
    record.peer_addr = std::move(obs.peer_addr);
    record.result = obs.result;
    record.error_message = std::move(obs.error_message);

    fillInteractionSide(record, record.request, obs.request, ProtocolSide::kRequest);

    fillInteractionSide(record, record.response, obs.response, ProtocolSide::kResponse);
    return record;
}


void ProtocolInteractionPublisher::publishRecord(InteractionRecord record)
{
    if(sinks_.empty())
    {
        PUBLISHER_F_WARN("interaction publisher has no sink\n");
        return;
    }

    for(size_t i = 0; i < sinks_.size(); ++i)
    {
        try
        {
            if(sinks_[i])
            {
                sinks_[i]->publish(record);
            }
            
        } catch(const std::exception &e) {
            PUBLISHER_F_ERROR("interaction sink publish failed: %s\n", e.what());
        } catch(...) {
            PUBLISHER_F_ERROR("interaction sink publish unknown exception\n");
        }
    }
}

void ProtocolInteractionPublisher::queueObsHandle(std::shared_ptr<QueueObservation>& queue_obs)
{
    if(!queue_obs)
    {
        PUBLISHER_F_WARN("interaction queue data null\n");
        return;
    }
    // 所有 early-return/异常都在释放 owner 之后归还预算，包含正在处理的项。
    std::shared_ptr<void> reservation(nullptr, [this, &queue_obs](void*) {
        const uint64_t bytes = queue_obs->retained_bytes;
        queue_obs.reset();
        std::lock_guard<std::mutex> lock(worker_mtx_);
        --outstanding_records_; outstanding_bytes_ -= bytes;
    });
    try {

        auto cache = queue_obs->obs.weak_record_cache.lock();
        if(!cache || !cache->isActive())
        {
            PUBLISHER_F_INFO("interaction cache not active\n");
            return;
        }

        // record构造
        auto record = buildRecord(*queue_obs);

        // record缓存
        if(!cache->tryAppend(record))
        {
            return;
        }
        
        // record推送
        publishRecord(std::move(record));

        processed_count_.fetch_add(1, std::memory_order_relaxed);

    } catch(const std::exception &e) {
        failed_count_.fetch_add(1, std::memory_order_relaxed);
        PUBLISHER_F_ERROR("interaction publish failed: %s\n", e.what());
    } catch(...) {
        failed_count_.fetch_add(1, std::memory_order_relaxed);
        PUBLISHER_F_ERROR("interaction publish unknown exception\n");
    }
}


}
