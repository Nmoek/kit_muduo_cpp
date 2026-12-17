/** @brief 历史 wire 捕获的分包、布局和限额回归。 */
#include "base/time_stamp.h"
#include "net/buffer.h"
#include "net/http/http_context.h"
#include "net/http/http_response.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <string>
using namespace kit_muduo;
using namespace kit_muduo::http;
namespace {
HttpParseLimits CaptureLimits()
{
    HttpParseLimits limits;
    limits.capture_wire = true;
    return limits;
}
std::string BodyView(const HttpWireCapture& capture)
{
    std::string result;
    for(const auto& r : capture.body_ranges)
    {
        EXPECT_LE(r.offset + r.length, capture.bytes->size());
        if(r.offset + r.length <= capture.bytes->size())
        { result.append(reinterpret_cast<const char*>(capture.bytes->data() + r.offset), r.length); }
    }
    return result;
}
std::string WireView(const HttpWireCapture& capture)
{ return std::string(reinterpret_cast<const char*>(capture.bytes->data()), capture.bytes->size()); }
}

// 思路：固定消息按不同粒度到达，wire 和逻辑 body 必须不受分片影响。
// 示例：chunk A(abc)、chunk B(de) 带扩展和 trailer，body=abcde，wire 保留 framing。
TEST(HttpWireCapture, ChunkedAndContentLengthSurviveEverySplit)
{
    const std::string chunked = "\r\nPOST /c HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
        "3;ext=v\r\nabc\r\n2\r\nde\r\n0\r\nX-Trail: yes\r\n\r\n";
    const std::string fixed = "POST /c HTTP/1.1\r\nContent-Length: 5\r\n\r\nabcde";
    for(const auto& wire : {fixed, chunked})
    {
        for(const size_t split : {1U, 3U, 7U, 17U, 4096U})
        {
            HttpContext context(CaptureLimits());
            Buffer input;
            for(size_t i = 0; i < wire.size(); i += split)
            {
                input.append(wire.data() + i, std::min(split, wire.size() - i));
                ASSERT_TRUE(context.parseRequest(input, TimeStamp(123000000)));
            }
            ASSERT_TRUE(context.gotAll());
            EXPECT_EQ(context.request()->method().toInt(), HttpRequest::Method::kPost);
            EXPECT_EQ(context.request()->version().toInt(), Version::kHttp11);
            auto capture = context.takeWireCapture();
            EXPECT_EQ(WireView(capture), wire);
            EXPECT_EQ(BodyView(capture), "abcde");
            EXPECT_EQ(capture.body_size, 5U);
            EXPECT_FALSE(capture.truncated);
            EXPECT_TRUE(context.bodyRanges().empty());
        }
    }
}

// 思路：一段输入包含下一条请求，只消费当前消息；复用暂停的 parser 后基准和 error_pos 必须重置。
// 示例：完整 A + B 的半条，下一次补齐 B，A/B 的 wire、body、时间戳分别独立。
TEST(HttpWireCapture, PipelinePauseResumeHasIndependentCoordinatesAndFirstTime)
{
    const std::string first = "POST /a HTTP/1.1\r\nContent-Length: 1\r\n\r\nA";
    const std::string second = "\r\nPOST /b HTTP/1.1\r\nContent-Length: 2\r\n\r\nBC";
    HttpContext context(CaptureLimits());
    Buffer input;
    const std::string combined = first + second.substr(0, 20);
    input.append(combined.data(), combined.size());
    ASSERT_TRUE(context.parseRequest(input, TimeStamp(1000)));
    ASSERT_TRUE(context.gotAll());
    EXPECT_EQ(input.readableBytes(), 20U);
    auto capture = context.takeWireCapture();
    EXPECT_EQ(WireView(capture), first);
    EXPECT_EQ(BodyView(capture), "A");
    ASSERT_TRUE(context.parseRequest(input, TimeStamp(2000)));
    EXPECT_FALSE(context.gotAll());
    input.append(second.data() + 20, second.size() - 20);
    ASSERT_TRUE(context.parseRequest(input, TimeStamp(3000)));
    ASSERT_TRUE(context.gotAll());
    EXPECT_EQ(context.request()->receiveTime().millSeconds(), 2000);
    capture = context.takeWireCapture();
    EXPECT_EQ(WireView(capture), second);
    EXPECT_EQ(BodyView(capture), "BC");
    EXPECT_EQ(input.readableBytes(), 0U);
}

// 思路：wire 包括头，body 未超限也可能触发 wire 限制；拒绝后只保留有界前缀样本。
// 示例：64 字节 wire 上限，100 字节 body；采样 16 字节不能误从末尾开始截取。
TEST(HttpWireCapture, WireLimitRejectsRatherThanPublishingTruncatedSuccess)
{
    auto limits = CaptureLimits();
    limits.max_wire_capture_bytes = 64;
    limits.max_error_capture_bytes = 16;
    HttpContext context(limits);
    const std::string wire = "POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n" + std::string(100, 'x');
    EXPECT_FALSE(context.parseRequest(wire, TimeStamp(1000)));
    EXPECT_EQ(context.parseError(), HttpParseError::kBodyTooLarge);
    auto capture = context.takeWireCapture();
    EXPECT_TRUE(capture.over_limit);
    EXPECT_TRUE(capture.truncated);
    EXPECT_EQ(WireView(capture), wire.substr(0, 16));
}

// 思路：错误在第二片中出现；已保存的第一片不能再次复制，样本应等于原输入前缀。
// 示例：合法首行 + 非法 header，采样=两片连接后的原字节。
TEST(HttpWireCapture, ErrorSampleDoesNotRepeatConsumedPrefix)
{
    auto limits = CaptureLimits();
    limits.max_error_capture_bytes = 64;
    HttpContext context(limits);
    const std::string first = "POST / HTTP/1.1\r\n";
    const std::string second = "Broken Header\r\n\r\n";
    ASSERT_TRUE(context.parseRequest(first, TimeStamp(1000)));
    EXPECT_FALSE(context.parseRequest(second, TimeStamp(1000)));
    const auto capture = context.takeWireCapture();
    EXPECT_EQ(WireView(capture), first + second);
    EXPECT_FALSE(capture.truncated);
}

// 思路：响应布局由同一次序列化产生，覆盖二进制、HEAD 和禁止 body 的状态码。
// 示例：00 01 ff 在普通 200 的尾部，HEAD/204 不发送这些字节，204 没有 Content-Length。
TEST(HttpWireCapture, SerializedResponseDescribesExactlyTheSentBody)
{
    HttpResponse response;
    response.setVersion(Version::kHttp11);
    response.setStateCode(200);
    response.setBodyData(std::vector<uint8_t>{0, 1, 255});
    auto result = response.serialize();
    EXPECT_EQ(result.body_length, 3U);
    ASSERT_EQ(result.body_offset + result.body_length, result.wire_bytes.size());
    EXPECT_EQ(result.wire_bytes.back(), 255);
    auto head = response.serialize(true);
    EXPECT_EQ(head.body_length, 0U);
    EXPECT_EQ(head.body_offset, head.wire_bytes.size());
    EXPECT_NE(std::string(head.wire_bytes.begin(), head.wire_bytes.end()).find("Content-Length: 3"), std::string::npos);
    response.setStateCode(204);
    result = response.serialize();
    EXPECT_EQ(result.body_length, 0U);
    EXPECT_EQ(result.body_offset, result.wire_bytes.size());
    EXPECT_EQ(std::string(result.wire_bytes.begin(), result.wire_bytes.end()).find("Content-Length:"), std::string::npos);
}

// 思路：管理 HTTP 默认不捕获成功 wire，首片时间固定；业务 capture 不改变全局默认限制。
// 示例：POST 头/body 分两次到达，时间分别 10/20，最终 receiveTime 仍为 10。
TEST(HttpWireCapture, DefaultContextDoesNotRetainSuccessfulWire)
{
    HttpContext context;
    EXPECT_TRUE(context.parseRequest("POST / HTTP/1.1\r\nContent-Length: 2\r\n\r\n", TimeStamp(10)));
    EXPECT_TRUE(context.parseRequest("ok", TimeStamp(20)));
    EXPECT_EQ(context.request()->receiveTime().millSeconds(), 10);
    EXPECT_TRUE(context.wireCapture().empty());
    EXPECT_TRUE(context.bodyRanges().empty());
}

// 思路：拒绝 oversized Content-Length 时尚未触发 onBody，仍记录完整有界诊断并报告 413 类型。
// 示例：body 上限 4，声明 5 的请求不能以 gotAll=true 的成功 capture 发布。
TEST(HttpWireCapture, DeclaredBodyLimitHasNoPayloadRanges)
{
    auto limits = CaptureLimits(); limits.max_body_bytes = 4;
    HttpContext context(limits);
    const std::string wire = "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\n12345";
    EXPECT_FALSE(context.parseRequest(wire, TimeStamp(10)));
    EXPECT_EQ(context.parseError(), HttpParseError::kBodyTooLarge);
    EXPECT_FALSE(context.gotAll());
    const auto capture = context.takeWireCapture();
    EXPECT_EQ(WireView(capture), wire);
    EXPECT_TRUE(capture.body_ranges.empty());
}
