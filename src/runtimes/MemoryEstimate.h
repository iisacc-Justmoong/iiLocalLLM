#pragma once
#include <string>
#include <cstdint>

#include "Runtime.h"
#include <limits>

namespace iiLocalLLM::detail {
inline std::uint64_t kvReservation(std::uint64_t layers, std::uint64_t heads, std::uint64_t key, std::uint64_t value, int tokens, int contextSlots)
{
    if (tokens < 1 || contextSlots < 1) throw Error(ErrorCode::InvalidArgument, std::string("Context reservation dimensions must be positive"));
    if (!layers || !heads || !key || !value) return 0;
    std::uint64_t bytes = 2; // f16 K/V. Runtime scratch and allocator overhead are reserved separately.
    if (key > 1048576 || value > 1048576) throw Error(ErrorCode::ResourceLimit, std::string("Invalid attention dimensions"));
    for (auto factor : {layers, heads, key + value, std::uint64_t(tokens), std::uint64_t(contextSlots)}) {
        if (factor > std::numeric_limits<std::uint64_t>::max() / bytes)
            throw Error(ErrorCode::ResourceLimit, std::string("Context memory estimate overflows"));
        bytes *= factor;
    }
    return bytes;
}

// GGML stores Q8_0 and Q4_0 in blocks of 32 values, including a 2-byte scale.
// llama.cpp rounds each context to 256 tokens. This is an estimate of KV
// tensor payloads, not a reservation of GPU memory or a total process limit.
inline std::uint64_t llamaKvReservation(std::uint64_t layers, std::uint64_t heads, std::uint64_t key, std::uint64_t value,
                                  int tokens, int contextSlots, LlamaKvCache cache)
{
    if (tokens < 1 || contextSlots < 1)
        throw Error(ErrorCode::InvalidArgument, std::string("Context reservation dimensions must be positive"));
    if (!layers || !heads || !key || !value) return 0;
    if (key > 1048576 || value > 1048576)
        throw Error(ErrorCode::ResourceLimit, std::string("Invalid attention dimensions"));
    if (cache != LlamaKvCache::F16 && cache != LlamaKvCache::Q8_0 && cache != LlamaKvCache::Q4_0)
        throw Error(ErrorCode::InvalidArgument, std::string("Unsupported llama KV cache type"));
    auto multiply = [](std::uint64_t left, std::uint64_t right) {
        if (right && left > std::numeric_limits<std::uint64_t>::max() / right)
            throw Error(ErrorCode::ResourceLimit, std::string("Context memory estimate overflows"));
        return left * right;
    };
    // Unsupported head widths cannot safely claim a quantized saving.
    if (key % 32 || value % 32) cache = LlamaKvCache::F16;
    const auto combined = key + value; // each dimension was bounded above
    std::uint64_t bytes = cache == LlamaKvCache::F16 ? multiply(combined, 2)
        : multiply(combined / 32, cache == LlamaKvCache::Q8_0 ? 34 : 18);
    const std::uint64_t paddedTokens = (std::uint64_t(tokens) + 255) / 256 * 256;
    for (const auto factor : {layers, heads, paddedTokens, std::uint64_t(contextSlots)}) bytes = multiply(bytes, factor);
    return bytes;
}
} // namespace iiLocalLLM::detail
