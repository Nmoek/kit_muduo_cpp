/**
 * @file http_context.cpp
 * @brief HTTP上下文
 * @author Kewin Li
 * @version 1.0
 * @date 2025-05-29 22:25:23
 * @copyright Copyright (c) 2025 Kewin Li
 */
#include "net/http/http_context.h"

#include "net/buffer.h"
#include "net/http/http_content.h"
#include "net/net_log.h"
#include "net/http/http_request.h"
#include "net/http/http_response.h"
#include "base/util.h"
#include "net/http/http_parser.h"

#include <algorithm>
#include "net/http/http_context.h"


using namespace kit_muduo;

namespace kit_muduo {
namespace http {

HttpContext::HttpContext(HttpParseLimits limits)
    :state_(kExpectRequestLine)
    ,request_(std::make_shared<HttpRequest>())
    ,response_(std::make_shared<HttpResponse>())
    ,parser_(std::make_shared<LLhttpParser>(this, limits))
    ,maybeUpgrade_(false)
{

}


// 有限状态机 解析
bool HttpContext::parseRequest(Buffer &buf, TimeStamp receiveTime)
{
    prepareNextMessage();
    parser_->setType(HttpParser::ReqType);
    if(!receive_started_ && buf.readableBytes() > 0)
    {
        receive_started_ = true;
        receive_started_monotonic_ms_ = TimeStamp::MonotonicNowMs();
        request_->setReceiveTime(receiveTime);
    }
    bool ok = parser_->parse(buf);

    return ok;
}

bool HttpContext::parseRequest(const std::string &data, TimeStamp receiveTime)
{
    prepareNextMessage();
    parser_->setType(HttpParser::ReqType);
    if(!receive_started_ && !data.empty())
    {
        receive_started_ = true;
        receive_started_monotonic_ms_ = TimeStamp::MonotonicNowMs();
        request_->setReceiveTime(receiveTime);
    }
    bool ok = parser_->parse(data);

    return ok;
}


bool HttpContext::parseResponse(Buffer &buf, TimeStamp receiveTime)
{
    prepareNextMessage();
    parser_->setType(HttpParser::RespType);
    if(!receive_started_ && buf.readableBytes() > 0)
    {
        receive_started_ = true;
        receive_started_monotonic_ms_ = TimeStamp::MonotonicNowMs();
        response_->setReceiveTime(receiveTime);
    }
    bool ok = parser_->parse(buf);
    return ok;
}

bool HttpContext::parseResponse(const std::string &data, TimeStamp receiveTime)
{
    prepareNextMessage();
    parser_->setType(HttpParser::RespType);
    if(!receive_started_ && !data.empty())
    {
        receive_started_ = true;
        receive_started_monotonic_ms_ = TimeStamp::MonotonicNowMs();
        response_->setReceiveTime(receiveTime);
    }
    bool ok = parser_->parse(data);
    return ok;
}
void HttpContext::prepareNextMessage()
{
    if(!gotAll()) { return; }
    state_ = kExpectRequestLine;
    error_ = HttpParseError::kNone;
    request_ = std::make_shared<HttpRequest>();
    response_ = std::make_shared<HttpResponse>();
    maybeUpgrade_ = false;
    receive_started_ = false;
    receive_started_monotonic_ms_ = 0;
    raw_capture_.clear();
    wire_capture_.clear();
    body_ranges_.clear();
    captured_body_size_ = 0;
    wire_over_limit_ = false;
    wire_truncated_ = false;
    attributes_.clear();
}

HttpWireCapture HttpContext::takeWireCapture()
{
    HttpWireCapture result;
    result.bytes = wire_capture_.empty() ? kit_muduo::SharedBytes::Empty()
        : kit_muduo::FreezeSharedBytes(std::move(wire_capture_));
    result.body_ranges = std::move(body_ranges_);
    result.body_size = captured_body_size_;
    result.truncated = wire_truncated_;
    result.over_limit = wire_over_limit_;
    wire_capture_.clear();
    body_ranges_.clear();
    captured_body_size_ = 0;
    wire_truncated_ = false;
    wire_over_limit_ = false;
    return result;
}

ContentView HttpContext::makeContentView() const
{
    const auto &body_data = request_->bodyData();
    
    return {
        .data = body_data.data(),
        .size = body_data.size(),
        .meta = request_->contentMeta(),
    };
}

}
}
