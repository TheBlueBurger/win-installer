// stub.cpp - installer runtime. SetupBuilder injects CONFIG, PAYLOAD, LICENSE,
// INFO, icon, manifest and version resources into a copy of this executable.
//
// The installer unpacks files, optionally creates .lnk shortcuts and an
// uninstall.exe + uninstall.dat in the application folder, runs the
// configured programs and (unless CreateUninstallRegKey=no) registers the
// app in Settings > Apps via the standard Uninstall registry key. That key is
// the only registry write.
//
// Without a PAYLOAD resource the same executable acts as the uninstaller.
#include "common.h"
#include <commctrl.h>
#include <richedit.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <shldisp.h>
#include <compressapi.h>
#include <shlwapi.h>
#include <wrl/client.h>
#ifndef SB_NO_WEBUI  // stub_lite.cpp builds this file without the web UI (no WebView2 code)
#include <wrl.h>
#include <WebView2.h>
#include <dwmapi.h>
#endif
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <set>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "cabinet.lib")
#pragma comment(lib, "msimg32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "shlwapi.lib")
#ifndef SB_NO_WEBUI
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "WebView2LoaderStatic.lib")
#endif

using namespace sp;
using Microsoft::WRL::ComPtr;

static const int kClientW = 500;
static const int kClientH = 390;
static const int kHeaderH = 58;
static const int kSideW = 164;

enum Page { PG_WELCOME, PG_LICENSE, PG_INFO, PG_DIR, PG_TASKS, PG_READY, PG_INSTALL, PG_FINISH };

enum {
    IDC_BACK = 100, IDC_BROWSE, IDC_DIR, IDC_PROGRESS, IDC_STATUS, IDC_FILE,
    IDC_LICENSE, IDC_ACCEPT, IDC_DECLINE, IDC_INFO, IDC_MEMO,
    IDC_TASK0 = 200, IDC_RUN0 = 300
};

enum { WM_APP_PROGRESS = WM_APP + 1, WM_APP_STATUS, WM_APP_FILE, WM_APP_NORETURN, WM_APP_DONE };
enum { RESULT_OK = 0, RESULT_CANCELLED = 1, RESULT_FAILED = 2 };

static Config cfg;

struct InstallState {
    std::wstring dir;
    std::vector<bool> shortcutSelected;
    std::vector<std::wstring> createdFiles, createdDirs;  // for rollback
    std::vector<std::wstring> installedFiles;              // for uninstall.dat
    std::set<std::wstring> uninstallDirs;                  // for uninstall.dat
    std::vector<std::wstring> warnings;
    std::wstring error;
};

static struct {
    HINSTANCE inst;
    HWND wnd, back, next, cancel, dir, browse, status, file, progress, license, accept, decline, info, memo;
    std::vector<HWND> taskChecks;  std::vector<size_t> taskShortcut;
    std::vector<HWND> runChecks;   std::vector<size_t> runEntry;
    HFONT font, bold, title;
    HICON iconBig, iconSmall, iconPanel;
    HBRUSH white;
    COLORREF wizColor = RGB(0, 90, 180);
    UINT dpi = 96;
    std::vector<int> pages;
    int pageIdx = 0;
    bool installing = false, success = false, marquee = false;
    bool silent = false, noRun = false, elevated = false, admin = false;
    std::wstring installDir, appName, appVersion, exePath, exeDir;
    ULONGLONG requiredBytes = 0;
} g;

static InstallState g_st;
static std::atomic<bool> g_cancel{false};
static std::atomic<bool> g_noReturn{false};
static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_logCs;

static int S(int v) { return MulDiv(v, (int)g.dpi, 96); }
static int CurPage() { return g.pages[g.pageIdx]; }

// ===========================================================================
// General helpers
// ===========================================================================
static std::wstring ErrText(DWORD e) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&buf, 0, nullptr);
    std::wstring s = buf ? buf : L"Unknown error.";
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ')) s.pop_back();
    return s + L" (" + std::to_wstring(e) + L")";
}

static void Log(const std::wstring& msg) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t ts[40];
    swprintf_s(ts, L"%04u-%02u-%02u %02u:%02u:%02u.%03u   ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               t.wSecond, t.wMilliseconds);
    std::string line = WideToUtf8(ts + msg + L"\r\n");
    EnterCriticalSection(&g_logCs);
    DWORD w;
    WriteFile(g_log, line.data(), (DWORD)line.size(), &w, nullptr);
    LeaveCriticalSection(&g_logCs);
}

static bool IsDir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static bool DirHasEntries(const std::wstring& p) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((p + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool any = false;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) { any = true; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return any;
}

static std::wstring ParentDir(const std::wstring& p) {
    size_t s = p.find_last_of(L'\\');
    return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}

// Creates every missing directory along `path`, recording the ones it made.
static bool EnsureDir(const std::wstring& path, std::vector<std::wstring>* created, DWORD& err) {
    if (IsDir(path)) return true;
    err = 0;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != L'\\') continue;
        std::wstring sub = path.substr(0, i);
        if (sub.back() == L':' || sub.back() == L'\\' || IsDir(sub)) continue;
        if (CreateDirectoryW(sub.c_str(), nullptr)) {
            if (created) created->push_back(sub);
        } else {
            err = GetLastError();
        }
    }
    if (IsDir(path)) return true;
    if (!err) err = ERROR_PATH_NOT_FOUND;
    return false;
}

static std::wstring FormatSize(ULONGLONG bytes) {
    wchar_t buf[64];
    if (bytes >= (1ull << 30)) swprintf_s(buf, L"%.1f GB", bytes / 1073741824.0);
    else if (bytes >= (1ull << 20)) swprintf_s(buf, L"%.1f MB", bytes / 1048576.0);
    else swprintf_s(buf, L"%.0f KB", bytes < 1024 ? 1.0 : bytes / 1024.0);
    return buf;
}

static std::wstring GetText(HWND h) {
    std::wstring s(GetWindowTextLengthW(h), L'\0');
    GetWindowTextW(h, s.data(), (int)s.size() + 1);
    return s;
}

static std::wstring StripAmp(std::wstring s) {
    std::wstring out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'&') { if (i + 1 < s.size() && s[i + 1] == L'&') out += s[++i]; continue; }
        out += s[i];
    }
    return out;
}

static bool GetRes(const wchar_t* name, const BYTE*& data, DWORD& size) {
    HRSRC r = FindResourceW(nullptr, name, RT_RCDATA);
    if (!r) return false;
    HGLOBAL m = LoadResource(nullptr, r);
    data = m ? (const BYTE*)LockResource(m) : nullptr;
    size = SizeofResource(nullptr, r);
    return data && size;
}

static bool IsProcessElevated() {
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e = {};
    DWORD n = 0;
    bool r = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(t);
    return r;
}

static std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p))) r = p;
    CoTaskMemFree(p);
    return r;
}

static std::wstring ConstantValue(const std::wstring& name) {
    std::wstring n = Lower(name);
    wchar_t buf[MAX_PATH];
    if (n == L"app") return g.installDir;
    if (n == L"src") return g.exeDir;
    if (n == L"tmp") { DWORD l = GetTempPathW(MAX_PATH, buf); std::wstring t(buf, l); if (!t.empty() && t.back() == L'\\') t.pop_back(); return t; }
    if (n == L"win") { GetWindowsDirectoryW(buf, MAX_PATH); return buf; }
    if (n == L"sys") { GetSystemDirectoryW(buf, MAX_PATH); return buf; }
    if (n == L"pf") return KnownFolder(FOLDERID_ProgramFiles);
    if (n == L"pf32") return KnownFolder(FOLDERID_ProgramFilesX86);
    if (n == L"userpf") return KnownFolder(FOLDERID_UserProgramFiles);
    if (n == L"localappdata") return KnownFolder(FOLDERID_LocalAppData);
    if (n == L"appdata") return KnownFolder(FOLDERID_RoamingAppData);
    if (n == L"commonappdata") return KnownFolder(FOLDERID_ProgramData);
    if (n == L"desktop") return KnownFolder(FOLDERID_Desktop);
    if (n == L"commondesktop") return KnownFolder(FOLDERID_PublicDesktop);
    if (n == L"programs") return KnownFolder(FOLDERID_Programs);
    if (n == L"commonprograms") return KnownFolder(FOLDERID_CommonPrograms);
    if (n == L"startup") return KnownFolder(FOLDERID_Startup);
    if (n == L"commonstartup") return KnownFolder(FOLDERID_CommonStartup);
    if (n == L"userdocs") return KnownFolder(FOLDERID_Documents);
    return L"{" + name + L"}";
}

// Expands {app}, {pf}, ... ; "{{" yields a literal "{".
static std::wstring ExpandConstants(const std::wstring& s) {
    std::wstring out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != L'{') { out += s[i]; continue; }
        if (i + 1 < s.size() && s[i + 1] == L'{') { out += L'{'; ++i; continue; }
        size_t close = s.find(L'}', i);
        if (close == std::wstring::npos) { out += s.substr(i); break; }
        out += ConstantValue(s.substr(i + 1, close - i - 1));
        i = close;
    }
    return out;
}

static std::wstring ShortcutFolder(const std::wstring& location) {
    bool common = g.admin && g.elevated;
    if (IEquals(location, L"desktop")) return KnownFolder(common ? FOLDERID_PublicDesktop : FOLDERID_Desktop);
    if (IEquals(location, L"startmenu")) return KnownFolder(common ? FOLDERID_CommonPrograms : FOLDERID_Programs);
    if (IEquals(location, L"startup")) return KnownFolder(common ? FOLDERID_CommonStartup : FOLDERID_Startup);
    return {};
}

static std::wstring ShortcutTaskText(const ShortcutEntry& s) {
    if (!s.desc.empty()) return s.desc;
    if (IEquals(s.location, L"desktop")) return L"Create a &desktop shortcut";
    if (IEquals(s.location, L"startup")) return L"Start " + g.appName + L" automatically when I sign in";
    return L"Create a &Start Menu shortcut";
}

static std::wstring RunCheckText(const RunEntry& r) {
    if (!r.desc.empty()) return r.desc;
    std::wstring f = ExpandConstants(r.file);
    size_t s = f.find_last_of(L'\\');
    return L"Run " + (s == std::wstring::npos ? f : f.substr(s + 1));
}

// ===========================================================================
// Launching programs
// ===========================================================================

// Runs a program un-elevated by asking the desktop Explorer process to start it.
static bool ShellExecuteAsUser(const std::wstring& file, const std::wstring& params, const std::wstring& dir, int show) {
    ComPtr<IShellWindows> windows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows)))) return false;
    VARIANT empty;
    VariantInit(&empty);
    long hwnd = 0;
    ComPtr<IDispatch> disp;
    if (windows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp) != S_OK || !disp) return false;
    ComPtr<IServiceProvider> sp;
    ComPtr<IShellBrowser> browser;
    ComPtr<IShellView> view;
    ComPtr<IDispatch> background, appDisp;
    ComPtr<IShellFolderViewDual> folderView;
    ComPtr<IShellDispatch2> shell;
    if (FAILED(disp.As(&sp)) ||
        FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
        FAILED(browser->QueryActiveShellView(&view)) ||
        FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background))) ||
        FAILED(background.As(&folderView)) ||
        FAILED(folderView->get_Application(&appDisp)) ||
        FAILED(appDisp.As(&shell)))
        return false;
    VARIANT vArgs, vDir, vOp, vShow;
    VariantInit(&vArgs); VariantInit(&vDir); VariantInit(&vOp); VariantInit(&vShow);
    vArgs.vt = VT_BSTR; vArgs.bstrVal = SysAllocString(params.c_str());
    vDir.vt = VT_BSTR;  vDir.bstrVal = SysAllocString(dir.c_str());
    vShow.vt = VT_I4;   vShow.lVal = show;
    BSTR bFile = SysAllocString(file.c_str());
    HRESULT hr = shell->ShellExecute(bFile, vArgs, vDir, vOp, vShow);
    SysFreeString(bFile);
    VariantClear(&vArgs);
    VariantClear(&vDir);
    return SUCCEEDED(hr);
}

static bool Execute(const RunEntry& e, bool wait, bool asOriginalUser, std::wstring& err) {
    std::wstring file = ExpandConstants(e.file), params = ExpandConstants(e.params), dir = ExpandConstants(e.workDir);
    if (dir.empty()) dir = file.find(L'\\') != std::wstring::npos ? ParentDir(file) : g.installDir;
    int show = HasFlag(e.flags, L"hidewindow") ? SW_HIDE : SW_SHOWNORMAL;
    Log(L"Executing: \"" + file + L"\" " + params);

    if (asOriginalUser && g.elevated && !wait) {
        if (ShellExecuteAsUser(file, params, dir, show)) return true;
        Log(L"Could not start as the original user; starting with current privileges.");
    }
    SHELLEXECUTEINFOW sei = {sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    sei.lpFile = file.c_str();
    sei.lpParameters = params.empty() ? nullptr : params.c_str();
    sei.lpDirectory = dir.c_str();
    sei.nShow = show;
    if (!ShellExecuteExW(&sei)) {
        DWORD le = GetLastError();
        err = L"Unable to execute file:\n" + file + L"\n\n" + ErrText(le);
        Log(L"Execution failed: " + ErrText(le));
        return false;
    }
    if (sei.hProcess) {
        if (wait) {
            WaitForSingleObject(sei.hProcess, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(sei.hProcess, &code);
            Log(L"Process exit code: " + std::to_wstring(code));
        }
        CloseHandle(sei.hProcess);
    }
    return true;
}

// ===========================================================================
// Worker -> UI notifications (no-ops in silent mode)
// ===========================================================================
static void NotifyText(UINT msg, const std::wstring& s) {
    if (g.wnd) PostMessageW(g.wnd, msg, 0, (LPARAM) new std::wstring(s));
}
static void NotifyProgress(int permille) {
    if (g.wnd) PostMessageW(g.wnd, WM_APP_PROGRESS, (WPARAM)(INT_PTR)permille, 0);
}

// ===========================================================================
// Tar extraction (streaming; ustar + pax 'x' + GNU 'L')
// ===========================================================================
static ULONGLONG TarNumber(const char* p, size_t n) {
    if ((unsigned char)p[0] & 0x80) {
        ULONGLONG v = (unsigned char)p[0] & 0x7f;
        for (size_t i = 1; i < n; ++i) v = (v << 8) | (unsigned char)p[i];
        return v;
    }
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == '\0')) ++i;
    ULONGLONG v = 0;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; ++i) v = v * 8 + (p[i] - '0');
    return v;
}

static std::string TarString(const char* p, size_t n) { return std::string(p, strnlen(p, n)); }

static std::string PaxValue(const std::string& d, const char* wantKey, bool& found) {
    found = false;
    std::string result;
    size_t pos = 0;
    while (pos < d.size()) {
        size_t len = 0, p = pos;
        while (p < d.size() && d[p] >= '0' && d[p] <= '9') len = len * 10 + (d[p++] - '0');
        if (p >= d.size() || d[p] != ' ' || len == 0 || pos + len > d.size()) break;
        std::string rec = d.substr(p + 1, pos + len - p - 1);
        if (!rec.empty() && rec.back() == '\n') rec.pop_back();
        size_t eq = rec.find('=');
        if (eq != std::string::npos && rec.compare(0, eq, wantKey) == 0) { result = rec.substr(eq + 1); found = true; }
        pos += len;
    }
    return result;
}

// Converts an archive path into a safe relative Windows path.
static bool SafeRelativePath(const std::string& name, std::wstring& out) {
    std::wstring w = DecodeText((const BYTE*)name.data(), name.size());
    out.clear();
    for (auto& part : Split(w, L'/')) {
        for (auto& sub : Split(part, L'\\')) {
            if (sub.empty() || sub == L".") continue;
            if (sub == L".." || sub.find(L':') != std::wstring::npos) return false;
            if (!out.empty()) out += L'\\';
            out += sub;
        }
    }
    return true;
}

static void AddUninstallDirs(InstallState& st, std::wstring dir) {
    while (dir.size() >= st.dir.size() && IStartsWith(dir, st.dir)) {
        st.uninstallDirs.insert(dir);
        if (dir.size() == st.dir.size()) break;
        dir = ParentDir(dir);
    }
}

static HANDLE OpenForWrite(const std::wstring& path, std::wstring& err) {
    for (;;) {
        DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD e = GetLastError();
        bool inUse = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_USER_MAPPED_FILE ||
                     (e == ERROR_ACCESS_DENIED && attrs != INVALID_FILE_ATTRIBUTES);
        if (inUse && !g.silent) {
            std::wstring msg = L"An error occurred while trying to replace the existing file:\n" + path + L"\n\n" +
                               ErrText(e) + L"\n\nClose any programs that are using this file, then click Retry. "
                               L"Click Cancel to abort the installation.";
            if (MessageBoxW(g.wnd, msg.c_str(), L"Setup", MB_RETRYCANCEL | MB_ICONERROR) == IDRETRY) continue;
        }
        err = L"An error occurred while trying to create the file:\n" + path + L"\n\n" + ErrText(e);
        return INVALID_HANDLE_VALUE;
    }
}

class Extractor {
public:
    explicit Extractor(InstallState& st) : st_(st) {}
    ~Extractor() { if (out_ != INVALID_HANDLE_VALUE) CloseHandle(out_); }
    bool Finished() const { return state_ == END; }

    bool Feed(const BYTE* p, size_t n) {
        while (n) {
            switch (state_) {
            case END:
                return true;
            case HEADER: {
                size_t take = std::min(n, 512 - hdrFill_);
                memcpy(hdr_ + hdrFill_, p, take);
                hdrFill_ += take; p += take; n -= take;
                if (hdrFill_ == 512) {
                    hdrFill_ = 0;
                    if (!OnHeader()) return false;
                }
                break;
            }
            case DATA:
            case SKIP:
            case META: {
                size_t take = (size_t)std::min<ULONGLONG>(n, remaining_);
                if (state_ == DATA) {
                    DWORD put = 0;
                    if (!WriteFile(out_, p, (DWORD)take, &put, nullptr) || put != take) {
                        st_.error = L"An error occurred while writing the file:\n" + curPath_ + L"\n\n" + ErrText(GetLastError());
                        return false;
                    }
                } else if (state_ == META) {
                    meta_.append((const char*)p, take);
                }
                p += take; n -= take; remaining_ -= take;
                if (remaining_ == 0 && !FinishEntry()) return false;
                break;
            }
            case PAD: {
                size_t take = (size_t)std::min<ULONGLONG>(n, pad_);
                p += take; n -= take; pad_ -= take;
                if (pad_ == 0) state_ = HEADER;
                break;
            }
            }
        }
        return true;
    }

private:
    enum State { HEADER, DATA, SKIP, META, PAD, END };

    bool Corrupt() { st_.error = L"The setup files are corrupted. Please obtain a new copy of the program."; return false; }

    bool OnHeader() {
        const char* h = (const char*)hdr_;
        bool zero = true;
        for (int i = 0; i < 512 && zero; ++i) zero = h[i] == 0;
        if (zero) { state_ = END; return true; }

        unsigned sumU = 0; int sumS = 0;
        for (int i = 0; i < 512; ++i) {
            bool chk = i >= 148 && i < 156;
            sumU += chk ? ' ' : (unsigned char)h[i];
            sumS += chk ? ' ' : (signed char)h[i];
        }
        ULONGLONG want = TarNumber(h + 148, 8);
        if (want != sumU && want != (ULONGLONG)(unsigned)sumS) return Corrupt();

        ULONGLONG size = havePaxSize_ ? paxSize_ : TarNumber(h + 124, 12);
        char type = h[156];
        remaining_ = size;
        pad_ = (512 - size % 512) % 512;

        if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
            if (size > (16u << 20)) return Corrupt();
            state_ = META;
            metaType_ = type;
            meta_.clear();
        } else {
            std::string name;
            if (!paxPath_.empty()) name = paxPath_;
            else if (!longName_.empty()) name = longName_;
            else {
                name = TarString(h, 100);
                if (memcmp(h + 257, "ustar", 5) == 0) {
                    std::string prefix = TarString(h + 345, 155);
                    if (!prefix.empty()) name = prefix + "/" + name;
                }
            }
            paxPath_.clear(); longName_.clear(); havePaxSize_ = false;

            std::wstring rel;
            if (!SafeRelativePath(name, rel)) {
                st_.error = L"The setup files contain an unsafe path and were rejected.";
                return false;
            }
            state_ = SKIP;
            if (type == '5' && !rel.empty()) {
                std::wstring full = st_.dir + L"\\" + rel;
                DWORD e;
                if (!EnsureDir(full, &st_.createdDirs, e)) {
                    st_.error = L"Unable to create the folder:\n" + full + L"\n\n" + ErrText(e);
                    return false;
                }
                AddUninstallDirs(st_, full);
            } else if ((type == '0' || type == '\0' || type == '7') && !rel.empty()) {
                if (!BeginFile(st_.dir + L"\\" + rel, TarNumber(h + 136, 12))) return false;
                state_ = DATA;
            }
        }
        if (remaining_ == 0) return FinishEntry();
        return true;
    }

    bool BeginFile(const std::wstring& full, ULONGLONG mtime) {
        std::wstring parent = ParentDir(full);
        DWORD e;
        if (!EnsureDir(parent, &st_.createdDirs, e)) {
            st_.error = L"Unable to create the folder:\n" + parent + L"\n\n" + ErrText(e);
            return false;
        }
        AddUninstallDirs(st_, parent);
        NotifyText(WM_APP_FILE, full);
        bool existed = Exists(full);
        out_ = OpenForWrite(full, st_.error);
        if (out_ == INVALID_HANDLE_VALUE) return false;
        if (!existed) st_.createdFiles.push_back(full);
        st_.installedFiles.push_back(full);
        curPath_ = full;
        curMtime_ = mtime;
        Log(L"File: " + full);
        return true;
    }

    bool FinishEntry() {
        if (state_ == DATA) {
            if (curMtime_) {
                ULONGLONG t = (curMtime_ + 11644473600ull) * 10000000ull;
                FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
                SetFileTime(out_, nullptr, nullptr, &ft);
            }
            CloseHandle(out_);
            out_ = INVALID_HANDLE_VALUE;
        } else if (state_ == META) {
            bool found;
            if (metaType_ == 'L') longName_ = TarString(meta_.data(), meta_.size());
            else if (metaType_ == 'x') {
                paxPath_ = PaxValue(meta_, "path", found);
                std::string sz = PaxValue(meta_, "size", found);
                havePaxSize_ = found;
                paxSize_ = found ? _strtoui64(sz.c_str(), nullptr, 10) : 0;
            }
        }
        state_ = pad_ ? PAD : HEADER;
        return true;
    }

    InstallState& st_;
    State state_ = HEADER;
    BYTE hdr_[512];
    size_t hdrFill_ = 0;
    ULONGLONG remaining_ = 0, pad_ = 0;
    std::string meta_, longName_, paxPath_;
    char metaType_ = 0;
    ULONGLONG paxSize_ = 0;
    bool havePaxSize_ = false;
    HANDLE out_ = INVALID_HANDLE_VALUE;
    std::wstring curPath_;
    ULONGLONG curMtime_ = 0;
};

static const wchar_t kCorrupt[] =
    L"The setup files are corrupted or incomplete. If you downloaded this installer, "
    L"please download it again.";

static bool ReadAt(HANDLE f, ULONGLONG offset, void* buf, size_t n) {
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(f, li, nullptr, FILE_BEGIN)) return false;
    BYTE* p = (BYTE*)buf;
    while (n) {
        DWORD chunk = (DWORD)std::min<size_t>(n, 1u << 30), got = 0;
        if (!ReadFile(f, p, chunk, &got, nullptr) || !got) return false;
        p += got;
        n -= got;
    }
    return true;
}

// Locates the payload appended to this executable. If the file has been
// Authenticode-signed, the certificate table follows the payload footer.
struct PayloadInfo {
    HANDLE file = INVALID_HANDLE_VALUE;
    PayloadFooter footer = {};
    std::vector<ChunkInfo> chunks;
    std::vector<std::wstring> slices;  // external data files, when the payload is sliced
    HANDLE slice = INVALID_HANDLE_VALUE;
    size_t sliceIndex = (size_t)-1;
    std::wstring error;                // why OpenPayload failed
    ~PayloadInfo() {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (slice != INVALID_HANDLE_VALUE) CloseHandle(slice);
    }
};

// Reads payload data at a logical offset (inside the .exe or across slice files).
static bool ReadData(PayloadInfo& pi, ULONGLONG off, BYTE* p, size_t n) {
    const PayloadFooter& f = pi.footer;
    if (!f.sliceCount) return ReadAt(pi.file, f.dataOffset + off, p, n);
    while (n) {
        size_t idx = (size_t)(off / f.sliceSize);
        ULONGLONG inner = off % f.sliceSize;
        if (idx >= pi.slices.size()) return false;
        if (idx != pi.sliceIndex) {
            if (pi.slice != INVALID_HANDLE_VALUE) CloseHandle(pi.slice);
            pi.slice = CreateFileW(pi.slices[idx].c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            pi.sliceIndex = idx;
            if (pi.slice == INVALID_HANDLE_VALUE) return false;
        }
        size_t take = (size_t)std::min<ULONGLONG>(n, f.sliceSize - inner);
        if (!ReadAt(pi.slice, inner, p, take)) return false;
        p += take;
        n -= take;
        off += take;
    }
    return true;
}

// Finds "<base>-1.bin", "<base>-2.bin", ... next to the installer. The base
// name recorded at build time is tried first, then the .exe's current name
// (in case it was renamed, e.g. "Setup (1).exe" by a browser).
static bool FindSlices(PayloadInfo& pi, ULONGLONG dataSize) {
    const PayloadFooter& f = pi.footer;
    std::wstring exeName = g.exePath.substr(g.exeDir.size() + 1);
    size_t dot = exeName.find_last_of(L'.');
    std::vector<std::wstring> bases = {cfg.Get(L"SliceBaseName"), dot == std::wstring::npos ? exeName : exeName.substr(0, dot)};
    std::wstring firstMissing;
    for (auto& base : bases) {
        if (base.empty()) continue;
        std::vector<std::wstring> found;
        for (uint32_t i = 0; i < f.sliceCount; ++i) {
            std::wstring path = g.exeDir + L"\\" + base + L"-" + std::to_wstring(i + 1) + L".bin";
            ULONGLONG expect = std::min<ULONGLONG>(f.sliceSize, dataSize - (ULONGLONG)i * f.sliceSize);
            WIN32_FILE_ATTRIBUTE_DATA ad;
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &ad) ||
                (((ULONGLONG)ad.nFileSizeHigh << 32) | ad.nFileSizeLow) != expect) {
                if (firstMissing.empty()) firstMissing = path;
                break;
            }
            found.push_back(path);
        }
        if (found.size() == f.sliceCount) { pi.slices = found; return true; }
    }
    pi.error = L"The setup data file\n\n" + firstMissing + L"\n\nis missing or incomplete. This installer consists of " +
               std::to_wstring(f.sliceCount + 1) + L" files that must all be in the same folder.";
    return false;
}

static bool OpenPayload(PayloadInfo& pi) {
    pi.error = kCorrupt;
    pi.file = CreateFileW(g.exePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (pi.file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(pi.file, &size)) return false;
    ULONGLONG end = (ULONGLONG)size.QuadPart;

    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS nt;
    if (ReadAt(pi.file, 0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        ReadAt(pi.file, (ULONGLONG)dos.e_lfanew, &nt, sizeof(nt)) && nt.Signature == IMAGE_NT_SIGNATURE) {
        const IMAGE_DATA_DIRECTORY& sec = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY];
        if (sec.VirtualAddress && sec.Size && sec.VirtualAddress <= end) end = sec.VirtualAddress;  // file offset
    }
    PayloadFooter& f = pi.footer;
    if (end < sizeof(f) || !ReadAt(pi.file, end - sizeof(f), &f, sizeof(f))) return false;
    if (memcmp(f.magic, kFooterMagic, sizeof(f.magic)) != 0) return false;
    ULONGLONG tableEnd = f.tableOffset + (ULONGLONG)f.chunkCount * sizeof(ChunkInfo);
    if (f.dataOffset > f.tableOffset || tableEnd > end - sizeof(f) || f.chunkCount > (1u << 24)) return false;
    pi.chunks.resize(f.chunkCount);
    if (f.chunkCount && !ReadAt(pi.file, f.tableOffset, pi.chunks.data(), f.chunkCount * sizeof(ChunkInfo))) return false;
    ULONGLONG data = 0, raw = 0;
    for (auto& c : pi.chunks) {
        if (c.rawSize > kChunkSize || c.compSize > kChunkSize) return false;
        data += c.compSize;
        raw += c.rawSize;
    }
    if (raw != f.rawSize) return false;
    if (!f.sliceCount) return f.dataOffset + data == f.tableOffset;
    if (!f.sliceSize || f.dataOffset != 0 || (data + f.sliceSize - 1) / f.sliceSize != f.sliceCount) return false;
    return FindSlices(pi, data);
}

static int ExtractPayload(InstallState& st) {
    PayloadInfo pi;
    if (!OpenPayload(pi)) { st.error = pi.error; return RESULT_FAILED; }
    const PayloadFooter& f = pi.footer;
    DECOMPRESSOR_HANDLE dh = nullptr;
    if (f.algorithm && !CreateDecompressor(f.algorithm, nullptr, &dh)) {
        st.error = L"Unable to initialise decompression.\n\n" + ErrText(GetLastError());
        return RESULT_FAILED;
    }
    NotifyText(WM_APP_STATUS, L"Extracting files...");
    NotifyProgress(0);

    Extractor x(st);
    std::vector<BYTE> comp, buf;
    ULONGLONG offset = 0, fed = 0;
    int lastPm = -1, result = RESULT_OK;
    for (uint32_t i = 0; i < f.chunkCount && result == RESULT_OK; ++i) {
        const ChunkInfo& c = pi.chunks[i];
        comp.resize(c.compSize);
        if (!ReadData(pi, offset, comp.data(), comp.size()) || Crc32(comp.data(), comp.size()) != c.crc32) {
            st.error = kCorrupt;
            result = RESULT_FAILED;
            break;
        }
        offset += c.compSize;
        const BYTE* raw = comp.data();
        if (!c.stored) {
            buf.resize(c.rawSize);
            SIZE_T got = 0;
            if (!dh || !Decompress(dh, comp.data(), comp.size(), buf.data(), buf.size(), &got) || got != c.rawSize) {
                st.error = kCorrupt;
                result = RESULT_FAILED;
                break;
            }
            raw = buf.data();
        }
        for (size_t off = 0; off < c.rawSize; off += 1u << 20) {
            if (g_cancel) { result = RESULT_CANCELLED; break; }
            size_t take = std::min<size_t>(c.rawSize - off, 1u << 20);
            if (!x.Feed(raw + off, take)) { result = RESULT_FAILED; break; }
            fed += take;
            int pm = f.rawSize ? (int)(fed * 1000 / f.rawSize) : 1000;
            if (pm != lastPm) { lastPm = pm; NotifyProgress(pm); }
        }
    }
    if (dh) CloseDecompressor(dh);
    if (result == RESULT_OK && !x.Finished()) {
        st.error = kCorrupt;
        result = RESULT_FAILED;
    }
    return result;
}

// ===========================================================================
// Shortcuts and uninstaller
// ===========================================================================
static HRESULT CreateLink(const std::wstring& lnk, const ShortcutEntry& s) {
    ComPtr<IShellLinkW> link;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (FAILED(hr)) return hr;
    std::wstring target = ExpandConstants(s.target);
    std::wstring dir = s.workDir.empty() ? ParentDir(target) : ExpandConstants(s.workDir);
    link->SetPath(target.c_str());
    if (!s.params.empty()) link->SetArguments(ExpandConstants(s.params).c_str());
    link->SetWorkingDirectory(dir.c_str());
    if (!s.icon.empty()) link->SetIconLocation(ExpandConstants(s.icon).c_str(), 0);
    ComPtr<IPersistFile> pf;
    if (FAILED(hr = link.As(&pf))) return hr;
    return pf->Save(lnk.c_str(), TRUE);
}

// ---- "Apps & features" registration ----------------------------------------
// Per-user installs register under HKCU, all-users (elevated) installs under HKLM.
static bool RegisterInAppsList() {
    return cfg.GetBool(L"Uninstaller", true) && cfg.GetBool(L"CreateUninstallRegKey", true);
}
static HKEY UninstallRoot() { return g.admin && g.elevated ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER; }
static std::wstring UninstallSubkey() {
    return L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + cfg.Get(L"AppId", g.appName);
}
static std::wstring UninstallKeyName() {  // as recorded in uninstall.dat
    return std::wstring(UninstallRoot() == HKEY_LOCAL_MACHINE ? L"HKLM\\" : L"HKCU\\") + UninstallSubkey();
}

static std::wstring ReadRegString(HKEY root, const std::wstring& sub, const wchar_t* name) {
    wchar_t buf[2048];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, sub.c_str(), name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf, &size) != ERROR_SUCCESS)
        return L"";
    return buf;
}

static bool WriteAppsListEntry(const InstallState& st, std::wstring& err) {
    HKEY k;
    LSTATUS s = RegCreateKeyExW(UninstallRoot(), UninstallSubkey().c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY,
                                nullptr, &k, nullptr);
    if (s != ERROR_SUCCESS) {
        err = L"Unable to register " + g.appName + L" in the Windows Apps list:\n" + ErrText((DWORD)s);
        return false;
    }
    auto sz = [&](const wchar_t* name, const std::wstring& v) {
        if (v.empty()) { RegDeleteValueW(k, name); return; }
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    };
    auto dw = [&](const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v)); };

    std::wstring uninst = st.dir + L"\\uninstall.exe";
    // Use the first installed program a shortcut points to as the list icon; fall back to the uninstaller.
    std::wstring icon = uninst;
    for (auto& sc : cfg.shortcuts) {
        std::wstring t = ExpandConstants(sc.target);
        if (t.size() > 4 && IEquals(t.substr(t.size() - 4), L".exe") && IStartsWith(t, st.dir + L"\\") && Exists(t)) { icon = t; break; }
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t date[16];
    swprintf_s(date, L"%04u%02u%02u", now.wYear, now.wMonth, now.wDay);

    sz(L"DisplayName", g.appName);
    sz(L"DisplayVersion", g.appVersion);
    sz(L"Publisher", cfg.Get(L"AppPublisher"));
    sz(L"URLInfoAbout", cfg.Get(L"AppURL"));
    sz(L"InstallLocation", st.dir);
    sz(L"DisplayIcon", icon + L",0");
    sz(L"UninstallString", L"\"" + uninst + L"\"");
    sz(L"QuietUninstallString", L"\"" + uninst + L"\" /S");
    sz(L"InstallDate", date);
    dw(L"EstimatedSize", (DWORD)std::min<ULONGLONG>(g.requiredBytes / 1024, 0xFFFFFFFFull));
    dw(L"NoModify", 1);
    dw(L"NoRepair", 1);
    RegCloseKey(k);
    Log(L"Registered in Apps list: " + UninstallKeyName());
    return true;
}

// Removes the Apps-list entry recorded in uninstall.dat, but only if it still
// belongs to this installation (a newer install elsewhere may have replaced it).
static void RemoveAppsListEntry(const std::wstring& recorded) {
    HKEY root = IStartsWith(recorded, L"HKLM\\") ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring sub = recorded.substr(5);
    std::wstring cmd = ReadRegString(root, sub, L"UninstallString");
    if (cmd.empty()) return;
    if (!IStartsWith(sp::Trim(cmd), L"\"" + g.installDir + L"\\uninstall.exe\"")) {
        Log(L"Apps list entry now belongs to another installation; left in place: " + recorded);
        return;
    }
    LSTATUS s = RegDeleteKeyExW(root, sub.c_str(), KEY_WOW64_64KEY, 0);
    Log((s == ERROR_SUCCESS ? L"Removed Apps list entry: " : L"Could not remove Apps list entry: ") + recorded);
}

static void ReadUninstallLog(const std::wstring& path, std::vector<std::pair<wchar_t, std::wstring>>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD size = GetFileSize(h, nullptr), got = 0;
    std::vector<BYTE> d(size);
    ReadFile(h, d.data(), size, &got, nullptr);
    CloseHandle(h);
    for (auto& ln : Split(DecodeText(d.data(), got), L'\n')) {
        if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
        if (ln.size() > 2 && ln[1] == L'\t') out.push_back({ln[0], ln.substr(2)});
    }
}

static bool WriteUninstaller(InstallState& st) {
    NotifyText(WM_APP_STATUS, L"Creating uninstaller...");
    std::wstring exe = st.dir + L"\\uninstall.exe", dat = st.dir + L"\\uninstall.dat";
    NotifyText(WM_APP_FILE, exe);

    // SetupBuilder embeds a ready-made uninstaller (the stub with this
    // product's config, icon and version info, but no payload).
    const BYTE* unData; DWORD unSize;
    if (!GetRes(kResUninstaller, unData, unSize)) {
        st.error = L"The uninstaller is missing from the setup files.";
        return false;
    }
    bool existed = Exists(exe);
    HANDLE uh = OpenForWrite(exe, st.error);
    if (uh == INVALID_HANDLE_VALUE) return false;
    if (!existed) st.createdFiles.push_back(exe);
    st.installedFiles.push_back(exe);
    DWORD uw = 0;
    BOOL uok = WriteFile(uh, unData, unSize, &uw, nullptr) && uw == unSize;
    DWORD ue = GetLastError();
    CloseHandle(uh);
    if (!uok) {
        st.error = L"Unable to create the uninstaller:\n" + exe + L"\n\n" + ErrText(ue);
        return false;
    }

    // Merge with any previous log so re-installs/upgrades are fully removable.
    std::vector<std::pair<wchar_t, std::wstring>> entries;
    ReadUninstallLog(dat, entries);
    for (auto& f : st.installedFiles) entries.push_back({L'F', f});
    for (auto& d : st.uninstallDirs) entries.push_back({L'D', d});
    entries.push_back({L'F', dat});
    if (RegisterInAppsList()) entries.push_back({L'R', UninstallKeyName()});
    std::set<std::wstring> seen;
    std::wstring text = L"\xFEFF";
    for (auto& [t, p] : entries) {
        if (!seen.insert(std::wstring(1, t) + Lower(p)).second) continue;
        text += t; text += L'\t'; text += p; text += L"\r\n";
    }
    bool datExisted = Exists(dat);
    HANDLE h = OpenForWrite(dat, st.error);
    if (h == INVALID_HANDLE_VALUE) return false;
    if (!datExisted) st.createdFiles.push_back(dat);
    DWORD w;
    BOOL ok = WriteFile(h, text.data(), (DWORD)(text.size() * sizeof(wchar_t)), &w, nullptr);
    CloseHandle(h);
    if (!ok) { st.error = L"Unable to write " + dat; return false; }
    Log(L"Uninstaller: " + exe);
    return true;
}

// ===========================================================================
// Installation
// ===========================================================================
static int DoInstall(InstallState& st) {
    Log(L"Destination: " + st.dir);
    NotifyText(WM_APP_STATUS, L"Preparing to install...");
    NotifyProgress(-1);

    DWORD e;
    if (!EnsureDir(st.dir, &st.createdDirs, e)) {
        st.error = L"Unable to create the folder:\n" + st.dir + L"\n\n" + ErrText(e);
        return RESULT_FAILED;
    }
    AddUninstallDirs(st, st.dir);

    int r = ExtractPayload(st);
    if (r != RESULT_OK) return r;

    for (size_t i = 0; i < cfg.shortcuts.size(); ++i) {
        if (g_cancel) return RESULT_CANCELLED;
        if (i >= st.shortcutSelected.size() || !st.shortcutSelected[i]) continue;
        const ShortcutEntry& s = cfg.shortcuts[i];
        NotifyText(WM_APP_STATUS, L"Creating shortcuts...");
        std::wstring folder = ShortcutFolder(s.location);
        if (folder.empty()) { st.warnings.push_back(L"Unknown shortcut location: " + s.location); continue; }
        std::wstring lnk = folder + L"\\" + ExpandConstants(s.name) + L".lnk";
        NotifyText(WM_APP_FILE, lnk);
        std::vector<std::wstring> made;
        if (!EnsureDir(ParentDir(lnk), &made, e)) {
            st.warnings.push_back(L"Unable to create the shortcut " + lnk + L"\n" + ErrText(e));
            continue;
        }
        st.createdDirs.insert(st.createdDirs.end(), made.begin(), made.end());
        st.uninstallDirs.insert(made.begin(), made.end());
        bool existed = Exists(lnk);
        HRESULT hr = CreateLink(lnk, s);
        if (FAILED(hr)) {
            st.warnings.push_back(L"Unable to create the shortcut " + lnk + L"\n" + ErrText((DWORD)hr));
            continue;
        }
        if (!existed) st.createdFiles.push_back(lnk);
        st.installedFiles.push_back(lnk);
        Log(L"Shortcut: " + lnk);
    }

    if (cfg.GetBool(L"Uninstaller", true) && !WriteUninstaller(st)) return RESULT_FAILED;
    if (g_cancel) return RESULT_CANCELLED;

    // Point of no return: programs may now change the system, so no rollback.
    g_noReturn = true;
    if (g.wnd) PostMessageW(g.wnd, WM_APP_NORETURN, 0, 0);

    // Registered after the point of no return so a rollback never leaves a stale entry.
    if (RegisterInAppsList()) {
        std::wstring err;
        if (!WriteAppsListEntry(st, err)) st.warnings.push_back(err);
    }

    for (auto& run : cfg.run) {
        if (HasFlag(run.flags, L"postinstall")) continue;
        NotifyText(WM_APP_STATUS, L"Finishing installation...");
        NotifyText(WM_APP_FILE, run.desc.empty() ? ExpandConstants(run.file) : StripAmp(run.desc));
        NotifyProgress(-1);
        std::wstring err;
        if (!Execute(run, !HasFlag(run.flags, L"nowait"), HasFlag(run.flags, L"runasoriginaluser"), err))
            st.warnings.push_back(err);
    }
    NotifyProgress(1000);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return RESULT_OK;
}

static void Rollback(InstallState& st) {
    Log(L"Rolling back changes.");
    for (auto it = st.createdFiles.rbegin(); it != st.createdFiles.rend(); ++it) {
        SetFileAttributesW(it->c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(it->c_str());
    }
    for (auto it = st.createdDirs.rbegin(); it != st.createdDirs.rend(); ++it) RemoveDirectoryW(it->c_str());
}

static DWORD WINAPI InstallThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = DoInstall(g_st);
    if (result != RESULT_OK) {
        Log(result == RESULT_CANCELLED ? L"Installation cancelled." : L"Installation failed: " + g_st.error);
        NotifyText(WM_APP_STATUS, L"Rolling back changes...");
        NotifyText(WM_APP_FILE, L"");
        Rollback(g_st);
    } else {
        Log(L"Installation completed successfully.");
    }
    CoUninitialize();
    PostMessageW(g.wnd, WM_APP_DONE, result, 0);
    return 0;
}

// Result of checking a destination folder (shared by the native and web UIs).
struct DirCheck {
    bool ok = false;
    std::wstring dir, error;
    bool existsNonEmpty = false;  // folder has files and is not a previous installation
    ULONGLONG freeBytes = 0;      // 0 if unknown
};

// Normalises and checks a destination folder without showing any UI.
static DirCheck CheckDir(std::wstring input) {
    DirCheck r;
    input = Trim(input);
    for (auto& c : input) if (c == L'/') c = L'\\';
    bool absolute = (input.size() >= 3 && iswalpha(input[0]) && input[1] == L':' && input[2] == L'\\') ||
                    input.rfind(L"\\\\", 0) == 0;
    if (!absolute) { r.error = L"You must enter a full path with drive letter; for example:\n\nC:\\APP"; return r; }
    for (wchar_t c : input.substr(2))
        if (wcschr(L"*?\"<>|:", c)) {
            r.error = L"The folder name cannot contain any of the following characters:\n\n* ? \" < > | :";
            return r;
        }
    wchar_t full[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(input.c_str(), ARRAYSIZE(full), full, nullptr);
    if (!n || n >= ARRAYSIZE(full)) { r.error = L"The folder name is not valid."; return r; }
    r.dir = full;
    while (r.dir.size() > 3 && r.dir.back() == L'\\') r.dir.pop_back();
    r.existsNonEmpty = IsDir(r.dir) && DirHasEntries(r.dir) && !Exists(r.dir + L"\\uninstall.dat");

    wchar_t root[MAX_PATH];
    ULARGE_INTEGER freeBytes;
    if (GetVolumePathNameW(r.dir.c_str(), root, MAX_PATH) && GetDiskFreeSpaceExW(root, &freeBytes, nullptr, nullptr)) {
        r.freeBytes = freeBytes.QuadPart;
        if (freeBytes.QuadPart < g.requiredBytes) {
            r.error = L"There is not enough free disk space on " + std::wstring(root) + L".\n\n" +
                      FormatSize(g.requiredBytes) + L" is required, but only " + FormatSize(freeBytes.QuadPart) +
                      L" is available.";
            return r;
        }
    }
    r.ok = true;
    return r;
}

// Native wizard / silent mode: checks a folder and shows messages unless silent.
static bool ValidateDir(std::wstring input, bool fromDirPage, std::wstring& out) {
    DirCheck c = CheckDir(input);
    if (!c.ok) {
        Log(L"Error: " + c.error);
        if (!g.silent) MessageBoxW(g.wnd, c.error.c_str(), L"Setup", MB_OK | MB_ICONERROR);
        return false;
    }
    if (fromDirPage && !g.silent && c.existsNonEmpty) {
        std::wstring q = L"The folder:\n\n" + c.dir + L"\n\nalready exists. Would you like to install to that folder anyway?";
        if (MessageBoxW(g.wnd, q.c_str(), L"Folder Exists", MB_YESNO | MB_ICONWARNING) != IDYES) return false;
    }
    out = c.dir;
    return true;
}

// ===========================================================================
// Wizard UI
// ===========================================================================
static HICON LoadSetupIcon(int size) {
    HICON h = (HICON)LoadImageW(g.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
    if (h) return h;
    SHSTOCKICONINFO sii = {sizeof(sii)};
    if (SUCCEEDED(SHGetStockIconInfo(SIID_SOFTWARE, SHGSI_ICONLOCATION, &sii))) {
        HICON big = nullptr;
        SHDefExtractIconW(sii.szPath, sii.iIcon, 0, &big, nullptr, MAKELONG(size, 0));
        if (big) return big;
    }
    return CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
}

static void LoadUiResources() {
    for (HFONT* f : {&g.font, &g.bold, &g.title}) if (*f) DeleteObject(*f);
    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, g.dpi);
    LOGFONTW lf = ncm.lfMessageFont;
    g.font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_BOLD;
    g.bold = CreateFontIndirectW(&lf);
    lf.lfHeight = -MulDiv(12, (int)g.dpi, 72);
    g.title = CreateFontIndirectW(&lf);

    for (HICON* ic : {&g.iconBig, &g.iconSmall, &g.iconPanel}) if (*ic) DestroyIcon(*ic);
    g.iconBig = LoadSetupIcon(GetSystemMetricsForDpi(SM_CXICON, g.dpi));
    g.iconSmall = LoadSetupIcon(GetSystemMetricsForDpi(SM_CXSMICON, g.dpi));
    g.iconPanel = LoadSetupIcon(S(64));
    if (g.wnd) {
        SendMessageW(g.wnd, WM_SETICON, ICON_BIG, (LPARAM)g.iconBig);
        SendMessageW(g.wnd, WM_SETICON, ICON_SMALL, (LPARAM)g.iconSmall);
    }
}

static void ApplyFonts() {
    for (HWND h : {g.back, g.next, g.cancel, g.dir, g.browse, g.status, g.file, g.accept, g.decline, g.memo})
        SendMessageW(h, WM_SETFONT, (WPARAM)g.font, TRUE);
    for (HWND h : g.taskChecks) SendMessageW(h, WM_SETFONT, (WPARAM)g.font, TRUE);
    for (HWND h : g.runChecks) SendMessageW(h, WM_SETFONT, (WPARAM)g.font, TRUE);
    // Rich edits keep their streamed formatting; only plain text uses this.
    for (HWND h : {g.license, g.info}) if (h) SendMessageW(h, WM_SETFONT, (WPARAM)g.font, TRUE);
}

static void Layout() {
    int W = S(kClientW), H = S(kClientH), lineY = H - S(47);
    int bw = S(75), bh = S(23), by = H - S(35);
    int cancelX = W - S(11) - bw, nextX = cancelX - S(10) - bw;
    MoveWindow(g.cancel, cancelX, by, bw, bh, TRUE);
    MoveWindow(g.next, nextX, by, bw, bh, TRUE);
    MoveWindow(g.back, nextX - bw, by, bw, bh, TRUE);

    int x = S(40), right = W - S(40), w = right - x;
    if (g.license) MoveWindow(g.license, x, S(122), w, lineY - S(62) - S(122), TRUE);
    MoveWindow(g.accept, x, lineY - S(54), w, S(20), TRUE);
    MoveWindow(g.decline, x, lineY - S(32), w, S(20), TRUE);
    if (g.info) MoveWindow(g.info, x, S(104), w, lineY - S(14) - S(104), TRUE);
    MoveWindow(g.browse, right - bw, S(150), bw, bh, TRUE);
    MoveWindow(g.dir, x, S(151), right - bw - S(10) - x, S(21), TRUE);
    for (size_t i = 0; i < g.taskChecks.size(); ++i)
        MoveWindow(g.taskChecks[i], S(48), S(128) + (int)i * S(26), right - S(48), S(20), TRUE);
    MoveWindow(g.memo, x, S(124), w, lineY - S(14) - S(124), TRUE);
    MoveWindow(g.status, x, S(84), w, S(18), TRUE);
    MoveWindow(g.file, x, S(104), w, S(18), TRUE);
    MoveWindow(g.progress, x, S(128), w, S(18), TRUE);
}

static void SetDefault(HWND def) {
    for (HWND h : {g.back, g.next, g.cancel, g.browse})
        SendMessageW(h, BM_SETSTYLE, h == def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON, TRUE);
}

static void FillReadyMemo() {
    std::wstring s = L"Destination location:\r\n      " + g.installDir;
    std::wstring tasks;
    for (size_t i = 0; i < g.taskChecks.size(); ++i)
        if (SendMessageW(g.taskChecks[i], BM_GETCHECK, 0, 0) == BST_CHECKED)
            tasks += L"\r\n      " + StripAmp(ShortcutTaskText(cfg.shortcuts[g.taskShortcut[i]]));
    if (!tasks.empty()) s += L"\r\n\r\nAdditional tasks:" + tasks;
    SetWindowTextW(g.memo, s.c_str());
}

static void UpdateNextEnabled() {
    int p = CurPage();
    bool ok = p != PG_INSTALL && !(p == PG_LICENSE && SendMessageW(g.accept, BM_GETCHECK, 0, 0) != BST_CHECKED);
    EnableWindow(g.next, ok);
}

static void SetPageIndex(int idx) {
    g.pageIdx = idx;
    int p = CurPage();
    auto show = [](HWND h, bool s) { if (h) ShowWindow(h, s ? SW_SHOW : SW_HIDE); };
    show(g.license, p == PG_LICENSE);
    show(g.accept, p == PG_LICENSE);
    show(g.decline, p == PG_LICENSE);
    show(g.info, p == PG_INFO);
    show(g.dir, p == PG_DIR);
    show(g.browse, p == PG_DIR);
    for (HWND h : g.taskChecks) show(h, p == PG_TASKS);
    show(g.memo, p == PG_READY);
    show(g.status, p == PG_INSTALL);
    show(g.file, p == PG_INSTALL);
    show(g.progress, p == PG_INSTALL);
    for (HWND h : g.runChecks) show(h, p == PG_FINISH && g.success);
    show(g.back, p != PG_WELCOME && p != PG_FINISH);
    show(g.cancel, p != PG_FINISH);

    EnableWindow(g.back, idx > 0 && p != PG_INSTALL);
    EnableWindow(g.cancel, true);
    UpdateNextEnabled();
    SetWindowTextW(g.next, p == PG_READY ? L"&Install" : p == PG_FINISH ? L"&Finish" : L"&Next >");
    if (p == PG_READY) FillReadyMemo();

    HWND focus = p == PG_INSTALL ? g.cancel : IsWindowEnabled(g.next) ? g.next : (p == PG_LICENSE ? g.license : g.cancel);
    SetDefault(p == PG_INSTALL ? g.cancel : g.next);
    SetFocus(focus);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

static int PageIndex(int page) {
    for (size_t i = 0; i < g.pages.size(); ++i) if (g.pages[i] == page) return (int)i;
    return -1;
}

static int DrawBlock(HDC dc, HFONT f, COLORREF c, const std::wstring& s, int x, int y, int w) {
    SelectObject(dc, f);
    SetTextColor(dc, c);
    RECT r = {x, y, x + w, y + S(400)};
    DrawTextW(dc, s.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
    DrawTextW(dc, s.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX);
    return r.bottom - r.top;
}

static void Paint(HDC dc) {
    int W = S(kClientW), H = S(kClientH), lineY = H - S(47);
    RECT all = {0, 0, W, H};
    FillRect(dc, &all, GetSysColorBrush(COLOR_BTNFACE));
    SetBkMode(dc, TRANSPARENT);
    COLORREF text = GetSysColor(COLOR_WINDOWTEXT);
    const std::wstring& app = g.appName;
    int p = CurPage();

    if (p == PG_WELCOME || p == PG_FINISH) {
        RECT body = {0, 0, W, lineY};
        FillRect(dc, &body, g.white);
        COLORREF c1 = g.wizColor;
        COLORREF c2 = RGB(GetRValue(c1) * 4 / 10, GetGValue(c1) * 4 / 10, GetBValue(c1) * 4 / 10);
        TRIVERTEX v[2] = {{0, 0, (COLOR16)(GetRValue(c1) << 8), (COLOR16)(GetGValue(c1) << 8), (COLOR16)(GetBValue(c1) << 8), 0},
                          {S(kSideW), lineY, (COLOR16)(GetRValue(c2) << 8), (COLOR16)(GetGValue(c2) << 8), (COLOR16)(GetBValue(c2) << 8), 0}};
        GRADIENT_RECT gr = {0, 1};
        GradientFill(dc, v, 2, &gr, 1, GRADIENT_FILL_RECT_V);
        int iconSize = S(64);
        DrawIconEx(dc, (S(kSideW) - iconSize) / 2, S(36), g.iconPanel, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        SelectObject(dc, g.title);
        SetTextColor(dc, RGB(255, 255, 255));
        RECT nr = {S(8), S(112), S(kSideW - 8), S(190)};
        DrawTextW(dc, app.c_str(), -1, &nr, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, g.font);
        SetTextColor(dc, RGB(220, 230, 245));
        RECT vr = {0, lineY - S(30), S(kSideW), lineY - S(10)};
        std::wstring ver = L"Version " + g.appVersion;
        DrawTextW(dc, ver.c_str(), -1, &vr, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

        int x = S(kSideW + 20), w = W - x - S(20), y = S(20);
        if (p == PG_WELCOME) {
            y += DrawBlock(dc, g.title, text, L"Welcome to the " + app + L" Setup Wizard", x, y, w) + S(16);
            DrawBlock(dc, g.font, text,
                      L"This will install " + app + L" version " + g.appVersion + L" on your computer.\n\n"
                      L"It is recommended that you close all other applications before continuing.\n\n"
                      L"Click Next to continue, or Cancel to exit Setup.", x, y, w);
        } else if (g.success) {
            y += DrawBlock(dc, g.title, text, L"Completing the " + app + L" Setup Wizard", x, y, w) + S(16);
            bool shortcuts = false;
            for (size_t i = 0; i < g_st.shortcutSelected.size(); ++i) shortcuts |= g_st.shortcutSelected[i];
            y += DrawBlock(dc, g.font, text,
                           L"Setup has finished installing " + app + L" on your computer." +
                           (shortcuts ? L" The application may be launched by selecting the installed shortcuts." : L"") +
                           L"\n\nInstalled to:", x, y, w);
            RECT pr = {x, y, x + w, y + S(20)};
            DrawTextW(dc, g.installDir.c_str(), -1, &pr, DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX);
            y += S(36);
            for (HWND h : g.runChecks) { MoveWindow(h, x, y, w, S(20), TRUE); y += S(24); }
            RECT fr = {x, lineY - S(30), x + w, lineY - S(8)};
            SelectObject(dc, g.font);
            DrawTextW(dc, L"Click Finish to exit Setup.", -1, &fr, DT_WORDBREAK | DT_NOPREFIX);
        } else {
            y += DrawBlock(dc, g.title, text, app + L" Setup was not completed", x, y, w) + S(16);
            DrawBlock(dc, g.font, text,
                      L"Setup could not install " + app + L". Any changes Setup made have been undone.\n\n"
                      L"Click Finish to exit Setup.", x, y, w);
        }
    } else {
        RECT head = {0, 0, W, S(kHeaderH)};
        FillRect(dc, &head, g.white);
        int iconSize = GetSystemMetricsForDpi(SM_CXICON, g.dpi);
        DrawIconEx(dc, W - S(16) - iconSize, (S(kHeaderH) - iconSize) / 2, g.iconBig, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        int hw = W - S(80) - iconSize;
        std::wstring title, sub;
        switch (p) {
        case PG_LICENSE: title = L"License Agreement"; sub = L"Please read the following important information before continuing."; break;
        case PG_INFO:    title = L"Information"; sub = L"Please read the following important information before continuing."; break;
        case PG_DIR:     title = L"Select Destination Location"; sub = L"Where should " + app + L" be installed?"; break;
        case PG_TASKS:   title = L"Select Additional Tasks"; sub = L"Which additional tasks should be performed?"; break;
        case PG_READY:   title = L"Ready to Install"; sub = L"Setup is now ready to begin installing " + app + L" on your computer."; break;
        default:         title = L"Installing"; sub = L"Please wait while Setup installs " + app + L" on your computer."; break;
        }
        DrawBlock(dc, g.bold, text, title, S(20), S(12), hw);
        DrawBlock(dc, g.font, text, sub, S(36), S(30), hw);

        int x = S(40), w = W - S(80), y = S(80);
        switch (p) {
        case PG_LICENSE:
            DrawBlock(dc, g.font, text, L"Please read the following License Agreement. You must accept the terms of "
                                        L"this agreement before continuing with the installation.", x, y, w);
            break;
        case PG_INFO:
            DrawBlock(dc, g.font, text, L"When you are ready to continue with Setup, click Next.", x, y, w);
            break;
        case PG_DIR:
            y += DrawBlock(dc, g.font, text, L"Setup will install " + app + L" into the following folder.", x, y, w) + S(12);
            DrawBlock(dc, g.font, text, L"To continue, click Next. If you would like to select a different folder, click Browse.", x, y, w);
            DrawBlock(dc, g.font, text, L"At least " + FormatSize(g.requiredBytes) + L" of free disk space is required.", x, lineY - S(32), w);
            break;
        case PG_TASKS:
            DrawBlock(dc, g.font, text, L"Select the additional tasks you would like Setup to perform while installing " +
                                        app + L", then click Next.", x, y, w);
            break;
        case PG_READY:
            DrawBlock(dc, g.font, text, L"Click Install to continue with the installation, or click Back if you want "
                                        L"to review or change any settings.", x, y, w);
            break;
        }
        RECT hl = {0, S(kHeaderH), W, S(kHeaderH) + 2};
        DrawEdge(dc, &hl, EDGE_ETCHED, BF_TOP);
    }
    RECT bl = {0, lineY, W, lineY + 2};
    DrawEdge(dc, &bl, EDGE_ETCHED, BF_TOP);
}

struct StreamCtx { const BYTE* p; size_t left; };

static DWORD CALLBACK StreamIn(DWORD_PTR cookie, LPBYTE buf, LONG cb, LONG* got) {
    StreamCtx* c = (StreamCtx*)cookie;
    size_t n = std::min<size_t>((size_t)cb, c->left);
    memcpy(buf, c->p, n);
    c->p += n;
    c->left -= n;
    *got = (LONG)n;
    return 0;
}

static HWND CreateRichText(HWND parent, int id, const wchar_t* res) {
    const BYTE* data; DWORD size;
    if (!GetRes(res, data, size)) return nullptr;
    HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, MSFTEDIT_CLASS, L"",
                             WS_CHILD | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                             0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, g.inst, nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)g.font, FALSE);
    SendMessageW(h, EM_SETBKGNDCOLOR, 0, GetSysColor(COLOR_WINDOW));
    SendMessageW(h, EM_AUTOURLDETECT, AURL_ENABLEURL, 0);
    SendMessageW(h, EM_SETEVENTMASK, 0, ENM_LINK);
    std::wstring text;
    StreamCtx ctx;
    EDITSTREAM es = {(DWORD_PTR)&ctx, 0, StreamIn};
    if (size >= 5 && memcmp(data, "{\\rtf", 5) == 0) {
        ctx = {data, size};
        SendMessageW(h, EM_STREAMIN, SF_RTF, (LPARAM)&es);
    } else {
        text = DecodeText(data, size);
        ctx = {(const BYTE*)text.data(), text.size() * sizeof(wchar_t)};
        SendMessageW(h, EM_STREAMIN, SF_TEXT | SF_UNICODE, (LPARAM)&es);
    }
    return h;
}

// Shows the folder picker; returns the chosen folder with the product folder
// name appended (like most installers), or "" if cancelled.
static std::wstring PickInstallFolder(HWND owner, std::wstring cur) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return L"";
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"Browse For Folder");
    while (!cur.empty() && !IsDir(cur)) cur = ParentDir(cur);
    ComPtr<IShellItem> start;
    if (!cur.empty() && SUCCEEDED(SHCreateItemFromParsingName(cur.c_str(), nullptr, IID_PPV_ARGS(&start))))
        dlg->SetFolder(start.Get());
    if (FAILED(dlg->Show(owner))) return L"";
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return L"";
    std::wstring p = path;
    CoTaskMemFree(path);
    if (!p.empty() && p.back() == L'\\') p.pop_back();
    std::wstring defName = ExpandConstants(cfg.Get(L"DefaultDirName"));
    size_t s = defName.find_last_of(L'\\');
    std::wstring leaf = s == std::wstring::npos ? defName : defName.substr(s + 1);
    size_t ps = p.find_last_of(L'\\');
    std::wstring last = ps == std::wstring::npos ? p : p.substr(ps + 1);
    if (!leaf.empty() && !IEquals(last, leaf)) p += L"\\" + leaf;
    return p;
}

static void BrowseForFolder() {
    std::wstring p = PickInstallFolder(g.wnd, GetText(g.dir));
    if (!p.empty()) SetWindowTextW(g.dir, p.c_str());
}

// Starts the install worker for g.installDir with the given shortcut selection.
static bool BeginInstall(const std::vector<bool>& shortcutSelected, std::wstring& err) {
    g_st = InstallState();
    g_st.dir = g.installDir;
    g_st.shortcutSelected = shortcutSelected;
    g.installing = true;
    g_cancel = false;
    g_noReturn = false;
    HANDLE t = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr);
    if (!t) {
        g.installing = false;
        err = L"Unable to start installation.\n\n" + ErrText(GetLastError());
        return false;
    }
    CloseHandle(t);
    return true;
}

static void StartInstall() {
    std::vector<bool> sel(cfg.shortcuts.size(), true);
    for (size_t i = 0; i < g.taskChecks.size(); ++i)
        sel[g.taskShortcut[i]] = SendMessageW(g.taskChecks[i], BM_GETCHECK, 0, 0) == BST_CHECKED;
    SetWindowTextW(g.status, L"");
    SetWindowTextW(g.file, L"");
    SetPageIndex(PageIndex(PG_INSTALL));
    std::wstring err;
    if (!BeginInstall(sel, err)) {
        MessageBoxW(g.wnd, err.c_str(), L"Setup", MB_ICONERROR);
        SetPageIndex(PageIndex(PG_READY));
    }
}

// Runs the post-install entries for which pick(index) is true.
template <class Pick>
static void RunPostInstallWhere(Pick pick) {
    for (size_t i = 0; i < cfg.run.size(); ++i) {
        const RunEntry& r = cfg.run[i];
        if (!HasFlag(r.flags, L"postinstall") || !pick(i, r)) continue;
        std::wstring err;
        bool asUser = !HasFlag(r.flags, L"runascurrentuser");
        if (!Execute(r, false, asUser, err) && !g.silent) MessageBoxW(g.wnd, err.c_str(), L"Setup", MB_OK | MB_ICONERROR);
    }
}

static void RunPostInstall(bool fromCheckboxes) {
    RunPostInstallWhere([&](size_t i, const RunEntry& r) {
        if (!fromCheckboxes) return !HasFlag(r.flags, L"unchecked") && !HasFlag(r.flags, L"skipifsilent");
        for (size_t k = 0; k < g.runChecks.size(); ++k)
            if (g.runEntry[k] == i) return SendMessageW(g.runChecks[k], BM_GETCHECK, 0, 0) == BST_CHECKED;
        return false;
    });
}

static void OnCancel() {
    if (CurPage() == PG_FINISH) return;
    if (g.installing && (g_cancel || g_noReturn)) return;
    int r = MessageBoxW(g.wnd,
                        L"Setup is not complete. If you exit now, the program will not be installed.\n\n"
                        L"You may run Setup again at another time to complete the installation.\n\nExit Setup?",
                        L"Exit Setup", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    if (r != IDYES) return;
    if (g.installing) {
        if (!g_noReturn) { g_cancel = true; EnableWindow(g.cancel, FALSE); }
    } else if (CurPage() != PG_FINISH) {
        DestroyWindow(g.wnd);
    }
}

static void OnNext() {
    switch (CurPage()) {
    case PG_DIR: {
        std::wstring dir;
        if (!ValidateDir(GetText(g.dir), true, dir)) return;
        g.installDir = dir;
        SetWindowTextW(g.dir, dir.c_str());
        SetPageIndex(g.pageIdx + 1);
        break;
    }
    case PG_READY: {
        if (PageIndex(PG_DIR) < 0) {
            std::wstring dir;
            if (!ValidateDir(g.installDir, false, dir)) return;
            g.installDir = dir;
        }
        StartInstall();
        break;
    }
    case PG_FINISH:
        if (g.success && !g.noRun) RunPostInstall(true);
        DestroyWindow(g.wnd);
        break;
    case PG_INSTALL:
        break;
    default:
        SetPageIndex(g.pageIdx + 1);
        if (CurPage() == PG_DIR) { SetFocus(g.dir); SendMessageW(g.dir, EM_SETSEL, 0, -1); }
        break;
    }
}

static void SetMarquee(bool on) {
    if (on == g.marquee) return;
    g.marquee = on;
    LONG_PTR style = GetWindowLongPtrW(g.progress, GWL_STYLE);
    SetWindowLongPtrW(g.progress, GWL_STYLE, on ? (style | PBS_MARQUEE) : (style & ~PBS_MARQUEE));
    SendMessageW(g.progress, PBM_SETMARQUEE, on, 30);
    if (!on) SendMessageW(g.progress, PBM_SETRANGE32, 0, 1000);
}

static bool IsRunCheck(HWND h) {
    for (HWND c : g.runChecks) if (c == h) return true;
    return false;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g.wnd = hwnd;
        g.dpi = GetDpiForWindow(hwnd);
        LoadUiResources();
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g.iconBig);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g.iconSmall);
        auto mk = [&](const wchar_t* cls, const std::wstring& text, DWORD style, int id, DWORD ex = 0) {
            return CreateWindowExW(ex, cls, text.c_str(), WS_CHILD | style, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)id, g.inst, nullptr);
        };
        g.back     = mk(L"BUTTON", L"< &Back", WS_TABSTOP | BS_PUSHBUTTON, IDC_BACK);
        g.next     = mk(L"BUTTON", L"&Next >", WS_TABSTOP | WS_VISIBLE | BS_DEFPUSHBUTTON, IDOK);
        g.cancel   = mk(L"BUTTON", L"Cancel", WS_TABSTOP | WS_VISIBLE | BS_PUSHBUTTON, IDCANCEL);
        g.license  = CreateRichText(hwnd, IDC_LICENSE, kResLicense);
        g.accept   = mk(L"BUTTON", L"I &accept the agreement", WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON, IDC_ACCEPT);
        g.decline  = mk(L"BUTTON", L"I &do not accept the agreement", BS_AUTORADIOBUTTON, IDC_DECLINE);
        g.info     = CreateRichText(hwnd, IDC_INFO, kResInfo);
        g.dir      = mk(L"EDIT", L"", WS_TABSTOP | WS_GROUP | ES_AUTOHSCROLL, IDC_DIR, WS_EX_CLIENTEDGE);
        g.browse   = mk(L"BUTTON", L"B&rowse...", WS_TABSTOP | BS_PUSHBUTTON, IDC_BROWSE);
        g.memo     = mk(L"EDIT", L"", WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY, IDC_MEMO, WS_EX_CLIENTEDGE);
        g.status   = mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, IDC_STATUS);
        g.file     = mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, IDC_FILE);
        g.progress = mk(PROGRESS_CLASSW, L"", 0, IDC_PROGRESS);
        SendMessageW(g.decline, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(g.progress, PBM_SETRANGE32, 0, 1000);
        SendMessageW(g.dir, EM_LIMITTEXT, MAX_PATH * 2, 0);
        SetWindowTextW(g.dir, g.installDir.c_str());

        for (size_t i = 0; i < cfg.shortcuts.size(); ++i) {
            const ShortcutEntry& s = cfg.shortcuts[i];
            if (!HasFlag(s.flags, L"optional")) continue;
            HWND h = mk(L"BUTTON", ShortcutTaskText(s), WS_TABSTOP | BS_AUTOCHECKBOX, IDC_TASK0 + (int)g.taskChecks.size());
            SendMessageW(h, BM_SETCHECK, HasFlag(s.flags, L"unchecked") ? BST_UNCHECKED : BST_CHECKED, 0);
            g.taskChecks.push_back(h);
            g.taskShortcut.push_back(i);
        }
        if (!g.noRun) {
            for (size_t i = 0; i < cfg.run.size(); ++i) {
                const RunEntry& r = cfg.run[i];
                if (!HasFlag(r.flags, L"postinstall")) continue;
                HWND h = mk(L"BUTTON", RunCheckText(r), WS_TABSTOP | BS_AUTOCHECKBOX, IDC_RUN0 + (int)g.runChecks.size());
                SendMessageW(h, BM_SETCHECK, HasFlag(r.flags, L"unchecked") ? BST_UNCHECKED : BST_CHECKED, 0);
                g.runChecks.push_back(h);
                g.runEntry.push_back(i);
            }
        }

        g.pages = {PG_WELCOME};
        if (g.license) g.pages.push_back(PG_LICENSE);
        if (g.info) g.pages.push_back(PG_INFO);
        if (cfg.GetBool(L"AllowChangeDir", true)) g.pages.push_back(PG_DIR);
        if (!g.taskChecks.empty()) g.pages.push_back(PG_TASKS);
        g.pages.insert(g.pages.end(), {PG_READY, PG_INSTALL, PG_FINISH});

        ApplyFonts();
        Layout();
        SetPageIndex(0);
        return 0;
    }
    case WM_DPICHANGED: {
        g.dpi = HIWORD(wp);
        LoadUiResources();
        ApplyFonts();
        RECT* r = (RECT*)lp;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        HGDIOBJ oldFont = SelectObject(mem, g.font);
        Paint(mem);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldFont);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wp;
        HWND c = (HWND)lp;
        bool white = IsRunCheck(c) || c == g.memo;
        SetBkColor(dc, white ? GetSysColor(COLOR_WINDOW) : GetSysColor(COLOR_BTNFACE));
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        return (LRESULT)(white ? GetSysColorBrush(COLOR_WINDOW) : GetSysColorBrush(COLOR_BTNFACE));
    }
    case WM_NOTIFY: {
        NMHDR* nm = (NMHDR*)lp;
        if (nm->code == EN_LINK) {
            ENLINK* link = (ENLINK*)lp;
            if (link->msg == WM_LBUTTONUP) {
                std::wstring url(link->chrg.cpMax - link->chrg.cpMin, L'\0');
                TEXTRANGEW tr = {link->chrg, url.data()};
                url.resize(url.size() + 1);
                tr.lpstrText = url.data();
                SendMessageW(nm->hwndFrom, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
                ShellExecuteW(hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK:        if (IsWindowEnabled(g.next) && IsWindowVisible(g.next)) OnNext(); break;
        case IDCANCEL:    OnCancel(); break;
        case IDC_BACK:    if (IsWindowEnabled(g.back) && IsWindowVisible(g.back)) SetPageIndex(g.pageIdx - 1); break;
        case IDC_BROWSE:  BrowseForFolder(); break;
        case IDC_ACCEPT:
        case IDC_DECLINE: UpdateNextEnabled(); break;
        }
        return 0;
    case WM_APP_PROGRESS:
        if ((int)(INT_PTR)wp < 0) SetMarquee(true);
        else { SetMarquee(false); SendMessageW(g.progress, PBM_SETPOS, wp, 0); }
        return 0;
    case WM_APP_STATUS:
    case WM_APP_FILE: {
        std::wstring* s = (std::wstring*)lp;
        SetWindowTextW(msg == WM_APP_STATUS ? g.status : g.file, s->c_str());
        delete s;
        return 0;
    }
    case WM_APP_NORETURN:
        EnableWindow(g.cancel, FALSE);
        return 0;
    case WM_APP_DONE: {
        g.installing = false;
        SetMarquee(false);
        if (wp == RESULT_CANCELLED) {
            DestroyWindow(hwnd);
            return 0;
        }
        g.success = wp == RESULT_OK;
        if (!g.success) MessageBoxW(hwnd, g_st.error.c_str(), L"Setup", MB_OK | MB_ICONERROR);
        if (!g_st.warnings.empty()) {
            std::wstring w = L"Setup completed, but the following problems occurred:\n";
            for (auto& s : g_st.warnings) w += L"\n" + s + L"\n";
            MessageBoxW(hwnd, w.c_str(), L"Setup", MB_OK | MB_ICONWARNING);
        }
        SetPageIndex(PageIndex(PG_FINISH));
        return 0;
    }
    case WM_CLOSE:
        if (CurPage() == PG_FINISH) DestroyWindow(hwnd);
        else OnCancel();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int RunWizard(int show) {
    LoadLibraryW(L"Msftedit.dll");
    g.white = CreateSolidBrush(RGB(255, 255, 255));
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = g.inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"SetupWizardWindow";
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    std::wstring caption = L"Setup - " + g.appName;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, caption.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, 0, 0,
                                nullptr, nullptr, g.inst, nullptr);
    if (!hwnd) return 1;
    RECT r = {0, 0, S(kClientW), S(kClientH)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, g.dpi);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    int w = r.right - r.left, h = r.bottom - r.top;
    SetWindowPos(hwnd, nullptr, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2,
                 mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - h) / 2, w, h, SWP_NOZORDER);
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (g.success) return 0;
    return g.pageIdx == PageIndex(PG_FINISH) ? 1 : 2;  // failed : cancelled
}

static int RunSilent() {
    std::wstring dir;
    if (!ValidateDir(g.installDir, false, dir)) return 1;
    g.installDir = dir;
    g_st.dir = dir;
    for (auto& s : cfg.shortcuts)
        g_st.shortcutSelected.push_back(!HasFlag(s.flags, L"optional") || !HasFlag(s.flags, L"unchecked"));
    int result = DoInstall(g_st);
    for (auto& w : g_st.warnings) Log(L"Warning: " + w);
    if (result != RESULT_OK) {
        Log(result == RESULT_CANCELLED ? L"Installation cancelled." : L"Installation failed: " + g_st.error);
        Rollback(g_st);
        return result == RESULT_CANCELLED ? 2 : 1;
    }
    Log(L"Installation completed successfully.");
    if (!g.noRun) RunPostInstall(false);
    return 0;
}

// ===========================================================================
// Uninstall work (shared by the classic and the web uninstaller). Reports
// progress through the Notify* functions when a window is attached.
// ===========================================================================
static std::vector<std::wstring> g_uninstFailed;
// NSIS-style in-place uninstall (`uninstall.exe _?=<dir>`): the caller waits for
// this process and deletes uninstall.exe itself afterwards.
static bool g_inPlaceUninstall = false;

static int DoUninstall() {
    Log(L"Uninstalling from: " + g.installDir);
    g_uninstFailed.clear();
    NotifyProgress(-1);
    for (auto& r : cfg.uninstallRun) {
        NotifyText(WM_APP_STATUS, L"Running uninstall tasks...");
        NotifyText(WM_APP_FILE, r.desc.empty() ? ExpandConstants(r.file) : StripAmp(r.desc));
        std::wstring err;
        if (!Execute(r, !HasFlag(r.flags, L"nowait"), false, err)) Log(L"Warning: " + err);
    }

    std::vector<std::pair<wchar_t, std::wstring>> entries;
    ReadUninstallLog(g.installDir + L"\\uninstall.dat", entries);
    std::vector<std::wstring> files, dirs, regKeys;
    for (auto& [type, path] : entries) {
        if (type == L'D') dirs.push_back(path);
        else if (type == L'R') regKeys.push_back(path);
        else files.push_back(path);
    }
    NotifyText(WM_APP_STATUS, L"Removing files...");
    NotifyProgress(0);
    for (size_t i = 0; i < files.size(); ++i) {
        const std::wstring& path = files[i];
        NotifyText(WM_APP_FILE, path);
        if (g_inPlaceUninstall && IEquals(path, g.exePath)) continue;  // running copy; the caller deletes it
        if (Exists(path)) {
            SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
            bool ok = false;
            for (int k = 0; k < 5 && !(ok = DeleteFileW(path.c_str()) != 0); ++k) Sleep(200);
            Log((ok ? L"Deleted: " : L"Could not delete: ") + path);
            if (!ok) g_uninstFailed.push_back(path);
        }
        NotifyProgress((int)((i + 1) * 1000 / files.size()));
    }
    NotifyText(WM_APP_STATUS, L"Removing folders and registration...");
    NotifyText(WM_APP_FILE, L"");
    std::sort(dirs.begin(), dirs.end(), [](const std::wstring& x, const std::wstring& y) { return x.size() > y.size(); });
    for (auto& d : dirs)
        if (RemoveDirectoryW(d.c_str())) Log(L"Removed folder: " + d);
    for (auto& k : regKeys) RemoveAppsListEntry(k);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    NotifyProgress(1000);
    Log(g_uninstFailed.empty() ? L"Uninstall completed successfully." : L"Uninstall completed with errors.");
    return g_uninstFailed.empty() ? RESULT_OK : RESULT_FAILED;
}

static DWORD WINAPI UninstallThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int r = DoUninstall();
    CoUninitialize();
    PostMessageW(g.wnd, WM_APP_DONE, r, 0);
    return 0;
}

#ifndef SB_NO_WEBUI
#include "stub_webui.inl"
#else
// Classic-only runtime: SetupBuilder uses it when a setup or uninstaller has no web UI.
static const wchar_t kWebView2Download[] = L"https://go.microsoft.com/fwlink/p/?LinkId=2124703";
static struct {
    bool devTools = false, uninstallMode = false;
    std::wstring failReason = L"this program was built without web UI support";
} gw;
static bool HasWebUi() { return false; }
static bool RunWebUi(int&) { return false; }
#endif

// ===========================================================================
// Uninstaller
// ===========================================================================
struct Args {
    bool silent = false, noRun = false, help = false, nativeUi = false, webDevTools = false, confirmed = false;
    std::wstring dir, log, uninstallDir, inPlaceDir;
    DWORD waitPid = 0;
};

static int RunUninstaller(Args a) {
    if (!a.inPlaceDir.empty()) {  // NSIS-style: uninstall synchronously in place, no temp copy
        g_inPlaceUninstall = true;
        a.uninstallDir = a.inPlaceDir;
    }
    std::wstring title = g.appName + L" Uninstall";
    auto box = [&](const std::wstring& m, UINT flags) { return g.silent ? IDOK : MessageBoxW(nullptr, m.c_str(), title.c_str(), flags); };
    auto confirmText = L"Are you sure you want to completely remove " + g.appName + L" and all of its components?";
    bool fallback = cfg.GetBool(L"CustomUIFallback", true);
    // The web UI (when present) asks for confirmation itself.
    bool webPossible = HasWebUi() && !g.silent && !(a.nativeUi && fallback);

    if (a.uninstallDir.empty()) {
        // Stage 1 (running from the app folder): confirm, then re-launch a temp copy
        // so that uninstall.exe itself and its folder can be deleted.
        std::wstring dir = g.exeDir;
        if (!Exists(dir + L"\\uninstall.dat")) {
            box(L"The file uninstall.dat is missing from:\n" + dir + L"\n\nUninstall cannot continue.", MB_OK | MB_ICONERROR);
            return 1;
        }
        if (!webPossible && box(confirmText, MB_YESNO | MB_ICONQUESTION) == IDNO) return 2;
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        std::wstring temp = std::wstring(tmp) + L"uninst-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                            std::to_wstring(GetTickCount64()) + L".exe";
        if (!CopyFileW(g.exePath.c_str(), temp.c_str(), FALSE)) {
            box(L"Unable to start the uninstaller.\n\n" + ErrText(GetLastError()), MB_OK | MB_ICONERROR);
            return 1;
        }
        std::wstring cmd = L"\"" + temp + L"\" \"/UNINSTALLDIR=" + dir + L"\" /WAITPID=" + std::to_wstring(GetCurrentProcessId());
        if (a.silent) cmd += L" /S";
        if (!webPossible) cmd += L" /CONFIRMED";
        if (a.nativeUi) cmd += L" /NATIVEUI";
        if (a.webDevTools) cmd += L" /WEBDEVTOOLS";
        if (!a.log.empty()) cmd += L" \"/LOG=" + a.log + L"\"";
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi;
        if (!CreateProcessW(temp.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            box(L"Unable to start the uninstaller.\n\n" + ErrText(GetLastError()), MB_OK | MB_ICONERROR);
            DeleteFileW(temp.c_str());
            return 1;
        }
        // The temp copy waits for this process to exit (it must delete our exe),
        // so the removal itself completes asynchronously.
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
    }

    // Stage 2 (temp copy).
    if (a.waitPid) {
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, a.waitPid);
        if (p) { WaitForSingleObject(p, 30000); CloseHandle(p); }
    }
    g.installDir = a.uninstallDir;

    int rc = -1;
    if (webPossible && !a.confirmed) {
        gw.devTools = a.webDevTools;
        gw.uninstallMode = true;
        if (!RunWebUi(rc)) {
            rc = -1;
            if (fallback) {
                Log(L"Falling back to the classic uninstaller.");
                if (box(confirmText, MB_YESNO | MB_ICONQUESTION) == IDNO) rc = 2;
            } else {
                std::wstring m = L"The uninstaller could not display its user interface because " + gw.failReason +
                                 L".\n\nIt requires the Microsoft Edge WebView2 Runtime. Would you like to download it now?";
                if (MessageBoxW(nullptr, m.c_str(), title.c_str(), MB_YESNO | MB_ICONERROR) == IDYES)
                    ShellExecuteW(nullptr, L"open", kWebView2Download, nullptr, nullptr, SW_SHOWNORMAL);
                rc = 1;
            }
        }
    }
    // In-place runs skipped stage 1, which normally asks for confirmation.
    if (rc == -1 && g_inPlaceUninstall && !webPossible && box(confirmText, MB_YESNO | MB_ICONQUESTION) == IDNO) rc = 2;
    if (rc == -1) {  // classic uninstaller: remove now, then report with a message box
        rc = DoUninstall() == RESULT_OK ? 0 : 1;
        if (rc == 0) {
            box(g.appName + L" was successfully removed from your computer.", MB_OK | MB_ICONINFORMATION);
        } else {
            std::wstring m = L"Uninstall complete.\n\nSome elements could not be removed. You can remove them manually:\n";
            for (size_t i = 0; i < g_uninstFailed.size() && i < 10; ++i) m += L"\n" + g_uninstFailed[i];
            box(m, MB_OK | MB_ICONWARNING);
        }
    }

    // NSIS exit codes: 0 removed, 1 cancelled, 2 failed. The caller deletes this exe.
    if (g_inPlaceUninstall) return rc == 0 ? 0 : rc == 2 ? 1 : 2;

    // Delete this temporary copy shortly after it exits (scheduled last, after
    // any message box, so the copy is no longer running when "del" executes).
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\cmd.exe\" /c ping -n 3 127.0.0.1 >nul & del /f /q \"" + g.exePath + L"\"";
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    return rc;
}

// ===========================================================================
// Entry point
// ===========================================================================
static Args ParseArgs() {
    Args a;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring s = argv[i];
        auto value = [&](const wchar_t* prefix, std::wstring& out) {
            if (!IStartsWith(s, prefix)) return false;
            out = s.substr(wcslen(prefix));
            return true;
        };
        std::wstring pid;
        if (IEquals(s, L"/S") || IEquals(s, L"/SILENT") || IEquals(s, L"/VERYSILENT") || IEquals(s, L"/QUIET")) a.silent = true;
        else if (IEquals(s, L"/NORUN")) a.noRun = true;
        else if (IEquals(s, L"/NATIVEUI")) a.nativeUi = true;
        else if (IEquals(s, L"/WEBDEVTOOLS")) a.webDevTools = true;
        else if (IEquals(s, L"/CONFIRMED")) a.confirmed = true;
        else if (IEquals(s, L"/P")) a.silent = true;  // NSIS "passive" (no prompts)
        else if (IEquals(s, L"/?") || IEquals(s, L"/HELP") || IEquals(s, L"-h") || IEquals(s, L"--help")) a.help = true;
        else if (value(L"/DIR=", a.dir) || value(L"/D=", a.dir)) {}
        else if (value(L"/LOG=", a.log)) {}
        else if (value(L"/UNINSTALLDIR=", a.uninstallDir)) {}
        else if (value(L"/WAITPID=", pid)) a.waitPid = wcstoul(pid.c_str(), nullptr, 10);
    }
    LocalFree(argv);
    // NSIS convention: `_?=<dir>` is last, unquoted, and may contain spaces.
    std::wstring raw = GetCommandLineW();
    size_t at = raw.find(L" _?=");
    if (at != std::wstring::npos) {
        a.inPlaceDir = Trim(raw.substr(at + 4));
        if (a.inPlaceDir.size() > 1 && a.inPlaceDir.front() == L'"' && a.inPlaceDir.back() == L'"')
            a.inPlaceDir = a.inPlaceDir.substr(1, a.inPlaceDir.size() - 2);
        while (a.inPlaceDir.size() > 3 && a.inPlaceDir.back() == L'\\') a.inPlaceDir.pop_back();
    }
    return a;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    g.inst = inst;
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
    g.exePath = self;
    g.exeDir = ParentDir(g.exePath);

    const BYTE* data; DWORD size;
    if (!GetRes(kResConfig, data, size)) {
        MessageBoxW(nullptr, L"This is the setup runtime used by SetupBuilder.\n\n"
                             L"Build an installer with:  SetupBuilder.exe <project.setup>",
                    L"Setup", MB_OK | MB_ICONINFORMATION);
        return 1;
    }
    cfg.Deserialize(DecodeText(data, size));
    g.appName = cfg.Get(L"AppName", L"Application");
    g.appVersion = cfg.Get(L"AppVersion", L"1.0");
    g.admin = cfg.GetBool(L"Admin");
    g.elevated = IsProcessElevated();
    std::wstring color = cfg.Get(L"WizardColor");
    if (color.size() == 7 && color[0] == L'#') {
        unsigned long c = wcstoul(color.c_str() + 1, nullptr, 16);
        g.wizColor = RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
    }

    Args a = ParseArgs();
    g.silent = a.silent;
    g.noRun = a.noRun;
    InitializeCriticalSection(&g_logCs);
    if (!a.log.empty()) {
        g_log = CreateFileW(a.log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
        Log(L"Setup started: " + g.appName + L" " + g.appVersion + (g.elevated ? L" (elevated)" : L""));
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    int rc;
    PayloadInfo payload;
    if (IEquals(cfg.Get(L"Mode"), L"uninstall")) {
        rc = RunUninstaller(a);
    } else if (!OpenPayload(payload)) {
        Log(payload.error);
        if (!g.silent) MessageBoxW(nullptr, payload.error.c_str(), (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONERROR);
        rc = 1;
    } else if (a.help) {
        MessageBoxW(nullptr,
                    L"Usage: setup.exe [options]\n\n"
                    L"/S, /SILENT, /VERYSILENT\tInstall without any user interface\n"
                    L"/DIR=\"path\"\t\tInstall to the given folder\n"
                    L"/NORUN\t\t\tDo not run any post-install programs\n"
                    L"/LOG=\"file\"\t\tWrite a log of the installation\n"
                    L"/NATIVEUI\t\tUse the classic wizard instead of the web UI\n"
                    L"/WEBDEVTOOLS\t\tEnable developer tools in the web UI (F12)\n\n"
                    L"Exit codes: 0 success, 1 failed, 2 cancelled",
                    (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONINFORMATION);
        rc = 0;
    } else {
        HANDLE mutex = CreateMutexW(nullptr, TRUE, (L"Local\\SetupBuilder_" + g.appName).c_str());
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (!g.silent) MessageBoxW(nullptr, L"Setup is already running.", (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONWARNING);
            return 1;
        }
        g.requiredBytes = payload.footer.rawSize;
        CloseHandle(payload.file);
        payload.file = INVALID_HANDLE_VALUE;
        g.installDir = a.dir;
        if (g.installDir.empty() && RegisterInAppsList()) {  // upgrade: reuse the previous install folder
            std::wstring prev = Trim(ReadRegString(UninstallRoot(), UninstallSubkey(), L"InstallLocation"));
            if (prev.size() >= 2 && prev.front() == L'"' && prev.back() == L'"') prev = prev.substr(1, prev.size() - 2);  // NSIS quotes it
            if (!prev.empty() && IsDir(prev)) {
                g.installDir = prev;
                Log(L"Previous installation found: " + prev);
            }
        }
        if (g.installDir.empty()) g.installDir = ExpandConstants(cfg.Get(L"DefaultDirName"));

        bool fallback = cfg.GetBool(L"CustomUIFallback", true);
        if (g.silent) {
            rc = RunSilent();
        } else if (!HasWebUi() || (a.nativeUi && fallback)) {
            rc = RunWizard(show);
        } else {
            gw.devTools = a.webDevTools;
            if (!RunWebUi(rc)) {
                if (fallback) {
                    Log(L"Falling back to the classic wizard.");
                    rc = RunWizard(show);
                } else {
                    std::wstring m = L"This setup program could not display its user interface because " + gw.failReason +
                                     L".\n\nSetup requires the Microsoft Edge WebView2 Runtime. Would you like to download it now?";
                    if (MessageBoxW(nullptr, m.c_str(), (L"Setup - " + g.appName).c_str(), MB_YESNO | MB_ICONERROR) == IDYES)
                        ShellExecuteW(nullptr, L"open", kWebView2Download, nullptr, nullptr, SW_SHOWNORMAL);
                    rc = 1;
                }
            }
        }
        if (mutex) CloseHandle(mutex);
    }
    Log(L"Exit code: " + std::to_wstring(rc));
    if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
    CoUninitialize();
    return rc;
}
