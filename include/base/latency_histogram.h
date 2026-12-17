/** @brief 固定桶延迟统计；无动态分配，快照允许与记录并发。 */
#ifndef __KIT_LATENCY_HISTOGRAM_H__
#define __KIT_LATENCY_HISTOGRAM_H__
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstddef>
namespace kit_muduo {
struct LatencySnapshot
{
    uint64_t count{0};
    uint64_t total_ns{0};
    uint64_t max_ns{0};
    // 非累计桶：<=1ms/10ms/100ms/1s/10s/60s/+Inf。
    std::array<uint64_t,7> buckets{};
};
class LatencyHistogram
{
public:
    class Timer
    {
    public:
        explicit Timer(LatencyHistogram& target):target_(target),started_(std::chrono::steady_clock::now()) { }
        ~Timer()
        { target_.Observe(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-started_).count()); }
        Timer(const Timer&)=delete;
        Timer& operator=(const Timer&)=delete;
    private:
        LatencyHistogram& target_;
        std::chrono::steady_clock::time_point started_;
    };
    Timer Measure() { return Timer(*this); }
    void Observe(uint64_t ns) noexcept
    {
        static constexpr std::array<uint64_t,6> limits{{1000000,10000000,100000000,1000000000,10000000000,60000000000}};
        size_t index=0;
        while(index<limits.size() && ns>limits[index]) { ++index; }
        buckets_[index].fetch_add(1,std::memory_order_relaxed);
        count_.fetch_add(1,std::memory_order_relaxed); total_.fetch_add(ns,std::memory_order_relaxed);
        auto maximum=max_.load(std::memory_order_relaxed);
        while(ns>maximum && !max_.compare_exchange_weak(maximum,ns,std::memory_order_relaxed)) { }
    }
    LatencySnapshot Snapshot() const noexcept
    {
        LatencySnapshot result;
        result.count=count_.load(std::memory_order_relaxed); result.total_ns=total_.load(std::memory_order_relaxed);
        result.max_ns=max_.load(std::memory_order_relaxed);
        for(size_t i=0;i<buckets_.size();++i) { result.buckets[i]=buckets_[i].load(std::memory_order_relaxed); }
        return result;
    }
private:
    std::atomic<uint64_t> count_{0},total_{0},max_{0};
    std::array<std::atomic<uint64_t>,7> buckets_{};
};
} // namespace kit_muduo
#endif
