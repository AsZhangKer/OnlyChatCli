// Mistcraft Client —— 运行日志
//
// 前端把「发给后端什么 / 后端回了什么 / 自己做了什么」原样落到 client.log，
// 配合 bridge 的 bridge.log，出问题时两份对照就能定位。
//
// 日志是排查用的，不做脱敏假设：不写 token（token 本来就在 Node 侧），
// 只写 NDJSON 事件本身。
#pragma once

#include <windows.h>

#include <cstdio>
#include <ctime>
#include <mutex>
#include <share.h>
#include <string>

namespace mist {
namespace logx {

#ifdef MISTCRAFT_NO_LOG
inline void open(const std::wstring&) {}
inline void close() {}
inline void write(const char*, const std::string&) {}
#else
inline std::mutex& mtx() {
    static std::mutex m;
    return m;
}
inline FILE*& file() {
    static FILE* f = nullptr;
    return f;
}
inline int& counter() {
    static int c = 0;
    return c;
}

// 把控制字符转成可见形式，避免 ANSI 转义把日志搅乱
inline std::string sanitize(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u == 0x1B) {
            out += "\\e";
        } else if (u < 0x20 && c != '\t') {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02x", u);
            out += buf;
        } else {
            out += c;
        }
    }
    return out;
}

inline void open(const std::wstring& path) {
    std::lock_guard<std::mutex> lk(mtx());
    // _SH_DENYNO：允许别的程序（记事本、PowerShell）在客户端运行时读取日志
    FILE* f = _wfsopen(path.c_str(), L"wb", _SH_DENYNO);
    if (f) file() = f;
}

inline void close() {
    std::lock_guard<std::mutex> lk(mtx());
    if (file()) {
        std::fflush(file());
        std::fclose(file());
        file() = nullptr;
    }
}

inline void write(const char* tag, const std::string& msg) {
    std::lock_guard<std::mutex> lk(mtx());
    FILE* f = file();
    if (!f) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[40];
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                  st.wMilliseconds);
    std::fprintf(f, "[%s] [%-4s] %s\n", ts, tag, sanitize(msg).c_str());
    // 每条都刷盘：出问题时用户能直接打开日志看，不用等退出
    std::fflush(f);
}

#endif

}  // namespace logx
}  // namespace mist
