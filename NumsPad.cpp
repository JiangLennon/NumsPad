// ============================================================================
//  NumsPad —— 触控板数字小键盘（可配置网格 + 四角快捷区）
//
//  本程序由 SkyLimitx/TouchPad v0.3 (MIT License) 改造而来：
//    https://github.com/SkyLimitx/TouchPad
//  原始思路来自 xCuri0/TouchpadKeypad。
//
//  相对上游的主要改动：
//    1. 网格从写死的 4x4 改成可配置 Rows/Cols（默认按小新智能键盘膜：4 行 5 列 = 20 格）
//    2. 增加四角快捷区（左上/右上/左下/右下），支持「点一下」或「从角落往里滑」触发，
//       可绑定 打开计算器 / 数字与触控模式切换 / 任意虚拟键码
//    3. 增加布局预览窗口：实时显示每个格子对应的按键和落点，方便跟膜上的印刷对齐
//    4. 重写校准逻辑（拖动边框采集 + 首次运行向导），修正上游边界只增不减的问题
//    5. 按键配置支持可读记号（7、+、-、Enter、Back、Ctrl+C 等），不必再查十进制 VK
//    6. 修正按键释放逻辑，用定时器兜底，避免松手后按键卡住
//    7. 托盘菜单增加 启用/停用、重载配置、编辑配置、开机自启
//
//  输入层（RawInput + HidP 解析触点）沿用上游实现，仅在取值方式上做了统一：
//  改为读取逻辑值并记录 HID 描述符里的 X/Y 范围，作为免校准的初始边界。
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <hidusage.h>
#include <shellapi.h>

#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <stdexcept>
#include <fstream>
#include <sstream>

// ---------------------------------------------------------------------------
// 兜底宏（老 SDK 可能缺）
// ---------------------------------------------------------------------------
#ifndef HID_USAGE_DIGITIZER_CONTACT_ID
#define HID_USAGE_DIGITIZER_CONTACT_ID 0x51
#endif
#ifndef HID_USAGE_DIGITIZER_CONTACT_COUNT
#define HID_USAGE_DIGITIZER_CONTACT_COUNT 0x54
#endif
#ifndef HID_USAGE_DIGITIZER_TIP_SWITCH
#define HID_USAGE_DIGITIZER_TIP_SWITCH 0x42
#endif
#ifndef HID_USAGE_DIGITIZER_TOUCH_PAD
#define HID_USAGE_DIGITIZER_TOUCH_PAD 0x05
#endif

#define WMAPP_NOTIFYCALLBACK (WM_APP + 1)
#define APP_CLASS      TEXT("NumsPad_MsgClass")
#define PREVIEW_CLASS  TEXT("NumsPad_PreviewClass")
#define APP_NAME       L"NumsPad"

#define MAX_ROWS 8
#define MAX_COLS 8
#define MAX_CELLS (MAX_ROWS * MAX_COLS)

#define IDT_APPLY   1
#define IDT_CALIB   2
#define IDT_PAINT   3
#define IDT_WATCH   4
#define HOTKEY_ID   1

#define IDM_ENABLE     40001
#define IDM_MODE_SINGLE 40002
#define IDM_MODE_MULTI  40003
#define IDM_PREVIEW    40004
#define IDM_RELOAD     40005
#define IDM_EDITCFG    40006
#define IDM_CALIBRATE  40007
#define IDM_AUTOSTART  40008
#define IDM_TOUCHSET   40009
#define IDM_EXIT       40010
#define IDM_NUMLOCK    40011
#define IDM_AUTOSTART_ADMIN 40012

// ---------------------------------------------------------------------------
// 全局
// ---------------------------------------------------------------------------
static HWND      g_hwnd = nullptr;
static HINSTANCE g_hInst = nullptr;
static NOTIFYICONDATAW g_nid = {};
static bool      g_trayAdded = false;

struct RectL { LONG l, t, r, b; };
static RectL g_bounds = { -1, -1, -1, -1 };   // 触控板有效区（原始坐标）
static bool  g_boundsFromCalib = false;
static bool  g_calibrating = false;
static bool  g_calibGotAny = false;
static bool  g_quiet = false;   // --quiet：诊断命令不弹结果窗
static bool AppendFileAll(const std::wstring& path, const std::string& data);
static std::wstring RawLogPath();
// --watch：把每一个 WM_INPUT 事件写进 rawlog.txt，用来判断「到底有没有收到触点」
static bool      g_watch = false;
static bool      g_regOk = false;   // RegisterRawInputDevices 是否成功
static ULONGLONG g_frames = 0;      // 收到的 WM_INPUT 次数
static std::string g_watchBuf;

static void FlushWatch() {
    if (!g_watch || g_watchBuf.empty()) { g_watchBuf.clear(); return; }
    AppendFileAll(RawLogPath(), g_watchBuf);
    g_watchBuf.clear();
}
static void WatchLog(const std::string& line) {
    if (!g_watch) return;
    g_watchBuf += line;
    if (g_watchBuf.size() > 4096) FlushWatch();
}

// ---------------------------------------------------------------------------
// 按键绑定
// ---------------------------------------------------------------------------
enum { ACT_NONE = 0, ACT_CALC = 1, ACT_TOGGLE = 2, ACT_PASTE = 3 };

struct Binding {
    WORD vk = 0;
    bool ctrl = false, shift = false, alt = false, win = false;
    int  act = ACT_NONE;
    std::wstring label;      // 预览窗口上显示的短标签
    bool empty() const { return vk == 0 && act == ACT_NONE; }
};

struct Config {
    bool enabled = true;
    int  mode = 1;                     // 0=单指 1=多指
    ULONGLONG debounceMs = 90;
    int  rows = 5, cols = 4;
    int  insetL = 0, insetR = 0, insetT = 0, insetB = 0;   // 百分比
    int  cornerPct = 12;               // 四角快捷区占宽/高的百分比
    int  cornerMode = 1;               // 0=点一下 1=从角落往里滑 2=点或滑都行（默认 swipe，避免误触）
    int  swipeMinPct = 8;              // 滑多远才算
    int  injectMode = 0;               // 0=auto 1=scancode 2=unicode 3=vk
    std::vector<int> merged;           // 这些格子并入它正上方那一格（长条键，如 Enter 跨两行）
    bool autoStart = false;
    Binding cells[MAX_CELLS];
    Binding corners[4];                // 0=左上 1=右上 2=左下 3=右下
};
static Config g_cfg;
static bool IsElevated();          // 定义在开机自启一节，预览窗底栏要先用到

// 按键状态
static bool      g_keyDown[MAX_CELLS] = {};
static bool      g_keyIsCombo[MAX_CELLS] = {};
static ULONGLONG g_lastInputTick = 0;   // 最近一次收到触控板报告的时刻（防卡键看门狗）
static bool      g_cellWant[MAX_CELLS] = {};
static ULONGLONG g_keyDownTime[MAX_CELLS] = {};
static bool      g_applyTimerOn = false;

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
static std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}
static std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
        [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}
static bool StartsWith(const std::string& s, const char* p) {
    size_t n = strlen(p);
    return s.size() >= n && _strnicmp(s.c_str(), p, n) == 0;
}
static std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring ExeDirW() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring(L".") : p.substr(0, pos);
}
static std::string ExeDir() { return Narrow(ExeDirW()); }

// 文件读写统一走宽字符 Win32 API。
// 原因：std::ofstream / std::ifstream 在 MinGW 下用窄路径 fopen，路径里有中文（桌面、下载、
// 用户名等非 ANSI 目录）时会静默失败 —— 既不生成文件也不报错，config.txt 也会读不到。
static bool WriteFileAll(const std::wstring& path, const std::string& data) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    if (!data.empty()) {
        DWORD wrote = 0;
        ok = WriteFile(h, data.data(), (DWORD)data.size(), &wrote, nullptr) != 0
            && wrote == (DWORD)data.size();
    }
    CloseHandle(h);
    return ok;
}
static bool ReadFileAll(const std::wstring& path, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[8192];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    CloseHandle(h);
    return true;
}
// 诊断日志：优先写 exe 同目录；若那里不可写（比如放在 Program Files）退回 %TEMP%
static std::wstring WriteLogFile(const wchar_t* name, const std::string& content) {
    std::wstring p = ExeDirW() + L"\\" + name;
    if (WriteFileAll(p, content)) return p;
    wchar_t tmp[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n > 0) {
        std::wstring p2 = std::wstring(tmp, n) + name;
        if (WriteFileAll(p2, content)) return p2;
    }
    return std::wstring();
}
static bool AppendFileAll(const std::wstring& path, const std::string& data) {
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    bool ok = data.empty() || (WriteFile(h, data.data(), (DWORD)data.size(), &wrote, nullptr) != 0);
    CloseHandle(h);
    return ok;
}
static std::wstring RawLogPath() { return ExeDirW() + L"\\rawlog.txt"; }

// ---------------------------------------------------------------------------
// 记号 -> 虚拟键码
// ---------------------------------------------------------------------------
struct NameEntry { const char* name; WORD vk; const wchar_t* label; };
static const NameEntry kNames[] = {
    { "enter",    VK_RETURN,  L"Enter" },
    { "return",   VK_RETURN,  L"Enter" },
    { "back",     VK_BACK,    L"Back" },
    { "backspace",VK_BACK,    L"Back" },
    { "tab",      VK_TAB,     L"Tab" },
    { "esc",      VK_ESCAPE,  L"Esc" },
    { "escape",   VK_ESCAPE,  L"Esc" },
    { "del",      VK_DELETE,  L"Del" },
    { "delete",   VK_DELETE,  L"Del" },
    { "ins",      VK_INSERT,  L"Ins" },
    { "insert",   VK_INSERT,  L"Ins" },
    { "home",     VK_HOME,    L"Home" },
    { "end",      VK_END,     L"End" },
    { "pgup",     VK_PRIOR,   L"PgUp" },
    { "pgdn",     VK_NEXT,    L"PgDn" },
    { "space",    VK_SPACE,   L"Space" },
    { "up",       VK_UP,      L"\u2191" },
    { "down",     VK_DOWN,    L"\u2193" },
    { "left",     VK_LEFT,    L"\u2190" },
    { "right",    VK_RIGHT,   L"\u2192" },
    { "numlock",  VK_NUMLOCK, L"NumLk" },
    { "capslock", VK_CAPITAL, L"Caps" },
    { "prtsc",    VK_SNAPSHOT,L"PrtSc" },
    { "pause",    VK_PAUSE,   L"Pause" },
};

static bool LookupName(std::string key, WORD& vk, std::wstring& label) {
    key = Lower(Trim(key));
    for (const auto& e : kNames) {
        if (key == e.name) { vk = e.vk; label = e.label; return true; }
    }
    // F1..F24
    if (key.size() >= 2 && key[0] == 'f' && std::isdigit((unsigned char)key[1])) {
        int n = atoi(key.c_str() + 1);
        if (n >= 1 && n <= 24) { vk = (WORD)(VK_F1 + n - 1); label = Widen("F" + std::to_string(n)); return true; }
    }
    return false;
}

// 记号解析：支持 7 / + / - / * / / / . / = / Enter / Back / VK:0x70 / Ctrl+C / calc / toggle
static Binding ParseBinding(const std::string& raw) {
    Binding b;
    std::string s = Lower(Trim(raw));
    if (s.empty() || s == "none" || s == "off" || s == "无") return b;

    if (s == "calc" || s == "calculator" || s == "计算器") { b.act = ACT_CALC; b.label = L"\u8BA1\u7B97"; return b; }
    if (s == "toggle" || s == "switch" || s == "切换")      { b.act = ACT_TOGGLE; b.label = L"\u5207\u6362"; return b; }

    // 修饰键前缀
    for (;;) {
        if (StartsWith(s, "ctrl+"))      { b.ctrl = true;  s = s.substr(5); }
        else if (StartsWith(s, "shift+")){ b.shift = true; s = s.substr(6); }
        else if (StartsWith(s, "alt+"))  { b.alt = true;   s = s.substr(4); }
        else if (StartsWith(s, "win+"))  { b.win = true;   s = s.substr(4); }
        else break;
    }
    s = Trim(s);
    if (s.empty()) return b;

    // VK:十六进制或十进制
    if (StartsWith(s, "vk:")) {
        const char* p = s.c_str() + 3;
        unsigned v = (unsigned)strtoul(p, nullptr, 0);
        if (v > 0 && v < 256) {
            b.vk = (WORD)v;
            wchar_t buf[16] = {};
            swprintf(buf, 16, L"0x%02X", v);
            b.label = buf;
        }
        return b;
    }
    // 膜上印刷的符号（÷ × − ±），兼容手写配置和旧版写出来的文件
    if (s == "\xC3\xB7")                    { b.vk = VK_DIVIDE;    b.label = L"\u00F7"; return b; }
    if (s == "\xC3\x97")                    { b.vk = VK_MULTIPLY;  b.label = L"\u00D7"; return b; }
    if (s == "\xE2\x88\x92" || s == "\xE2\x80\x93" || s == "\xE2\x80\x94") {
        b.vk = VK_SUBTRACT; b.label = L"\u2212"; return b;
    }
    if (s == "\xC2\xB1")                    { b.vk = VK_SUBTRACT; b.label = L"\u00B1"; return b; }
    // 单字符
    if (s.size() == 1) {
        char c = s[0];
        if (c >= '0' && c <= '9') { b.vk = (WORD)('0' + (c - '0')); b.label.assign(1, (wchar_t)c); return b; }
        if (c >= 'a' && c <= 'z') { b.vk = (WORD)toupper((unsigned char)c); b.label.assign(1, (wchar_t)toupper((unsigned char)c)); return b; }
        switch (c) {
        case '+': b.vk = VK_ADD;      b.label = L"+"; return b;
        case '-': b.vk = VK_SUBTRACT; b.label = L"\u2212"; return b;
        case '*': b.vk = VK_MULTIPLY; b.label = L"\u00D7"; return b;
        case '/': b.vk = VK_DIVIDE;   b.label = L"\u00F7"; return b;
        case '.': b.vk = VK_OEM_PERIOD; b.label = L"."; return b;
        case ',': b.vk = VK_SEPARATOR;b.label = L","; return b;
        case '=': b.vk = VK_RETURN;   b.label = L"Enter"; return b;
        default: return b;
        }
    }
    WORD vk = 0; std::wstring lbl;
    if (LookupName(s, vk, lbl)) { b.vk = vk; b.label = lbl; return b; }

    // 纯数字的多位（如 112）当作 VK 十进制
    bool alldigit = !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
    if (alldigit) {
        unsigned v = (unsigned)strtoul(s.c_str(), nullptr, 10);
        if (v > 0 && v < 256) {
            b.vk = (WORD)v;
            wchar_t buf[16] = {};
            swprintf(buf, 16, L"0x%02X", v);
            b.label = buf;
        }
        return b;
    }
    b.label = Widen(s);   // 认不出来，原样显示，方便排查
    return b;
}

// 按键 -> 规范记号（写回 config.txt 用；不能用 label，label 是给人看的）
static std::string VkToToken(WORD vk) {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return std::string(1, (char)('0' + (vk - VK_NUMPAD0)));
    switch (vk) {
    case VK_ADD:       return "+";
    case VK_SUBTRACT:  return "-";
    case VK_MULTIPLY:  return "*";
    case VK_DIVIDE:    return "/";
    case VK_DECIMAL:   return ".";
    case VK_OEM_PERIOD:return ".";
    case VK_SEPARATOR: return ",";
    default: break;
    }
    for (const auto& e : kNames) {           // 取第一个别名，保证可逆
        if (e.vk == vk) return std::string(e.name);
    }
    if (vk >= 'A' && vk <= 'Z') return std::string(1, (char)('a' + (vk - 'A')));
    if (vk >= '0' && vk <= '9') return std::string(1, (char)vk);
    char buf[16] = {};
    snprintf(buf, sizeof(buf), "VK:0x%02X", vk);
    return buf;
}
static std::string BindingToken(const Binding& b) {
    if (b.empty()) return "none";
    if (b.act == ACT_CALC)   return "calc";
    if (b.act == ACT_TOGGLE) return "toggle";
    std::string s;
    if (b.ctrl)  s += "ctrl+";
    if (b.shift) s += "shift+";
    if (b.alt)   s += "alt+";
    if (b.win)   s += "win+";
    return s + VkToToken(b.vk);
}

// 默认按「小新智能键盘」膜的实际印刷：4 行 x 5 列，最后一列 Enter 为上下两格通高
//（第 3 行第 5 格、第 4 行第 5 格都是 Enter，所以点在长条 Enter 的任何一半都生效）
static void SetDefaults() {
    g_cfg = Config();
    for (int i = 0; i < MAX_CELLS; ++i) g_cfg.cells[i] = Binding();
    const char* defs[20] = {
        "7", "8", "9", "/", "back",
        "4", "5", "6", "*", "esc",
        "1", "2", "3", "-", "enter",
        "\xC2\xB1", "0", ".", "+", "enter",
    };
    g_cfg.rows = 4; g_cfg.cols = 5;
    g_cfg.insetT = 6;      // 膜上顶部有一条图标带，网格从它下面开始
    g_cfg.insetB = 2;      // 膜底部也留了一条边
    g_cfg.cornerPct = 12;  // 三个角落图标位都在触控板最边缘
    for (int i = 0; i < 20; ++i) g_cfg.cells[i] = ParseBinding(defs[i]);
    g_cfg.merged = { 19 };   // 膜上最后一列的 Enter 是通两行的长条：19 并入 14
    g_cfg.corners[0] = ParseBinding("calc");     // 左上：计算器
    g_cfg.corners[1] = ParseBinding("toggle");   // 右上：数字/触控切换
    g_cfg.corners[2] = ParseBinding("win+s");    // 左下：放大镜 = 搜索
    g_cfg.corners[3] = Binding();
}

// ---------------------------------------------------------------------------
// 配置读写
// ---------------------------------------------------------------------------
static std::wstring CfgPathW()   { return ExeDirW() + L"\\config.txt"; }
static std::wstring CalibPathW() { return ExeDirW() + L"\\tpcalib.dat"; }
static std::string  CfgPath()    { return Narrow(CfgPathW()); }
static std::string  CalibPath()  { return Narrow(CalibPathW()); }

static void SaveConfig() {
    std::ostringstream out;
    out << "# NumsPad 配置文件（UTF-8 保存，改完右键托盘图标 -> 重新加载配置）\n"
           "# 每个 Key<序号> 对应网格里的一格，序号按行从左到右、从上到下，从 0 开始。\n"
           "# 预览窗口（托盘菜单「显示布局预览」）上会直接标出每格的序号和当前按键。\n"
           "#\n"
           "# 可用记号：\n"
           "#   0-9 数字      + - * / .       = 回车        Enter Back Tab Esc Del\n"
           "#   字母 a-z      F1-F24          Ctrl+C 等组合键  VK:0x70 直接写虚拟键码\n"
           "#   ÷ × − ± 也可以直接写（等同 / * - ）\n"
           "#   calc（打开计算器）  toggle（数字/触控模式切换）  none（这一格不响应）\n"
           "#\n";
    out << "Enabled=" << (g_cfg.enabled ? 1 : 0) << "\n";
    out << "Mode=" << (g_cfg.mode == 0 ? "single" : "multi") << "\n";
    out << "DebounceMs=" << (unsigned long long)g_cfg.debounceMs << "\n";
    out << "\n# 网格：行数 x 列数（小新智能键盘膜是 4 行 5 列，20 格）\n";
    out << "Rows=" << g_cfg.rows << "\n";
    out << "Cols=" << g_cfg.cols << "\n";
    out << "\n# 有效区相对整块触控板的收缩比例（%），用来对齐膜上的印刷区\n";
    out << "InsetLeftPct=" << g_cfg.insetL << "\n";
    out << "InsetRightPct=" << g_cfg.insetR << "\n";
    out << "InsetTopPct=" << g_cfg.insetT << "\n";
    out << "InsetBottomPct=" << g_cfg.insetB << "\n";
    out << "\n# 四角快捷区（锚在整块触控板的角上，不受上面的内缩影响）\n";
    out << "CornerSizePct=" << g_cfg.cornerPct << "\n";
    out << "CornerMode=" << (g_cfg.cornerMode == 0 ? "tap" : (g_cfg.cornerMode == 1 ? "swipe" : "both")) << "\n";
    out << "SwipeMinPct=" << g_cfg.swipeMinPct << "\n";
    out << "\n# 按键注入方式：auto=控制台窗口自动换招  scancode=虚拟键码+扫描码  unicode=直接发字符  vk=只发虚拟键码\n";
    out << "InjectMode=" << (g_cfg.injectMode == 1 ? "scancode"
                           : (g_cfg.injectMode == 2 ? "unicode"
                           : (g_cfg.injectMode == 3 ? "vk" : "auto"))) << "\n";
    out << "CornerTL=" << BindingToken(g_cfg.corners[0]) << "\n";
    out << "CornerTR=" << BindingToken(g_cfg.corners[1]) << "\n";
    out << "CornerBL=" << BindingToken(g_cfg.corners[2]) << "\n";
    out << "CornerBR=" << BindingToken(g_cfg.corners[3]) << "\n";
    out << "\n# 长条键：写在这儿的格子并入它正上方那一格（膜上最后一列 Enter 通两行，故 19 并入 14）\n";
    out << "MergedCells=";
    for (size_t i = 0; i < g_cfg.merged.size(); ++i) {
        out << (i ? "," : "") << g_cfg.merged[i];
    }
    out << "\n";
    out << "\n# 键位映射\n";
    for (int i = 0; i < g_cfg.rows * g_cfg.cols && i < MAX_CELLS; ++i) {
        out << "Key" << i << "=" << BindingToken(g_cfg.cells[i]) << "\n";
    }
    WriteFileAll(CfgPathW(), out.str());
}

// 角落标签反解：calc / toggle / 按键
static Binding CornerFromToken(const std::string& v) {
    std::string s = Lower(Trim(v));
    if (s.empty() || s == "none" || s == "无") return Binding();
    Binding b = ParseBinding(v);
    if (b.act == ACT_NONE && b.vk == 0) {
        // 标签是中文符号（计算/切换）或 0x 形式
        if (s.find("\xe8\xae\xa1") != std::string::npos) { b.act = ACT_CALC; b.label = L"\u8BA1\u7B97"; }
        else if (s.find("\xe5\x88\x87") != std::string::npos) { b.act = ACT_TOGGLE; b.label = L"\u5207\u6362"; }
    }
    return b;
}

static bool LoadConfig() {
    SetDefaults();
    std::string text;
    if (!ReadFileAll(CfgPathW(), text)) { return false; }
    std::string line;
    std::stringstream all(text);
    int declaredCells = 0;
    while (std::getline(all, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Lower(Trim(line.substr(0, eq)));
        std::string val = Trim(line.substr(eq + 1));
        if (key.empty() || val.empty()) continue;
        try {
            if (key == "enabled")        g_cfg.enabled = atoi(val.c_str()) != 0;
            else if (key == "mode")      g_cfg.mode = Lower(val).find("single") != std::string::npos ? 0 : 1;
            else if (key == "debouncems") g_cfg.debounceMs = (ULONGLONG)std::max(0, atoi(val.c_str()));
            else if (key == "rows")      g_cfg.rows = std::min(MAX_ROWS, std::max(1, atoi(val.c_str())));
            else if (key == "cols")      g_cfg.cols = std::min(MAX_COLS, std::max(1, atoi(val.c_str())));
            else if (key == "insetleftpct")  g_cfg.insetL = std::max(0, std::min(40, atoi(val.c_str())));
            else if (key == "insetrightpct") g_cfg.insetR = std::max(0, std::min(40, atoi(val.c_str())));
            else if (key == "insettopct")    g_cfg.insetT = std::max(0, std::min(40, atoi(val.c_str())));
            else if (key == "insetbottompct")g_cfg.insetB = std::max(0, std::min(40, atoi(val.c_str())));
            else if (key == "cornersizepct") g_cfg.cornerPct = std::max(0, std::min(30, atoi(val.c_str())));
            else if (key == "cornermode") {
                std::string cm = Lower(val);
                g_cfg.cornerMode = (cm.find("both") != std::string::npos) ? 2
                                 : (cm.find("tap") != std::string::npos ? 0 : 1);
            }
            else if (key == "injectmode") {
                std::string im = Lower(val);
                g_cfg.injectMode = (im.find("scancode") != std::string::npos) ? 1
                                 : (im.find("unicode") != std::string::npos ? 2
                                 : (im.find("vk") != std::string::npos ? 3 : 0));
            }
            else if (key == "mergedcells") {
                g_cfg.merged.clear();
                std::stringstream ss(val);
                std::string tok;
                while (std::getline(ss, tok, ',')) {
                    tok = Trim(tok);
                    if (tok.empty() || tok == "none") continue;
                    int v = atoi(tok.c_str());
                    if (v > 0 && v < MAX_CELLS) g_cfg.merged.push_back(v);
                }
            }
            else if (key == "swipeminpct")   g_cfg.swipeMinPct = std::max(2, std::min(40, atoi(val.c_str())));
            else if (key == "cornertl")      g_cfg.corners[0] = CornerFromToken(val);
            else if (key == "cornertr")      g_cfg.corners[1] = CornerFromToken(val);
            else if (key == "cornerbl")      g_cfg.corners[2] = CornerFromToken(val);
            else if (key == "cornerbr")      g_cfg.corners[3] = CornerFromToken(val);
            else if (StartsWith(key, "key")) {
                size_t p = 3, q = p;
                while (q < key.size() && std::isdigit((unsigned char)key[q])) ++q;
                if (q > p) {
                    int idx = atoi(key.substr(p, q - p).c_str());
                    if (idx >= 0 && idx < MAX_CELLS) {
                        g_cfg.cells[idx] = ParseBinding(val);
                        declaredCells = std::max(declaredCells, idx + 1);
                    }
                }
            }
        }
        catch (...) { continue; }
    }
    // 若配置里声明的格子数多于行列数，自动扩行，避免 Key 丢失
    int need = g_cfg.rows * g_cfg.cols;
    if (declaredCells > need && g_cfg.cols > 0) {
        int wantRows = (declaredCells + g_cfg.cols - 1) / g_cfg.cols;
        g_cfg.rows = std::min(MAX_ROWS, std::max(g_cfg.rows, wantRows));
    }
    for (int i = g_cfg.rows * g_cfg.cols; i < MAX_CELLS; ++i) g_cfg.cells[i] = Binding();
    return true;
}

// ---------------------------------------------------------------------------
// 校准文件
// ---------------------------------------------------------------------------
static void SaveCalibration() {
    std::ostringstream out;
    out << "# NumsPad 触控板有效区校准数据，删掉本文件即可重新校准\n";
    out << "Left=" << g_bounds.l << "\n";
    out << "Top=" << g_bounds.t << "\n";
    out << "Right=" << g_bounds.r << "\n";
    out << "Bottom=" << g_bounds.b << "\n";
    WriteFileAll(CalibPathW(), out.str());
}
static void ReadCalibration() {
    std::string text;
    if (!ReadFileAll(CalibPathW(), text)) return;
    LONG v[4] = { -1, -1, -1, -1 };
    int seq = 0;
    std::string line;
    std::istringstream in(text);
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        long num = -1;
        std::string key;
        if (eq != std::string::npos) {
            key = Lower(Trim(line.substr(0, eq)));
            num = strtol(Trim(line.substr(eq + 1)).c_str(), nullptr, 10);
        }
        else {
            num = strtol(line.c_str(), nullptr, 10);
            key = (seq == 0 ? "left" : seq == 1 ? "top" : seq == 2 ? "right" : "bottom");
        }
        if (key == "left") v[0] = num;
        else if (key == "top") v[1] = num;
        else if (key == "right") v[2] = num;
        else if (key == "bottom") v[3] = num;
        else if (seq < 4) v[seq] = num;
        ++seq;
    }
    if (v[2] > v[0] && v[3] > v[1]) {
        g_bounds.l = v[0]; g_bounds.t = v[1]; g_bounds.r = v[2]; g_bounds.b = v[3];
        g_boundsFromCalib = true;
    }
}

// ---------------------------------------------------------------------------
// HID 设备（沿用上游实现）
// ---------------------------------------------------------------------------
struct free_deleter { void operator()(void* p) noexcept { free(p); } };
template<typename T> using malloc_ptr = std::unique_ptr<T, free_deleter>;

struct contact_info { USHORT link; };
struct contact { ULONG id; LONG x; LONG y; };

struct device_info {
    malloc_ptr<_HIDP_PREPARSED_DATA> preparsedData;
    std::vector<USHORT> allLinks;   // 所有出现过 X/Y/Tip/ContactID 前缀的链路
    std::vector<std::pair<USHORT, int>> linkFlags;   // 每条链路上都出现了哪些字段（bit0 id / bit1 tip / bit2 x / bit3 y）
    bool dumpedCaps = false;        // --watch 时只打印一次链路能力
    bool watchDump = false;         // --watch 时逐帧打印每条链路的取数结果
    USHORT linkContactCount = 0;
    std::vector<contact_info> contactInfo;
    LONG xMin = 0, xMax = 0, yMin = 0, yMax = 0;
    bool haveXYRange = false;
};
static std::unordered_map<HANDLE, device_info> g_devices;

static malloc_ptr<_HIDP_PREPARSED_DATA> GetHidPreparsedData(HANDLE h) {
    UINT size = 0;
    if (GetRawInputDeviceInfoW(h, RIDI_PREPARSEDDATA, nullptr, &size) == (UINT)-1)
        throw std::runtime_error("GetRawInputDeviceInfoW(size) failed");
    malloc_ptr<_HIDP_PREPARSED_DATA> p((_HIDP_PREPARSED_DATA*)malloc(size));
    if (!p) throw std::bad_alloc();
    if (GetRawInputDeviceInfoW(h, RIDI_PREPARSEDDATA, p.get(), &size) == (UINT)-1)
        throw std::runtime_error("GetRawInputDeviceInfoW(data) failed");
    return p;
}
static RID_DEVICE_INFO GetRawInputDeviceInfoStruct(HANDLE h) {
    RID_DEVICE_INFO info{};
    info.cbSize = sizeof(RID_DEVICE_INFO);
    UINT size = sizeof(RID_DEVICE_INFO);
    if (GetRawInputDeviceInfoW(h, RIDI_DEVICEINFO, &info, &size) == (UINT)-1)
        throw std::runtime_error("GetRawInputDeviceInfoW(deviceinfo) failed");
    return info;
}
static std::vector<HIDP_BUTTON_CAPS> GetHidInputButtonCaps(PHIDP_PREPARSED_DATA pd) {
    HIDP_CAPS caps{};
    if (HidP_GetCaps(pd, &caps) != HIDP_STATUS_SUCCESS) throw std::runtime_error("HidP_GetCaps failed");
    USHORT n = caps.NumberInputButtonCaps;
    std::vector<HIDP_BUTTON_CAPS> v;
    if (n == 0) return v;
    v.resize(n);
    if (HidP_GetButtonCaps(HidP_Input, v.data(), &n, pd) != HIDP_STATUS_SUCCESS)
        throw std::runtime_error("HidP_GetButtonCaps failed");
    v.resize(n);
    return v;
}
static std::vector<HIDP_VALUE_CAPS> GetHidInputValueCaps(PHIDP_PREPARSED_DATA pd) {
    HIDP_CAPS caps{};
    if (HidP_GetCaps(pd, &caps) != HIDP_STATUS_SUCCESS) throw std::runtime_error("HidP_GetCaps failed");
    USHORT n = caps.NumberInputValueCaps;
    std::vector<HIDP_VALUE_CAPS> v;
    if (n == 0) return v;
    v.resize(n);
    if (HidP_GetValueCaps(HidP_Input, v.data(), &n, pd) != HIDP_STATUS_SUCCESS)
        throw std::runtime_error("HidP_GetValueCaps failed");
    v.resize(n);
    return v;
}
static bool GetHidUsageButton(USAGE page, USHORT link, USAGE usage,
    PHIDP_PREPARSED_DATA pd, PBYTE report, ULONG len) {
    ULONG n = HidP_MaxUsageListLength(HidP_Input, page, pd);
    if (n == 0) return false;
    std::vector<USAGE> usages(n);
    if (HidP_GetUsages(HidP_Input, page, link, usages.data(), &n, pd, (PCHAR)report, len) != HIDP_STATUS_SUCCESS)
        return false;
    usages.resize(n);
    return std::find(usages.begin(), usages.end(), usage) != usages.end();
}
static bool GetHidUsageValue(USAGE page, USHORT link, USAGE usage,
    PHIDP_PREPARSED_DATA pd, PBYTE report, ULONG len, ULONG& out) {
    ULONG v = 0;
    if (HidP_GetUsageValue(HidP_Input, page, link, usage, &v, pd, (PCHAR)report, len) != HIDP_STATUS_SUCCESS)
        return false;
    out = v;
    return true;
}

static device_info& GetDeviceInfo(HANDLE hDevice) {
    auto it = g_devices.find(hDevice);
    if (it != g_devices.end()) return it->second;

    device_info dev;
    dev.preparsedData = GetHidPreparsedData(hDevice);
    std::unordered_map<USHORT, int> flags;   // bit0 id bit1 tip bit2 x bit3 y
    bool haveCount = false;

    for (const auto& cap : GetHidInputValueCaps(dev.preparsedData.get())) {
        if (cap.IsRange || !cap.IsAbsolute) continue;
        if (cap.UsagePage == HID_USAGE_PAGE_GENERIC) {
            if (cap.NotRange.Usage == HID_USAGE_GENERIC_X) {
                flags[cap.LinkCollection] |= 4;
                if (!dev.haveXYRange) { dev.xMin = cap.LogicalMin; dev.xMax = cap.LogicalMax; }
            }
            if (cap.NotRange.Usage == HID_USAGE_GENERIC_Y) {
                flags[cap.LinkCollection] |= 8;
                if (!dev.haveXYRange) {
                    dev.yMin = cap.LogicalMin; dev.yMax = cap.LogicalMax;
                    dev.haveXYRange = (dev.xMax > dev.xMin && dev.yMax > dev.yMin);
                }
            }
        }
        else if (cap.UsagePage == HID_USAGE_PAGE_DIGITIZER) {
            if (cap.NotRange.Usage == HID_USAGE_DIGITIZER_CONTACT_COUNT) {
                dev.linkContactCount = cap.LinkCollection;
                haveCount = true;
            }
            if (cap.NotRange.Usage == HID_USAGE_DIGITIZER_CONTACT_ID) flags[cap.LinkCollection] |= 1;
        }
    }
    for (const auto& cap : GetHidInputButtonCaps(dev.preparsedData.get())) {
        if (cap.UsagePage == HID_USAGE_PAGE_DIGITIZER && cap.NotRange.Usage == HID_USAGE_DIGITIZER_TIP_SWITCH)
            flags[cap.LinkCollection] |= 2;
    }
    if (!haveCount) throw std::runtime_error("device does not report CONTACT_COUNT");
    for (const auto& kv : flags) {
        dev.allLinks.push_back(kv.first);
        dev.linkFlags.push_back({ kv.first, kv.second });
        if ((kv.second & 0x0F) == 0x0F) dev.contactInfo.push_back({ kv.first });
    }
    // 按链路号排序，保证每次取数与预览顺序稳定
    std::sort(dev.allLinks.begin(), dev.allLinks.end());
    std::sort(dev.linkFlags.begin(), dev.linkFlags.end());
    auto res = g_devices.emplace(hDevice, std::move(dev));
    return res.first->second;
}

static std::vector<contact> GetContacts(device_info& dev, RAWINPUT* input) {
    std::vector<contact> out;
    DWORD sizeHid = input->data.hid.dwSizeHid;
    PBYTE data = input->data.hid.bRawData;
    if (input->data.hid.dwCount == 0) return out;
    PHIDP_PREPARSED_DATA pd = dev.preparsedData.get();
    std::string dbg;

    // 注意：不再用 CONTACT_COUNT 做前置判断。
    // 各家固件对这个字段的处理不一致（有的不报、有的报在别的链路、有的恒为 0），
    // 一旦读不到就整帧作废，表现就是「设备明明有数据，却一个触点都没有」。
    ULONG reportedCount = 0;
    bool haveCount = GetHidUsageValue(HID_USAGE_PAGE_DIGITIZER, dev.linkContactCount,
        HID_USAGE_DIGITIZER_CONTACT_COUNT, pd, data, sizeHid, reportedCount);
    if (dev.watchDump) {
        dbg = "  contactCount=" + (haveCount ? std::to_string(reportedCount) : std::string("n/a"));
        dbg += " links=" + std::to_string(dev.allLinks.size()) + "\n";
    }

    // 逐条链路探测：按下 + 有 X/Y 就算一个触点
    ULONG fallbackId = 0;
    for (USHORT link : dev.allLinks) {
        ULONG x = 0, y = 0, id = 0;
        bool gotX = GetHidUsageValue(HID_USAGE_PAGE_GENERIC, link, HID_USAGE_GENERIC_X, pd, data, sizeHid, x);
        bool gotY = GetHidUsageValue(HID_USAGE_PAGE_GENERIC, link, HID_USAGE_GENERIC_Y, pd, data, sizeHid, y);
        bool tip = GetHidUsageButton(HID_USAGE_PAGE_DIGITIZER, link, HID_USAGE_DIGITIZER_TIP_SWITCH, pd, data, sizeHid);
        bool gotId = GetHidUsageValue(HID_USAGE_PAGE_DIGITIZER, link, HID_USAGE_DIGITIZER_CONTACT_ID, pd, data, sizeHid, id);
        if (dev.watchDump) {
            dbg += "  L" + std::to_string(link) + ": tip=" + (tip ? "1" : "0")
                 + " x=" + (gotX ? std::to_string(x) : std::string("-"))
                 + " y=" + (gotY ? std::to_string(y) : std::string("-"))
                 + " id=" + (gotId ? std::to_string(id) : std::string("-")) + "\n";
        }
        if (!gotX || !gotY) continue;
        if (!tip) continue;                 // 没按下就不算
        out.push_back({ gotId ? id : fallbackId++, (LONG)x, (LONG)y });
    }

    // 兜底：链路结构识不出来（个别固件把 tip 放在别的集合里）时，
    // 只要这一帧有非零坐标就当成一根手指，至少保证能出键。
    if (out.empty() && dev.allLinks.empty()) {
        ULONG x = 0, y = 0;
        if (GetHidUsageValue(HID_USAGE_PAGE_GENERIC, dev.linkContactCount, HID_USAGE_GENERIC_X,
                pd, data, sizeHid, x) &&
            GetHidUsageValue(HID_USAGE_PAGE_GENERIC, dev.linkContactCount, HID_USAGE_GENERIC_Y,
                pd, data, sizeHid, y)) {
            out.push_back({ 0, (LONG)x, (LONG)y });
            if (dev.watchDump) dbg += "  fallback(single) x=" + std::to_string(x) + " y=" + std::to_string(y) + "\n";
        }
    }

    if (dev.watchDump) {
        dbg += "  -> contacts=" + std::to_string(out.size()) + "\n";
        WatchLog(dbg);
    }
    return out;
}

// ---------------------------------------------------------------------------
// 几何
// ---------------------------------------------------------------------------
static bool BoundsValid() { return g_bounds.r > g_bounds.l && g_bounds.b > g_bounds.t; }

static RectL ActiveArea() {
    RectL a = g_bounds;
    LONG w = g_bounds.r - g_bounds.l, h = g_bounds.b - g_bounds.t;
    if (w <= 0 || h <= 0) return a;
    a.l += w * g_cfg.insetL / 100;
    a.r -= w * g_cfg.insetR / 100;
    a.t += h * g_cfg.insetT / 100;
    a.b -= h * g_cfg.insetB / 100;
    return a;
}
static bool IsMerged(int idx) {
    return std::find(g_cfg.merged.begin(), g_cfg.merged.end(), idx) != g_cfg.merged.end();
}
// 合并格整体算上面那一格
static int MapMerged(int idx) {
    for (int guard = 0; guard < g_cfg.rows && idx >= g_cfg.cols && IsMerged(idx); ++guard)
        idx -= g_cfg.cols;
    return idx;
}
static int HitCell(LONG x, LONG y) {
    RectL a = ActiveArea();
    LONG w = a.r - a.l, h = a.b - a.t;
    if (w <= 0 || h <= 0) return -1;
    if (x < a.l || x >= a.r || y < a.t || y >= a.b) return -1;
    int c = (int)((x - a.l) * g_cfg.cols / w);
    int r = (int)((y - a.t) * g_cfg.rows / h);
    c = std::max(0, std::min(g_cfg.cols - 1, c));
    r = std::max(0, std::min(g_cfg.rows - 1, r));
    int idx = r * g_cfg.cols + c;
    // 合并格（长条键）整体算它上面那一格：点 Enter 的上半段和下半段都是同一个键
    return MapMerged(idx);
}
static int HitCorner(LONG x, LONG y) {
    if (g_cfg.cornerPct <= 0) return 0;   // 0 = 关闭四角快捷区
    // 角落快捷区锚定在「整块触控板」的角上，不受网格内缩影响：
    // 膜上的小图标就印在最边缘的那一条上，内缩之后网格已经躲开它们了。
    RectL a = g_bounds;
    LONG w = a.r - a.l, h = a.b - a.t;
    if (w <= 0 || h <= 0) return 0;
    LONG cw = w * g_cfg.cornerPct / 100;
    LONG ch = h * g_cfg.cornerPct / 100;
    bool left = x < a.l + cw, right = x >= a.r - cw;
    bool top = y < a.t + ch, bottom = y >= a.b - ch;
    if (top && left)  return 1;
    if (top && right) return 2;
    if (bottom && left)  return 3;
    if (bottom && right) return 4;
    return 0;
}

// ---------------------------------------------------------------------------
// 按键发送
// ---------------------------------------------------------------------------
// 三种注入策略（配置项 InjectMode）：
//   1 scancode : wVk + wScan + KEYEVENTF_SCANCODE，等同真实键盘报文
//   2 unicode  : KEYEVENTF_UNICODE 直接发字符码（控制台最认这条路）
//   3 vk       : 只发虚拟键码（老做法，GUI 能用、控制台多半丢）
//   0 auto     : 前台是控制台窗口就走 unicode，其它走 scancode
enum { INJ_AUTO = 0, INJ_SCAN = 1, INJ_UNICODE = 2, INJ_VK = 3 };

static int       g_injectErr = 0;          // 最近一次注入失败的系统错误码，0 表示正常
static ULONGLONG g_injectErrTick = 0;
static int       g_injectErrCount = 0;
static int       g_injectModeUsed = 0;     // 最近实际用到的策略，底栏显示

// 前台是不是控制台类窗口
static bool ForegroundIsConsole() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    wchar_t cls[128] = {};
    if (!GetClassNameW(fg, cls, 128)) return false;
    return wcscmp(cls, L"ConsoleWindowClass") == 0            // conhost
        || wcscmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0 // Windows Terminal
        || wcscmp(cls, L"PseudoConsoleWindow") == 0
        || wcscmp(cls, L"mintty") == 0;
}

static int EffectiveInjectMode() {
    if (g_cfg.injectMode != INJ_AUTO) return g_cfg.injectMode;
    return ForegroundIsConsole() ? INJ_UNICODE : INJ_SCAN;
}

// 这个虚拟键能不能直接用字符形式发出去（控制键不行，必须走扫描码）
static bool VkToCharUnicode(WORD vk, wchar_t& ch) {
    if (vk >= '0' && vk <= '9') { ch = (wchar_t)vk; return true; }
    if (vk >= 'A' && vk <= 'Z') { ch = (wchar_t)vk; return true; }
    switch (vk) {
    case VK_OEM_PERIOD: ch = L'.'; return true;
    case VK_OEM_COMMA:  ch = L','; return true;
    case VK_OEM_1:      ch = L';'; return true;
    case VK_OEM_2:      ch = L'/'; return true;
    case VK_OEM_3:      ch = L'`'; return true;
    case VK_OEM_4:      ch = L'['; return true;
    case VK_OEM_5:      ch = L'\\'; return true;
    case VK_OEM_6:      ch = L']'; return true;
    case VK_OEM_7:      ch = L'\''; return true;
    case VK_OEM_PLUS:   ch = L'='; return true;
    case VK_OEM_MINUS:  ch = L'-'; return true;
    case VK_ADD:        ch = L'+'; return true;
    case VK_SUBTRACT:   ch = L'-'; return true;
    case VK_MULTIPLY:   ch = L'*'; return true;
    case VK_DIVIDE:     ch = L'/'; return true;
    case VK_DECIMAL:    ch = L'.'; return true;
    case VK_SPACE:      ch = L' '; return true;
    default: return false;
    }
}

static void FillKeyEvent(INPUT& in, WORD vk, bool up, int mode) {
    in = INPUT{};
    in.type = INPUT_KEYBOARD;
    if (mode == INJ_UNICODE) {
        wchar_t ch = 0;
        if (VkToCharUnicode(vk, ch)) {
            in.ki.wVk = 0;
            in.ki.wScan = (WORD)ch;
            in.ki.dwFlags = KEYEVENTF_UNICODE | (up ? KEYEVENTF_KEYUP : 0);
            g_injectModeUsed = INJ_UNICODE;
            return;
        }
        mode = INJ_SCAN;                 // Enter / Back / Esc / Tab 这些只能用扫描码
    }
    if (mode == INJ_VK) {
        in.ki.wVk = vk;
        in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
        g_injectModeUsed = INJ_VK;
        return;
    }
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    if (sc) {
        in.ki.wVk = vk;                  // 同时带上虚拟键码：个别钩子/程序会直接读 wVk
        in.ki.wScan = (WORD)(sc & 0xFF);
        in.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0);
        if ((sc & 0xFF00) == 0xE000) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    else {
        in.ki.wVk = vk;
        in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    }
    g_injectModeUsed = INJ_SCAN;
}

// 发一个按键事件：失败就换另一种策略再试一次，并把错误码记下来给预览窗显示
static void SendKeyEvent(WORD vk, bool up) {
    int mode = EffectiveInjectMode();
    INPUT in{};
    FillKeyEvent(in, vk, up, mode);
    if (SendInput(1, &in, sizeof(INPUT)) != 0) return;
    DWORD err = GetLastError();
    int alt = (mode == INJ_UNICODE) ? INJ_SCAN
            : (mode == INJ_SCAN ? INJ_UNICODE : INJ_SCAN);
    FillKeyEvent(in, vk, up, alt);
    if (SendInput(1, &in, sizeof(INPUT)) != 0) return;
    g_injectErr = (int)err;
    g_injectErrTick = GetTickCount64();
    ++g_injectErrCount;
}

static void PressKey(const Binding& b, bool down) {
    if (b.vk == 0) return;
    SendKeyEvent(b.vk, !down);
}
// 组合键：一次按下+抬起
static void SendCombo(const Binding& b) {
    if (b.vk == 0) return;
    std::vector<INPUT> ins;
    int mode = EffectiveInjectMode();
    auto add = [&](WORD vk, bool up) {
        INPUT in{};
        FillKeyEvent(in, vk, up, mode);
        ins.push_back(in);
    };
    if (b.ctrl)  add(VK_CONTROL, false);
    if (b.shift) add(VK_SHIFT, false);
    if (b.alt)   add(VK_MENU, false);
    if (b.win)   add(VK_LWIN, false);
    add(b.vk, false);
    add(b.vk, true);
    if (b.win)   add(VK_LWIN, true);
    if (b.alt)   add(VK_MENU, true);
    if (b.shift) add(VK_SHIFT, true);
    if (b.ctrl)  add(VK_CONTROL, true);
    if (SendInput((UINT)ins.size(), ins.data(), sizeof(INPUT)) != 0) return;
    g_injectErr = (int)GetLastError();
    g_injectErrTick = GetTickCount64();
    ++g_injectErrCount;
}

static void ReleaseAllKeys();

static bool LaunchCalc() {
    HINSTANCE r = ShellExecuteW(nullptr, L"open", L"calc.exe", nullptr, nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)r > 32) return true;
    r = ShellExecuteW(nullptr, L"open", L"ms-calculator:", nullptr, nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)r > 32) return true;
    // 兜底：直接起 System32\calc.exe
    wchar_t dir[MAX_PATH] = {};
    if (GetSystemDirectoryW(dir, MAX_PATH)) {
        std::wstring exe = std::wstring(dir) + L"\\calc.exe";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }
    }
    return false;
}

static void UpdateTrayTip();
static void InvalidatePreview();
static void SaveConfig();
static std::wstring g_cornerHint;               // 角落刚触发的动作，预览窗上回显 2.5 秒
static ULONGLONG    g_cornerHintTick = 0;

// 托盘气泡提示（状态变化时说一声，避免「怎么没反应」）
static void Balloon(const wchar_t* text) {
    if (!g_trayAdded) return;
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    wcscpy(n.szInfoTitle, L"NumsPad");
    wcsncpy(n.szInfo, text, 255);
    n.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

static void ToggleEnabled() {
    g_cfg.enabled = !g_cfg.enabled;
    if (!g_cfg.enabled) ReleaseAllKeys();
    SaveConfig();
    UpdateTrayTip();
    InvalidatePreview();
    Balloon(g_cfg.enabled ? L"数字键盘：已启用" : L"数字键盘：已停用（触控板恢复为鼠标）");
}

static void FireCorner(int corner) {
    const Binding& b = g_cfg.corners[corner - 1];
    if (b.empty()) return;
    if (b.act == ACT_CALC)        { if (!LaunchCalc()) Balloon(L"启动计算器失败，可在 config.txt 里把 CornerTL 换成别的键"); }
    else if (b.act == ACT_TOGGLE) ToggleEnabled();
    else if (b.ctrl || b.shift || b.alt || b.win) SendCombo(b);
    else {
        // 普通键：按一下再抬起
        PressKey(b, true);
        PressKey(b, false);
    }
    // 在预览窗上回显一下，肉眼能确认「角落确实被触发了」
    static const wchar_t* names[4] = { L"\u5DE6\u4E0A", L"\u53F3\u4E0A", L"\u5DE6\u4E0B", L"\u53F3\u4E0B" };
    g_cornerHint = std::wstring(names[corner - 1]) + L"\u89D2 \u2192 " + b.label;
    g_cornerHintTick = GetTickCount64();
    InvalidatePreview();
}

static void ReleaseAllKeys() {
    for (int i = 0; i < MAX_CELLS; ++i) {
        if (g_keyDown[i]) {
            if (!g_keyIsCombo[i]) PressKey(g_cfg.cells[i], false);
            g_keyIsCombo[i] = false;
            g_keyDown[i] = false;
        }
        g_cellWant[i] = false;
    }
    if (g_applyTimerOn) { KillTimer(g_hwnd, IDT_APPLY); g_applyTimerOn = false; }
}
// 手势（四角 + 滑动）
// ---------------------------------------------------------------------------
struct Gesture {
    LONG startX = 0, startY = 0;
    LONG lastX = 0, lastY = 0;
    int  corner = 0;
    bool fired = false;
};
static std::unordered_map<ULONG, Gesture> g_gestures;
static std::unordered_set<ULONG> g_present;
static LONG g_lastX = 0, g_lastY = 0;
static bool g_haveLast = false;
static int  g_lastContacts = 0;   // 最近一帧原始触点数（不论是否启用数字模式都更新，供排查用）

// 把「本帧期望状态」应用到系统按键，带去抖与定时兜底
static void ApplyKeyStates() {
    ULONGLONG now = GetTickCount64();
    bool anyPending = false;
    for (int i = 0; i < MAX_CELLS; ++i) {
        bool want = g_cellWant[i];
        if (want && !g_keyDown[i]) {
            const Binding& b = g_cfg.cells[i];
            if (b.ctrl || b.shift || b.alt || b.win) { SendCombo(b); g_keyIsCombo[i] = true; }
            else { PressKey(b, true); }
            g_keyDown[i] = true;
            g_keyDownTime[i] = now;
        }
        else if (!want && g_keyDown[i]) {
            if (now - g_keyDownTime[i] >= g_cfg.debounceMs) {
                if (!g_keyIsCombo[i]) PressKey(g_cfg.cells[i], false);
                g_keyIsCombo[i] = false;
                g_keyDown[i] = false;
            }
            else {
                anyPending = true;
            }
        }
    }
    // 看门狗：如果 300ms 没再收到触控板报告，认为手指已经离开，清空期望状态，避免按键卡住
    bool anyKeyDown = false;
    for (int i = 0; i < MAX_CELLS; ++i) if (g_keyDown[i]) { anyKeyDown = true; break; }
    if (anyKeyDown && g_lastInputTick && now - g_lastInputTick > 300) {
        for (int i = 0; i < MAX_CELLS; ++i) g_cellWant[i] = false;
        g_gestures.clear();
    }
    bool needTimer = anyPending || anyKeyDown;
    if (needTimer && !g_applyTimerOn) {
        SetTimer(g_hwnd, IDT_APPLY, 15, nullptr);
        g_applyTimerOn = true;
    }
    else if (!needTimer && g_applyTimerOn) {
        KillTimer(g_hwnd, IDT_APPLY);
        g_applyTimerOn = false;
    }
}

// ---------------------------------------------------------------------------

static void HandleRawInput(LPARAM lParam) {
    HRAWINPUT hInput = reinterpret_cast<HRAWINPUT>(lParam);
    RAWINPUTHEADER hdr{};
    UINT sz = sizeof(hdr);
    if (GetRawInputData(hInput, RID_HEADER, &hdr, &sz, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
    UINT need = hdr.dwSize;
    if (need == 0) return;
    malloc_ptr<RAWINPUT> buf((RAWINPUT*)malloc(need));
    if (!buf) return;
    UINT cb = need;
    if (GetRawInputData(hInput, RID_INPUT, buf.get(), &cb, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
    if (hdr.dwType != RIM_TYPEHID) return;
    ++g_frames;   // 排查用：收到了几个原始输入事件

    if (g_watch) {
        // 记下这帧原始的字节，解析失败时靠它反推协议
        char head[160] = {};
        UINT n = buf.get()->header.dwSize - sizeof(RAWINPUTHEADER);
        std::string hex;
        for (UINT i = 0; i < n && i < 24; ++i) {
            char b[8] = {};
            snprintf(b, sizeof(b), "%02X ", buf.get()->data.hid.bRawData[i]);
            hex += b;
        }
        snprintf(head, sizeof(head), "frame=%llu size=%u count=%u raw=",
                 (unsigned long long)g_frames,
                 (unsigned)buf.get()->data.hid.dwSizeHid,
                 (unsigned)buf.get()->data.hid.dwCount);
        std::string line = std::string(head) + hex + "\n";
        WatchLog(line);
    }

    std::vector<contact> contacts;
    device_info* devp = nullptr;
    try {
        device_info& dev = GetDeviceInfo(hdr.hDevice);
        devp = &dev;
        dev.watchDump = g_watch;
        if (g_watch && !dev.dumpedCaps) {
            dev.dumpedCaps = true;
            std::string cap = "caps:";
            for (const auto& kv : dev.linkFlags) {
                cap += " L" + std::to_string(kv.first) + "(";
                if (kv.second & 1) cap += "id ";
                if (kv.second & 2) cap += "tip ";
                if (kv.second & 4) cap += "x ";
                if (kv.second & 8) cap += "y ";
                if (cap.back() == ' ') cap.pop_back();
                cap += ")";
            }
            cap += dev.haveXYRange ? " +haveXY\n" : " -noXY\n";
            WatchLog(cap);
        }
        if (!BoundsValid() && dev.haveXYRange) {
            g_bounds.l = dev.xMin; g_bounds.t = dev.yMin;
            g_bounds.r = dev.xMax; g_bounds.b = dev.yMax;
            WatchLog("  bounds<-descriptor\n");
        }
        contacts = GetContacts(dev, buf.get());
    }
    catch (const std::exception& e) {
        if (g_watch) { WatchLog(std::string("  parse-exception: ") + e.what() + "\n"); FlushWatch(); }
        return;
    }
    catch (...) { return; }
    if (g_watch) {
        char t[96] = {};
        snprintf(t, sizeof(t), "  parsed=%zu haveXY=%d bounds=%d\n",
                 contacts.size(), devp && devp->haveXYRange ? 1 : 0,
                 BoundsValid() ? 1 : 0);
        WatchLog(t);
    }

    // 校准模式：只收集边界
    if (g_calibrating) {
        for (const auto& c : contacts) {
            g_calibGotAny = true;
            if (g_bounds.l < 0 || c.x < g_bounds.l) g_bounds.l = c.x;
            if (g_bounds.r < 0 || c.x > g_bounds.r) g_bounds.r = c.x;
            if (g_bounds.t < 0 || c.y < g_bounds.t) g_bounds.t = c.y;
            if (g_bounds.b < 0 || c.y > g_bounds.b) g_bounds.b = c.y;
        }
        InvalidatePreview();
        return;
    }

    for (int i = 0; i < MAX_CELLS; ++i) g_cellWant[i] = false;
    g_present.clear();
    g_lastInputTick = GetTickCount64();
    g_lastContacts = (int)contacts.size();   // 排查用：即使停用数字模式也记录

    // 单指模式：同时只认一根手指，其余触点当手掌/误触丢掉
    // 优先保留「已经在跟踪」的那一根，避免两根手指都还在时目标来回跳
    if (g_cfg.mode == 0 && contacts.size() > 1) {
        auto pick = contacts.begin();
        for (auto it = contacts.begin(); it != contacts.end(); ++it) {
            if (g_gestures.count(it->id)) { pick = it; break; }
        }
        contact keep = *pick;
        contacts.assign(1, keep);
    }

    if (g_cfg.enabled && BoundsValid()) {
        for (const auto& c : contacts) {
            g_present.insert(c.id);
            g_lastX = c.x; g_lastY = c.y; g_haveLast = true;
            int corner = HitCorner(c.x, c.y);
            auto it = g_gestures.find(c.id);
            if (it == g_gestures.end()) {
                Gesture g;
                g.startX = g.lastX = c.x;
                g.startY = g.lastY = c.y;
                g.corner = corner;
                g_gestures[c.id] = g;
                if (corner && g_cfg.cornerMode == 0) {
                    FireCorner(corner);
                    g_gestures[c.id].fired = true;
                }
            }
            else {
                it->second.lastX = c.x;
                it->second.lastY = c.y;
                if (!it->second.corner) it->second.corner = corner;
            }
            if (corner == 0) {
                int idx = HitCell(c.x, c.y);
                if (idx >= 0 && idx < MAX_CELLS) g_cellWant[idx] = true;
            }
        }
    }

    // 触点消失：判断滑动触发
    for (auto it = g_gestures.begin(); it != g_gestures.end(); ) {
        if (g_present.count(it->first)) { ++it; continue; }
        Gesture& g = it->second;
        if (g.corner && !g.fired) {
            if (g_cfg.cornerMode == 2) {
                FireCorner(g.corner);          // 点一下就算，不要求滑动距离
            }
            else if (g_cfg.cornerMode == 1) {
            RectL a = ActiveArea();
            LONG w = a.r - a.l, h = a.b - a.t;
            LONG needX = w * g_cfg.swipeMinPct / 100;
            LONG needY = h * g_cfg.swipeMinPct / 100;
            LONG dx = g.lastX - g.startX;
            LONG dy = g.lastY - g.startY;
            bool fire = false;
            switch (g.corner) {
            case 1: fire = (dx >= needX || dy >= needY); break;               // 左上 -> 往右下
            case 2: fire = (-dx >= needX || dy >= needY); break;              // 右上 -> 往左下
            case 3: fire = (dx >= needX || -dy >= needY); break;              // 左下 -> 往右上
            case 4: fire = (-dx >= needX || -dy >= needY); break;             // 右下 -> 往左上
            }
            if (fire) FireCorner(g.corner);
            }
        }
        it = g_gestures.erase(it);
    }

    ApplyKeyStates();
    InvalidatePreview();
}

// ---------------------------------------------------------------------------
// 预览窗口
// ---------------------------------------------------------------------------
static HWND g_preview = nullptr;
static bool g_previewVisible = false;
static bool g_previewDirty = true;
static int  g_previewCellW = 58, g_previewCellH = 44;

static void InvalidatePreview() {
    g_previewDirty = true;
    if (g_previewVisible && g_preview) {
        RECT rc{};
        GetClientRect(g_preview, &rc);
        InvalidateRect(g_preview, &rc, FALSE);
    }
}

static void DrawPreview(HDC dc, RECT rc) {
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ old = SelectObject(mem, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(26, 28, 34));
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    SetBkMode(mem, TRANSPARENT);
    HFONT font = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
        OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(mem, font);
    HFONT smallFont = CreateFontW(-9, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
        OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Microsoft YaHei UI");

    int pad = 10, header = 24, footer = 36;
    int cw = g_previewCellW, ch = g_previewCellH;

    // 标题
    SetTextColor(mem, RGB(230, 232, 240));
    std::wstring title = L"NumsPad";
    std::wstring state = std::wstring(g_cfg.enabled ? L"数字模式" : L"触控模式")
        + L" · " + (g_cfg.mode == 0 ? L"单指" : L"多指");
    RECT tr{ pad, 6, rc.right - pad, 6 + header };
    DrawTextW(mem, title.c_str(), -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    SetTextColor(mem, g_cfg.enabled ? RGB(120, 180, 255) : RGB(150, 150, 160));
    DrawTextW(mem, state.c_str(), -1, &tr, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);

    int gridTop = pad + header;
    for (int r = 0; r < g_cfg.rows; ++r) {
        for (int c = 0; c < g_cfg.cols; ++c) {
            int idx = r * g_cfg.cols + c;
            if (IsMerged(idx)) continue;          // 被并入上方的格子不单独画
            // 长条键：本格下方若也是合并格，就把本格画成两行高
            int span = 1;
            while (r + span < g_cfg.rows && IsMerged(idx + span * g_cfg.cols)) ++span;
            int x = pad + c * cw, y = gridTop + r * ch;
            bool active = g_cfg.enabled && g_keyDown[idx];
            bool want = g_cfg.enabled && g_cellWant[idx];

            RECT cell{ x + 2, y + 2, x + cw - 2, y + ch * span - 2 };
            HBRUSH fill = CreateSolidBrush(active ? RGB(64, 140, 255) : (want ? RGB(52, 80, 130) : RGB(40, 43, 52)));
            HBRUSH border = CreateSolidBrush(active ? RGB(120, 180, 255) : RGB(66, 70, 84));
            FillRect(mem, &cell, fill);
            FrameRect(mem, &cell, border);
            DeleteObject(fill);
            DeleteObject(border);

            // 主标签
            const Binding& b = g_cfg.cells[idx];
            std::wstring lbl = b.empty() ? L"" : b.label;
            if (b.act == ACT_CALC) lbl = L"\u8BA1\u7B97";
            else if (b.act == ACT_TOGGLE) lbl = L"\u5207\u6362";
            if ((b.ctrl || b.shift || b.alt) && !b.label.empty()) lbl = L"^" + b.label;

            SetTextColor(mem, active ? RGB(255, 255, 255) : RGB(226, 229, 238));
            RECT lr = cell;
            lr.bottom -= 16;
            DrawTextW(mem, lbl.c_str(), -1, &lr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            // 小序号
            wchar_t idxs[8];
            swprintf(idxs, 8, L"%d", idx);
            SetTextColor(mem, RGB(140, 146, 160));
            RECT ir = cell;
            ir.top = ir.bottom - 15;
            HGDIOBJ keepFont = SelectObject(mem, smallFont);
            DrawTextW(mem, idxs, -1, &ir, DT_CENTER | DT_BOTTOM | DT_SINGLELINE);
            SelectObject(mem, keepFont);
        }
    }

    // 四角快捷区示意（虚线框，绑定了动作才画）
    {
        HPEN pen = CreatePen(PS_DOT, 1, RGB(90, 120, 170));
        HGDIOBJ oldPen = SelectObject(mem, pen);
        HGDIOBJ oldBrush = SelectObject(mem, GetStockObject(NULL_BRUSH));
        int gw = g_cfg.cols * cw, gh = g_cfg.rows * ch;
        int qw = gw * g_cfg.cornerPct / 100, qh = gh * g_cfg.cornerPct / 100;
        int qx[4] = { pad, pad + gw - qw, pad, pad + gw - qw };
        int qy[4] = { gridTop, gridTop, gridTop + gh - qh, gridTop + gh - qh };
        for (int q = 0; q < 4; ++q) {
            if (g_cfg.corners[q].empty()) continue;
            Rectangle(mem, qx[q] + 1, qy[q] + 1, qx[q] + qw - 1, qy[q] + qh - 1);
        }
        SelectObject(mem, oldBrush);
        SelectObject(mem, oldPen);
        DeleteObject(pen);
    }

    // 底栏：第一行是状态/坐标（刚触发角落动作时优先显示那个），第二行是排查用的关键事实
    wchar_t foot[200];
    bool hintOn = !g_cornerHint.empty() && GetTickCount64() - g_cornerHintTick < 2500;
    bool errOn  = g_injectErr != 0 && GetTickCount64() - g_injectErrTick < 5000;
    if (errOn) swprintf(foot, 200,
        L"\u6CE8\u5165\u88AB\u62D2 err=%d\uFF08\u7BA1\u7406\u5458\u7A97\u53E3\uFF1F\u8BD5\u201C\u4EE5\u7BA1\u7406\u5458\u8EAB\u4EFD\u8FD0\u884C\u201D\uFF09",
        g_injectErr);
    else if (hintOn)         swprintf(foot, 200, L"%ls", g_cornerHint.c_str());
    else if (g_calibrating)  swprintf(foot, 200, L"\u6821\u51C6\u4E2D\uFF1A\u6CBF\u8F6E\u5ED3\u5212\u4E00\u5708\u2026");
    else if (!g_cfg.enabled) swprintf(foot, 200, L"\u89E6\u63A7\u6A21\u5F0F\uFF1A\u6570\u5B57\u952E\u76D8\u5DF2\u505C\u7528\uFF08Ctrl+Alt+N \u5F00\u542F\uFF09");
    else if (!BoundsValid()) swprintf(foot, 200, L"\u5C1A\u672A\u83B7\u53D6\u89E6\u63A7\u677F\u8FB9\u754C");
    else if (g_haveLast)     swprintf(foot, 200, L"x=%ld  y=%ld", g_lastX, g_lastY);
    else                     swprintf(foot, 200, L"\u7B49\u5F85\u89E6\u6478\u2026");
    SetTextColor(mem, errOn ? RGB(240, 110, 100)
                            : ((g_cfg.enabled || g_calibrating) ? RGB(150, 156, 170) : RGB(226, 160, 100)));
    RECT fr{ pad, rc.bottom - footer, rc.right - pad, rc.bottom - footer + 16 };
    DrawTextW(mem, foot, -1, &fr, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    const wchar_t* injName = (g_injectModeUsed == INJ_UNICODE) ? L"uni"
                           : (g_injectModeUsed == INJ_VK ? L"vk" : L"scan");
    std::wstring f2 = std::wstring(L"\u5E27") + std::to_wstring(g_frames)
                    + std::wstring(L" \u89E6\u70B9") + std::to_wstring(g_lastContacts)
                    + std::wstring(L" \u00B7 \u6CE8\u5165:") + injName
                    + (IsElevated() ? L" \u00B7 \u7BA1\u7406\u5458" : L"");
    SetTextColor(mem, RGB(120, 126, 140));
    RECT fr2{ pad, rc.bottom - 18, rc.right - pad, rc.bottom - 2 };
    DrawTextW(mem, f2.c_str(), -1, &fr2, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    SelectObject(mem, oldFont);
    DeleteObject(font);
    DeleteObject(smallFont);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

static LRESULT CALLBACK PreviewProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hWnd, &ps);
        RECT rc{};
        GetClientRect(hWnd, &rc);
        DrawPreview(dc, rc);
        EndPaint(hWnd, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN:
        ReleaseCapture();
        SendMessage(hWnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;
    case WM_RBUTTONUP: {
        HMENU m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING | (g_cfg.enabled ? MF_CHECKED : 0), IDM_ENABLE, L"\u542F\u7528\u6570\u5B57\u952E\u76D8");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_RELOAD, L"\u91CD\u65B0\u52A0\u8F7D\u914D\u7F6E");
        AppendMenuW(m, MF_STRING, IDM_EDITCFG, L"\u7F16\u8F91\u914D\u7F6E\u6587\u4EF6");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_EXIT, L"\u9000\u51FA");
        POINT pt{}; GetCursorPos(&pt);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hWnd, nullptr);
        DestroyMenu(m);
        if (cmd) PostMessage(g_hwnd, WM_COMMAND, cmd, 0);
        return 0;
    }
    case WM_CLOSE:
        ShowWindow(hWnd, SW_HIDE);
        g_previewVisible = false;
        KillTimer(g_hwnd, IDT_PAINT);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wp, lp);
}

static void EnsurePreviewWindow() {
    if (g_preview) return;
    WNDCLASSEXW pc{};
    pc.cbSize = sizeof(pc);
    pc.lpfnWndProc = PreviewProc;
    pc.hInstance = g_hInst;
    pc.lpszClassName = PREVIEW_CLASS;
    pc.hCursor = LoadCursor(nullptr, IDC_SIZEALL);
    pc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassExW(&pc);

    int pad = 10, header = 24, footer = 36;
    int w = pad * 2 + g_cfg.cols * g_previewCellW + 16;
    int h = pad * 2 + header + g_cfg.rows * g_previewCellH + footer + 8;

    g_preview = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        PREVIEW_CLASS, L"NumsPad", WS_POPUP,
        100, 100, w, h, nullptr, nullptr, g_hInst, nullptr);
    ShowWindow(g_preview, SW_HIDE);
}

static void ShowPreview(bool show) {
    EnsurePreviewWindow();
    if (!g_preview) return;
    if (show) {
        int pad = 10, header = 24, footer = 36;
        int w = pad * 2 + g_cfg.cols * g_previewCellW + 16;
        int h = pad * 2 + header + g_cfg.rows * g_previewCellH + footer + 8;
        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        SetWindowPos(g_preview, HWND_TOPMOST, wa.right - w - 24, wa.bottom - h - 24, w, h, SWP_SHOWWINDOW);
        g_previewVisible = true;
        SetTimer(g_hwnd, IDT_PAINT, 50, nullptr);
    }
    else {
        ShowWindow(g_preview, SW_HIDE);
        g_previewVisible = false;
        KillTimer(g_hwnd, IDT_PAINT);
    }
}

// ---------------------------------------------------------------------------
// 托盘图标（运行时画一个 4x5 网格图案，免资源文件）
// ---------------------------------------------------------------------------
static void FillARGB(DWORD* buf, int w, int h, int x0, int y0, int x1, int y1, DWORD argb) {
    for (int y = std::max(0, y0); y < std::min(h, y1); ++y)
        for (int x = std::max(0, x0); x < std::min(w, x1); ++x)
            buf[y * w + x] = argb;
}

// 画一条有粗细的直线（用于关闭态的红叉）
static void DrawThickLine(DWORD* buf, int size, int x0, int y0, int x1, int y1, int half, DWORD argb) {
    int dx = x1 - x0, dy = y1 - y0;
    float len2 = (float)(dx * dx + dy * dy);
    if (len2 <= 0.0f) return;
    int minx = std::max(0, std::min(x0, x1) - half), maxx = std::min(size - 1, std::max(x0, x1) + half);
    int miny = std::max(0, std::min(y0, y1) - half), maxy = std::min(size - 1, std::max(y0, y1) + half);
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            float t = ((x - x0) * dx + (y - y0) * dy) / len2;
            t = std::max(0.0f, std::min(1.0f, t));
            float ex = x0 + t * dx - x, ey = y0 + t * dy - y;
            if (ex * ex + ey * ey <= (float)half * half) buf[y * size + x] = argb;
        }
    }
}

// 画图标的像素：开=蓝底白点阵，关=暗底 + 大红色叉（托盘里一眼能看出已停用）
static void PaintNumpadIcon(DWORD* px, int size, bool on) {
    const int n = size * size;
    for (int i = 0; i < n; ++i) px[i] = 0;

    int m = std::max(1, size / 16);
    DWORD bg = on ? 0xFF2B6BE0 : 0xFF33373F;
    DWORD fg = on ? 0xFFF2F5FA : 0xFF6E7686;
    FillARGB(px, size, size, m, m, size - m, size - m, bg);
    // 抠角
    int r = std::max(1, size / 6);
    for (int y = 0; y < r; ++y) {
        for (int x = 0; x < r; ++x) {
            int dx = r - x, dy = r - y;
            if (dx * dx + dy * dy > r * r) {
                px[y * size + x] = 0;
                px[y * size + (size - 1 - x)] = 0;
                px[(size - 1 - y) * size + x] = 0;
                px[(size - 1 - y) * size + (size - 1 - x)] = 0;
            }
        }
    }
    // 4x5 点阵
    int dot = std::max(1, size / 12);
    int gx0 = m + size / 8, gy0 = m + size / 9;
    int gw = size - 2 * gx0, gh = size - 2 * gy0;
    for (int r2 = 0; r2 < 4; ++r2) {
        for (int c2 = 0; c2 < 4; ++c2) {
            int cx = gx0 + gw * c2 / 4 + gw / 8;
            int cy = gy0 + gh * r2 / 5 + gh / 10;
            FillARGB(px, size, size, cx, cy, cx + dot + 1, cy + dot + 1, fg);
        }
    }
    // 底部一条（模拟第 5 行）
    FillARGB(px, size, size, gx0, size - gy0 - dot - 1, size - gx0, size - gy0, fg);

    if (!on) {
        int half = std::max(1, size * 9 / 100);    // 叉的粗细（半宽）
        int pad2 = std::max(2, size / 6);          // 叉的边缘留白
        DWORD red = 0xFFE23B2E;
        // 先画一圈白边，深色桌面上也能看清
        DrawThickLine(px, size, pad2, pad2, size - 1 - pad2, size - 1 - pad2, half, 0xFFFFFFFF);
        DrawThickLine(px, size, size - 1 - pad2, pad2, pad2, size - 1 - pad2, half, 0xFFFFFFFF);
        DrawThickLine(px, size, pad2, pad2, size - 1 - pad2, size - 1 - pad2, std::max(1, half - 1), red);
        DrawThickLine(px, size, size - 1 - pad2, pad2, pad2, size - 1 - pad2, std::max(1, half - 1), red);
    }
}

static HICON CreateNumpadIcon(int size, bool on) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC dc = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) { ReleaseDC(nullptr, dc); return nullptr; }
    DWORD* px = (DWORD*)bits;
    PaintNumpadIcon(px, size, on);

    // mask 全 0，使用 alpha
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    ReleaseDC(nullptr, dc);
    return icon;
}

static HICON g_iconOn = nullptr, g_iconOff = nullptr;

static void UpdateTrayTip() {
    if (!g_trayAdded) return;
    // 注意：MinGW 的 swprintf 里 %s 是「窄」字符串，宽字符串必须用 %ls，这里干脆用 wstring 拼接
    std::wstring tip = L"NumsPad  \u2014  ";
    tip += g_cfg.enabled ? L"\u6570\u5B57\u6A21\u5F0F" : L"\u89E6\u63A7\u6A21\u5F0F";
    tip += (g_cfg.mode == 0 ? L" \u00B7 \u5355\u6307" : L" \u00B7 \u591A\u6307");
    wcsncpy(g_nid.szTip, tip.c_str(), 127);
    g_nid.szTip[127] = L'\0';
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.hIcon = g_cfg.enabled ? g_iconOn : g_iconOff;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static bool AddTrayIcon() {
    g_iconOn = CreateNumpadIcon(32, true);
    g_iconOff = CreateNumpadIcon(32, false);
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WMAPP_NOTIFYCALLBACK;
    g_nid.hIcon = g_iconOn;
    wcscpy(g_nid.szTip, L"NumsPad");
    if (!Shell_NotifyIconW(NIM_ADD, &g_nid)) return false;
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
    g_trayAdded = true;
    UpdateTrayTip();
    return true;
}

// ---------------------------------------------------------------------------
// 开机自启
// ---------------------------------------------------------------------------
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool IsAutoStart() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    wchar_t buf[1024] = {};
    DWORD cb = sizeof(buf), type = 0;
    bool found = RegQueryValueExW(k, L"NumsPad", nullptr, &type, (BYTE*)buf, &cb) == ERROR_SUCCESS;
    RegCloseKey(k);
    return found;
}
static void SetAutoStart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring v = L"\"" + std::wstring(path) + L"\"";
        RegSetValueExW(k, L"NumsPad", 0, REG_SZ, (const BYTE*)v.c_str(),
            (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    }
    else {
        RegDeleteValueW(k, L"NumsPad");
    }
    RegCloseKey(k);
    g_cfg.autoStart = on;
}

// ---- 管理员权限开机自启：走任务计划程序 ----
// 注册表 Run 键只会以调用者的权限启动（普通用户 → medium IL），
// 于是开机后又注入不进管理员运行的 cmd。要每次都以管理员启动，必须建一个
// "登录时触发 + 以最高权限运行" 的计划任务（schtasks /RL HIGHEST）。
static bool IsElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION te{};
    DWORD cb = sizeof(te);
    bool elev = false;
    if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &cb)) elev = (te.TokenIsElevated != 0);
    CloseHandle(tok);
    return elev;
}

// 后台跑一条命令并等它结束，返回退出码（-1 表示没跑起来）
static DWORD RunHiddenWait(const std::wstring& cmdline) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi))
        return (DWORD)-1;
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

static std::wstring SchTasksPath() {
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    return std::wstring(L"\"") + sys + L"\\schtasks.exe\"";
}

// 跑命令并把它写到 stdout/stderr 的内容也收回来（schtasks 的报错全是文字，只有退出码分不出成因）
static DWORD RunCaptureWait(const std::wstring& cmdline, std::string& out) {
    out.clear();
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE r = nullptr, w = nullptr;
    if (!CreatePipe(&r, &w, &sa, 0)) return (DWORD)-1;
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = w;
    si.hStdError = w;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        CloseHandle(r);
        CloseHandle(w);
        return (DWORD)-1;
    }
    CloseHandle(w);
    char tmp[4096];
    DWORD got = 0;
    while (ReadFile(r, tmp, sizeof(tmp), &got, nullptr) && got > 0) out.append(tmp, got);
    CloseHandle(r);
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

// 控制台输出是 OEM 代码页（中文系统 GBK），转成宽字符才能塞进 MessageBox
static std::wstring OemToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_OEMCP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w2((size_t)std::max(0, n), L'\0');
    MultiByteToWideChar(CP_OEMCP, 0, s.c_str(), (int)s.size(), &w2[0], n);
    return w2;
}

static std::wstring BuildTaskCreateCmd() {
    std::wstring exe = ExeDirW() + L"\\NumsPad.exe";
    // /TR 的值本身要带引号，所以写成 \"...\"（路径含空格也能用）
    return SchTasksPath() + L" /Create /TN NumsPad /TR \"\\\"" + exe + L"\\\"\""
         + L" /SC ONLOGON /RL HIGHEST /F";
}

static bool IsAdminAutoStart() {
    return RunHiddenWait(SchTasksPath() + L" /Query /TN NumsPad") == 0;
}

static bool SetAdminAutoStart(bool on) {
    if (on && !IsElevated()) {
        MessageBoxW(nullptr,
            L"\u5F53\u524D NumsPad \u662F\u666E\u901A\u6743\u9650\u8FD0\u884C\u7684\uFF0C\u65E0\u6CD5\u5EFA\u7ACB\u201C\u4EE5\u6700\u9AD8\u6743\u9650\u8FD0\u884C\u201D\u7684\u8BA1\u5212\u4EFB\u52A1\u3002\n\n"
            L"\u8BF7\u5148\u9000\u51FA\uFF0C\u7136\u540E\u53F3\u952E NumsPad.exe \u2192 \u201C\u4EE5\u7BA1\u7406\u5458\u8EAB\u4EFD\u8FD0\u884C\u201D\uFF0C"
            L"\u518D\u52FE\u9009\u8FD9\u4E00\u9879\u3002",
            L"NumsPad", MB_OK | MB_ICONWARNING);
        return false;
    }
    std::wstring exe = ExeDirW() + L"\\NumsPad.exe";
    std::wstring cmd = on ? BuildTaskCreateCmd() : (SchTasksPath() + L" /Delete /TN NumsPad /F");
    std::string txt;
    DWORD code = RunCaptureWait(cmd, txt);
    if (code == 0 && on) {
        SetAutoStart(false);      // 两处都写会开机起两个实例，这里顺手清掉 Run 键
        MessageBoxW(nullptr,
            L"\u5DF2\u5EFA\u7ACB\u8BA1\u5212\u4EFB\u52A1\u201CNumsPad\u201D\uFF08\u767B\u5F55\u65F6\u89E6\u53D1\u3001\u4EE5\u6700\u9AD8\u6743\u9650\u8FD0\u884C\uFF09\u3002\n\n"
            L"\u4E0B\u6B21\u767B\u5F55\u5C31\u4F1A\u81EA\u52A8\u4EE5\u7BA1\u7406\u5458\u8EAB\u4EFD\u542F\u52A8\uFF0C\u4E0D\u9700\u8981\u518D\u624B\u52A8\u53F3\u952E\u3002\n"
            L"\u60F3\u53D6\u6D88\uFF1A\u518D\u70B9\u4E00\u6B21\u8FD9\u4E2A\u83DC\u5355\u9879\u3002",
            L"NumsPad", MB_OK | MB_ICONINFORMATION);
    }
    else if (code == 0 && !on) {
        MessageBoxW(nullptr, L"\u5DF2\u5220\u9664\u8BA1\u5212\u4EFB\u52A1\u201CNumsPad\u201D\u3002",
            L"NumsPad", MB_OK | MB_ICONINFORMATION);
    }
    else {
        std::wstring msg = L"schtasks \u6267\u884C\u5931\u8D25\uFF0C\u9000\u51FA\u7801 = " + std::to_wstring((long long)code) + L"\n\n";
        msg += OemToWide(txt);
        msg += L"\n\n\u4E5F\u53EF\u4EE5\u624B\u52A8\u5EFA\uFF1A\u4EFB\u52A1\u8BA1\u5212\u7A0B\u5E8F \u2192 \u521B\u5EFA\u4EFB\u52A1 \u2192 \u89E6\u53D1\u5668\u9009\u201C\u767B\u5F55\u65F6\u201D\u3001"
               L"\u52FE\u9009\u201C\u4EE5\u6700\u9AD8\u6743\u9650\u8FD0\u884C\u201D\uFF0C\u64CD\u4F5C\u586B\uFF1A\n";
        msg += exe;
        MessageBoxW(nullptr, msg.c_str(), L"NumsPad", MB_OK | MB_ICONWARNING);
    }
    return code == 0;
}

// ---------------------------------------------------------------------------
// 校准
// ---------------------------------------------------------------------------
static void StartCalibration() {
    g_bounds = RectL{ -1, -1, -1, -1 };
    g_boundsFromCalib = false;
    g_calibGotAny = false;
    g_calibrating = true;
    ReleaseAllKeys();
    MessageBoxW(nullptr,
        L"\u63A5\u4E0B\u6765 8 \u79D2\u5185\uFF0C\u8BF7\u7528\u624B\u6307\u6CBF\u89E6\u63A7\u677F\u6700\u5916\u5708\u7F13\u6162\u5212\u4E00\u5708\uFF1A\n"
        L"\u4E0A\u8FB9\u7F18 \u2192 \u53F3\u8FB9\u7F18 \u2192 \u4E0B\u8FB9\u7F18 \u2192 \u5DE6\u8FB9\u7F18\u3002\n\n"
        L"\u671F\u95F4\u4E0D\u4F1A\u8F93\u51FA\u4EFB\u4F55\u6309\u952E\u3002",
        L"NumsPad \u6821\u51C6", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    SetTimer(g_hwnd, IDT_CALIB, 8000, nullptr);
    ShowPreview(true);
    InvalidatePreview();
}
static void FinishCalibration() {
    KillTimer(g_hwnd, IDT_CALIB);
    g_calibrating = false;
    if (!BoundsValid()) {
        MessageBoxW(nullptr, L"\u672A\u91C7\u96C6\u5230\u6709\u6548\u8FB9\u754C\uFF0C\u8BF7\u91CD\u65B0\u6821\u51C6\u3002",
            L"NumsPad", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        return;
    }
    SaveCalibration();
    g_boundsFromCalib = true;
    wchar_t buf[256];
    swprintf(buf, 256, L"\u6821\u51C6\u5B8C\u6210\uFF1ALeft=%ld Top=%ld Right=%ld Bottom=%ld",
        g_bounds.l, g_bounds.t, g_bounds.r, g_bounds.b);
    if (g_trayAdded) {
        g_nid.uFlags = NIF_INFO;
        wcscpy(g_nid.szInfoTitle, L"NumsPad");
        wcsncpy(g_nid.szInfo, buf, 255);
        g_nid.dwInfoFlags = NIIF_INFO;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
    UpdateTrayTip();
    InvalidatePreview();
}

// ---------------------------------------------------------------------------
// 托盘菜单
// ---------------------------------------------------------------------------
static void ShowTrayMenu(HWND hWnd, POINT pt) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (g_cfg.enabled ? MF_CHECKED : 0), IDM_ENABLE,
        L"\u542F\u7528\u6570\u5B57\u952E\u76D8\tCtrl+Alt+N");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_cfg.mode == 0 ? MF_CHECKED : 0), IDM_MODE_SINGLE, L"\u5355\u6307\u6A21\u5F0F");
    AppendMenuW(m, MF_STRING | (g_cfg.mode == 1 ? MF_CHECKED : 0), IDM_MODE_MULTI, L"\u591A\u6307\u6A21\u5F0F");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_previewVisible ? MF_CHECKED : 0), IDM_PREVIEW, L"\u663E\u793A\u5E03\u5C40\u9884\u89C8");
    AppendMenuW(m, MF_STRING, IDM_RELOAD, L"\u91CD\u65B0\u52A0\u8F7D\u914D\u7F6E");
    AppendMenuW(m, MF_STRING, IDM_EDITCFG, L"\u7F16\u8F91\u914D\u7F6E\u6587\u4EF6");
    AppendMenuW(m, MF_STRING, IDM_CALIBRATE, L"\u91CD\u65B0\u6821\u51C6\u89E6\u63A7\u677F\u8FB9\u754C");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (IsAutoStart() ? MF_CHECKED : 0), IDM_AUTOSTART,
        L"\u5F00\u673A\u81EA\u542F\uFF08\u666E\u901A\u6743\u9650\uFF09");
    AppendMenuW(m, MF_STRING | (IsAdminAutoStart() ? MF_CHECKED : 0), IDM_AUTOSTART_ADMIN,
        L"\u5F00\u673A\u81EA\u542F\uFF08\u7BA1\u7406\u5458\u6743\u9650\uFF09");
    AppendMenuW(m, MF_STRING, IDM_TOUCHSET, L"\u6253\u5F00 Windows \u89E6\u63A7\u677F\u8BBE\u7F6E");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"\u9000\u51FA");

    SetForegroundWindow(hWnd);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hWnd, nullptr);
    DestroyMenu(m);
    if (cmd) PostMessage(hWnd, WM_COMMAND, cmd, 0);
}

static void HandleCommand(int cmd) {
    switch (cmd) {
    case IDM_ENABLE:
        ToggleEnabled();
        break;
    case IDM_MODE_SINGLE:
        g_cfg.mode = 0; SaveConfig(); UpdateTrayTip(); InvalidatePreview();
        break;
    case IDM_MODE_MULTI:
        g_cfg.mode = 1; SaveConfig(); UpdateTrayTip(); InvalidatePreview();
        break;
    case IDM_PREVIEW:
        ShowPreview(!g_previewVisible);
        break;
    case IDM_RELOAD: {
        ReleaseAllKeys();
        g_gestures.clear();
        LoadConfig();
        if (g_previewVisible) { ShowPreview(false); ShowPreview(true); }
        UpdateTrayTip();
        break;
    }
    case IDM_EDITCFG: {
        std::wstring p = ExeDirW() + L"\\config.txt";
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
            SaveConfig();   // 没有配置文件就先落一份默认的，省得记事本打开一个空文件
        }
        ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + p + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        break;
    }
    case IDM_CALIBRATE:
        StartCalibration();
        break;
    case IDM_AUTOSTART:
        SetAutoStart(!IsAutoStart());
        if (IsAutoStart()) SetAdminAutoStart(false);   // 二者只留一个，避免开机起两个实例
        break;
    case IDM_AUTOSTART_ADMIN:
        SetAdminAutoStart(!IsAdminAutoStart());
        break;
    case IDM_TOUCHSET:
        ShellExecuteW(nullptr, L"open", L"ms-settings:devices-touchpad", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case IDM_EXIT:
        ReleaseAllKeys();
        if (g_trayAdded) Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        break;
    }
}

// ---------------------------------------------------------------------------
// 主窗口过程
// ---------------------------------------------------------------------------
static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WMAPP_NOTIFYCALLBACK:
        switch (LOWORD(lp)) {
        case WM_CONTEXTMENU: {
            POINT pt{ (LONG)(short)LOWORD(wp), (LONG)(short)HIWORD(wp) };
            ShowTrayMenu(hWnd, pt);
            return 0;
        }
        case WM_LBUTTONDBLCLK:
            ShowPreview(!g_previewVisible);
            return 0;
        }
        break;
    case WM_HOTKEY:
        if (wp == HOTKEY_ID) ToggleEnabled();
        return 0;
    case WM_INPUT:
        HandleRawInput(lp);
        return 0;
    case WM_TIMER:
        if (wp == IDT_APPLY) {
            ApplyKeyStates();
        }
        else if (wp == IDT_CALIB) {
            FinishCalibration();
        }
        else if (wp == IDT_WATCH) {
            // 心跳：证明程序活着且这段时间内一个触控板事件都没收到
            WatchLog("heartbeat frames=" + std::to_string((unsigned long long)g_frames) + "\n");
            FlushWatch();
        }
        else if (wp == IDT_PAINT) {
            // 角落动作回显会过期，靠这个定时器把它清掉
            if (!g_cornerHint.empty() && GetTickCount64() - g_cornerHintTick < 3000) g_previewDirty = true;
            if (g_previewVisible && g_previewDirty) {
                g_previewDirty = false;
                RECT rc{};
                GetClientRect(g_preview, &rc);
                InvalidateRect(g_preview, &rc, FALSE);
            }
        }
        return 0;
    case WM_COMMAND:
        HandleCommand(LOWORD(wp));
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// 自检（--selftest）：把探测结果写到 exe 同目录 selftest.txt
// ---------------------------------------------------------------------------
static bool ProbePrecisionTouchpad(std::string& log) {
    UINT num = 0;
    if (GetRawInputDeviceList(nullptr, &num, sizeof(RAWINPUTDEVICELIST)) == (UINT)-1) {
        log += "GetRawInputDeviceList failed\n";
        return false;
    }
    std::vector<RAWINPUTDEVICELIST> devs(num);
    if (GetRawInputDeviceList(devs.data(), &num, sizeof(RAWINPUTDEVICELIST)) == (UINT)-1) return false;
    bool found = false;
    char buf[512];
    for (const auto& d : devs) {
        try {
            RID_DEVICE_INFO info = GetRawInputDeviceInfoStruct(d.hDevice);
            if (info.dwType != RIM_TYPEHID) continue;
            snprintf(buf, sizeof(buf), "HID device: usagePage=0x%04X usage=0x%04X",
                info.hid.usUsagePage, info.hid.usUsage);
            log += buf;
            if (info.hid.usUsagePage == HID_USAGE_PAGE_DIGITIZER && info.hid.usUsage == HID_USAGE_DIGITIZER_TOUCH_PAD) {
                device_info& di = GetDeviceInfo(d.hDevice);
                snprintf(buf, sizeof(buf), "  -> PTP, contacts=%u, X=[%ld..%ld] Y=[%ld..%ld]",
                    (unsigned)di.contactInfo.size(), di.xMin, di.xMax, di.yMin, di.yMax);
                log += buf;
                if (!di.contactInfo.empty()) found = true;
            }
            log += "\n";
        }
        catch (const std::exception& e) {
            log += "  (skip: ";
            log += e.what();
            log += ")\n";
        }
    }
    return found;
}

// --dump：把设备的 HID 描述符能力打印出来，便于排查多点触控识别问题
static int DumpHid() {
    std::string log = "NumsPad HID dump\n\n";
    char buf[512];
    UINT num = 0;
    GetRawInputDeviceList(nullptr, &num, sizeof(RAWINPUTDEVICELIST));
    std::vector<RAWINPUTDEVICELIST> devs(num);
    num = (UINT)devs.size();
    if (GetRawInputDeviceList(devs.data(), &num, sizeof(RAWINPUTDEVICELIST)) == (UINT)-1) return 1;

    for (const auto& d : devs) {
        if (d.dwType != RIM_TYPEHID) continue;
        try {
            RID_DEVICE_INFO info = GetRawInputDeviceInfoStruct(d.hDevice);
            UINT nlen = 0;
            GetRawInputDeviceInfoW(d.hDevice, RIDI_DEVICENAME, nullptr, &nlen);
            std::wstring name(nlen + 1, L'\0');
            if (nlen) GetRawInputDeviceInfoW(d.hDevice, RIDI_DEVICENAME, &name[0], &nlen);

            log += "device: " + Narrow(name) + "\n";
            snprintf(buf, sizeof(buf), "  usagePage=0x%04X usage=0x%04X\n", info.hid.usUsagePage, info.hid.usUsage);
            log += buf;
            if (info.hid.usUsagePage != HID_USAGE_PAGE_DIGITIZER) { log += "\n"; continue; }

            auto pd = GetHidPreparsedData(d.hDevice);
            for (const auto& cap : GetHidInputValueCaps(pd.get())) {
                snprintf(buf, sizeof(buf),
                    "  value link=%u page=0x%04X usage=0x%04X range=%d min=%ld max=%ld abs=%d\n",
                    (unsigned)cap.LinkCollection, (unsigned)cap.UsagePage,
                    (unsigned)(cap.IsRange ? cap.Range.UsageMin : cap.NotRange.Usage),
                    (int)cap.IsRange, cap.LogicalMin, cap.LogicalMax, (int)cap.IsAbsolute);
                log += buf;
            }
            for (const auto& cap : GetHidInputButtonCaps(pd.get())) {
                snprintf(buf, sizeof(buf), "  button link=%u page=0x%04X usage=0x%04X range=%d\n",
                    (unsigned)cap.LinkCollection, (unsigned)cap.UsagePage,
                    (unsigned)(cap.IsRange ? cap.Range.UsageMin : cap.NotRange.Usage), (int)cap.IsRange);
                log += buf;
            }
            log += "\n";
        }
        catch (const std::exception& e) {
            log += "  (skip: "; log += e.what(); log += ")\n\n";
        }
    }
    WriteLogFile(L"hid_dump.txt", log);
    if (AttachConsole(ATTACH_PARENT_PROCESS)) { fwrite(log.c_str(), 1, log.size(), stdout); fflush(stdout); }
    return 0;
}

// --simtest：用虚拟坐标验证网格/四角命中算法（不需要真的摸触控板）
static int SimTest() {
    std::string log = "NumsPad geometry self-test\n";
    char buf[256];
    LoadConfig();
    g_bounds = RectL{ 0, 0, 3520, 1945 };
    RectL a = ActiveArea();
    LONG w = a.r - a.l, h = a.b - a.t;
    snprintf(buf, sizeof(buf), "grid=%dx%d area=(%ld,%ld)-(%ld,%ld)\n",
        g_cfg.rows, g_cfg.cols, a.l, a.t, a.r, a.b);
    log += buf;

    int fails = 0;
    for (int r = 0; r < g_cfg.rows; ++r) {
        for (int c = 0; c < g_cfg.cols; ++c) {
            LONG x = a.l + (LONG)((2 * c + 1) * (double)w / (2 * g_cfg.cols));
            LONG y = a.t + (LONG)((2 * r + 1) * (double)h / (2 * g_cfg.rows));
            int got = HitCell(x, y);
            int want = MapMerged(r * g_cfg.cols + c);
            int corner = HitCorner(x, y);
            snprintf(buf, sizeof(buf), "cell(%d,%d) center=(%ld,%ld) -> idx=%d (want %d) corner=%d %s\n",
                r, c, x, y, got, want, corner, (got == want ? "" : "<-- FAIL"));
            log += buf;
            if (got != want) ++fails;
        }
    }
    struct { LONG x, y; int want; const char* name; } corners[] = {
        { g_bounds.l + 2, g_bounds.t + 2, 1, "TL" },
        { g_bounds.r - 3, g_bounds.t + 2, 2, "TR" },
        { g_bounds.l + 2, g_bounds.b - 3, 3, "BL" },
        { g_bounds.r - 3, g_bounds.b - 3, 4, "BR" },
    };
    for (const auto& t : corners) {
        int got = HitCorner(t.x, t.y);
        snprintf(buf, sizeof(buf), "corner %s (%ld,%ld) -> %d (want %d) %s\n",
            t.name, t.x, t.y, got, t.want, (got == t.want ? "" : "<-- FAIL"));
        log += buf;
        if (got != t.want) ++fails;
    }
    // 中心点必须是格子且不是角落
    int midCell = HitCell((a.l + a.r) / 2, (a.t + a.b) / 2);
    int midCorner = HitCorner((a.l + a.r) / 2, (a.t + a.b) / 2);
    snprintf(buf, sizeof(buf), "center -> cell=%d corner=%d %s\n", midCell, midCorner,
        (midCell >= 0 && midCorner == 0) ? "" : "<-- FAIL");
    log += buf;
    if (midCell < 0 || midCorner != 0) ++fails;

    snprintf(buf, sizeof(buf), "\nRESULT: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    log += buf;
    WriteLogFile(L"simtest.txt", log);
    if (AttachConsole(ATTACH_PARENT_PROCESS)) { fwrite(log.c_str(), 1, log.size(), stdout); fflush(stdout); }
    return fails ? 3 : 0;
}

static int SelfTest() {
    std::string log = "NumsPad self-test\n";
    log += "exe dir: " + ExeDir() + "\n";
    log += "config : " + CfgPath() + "\n";
    log += "calib  : " + CalibPath() + "\n\n";
    char buf[256];
    bool ok = false;
    try {
        LoadConfig();
        ReadCalibration();
        snprintf(buf, sizeof(buf), "grid: %d rows x %d cols\n", g_cfg.rows, g_cfg.cols);
        log += buf;
        snprintf(buf, sizeof(buf), "bounds: %ld %ld %ld %ld (fromCalib=%d)\n",
            g_bounds.l, g_bounds.t, g_bounds.r, g_bounds.b, (int)g_boundsFromCalib);
        log += buf;
        log += "cells: ";
        for (int i = 0; i < g_cfg.rows * g_cfg.cols && i < MAX_CELLS; ++i) {
            snprintf(buf, sizeof(buf), "[%d]%s ", i,
                g_cfg.cells[i].label.empty() ? "-" : Narrow(g_cfg.cells[i].label).c_str());
            log += buf;
        }
        log += "\n\n";
        ok = ProbePrecisionTouchpad(log);
    }
    catch (const std::exception& e) {
        log += "\nEXCEPTION: ";
        log += e.what();
        log += "\n";
    }
    catch (...) {
        log += "\nEXCEPTION: unknown\n";
    }
    log += ok ? "\nRESULT: precision touchpad FOUND\n" : "\nRESULT: precision touchpad NOT FOUND\n";

    std::wstring path = WriteLogFile(L"selftest.txt", log);

    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        fwrite(log.c_str(), 1, log.size(), stdout);
        fflush(stdout);
    }
    if (!g_quiet) {
        // GUI 子系统看不到控制台输出，直接把结果和落盘路径弹出来
        std::wstring msg;
        if (path.empty()) {
            msg = L"自检跑完了，但写文件失败（目录不可写，或被杀软拦下）。\n\n";
        }
        else {
            msg = L"结果已写入：\n" + path + L"\n\n";
        }
        std::string tail = log.size() > 800 ? log.substr(log.size() - 800) : log;
        msg += Widen(tail);
        MessageBoxW(nullptr, msg.c_str(), L"NumsPad \u81EA\u68C0", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    }
    return ok ? 0 : 2;
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
static void CheckAndPromptFirstRun() {
    if (g_boundsFromCalib) return;
    if (!BoundsValid()) {
        StartCalibration();
    }
    else {
        // 有 HID 描述符兜底范围，提示可以校准一次更准
        int r = MessageBoxW(nullptr,
            L"\u5DF2\u6309\u89E6\u63A7\u677F\u62A5\u544A\u7684\u5750\u6807\u8303\u56F4\u81EA\u52A8\u5206\u683C\u3002\n"
            L"\u5982\u679C\u5B9E\u9645\u6309\u952E\u843D\u70B9\u4E0E\u819C\u4E0A\u5370\u5237\u6709\u504F\u79FB\uFF0C\u8BF7\u5148\u6821\u51C6\u4E00\u6B21\u3002\n\n"
            L"\u73B0\u5728\u5C31\u6821\u51C6\u5417\uFF1F\uFF08\u6CBF\u89E6\u63A7\u677F\u6700\u5916\u5708\u5212\u4E00\u5708\uFF098 \u79D2\uFF09",
            L"NumsPad \u9996\u6B21\u8FD0\u884C", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST);
        if (r == IDYES) StartCalibration();
    }
}

// --icons：把托盘图标两种状态导出成 64px BMP，用来核对"关闭态红叉"画得对不对
static int DumpIcons() {
    const int size = 64;
    const wchar_t* names[2] = { L"icon-on.bmp", L"icon-off.bmp" };
    const char*    flat[2] = { "icon-on.bmp", "icon-off.bmp" };
    std::string log;
    for (int k = 0; k < 2; ++k) {
        std::vector<DWORD> px((size_t)size * size, 0);
        PaintNumpadIcon(px.data(), size, k == 0);
        std::string data;
        auto put16 = [&](int v) { data.push_back((char)(v & 0xFF)); data.push_back((char)((v >> 8) & 0xFF)); };
        auto put32 = [&](long v) { for (int i = 0; i < 4; ++i) data.push_back((char)((v >> (8 * i)) & 0xFF)); };
        const int rowBytes = size * 4, imgSize = rowBytes * size;
        put16(0x4D42);                       // 'BM'
        put32(14 + 40 + imgSize);
        put16(0); put16(0);
        put32(14 + 40);
        put32(40); put32(size); put32(size); put16(1); put16(32);
        put32(0); put32(imgSize); put32(2835); put32(2835); put32(0); put32(0);
        for (int y = size - 1; y >= 0; --y) {
            for (int x = 0; x < size; ++x) {
                DWORD c = px[(size_t)y * size + x];
                if ((c >> 24) == 0) c = 0xFFFFFFFF;   // 透明处铺白底，方便看轮廓
                data.push_back((char)(c & 0xFF));
                data.push_back((char)((c >> 8) & 0xFF));
                data.push_back((char)((c >> 16) & 0xFF));
                data.push_back((char)0xFF);
            }
        }
        WriteFileAll(ExeDirW() + L"\\" + names[k], data);
        log += std::string(flat[k]) + "  " + std::to_string(imgSize) + " bytes\r\n";
    }
    WriteLogFile(L"icons.txt", log);
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int) {
    g_hInst = hInst;
    SetProcessDPIAware();
    g_quiet = lpCmdLine && wcsstr(lpCmdLine, L"--quiet");

    if (lpCmdLine && wcsstr(lpCmdLine, L"--selftest")) {
        return SelfTest();
    }
    if (lpCmdLine && wcsstr(lpCmdLine, L"--dump")) {
        return DumpHid();
    }
    if (lpCmdLine && wcsstr(lpCmdLine, L"--icons")) {
        return DumpIcons();
    }
    // 命令行建/删"以最高权限运行"的开机自启任务（写批处理脚本时用得上）
    if (lpCmdLine && wcsstr(lpCmdLine, L"--install-autostart-admin")) {
        return SetAdminAutoStart(true) ? 0 : 1;
    }
    if (lpCmdLine && wcsstr(lpCmdLine, L"--remove-autostart-admin")) {
        return SetAdminAutoStart(false) ? 0 : 1;
    }
    // 只跑一次 schtasks /Create 并把原文写进 schtasks-test.txt，用来核对命令行引号是否正确
    if (lpCmdLine && wcsstr(lpCmdLine, L"--test-schtasks")) {
        std::wstring cmd = BuildTaskCreateCmd();
        std::string out;
        DWORD c = RunCaptureWait(cmd, out);
        std::string cmdA(cmd.begin(), cmd.end());
        WriteFileAll(ExeDirW() + L"\\schtasks-test.txt",
            "cmd: " + cmdA + "\r\n" + "exit=" + std::to_string((long long)c) + "\r\n" + out);
        return 0;
    }
    if (lpCmdLine && wcsstr(lpCmdLine, L"--simtest")) {
        return SimTest();
    }
    bool noCalib = lpCmdLine && wcsstr(lpCmdLine, L"--nocalib");
    bool showPrev = lpCmdLine && wcsstr(lpCmdLine, L"--preview");
    g_watch = lpCmdLine && wcsstr(lpCmdLine, L"--watch");
    if (g_watch) showPrev = true;

    // 单实例
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\NumsPad_SingleInstance");
    if (mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"NumsPad \u5DF2\u7ECF\u5728\u8FD0\u884C\u4E86\uFF08\u770B\u4E0B\u65B9\u6258\u76D8\u56FE\u6807\uFF09\u3002",
            L"NumsPad", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = APP_CLASS;
    if (!RegisterClassExW(&wc)) {
        MessageBoxW(nullptr, L"\u7A97\u53E3\u7C7B\u6CE8\u518C\u5931\u8D25", L"NumsPad", MB_OK | MB_ICONERROR);
        return -1;
    }
    // 收原始输入的宿主窗口必须是「真窗口」：太小的隐藏顶层窗口比 message-only 窗口更稳，
    // 部分机器的触控板驱动只会把报告投给普通窗口（message-only 窗口收不到 WM_INPUT）。
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, APP_CLASS, L"NumsPad",
        WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) {
        MessageBoxW(nullptr, L"\u521B\u5EFA\u6D88\u606F\u7A97\u53E3\u5931\u8D25", L"NumsPad", MB_OK | MB_ICONERROR);
        return -1;
    }

    LoadConfig();
    ReadCalibration();
    AddTrayIcon();
    RegisterHotKey(g_hwnd, HOTKEY_ID, MOD_CONTROL | MOD_ALT, 'N');

    // 注册精密触控板原始输入
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = HID_USAGE_PAGE_DIGITIZER;
    rid.usUsage = HID_USAGE_DIGITIZER_TOUCH_PAD;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        MessageBoxW(nullptr, L"\u6CE8\u518C\u89E6\u63A7\u677F\u539F\u59CB\u8F93\u5165\u5931\u8D25", L"NumsPad", MB_OK | MB_ICONERROR);
        return -1;
    }
    g_regOk = true;

    if (!noCalib) CheckAndPromptFirstRun();
    if (showPrev) ShowPreview(true);

    if (g_watch) {
        // 每次 --watch 都从头写一份日志：先记录探测结论，再逐帧记录原始报告
        std::string head;
        std::string probe;
        bool found = ProbePrecisionTouchpad(probe);
        head += "== NumsPad --watch ==\n";
        head += probe;
        head += found ? "probe: PTP FOUND\n" : "probe: PTP NOT FOUND\n";
        head += std::string("rawinput registered: ") + (g_regOk ? "yes" : "no") + "\n";
        head += "bounds valid: ";
        head += BoundsValid() ? "yes\n" : "no\n";
        WriteFileAll(RawLogPath(), head);
        SetTimer(g_hwnd, IDT_WATCH, 5000, nullptr);
    }

    // 启动时如果处于「触控模式」（上次关掉过），说一声，避免以为程序坏了
    if (!g_cfg.enabled && !g_quiet) {
        Balloon(L"当前是触控模式（数字键盘已停用）。按 Ctrl+Alt+N 或右键托盘勾选“启用数字键盘”。");
    }

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (mtx) CloseHandle(mtx);
    FlushWatch();
    return 0;
}
