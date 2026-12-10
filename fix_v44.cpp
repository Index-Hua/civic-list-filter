// civic-list-filter v44  (reform selected_civics height 82 -> 150 = 5 rows, same as the empire-creation list)
// - gui override: cap selected list, restore entry height
// - rect clamp: the available list's draw rect is y = base + count*rowHeight,
//   so it gets pushed down as civics are picked (the black band).
//   A worker thread finds that rect and clamps y to base + cap.
// See NOTES-blackband.md for the whole story.
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdlib>
#include <string>

static HMODULE g_self = nullptr;
static wchar_t g_logPath[MAX_PATH]{};
static wchar_t g_workDir[MAX_PATH]{};
static CRITICAL_SECTION g_cs;
static bool g_csInit = false;

typedef HANDLE(WINAPI* CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static CreateFileW_t g_realCreateFileW = nullptr;

static volatile long long g_probeR14 = 0, g_probeRdx = 0, g_probeRsp = 0;
static volatile LONG g_probeHits = 0;
static int g_watchOn = 0;   // 硬件断点观摩开关，默认关（曾经 arm 56 线程拖死游戏）
static int g_recordRect = 0;   // [probe] record=1 时才启用记录版 cave
static int g_unshrink = 0;   // 1=把"每次勾选减少一行高"改成 0（PatchUnshrink）
static volatile int g_pR14 = 0, g_pR12 = 0, g_pEbp = 0, g_pH = 0, g_pY = 0, g_pW = 0, g_pX = 0;static int g_selectedHeight = 150;
static int g_availableTop = -1;
static int g_availableHeight = -1;
static int g_patchAvailable = 0;
static int g_insertMaxHeight = 0;
static int g_entryHeight = 30;
static int g_reformSelHeight = 150;
static int g_reformAvailHeight = 300;
static int g_enabled = 1;

static int g_fixEnabled = 1;
static int g_fixBaseY = 90;
static int g_fixCap = -1;
static int g_fixBottom = 0;
static int g_fixW = 0;
static int g_fixPeriodMs = 250;
static int g_clampMode = 1;
static int g_clampCap = 150;
static int g_execProbe = 0;                 // 1 = 执行断点抓调用栈
static ULONG_PTR g_stackFrames[16]{};
static int g_stackCount = 0;
static volatile LONG g_stackDone = 0;

static void CaptureStack() {
    if (InterlockedCompareExchange(&g_stackDone, 1, 0) != 0) return;
    __try {
        g_stackCount = (int)RtlCaptureStackBackTrace(2, 16, (PVOID*)g_stackFrames, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_stackCount = 0;
    }
}

static void EnsureDirs(HMODULE self) {
    wchar_t dll[MAX_PATH]; GetModuleFileNameW(self, dll, MAX_PATH);
    wchar_t* p = wcsrchr(dll, L'\\'); if (p) *p = 0;
    wcscpy_s(g_workDir, dll);
    wchar_t logs[MAX_PATH]; swprintf_s(logs, L"%s\\logs", dll);
    CreateDirectoryW(logs, nullptr);
    swprintf_s(g_logPath, L"%s\\plugin.log", logs);
}

static void LogW(const wchar_t* fmt, ...) {
    if (!g_csInit) return;
    EnterCriticalSection(&g_cs);
    HANDLE h = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t line[2048];
        int n = swprintf_s(line, L"[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
        va_list ap; va_start(ap, fmt);
        n += vswprintf_s(line + n, 2048 - n, fmt, ap);
        va_end(ap);
        if (n > 0 && n < 2000) { line[n++] = L'\n'; line[n] = 0; }
        char utf8[8192];
        int m = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), nullptr, nullptr);
        DWORD written = 0;
        if (m > 1) WriteFile(h, utf8, (DWORD)(m - 1), &written, nullptr);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_cs);
}

static void LoadIni() {
    wchar_t ini[MAX_PATH];
    swprintf_s(ini, L"%s\\civic_list_filter.ini", g_workDir);
    char pathA[MAX_PATH * 2]{};
    WideCharToMultiByte(CP_ACP, 0, ini, -1, pathA, sizeof(pathA), nullptr, nullptr);
    if (GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES) return;
    g_enabled = GetPrivateProfileIntA("layout", "enabled", 1, pathA);
    g_recordRect = GetPrivateProfileIntA("probe", "record", 0, pathA);
    g_unshrink = GetPrivateProfileIntA("layout", "unshrink", 0, pathA);
    g_watchOn = 0;   // 硬性关闭：不再给任何线程装硬件断点
    g_selectedHeight = GetPrivateProfileIntA("layout", "selected_height", 150, pathA);
    g_availableTop = GetPrivateProfileIntA("layout", "available_top", -1, pathA);
    g_availableHeight = GetPrivateProfileIntA("layout", "available_height", -1, pathA);
    g_patchAvailable = GetPrivateProfileIntA("layout", "available_patch", 0, pathA);
    g_insertMaxHeight = GetPrivateProfileIntA("layout", "insert_max_height", 0, pathA);
    g_entryHeight = GetPrivateProfileIntA("layout", "entry_height", 30, pathA);
    g_reformSelHeight = GetPrivateProfileIntA("layout", "reform_selected_height", 150, pathA);
    g_reformAvailHeight = GetPrivateProfileIntA("layout", "reform_available_height", 300, pathA);

    g_fixEnabled = GetPrivateProfileIntA("fix", "enabled", 1, pathA);
    g_fixBaseY = GetPrivateProfileIntA("fix", "base_y", 90, pathA);
    g_fixCap = GetPrivateProfileIntA("fix", "cap_height", -1, pathA);
    g_fixBottom = GetPrivateProfileIntA("fix", "bottom", 0, pathA);
    g_fixW = GetPrivateProfileIntA("fix", "width", 0, pathA);
    g_fixPeriodMs = GetPrivateProfileIntA("fix", "period_ms", 250, pathA);
    g_clampMode = GetPrivateProfileIntA("clamp", "mode", 1, pathA);
    g_clampCap = GetPrivateProfileIntA("clamp", "cap_height", 150, pathA);
    if (g_fixCap < 0) g_fixCap = g_selectedHeight;
    if (g_fixPeriodMs < 50) g_fixPeriodMs = 50;
}

static std::string ReadAll(HANDLE h) {
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz)) return {};
    if (sz.QuadPart <= 0 || sz.QuadPart > 64 * 1024 * 1024) return {};
    std::string out;
    out.resize((size_t)sz.QuadPart);
    LARGE_INTEGER zero{};
    SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    DWORD read = 0, total = 0;
    while (total < out.size() && ReadFile(h, &out[total], (DWORD)(out.size() - total), &read, nullptr) && read > 0)
        total += read;
    out.resize(total);
    return out;
}

static bool SetYAfter(std::string& s, size_t bracePos, int val) {
    size_t ypos = s.find("y", bracePos);
    if (ypos == std::string::npos || ypos > bracePos + 200) return false;
    size_t eq = s.find('=', ypos);
    if (eq == std::string::npos || eq > ypos + 8) return false;
    size_t numStart = eq + 1;
    while (numStart < s.size() && (s[numStart] == ' ' || s[numStart] == '\t')) numStart++;
    size_t numEnd = numStart;
    if (numEnd < s.size() && s[numEnd] == '-') numEnd++;
    while (numEnd < s.size() && isdigit((unsigned char)s[numEnd])) numEnd++;
    if (numEnd == numStart) return false;
    s.replace(numStart, numEnd - numStart, std::to_string(val));
    return true;
}

static void PatchList(std::string& s, const char* elem, int sizeY, int posY) {
    std::string anchor = std::string("name = \"") + elem + "\"";
    size_t a = s.find(anchor);
    if (a == std::string::npos) { LogW(L"  skip %hs (not in this gui)", elem); return; }
    size_t limit = a + 3000;

    if (posY >= 0) {
        size_t p = s.find("position = {", a);
        if (p != std::string::npos && p < limit) {
            if (SetYAfter(s, p, posY)) LogW(L"  %hs position y -> %d", elem, posY);
        }
    }
    size_t q = s.find("size = {", a);
    if (q == std::string::npos || q > limit) { LogW(L"  %hs size block not found", elem); return; }
    if (sizeY >= 0 && SetYAfter(s, q, sizeY)) LogW(L"  %hs size y -> %d", elem, sizeY);

    size_t close = s.find('}', q);
    if (close == std::string::npos) return;
    size_t mh = s.find("max_height", close);
    if (mh != std::string::npos && mh < close + 200) {
        size_t eq = s.find('=', mh);
        size_t numStart = eq + 1;
        while (numStart < s.size() && (s[numStart] == ' ' || s[numStart] == '\t')) numStart++;
        size_t numEnd = numStart;
        while (numEnd < s.size() && isdigit((unsigned char)s[numEnd])) numEnd++;
        s.replace(numStart, numEnd - numStart, std::to_string(sizeY));
        LogW(L"  %hs max_height -> %d", elem, sizeY);
        return;
    }
    if (sizeY > 0 && g_insertMaxHeight) {
        size_t lineStart = s.rfind('\n', q);
        std::string indent = "                ";
        if (lineStart != std::string::npos && lineStart + 1 < q) {
            size_t i = lineStart + 1;
            std::string got;
            while (i < q && (s[i] == ' ' || s[i] == '\t')) got.push_back(s[i++]);
            if (!got.empty()) indent = got;
        }
        std::string add = "\r\n" + indent + "max_height = " + std::to_string(sizeY);
        s.insert(close + 1, add);
        LogW(L"  %hs max_height inserted = %d", elem, sizeY);
    }
}

static void PatchEntryTemplate(std::string& s) {
    const char* anchor = "name = \"customization_selected_civic_entry\"";
    size_t a = s.find(anchor);
    if (a == std::string::npos) return;
    size_t sz = s.find("size = {", a);
    if (sz == std::string::npos || sz > a + 400) return;
    size_t he = s.find("height", sz);
    if (he == std::string::npos || he > sz + 80) return;
    size_t eq = s.find('=', he);
    size_t n = eq + 1;
    while (n < s.size() && (s[n] == ' ' || s[n] == '\t')) n++;
    size_t e = n;
    while (e < s.size() && isdigit((unsigned char)s[e])) e++;
    s.replace(n, e - n, std::to_string(g_entryHeight));
    LogW(L"  civic entry height -> %d", g_entryHeight);
}

static std::string PatchGui(const std::string& text) {
    std::string out = text;
    PatchEntryTemplate(out);
    if (text.find("selected_civics") != std::string::npos) {
        PatchList(out, "selected_civics", g_reformSelHeight, -1);
        if (g_patchAvailable) PatchList(out, "available_civics", g_reformAvailHeight, -1);
    } else {
        PatchList(out, "selected_entries", g_selectedHeight, -1);
        if (g_patchAvailable) PatchList(out, "available_entries", g_availableHeight, g_availableTop);
    }
    return out;
}

static bool EndsWithW(const wchar_t* path, const wchar_t* tail) {
    size_t n = wcslen(path), m = wcslen(tail);
    if (n < m) return false;
    return _wcsicmp(path + (n - m), tail) == 0;
}

static bool IsTargetGui(const wchar_t* path) {
    if (!path) return false;
    return EndsWithW(path, L"customize_species_editors.gui") || EndsWithW(path, L"government_mod_window.gui");
}

static HANDLE WINAPI HookCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                     DWORD disp, DWORD flags, HANDLE tmpl) {
    if (!g_enabled || !IsTargetGui(name)) return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);

    HANDLE real = g_realCreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, sa, OPEN_EXISTING, flags, nullptr);
    if (real == INVALID_HANDLE_VALUE) return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);
    std::string text = ReadAll(real);
    CloseHandle(real);
    if (text.empty()) return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);

    LogW(L"gui from: %ls", name);
    std::string patched = PatchGui(text);
    if (patched == text) { LogW(L"  no change, using original"); return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl); }

    wchar_t tmp[MAX_PATH];
    swprintf_s(tmp, L"%s\\out_customize_species_editors.gui", g_workDir);
    HANDLE w = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (w == INVALID_HANDLE_VALUE) return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);
    DWORD wr = 0;
    WriteFile(w, patched.data(), (DWORD)patched.size(), &wr, nullptr);
    CloseHandle(w);

    HANDLE out = g_realCreateFileW(tmp, access, FILE_SHARE_READ, sa, OPEN_EXISTING, flags, nullptr);
    if (out == INVALID_HANDLE_VALUE) return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);
    LogW(L"  served patched gui (%u bytes)", wr);
    return out;
}

static bool HookImport(const char* dllName, const char* funcName, void* newFn, void** oldFn) {
    unsigned char* base = (unsigned char*)GetModuleHandleW(nullptr);
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; imp->Name; imp++) {
        const char* mod = (const char*)(base + imp->Name);
        if (_stricmp(mod, dllName) != 0) continue;
        auto thunk = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        auto nameThunk = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        for (; thunk->u1.Function; thunk++, nameThunk++) {
            if (!nameThunk || (nameThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG)) continue;
            auto byName = (IMAGE_IMPORT_BY_NAME*)(base + nameThunk->u1.AddressOfData);
            if (strcmp((const char*)byName->Name, funcName) != 0) continue;
            DWORD old = 0;
            if (!VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return false;
            if (oldFn) *oldFn = (void*)thunk->u1.Function;
            thunk->u1.Function = (ULONG_PTR)newFn;
            VirtualProtect(&thunk->u1.Function, sizeof(void*), old, &old);
            LogW(L"IAT hooked: %hs!%hs", dllName, funcName);
            return true;
        }
    }
    LogW(L"IAT: %hs!%hs not found", dllName, funcName);
    return false;
}

// ---------------------------------------------------------------------------
// available list draw rect: [x][y][w][h][x2][y2], x == x2 == 13, y == y2
// y = base + count * rowHeight (rowHeight 30), bottom = y + h stays constant
// ---------------------------------------------------------------------------
static volatile LONG g_clampCount = 0;
static const int g_maxClamp = 5000;

static bool RectLooksRight(const int* a) {
    if (a[0] != 13 || a[4] != 13) return false;
    if (a[1] != a[5]) return false;
    if (a[1] < g_fixBaseY || a[1] > g_fixBaseY + 30 * 200) return false;
    if (a[1] % 30 != 0) return false;
    if (a[2] < 300 || a[2] > 400) return false;
    if (a[3] <= 40 || a[3] > 700) return false;
    int bottom = a[1] + a[3];
    if (g_fixBottom > 0 && bottom != g_fixBottom) return false;
    if (g_fixW > 0 && a[2] != g_fixW) return false;
    if (g_fixBottom == 0 && (bottom < 480 || bottom > 620)) return false;
    return true;
}

static bool FixOne(int* a) {
    int y = a[1], h = a[3];
    int bottom = y + h;
    int target = g_fixBaseY + g_fixCap;
    if (y <= target) return false;
    DWORD old = 0;
    if (!VirtualProtect(a, sizeof(int) * 6, PAGE_READWRITE, &old)) return false;
    a[1] = target;
    a[3] = bottom - target;
    a[5] = target;
    VirtualProtect(a, sizeof(int) * 6, old, &old);
    LONG n = InterlockedIncrement(&g_clampCount);
    if (n <= 40 || (n % 50) == 0)
        LogW(L"clamp rect %p: y %d -> %d (h %d -> %d, bottom %d) [#%ld]",
             (void*)a, y, target, h, bottom - target, bottom, n);
    return true;
}

static const int g_maxSkip = 16;
static int* g_cand[16]{};
static int g_candCount = 0;

static bool IsSkipped(int* p) {
    for (int i = 0; i < g_candCount; ++i) if (g_cand[i] == p) return true;
    return false;
}

static void AddSkip(int* p) {
    if (g_candCount < g_maxSkip) g_cand[g_candCount++] = p;
}

// ---------------------------------------------------------------------------
// write-watch: hardware write breakpoint (DR0) on the rect's y field
// ---------------------------------------------------------------------------
static int* g_watchAddr = nullptr;
static ULONG_PTR g_watchRip[8]{};
static int g_watchRipCount = 0;
static volatile LONG g_drArmed = 0;

static bool ArmHardwareBP(void* addr);
static volatile LONG g_hitCount = 0;
static int g_lastLoggedHits = 0;
static int* g_armAddr[4]{};
static int g_armCount = 0;

// called from the debug handler right after the game wrote a rect's y:
// no code is patched, we only put the value back before the frame is drawn
// 在执行地址上装 4 个执行断点（DR7 RW=00 LEN=00）
static bool ArmExecBP(void* addr) {
    g_execProbe = 1;
    g_armAddr[0] = nullptr; g_armCount = 0;
    g_drArmed = 0;
    DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(0x4, 0);
    if (snap == INVALID_HANDLE_VALUE) { LogW(L"[xbp] snapshot failed"); return false; }
    THREADENTRY32 te{}; te.dwSize = sizeof(te);
    int n = 0;
    if (Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
        if (!th) continue;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(th, &ctx)) {
            ctx.Dr0 = (DWORD64)addr;
            ctx.Dr7 = 0x00000001ULL;      // L0=1, RW0=00(执行), LEN0=00(1字节)
            SetThreadContext(th, &ctx);
            ++n;
        }
        CloseHandle(th);
    } while (Thread32Next(snap, &te));
    CloseHandle(snap);
    LogW(L"[xbp] exec BP armed on %p for %d thread(s)", addr, n);
    return n > 0;
}
static void ClampRectNow(int* a) {
    if (!a) return;
    int* r = a - 1;                      // rect: [x][y][w][h]
    __try {
        if (r[0] != 13) return;
        int y = r[1], w = r[2], h = r[3];
        if (w < 300 || w > 400) return;
        int bottom = y + h;
        if (bottom < 480 || bottom > 620) return;
        int target = g_fixBaseY + g_clampCap;
        if (y <= target) return;
        r[1] = target;
        r[3] = bottom - target;
        InterlockedIncrement(&g_hitCount);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static LONG CALLBACK VehHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != STATUS_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    if (g_execProbe) {
        CaptureStack();
        ep->ContextRecord->Dr0 = 0; ep->ContextRecord->Dr1 = 0;
        ep->ContextRecord->Dr2 = 0; ep->ContextRecord->Dr3 = 0;
        ep->ContextRecord->Dr7 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!g_drArmed) return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < g_armCount; ++i) ClampRectNow(g_armAddr[i]);
    return EXCEPTION_CONTINUE_EXECUTION; // DR stays armed for the next write
}

static bool ArmHardwareBP(void* addr) {
    if (InterlockedCompareExchange(&g_drArmed, 1, 0) != 0) return false;
    g_watchAddr = nullptr;
    DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(0x00000004, 0);
    if (snap == INVALID_HANDLE_VALUE) { g_drArmed = 0; return false; }
    THREADENTRY32 te{}; te.dwSize = sizeof(te);
    int n = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
            if (!th) continue;
            // no SuspendThread: it can deadlock on the heap lock
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &ctx)) {
                ctx.Dr0 = (DWORD64)g_armAddr[0];
                ctx.Dr1 = (DWORD64)g_armAddr[1];
                ctx.Dr2 = (DWORD64)g_armAddr[2];
                ctx.Dr3 = (DWORD64)g_armAddr[3];
                ctx.Dr7 = 0x55ULL | (0xDULL << 16) | (0xDULL << 20) | (0xDULL << 24) | (0xDULL << 28);
                SetThreadContext(th, &ctx);
                ++n;
            }

            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    LogW(L"[watch] %d hardware BP(s) armed for %d thread(s)", g_armCount, n);
    return n > 0;
}

// ---- 2026-12-02 新方案：取消"每次勾选把可选区减掉一个行高" ----
// 0x1EEA955: 45 29 D6  ->  sub r14d, edx   （缩小量）
// 改成 90 90 90（不缩小）。y 已被 cave 固定为 240，本 patch 只影响被减掉的那一步。
static int g_noAccum = 1;
// ---- 2026-12-02 晚：只触发一次的硬件执行断点，读 r12/ebp 真实值 ----
static ULONG_PTR g_dbgSite = 0;
static volatile LONG g_dbgHits = 0;
static volatile LONG g_dbgArmed = 0;

static LONG CALLBACK R12Veh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != 0x80000004) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    LONG n = InterlockedIncrement(&g_dbgHits);
    if (n <= 30) {
        __try {
            int* p = (int*)(c->Rsp + 0x20);
            LogW(L"[rect] #%ld x=%d y=%d w=%d h=%d | r12=%lld ebp=%lld r14=%lld",
                 n, p[0], p[1], p[2], p[3],
                 (long long)c->R12, (long long)c->Rbp, (long long)c->R14);
        } __except (EXCEPTION_EXECUTE_HANDLER) { LogW(L"[rect] #%ld 读栈失败", n); }
    }
    if (n >= 30) { c->Dr7 = 0; c->Dr0 = 0; }   // 连续抓 30 次后解除
    return EXCEPTION_CONTINUE_EXECUTION;
}

static DWORD WINAPI ArmOnce(LPVOID) {
    Sleep(2500);
    // 无条件执行（只触发一次、命中即自解）
    g_dbgSite = (ULONG_PTR)GetModuleHandleW(nullptr) + 0x1EEA971;
    AddVectoredExceptionHandler(1, R12Veh);
    LogW(L"[r12v] site=%p arming threads (once each)", (void*)g_dbgSite);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { LogW(L"[r12v] snap failed"); return 0; }
    THREADENTRY32 te; te.dwSize = sizeof(te);
    DWORD pid = GetCurrentProcessId(); int armed = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE th = OpenThread(THREAD_GET_CONTEXT|THREAD_SET_CONTEXT|THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
            if (!th) continue;
            if (SuspendThread(th) == (DWORD)-1) { CloseHandle(th); continue; }
            CONTEXT c; memset(&c, 0, sizeof(c)); c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &c)) {
                c.Dr0 = g_dbgSite;
                c.Dr7 = (c.Dr7 & ~0xFFFFFFFFull) | 0x00000001ull;   // L0=1, RW0/LEN0=0 执行断点
                if (SetThreadContext(th, &c)) ++armed;
            }
            ResumeThread(th); CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    InterlockedExchange(&g_dbgArmed, armed);
    LogW(L"[r12v] armed %d thread(s), 命中一次即自解", armed);
    return 0;
}
static void PatchNoAccum() {
    if (!g_noAccum) return;
    unsigned char* site = (unsigned char*)((ULONG_PTR)GetModuleHandleW(nullptr) + 0x1EEA948);
    const unsigned char orig[3] = { 0x44, 0x03, 0xF1 };
    __try {
        for (int i = 0; i < 3; ++i) if (site[i] != orig[i]) { LogW(L"[noaccum] byte mismatch %02X %02X %02X", site[0], site[1], site[2]); return; }
        DWORD old = 0;
        if (VirtualProtect(site, 3, PAGE_EXECUTE_READWRITE, &old)) {
            site[0] = 0x90; site[1] = 0x90; site[2] = 0x90;
            FlushInstructionCache(GetCurrentProcess(), site, 3);
            VirtualProtect(site, 3, old, &old);
            LogW(L"[noaccum] patched: add r14d,ecx -> NOP");
        } else LogW(L"[noaccum] VirtualProtect failed %lu", GetLastError());
    } __except (EXCEPTION_EXECUTE_HANDLER) { LogW(L"[noaccum] exception"); }
}
static void PatchUnshrink() {
    if (!g_unshrink) return;
    unsigned char* site = (unsigned char*)((ULONG_PTR)GetModuleHandleW(nullptr) + 0x1EEA955);
    const unsigned char orig[3] = { 0x44, 0x2B, 0xF2 };
    __try {
        for (int i = 0; i < 3; ++i) if (site[i] != orig[i]) { LogW(L"[unshrink] byte mismatch"); return; }
        DWORD old = 0;
        if (VirtualProtect(site, 3, PAGE_EXECUTE_READWRITE, &old)) {
            site[0] = 0x90; site[1] = 0x90; site[2] = 0x90;
            FlushInstructionCache(GetCurrentProcess(), site, 3);
            VirtualProtect(site, 3, old, &old);
            LogW(L"[unshrink] patched: sub r14d,edx -> NOP (缩小量归零)");
        } else LogW(L"[unshrink] VirtualProtect failed %lu", GetLastError());
    } __except (EXCEPTION_EXECUTE_HANDLER) { LogW(L"[unshrink] exception"); }
}
// ---- 2026-12-02 新方案：不动代码，只把「可选区矩形」的 h 修成 294 ----
// 依据实证日志：内存里活矩形 = (13, 90+30n, 344, 444)；绘制 y 已被 cave 钉成 240，
// 所以 h 必须 = 534-240 = 294，否则底边画到 684 越界 -> 底部黑带。
static DWORD WINAPI RectHeightFixer(LPVOID) {
    int lastN = -1;
    for (;;) {
        Sleep(400);
        __try {
            ULONG_PTR addr = 0; int fixed = 0;
            while (addr < 0x7FFFFFFF0000ULL) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQueryEx(GetCurrentProcess(), (LPCVOID)addr, &mbi, sizeof(mbi))) break;
                ULONG_PTR base = (ULONG_PTR)mbi.BaseAddress;
                SIZE_T size = mbi.RegionSize;
                if (base && size && mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                    (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_EXECUTE_READWRITE) &&
                    size <= 64u * 1024u * 1024u) {
                    int* p = (int*)base;
                    int* end = (int*)(base + size - 16);
                    for (; p < end; ++p) {
                        if (p[0] == 13 && p[2] == 344 && (p[3] == 444 || p[3] == 294)) {
                            int y = p[1];
                            if (y >= 90 && y <= 240 && ((y - 90) % 30) == 0) {
                                p[3] = 444;   // 还原成满高，底边 90+444=534
                                ++fixed;
                                break;
                            }
                        }
                    }
                }
                addr = base + size;
            }
            if (fixed != lastN) { lastN = fixed; LogW(L"[hfix] rect h -> 444, hit %d", fixed); }
        } __except (EXCEPTION_EXECUTE_HANDLER) { }
    }
    return 0;
}
static int* ScanBuffer(int* q, int* end) {
    __try {
        for (; q <= end; ++q) {
            if (q[0] == 13 && q[4] == 13 && q[1] == q[5] && RectLooksRight(q) && !IsSkipped(q))
                return q;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return nullptr;
}

static int* FindRect() {
    MEMORY_BASIC_INFORMATION mbi{};
    unsigned char* p = nullptr;
    while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        unsigned char* base = (unsigned char*)mbi.BaseAddress;
        size_t size = mbi.RegionSize;
        DWORD prot = mbi.Protect & 0xFF;
        bool readable = (prot == PAGE_READWRITE || prot == PAGE_WRITECOPY);
        bool noaccess = (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0;
        bool ok = (mbi.State == MEM_COMMIT) && (mbi.Type == MEM_PRIVATE) && readable && !noaccess
                  && size >= 0x1000 && size <= (size_t)512 * 1024 * 1024;
        if (ok) {
            int* q = (int*)base;
            int* end = (int*)(base + size) - 6;
            int* hit = ScanBuffer(q, end);
            if (hit) return hit;
        }
        unsigned char* next = base + size;
        if (next <= p) break;
        p = next;
    }
    return nullptr;
}

static DWORD WINAPI RectFixer(LPVOID) {
    if (!g_fixEnabled) { LogW(L"[fix] disabled"); return 0; }
    LogW(L"[fix] thread up: base_y=%d cap=%d bottom=%d w=%d period=%dms",
         g_fixBaseY, g_fixCap, g_fixBottom, g_fixW, g_fixPeriodMs);
    int* cached = nullptr;
    DWORD lastScan = 0;
    DWORD lastArm = 0;
    int missLog = 0;
    for (;;) {
        Sleep(g_fixPeriodMs);
        if (g_clampCount >= g_maxClamp) { LogW(L"[fix] clamp limit reached, stop"); return 0; }
        // re-check every candidate each tick
        for (int i = 0; i < g_candCount; ++i) {
            int* p = g_cand[i];
            if (p && RectLooksRight(p) && p[1] > g_fixBaseY + g_fixCap) {
                FixOne(p);
                cached = p;
            }
        }
        {
            static long long lastR14 = 0;
            long long cur = g_probeR14;
            if (cur && cur != lastR14) { lastR14 = cur; LogW(L"[probe] r14=%lld rdx=0x%llX rsp=0x%llX", cur, g_probeRdx, g_probeRsp); }
        }        if (g_hitCount != g_lastLoggedHits) { g_lastLoggedHits = g_hitCount; LogW(L"[clamp] clamped %ld time(s)", g_hitCount); }
        if (g_stackCount > 0 && g_execProbe) {
            ULONG_PTR mb = (ULONG_PTR)GetModuleHandleW(nullptr);
            for (int si = 0; si < g_stackCount; ++si) {
                ULONG_PTR fr = g_stackFrames[si];
                if (fr >= mb) LogW(L"[xbp] frame %d: module+0x%llX", si, (unsigned long long)(fr - mb));
                else LogW(L"[xbp] frame %d: 0x%llX", si, (unsigned long long)fr);
            }
            g_stackCount = 0; g_execProbe = 0;
        }
        if (cached) { cached = nullptr; continue; }
        // (re)arm DR0..DR3 on the newest candidates, at most once per 2s
        {
            DWORD nowA = GetTickCount();
            int start = g_candCount > 4 ? g_candCount - 4 : 0;
            if (g_candCount > 0 && (nowA - lastArm) > 2000) {
                int* keep[4]{};
                int kc = 0;
                for (int i = start; i < g_candCount && kc < 4; ++i) {
                    int* c = g_cand[i];
                    if (!c || !RectLooksRight(c)) continue;
                    keep[kc++] = &c[1];
                }
                bool same = (kc == g_armCount);
                for (int i = 0; i < kc && same; ++i) if (g_armAddr[i] != keep[i]) same = false;
                if (!same && kc > 0) {
                    for (int i = 0; i < 4; ++i) g_armAddr[i] = (i < kc) ? keep[i] : nullptr;
                    g_armCount = kc;
                    g_drArmed = 0;
                    ArmHardwareBP(nullptr);
                }
                lastArm = nowA;
            }
        }
        DWORD now = GetTickCount();
        if (now - lastScan < 1000) continue;
        lastScan = now;
        int* r = FindRect();
        if (r) {
            AddSkip(r);
            LogW(L"[fix] candidate %p (x=%d y=%d w=%d h=%d, total=%d)", (void*)r, r[0], r[1], r[2], r[3], g_candCount);
            if (r[1] > g_fixBaseY + g_fixCap) FixOne(r);

        } else if (missLog < 20) {
            ++missLog;
            LogW(L"[fix] scan: no rect yet (#%d)", missLog);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// code patch: clamp the civics available-list rect right after the game writes it
// site: RVA 0x1DFBE7A  (mov r8,[rdi] ; mov rdx,rax)  6 bytes
// ---------------------------------------------------------------------------

static void ClampWidget(void* widget) {
    if (!widget) return;
    int* a = (int*)((char*)widget + 0x2CC);
    __try {
        if (a[0] != 13) return;                       // x
        int y = a[1], w = a[2], h = a[3];
        if (w < 300 || w > 400) return;
        int bottom = y + h;
        if (bottom < 480 || bottom > 620) return;
        static volatile LONG n = 0;
        LONG k = InterlockedIncrement(&n);
        if (k <= 30) LogW(L"[probe] w=%p x=%d y=%d wd=%d h=%d bottom=%d", widget, a[0], y, w, h, bottom);
        if (g_clampMode < 2) return;
        int target = g_fixBaseY + g_clampCap;
        if (y <= target) return;
        a[1] = target;
        a[3] = bottom - target;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

static bool PatchClampAt(unsigned char* site) {
    static const unsigned char kExpect[6] = { 0x4C, 0x8B, 0x07, 0x48, 0x8B, 0xD0 };
    if (memcmp(site, kExpect, 6) != 0) {
        LogW(L"[clamp] %p bytes mismatch, skip", (void*)site);
        return false;
    }
    // find a cave within +-2GB of the site
    unsigned char* cave = nullptr;
    for (ULONG_PTR delta = 0x10000; delta < 0x70000000ULL && !cave; delta += 0x10000) {
        unsigned char* hint = site + delta;
        cave = (unsigned char*)VirtualAlloc(hint, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    }
    if (!cave) { LogW(L"[clamp] no cave"); return false; }

    unsigned char* p = cave;
    const unsigned char pre[] = {
        0x50, 0x52, 0x51,
        0x41, 0x50, 0x41, 0x51, 0x41, 0x53,
        0x49, 0x89, 0xE3,
        0x48, 0x83, 0xE4, 0xF0,
        0x48, 0x83, 0xEC, 0x20,
        0x48, 0x89, 0xF9,
        0xE8, 0, 0, 0, 0
    };
    memcpy(p, pre, sizeof(pre));
    ULONG_PTR callNext = (ULONG_PTR)(p + sizeof(pre));
    *(int*)(p + sizeof(pre) - 4) = (int)((ULONG_PTR)&ClampWidget - callNext);
    p += sizeof(pre);
    const unsigned char post[] = {
        0x4C, 0x89, 0xDC,
        0x41, 0x5B, 0x41, 0x59, 0x41, 0x58, 0x59, 0x5A, 0x58,
        0x4C, 0x8B, 0x07,
        0x48, 0x8B, 0xD0,
        0xE9, 0, 0, 0, 0
    };
    memcpy(p, post, sizeof(post));
    ULONG_PTR jmpNext = (ULONG_PTR)(p + sizeof(post));
    *(int*)(p + sizeof(post) - 4) = (int)((ULONG_PTR)(site + 6) - jmpNext);
    p += sizeof(post);
    FlushInstructionCache(GetCurrentProcess(), cave, (SIZE_T)(p - cave));

    DWORD old = 0;
    if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old)) { LogW(L"[clamp] protect failed"); return false; }
    {
        DWORD myPid = GetCurrentProcessId(), myTid = GetCurrentThreadId();
        HANDLE snap = CreateToolhelp32Snapshot(0x4, 0);
        THREADENTRY32 te3{}; te3.dwSize = sizeof(te3);
        HANDLE held[512]; int nh = 0;
        if (snap != INVALID_HANDLE_VALUE) {
            if (Thread32First(snap, &te3)) do {
                if (te3.th32OwnerProcessID != myPid || te3.th32ThreadID == myTid) continue;
                HANDLE th = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te3.th32ThreadID);
                if (!th) continue;
                if (SuspendThread(th) != (DWORD)-1) { if (nh < 512) held[nh++] = th; else CloseHandle(th); }
                else CloseHandle(th);
            } while (Thread32Next(snap, &te3));
            CloseHandle(snap);
        }
        unsigned char patch[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
        *(int*)(patch + 1) = (int)((ULONG_PTR)cave - (ULONG_PTR)(site + 5));
        memcpy(site, patch, 6);
        FlushInstructionCache(GetCurrentProcess(), site, 6);
        for (int i = 0; i < nh; ++i) { ResumeThread(held[i]); CloseHandle(held[i]); }
        LogW(L"[clamp] site=%p cave=%p (suspended %d)", (void*)site, (void*)cave, nh);
    }
    VirtualProtect(site, 6, old, &old);
    return true;
}

// 4.6.2 起站点不再固定：扫描 .text 里所有 "mov r8,[rdi] ; mov rdx,rax"，
// 每一处都用"语义等价 + 回调"的方式挂上（原指令在 cave 里照原样执行），
// 由 ClampWidget 自己的 x==13 / w 300..400 / bottom 480..620 过滤挑出真正那个。
static void InstallClamp() {
    unsigned char* base = (unsigned char*)GetModuleHandleW(nullptr);
    unsigned char* textLo = nullptr; unsigned char* textHi = nullptr;
    __try {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
        IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if (memcmp(sec[i].Name, ".text", 5) == 0) {
                textLo = base + sec[i].VirtualAddress;
                textHi = textLo + sec[i].Misc.VirtualSize;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { textLo = nullptr; }
    if (!textLo) { LogW(L"[clamp] .text not found"); return; }
    static const unsigned char pat[6] = { 0x4C, 0x8B, 0x07, 0x48, 0x8B, 0xD0 };
    int hit = 0, done = 0;
    for (unsigned char* q = textLo; q + 6 <= textHi; ++q) {
        if (q[0] == pat[0] && q[1] == pat[1] && q[2] == pat[2] && q[3] == pat[3] && q[4] == pat[4] && q[5] == pat[5]) {
            ++hit;
            if (PatchClampAt(q)) ++done;
        }
    }
    LogW(L"[clamp] scanned .text: %d site(s) found, %d patched", hit, done);
}

// Fix y at the layout site WITHOUT touching r14 (r14 also sizes the selected list).
// 0x1EEA964: lea eax,[r14+r12] (4B) + 0x1EE0628: add eax,ebp (2B)  = 6 bytes
// patch  : call cave (5B) + 90 (1B); cave computes eax = r12 + 150 + ebp, then ret
// return address = 0x1EE0629 (the NOP) -> falls through to 0x1EE062A
static unsigned char* g_cave = nullptr;

// 在 0x1EEAA3E（单入口、循环后顺序执行处）钳住 edi = 已选区累计高度
// 原 6 字节: 85 FF (test edi,edi) | 7E 02 (jle +2) | 29 D7 (sub edi,edx)
// 钳位后 edi 最大 150，于是可选区 h = [rsp+0xa8] - edi - ebp 不再无限缩小
static void PatchAvailH() {
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    BYTE* site = base + 0x1EEAA3E;
    if (site[0]!=0x85 || site[1]!=0xFF || site[2]!=0x7E || site[3]!=0x02 ||
        site[4]!=0x2B || site[5]!=0xFA) {
        LogW(L"[availh] mismatch: %02X %02X %02X %02X %02X %02X",
             site[0],site[1],site[2],site[3],site[4],site[5]);
        return;
    }
    // cave 必须落在 site 的 ±2GB 内，否则 E9 rel32 跳到非法内存（之前两次崩溃的真因）
    BYTE* cv = nullptr;
    ULONG_PTR baseAddr = (ULONG_PTR)base;
    for (int i = 0; i < 64 && !cv; ++i) {
        ULONG_PTR hint = baseAddr + ((i & 1) ? (i * 0x100000) : (0 - (ULONG_PTR)(i * 0x100000)));
        cv = (BYTE*)VirtualAlloc((LPVOID)hint, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (cv) {
            long long d = (long long)((ULONG_PTR)cv - (ULONG_PTR)(site + 5));
            if (d > 0x7FFFFFF0LL || d < -0x7FFFFFF0LL) { VirtualFree(cv, 0, MEM_RELEASE); cv = nullptr; }
        }
    }
    if (!cv) { LogW(L"[availh] no cave in range"); return; }
    const int LIMIT = 150;
    BYTE* tgt = base + 0x1EEAA44;
    int n = 0;
    cv[n++]=0x81; cv[n++]=0xFF; *(int32_t*)(cv+n)=LIMIT; n+=4;   // cmp edi, 150
    cv[n++]=0x7E; cv[n++]=0x0A;                                  // jle +10 (跳过 mov+jmp)
    cv[n++]=0xBF; *(int32_t*)(cv+n)=LIMIT; n+=4;                 // mov edi, 150
    cv[n++]=0xE9; *(int32_t*)(cv+n)=(int32_t)(tgt-(cv+n+4)); n+=4; // jmp 0x1EEAA44
    cv[n++]=0x85; cv[n++]=0xFF;                                  // test edi, edi
    cv[n++]=0x7E; cv[n++]=0x02;                                  // jle +2
    cv[n++]=0x29; cv[n++]=0xD7;                                  // sub edi, edx
    cv[n++]=0xE9; *(int32_t*)(cv+n)=(int32_t)(tgt-(cv+n+4)); n+=4; // jmp 0x1EEAA44
    FlushInstructionCache(GetCurrentProcess(), cv, n);
    int32_t rel = (int32_t)(cv - (site + 5));
    DWORD old2 = 0;
    if (VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old2)) {
        site[0] = 0xE9; *(int32_t*)(site + 1) = rel; site[5] = 0x90;
        FlushInstructionCache(GetCurrentProcess(), site, 6);
        VirtualProtect(site, 6, old2, &old2);
        LogW(L"[availh] patched at 0x1EEAA3E: edi = min(edi,%d) (cave=%p len=%d)", LIMIT, cv, n);
    }
}
static void PatchY150() {
    unsigned char* site = (unsigned char*)((ULONG_PTR)GetModuleHandleW(nullptr) + 0x1EEA964);
    const unsigned char orig[6] = { 0x43, 0x8D, 0x04, 0x26, 0x03, 0xC5 };
    __try {
        bool match = true;
        for (int i = 0; i < 6; ++i) if (site[i] != orig[i]) match = false;
        if (!match) {
            LogW(L"[y150] bytes mismatch: %02X %02X %02X %02X %02X %02X",
                 site[0], site[1], site[2], site[3], site[4], site[5]);
            return;
        }
        if (!g_cave) {
            ULONG_PTR base = (ULONG_PTR)GetModuleHandleW(nullptr);
            for (int i = 0; i < 64 && !g_cave; ++i) {
                ULONG_PTR hint = base + ((i & 1) ? (i * 0x100000) : (0 - (ULONG_PTR)(i * 0x100000)));
                g_cave = (unsigned char*)VirtualAlloc((LPVOID)hint, 0x1000,
                                                      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (g_cave) {
                    long long d = (long long)((ULONG_PTR)g_cave - (ULONG_PTR)(site + 5));
                    if (d > 0x7FFFFFF0LL || d < -0x7FFFFFF0LL) { VirtualFree(g_cave, 0, MEM_RELEASE); g_cave = nullptr; }
                }
            }
        }
        if (!g_cave) { LogW(L"[y150] no cave"); return; }
        // lea eax, [r12+0x96] ; add eax, ebp ; ret
        // 默认：只算 y；record=1 时：先把 r14/r12/ebp 与 rect 记进全局再算 y（不改语义）
        unsigned char body[128]; int n = 0;
        if (g_recordRect) {
            ULONG_PTR a14=(ULONG_PTR)&g_pR14, a12=(ULONG_PTR)&g_pR12, aEbp=(ULONG_PTR)&g_pEbp;
            ULONG_PTR aH=(ULONG_PTR)&g_pH, aY=(ULONG_PTR)&g_pY, aW=(ULONG_PTR)&g_pW, aX=(ULONG_PTR)&g_pX;
            auto put32 = [&](int at, ULONG_PTR tgt) {
                *(int32_t*)(body + at) = (int32_t)(tgt - ((ULONG_PTR)g_cave + at + 4));
            };
            body[n++]=0x44; body[n++]=0x89; body[n++]=0x35; put32(n, a14); n+=4;   // mov [rip+d],r14d
            body[n++]=0x44; body[n++]=0x89; body[n++]=0x25; put32(n, a12); n+=4;   // mov [rip+d],r12d
            body[n++]=0x89; body[n++]=0x2D;               put32(n, aEbp); n+=4;   // mov [rip+d],ebp
            body[n++]=0x8B; body[n++]=0x44; body[n++]=0x24; body[n++]=0x2C;        // mov eax,[rsp+0x2C]
            body[n++]=0x89; body[n++]=0x05;               put32(n, aH); n+=4;     // mov [rip+d],eax  (h)
            body[n++]=0x8B; body[n++]=0x44; body[n++]=0x24; body[n++]=0x24;
            body[n++]=0x89; body[n++]=0x05;               put32(n, aY); n+=4;     // y 原值
            body[n++]=0x8B; body[n++]=0x44; body[n++]=0x24; body[n++]=0x28;
            body[n++]=0x89; body[n++]=0x05;               put32(n, aW); n+=4;     // w
            body[n++]=0x8B; body[n++]=0x44; body[n++]=0x24; body[n++]=0x20;
            body[n++]=0x89; body[n++]=0x05;               put32(n, aX); n+=4;     // x
        }
        // y = min(r14,150) + r12 + ebp ; h = 444 - min(r14,150)
        body[n++]=0x44; body[n++]=0x89; body[n++]=0xF0;
        body[n++]=0x3D; body[n++]=0x96; body[n++]=0x00; body[n++]=0x00; body[n++]=0x00;
        body[n++]=0x7E; body[n++]=0x05;
        body[n++]=0xB8; body[n++]=0x96; body[n++]=0x00; body[n++]=0x00; body[n++]=0x00;
        body[n++]=0x89; body[n++]=0xC1;
        body[n++]=0x44; body[n++]=0x01; body[n++]=0xE0;
        body[n++]=0x01; body[n++]=0xE8;
        body[n++]=0xBA; body[n++]=0xBC; body[n++]=0x01; body[n++]=0x00; body[n++]=0x00;
        body[n++]=0x29; body[n++]=0xCA;
        body[n++]=0x89; body[n++]=0x54; body[n++]=0x24; body[n++]=0x2C;
        body[n++]=0xC3;        memcpy(g_cave, body, n);
        int32_t rel = (int32_t)((ULONG_PTR)g_cave - ((ULONG_PTR)site + 5));
        DWORD old = 0;
        if (VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old)) {
            site[0] = 0xE8;
            *(int32_t*)(site + 1) = rel;
            site[5] = 0x90;
            FlushInstructionCache(GetCurrentProcess(), site, 6);
            VirtualProtect(site, 6, old, &old);
            LogW(L"[y150] patched: y = 150 + r12 + ebp (cave=%p rel=%d len=%d)", g_cave, rel, n);
        } else {
            LogW(L"[y150] VirtualProtect failed %lu", GetLastError());
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        LogW(L"[y150] exception while patching");
    }
}

// ---- read-only probe (default off): observe r14 / rdx / rsp at 0x1EEA979 ----

static void ProbeHook() {
    unsigned char* site = (unsigned char*)((ULONG_PTR)GetModuleHandleW(nullptr) + 0x1EEA979);
    const unsigned char orig[6] = { 0xFF, 0x90, 0xA0, 0x00, 0x00, 0x00 };
    __try {
        for (int i = 0; i < 6; ++i) if (site[i] != orig[i]) { LogW(L"[probe] byte mismatch"); return; }
        unsigned char* cave = nullptr;
        ULONG_PTR base = (ULONG_PTR)GetModuleHandleW(nullptr);
        for (int i = 0; i < 512 && !cave; ++i) {
            ULONG_PTR hint = (i & 1) ? (base + (ULONG_PTR)(64 + i) * 0x10000)
                                    : (base - (ULONG_PTR)(64 + i) * 0x10000);
            unsigned char* c = (unsigned char*)VirtualAlloc((LPVOID)hint, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (!c) continue;
            long long dd = (long long)((ULONG_PTR)c - ((ULONG_PTR)site + 5));
            if (dd > 0x7FFFFFF0LL || dd < -0x7FFFFFF0LL) { VirtualFree(c, 0, MEM_RELEASE); continue; }
            cave = c;
        }
        if (!cave) { LogW(L"[probe] no cave"); return; }
        ULONG_PTR p1 = (ULONG_PTR)&g_probeR14, p2 = (ULONG_PTR)&g_probeRdx, p3 = (ULONG_PTR)&g_probeRsp;
        unsigned char body[7 + 7 + 7 + 6 + 1 + 8]; int n = 0;
        // mov [rip+disp32], r14
        body[n++] = 0x4C; body[n++] = 0x89; body[n++] = 0x35;
        *(int32_t*)(body + n) = (int32_t)(p1 - ((ULONG_PTR)cave + n + 4)); n += 4;
        // mov [rip+disp32], rdx
        body[n++] = 0x48; body[n++] = 0x89; body[n++] = 0x15;
        *(int32_t*)(body + n) = (int32_t)(p2 - ((ULONG_PTR)cave + n + 4)); n += 4;
        // mov [rip+disp32], rsp
        body[n++] = 0x48; body[n++] = 0x89; body[n++] = 0x25;
        *(int32_t*)(body + n) = (int32_t)(p3 - ((ULONG_PTR)cave + n + 4)); n += 4;
        // call qword [rax+0xA0]
        body[n++] = 0xFF; body[n++] = 0x90; body[n++] = 0xA0; body[n++] = 0x00; body[n++] = 0x00; body[n++] = 0x00;
        // lock inc dword [rip+disp32] -> use inc qword of hits via simple add? keep simple: nop
        body[n++] = 0xC3;
        memcpy(cave, body, n);
        FlushInstructionCache(GetCurrentProcess(), cave, n);
        int32_t rel = (int32_t)((ULONG_PTR)cave - ((ULONG_PTR)site + 5));
        DWORD old = 0;
        if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old)) { LogW(L"[probe] vprotect fail"); return; }
        site[0] = 0xE8; *(int32_t*)(site + 1) = rel; site[5] = 0x90;
        FlushInstructionCache(GetCurrentProcess(), site, 6);
        VirtualProtect(site, 6, old, &old);
        LogW(L"[probe] hooked at 0x1EEA979 cave=%p", cave);
    } __except (EXCEPTION_EXECUTE_HANDLER) { LogW(L"[probe] exception"); }
}
static DWORD WINAPI Worker(LPVOID) {
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!wcsstr(exe, L"stellaris.exe")) return 0;
    EnsureDirs(g_self);
    InitializeCriticalSection(&g_cs); g_csInit = true;
    Sleep(800);
    LoadIni();
    LogW(L"==== civic-list-filter v44 (gui patch + rect clamp) ====");
    LogW(L"layout enabled=%d selected=%d entry=%d", g_enabled, g_selectedHeight, g_entryHeight);
    LogW(L"fix enabled=%d base=%d cap=%d bottom=%d w=%d", g_fixEnabled, g_fixBaseY, g_fixCap, g_fixBottom, g_fixW);
    HookImport("KERNEL32.dll", "CreateFileW", (void*)&HookCreateFileW, (void**)&g_realCreateFileW);
    { wchar_t pf[MAX_PATH]; swprintf_s(pf, L"%s\\probe.flag", g_workDir);
      if (GetFileAttributesW(pf) != INVALID_FILE_ATTRIBUTES) ProbeHook(); }
    // PatchNoAccum();
    PatchY150();
    PatchAvailH();
    CreateThread(nullptr, 0, ArmOnce, nullptr, 0, nullptr);
    PatchUnshrink();
    // PatchStore();  // 共用写入点，固定值会改坏整个 UI
    if (g_clampMode >= 2) InstallClamp();
    if (g_clampMode == 3) { ArmExecBP((void*)((ULONG_PTR)GetModuleHandleW(nullptr) + 0x1DFBE6B)); }
    // ⛔ 2026-12-02 关停：VEH + RectFixer 会给全部线程装硬件断点（实测 61 线程），严重拖慢甚至卡死游戏
    // AddVectoredExceptionHandler(1, VehHandler);
    // LogW(L"[watch] vectored handler installed");
    // HANDLE t = CreateThread(nullptr, 0, RectHeightFixer, nullptr, 0, nullptr);   // 改的是布局副本，无效
    // HANDLE t = CreateThread(nullptr, 0, RectFixer, nullptr, 0, nullptr);
    LogW(L"ready");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
