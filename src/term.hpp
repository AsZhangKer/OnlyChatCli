// Mistcraft Client —— 终端控制层（Windows）
//
// 直接对接 Win32 控制台：
//   - 输出走 WriteConsoleW（UTF-16），避开控制台代码页问题
//   - 开启 ENABLE_VIRTUAL_TERMINAL_PROCESSING，用 ANSI 序列做定位和着色
//   - 输入走 ReadConsoleInputW，拿到真实按键（方向键、Ctrl 组合、窗口缩放）
//   - 关闭 ENABLE_LINE_INPUT / ENABLE_ECHO_INPUT，进入 raw 模式自己接管输入
#pragma once

#include <windows.h>

#include <conio.h>

#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace mist {

// ── 按键抽象 ─────────────────────────────────────────────────
enum class Key {
    None,
    Char,        // 普通字符，见 InputEvent::ch
    Enter,
    Backspace,
    Tab,         // 普通 Tab
    BackTab,     // Shift+Tab
    Esc,
    Up,
    Down,
    Left,
    Right,
    Home,
    End,
    PageUp,
    PageDown,
    Delete,
    Insert,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    CtrlC,
    CtrlD,
    CtrlL,
    CtrlU,
    CtrlW,
    CtrlA,
    CtrlV,
    CtrlE,
    Resize,
    Unknown
};

struct InputEvent {
    Key key = Key::None;
    wchar_t ch = 0;       // Key::Char 时有效
    int width = 0;        // Key::Resize 时有效
    int height = 0;
    // 鼠标
    int mouseX = 0;
    int mouseY = 0;
    int wheel = 0;        // >0 上滚，<0 下滚，0 非滚轮
    bool leftDown = false;
    bool leftUp = false;
    bool rightDown = false;
    bool rightUp = false;
    bool isMouse = false;
};

// 把 UTF-8 文本写入系统剪贴板
inline bool setClipboardText(const std::string& utf8) {
    if (utf8.empty()) return false;
    const int need = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                         nullptr, 0);
    if (need <= 0) return false;
    std::wstring wide(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), need);

    const HWND owner = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                       nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!owner) return false;
    if (!OpenClipboard(owner)) { DestroyWindow(owner); return false; }
    EmptyClipboard();
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (h) {
        void* p = GlobalLock(h);
        if (p) {
            std::memcpy(p, wide.c_str(), bytes);
            GlobalUnlock(h);
            if (SetClipboardData(CF_UNICODETEXT, h)) ok = true;
        }
        if (!ok) GlobalFree(h);
    }
    CloseClipboard();
    DestroyWindow(owner);
    return ok;
}

// 从系统剪贴板读取 UTF-8 文本
inline std::string getClipboardText() {
    std::string out;
    if (!OpenClipboard(nullptr)) return out;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t* w = static_cast<const wchar_t*>(GlobalLock(h));
        if (w) {
            const int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            if (need > 1) {
                out.resize(static_cast<size_t>(need - 1));
                WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    // 把换行统一成空格，避免粘贴多行把命令拆散
    for (char& c : out) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    return out;
}

class Terminal {
public:
    Terminal() = default;
    ~Terminal() { shutdown(); }

    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    bool init() {
        // 不要依赖继承来的标准句柄：从没有控制台的父进程（如某些启动器）
        // 拉起时，GetStdHandle 可能返回 NULL/无效值，导致永远读不到输入。
        // 直接用 CONOUT$ / CONIN$ 打开当前控制台，最可靠。
        out_ = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        if (out_ == INVALID_HANDLE_VALUE || out_ == nullptr) {
            out_ = GetStdHandle(STD_OUTPUT_HANDLE);
        }
        in_ = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, 0, nullptr);
        if (in_ == INVALID_HANDLE_VALUE || in_ == nullptr) {
            in_ = GetStdHandle(STD_INPUT_HANDLE);
        }
        if (out_ == INVALID_HANDLE_VALUE || out_ == nullptr) return false;
        if (in_ == INVALID_HANDLE_VALUE || in_ == nullptr) return false;

        // 输出：开启 VT 序列处理
        DWORD outMode = 0;
        if (!GetConsoleMode(out_, &outMode)) return false;
        savedOutMode_ = outMode;
        outMode |= ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        if (!SetConsoleMode(out_, outMode)) return false;

        // 输入：raw 模式
        DWORD inMode = 0;
        if (!GetConsoleMode(in_, &inMode)) return false;
        savedInMode_ = inMode;
        // 关掉行缓冲和回显，保留窗口事件、扩展键和鼠标
        inMode &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
        inMode |= ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS | ENABLE_MOUSE_INPUT;
        if (!SetConsoleMode(in_, inMode)) return false;

        // 关闭控制台快速编辑模式，否则鼠标选择会冻结输出
        DWORD quickEdit = 0;
        if (GetConsoleMode(in_, &quickEdit)) {
            quickEdit &= ~ENABLE_QUICK_EDIT_MODE;
            quickEdit |= ENABLE_EXTENDED_FLAGS;
            SetConsoleMode(in_, quickEdit);
        }

        // 隐藏光标，进入备用屏幕缓冲（退出时恢复原画面）
        writeRaw("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H");
        inited_ = true;
        return true;
    }

    void shutdown() {
        if (!inited_) return;
        // 恢复光标和主屏幕缓冲
        writeRaw("\x1b[0m\x1b[?25h\x1b[?1049l");
        SetConsoleMode(out_, savedOutMode_);
        SetConsoleMode(in_, savedInMode_);
        inited_ = false;
    }

    // 当前窗口尺寸（列 × 行）
    void getSize(int& cols, int& rows) const {
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (GetConsoleScreenBufferInfo(out_, &info)) {
            cols = info.srWindow.Right - info.srWindow.Left + 1;
            rows = info.srWindow.Bottom - info.srWindow.Top + 1;
        } else {
            cols = 80;
            rows = 24;
        }
    }

    // 直接写 UTF-8 字符串（内部转 UTF-16 后 WriteConsoleW）
    void write(const std::string& utf8) {
        if (utf8.empty()) return;
        writeRaw(utf8);
    }

    // 非阻塞/限时读取一个事件。返回 false 表示超时无事件。
    //
    // 用 GetNumberOfConsoleInputEvents 轮询 CONIN$ 句柄，而不是
    // WaitForSingleObject + _kbhit：
    //   - WaitForSingleObject 对控制台句柄的通知不可靠
    //   - _kbhit 读的是 CRT stdin，从父进程继承管道时会失效
    //
    // 注意：ReadConsoleInputW 一次会读回多条记录（最多 64 条）。
    // 以前只取第一条就 return，剩下的直接丢掉——渲染一慢、按键一积压，
    // 用户打字就会丢字符（表现为输入框里少了几个字）。现在全部转成
    // InputEvent 存进队列，pollEvent 逐条吐出，一条都不丢。
    bool pollEvent(InputEvent& ev, int timeoutMs) {
        const DWORD start = GetTickCount();
        for (;;) {
            if (!queue_.empty()) {
                ev = queue_.front();
                queue_.pop_front();
                return true;
            }

            DWORD avail = 0;
            if (GetNumberOfConsoleInputEvents(in_, &avail) && avail > 0) {
                INPUT_RECORD recs[128];
                DWORD got = 0;
                if (ReadConsoleInputW(in_, recs, 128, &got)) {
                    for (DWORD i = 0; i < got; ++i) {
                        InputEvent e;
                        if (translateRecord(recs[i], e)) queue_.push_back(e);
                    }
                }
                continue;   // 回到循环顶部把队列吐出去
            }

            if (timeoutMs <= 0) return false;
            if (GetTickCount() - start >= static_cast<DWORD>(timeoutMs)) return false;
            Sleep(2);
        }
    }

    void discardInput() {
        queue_.clear();
        if (inputValid()) FlushConsoleInputBuffer(in_);
        lastButtons_ = 0;
    }

    void flush() {
        if (!pending_.empty()) {
            writeRaw(pending_);
            pending_.clear();
        }
    }

    // 攒输出（减少系统调用次数，避免闪烁）
    void put(const std::string& s) { pending_ += s; }

    // ── 诊断用 ──
    bool inputValid() const { return in_ != INVALID_HANDLE_VALUE && in_ != nullptr; }
    DWORD pendingInput() const {
        DWORD n = 0;
        if (inputValid()) GetNumberOfConsoleInputEvents(in_, &n);
        return n;
    }
    void* inputHandle() const { return static_cast<void*>(in_); }

private:
    // 把一条控制台记录翻译成 InputEvent。返回 false 表示这条记录不用管
    // （键抬起、鼠标没变化、滚轮 delta 为 0 等）。
    bool translateRecord(const INPUT_RECORD& r, InputEvent& ev) {
        ev = InputEvent{};

        if (r.EventType == MOUSE_EVENT) {
            const auto& m = r.Event.MouseEvent;
            CONSOLE_SCREEN_BUFFER_INFO view{};
            GetConsoleScreenBufferInfo(out_, &view);
            if (m.dwEventFlags == MOUSE_WHEELED) {
                const short delta = static_cast<short>(HIWORD(m.dwButtonState));
                if (delta == 0) return false;
                ev.isMouse = true;
                ev.mouseX = m.dwMousePosition.X - view.srWindow.Left;
                ev.mouseY = m.dwMousePosition.Y - view.srWindow.Top;
                ev.wheel = (delta > 0) ? 1 : -1;
                return true;
            }
            if (m.dwEventFlags == 0 || m.dwEventFlags == DOUBLE_CLICK) {
                const bool nowLeft = (m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
                const bool wasLeft = (lastButtons_ & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
                const bool nowRight = (m.dwButtonState & RIGHTMOST_BUTTON_PRESSED) != 0;
                const bool wasRight = (lastButtons_ & RIGHTMOST_BUTTON_PRESSED) != 0;
                lastButtons_ = m.dwButtonState;
                if (nowLeft == wasLeft && nowRight == wasRight) return false;
                ev.isMouse = true;
                ev.mouseX = m.dwMousePosition.X - view.srWindow.Left;
                ev.mouseY = m.dwMousePosition.Y - view.srWindow.Top;
                ev.leftDown = nowLeft && !wasLeft;
                ev.leftUp = !nowLeft && wasLeft;
                ev.rightDown = nowRight && !wasRight;
                ev.rightUp = !nowRight && wasRight;
                return true;
            }
            return false;
        }

        if (r.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            ev.key = Key::Resize;
            getSize(ev.width, ev.height);
            return true;
        }

        if (r.EventType != KEY_EVENT) return false;
        const auto& k = r.Event.KeyEvent;
        if (!k.bKeyDown) return false;

        const bool ctrl =
            (k.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
        if (ctrl) {
            switch (k.wVirtualKeyCode) {
                case 'C': ev.key = Key::CtrlC; return true;
                case 'D': ev.key = Key::CtrlD; return true;
                case 'L': ev.key = Key::CtrlL; return true;
                case 'U': ev.key = Key::CtrlU; return true;
                case 'W': ev.key = Key::CtrlW; return true;
                case 'A': ev.key = Key::CtrlA; return true;
                case 'V': ev.key = Key::CtrlV; return true;
                case 'E': ev.key = Key::CtrlE; return true;
                default: break;
            }
        }

        switch (k.wVirtualKeyCode) {
            case VK_RETURN: ev.key = Key::Enter; return true;
            case VK_BACK: ev.key = Key::Backspace; return true;
            case VK_TAB:
                ev.key = (k.dwControlKeyState & SHIFT_PRESSED) ? Key::BackTab : Key::Tab;
                return true;
            case VK_ESCAPE: ev.key = Key::Esc; return true;
            case VK_UP: ev.key = Key::Up; return true;
            case VK_DOWN: ev.key = Key::Down; return true;
            case VK_LEFT: ev.key = Key::Left; return true;
            case VK_RIGHT: ev.key = Key::Right; return true;
            case VK_HOME: ev.key = Key::Home; return true;
            case VK_END: ev.key = Key::End; return true;
            case VK_PRIOR: ev.key = Key::PageUp; return true;
            case VK_NEXT: ev.key = Key::PageDown; return true;
            case VK_DELETE: ev.key = Key::Delete; return true;
            case VK_INSERT: ev.key = Key::Insert; return true;
            case VK_F1: ev.key = Key::F1; return true;
            case VK_F2: ev.key = Key::F2; return true;
            case VK_F3: ev.key = Key::F3; return true;
            case VK_F4: ev.key = Key::F4; return true;
            case VK_F5: ev.key = Key::F5; return true;
            case VK_F6: ev.key = Key::F6; return true;
            case VK_F7: ev.key = Key::F7; return true;
            case VK_F8: ev.key = Key::F8; return true;
            case VK_F9: ev.key = Key::F9; return true;
            case VK_F10: ev.key = Key::F10; return true;
            case VK_F11: ev.key = Key::F11; return true;
            case VK_F12: ev.key = Key::F12; return true;
            default: break;
        }

        if (k.uChar.UnicodeChar != 0) {
            ev.key = Key::Char;
            ev.ch = k.uChar.UnicodeChar;
            return true;
        }
        return false;
    }

    void writeRaw(const std::string& utf8) {
        if (utf8.empty()) return;
        // UTF-8 → UTF-16
        const int need = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                             static_cast<int>(utf8.size()), nullptr, 0);
        if (need <= 0) return;
        std::wstring wide(static_cast<size_t>(need), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                            wide.data(), need);
        DWORD written = 0;
        WriteConsoleW(out_, wide.data(), static_cast<DWORD>(wide.size()), &written, nullptr);
    }

    HANDLE out_ = INVALID_HANDLE_VALUE;
    HANDLE in_ = INVALID_HANDLE_VALUE;
    DWORD savedOutMode_ = 0;
    DWORD savedInMode_ = 0;
    DWORD lastButtons_ = 0;
    bool inited_ = false;
    std::string pending_;
    std::deque<InputEvent> queue_;   // ReadConsoleInputW 读回但还没交给应用的事件
};

}  // namespace mist
