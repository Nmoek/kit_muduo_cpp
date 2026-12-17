/** @brief 有限长度 HTTP body 的异步供给；RequestNext 不在 EventLoop 阻塞 I/O。 */
#ifndef __KIT_HTTP_BODY_PRODUCER_H__
#define __KIT_HTTP_BODY_PRODUCER_H__
#include "base/shared_bytes.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
namespace kit_muduo::http {
struct HttpBodyChunk
{
    SharedBytes::Ptr bytes;
    bool eof{false};
    std::string error;
};
class HttpBodyProducer
{
public:
    using ReadyCallback=std::function<void(HttpBodyChunk)>;
    virtual ~HttpBodyProducer()=default;
    virtual uint64_t ContentLength() const=0;
    /// @brief 立即返回；最多一个在途请求，准备完成后回原 EventLoop 执行 callback。
    virtual void RequestNext(size_t max_bytes,ReadyCallback callback)=0;
    virtual void OnAborted()=0;
};
} // namespace kit_muduo::http
#endif
