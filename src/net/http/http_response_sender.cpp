/** @brief 每连接单个有限响应的发送状态机；write-complete 驱动有界异步供给。 */
#include "net/http/http_response_sender.h"
#include "net/http/http_context.h"
#include "net/http/http_response.h"
#include "net/event_loop.h"
#include "net/tcp_connection.h"
#include "net/net_log.h"
#include <algorithm>
namespace kit_muduo::http {
namespace {
class ResponseSender:public std::enable_shared_from_this<ResponseSender>
{
public:
    ResponseSender(TcpConnectionPtr connection,HttpContextPtr context,bool close)
        :connection_(connection),context_(std::move(context)),close_(close) { }
    void Start()
    {
        auto connection=connection_.lock(); if(!connection || !connection->connected()) { Abort(false); return; }
        auto weak=weak_from_this();
        context_->setResponseAbort([weak] { if(auto self=weak.lock()) { self->Abort(false); } });
        connection->setWriteCompleteCallback([self=shared_from_this()](const auto&) { self->OnWritten(); });
        producer_=context_->response()->bodyProducer();
        const auto code=context_->response()->stateCode().toInt();
        const bool head=context_->request()->method().toInt()==HttpRequest::Method::kHead;
        const bool no_body=head || (code>=100 && code<200) || code==204 || code==304;
        if(producer_ && !no_body)
        {
            length_=producer_->ContentLength(); streaming_=true; complete_body_=length_==0;
            connection->send(context_->response()->toHeaderString());
        }
        else
        {
            if(producer_) { connection->send(context_->response()->toHeaderString()); }
            else
            {
                const auto serialized=context_->response()->serialize(head);
                connection->send(serialized.wire_bytes);
            }
            complete_body_=true;
        }
        // stalled disk/producer/client all have a bounded response deadline; weak capture retains no content.
        connection->getLoop()->runAfter(30000,[weak] { if(auto self=weak.lock()) { self->Abort(true); } });
    }
private:
    void Abort(bool close)
    {
        if(finished_) { return; } finished_=true;
        if(producer_) { try { producer_->OnAborted(); } catch(...) { } }
        block_.reset(); context_->setResponseAbort({});
        if(auto connection=connection_.lock())
        {
            connection->setWriteCompleteCallback({});
            if(close && connection->connected()) { connection->forceClose(); }
        }
    }
    void Finish()
    {
        if(finished_) { return; } finished_=true;
        auto connection=connection_.lock();
        context_->setResponseAbort({}); block_.reset();
        if(!connection) { return; }
        connection->setWriteCompleteCallback({});
        if(close_) { connection->shutdown(); return; }
        if(connection->getContext().get()==context_.get())
        { connection->setContext(std::make_shared<HttpContext>()); }
        connection->startRead();
    }
    void OnWritten()
    {
        if(finished_ || waiting_) { return; }
        block_.reset();
        if(complete_body_) { Finish(); return; }
        if(!streaming_ || !producer_) { Abort(true); return; }
        auto connection=connection_.lock();
        if(!connection || !connection->connected()) { Abort(false); return; }
        waiting_=true;
        const size_t max_bytes=std::max<uint64_t>(1,std::min<uint64_t>(1<<20,length_-sent_));
        auto weak=weak_from_this();
        try
        {
            producer_->RequestNext(max_bytes,[weak,max_bytes](HttpBodyChunk chunk) mutable {
                auto self=weak.lock(); if(!self) { return; }
                auto connection=self->connection_.lock(); if(!connection) { return; }
                connection->getLoop()->queueInLoop([weak,max_bytes,chunk=std::move(chunk)]() mutable {
                    if(auto self=weak.lock()) { self->OnChunk(max_bytes,std::move(chunk)); }
                });
            });
        }
        catch(...) { Abort(true); }
    }
    void OnChunk(size_t maximum,HttpBodyChunk chunk)
    {
        if(finished_) { return; }
        if(!waiting_) { Abort(true); return; }
        waiting_=false;
        auto connection=connection_.lock();
        if(!connection || !connection->connected()) { Abort(false); return; }
        const uint64_t size=chunk.bytes ? chunk.bytes->size() : 0;
        if(!chunk.error.empty() || size>maximum || size>length_-sent_ || (!size && !chunk.eof)
           || (chunk.eof && size!=length_-sent_))
        {
            HTTP_F_WARN("finite HTTP body producer violated length/EOF contract\n");
            Abort(true); return;
        }
        sent_+=size; block_=std::move(chunk.bytes); complete_body_=chunk.eof;
        if(size) { connection->send(block_->data(),block_->size()); }
        else { OnWritten(); }
    }
    std::weak_ptr<TcpConnection> connection_;
    HttpContextPtr context_;
    std::shared_ptr<HttpBodyProducer> producer_;
    SharedBytes::Ptr block_;
    uint64_t length_{0},sent_{0};
    bool close_{false},streaming_{false},waiting_{false},complete_body_{false},finished_{false};
};
}
void SendFiniteHttpResponse(TcpConnectionPtr connection,HttpContextPtr context,bool close)
{
    connection->getLoop()->runInLoop([connection,context=std::move(context),close] {
        auto sender=std::make_shared<ResponseSender>(connection,context,close);
        sender->Start();
    });
}
} // namespace kit_muduo::http
