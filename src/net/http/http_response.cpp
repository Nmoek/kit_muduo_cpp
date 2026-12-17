/**
 * @file http_response.cpp
 * @brief HTTP响应
 * @author Kewin Li
 * @version 1.0
 * @date 2025-05-30 15:31:59
 * @copyright Copyright (c) 2025 Kewin Li
 */
#include "net/http/http_response.h"
#include "base/util.h"
#include "net/net_log.h"

#include <sstream>
#include <iostream>
#include <stdexcept>


namespace kit_muduo::http {

static const char kSpace[] = " ";
static const char kCRLF[] = "\r\n";
static const char kColon[] = ":";


HttpResponse::HttpResponse()
    :state_code_(StateCode::kUnknow)
    ,version_(Version::kUnknow)
    ,connection_closed_(false)
    ,is_upgrade_(false)
{
    HTTP_DEBUG() << "HttpResponse::construct() " << this << std::endl;
}

HttpResponse::~HttpResponse()
{
    HTTP_DEBUG() << "~HttpResponse " << this <<  std::endl;

}

void HttpResponse::addHeader(const std::string& head, const std::string &val)
{
    SetOrReplaceHeader(headers_, head, val);
    if(IsHeaderName(head, "Content-Type"))
    {
        content_meta_ = ParseHttpContentType(val);
    }
}

std::string HttpResponse::getHeader(const std::string &key) const
{
    return GetHeaderIgnoreCase(headers_, key);
}

void HttpResponse::setHeaders(const std::unordered_map<std::string, std::string> &headers)
{
    headers_ = headers;
    content_meta_ = ParseHttpContentType(getHeader("Content-Type"));
}

void HttpResponse::setContentMeta(const ContentMeta& meta)
{
    setContentMeta(ContentMeta(meta));
}

void HttpResponse::setContentMeta(ContentMeta&& meta)
{
    content_meta_ = std::move(meta);
    const std::string content_type = ToContentTypeHeaderValue(content_meta_);
    if(content_type.empty())
    {
        EraseHeader(headers_, "Content-Type");
    }
    else
    {
        SetOrReplaceHeader(headers_, "Content-Type", content_type);
    }
}

void HttpResponse::setBodyData(const std::vector<char>& data)
{
    body_producer_.reset();
    body_data_.assign(data.begin(), data.end());
}

void HttpResponse::setBodyData(const std::string& data)
{
    body_producer_.reset();
    body_data_.assign(data.begin(), data.end());
}

void HttpResponse::appendBodyData(const char* start, size_t len)
{
    if(start == nullptr || len == 0)
    {
        return;
    }
    body_producer_.reset();
    body_data_.insert(body_data_.end(),
        reinterpret_cast<const uint8_t*>(start),
        reinterpret_cast<const uint8_t*>(start + len));
}

void HttpResponse::appendBodyData(const std::string& data)
{
    appendBodyData(data.data(), data.size());
}

void HttpResponse::appendBodyData(const std::vector<char>& data)
{
    body_producer_.reset();
    body_data_.insert(body_data_.end(), data.begin(), data.end());
}

void HttpResponse::appendBodyData(const std::vector<uint8_t>& data)
{
    body_producer_.reset();
    body_data_.insert(body_data_.end(), data.begin(), data.end());
}

std::string HttpResponse::bodyString() const
{
    return std::string(body_data_.begin(), body_data_.end());
}

void HttpResponse::setJson(const nlohmann::json& root)
{
    setBodyData(root.dump());
    setContentMeta(MakeContentMeta(KnownMediaType::kApplicationJson));
}

void HttpResponse::setText(const std::string& text)
{
    setBodyData(text);
    setContentMeta(MakeContentMeta(KnownMediaType::kTextPlain));
}

void HttpResponse::setOctetStream(std::vector<uint8_t> data)
{
    setBodyData(std::move(data));
    setContentMeta(MakeContentMeta(KnownMediaType::kApplicationOctetStream));
}

void HttpResponse::setBodyProducer(std::shared_ptr<HttpBodyProducer> producer)
{
    if(!producer) { throw std::invalid_argument("HTTP body producer cannot be null"); }
    body_data_.clear(); body_data_.shrink_to_fit();
    body_producer_=std::move(producer);
}

std::string HttpResponse::toHeaderString() const
{
    std::stringstream ss{""};
    ss << version_.toStr();
    ss << kSpace;
    ss << state_code_.toString();
    ss << kSpace;
    ss << state_code_.message();
    ss << kCRLF;

    auto headers = headers_;
    if(Version::kHttp11 == version_.toInt())
    {
        // 注意: Upgrade/close是互斥的
        if(!connection_closed_ && !is_upgrade_)
        {
            //对keep-alive模式参数配置 连接保持5秒，最多100次请求
            SetOrReplaceHeader(headers, "Connection", "Keep-Alive; timeout=5, max=100");
        }
        else if(!connection_closed_ && is_upgrade_)
        {
            SetOrReplaceHeader(headers, "Upgrade", "websocket");
            SetOrReplaceHeader(headers, "Connection", "Upgrade");
        }
        else
        {
            SetOrReplaceHeader(headers, "Connection", "close");
        }
        
    }

    ContentMeta content_meta = content_meta_;
    if(!content_meta.media_type.empty()
        && IsTextLikeContent(content_meta)
        && !GetContentTypeParam(content_meta, "charset"))
    {
        SetContentTypeParam(content_meta, "charset", "utf-8");
    }

    const std::string content_type = ToContentTypeHeaderValue(content_meta);
    if(!content_type.empty())
    {
        SetOrReplaceHeader(headers, "Content-Type", content_type);
    }

    const auto code = state_code_.toInt();
    EraseHeader(headers, "Transfer-Encoding");
    if((code >= 100 && code < 200) || code == 204)
    { EraseHeader(headers, "Content-Length"); }
    else
    { SetOrReplaceHeader(headers, "Content-Length", std::to_string(body_producer_ ? body_producer_->ContentLength() : body_data_.size())); }

    for(const auto &it : headers)
    {
        ss << it.first;
        ss << kColon << kSpace;
        ss << it.second;
        ss << kCRLF;
    }
    ss << kCRLF;
    return ss.str();
}

std::vector<uint8_t> HttpResponse::toBytes() const
{
    return serialize().wire_bytes;
}

HttpSerializedResponse HttpResponse::serialize(bool head_response) const
{
    if(body_producer_) { throw std::logic_error("streaming HTTP body must be sent asynchronously"); }
    const std::string header = toHeaderString();
    HttpSerializedResponse result;
    const auto code = state_code_.toInt();
    const bool no_body = head_response || (code >= 100 && code < 200) || code == 204 || code == 304;
    result.body_offset = header.size();
    result.body_length = no_body ? 0 : body_data_.size();
    result.wire_bytes.reserve(header.size() + result.body_length);
    result.wire_bytes.insert(result.wire_bytes.end(), header.begin(), header.end());
    if(!no_body) { result.wire_bytes.insert(result.wire_bytes.end(), body_data_.begin(), body_data_.end()); }
    return result;
}

std::string HttpResponse::toString() const
{
    const auto bytes = toBytes();
    return std::string(bytes.begin(), bytes.end());
}

}
