/**
 * @file sha256.h
 * @brief 流式 SHA-256 计算器
 * @author Kewin Li
 * @version 1.0
 * @date 2026-12-01 16:36:10
 * @copyright Copyright (c) 2026 Kewin Li
 */
#ifndef __KIT_SHA256_H__
#define __KIT_SHA256_H__

#include "base/noncopyable.h"

#include <string>
#include <memory>

namespace kit_muduo {


/**
 * @brief 流式 SHA-256，用于边写对象边计算摘要，避免聚合大 buffer
 *
 * 用法：
 *   Sha256Stream digest;
 *   while(有数据) { digest.Update(chunk, len); }
 *   std::string hex = digest.HexDigest();   // 64 字符小写 hex
 *
 * HexDigest() 之后对象进入已 finalize 状态，继续 Update 会抛异常；
 * 需要复用时先调用 Reset()。
 */
class Sha256Stream: Noncopyable
{
public:
    Sha256Stream();
    ~Sha256Stream();

    /**
     * @brief 追加数据
     * @param data 数据指针，size 为 0 时允许为 nullptr
     * @param size 字节数
     * @throw std::runtime_error 已 finalize 或底层失败
     */
    void Update(const void* data, size_t size);

    /**
     * @brief 结算并返回 64 字符小写 hex 摘要
     * @return std::string
     */
    std::string HexDigest();


    /**
     * @brief  重置为初始状态，可重新开始计算
     */
    void Reset();

public:
    /// @brief 一次性计算，便于小数据场景
    static std::string HexOf(const void* data, size_t size);

private:
    struct Impl;

    std::unique_ptr<Impl> impl_;
};



} // namespace kit_muduo
#endif //__KIT_SHA256_H__
