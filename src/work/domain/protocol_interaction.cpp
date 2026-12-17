/**
 * @file protocol_interaction.cpp
 * @brief 测试协议项交互详情
 * @author Kewin Li
 * @version 1.0
 * @date 2026-07-01 23:09:32
 * @copyright Copyright (c) 2026 Kewin Li
 */
#include "base/bytes_codec.h"
#include "base/util.h"
#include "domain/domain_log.h"
#include "domain/type.h"
#include "net/http/http_content.h"
#include "net/http/http_content_codec.h"
#include "net/http/multiform.h"
#include "net/net_data_converter.h"
#include "domain/protocol_interaction.h"
#include "domain/http_project_server.h"

using namespace kit_muduo;
using namespace kit_muduo::http;

namespace kit_domain {

namespace {


void AssignTextPrefix(InteractionBody &body, const std::vector<uint8_t> &data, size_t max_bytes)
{
    body.kind = InteractionPayloadKind::kText;
    body.text = Utf8SafePrefix(data.data(), data.size(), max_bytes);
    body.captured_size = body.text.size();
    body.truncated = body.captured_size < data.size();
}

void AssignHexPrefix(InteractionBody &body, const std::vector<uint8_t> &data, size_t max_bytes)
{
    const size_t captured_size = std::min(data.size(), max_bytes);
    std::vector<uint8_t> prefix(data.begin(), data.begin() + captured_size);

    body.kind = InteractionPayloadKind::kBinary;
    body.captured_size = captured_size;
    body.truncated = captured_size < data.size();
    body.text = BytesToHexString(prefix);
}



/**
 * @brief 通过Http的`Content-Type`推导更具体的Body数据类型(Http、类Http协议可用)
 * @param media_type 
 * @return InteractionPayloadKind 
 */
InteractionPayloadKind GuessBinaryKindFromContentType(const std::string &media_type, bool is_multiform = false)
{
    ContentMeta meta;
    if(!is_multiform)
    {
        meta = kit_muduo::http::ParseHttpContentType(media_type);
        if(meta.media_type.empty())
        {
            return InteractionPayloadKind::kBinary;
        }
    }
    else
    {
        meta = kit_muduo::http::ParseMultiformPartContentType(media_type);
        if(meta.media_type.empty())
        {
            return InteractionPayloadKind::kText;
        }
    }
    return ContentMetaToInteractionKind(meta);
}

}

InteractionBody& InteractionBody::fillJsonBdoy(const std::vector<uint8_t> &data, bool is_utf8_safe, const std::string &utf8_error, const InteractionCaptureOptions & options)
{
    if(!is_utf8_safe)
    {
        INTERAC_F_ERROR("body utf-8 invalid: \n", utf8_error.c_str());
        AssignHexPrefix(*this, data, options.capture_max_hex_bytes);
        this->error_message = "json body utf-8 invalid : " + utf8_error;
        return *this;
    }

    auto result = JsonCodec::Validate({
        .data = data.data(),
        .size = data.size(),
    });

    if(!result.ok)
    {
        INTERAC_F_ERROR("json validate error: %s\n", result.message.c_str());

        AssignTextPrefix(*this, data, options.capture_max_text_bytes);
        error_message = std::move(result.message);
        return *this;
    }

    kind = InteractionPayloadKind::kJson;
    text = Utf8SafePrefix(data.data(), data.size(), options.capture_max_text_bytes);
    captured_size = text.size();
    truncated = captured_size < data.size();


    return *this;
}

InteractionBody& InteractionBody::fillXmlBdoy(const std::vector<uint8_t> &data, bool is_utf8_safe, const std::string &utf8_error, const InteractionCaptureOptions & options)
{
    if(!is_utf8_safe)
    {
        INTERAC_F_ERROR("body utf-8 invalid: %s\n", utf8_error.c_str());

        AssignHexPrefix(*this, data, options.capture_max_hex_bytes);
        this->error_message = "xml body utf-8 invalid : " + utf8_error;
        return *this;
    }

    auto result = XmlCodec::Validate({
        .data = data.data(),
        .size = data.size(),
    });

    if(!result.ok)
    {
        INTERAC_F_ERROR("xml validate error: %s\n", result.message.c_str());

        AssignTextPrefix(*this, data, options.capture_max_text_bytes);
        error_message = std::move(result.message);
        return *this;
    }

    kind = InteractionPayloadKind::kXml;
    text = Utf8SafePrefix(data.data(), data.size(), options.capture_max_text_bytes);
    captured_size = text.size();
    truncated = captured_size < data.size();

    return *this;
}

InteractionBody& InteractionBody::fillTextBdoy(const std::vector<uint8_t> &data, bool is_utf8_safe, const std::string &utf8_error, const InteractionCaptureOptions &options)
{
    if(!is_utf8_safe)
    {
        INTERAC_F_ERROR("body utf-8 invalid: %s\n", utf8_error.c_str());

        AssignHexPrefix(*this, data, options.capture_max_hex_bytes);
        this->error_message = "text body utf-8 invalid : " + utf8_error;
        return *this;
    }

    kind = InteractionPayloadKind::kText;
    text = Utf8SafePrefix(data.data(), data.size(), options.capture_max_text_bytes);
    captured_size = text.size();
    truncated = captured_size < data.size();

    return *this;
}

InteractionBody& InteractionBody::fillMultiFormBdoy(const std::vector<uint8_t> &data, 
    const InteractionPayloadHint &hint,
    const ProtocolSide &side,
    const std::string &flag, 
    const InteractionCaptureOptions & options,
    std::vector<BinarySidecar> &sidecars)
{
    this->kind = InteractionPayloadKind::kMultiForm;
    this->size = data.size();
    this->sha1 = Sha1BytesBase64Helper(data);
    this->captured_size =  std::min(data.size(), options.capture_max_binary_attachment_bytes);
    this->truncated = this->captured_size < data.size();

    // 被截断无法解析
    if(this->truncated)
    {
        INTERAC_F_INFO("body multiform truncated! size[%lu], captured_size[%s]\n", this->size, this->captured_size);

        // 直接当二进制解析
        return fillBinaryBdoy(data, hint, side, flag, options, sidecars);
    }

    MultiForm form;
    auto result = ContentDecoder<MultiForm, ContentCodecFormat::kMultipartFormData>::Decode(ContentView{
        .data = data.data(),
        .size = data.size(),
        .meta = hint.content_meta,
    }, form);
    if(!result.ok)
    {
        INTERAC_F_ERROR("body parse to multi-form-data error! field[%s]:%s\n", result.field.c_str(), result.message.c_str());

        AssignHexPrefix(*this, data, options.capture_max_hex_bytes);
        this->error_message = "body parse to multi-form-data error!";
        return *this;
    }


    int32_t idx = 1;
    for(auto &field : form.fields())
    {
        const FormPart& part = field.second.front();

        INTERAC_F_DEBUG("body multiform field info: name[%s], filename[%s], media_type[%s], size[%lu]\n", part.name.c_str(), part.filename.c_str(), part.meta.media_type.c_str(), part.data.size());
        
        const auto part_kind = ContentMetaToInteractionKind(part.meta);
        

        std::string part_text;

        uint64_t part_captured_size =  std::min(part.data.size(), options.capture_max_binary_attachment_bytes);
        const bool part_truncated = part_captured_size < part.data.size();
        bool part_binary_available = !part_truncated && part_captured_size == part.data.size();

        switch (part_kind)
        {
            case InteractionPayloadKind::kEmpty:
            case InteractionPayloadKind::kJson:
            case InteractionPayloadKind::kXml:
            case InteractionPayloadKind::kText:
            {
                part_text.assign(part.data.begin(), part.data.begin() + part_captured_size);
                part_binary_available = false; // 不追加到二进制帧中
                break;
            }
            case InteractionPayloadKind::kImage:
            case InteractionPayloadKind::kBinary:
            {
                // donothing
                break;
            }
            default:
            {
                AssignHexPrefix(*this, data, options.capture_max_hex_bytes);
                this->error_message = "body multi-form-data part kind invalid!";
                return *this;
            }
        }
        std::string part_flag = flag + "." + "multiform" + "." + std::to_string(idx++);

        const std::string& part_sha1 = Sha1BytesBase64Helper(part.data);

        InteractionAttachmentRef ref{
            .attachment_id = part_flag + ":" + part_sha1.substr(0, 16),
            .side = ProtocolSideToString(side),
            .flag = part_flag,
            .kind = part_kind, 
            .text = std::move(part_text),
            .size = part.data.size(),
            .captured_size = part_captured_size,
            .truncated = part_truncated,
            .binary_available = part_binary_available,
            .sha1 = part_sha1,
        };

        attachments.push_back(ref);

        // 二进制数据完整未截断 追加到二进制帧缓存
        if(ref.binary_available)
        {
            sidecars.push_back(BinarySidecar{
                .attachment_ref = ref,
                .bytes = kit_muduo::SharedByteRanges::FromBytes(part.data),
            });
        }
    }

    return *this;
}

InteractionBody& InteractionBody::fillBinaryBdoy(const std::vector<uint8_t> &data, 
    const InteractionPayloadHint &hint, 
    const ProtocolSide &side, 
    const std::string &flag, 
    const InteractionCaptureOptions & options, 
    std::vector<BinarySidecar> &sidecars)
{
    // 默认按二进制处理
    this->kind = InteractionPayloadKind::kBinary;
    if(ProtocolType::kHttp == hint.protocol_type
        || ProtocolType::kHttps == hint.protocol_type)
    {
        this->kind = GuessBinaryKindFromContentType(hint.content_meta.media_type);
    }

    this->size = data.size();
    this->sha1 = Sha1BytesBase64Helper(data);

    // 注意 这里只有CustomTcp使用
    if(hint.prefer_hex_text_for_binary)
    {
        this->captured_size = static_cast<size_t>(std::min(data.size(), options.capture_max_hex_bytes));
        this->truncated = captured_size < data.size();

        this->text = BytesToHexString(std::vector<uint8_t>(data.begin(), data.begin() + captured_size));
    }
    else
    {
    
        this->captured_size =  std::min(data.size(), options.capture_max_binary_attachment_bytes);
        this->truncated = this->captured_size < data.size();

        InteractionAttachmentRef ref{
            .attachment_id = flag + ":" + sha1.substr(0, 16),
            .side = ProtocolSideToString(side),
            .flag = flag,
            .kind = this->kind, 
            .size = data.size(),
            .captured_size = this->captured_size,
            .truncated = this->truncated,
            .binary_available = !this->truncated && this->captured_size == data.size(),
            .sha1 = sha1,
        };

        attachments.push_back(ref);

        // 二进制数据完整未截断 追加到二进制帧缓存
        if(ref.binary_available)
        {
            sidecars.push_back(BinarySidecar{
                .attachment_ref = ref,
                .bytes = kit_muduo::SharedByteRanges::FromBytes(data),
            });
        }
    
    }

    return *this;
}

InteractionBody InteractionBody::BuildFromView(SharedByteRanges::Ptr data,
    const InteractionPayloadHint& hint, ProtocolSide side,
    const InteractionCaptureOptions& options, std::vector<BinarySidecar>& sidecars)
{
    InteractionBody body;
    body.expect_kind = ProtocolBodyTypeToInterKind(hint.expect_body_type);
    if(!data || data->empty()) { return body; }
    body.size = data->size();
    body.sha1 = Sha1BytesBase64Helper(*data);
    auto type = hint.expect_body_type;
    if(type == ProtocolBodyType::kNone &&
       (hint.protocol_type == ProtocolType::kHttp || hint.protocol_type == ProtocolType::kHttps))
    { type = GuessProtocolBodyTypeFromContentMeta(hint.content_meta); }
    const std::string flag = ProtocolSideToString(side) + ".body";
    if(type == ProtocolBodyType::kMultiForm)
    {
        body.kind = InteractionPayloadKind::kMultiForm;
        body.captured_size = data->size();
        try
        {
            const auto boundary = GetContentTypeParam(hint.content_meta, "boundary");
            if(!boundary) { throw std::invalid_argument("multipart boundary missing"); }
            const auto parts = MultiForm::ParseLayout(*data, *boundary);
            size_t index = 0;
            for(const auto& part : parts)
            {
                auto bytes = data->Slice(part.body_offset, part.body_length);
                auto kind = ContentMetaToInteractionKind(part.metadata.meta);
                if(kind == InteractionPayloadKind::kUnknown) { kind = InteractionPayloadKind::kBinary; }
                InteractionAttachmentRef ref;
                ref.side = ProtocolSideToString(side);
                ref.flag = flag + ".multiform." + std::to_string(++index);
                ref.kind = kind; ref.size = bytes->size();
                ref.sha1 = Sha1BytesBase64Helper(*bytes);
                ref.attachment_id = ref.flag + ":" + ref.sha1.substr(0, 16);
                const bool text = kind == InteractionPayloadKind::kText || kind == InteractionPayloadKind::kJson
                    || kind == InteractionPayloadKind::kXml || kind == InteractionPayloadKind::kEmpty;
                ref.captured_size = std::min<uint64_t>(bytes->size(), text ? options.capture_max_text_bytes
                    : options.capture_max_binary_attachment_bytes);
                ref.truncated = ref.captured_size < ref.size;
                ref.binary_available = !text && !ref.truncated;
                if(text)
                {
                    const auto prefix = bytes->Prefix(ref.captured_size);
                    ref.text = Utf8SafePrefix(prefix.data(), prefix.size(), prefix.size());
                    ref.captured_size = ref.text.size(); ref.truncated = ref.captured_size < ref.size;
                }
                body.attachments.push_back(ref);
                if(ref.binary_available) { sidecars.push_back({ref, std::move(bytes)}); }
            }
            return body;
        }
        catch(const std::exception&)
        {
            body.error_message = "multipart preview parse failed";
            AssignHexPrefix(body, data->Prefix(options.capture_max_hex_bytes), options.capture_max_hex_bytes);
            body.size = data->size(); body.truncated = body.captured_size < body.size;
            return body;
        }
    }
    if(type == ProtocolBodyType::kJson || type == ProtocolBodyType::kXml || type == ProtocolBodyType::kText)
    {
        const auto prefix = data->Prefix(std::max(options.capture_max_text_bytes, options.capture_max_hex_bytes));
        std::vector<BinarySidecar> ignored;
        body = BuildFromBytes(prefix, hint, side, options, ignored);
        body.size = data->size(); body.sha1 = Sha1BytesBase64Helper(*data);
        body.truncated = body.captured_size < body.size;
        if(data->size() > prefix.size())
        {
            // 对完整 body 才能声称 JSON/XML 校验失败；预览截断不代表源内容损坏。
            body.kind = ProtocolBodyTypeToInterKind(type);
            body.error_message.clear();
        }
        return body;
    }
    body.kind = (hint.protocol_type == ProtocolType::kHttp || hint.protocol_type == ProtocolType::kHttps)
        ? GuessBinaryKindFromContentType(hint.content_meta.media_type) : InteractionPayloadKind::kBinary;
    if(hint.prefer_hex_text_for_binary)
    {
        body.text = BytesToHexString(data->Prefix(options.capture_max_hex_bytes));
        body.captured_size = std::min<uint64_t>(data->size(), options.capture_max_hex_bytes);
        body.truncated = body.captured_size < body.size;
    }
    else
    {
        body.captured_size = std::min<uint64_t>(data->size(), options.capture_max_binary_attachment_bytes);
        body.truncated = body.captured_size < body.size;
        InteractionAttachmentRef ref;
        ref.attachment_id = flag + ":" + body.sha1.substr(0, 16);
        ref.side = ProtocolSideToString(side); ref.flag = flag; ref.kind = body.kind;
        ref.size = body.size; ref.captured_size = body.captured_size;
        ref.truncated = body.truncated; ref.binary_available = !body.truncated; ref.sha1 = body.sha1;
        body.attachments.push_back(ref);
        if(ref.binary_available) { sidecars.push_back({ref, std::move(data)}); }
    }
    return body;
}

InteractionBody InteractionBody::BuildFromBytes(const std::vector<uint8_t> &data, const InteractionPayloadHint &hint, const ProtocolSide &side, const InteractionCaptureOptions &options, std::vector<BinarySidecar> &sidecars)
{
    InteractionBody body;
    body.size = data.size();
    ProtocolBodyType expect_body_type = hint.expect_body_type;
    body.expect_kind = ProtocolBodyTypeToInterKind(expect_body_type);
    body.sha1 = Sha1BytesBase64Helper(data);

    if(data.empty())
    {
        body.kind = InteractionPayloadKind::kEmpty;
        body.size = body.captured_size = 0;
        return body;
    }
    
    const std::string& flag = ProtocolSideToString(side) + "." + "body";

    std::string utf8_error;
    bool is_utf8_safe = IsUtf8Safe(data.data(), data.size(), utf8_error);
    
    // 这里需要思考, 应该按配置格式解析还是按实际格式解析
    // 这里比较复杂了： 请求侧和响应侧不一样，http和tcp又不一样
    if(ProtocolBodyType::kNone == hint.expect_body_type
        && (ProtocolType::kHttp == hint.protocol_type || ProtocolType::kHttps == hint.protocol_type))
    {
        // HTTP类协议可以兜底MIME类型
        expect_body_type = GuessProtocolBodyTypeFromContentMeta(hint.content_meta);
    }

    switch (expect_body_type)
    {
        case ProtocolBodyType::kJson: return body.fillJsonBdoy(data, is_utf8_safe, utf8_error, options);
        case ProtocolBodyType::kXml: return body.fillXmlBdoy(data, is_utf8_safe, utf8_error, options);
        case ProtocolBodyType::kText: return body.fillTextBdoy(data, is_utf8_safe, utf8_error, options);
        case ProtocolBodyType::kMultiForm: return body.fillMultiFormBdoy(data, hint, side, flag, options, sidecars);
        default:
            return body.fillBinaryBdoy(data, hint, side, flag, options, sidecars);
    }
}

 InteractionRawPacket InteractionRawPacket::BuildRawPacketFromBytes(const std::vector<uint8_t> &data,
    const ProtocolSide &side,
    const InteractionCaptureOptions &options,
    std::vector<BinarySidecar> &sidecars)
{
    InteractionRawPacket raw;
    raw.kind = InteractionPayloadKind::kBinary;
    raw.size = data.size();
    raw.captured_size = std::min(options.capture_max_hex_bytes, data.size());
    raw.sha1 = Sha1BytesBase64Helper(data);
    raw.truncated = raw.captured_size < data.size();

    const std::string &flag = ProtocolSideToString(side) + "." + "raw_packet";

    raw.raw_hex = BytesToHexString(std::vector<uint8_t>(data.begin(),  data.begin() + raw.captured_size));

    return raw;
}


}
