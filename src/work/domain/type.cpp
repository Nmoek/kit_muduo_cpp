/**
 * @file type.cpp
 * @brief 外部-内部类型转换
 * @author ljk5
 * @version 1.0
 * @date 2025-08-25 15:23:28
 * @copyright Copyright (c) 2025 HIKRayin
 */
#include "domain/type.h"
#include "domain/protocol_interaction.h"

using namespace kit_muduo::http;

namespace kit_domain {

InteractionPayloadKind ContentMetaToInteractionKind(const kit_muduo::http::ContentMeta& meta)
{
    if(IsJsonLikeContent(meta))
    {
        return InteractionPayloadKind::kJson;
    }
    if(IsXmlLikeContent(meta))
    {
        return InteractionPayloadKind::kXml;
    }
    if(IsTextLikeContent(meta))
    {
        return InteractionPayloadKind::kText;
    }
    if(meta.parsed_media_type.type == "image")
    {
        return InteractionPayloadKind::kImage;
    }
    if(meta.parsed_media_type.type == "audio")
    {
        return InteractionPayloadKind::kAudio;
    }
    if(meta.parsed_media_type.type == "video")
    {
        return InteractionPayloadKind::kVideo;
    }
    if(meta.media_type == "application/pdf")
    {
        return InteractionPayloadKind::kPdf;
    }
    if(meta.media_type == "multipart/form-data")
    {
        return InteractionPayloadKind::kMultiForm;
    }
    if(meta.media_type == "application/zip"
        || meta.media_type == "application/x-zip-compressed"
        || meta.media_type == "application/gzip"
        || meta.media_type == "application/x-gzip"
        || meta.media_type == "application/x-tar"
        || meta.media_type == "application/x-7z-compressed"
        || meta.media_type == "application/x-rar-compressed")
    {
        return InteractionPayloadKind::kArchive;
    }
    return InteractionPayloadKind::kUnknown;
}





ProtocolType ProtocolTypeFromString(const std::string &type)
{
    if("HTTP" == type) return ProtocolType::kHttp;
    else if("TCP" == type) return ProtocolType::kCustomTcp;
    else if("HTTPS" == type) return ProtocolType::kHttps;
    
    return ProtocolType::kUnknown;
}

std::string ProtocolTypeToString(ProtocolType type)
{
    if(ProtocolType::kHttp == type) return "HTTP";
    else if(ProtocolType::kCustomTcp == type) return "TCP";
    else if(ProtocolType::kHttps == type) return "HTTPS";
    
    return "";
}

ProtocolBodyType ProtocolBodyTypeFromString(const std::string &type)
{
    if("none" == type) return ProtocolBodyType::kNone;
    else if("empty" == type) return ProtocolBodyType::kEmpty;
    else if("json" == type) return ProtocolBodyType::kJson;
    else if("xml" == type) return ProtocolBodyType::kXml;
    else if("text" == type) return ProtocolBodyType::kText;
    else if("multiform" == type) return ProtocolBodyType::kMultiForm;
    else if("image" == type) return ProtocolBodyType::kImage;
    else if("binary" == type) return ProtocolBodyType::kBinary;
    return ProtocolBodyType::kNone;
}

std::string ProtocolBodyTypeToString(ProtocolBodyType type)
{
    if(ProtocolBodyType::kNone == type) return "none";
    else if(ProtocolBodyType::kEmpty == type) return "empty";
    else if(ProtocolBodyType::kJson == type) return "json";
    else if(ProtocolBodyType::kXml == type) return "xml";
    else if(ProtocolBodyType::kText == type) return "text";
    else if(ProtocolBodyType::kMultiForm == type) return "multiform";
    else if(ProtocolBodyType::kImage == type) return "image";
    else if(ProtocolBodyType::kBinary == type) return "binary";

    return "";
}

InteractionPayloadKind ProtocolBodyTypeToInterKind(ProtocolBodyType type)
{
    switch (type) 
    {
        case ProtocolBodyType::kEmpty: 
            return InteractionPayloadKind::kEmpty;
        case ProtocolBodyType::kJson:
            return InteractionPayloadKind::kJson;
        case ProtocolBodyType::kText:
            return InteractionPayloadKind::kText;
        case ProtocolBodyType::kXml:
            return InteractionPayloadKind::kXml;
        case ProtocolBodyType::kMultiForm:
            return InteractionPayloadKind::kMultiForm;
        case ProtocolBodyType::kImage:
            return InteractionPayloadKind::kImage;
        case ProtocolBodyType::kBinary:
            return InteractionPayloadKind::kBinary;
        default:
            return InteractionPayloadKind::kUnknown;
    }
}

kit_muduo::http::ContentCodecFormat ProtocolBodyTypeToContentCodecFormat(ProtocolBodyType type)
{
    using kit_muduo::http::ContentCodecFormat;

    switch(type)
    {
        case ProtocolBodyType::kJson:
            return ContentCodecFormat::kJson;
        case ProtocolBodyType::kXml:
            return ContentCodecFormat::kXml;
        case ProtocolBodyType::kText:
            return ContentCodecFormat::kText;
        case ProtocolBodyType::kMultiForm:
            return ContentCodecFormat::kMultipartFormData;
        case ProtocolBodyType::kBinary:
            return ContentCodecFormat::kBinary;
        default:
            return ContentCodecFormat::kNone;
    }
}

kit_muduo::http::ContentMeta ProtocolBodyTypeToHttpContentMeta(ProtocolBodyType type)
{
    using kit_muduo::http::KnownMediaType;
    using kit_muduo::http::MakeContentMeta;

    switch(type)
    {
        case ProtocolBodyType::kJson:
            return MakeContentMeta(KnownMediaType::kApplicationJson);
        case ProtocolBodyType::kXml:
            return MakeContentMeta(KnownMediaType::kApplicationXml);
        case ProtocolBodyType::kText:
            return MakeContentMeta(KnownMediaType::kTextPlain);
        case ProtocolBodyType::kMultiForm:
            return MakeContentMeta(KnownMediaType::kMultipartFormData);
        case ProtocolBodyType::kBinary:
            return MakeContentMeta(KnownMediaType::kApplicationOctetStream);
        default:
            return MakeContentMeta(KnownMediaType::kUnknown);
    }
}


std::string ProtocolSideToString(ProtocolSide side)
{
    if(ProtocolSide::kRequest == side)
    {
        return "request";
    }
    else if(ProtocolSide::kResponse == side)
    {
        return "response";
    }
    return "";
}

} // namespace kit_domain
