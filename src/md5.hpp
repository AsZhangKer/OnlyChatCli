#pragma once
// 精简 MD5 实现，用于按 Minecraft 规则从用户名派生离线 UUID
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace mist {

namespace md5detail {

struct Ctx {
    uint32_t a = 0x67452301, b = 0xefcdab89, c = 0x98badcfe, d = 0x10325476;
    uint32_t lo = 0, hi = 0;
    unsigned char buf[64]{};
    size_t len = 0;
};

inline uint32_t rotl(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

inline void step(Ctx& ctx, const unsigned char* p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613,
        0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193,
        0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d,
        0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
        0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
        0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
        0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244,
        0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
        0xeb86d391};
    static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                              5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t M[16];
    for (int i = 0; i < 16; ++i) {
        M[i] = static_cast<uint32_t>(p[i * 4]) | (static_cast<uint32_t>(p[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(p[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(p[i * 4 + 3]) << 24);
    }
    uint32_t A = ctx.a, B = ctx.b, C = ctx.c, D = ctx.d;
    for (int i = 0; i < 64; ++i) {
        uint32_t F;
        int g;
        if (i < 16) {
            F = (B & C) | (~B & D);
            g = i;
        } else if (i < 32) {
            F = (D & B) | (~D & C);
            g = (5 * i + 1) % 16;
        } else if (i < 48) {
            F = B ^ C ^ D;
            g = (3 * i + 5) % 16;
        } else {
            F = C ^ (B | ~D);
            g = (7 * i) % 16;
        }
        const uint32_t tmp = D;
        D = C;
        C = B;
        B = B + rotl(A + F + K[i] + M[g], S[i]);
        A = tmp;
    }
    ctx.a += A;
    ctx.b += B;
    ctx.c += C;
    ctx.d += D;
}

inline void update(Ctx& ctx, const void* data, size_t n) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    ctx.lo += static_cast<uint32_t>(n);
    if (ctx.lo < n) ++ctx.hi;
    while (n > 0) {
        const size_t take = std::min(n, sizeof(ctx.buf) - ctx.len);
        std::memcpy(ctx.buf + ctx.len, p, take);
        ctx.len += take;
        p += take;
        n -= take;
        if (ctx.len == sizeof(ctx.buf)) {
            step(ctx, ctx.buf);
            ctx.len = 0;
        }
    }
}

inline std::string hex(const Ctx& ctx) {
    unsigned char out[16];
    const uint32_t v[4] = {ctx.a, ctx.b, ctx.c, ctx.d};
    for (int i = 0; i < 4; ++i) {
        out[i * 4] = static_cast<unsigned char>(v[i]);
        out[i * 4 + 1] = static_cast<unsigned char>(v[i] >> 8);
        out[i * 4 + 2] = static_cast<unsigned char>(v[i] >> 16);
        out[i * 4 + 3] = static_cast<unsigned char>(v[i] >> 24);
    }
    char buf[33];
    for (int i = 0; i < 16; ++i) std::snprintf(buf + i * 2, 3, "%02x", out[i]);
    return std::string(buf, 32);
}

}  // namespace md5detail

inline std::string md5Hex(const std::string& input) {
    md5detail::Ctx ctx;
    md5detail::update(ctx, input.data(), input.size());
    const uint64_t bits = static_cast<uint64_t>(input.size()) * 8;
    unsigned char pad[72]{};
    size_t padLen = 0;
    pad[padLen++] = 0x80;
    while ((input.size() + padLen) % 64 != 56) pad[padLen++] = 0;
    for (int i = 0; i < 8; ++i) pad[padLen++] = static_cast<unsigned char>(bits >> (i * 8));
    md5detail::update(ctx, pad, padLen);
    return md5detail::hex(ctx);
}

// 按原版规则生成离线模式 UUID：MD5("OfflinePlayer:" + name)，再将第 6 字节高 4 位置为 3
inline std::string offlineUuid(const std::string& name) {
    const std::string h = md5Hex("OfflinePlayer:" + name);
    std::string out = h;
    out.insert(8, "-");
    out.insert(13, "-");
    out.insert(18, "-");
    out.insert(23, "-");
    // 版本号 3（第 15 个十六进制字符）
    if (out.size() > 16) out[14] = '3';
    // variant（第 20 个十六进制字符置为 8/9/a/b）
    if (out.size() > 20) {
        const char c = out[19];
        char v = (c >= '8' && c <= 'b') ? c : '8';
        out[19] = v;
    }
    return out;
}

}  // namespace mist
