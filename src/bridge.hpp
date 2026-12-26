// Mistcraft Client —— 后端进程桥接
//
// 把 Node 协议后端当成一个「黑盒子进程」来管：
//   - 建三根管道（stdin / stdout / stderr）
//   - 独立线程读 stdout，按行切分成 NDJSON 事件入队
//   - stderr 直接落到日志文件，永远不会污染事件流
//
// 这样 C++ 侧完全不关心协议细节，Node 侧也完全不知道界面长什么样。
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mist {

class Bridge {
public:
    Bridge() = default;
    ~Bridge() { stop(); }

    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    // 按顺序找第一个存在的文件；都找不到返回空串。
    // 用于「新命名优先、旧命名兜底」，让新旧两种目录布局都能跑。
    static std::wstring firstExisting(const std::wstring& dir,
                                      std::initializer_list<const wchar_t*> names) {
        for (const wchar_t* n : names) {
            std::wstring p = dir + n;
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
        }
        return std::wstring();
    }

    // 后端类型：
    //   Auto —— 优先 Go（1.20.x），找不到再回退 Node
    //   Go   —— 强制 Go，1.20.x 及以下（ViaVersion 兼容的更高版本也行）
    //   Node —— 强制 Node，1.17~26.x 全版本（需要 node_modules）
    //   Rust —— 强制 26.x（azalea main）
    //   Rust12111 / Rust1218 / Rust1215 —— 强制对应的 1.21.x 协议版本
    enum class Backend { Auto, Go, Node, Rust, Rust12111, Rust1218, Rust1215 };

    // workDir = bridge 脚本所在目录；返回是否成功拉起进程
    bool start(const std::wstring& workDir, const std::wstring& scriptName = L"bridge.js",
               const std::wstring& logPath = L"bridge.log", Backend backend = Backend::Auto) {
#ifdef MISTCRAFT_NO_LOG
        if (backend != Backend::Go && backend != Backend::Auto) return false;
        backend = Backend::Go;
#endif
        // 记住启动参数，restart() 要用
        workDir_ = workDir;
        scriptName_ = scriptName;
        logPath_ = logPath;
        backendWanted_ = backend;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        sa.lpSecurityDescriptor = nullptr;

        HANDLE inRead = nullptr, inWrite = nullptr;
        HANDLE outRead = nullptr, outWrite = nullptr;
        if (!CreatePipe(&inRead, &inWrite, &sa, 0)) return false;
        if (!CreatePipe(&outRead, &outWrite, &sa, 0)) {
            CloseHandle(inRead);
            CloseHandle(inWrite);
            return false;
        }
        // 我们自己用的那两端不要被子进程继承
        SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

#ifdef MISTCRAFT_NO_LOG
        HANDLE errFile = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (errFile == INVALID_HANDLE_VALUE) {
            CloseHandle(inRead); CloseHandle(inWrite);
            CloseHandle(outRead); CloseHandle(outWrite);
            return false;
        }
#else
        // stderr → 日志文件，便于出问题时查。
        //
        // 这里必须用 OPEN_ALWAYS（追加），不能用 CREATE_ALWAYS：自动降级会在一次
        // 连接里换好几个后端，每换一个就重开日志文件，用覆盖写的话用户复测完只剩
        // 最后一个后端的日志，前面卡住的那个（真正出问题的）全被冲掉了。
        // 文件超过 4 MB 就删掉重来，避免无限增长。
        {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fad)) {
                const unsigned long long size =
                    (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                if (size > 4ull * 1024 * 1024) DeleteFileW(logPath.c_str());
            }
        }
        HANDLE errFile = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                                     OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (errFile != INVALID_HANDLE_VALUE) {
            SetFilePointer(errFile, 0, nullptr, FILE_END);
        } else {
            errFile = nullptr;
        }

#endif

        // 后端选择：
        //   Auto —— 优先 Go 单文件后端（无运行时依赖、体积小、内存低），找不到再回退 Node
        //   Go   —— 强制 Go，缺失就失败（用户明确要轻量版）
        //   Node —— 强制 Node，用于需要 1.17~26.x 全版本支持的场合
        //   Rust —— 强制 Rust（azalea），跑 26.x 协议
        //   Rust12111 / Rust1218 / Rust1215 —— 强制对应的 1.21.x 协议版本
        //
        // 为什么要按版本分这么多个 exe：Minecraft 客户端协议必须和服务器精确匹配，
        // 而 azalea 一个版本只实现一个 MC 版本，所以每个 1.21.x 都是独立构建。
        // 后端文件名按「协议号」命名，和目录结构一起改成更直观的布局：
        //   res\bridge-777.exe  —— 26.3（协议 777），同时兼容 1.21.11(774) / 1.20.1(763)
        //   res\bridge-774.exe  —— 1.21.11 专用（旧 Rust 后端，留作备份）
        //   res\bridge-772.exe  —— 1.21.8 冒充版
        //
        // 为了不破坏老版本目录（bridge\mistcraft-bridge.exe），下面每个都在
        // 「新名字找不到时回退到旧名字」。
        const std::wstring goExe = firstExisting(workDir, {
            L"\\bridge-777.exe", L"\\mistcraft-bridge.exe",
        });
        const std::wstring rust12111Exe = firstExisting(workDir, {
            L"\\bridge-774.exe", L"\\mistcraft-bridge-12111.exe",
        });
        const std::wstring rust1218Exe = firstExisting(workDir, {
            L"\\bridge-772.exe", L"\\mistcraft-bridge-1218.exe",
        });
        // 26.x 旧的 azalea 后端已经被自研协议栈（bridge-777）取代；
        // 1.21.5 后端早就放弃了。这两个名字只是为了兼容旧目录。
        const std::wstring rustExe = firstExisting(workDir, {
            L"\\bridge-777-rust.exe", L"\\mistcraft-bridge-rust.exe",
        });
        const std::wstring rust1215Exe = firstExisting(workDir, {
            L"\\bridge-775.exe", L"\\mistcraft-bridge-1215.exe",
        });

        const bool hasGo = !goExe.empty();
        const bool hasRust = !rustExe.empty();

        // 三个 1.21.x 后端共用一套启动逻辑，先挑出要用哪个
        std::wstring forced;
        Backend forcedKind = Backend::Go;
        switch (backend) {
            case Backend::Rust:      forced = rustExe;      forcedKind = Backend::Rust;      break;
            case Backend::Rust12111: forced = rust12111Exe; forcedKind = Backend::Rust12111; break;
            case Backend::Rust1218:  forced = rust1218Exe;  forcedKind = Backend::Rust1218;  break;
            case Backend::Rust1215:  forced = rust1215Exe;  forcedKind = Backend::Rust1215;  break;
            default: break;
        }

        const bool wantRust = !forced.empty() || backend == Backend::Rust ||
                              backend == Backend::Rust12111 || backend == Backend::Rust1218 ||
                              backend == Backend::Rust1215;
        const bool wantGo = !wantRust && ((backend == Backend::Go) || (backend == Backend::Auto && hasGo));

        std::wstring launcher;
        std::wstring cmdline;
        if (wantRust) {
            if (forced.empty()) {
                // 指定了某个版本后端但文件不存在：26.x 的回退到 Go（自研协议栈支持 777）
                if (backend == Backend::Rust && hasGo) {
                    launcher = goExe;
                    cmdline = L"\"" + goExe + L"\"";
                    backendKind_ = Backend::Go;
                } else {
                    CloseHandle(inRead); CloseHandle(inWrite);
                    CloseHandle(outRead); CloseHandle(outWrite);
                    if (errFile) CloseHandle(errFile);
                    return false;   // 指定了某个版本后端但文件不存在
                }
            } else {
                launcher = forced;
                cmdline = L"\"" + launcher + L"\"";
                backendKind_ = forcedKind;
            }
        } else if (wantGo) {
            if (!hasGo) {
                CloseHandle(inRead); CloseHandle(inWrite);
                CloseHandle(outRead); CloseHandle(outWrite);
                if (errFile) CloseHandle(errFile);
                return false;   // 强制 Go 但文件不存在
            }
            launcher = goExe;
            cmdline = L"\"" + goExe + L"\"";
            backendKind_ = Backend::Go;
        } else {
            launcher = findNode();
            cmdline = L"\"" + launcher + L"\" \"" + workDir + L"\\" + scriptName + L"\"";
            backendKind_ = Backend::Node;
        }
        // Go 后端额外监视父进程句柄：即使外部环境不允许加入 Job（或 Job
        // 创建失败），主程序被强杀后 Go 后端也会自行退出，不留后台残留。
        if (backendKind_ == Backend::Go) {
            cmdline = L"\"" + launcher + L"\" --parent-pid " +
                      std::to_wstring(GetCurrentProcessId());
        }
        std::wstring cwd = workDir;

        // 显式列出要继承的句柄。仅靠 bInheritHandles=TRUE 在部分环境下
        // 子进程拿不到正确的 stdin，这里用 STARTUPINFOEX 指定句柄列表。
        HANDLE inheritHandles[3];
        int inheritCount = 0;
        inheritHandles[inheritCount++] = inRead;
        inheritHandles[inheritCount++] = outWrite;
        if (errFile) inheritHandles[inheritCount++] = errFile;

        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<char> attrBuf(attrSize > 0 ? attrSize : 1);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
        bool attrOk = (attrSize > 0) && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
        if (attrOk) {
            attrOk = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                               inheritHandles,
                                               sizeof(HANDLE) * static_cast<SIZE_T>(inheritCount),
                                               nullptr, nullptr) != FALSE;
        }

        STARTUPINFOEXW siex{};
        siex.StartupInfo.cb = sizeof(siex);
        siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        siex.StartupInfo.hStdInput = inRead;
        siex.StartupInfo.hStdOutput = outWrite;
        siex.StartupInfo.hStdError = errFile ? errFile : outWrite;
        siex.StartupInfo.wShowWindow = SW_HIDE;
        siex.lpAttributeList = attrOk ? attrs : nullptr;

        // 把后端加入 Job Object：父进程无论正常退出、崩溃还是被直接关闭，
        // Windows 都会自动杀掉后端及其子进程，避免残留 mistcraft-bridge.exe。
        if (!job_) {
            job_ = CreateJobObjectW(nullptr, nullptr);
            if (job_) {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
                limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation,
                                             &limits, sizeof(limits))) {
                    CloseHandle(job_);
                    job_ = nullptr;
                }
            }
        }

        PROCESS_INFORMATION pi{};
        std::wstring mutableCmd = cmdline;
        // 不挂起创建：父进程若恰好在 CreateProcess 与 AssignProcessToJobObject
        // 之间被强杀，挂起的子进程没人能回收，会变成永不退出的残留进程。
        // 直接启动后，即使没来得及加入 Job，父进程死亡关闭 stdin 也会让后端退出。
        DWORD flags = CREATE_NO_WINDOW;
        if (attrOk) flags |= EXTENDED_STARTUPINFO_PRESENT;

        const BOOL ok = CreateProcessW(
            launcher.c_str(), mutableCmd.data(), nullptr, nullptr, TRUE,
            flags, nullptr, cwd.c_str(), &siex.StartupInfo, &pi);

        if (attrOk) DeleteProcThreadAttributeList(attrs);

        // 子进程已经拿到副本，父进程关闭这几端
        CloseHandle(inRead);
        CloseHandle(outWrite);
        if (errFile) CloseHandle(errFile);

        if (!ok) {
            CloseHandle(inWrite);
            CloseHandle(outRead);
            return false;
        }

        if (job_) AssignProcessToJobObject(job_, pi.hProcess);
        CloseHandle(pi.hThread);
        childIn_ = inWrite;
        childOut_ = outRead;
        proc_ = pi.hProcess;
        pid_ = pi.dwProcessId;
        alive_ = true;

        reader_ = std::thread([this] { readerLoop(); });
        return true;
    }

    // 换后端：停掉当前进程，用同样的工作目录/日志路径重新拉起指定的后端。
    // 换后端必然要重连（不同后端说不同协议版本），调用方负责重连。
    bool restart(Backend backend) {
        stop();
        return start(workDir_, scriptName_, logPath_, backend);
    }

    // 这个后端对应的「客户端协议版本」列表（给界面选择用）
    static const char* versionOf(Backend b) {
        switch (b) {
            case Backend::Go:        return "1.20.1";
            case Backend::Rust:      return "26.3";
            case Backend::Rust12111: return "1.21.11";
            case Backend::Rust1218:  return "1.21.8";
            case Backend::Rust1215:  return "1.21.5";
            default:                 return "auto";
        }
    }

    void stop() {
        // 先关 stdin 给后端一个正常退出的机会，超时就强制结束。必须先结束
        // 进程（或关闭 Job）再回收读线程：以前先 join 再 Terminate，后端卡住时
        // 会一直等 ReadFile 返回，退出看起来没完成。
        if (childIn_) {
            CloseHandle(childIn_);
            childIn_ = nullptr;
        }
        if (proc_) {
            if (WaitForSingleObject(proc_, 500) == WAIT_TIMEOUT) {
                TerminateProcess(proc_, 0);
                WaitForSingleObject(proc_, 2000);
            }
        }
        if (job_) {
            // 关闭带 KILL_ON_JOB_CLOSE 的 Job：后端若还活着，以及它派生的
            // 任何子进程，都会在这里被系统清理掉。
            CloseHandle(job_);
            job_ = nullptr;
        }
        if (reader_.joinable()) {
            // 兜底取消阻塞在匿名管道上的 ReadFile，保证 join 不会卡死。
            if (childOut_) CancelIoEx(childOut_, nullptr);
            reader_.join();
        }
        if (childOut_) {
            CloseHandle(childOut_);
            childOut_ = nullptr;
        }
        if (proc_) {
            CloseHandle(proc_);
            proc_ = nullptr;
        }
        alive_ = false;
        pid_ = 0;
    }

    // 发送一行 NDJSON（自动补 \n）
    bool send(const std::string& line) {
        if (!childIn_ || !alive_) return false;
        std::lock_guard<std::mutex> lk(writeMu_);
        std::string data = line;
        if (data.empty() || data.back() != '\n') data.push_back('\n');
        DWORD written = 0;
        const BOOL ok = WriteFile(childIn_, data.data(), static_cast<DWORD>(data.size()),
                                  &written, nullptr);
        return ok && written == data.size();
    }

    // 非阻塞取一个事件行
    bool tryPop(std::string& line) {
        std::lock_guard<std::mutex> lk(queueMu_);
        if (queue_.empty()) return false;
        line = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    bool alive() const { return alive_.load(); }
    DWORD pid() const { return pid_; }
    // 实际拉起来的是哪种后端（Auto 解析后的结果）
    Backend backendKind() const { return backendKind_; }
    const char* backendName() const {
        switch (backendKind_) {
            case Backend::Go:        return "go";
            case Backend::Rust:      return "rust";
            case Backend::Rust12111: return "rust-1.21.11";
            case Backend::Rust1218:  return "rust-1.21.8";
            case Backend::Rust1215:  return "rust-1.21.5";
            default:                 return "node";
        }
    }

private:
    static std::wstring findNode() {
        wchar_t buf[MAX_PATH * 2]{};
        if (SearchPathW(nullptr, L"node.exe", nullptr, static_cast<DWORD>(std::size(buf)),
                        buf, nullptr) > 0) {
            return std::wstring(buf);
        }
        const wchar_t* candidates[] = {
            L"C:\\Program Files\\nodejs\\node.exe",
            L"C:\\Program Files (x86)\\nodejs\\node.exe",
        };
        for (const auto* c : candidates) {
            if (GetFileAttributesW(c) != INVALID_FILE_ATTRIBUTES) return std::wstring(c);
        }
        return L"node.exe";
    }

    void readerLoop() {
        char buf[8192];
        std::string pending;
        while (true) {
            const HANDLE h = childOut_;
            if (!h) break;
            DWORD read = 0;
            const BOOL ok = ReadFile(h, buf, sizeof(buf), &read, nullptr);
            if (!ok || read == 0) break;  // 管道关闭或出错
            pending.append(buf, read);

            // 按行切分
            size_t start = 0;
            while (true) {
                const size_t pos = pending.find('\n', start);
                if (pos == std::string::npos) break;
                std::string line = pending.substr(start, pos - start);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) {
                    std::lock_guard<std::mutex> lk(queueMu_);
                    queue_.push_back(std::move(line));
                    // 防止异常情况下无限堆积
                    if (queue_.size() > 5000) queue_.pop_front();
                }
                start = pos + 1;
            }
            if (start > 0) pending.erase(0, start);
            if (pending.size() > 4u * 1024u * 1024u) pending.clear();  // 异常保护
        }
        alive_ = false;
    }

    HANDLE childIn_ = nullptr;
    HANDLE childOut_ = nullptr;
    HANDLE proc_ = nullptr;
    HANDLE job_ = nullptr;
    DWORD pid_ = 0;
    std::atomic<bool> alive_{false};
    Backend backendKind_ = Backend::Auto;
    // restart() 需要的启动参数
    std::wstring workDir_;
    std::wstring scriptName_ = L"bridge.js";
    std::wstring logPath_ = L"bridge.log";
    Backend backendWanted_ = Backend::Auto;
    std::thread reader_;
    std::mutex queueMu_;
    std::deque<std::string> queue_;
    std::mutex writeMu_;
};

}  // namespace mist
