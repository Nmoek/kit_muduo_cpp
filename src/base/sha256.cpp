/**
 * @file sha256.cpp
 * @brief 流式 SHA-256 计算器
 * @author Kewin Li
 * @version 1.0
 * @date 2026-12-01 16:40:53
 * @copyright Copyright (c) 2026 Kewin Li
 */
#include "base/sha256.h"

#include <cassert>
#include <openssl/evp.h>
#include <stdexcept>

namespace kit_muduo {

struct Sha256Stream::Impl
{
    EVP_MD_CTX *ctx{nullptr};
    bool finalized{false};

    ~Impl()
    {
        if(ctx)
        {
            EVP_MD_CTX_free(ctx);
            ctx = nullptr;
        }
    }

    void init()
    {
        if(nullptr == ctx)
        {
            ctx = EVP_MD_CTX_new();
            if(nullptr == ctx)
            {
                throw std::runtime_error("Sha256Stream: EVP_MD_CTX_new failed");
            }
        }

        if(1 != EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr))
        {
            throw std::runtime_error("Sha256Stream: EVP_DigestInit_ex failed");
        }
        finalized = false;
    }
};

Sha256Stream::Sha256Stream()
    :impl_(std::make_unique<Impl>())
{
    assert(impl_);
    impl_->init();
}



Sha256Stream::~Sha256Stream() = default;

void Sha256Stream::Update(const void* data, size_t size)
{
    if(impl_->finalized)
    {
        throw std::runtime_error("Sha256Stream: update after finalize");
    }
    if(0 == size)
    {
        return;
    }

    if(nullptr == data)
    {
        throw std::runtime_error("Sha256Stream: null data with non-zero size");
    }

    if(1 != EVP_DigestUpdate(impl_->ctx, data, size))
    {
        throw std::runtime_error("Sha256Stream: EVP_DigestUpdate failed");
    }
}


std::string Sha256Stream::HexDigest()
{
    if(impl_->finalized)
    {
        throw std::runtime_error("Sha256Stream: already finalized");
    }
    uint8_t digest[EVP_MAX_MD_SIZE] = {0};
    unsigned int digest_len = 0;
    if(1 != EVP_DigestFinal_ex(impl_->ctx, digest, &digest_len))
    {
        throw std::runtime_error("Sha256Stream: EVP_DigestFinal_ex failed");
    }
    impl_->finalized = true;

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(static_cast<size_t>(digest_len) * 2);
    for(int i = 0; i < digest_len; ++i)
    {
        out.push_back(kHex[(digest[i] >> 4) & 0x0F]);
        out.push_back(kHex[digest[i] & 0x0F]);
    }
    return out;
}

void Sha256Stream::Reset()
{
    impl_->init();
}


std::string Sha256Stream::HexOf(const void* data, size_t size)
{
    Sha256Stream stream;
    stream.Update(data, size);
    return stream.HexDigest();
}




} // namespace kit_muduo
