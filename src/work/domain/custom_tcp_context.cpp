/**
 * @file custom_tcp_context.cpp
 * @brief 自定义TCP上下文
 * @author ljk5
 * @version 1.0
 * @date 2025-11-03 16:20:15
 * @copyright Copyright (c) 2025 Kewin Li
 */
#include "domain/custom_tcp_field_type_traits.h"
#include "domain/domain_log.h"
#include "base/time_stamp.h"
#include "net/buffer.h"
#include "domain/custom_tcp_context.h"
#include "domain/custom_tcp_message.h"
#include "domain/custom_tcp_pattern.h"
#include "domain/custom_tcp_project_server.h"
#include <stdexcept>

using namespace kit_muduo;

namespace kit_domain {

namespace {

inline CustomTcpProjectServer *CheckServerNull(CustomTcpProjectServer *server)
{
    if(!server)
    {
        throw std::invalid_argument("custom tcp context construct failed: server null!");
    }
    return server;
}
}

CustomTcpContext::CustomTcpContext(CustomTcpProjectServer *server)
    :server_(CheckServerNull(server))
    ,state_(kExpectHeader)
    ,result_(CustomTcpParseResult{
        .status = CustomTcpParseStatus::kOk,
        .message = "parse ok",
    })
    ,remain_bytes_len_(0)
{
    request_ = std::make_shared<CustomTcpMessage>();
    response_ = std::make_shared<CustomTcpMessage>();

    CUSTOM_F_DEBUG("CustomTcpContext::construct() %p\n", this);
}

CustomTcpContext::~CustomTcpContext()
{
    CUSTOM_F_DEBUG("CustomTcpContext::~CustomTcpContext() %p\n", this);
}

CustomTcpParseResult CustomTcpContext::parseRequest(const std::vector<char> &data, kit_muduo::TimeStamp receiveTime)
{
    Buffer buf;
    buf.append(data.data(), data.size());
    return parseRequest(buf, receiveTime);
}

inline static void ShowField(const FieldValue& field_value)
{
    const auto& spec = field_value.spec;
    CUSTOM_F_DEBUG("name[%s], type[%s] byte_pos[%d], byte_len[%d], value[%s] Field extract success!\n",
        spec.name.c_str(), FieldTypeToString(spec.type).c_str(), spec.byte_pos, spec.byte_len, field_value.hex().c_str());
}

CustomTcpParseResult CustomTcpContext::parseRequest(kit_muduo::Buffer &buf, kit_muduo::TimeStamp receiveTime)
{
    if(!receive_started_ && buf.readableBytes() > 0)
    {
        receive_started_ = true;
        receive_started_monotonic_ms_ = kit_muduo::TimeStamp::MonotonicNowMs();
        request_->setRecordTime(receiveTime);
    }
    const auto fail = [&](CustomTcpParseStatus status, const char* message) {
        const uint64_t known_bytes = wire_capture_.size() + buf.readableBytes();
        if(wire_capture_.size() > limits_.max_error_capture_bytes)
        { wire_capture_.resize(limits_.max_error_capture_bytes); }
        const size_t sample = std::min(buf.readableBytes(),
            limits_.max_error_capture_bytes - wire_capture_.size());
        wire_capture_.insert(wire_capture_.end(), buf.peek(), buf.peek() + sample);
        raw_capture_ = wire_capture_;
        wire_truncated_ = known_bytes > wire_capture_.size();
        result_.status = status; result_.message = message;
        return result_;
    };
    const auto pattern = server_->GetPatternInfo();
    if(!pattern) { return fail(CustomTcpParseStatus::kInternalError, "missing TCP pattern"); }
    while(state_ != kGotAll)
    {
        if(state_ == kExpectHeader)
        {
            const size_t header_size = pattern->spec().header_bytes;
            if(header_size > limits_.max_wire_capture_bytes)
            {
                wire_over_limit_ = true;
                return fail(CustomTcpParseStatus::kParseError, "TCP frame exceeds wire limit");
            }
            const size_t available = std::min(buf.readableBytes(), header_size);
            const std::vector<uint8_t> header(buf.peek(), buf.peek() + available);
            auto parsed = pattern->parseHeader(header);
            if(!parsed.ok())
            {
                if(parsed.status == CustomTcpPattern::ParseHeaderResult::kNonMinLength)
                { return result_; }
                return fail(CustomTcpParseStatus::kParseError, "parse error");
            }
            if(parsed.remain_body_bytes > limits_.max_wire_capture_bytes - header_size)
            {
                wire_over_limit_ = true;
                return fail(CustomTcpParseStatus::kParseError, "TCP frame exceeds wire limit");
            }
            const auto callback = server_->findCBByFuncCode(parsed.function_code);
            if(!callback) { return fail(CustomTcpParseStatus::kFuncCodeNotFound, "func code not found"); }
            request_->setFunctionCodeHex(parsed.function_code);
            result_.cb = callback;
            for(auto& field : parsed.fields_value) { request_->addField(field); }
            remain_bytes_len_ = static_cast<int64_t>(parsed.remain_body_bytes);
            wire_capture_.insert(wire_capture_.end(), buf.peek(), buf.peek() + header_size);
            buf.reset(header_size);
            state_ = remain_bytes_len_ > 0 ? kExpectBody : kGotAll;
        }
        else
        {
            const size_t take = std::min<uint64_t>(buf.readableBytes(), remain_bytes_len_);
            request_->appendBodyData(buf.peek(), take);
            wire_capture_.insert(wire_capture_.end(), buf.peek(), buf.peek() + take);
            buf.reset(take);
            remain_bytes_len_ -= take;
            if(remain_bytes_len_ > 0) { return result_; }
            state_ = kGotAll;
        }
    }
    return result_;
}

kit_muduo::SharedBytes::Ptr CustomTcpContext::takeWireCapture()
{
    auto bytes = kit_muduo::FreezeSharedBytes(std::move(wire_capture_));
    wire_capture_.clear();
    return bytes;
}

bool CustomTcpContext::parseResponse(const std::string &data, const CustomPatternInfo& parse_pattern_info, kit_muduo::TimeStamp receiveTime)
{
    return false;

}
bool CustomTcpContext::parseResponse(kit_muduo::Buffer &buf, const CustomPatternInfo& parse_pattern_info, kit_muduo::TimeStamp receiveTime)
{
    return false;

}

void CustomTcpContext::reset()
{
    /*注意 buffer不能清*/
    state_ = kExpectHeader;
    remain_bytes_len_ = 0;
    wire_capture_.clear(); raw_capture_.clear();
    wire_over_limit_ = false; wire_truncated_ = false;
    receive_started_ = false; receive_started_monotonic_ms_ = 0;
    request_.reset();
    response_.reset();
    result_ = CustomTcpParseResult{};
    request_ = std::make_shared<CustomTcpMessage>();
    response_ = std::make_shared<CustomTcpMessage>();
}



}
