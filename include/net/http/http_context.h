/**
 * @file http_context.h
 * @brief HTTP上下文
 * @author Kewin Li
 * @version 1.0
 * @date 2025-05-29 20:18:00
 * @copyright Copyright (c) 2025 Kewin Li
 */
#ifndef __KIT_HTTP_CONTEXT_H__
#define __KIT_HTTP_CONTEXT_H__

#include "net/http/http_content_codec.h"
#include "base/shared_bytes.h"
#include "net/http/http_request.h"
#include "net/call_backs.h"
#include "net/http/http_parser.h"

#include <memory>
#include <atomic>
#include <string>
#include <unordered_map>

namespace kit_muduo {

class Buffer;
class TimeStamp;

namespace http {

struct HttpWireCapture
{
    kit_muduo::SharedBytes::Ptr bytes;
    std::vector<kit_muduo::ByteRange> body_ranges;
    uint64_t body_size{0};
    bool truncated{false};
    bool over_limit{false};
};

class HttpContext
{
public:
    /**
     * @brief 解析有限状态机
     */
    enum HttpParseState
    {
        kExpectRequestLine,
        kExpectHeaders,
        kExpectBody,
        kGotAll,
    };


    explicit HttpContext(HttpParseLimits limits = {});
    ~HttpContext() = default;

    bool parseRequest(const std::string &data, TimeStamp receiveTime);
    bool parseRequest(Buffer &buf, TimeStamp receiveTime);

    bool parseResponse(const std::string &data, TimeStamp receiveTime);
    bool parseResponse(Buffer &buf, TimeStamp receiveTime);
    HttpParseState state() const { return state_; }
    void setState(HttpParseState state) { state_ = state; }

    void setParseError(HttpParseError error) { error_ = error; }
    HttpParseError parseError() const { return error_; }

    bool gotAll() const { return kGotAll == state_; }

    HttpRequestPtr request() { return request_; }
    HttpResponsePtr response() { return response_; }

    std::string routeParam(const std::string& key) const
    {
       return request_->getRouteParam(key);
    }

    std::string queryParam(const std::string& key) const
    {
       return request_->getQureyParam(key);
    }

    void setAttribute(const std::string &key, const std::string &value)
    {
        attributes_[key] = value;
    }

    std::string attribute(const std::string &key) const
    {
        auto it = attributes_.find(key);
        return it == attributes_.end() ? "" : it->second;
    }

    const std::vector<uint8_t>& rawCapture() const { return raw_capture_; }
    std::vector<uint8_t>& rawCapture() { return raw_capture_; }

    const std::vector<uint8_t>& wireCapture() const { return wire_capture_; }
    std::vector<uint8_t>& wireCapture() { return wire_capture_; }
    const std::vector<kit_muduo::ByteRange>& bodyRanges() const { return body_ranges_; }
    std::vector<kit_muduo::ByteRange>& bodyRanges() { return body_ranges_; }
    uint64_t capturedBodySize() const { return captured_body_size_; }
    void addCapturedBodyBytes(uint64_t bytes) { captured_body_size_ += bytes; }
    bool wireOverLimit() const { return wire_over_limit_; }
    void markWireOverLimit() { wire_over_limit_ = true; }
    bool wireTruncated() const { return wire_truncated_; }
    void markWireTruncated() { wire_truncated_ = true; }
    HttpWireCapture takeWireCapture();
    int64_t receiveStartedMonotonicMs() const { return receive_started_monotonic_ms_; }

    bool responseInFlight() const { return response_inflight_; }
    void markResponseInFlight() { response_inflight_=true; }
    void setResponseAbort(std::function<void()> callback) { response_abort_=std::move(callback); }
    void abortResponse() { if(response_abort_) { auto callback=std::move(response_abort_); callback(); } }
    void setMaybeUpgrade(bool flag) { maybeUpgrade_ = flag; }
    bool maybeUpgrade() const { return maybeUpgrade_; }

    template<typename T>
    kit_muduo::http::ContentCodecResult bindJson(T &obj)
    {
        return kit_muduo::http::ContentDecodePipeline<T>::Decode(makeContentView(), obj, {kit_muduo::http::ContentCodecFormat::kJson});
    }

    template<typename T>
    kit_muduo::http::ContentCodecResult bindMultipart(T &obj)
    {
        return kit_muduo::http::ContentDecodePipeline<T>::Decode(makeContentView(), obj, {kit_muduo::http::ContentCodecFormat::kMultipartFormData});
    }


private:
    void prepareNextMessage();
    kit_muduo::http::ContentView makeContentView() const;

private:
    /// @brief HTTP报文解析状态
    HttpParseState  state_{kExpectRequestLine};
    /// @brief HTTP报文解析错误提示
    HttpParseError error_{HttpParseError::kNone};
    /// @brief HTTP请求报文
    HttpRequestPtr request_;
    /// @brief  HTTP响应报文
    HttpResponsePtr response_;
    /// @brief HTTP报文解析器
    std::shared_ptr<HttpParser> parser_;
    std::unordered_map<std::string, std::string> attributes_;
    /// @brief 简单判断是否应该走upgrade路径
    bool maybeUpgrade_{false};
    /// @brief 用于解析失败捕获raw bytes
    bool response_inflight_{false};
    std::function<void()> response_abort_;
    std::vector<uint8_t> raw_capture_;
    std::vector<uint8_t> wire_capture_;
    std::vector<kit_muduo::ByteRange> body_ranges_;
    uint64_t captured_body_size_{0};
    bool wire_over_limit_{false};
    bool wire_truncated_{false};
    bool receive_started_{false};
    int64_t receive_started_monotonic_ms_{0};
};




}
}
#endif
