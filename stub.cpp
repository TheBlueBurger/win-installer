// stub.cpp - installer runtime. SetupBuilder injects CONFIG, PAYLOAD, LICENSE,
// INFO, icon, manifest and version resources into a copy of this executable.
//
// The installer unpacks files, optionally creates .lnk shortcuts and an
// uninstall.exe + uninstall.dat in the application folder, runs the
// configured programs and (unless CreateUninstallRegKey=no) registers the
// app in Settings > Apps via the standard Uninstall registry key. It also
// writes the project's [Registry], [Associations] and AddToPath entries.
//
// Without a PAYLOAD resource the same executable acts as the uninstaller.
#include "common.h"
#include "condition.h"
#include <commctrl.h>
#include <richedit.h>
#include <richole.h>
#include <tom.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <shldisp.h>
#include <compressapi.h>
#include <shlwapi.h>
#include <sddl.h>
#include <aclapi.h>
#include <psapi.h>
#include <wrl/client.h>
#include <restartmanager.h>
#ifndef SB_NO_DECODER  // the LZMA2 decoder (Compression=lzma2); see build.cmd
#include "lzmatools.h"
#endif
#ifndef SB_NO_WEBUI  // stub_lite.cpp builds this file without the web UI (no WebView2 code)
#include <wrl.h>
#include <WebView2.h>
#include <dwmapi.h>
#endif
#include <algorithm>
#include <memory>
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
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "rstrtmgr.lib")
// DLLs that are not KnownDLLs are delay-loaded (see build.cmd), so that
// wWinMain can restrict the DLL search to System32 before any of them load.
// Otherwise a DLL planted next to the setup (in Downloads, say) would run in it.
#pragma comment(lib, "delayimp.lib")
#ifndef SB_NO_WEBUI
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "WebView2LoaderStatic.lib")
#endif

using namespace sp;
using Microsoft::WRL::ComPtr;

static const DWORD kWaitPidTimeoutMs = 60000;  // installer /WAITPID
static const int kExitNotInstalled = 3;        // installer /UPDATE with nothing installed
static const int kExitNewerInstalled = 4;      // a newer version is installed (silent, without /ALLOWDOWNGRADE)
static const int kClientW = 500;
static const int kClientH = 390;
static const int kHeaderH = 58;
static const int kSideW = 164;

enum Page { PG_WELCOME, PG_LICENSE, PG_INFO, PG_DIR, PG_COMPONENTS, PG_TASKS, PG_READY, PG_INSTALL, PG_FINISH };

enum {
    IDC_BACK = 100, IDC_BROWSE, IDC_DIR, IDC_PROGRESS, IDC_STATUS, IDC_FILE,
    IDC_LICENSE, IDC_ACCEPT, IDC_DECLINE, IDC_INFO, IDC_MEMO, IDC_COMPONENTS,
    IDC_TASK0 = 200, IDC_RUN0 = 300
};

enum { WM_APP_PROGRESS = WM_APP + 1, WM_APP_STATUS, WM_APP_FILE, WM_APP_NORETURN, WM_APP_DONE };
enum { RESULT_OK = 0, RESULT_CANCELLED = 1, RESULT_FAILED = 2 };

static Config cfg;

struct InstallState {
    std::wstring dir;
    std::vector<bool> shortcutSelected;
    bool untouched = false;  // cancelled before any file was written, so install() may be called again
    std::vector<std::wstring> createdFiles, createdDirs;  // for rollback
    std::vector<std::wstring> installedFiles;              // for uninstall.dat
    std::set<std::wstring> uninstallDirs;                  // for uninstall.dat
    // Update support: files this setup replaces are moved to backupDir first, so
    // a failed or cancelled update can put them back (see BackupBeforeWrite).
    struct Backup { std::wstring original, saved; DWORD attrs; };
    std::vector<Backup> backups;
    std::wstring backupDir;
    std::set<std::wstring> touched;                        // lower-case paths this setup wrote
    // Files and folders a previous version installed that this one does not;
    // removed once the update can no longer be rolled back.
    std::vector<std::wstring> obsoleteFiles, obsoleteDirs;
    // Lower-case paths of files and shortcuts that belong to components that are
    // not selected; removed if a previous installation had them.
    std::set<std::wstring> deselected;
    std::vector<std::pair<wchar_t, std::wstring>> oldLog;      // uninstall.dat of the installation being updated
    std::vector<std::pair<wchar_t, std::wstring>> logEntries;  // uninstall.dat as written
    bool logDirty = false;                                     // logEntries changed after writing
    std::vector<std::wstring> warnings;
    std::wstring error;
    // False when an all-users install took over a folder that users could change:
    // its uninstall.dat may have been edited, so only records inside the folder are kept.
    bool oldLogTrusted = true;
};

static struct {
    HINSTANCE inst;
    HWND wnd, back, next, cancel, dir, browse, status, file, progress, license, accept, decline, info, memo;
    std::vector<HWND> taskChecks;  std::vector<size_t> taskShortcut;
    std::vector<HWND> runChecks;   std::vector<size_t> runEntry;
    HFONT font, bold, title;
    HICON iconBig, iconSmall, iconPanel;
    COLORREF wizColor = RGB(0, 90, 180);
    UINT dpi = 96;
    std::vector<int> pages;
    int pageIdx = 0;
    bool installing = false, success = false, marquee = false;
    bool silent = false, noRun = false, elevated = false;
    bool admin = false;  // installing for all users (decided at startup; see ChooseScope)
    std::wstring installDir, appName, appVersion, exePath, exeDir;
    std::wstring tmpDir;  // {tmp}: private temporary folder, created on first use, deleted at exit
    std::wstring prevDir;  // where the app is installed now (Settings > Apps entry), if it is
    std::wstring prevVersion;  // its DisplayVersion there (may be empty)
    bool passive = false;         // /P rather than /S (silent is set for both)
    bool updateOnly = false;      // /UPDATE
    bool canSwitchScope = false;  // the page may ask who to install for (CustomUIAsksScope)
    std::wstring pageState;       // JSON the page passed to setup.switchScope()
    std::vector<char> runOffered;  // [Run] postinstall entries offered after installing (Components + Check:)
    ULONGLONG requiredBytes = 0, payloadBytes = 0;  // requiredBytes: for the selected components
    std::map<std::wstring, bool> compSel;  // [Components] name -> selected
    std::set<std::wstring> compInstalled;  // components the existing installation has
    std::wstring compUnknownDir;           // the folder whose uninstall.dat could not be read for them
    HWND comps = nullptr;                  // Select Components list (classic wizard)
    bool compsLoading = false;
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

// The same as a folder to start a program in: "D:\" for "D:\app.exe". Without
// the backslash, "D:" means whatever folder is current on that drive.
static std::wstring FolderOf(const std::wstring& p) {
    std::wstring d = ParentDir(p);
    return d.size() == 2 && d[1] == L':' ? d + L"\\" : d;
}

// "C:\App" + "x" -> "C:\App\x", and "D:\" + "x" -> "D:\x": an app can be installed
// in a drive root, the only folder whose path ends with a backslash.
static std::wstring PathIn(const std::wstring& dir, const std::wstring& name) {
    return dir + (!dir.empty() && dir.back() == L'\\' ? L"" : L"\\") + name;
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

// CONFIG, LICENSE and INFO: raw text, or kTextMagic + compressed text (see common.h).
static bool GetTextRes(const wchar_t* name, std::vector<BYTE>& out) {
    const BYTE* d; DWORD n;
    if (!GetRes(name, d, n)) return false;
    if (n < sizeof(UiHeader) || memcmp(d, kTextMagic, 4) != 0) {
        out.assign(d, d + n);
        return true;
    }
    const UiHeader* h = (const UiHeader*)d;
    if (!h->algorithm || !h->rawSize || h->rawSize > kMaxTextSize) return false;
    DECOMPRESSOR_HANDLE dh = nullptr;
    if (!CreateDecompressor(h->algorithm, nullptr, &dh)) return false;
    out.resize((size_t)h->rawSize);
    SIZE_T got = 0;
    bool ok = Decompress(dh, d + sizeof(UiHeader), n - sizeof(UiHeader), out.data(), out.size(), &got) && got == out.size();
    CloseDecompressor(dh);
    if (!ok) out.clear();
    return ok;
}

// A WEBUI resource's files as one blob (see common.h).
static bool UnpackUiRes(const BYTE* d, size_t n, std::vector<BYTE>& raw) {
    const UiHeader* h = (const UiHeader*)d;
    if (n < sizeof(UiHeader) || memcmp(h->magic, kUiMagic, 4) != 0 || h->rawSize > kMaxUiSize) return false;
    if (!h->algorithm) {
        raw.assign(d + sizeof(UiHeader), d + n);
        return true;
    }
    DECOMPRESSOR_HANDLE dh = nullptr;
    if (!CreateDecompressor(h->algorithm, nullptr, &dh)) return false;
    raw.resize((size_t)h->rawSize);
    SIZE_T got = 0;
    bool ok = Decompress(dh, d + sizeof(UiHeader), n - sizeof(UiHeader), raw.data(), raw.size(), &got) && got == raw.size();
    CloseDecompressor(dh);
    return ok;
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

// ---- Private temporary folders ------------------------------------------------
// %TEMP% belongs to the user, so programs running without administrator rights
// can change anything in it. An elevated setup that wrote a file there and then
// ran it (a prerequisite in {tmp}, the uninstaller's temporary copy) could have
// it swapped first. So each temporary folder setup uses is new, and when setup
// runs elevated only SYSTEM and Administrators can change it. A handle without
// FILE_SHARE_DELETE stays open until the folder is deleted, so the folder itself
// cannot be renamed and replaced either.
static std::map<std::wstring, HANDLE> g_privateDirs;  // lower-case path -> handle

// Guards g_privateDirs and the creation of {tmp}: the install thread and the
// web UI thread may both use them. A critical section, as it is entered again
// from the same thread ({tmp} -> PrivateTempDir).
static CRITICAL_SECTION& PrivateDirsLock() {
    struct Lock {
        CRITICAL_SECTION cs;
        Lock() { InitializeCriticalSection(&cs); }
    };
    static Lock lock;
    return lock.cs;
}

static bool OwnedByAdmins(HANDLE h) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS)
        return false;
    bool ok = owner && (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) || IsWellKnownSid(owner, WinLocalSystemSid));
    LocalFree(sd);
    return ok;
}

// Opens a folder so that it cannot be renamed or deleted while the handle is
// open. Fails for reparse points (junctions, symbolic links) and, when
// adminOwned is set, for folders not owned by Administrators or SYSTEM.
static HANDLE LockDir(const std::wstring& path, bool adminOwned) {
    HANDLE h = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return h;
    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(h, &fi) || !(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || (adminOwned && !OwnedByAdmins(h))) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static bool CannotBeReplaced(const std::wstring& dir);

// Where private temporary folders go, with a trailing backslash. Elevated,
// that is the Windows temp folder, not the user's %TEMP%: users may create
// folders there, but not rename or delete other people's, so a folder setup
// made there stays where it is even after setup closed its handle (the
// uninstaller's copy deletes itself a moment after it exits). The user's
// %TEMP% (and the TMP variable, which the user can set) is used otherwise.
static std::wstring TempBase() {
    static std::wstring base;
    if (!base.empty()) return base;
    wchar_t buf[MAX_PATH];
    if (g.elevated && GetWindowsDirectoryW(buf, MAX_PATH)) {
        std::wstring win = std::wstring(buf) + L"\\Temp";
        if (CannotBeReplaced(win)) base = win + L"\\";
    }
    if (base.empty()) {
        DWORD l = GetTempPathW(MAX_PATH, buf);
        if (l && l < MAX_PATH) base.assign(buf, l);
    }
    return base;
}

// An ACE giving the user this process runs as full access, or "".
static std::wstring CurrentUserAce() {
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return L"";
    BYTE buf[256];
    DWORD n = 0;
    LPWSTR sid = nullptr;
    std::wstring ace;
    if (GetTokenInformation(t, TokenUser, buf, sizeof(buf), &n) && ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid)) {
        ace = std::wstring(L"(A;OICI;FA;;;") + sid + L")";
        LocalFree(sid);
    }
    CloseHandle(t);
    return ace;
}

// Creates "<TempBase><prefix><pid>-<n>". Returns an empty string on failure.
// Elevated, only administrators can open it. With userToo, so can the user
// without administrator rights: what is inside must then not be trusted.
static std::wstring PrivateTempDir(const wchar_t* prefix, bool userToo = false) {
    std::wstring tempBase = TempBase();
    if (tempBase.empty()) return L"";
    PSECURITY_DESCRIPTOR sd = nullptr;
    std::wstring sddl = L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)" + (userToo ? CurrentUserAce() : L"");
    if (g.elevated && !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return L"";
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    std::wstring result;
    ULONGLONG seed = GetTickCount64();
    for (int attempt = 0; attempt < 50 && result.empty(); ++attempt) {
        std::wstring t = tempBase + prefix + std::to_wstring(GetCurrentProcessId()) + L"-" +
                         std::to_wstring((seed + attempt * 7919) & 0xFFFFFF);
        if (!CreateDirectoryW(t.c_str(), sd ? &sa : nullptr)) continue;  // taken: try another name
        HANDLE h = LockDir(t, sd != nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;  // replaced before it could be opened
        EnterCriticalSection(&PrivateDirsLock());
        g_privateDirs[Lower(t)] = h;
        LeaveCriticalSection(&PrivateDirsLock());
        result = t;
    }
    LocalFree(sd);
    return result;
}

// ---- Folders that must not change while setup works in them ---------------------
// A file or folder is opened and held without FILE_SHARE_DELETE: while the
// handle is open, nobody can rename or delete it, so it cannot be swapped for
// a link either. The handle tells whether it already is a link. It needs real
// access (FILE_LIST_DIRECTORY): sharing is not enforced for a handle that may
// only read attributes, which would not block a rename.
struct LockedDir {
    HANDLE h = INVALID_HANDLE_VALUE;
    bool link = false, dir = false;
    explicit LockedDir(const std::wstring& path) {
        h = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION bi;
        if (h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &bi)) {
            link = (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            dir = (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }
    }
    ~LockedDir() { Release(); }
    void Release() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
    LockedDir(const LockedDir&) = delete;
    LockedDir& operator=(const LockedDir&) = delete;
};

static std::wstring CanonicalPath(const std::wstring& p);

// Elevated setups and uninstallers write and delete in folders that users may
// be able to change (ProgramData, the parent of an older all-users {app}).
// Before working in a folder, g_guard locks it and every folder above it (up
// to the volume root) and refuses if any of them is a link or junction: an
// elevated write or delete can then never be redirected somewhere else. The
// locks stay until ReleaseAll, before folders are removed.
struct PathGuard {
    std::map<std::wstring, std::unique_ptr<LockedDir>> held;  // lower-case path
    std::wstring why;  // the link or folder that made Lock fail

    bool Lock(const std::wstring& dir) {
        std::wstring c = CanonicalPath(dir);
        if (c.size() < 3) { why = dir; return false; }
        size_t start;  // first separator after the volume root
        if (IStartsWith(c, L"\\\\")) {  // \\server\share\...
            size_t a = c.find(L'\\', 2);
            start = a == std::wstring::npos ? std::wstring::npos : c.find(L'\\', a + 1);
            if (start == std::wstring::npos) return true;
        } else {
            start = 2;  // "c:\"
        }
        for (size_t i = start + 1; i <= c.size(); ++i) {
            if (i != c.size() && c[i] != L'\\') continue;
            std::wstring part = c.substr(0, i);
            auto it = held.find(part);
            if (it == held.end()) it = held.emplace(part, std::make_unique<LockedDir>(part)).first;
            const LockedDir& l = *it->second;
            if (!l.ok() || l.link || !l.dir) {
                why = part;
                held.erase(it);
                return false;
            }
        }
        return true;
    }
    void ReleaseAll() { held.clear(); }
};
static PathGuard g_guard;

// Elevated: lock the folder that contains `path` (see PathGuard). Without
// administrator rights there is nothing to protect against: whoever could
// swap a folder could change the files directly.
static bool GuardParent(const std::wstring& path, std::wstring* err = nullptr) {
    if (!g.elevated || g_guard.Lock(ParentDir(path))) return true;
    Log(L"Refused, a folder on the way is a link or could not be locked: " + g_guard.why + L" (for " + path + L")");
    if (err)
        *err = L"The folder\n" + g_guard.why + L"\nis a link to another place, or could not be locked. Setup does not write to or delete "
               L"from it with administrator rights:\n" + path;
    return false;
}

// Closes the handle that keeps a PrivateTempDir folder in place, so it can be deleted.
static void UnlockPrivateDir(const std::wstring& path) {
    EnterCriticalSection(&PrivateDirsLock());
    auto it = g_privateDirs.find(Lower(path));
    if (it != g_privateDirs.end()) {
        CloseHandle(it->second);
        g_privateDirs.erase(it);
    }
    LeaveCriticalSection(&PrivateDirsLock());
}

// ---- Folders that only administrators can change -------------------------------
// Owner Administrators; SYSTEM and Administrators full control; users (and app
// packages) read and run. The same protection Program Files has.
static const wchar_t kAdminDirSddl[] = L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)(A;OICI;0x1200a9;;;AC)";

static bool IsAdminSid(PSID s) {
    if (IsWellKnownSid(s, WinBuiltinAdministratorsSid) || IsWellKnownSid(s, WinLocalSystemSid)) return true;
    LPWSTR str = nullptr;  // TrustedInstaller (owns Program Files)
    bool ti = ConvertSidToStringSidW(s, &str) && !wcscmp(str, L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464");
    LocalFree(str);
    return ti;
}

// True when only Administrators, SYSTEM and TrustedInstaller can change `path`:
// one of them owns it, and no entry allows anyone else to add, write, delete or
// change permissions. Entries this does not understand count as unsafe.
// True when one of Administrators, SYSTEM and TrustedInstaller owns `path` and
// no entry of its DACL grants anyone else any of `mask`. Entries this does not
// understand count as granting it; so does a missing DACL (FAT drives).
static bool OnlyAdminsMay(const std::wstring& path, ACCESS_MASK mask) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                              nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS)
        return false;
    bool ok = owner && IsAdminSid(owner) && dacl;
    for (DWORD i = 0; ok && i < dacl->AceCount; ++i) {
        ACE_HEADER* h = nullptr;
        if (!GetAce(dacl, i, (void**)&h)) { ok = false; break; }
        if (h->AceFlags & INHERIT_ONLY_ACE) continue;  // applies to children only
        if (h->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            auto* ace = (ACCESS_ALLOWED_ACE*)h;
            PSID sid = &ace->SidStart;
            if ((ace->Mask & mask) && !IsAdminSid(sid) && !IsWellKnownSid(sid, WinCreatorOwnerSid)) ok = false;
        } else if (h->AceType == ACCESS_ALLOWED_OBJECT_ACE_TYPE || h->AceType == ACCESS_ALLOWED_CALLBACK_ACE_TYPE ||
                   h->AceType == ACCESS_ALLOWED_CALLBACK_OBJECT_ACE_TYPE) {
            ok = false;
        }
    }
    LocalFree(sd);
    return ok;
}

// True when only Administrators, SYSTEM and TrustedInstaller can change `path`:
// one of them owns it, and no entry allows anyone else to add, write, delete or
// change permissions.
static bool IsAdminOnly(const std::wstring& path) {
    return OnlyAdminsMay(path, FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER |
                                   GENERIC_WRITE | GENERIC_ALL);
}

// True when users without administrator rights cannot rename, delete or
// replace the folder `dir` (they may still be allowed to add to it): it is no
// link, they may not delete it or change its permissions, and its parent does
// not let them delete what it contains.
static bool CannotBeReplaced(const std::wstring& dir) {
    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    if (!OnlyAdminsMay(dir, DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_ALL)) return false;
    std::wstring parent = ParentDir(dir);
    if (parent.size() == 2 && parent[1] == L':') parent += L'\\';  // "C:" -> "C:\"
    return !parent.empty() && OnlyAdminsMay(parent, FILE_DELETE_CHILD | WRITE_DAC | WRITE_OWNER | GENERIC_ALL);
}

// "C:\A\B\C" -> {"C:\A", "C:\A\B", "C:\A\B\C"}: every folder from the top down
// to `dir`, without the volume root. Empty for network paths and invalid ones.
static std::vector<std::wstring> FolderChain(const std::wstring& dir) {
    std::vector<std::wstring> out;
    if (dir.size() < 4 || !iswalpha(dir[0]) || dir[1] != L':' || dir[2] != L'\\') return out;
    for (size_t i = 3; i <= dir.size(); ++i)
        if ((i == dir.size() || dir[i] == L'\\') && i > 3) out.push_back(dir.substr(0, i));
    return out;
}

// True when no folder from the volume root down to `dir` can be renamed or
// replaced by users without administrator rights (all of them must exist).
static bool ChainCannotBeReplaced(const std::wstring& dir) {
    auto chain = FolderChain(dir);
    if (chain.empty()) return false;
    for (auto& f : chain)
        if (!CannotBeReplaced(f)) return false;
    return true;
}

// "C:\App\..\Windows\x" -> "c:\windows\x". Empty for device paths (\\?\, \\.\).
// "D:" is the drive root here, not the current folder of that drive.
static std::wstring CanonicalPath(const std::wstring& p) {
    if (IStartsWith(p, L"\\\\?\\") || IStartsWith(p, L"\\\\.\\") || IStartsWith(p, L"\\??\\")) return L"";
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW((p.size() == 2 && p[1] == L':' ? p + L"\\" : p).c_str(), ARRAYSIZE(buf), buf, nullptr);
    if (!n || n >= ARRAYSIZE(buf)) return L"";
    std::wstring r = Lower(buf);
    while (r.size() > 3 && r.back() == L'\\') r.pop_back();
    return r;
}

// True when `path` is inside `dir` (after resolving "." and ".."), not `dir` itself.
static bool IsInside(const std::wstring& path, const std::wstring& dir) {
    std::wstring p = CanonicalPath(path), d = CanonicalPath(dir);
    if (p.empty() || d.empty()) return false;
    d = PathIn(d, L"");
    return p.size() > d.size() && p.compare(0, d.size(), d) == 0;
}

static std::wstring ConstantValue(const std::wstring& name) {
    std::wstring n = Lower(name);
    wchar_t buf[MAX_PATH];
    if (n == L"app") return g.installDir;
    if (n == L"src") return g.exeDir;
    if (n == L"tmp") {
        // Created on first use, which can be the install thread and the web UI
        // thread (setup.expand, exec) at the same time.
        EnterCriticalSection(&PrivateDirsLock());
        if (g.tmpDir.empty()) g.tmpDir = PrivateTempDir(L"setup-");
        std::wstring tmp = g.tmpDir;
        LeaveCriticalSection(&PrivateDirsLock());
        if (tmp.empty()) {
            // Never fall back to %TEMP% itself: files written there would be
            // exposed and never cleaned up. "<" makes every use of this path fail.
            Log(L"Unable to create a temporary folder for {tmp}");
            return L"<temporary folder unavailable>";
        }
        return tmp;
    }
    if (n == L"autopf") return KnownFolder(g.admin ? FOLDERID_ProgramFiles : FOLDERID_UserProgramFiles);
    if (n == L"autoappdata") return KnownFolder(g.admin ? FOLDERID_ProgramData : FOLDERID_RoamingAppData);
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
        std::wstring value = ConstantValue(s.substr(i + 1, close - i - 1));
        out += value;
        i = close;
        // {app}\x in a drive root is D:\x, not D:\\x
        if (!value.empty() && value.back() == L'\\' && i + 1 < s.size() && s[i + 1] == L'\\') ++i;
    }
    return out;
}

// ---- Components ---------------------------------------------------------------
static bool ComponentSelected(const std::wstring& name) {
    auto it = g.compSel.find(Lower(name));
    return it != g.compSel.end() && it->second;
}

// True when an entry's Components list is empty or names a selected component.
static bool ComponentsSelected(const std::wstring& list) {
    if (Trim(list).empty()) return true;
    for (auto& n : Words(list))
        if (ComponentSelected(n)) return true;
    return false;
}

// Bytes that hard links save with the current selection: files shared by
// several installed copies take space once.
static ULONGLONG SharedSavings() {
    ULONGLONG saved = 0;
    for (auto& h : cfg.shared) {
        size_t n = 0;
        for (auto& m : Split(h.members, L'|'))
            if (ComponentsSelected(m)) ++n;
        if (n > 1) saved += (n - 1) * _wcstoui64(h.size.c_str(), nullptr, 10);
    }
    return saved;
}

// Disk space for the selected components (files without a component always count).
static void UpdateRequiredBytes() {
    ULONGLONG skip = SharedSavings();
    // "a b=123|c=456": bytes per Components list. A file in "a b" counts while
    // either component is selected (per-component sizes would subtract it twice).
    std::wstring lists = cfg.Get(L"ComponentBytes");
    if (!lists.empty())
        for (auto& item : Split(lists, L'|')) {
            size_t eq = item.rfind(L'=');
            if (eq != std::wstring::npos && !ComponentsSelected(item.substr(0, eq)))
                skip += _wcstoui64(item.c_str() + eq + 1, nullptr, 10);
        }
    g.requiredBytes = g.payloadBytes > skip ? g.payloadBytes - skip : 0;
}

static std::wstring ComponentsSummary() {
    std::wstring s;
    for (auto& c : cfg.components)
        if (ComponentSelected(c.name)) s += (s.empty() ? L"" : L", ") + c.name;
    return s;
}

// ---- Check: expressions (condition.h) ---------------------------------------
static bool WindowsVersion(DWORD v[4]) {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    auto fn = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW vi = {sizeof(vi)};
    if (!fn || fn(&vi) != 0) return false;
    v[0] = vi.dwMajorVersion; v[1] = vi.dwMinorVersion; v[2] = vi.dwBuildNumber; v[3] = 0;
    return true;
}

static bool FileVersion(const std::wstring& path, DWORD v[4]) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return false;
    std::vector<BYTE> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || !fi)
        return false;
    v[0] = HIWORD(fi->dwFileVersionMS); v[1] = LOWORD(fi->dwFileVersionMS);
    v[2] = HIWORD(fi->dwFileVersionLS); v[3] = LOWORD(fi->dwFileVersionLS);
    return true;
}

static bool OpenRegPath(const std::wstring& path, HKEY& k) {
    HKEY root; std::wstring sub; REGSAM view;
    if (!ParseRegPath(ExpandConstants(path), root, sub, view)) return false;
    return RegOpenKeyExW(root, sub.c_str(), 0, KEY_QUERY_VALUE | view, &k) == ERROR_SUCCESS;
}

static int CheckFunction(const std::wstring& name, const std::vector<std::wstring>& a, std::wstring& err) {
    if (name == L"fileexists") { DWORD at = GetFileAttributesW(ExpandConstants(a[0]).c_str()); return at != INVALID_FILE_ATTRIBUTES && !(at & FILE_ATTRIBUTE_DIRECTORY); }
    if (name == L"direxists") return IsDir(ExpandConstants(a[0]));
    if (name == L"isadmin") return g.elevated;
    if (name == L"allusers") return g.admin;
    if (name == L"currentuser") return !g.admin;
    if (name == L"silent") return g.silent;
    if (name == L"component") return ComponentSelected(a[0]);
    if (name == L"minversion" || name == L"fileversionatleast") {
        DWORD want[4], have[4];
        if (!ParseVersion(a[name == L"minversion" ? 0 : 1], want)) { err = name + L": invalid version"; return -1; }
        bool ok = name == L"minversion" ? WindowsVersion(have) : FileVersion(ExpandConstants(a[0]), have);
        return ok && CompareVersion(have, want) >= 0;
    }
    HKEY k;
    if (!OpenRegPath(a[0], k)) return 0;
    int r = 1;
    if (name == L"regvalueexists") {
        r = RegQueryValueExW(k, a[1].c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    } else if (name == L"regdwordatleast") {
        DWORD v = 0, size = sizeof(v), type = 0;
        r = RegQueryValueExW(k, a[1].c_str(), nullptr, &type, (BYTE*)&v, &size) == ERROR_SUCCESS && type == REG_DWORD &&
            v >= (DWORD)ParseNumber(a[2]);
    }
    RegCloseKey(k);
    return r;
}

// True when an entry's Check: expression allows it (empty = always).
static bool CheckPasses(const std::wstring& expr, const std::wstring& what) {
    if (Trim(expr).empty()) return true;
    std::wstring err;
    int r = EvalCondition(expr, CheckFunction, err);
    if (r < 0) Log(L"Check failed to evaluate for " + what + L": " + err);
    else if (!r) Log(L"Skipped (Check is false): " + what);
    return r == 1;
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

// True when this process has the full token of a UAC administrator, that is,
// the user normally runs with a limited token and approved elevation.
static bool HasLimitedToken() {
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD n = 0;
    bool full = GetTokenInformation(t, TokenElevationType, &type, sizeof(type), &n) && type == TokenElevationTypeFull;
    CloseHandle(t);
    return full;
}

// Starts a program with the desktop shell's (Explorer's) token, that is, as the
// signed-in user without administrator rights. Returns the process handle.
static HANDLE StartAsShellUser(const std::wstring& exe, std::wstring cmdline, const std::wstring& dir) {
    HWND shell = GetShellWindow();
    DWORD pid = 0;
    if (!shell || !GetWindowThreadProcessId(shell, &pid) || !pid) return nullptr;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return nullptr;
    HANDLE tok = nullptr, dup = nullptr;
    BOOL ok = OpenProcessToken(proc, TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &tok);
    CloseHandle(proc);
    if (!ok) return nullptr;
    ok = DuplicateTokenEx(tok, TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                          nullptr, SecurityImpersonation, TokenPrimary, &dup);
    CloseHandle(tok);
    if (!ok) return nullptr;
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    ok = CreateProcessWithTokenW(dup, 0, exe.c_str(), cmdline.data(), 0, nullptr, dir.empty() ? nullptr : dir.c_str(), &si, &pi);
    CloseHandle(dup);
    if (!ok) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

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
    if (dir.empty()) dir = file.find(L'\\') != std::wstring::npos ? FolderOf(file) : g.installDir;
    int show = HasFlag(e.flags, L"hidewindow") ? SW_HIDE : SW_SHOWNORMAL;
    Log(L"Executing: \"" + file + L"\" " + params);

    // The folder setup was started from ({src}, often Downloads) can usually be
    // changed by the user. Elevated, a program from there (or a bare name looked
    // up in it as the working folder) could have been swapped: not started.
    if (g.elevated && !(asOriginalUser && !wait)) {
        bool fromSrc = IsInside(file, g.exeDir) || CanonicalPath(dir) == CanonicalPath(g.exeDir) || IsInside(dir, g.exeDir);
        if (fromSrc && !(IsAdminOnly(g.exeDir) && ChainCannotBeReplaced(g.exeDir))) {
            err = L"Not started with administrator rights, because users can change the folder it is in:\n" + file;
            Log(L"Not started: " + g.exeDir + L" can be changed by users");
            return false;
        }
    }

    if (asOriginalUser && g.elevated && !wait) {
        if (ShellExecuteAsUser(file, params, dir, show)) return true;
        // Never fall back to administrator rights when the user normally runs
        // without them (UAC). Without a limited token (UAC off, SYSTEM) there is
        // nothing to drop.
        if (HasLimitedToken()) {
            err = L"Unable to start without administrator rights:\n" + file;
            Log(L"Could not start as the original user; not started.");
            return false;
        }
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

// Opens an http(s) or mailto link in the default browser or mail program, as the
// signed-in user: a browser started by an elevated setup would run elevated too.
static bool OpenLink(std::wstring url, HWND owner) {
    url = Trim(url);
    if (url.size() >= 2 && url.front() == L'"' && url.back() == L'"') url = url.substr(1, url.size() - 2);
    if (!IStartsWith(url, L"https://") && !IStartsWith(url, L"http://") && !IStartsWith(url, L"mailto:")) {
        Log(L"Link not opened (only http, https and mailto links are): " + url);
        return false;
    }
    if (g.elevated && HasLimitedToken()) {
        if (ShellExecuteAsUser(url, L"", L"", SW_SHOWNORMAL)) return true;
        Log(L"Could not open the link without administrator rights: " + url);
        return false;
    }
    return (INT_PTR)ShellExecuteW(owner, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
}

// The target of a link the user clicked in the license or information text.
// For a link with a friendly name ("Privacy policy") that is the URL of its
// HYPERLINK field, which only the Text Object Model returns; otherwise the text.
static std::wstring RichEditLinkUrl(HWND edit, CHARRANGE r) {
    static const IID kIID_ITextDocument = {0x8CC497C0, 0xA1DF, 0x11CE, {0x80, 0x98, 0x00, 0xAA, 0x00, 0x47, 0xBE, 0x5D}};
    static const IID kIID_ITextRange2 = {0xC241F5E2, 0x7206, 0x11D8, {0xA2, 0xC7, 0x00, 0xA0, 0xD1, 0xD6, 0xC6, 0xB3}};
    ComPtr<IUnknown> ole;
    ComPtr<ITextDocument> doc;
    ComPtr<ITextRange> range;
    ComPtr<ITextRange2> range2;
    if (SendMessageW(edit, EM_GETOLEINTERFACE, 0, (LPARAM)ole.GetAddressOf()) && ole &&
        SUCCEEDED(ole->QueryInterface(kIID_ITextDocument, (void**)doc.GetAddressOf())) &&
        SUCCEEDED(doc->Range(r.cpMin, r.cpMax, &range)) &&
        SUCCEEDED(range->QueryInterface(kIID_ITextRange2, (void**)range2.GetAddressOf()))) {
        BSTR url = nullptr;
        if (SUCCEEDED(range2->GetURL(&url)) && url) {
            std::wstring u = url;
            SysFreeString(url);
            if (!Trim(u).empty()) return u;
        }
    }
    std::wstring text(r.cpMax > r.cpMin ? r.cpMax - r.cpMin + 1 : 1, L'\0');
    TEXTRANGEW tr = {r, text.data()};
    SendMessageW(edit, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
    return text.c_str();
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

// A virus scanner, the search indexer or Explorer often has a file open for a
// moment, above all one written just before. So an error that may be such a
// lock is retried for up to 3 seconds before anyone is asked or setup fails.
static bool WaitForBriefLock(int& tries) {
    if (tries >= 30 || g_cancel) return false;
    ++tries;
    Sleep(100);
    return true;
}

// disposition OPEN_EXISTING only checks that nothing else is using the file.
static HANDLE OpenForWrite(const std::wstring& path, std::wstring& err, DWORD disposition = CREATE_ALWAYS) {
    for (int tries = 0;;) {
        DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD e = GetLastError();
        bool inUse = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_USER_MAPPED_FILE ||
                     (e == ERROR_ACCESS_DENIED && attrs != INVALID_FILE_ATTRIBUTES);
        if (inUse && WaitForBriefLock(tries)) continue;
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

static const wchar_t kBackupPrefix[] = L"_setup_backup.";

// Call before every file this setup writes. The first time a path that already
// exists is written, the existing file is moved into a hidden backup folder in
// the install folder (same volume, so this is a rename), from which Rollback
// restores it. Returns false (with err set) when the file is in use or cannot
// be moved.
static bool BackupBeforeWrite(InstallState& st, const std::wstring& path, std::wstring& err) {
    if (!st.touched.insert(Lower(path)).second) return true;  // already saved, or created by this setup
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return true;
    // Same in-use check (and Retry prompt) as overwriting it directly.
    HANDLE h = OpenForWrite(path, err, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    if (st.backupDir.empty()) {
        std::wstring dir = PathIn(st.dir, kBackupPrefix) + std::to_wstring(GetCurrentProcessId());
        DWORD e;
        if (!EnsureDir(dir, nullptr, e)) {
            err = L"Unable to create the folder:\n" + dir + L"\n\n" + ErrText(e);
            return false;
        }
        SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_HIDDEN);
        st.backupDir = dir;
    }
    std::wstring saved = st.backupDir + L"\\" + std::to_wstring(st.backups.size());
    for (int tries = 0; !MoveFileExW(path.c_str(), saved.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING);) {
        DWORD e = GetLastError();
        if ((e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED) && WaitForBriefLock(tries)) continue;
        SetFileAttributesW(path.c_str(), attrs);
        err = L"An error occurred while trying to replace the existing file:\n" + path + L"\n\n" + ErrText(e);
        return false;
    }
    st.backups.push_back({path, saved, attrs});
    return true;
}

// Puts the file saved last back, when what should replace it could not be made
// and setup goes on without it.
static bool RestoreLastBackup(InstallState& st) {
    auto& b = st.backups.back();
    for (int tries = 0; !MoveFileExW(b.saved.c_str(), b.original.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING);) {
        DWORD e = GetLastError();
        if ((e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED) && WaitForBriefLock(tries)) continue;
        Log(L"Could not restore " + b.original + L": " + ErrText(e));
        return false;
    }
    SetFileAttributesW(b.original.c_str(), b.attrs);
    st.backups.pop_back();
    if (st.backups.empty()) {  // or the empty folder would stay: FinishUpdate looks only at the backups
        RemoveDirectoryW(st.backupDir.c_str());
        st.backupDir.clear();
    }
    return true;
}

// Deletes a file now, or at the next restart if it is still in use.
static bool DeleteFileOrLater(const std::wstring& path) {
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    for (int k = 0; k < 5; ++k) {
        if (DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        Sleep(200);
    }
    MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return false;
}

// Removes backup folders left by setups that crashed or were killed.
static void RemoveStaleBackups(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\" + kBackupPrefix + L"*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        DWORD pid = wcstoul(fd.cFileName + wcslen(kBackupPrefix), nullptr, 10);
        if (HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            DWORD alive = WaitForSingleObject(p, 0);
            CloseHandle(p);
            if (alive == WAIT_TIMEOUT) continue;
        }
        std::wstring sub = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {  // not ours: never look inside
            RemoveDirectoryW(sub.c_str());
            continue;
        }
        WIN32_FIND_DATAW fd2;
        HANDLE f2 = FindFirstFileW((sub + L"\\*").c_str(), &fd2);
        if (f2 != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileOrLater(sub + L"\\" + fd2.cFileName);
            } while (FindNextFileW(f2, &fd2));
            FindClose(f2);
        }
        if (RemoveDirectoryW(sub.c_str())) Log(L"Removed stale backup folder: " + sub);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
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
                    if (!WriteData(p, take)) return false;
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

    bool WriteOut(const BYTE* p, size_t n) {
        DWORD put = 0;
        if (WriteFile(out_, p, (DWORD)n, &put, nullptr) && put == n) return true;
        st_.error = L"An error occurred while writing the file:\n" + curPath_ + L"\n\n" + ErrText(GetLastError());
        return false;
    }

    // File content; the part named by SB.x86 goes through the x86 filter.
    bool WriteData(const BYTE* p, size_t n) {
#ifndef SB_NO_DECODER
        while (n && filePos_ < x86End_) {
            bool in = filePos_ >= x86Start_;
            size_t take = (size_t)std::min<ULONGLONG>(n, (in ? x86End_ : x86Start_) - filePos_);
            filePos_ += take;
            auto write = [&](const BYTE* d, size_t k) { return WriteOut(d, k); };
            if (!(in ? x86_.Feed(p, take, filePos_ == x86End_, write) : WriteOut(p, take))) return false;
            p += take;
            n -= take;
        }
        filePos_ += n;
#endif
        return !n || WriteOut(p, n);
    }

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
            std::string linkName = !paxLink_.empty() ? paxLink_ : TarString(h + 157, 100);
            bool target = paxTarget_, copy = paxCopy_;
            paxPath_.clear(); longName_.clear(); paxLink_.clear(); havePaxSize_ = false;
            paxTarget_ = paxCopy_ = false;
#ifndef SB_NO_DECODER
            filePos_ = x86Start_ = x86End_ = 0;
            if (!paxX86_.empty()) {
                char* rest = nullptr;
                x86Start_ = _strtoui64(paxX86_.c_str(), &rest, 10);
                ULONGLONG len = _strtoui64(rest, nullptr, 10);
                paxX86_.clear();
                if (x86Start_ > size || len > size - x86Start_) return Corrupt();
                x86End_ = len ? x86Start_ + len : 0;
                x86_.Reset();
            }
#endif

            std::wstring rel;
            if (!SafeRelativePath(name, rel)) {
                st_.error = L"The setup files contain an unsafe path and were rejected.";
                return false;
            }
            state_ = SKIP;
            ULONGLONG mtime = TarNumber(h + 136, 12);
            if (rel.empty()) {
            } else if (type == '5') {
                std::wstring full;
                Dest kind;
                if (!MapPath(rel, full, kind)) return false;
                if (!MakeDir(full, kind, true)) return false;
            } else if (type == '1') {
                // A file with the same content as an earlier one (its target).
                std::wstring linkRel;
                if (!SafeRelativePath(linkName, linkRel) || linkRel.empty()) return Corrupt();
                auto it = shared_.find(Lower(linkRel));
                if (it == shared_.end()) return Corrupt();
                bool write = false;
                if (!BeginFile(rel, mtime, write, &it->second, copy)) return false;
            } else if (type == '0' || type == '\0' || type == '7') {
                bool write = false;
                if (!BeginFile(rel, mtime, write)) return false;
                if (write) {
                    state_ = DATA;
                    if (target) shared_[Lower(rel)] = {curPath_, false};
                } else if (target) {
                    // Not installed here, but later files need its content.
                    if (!OpenSpare(rel, mtime)) return false;
                    state_ = DATA;
                }
            }
        }
        if (remaining_ == 0) return FinishEntry();
        return true;
    }

    enum class Dest { App, Tmp, Outside };

    // A payload path is relative to {app}, or starts with one of the roots the
    // builder allows ("{appdata}\MyApp\x.ini"). "{app}\" comes only before a name
    // in {app} that itself starts with "{".
    bool MapPath(const std::wstring& rel, std::wstring& full, Dest& kind) {
        bool inApp = IStartsWith(rel, L"{app}\\");
        if (rel[0] != L'{' || inApp) {
            full = PathIn(st_.dir, inApp ? rel.substr(6) : rel);
            kind = Dest::App;
            return true;
        }
        size_t close = rel.find(L'}');
        std::wstring root = close == std::wstring::npos ? L"" : Lower(rel.substr(0, close + 1));
        static const wchar_t* const kRoots[] = {L"{tmp}", L"{appdata}", L"{localappdata}", L"{commonappdata}", L"{autoappdata}",
                                                L"{userdocs}", L"{pf}", L"{pf32}", L"{userpf}", L"{autopf}"};
        bool known = false;
        for (auto* r : kRoots) known |= root == r;
        std::wstring base = known ? ExpandConstants(root) : L"";
        if (base.empty() || base.find(L'{') != std::wstring::npos) {
            st_.error = L"The setup files contain an unknown destination folder: " + rel;
            return false;
        }
        std::wstring rest = rel.substr(close + 1);
        while (!rest.empty() && rest[0] == L'\\') rest.erase(0, 1);
        full = rest.empty() ? base : base + L"\\" + rest;
        kind = root == L"{tmp}" ? Dest::Tmp : Dest::Outside;
        return true;
    }

    // Creates a folder. Folders setup creates outside {app} are removed by
    // rollback and (unless the file is never uninstalled) by the uninstaller.
    bool MakeDir(const std::wstring& dir, Dest kind, bool track) {
        std::vector<std::wstring> made;
        DWORD e;
        if (!EnsureDir(dir, kind == Dest::Tmp ? nullptr : &made, e)) {
            st_.error = L"Unable to create the folder:\n" + dir + L"\n\n" + ErrText(e);
            return false;
        }
        st_.createdDirs.insert(st_.createdDirs.end(), made.begin(), made.end());
        if (kind == Dest::App) AddUninstallDirs(st_, dir);
        else if (kind == Dest::Outside && track) st_.uninstallDirs.insert(made.begin(), made.end());
        return true;
    }

    const FileRule* RuleFor(const std::wstring& rel) {
        if (rules_.empty() && !cfg.fileRules.empty())
            for (auto& r : cfg.fileRules) rules_[Lower(r.dest)] = &r;
        auto it = rules_.find(Lower(rel));
        return it == rules_.end() ? nullptr : it->second;
    }

    struct Shared;
    // With `link`, the file gets the content of an earlier file: a hard link to
    // it, or a copy when `copy` is set or a link is not possible.
    bool BeginFile(const std::wstring& rel, ULONGLONG mtime, bool& write, Shared* link = nullptr, bool copy = false) {
        std::wstring full;
        Dest kind;
        if (!MapPath(rel, full, kind)) return false;
        const FileRule* rule = RuleFor(rel);
        bool keep = rule && HasFlag(rule->flags, L"uninsneveruninstall");
        if (rule && !ComponentsSelected(rule->components)) {
            if (kind != Dest::Tmp && !keep) st_.deselected.insert(Lower(full));
            return true;
        }
        if (rule && !CheckPasses(rule->check, full)) {
            st_.touched.insert(Lower(full));  // not obsolete: a false Check never deletes a previous copy
            return true;
        }
        if (rule && HasFlag(rule->flags, L"onlyifdoesntexist") && Exists(full)) {
            Log(L"Kept existing file: " + full);
            st_.touched.insert(Lower(full));
            if (!keep && kind != Dest::Tmp) st_.installedFiles.push_back(full);
            return true;
        }
        if (!MakeDir(ParentDir(full), kind, !keep)) return false;
        // Outside {app}, an elevated setup may be writing into a folder users can
        // change: lock the way there, and create the file new, so a link someone
        // put in its place makes it fail instead of being followed.
        bool guarded = kind == Dest::Outside && g.elevated;
        if (guarded && !GuardParent(full, &st_.error)) return false;
        NotifyText(WM_APP_FILE, full);
        if (kind != Dest::Tmp && !BackupBeforeWrite(st_, full, st_.error)) return false;
        bool existed = Exists(full);
        bool createNew = guarded && !existed;
        if (link) {
            std::wstring from = link->path;
            // A spare in {tmp} is copied (a link would keep the temp folder's permissions).
            bool linked = !copy && !link->spare && CreateHardLinkW(full.c_str(), from.c_str(), nullptr);
            if (!linked) {
                if (existed) SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (!CopyFileW(from.c_str(), full.c_str(), createNew)) {
                    st_.error = L"An error occurred while trying to create the file:\n" + full + L"\n\n" + ErrText(GetLastError());
                    return false;
                }
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (link->spare && !copy && kind != Dest::Tmp) *link = {full, false};  // later copies can link to this one
            }
            if (kind != Dest::Tmp) {
                if (!existed) st_.createdFiles.push_back(full);
                if (!keep) st_.installedFiles.push_back(full);
            }
            Log((linked ? L"Linked: " : L"Copied: ") + full + L" (same as " + from + L")");
            return true;
        }
        out_ = OpenForWrite(full, st_.error, createNew ? CREATE_NEW : CREATE_ALWAYS);
        if (out_ == INVALID_HANDLE_VALUE) return false;
        if (kind != Dest::Tmp) {
            if (!existed) st_.createdFiles.push_back(full);
            if (!keep) st_.installedFiles.push_back(full);
        }
        curPath_ = full;
        curMtime_ = mtime;
        write = true;
        Log(L"File: " + full);
        return true;
    }

    // Extracts a link target that is not installed into {tmp}, for the files
    // that share its content.
    bool OpenSpare(const std::wstring& rel, ULONGLONG mtime) {
        std::wstring dir = ExpandConstants(L"{tmp}");
        DWORD e = 0;
        if (dir.empty() || dir[0] == L'{' || !EnsureDir(dir + L"\\shared", nullptr, e)) {
            st_.error = L"Unable to create a temporary folder.\n\n" + ErrText(e);
            return false;
        }
        std::wstring path = dir + L"\\shared\\" + std::to_wstring(++spares_);
        out_ = OpenForWrite(path, st_.error);
        if (out_ == INVALID_HANDLE_VALUE) return false;
        curPath_ = path;
        curMtime_ = mtime;
        shared_[Lower(rel)] = {path, true};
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
                paxLink_ = PaxValue(meta_, "linkpath", found);
                std::string sz = PaxValue(meta_, "size", found);
                havePaxSize_ = found;
                paxSize_ = found ? _strtoui64(sz.c_str(), nullptr, 10) : 0;
                paxTarget_ = PaxValue(meta_, "SB.target", found) == "1";
                paxCopy_ = PaxValue(meta_, "SB.copy", found) == "1";
#ifndef SB_NO_DECODER
                paxX86_ = PaxValue(meta_, "SB.x86", found);
#endif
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
    std::string meta_, longName_, paxPath_, paxLink_;
    char metaType_ = 0;
    ULONGLONG paxSize_ = 0;
    bool havePaxSize_ = false, paxTarget_ = false, paxCopy_ = false;
    // Where the content of each link target (by lower-case payload path) is on
    // disk: the installed file, or a spare copy in {tmp} when it was not installed.
    struct Shared { std::wstring path; bool spare; };
    std::map<std::wstring, Shared> shared_;
    int spares_ = 0;
    HANDLE out_ = INVALID_HANDLE_VALUE;
    std::map<std::wstring, const FileRule*> rules_;
    std::wstring curPath_;
    ULONGLONG curMtime_ = 0;
#ifndef SB_NO_DECODER
    std::string paxX86_;
    ULONGLONG filePos_ = 0, x86Start_ = 0, x86End_ = 0;  // the part of the current file to filter
    X86Decoder x86_;
#endif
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

// The SHA-256 of the chunk table and footer, filled in by the builder (see
// kBindMarker in common.h). Read from the mapped image, never from the file on
// disk, which can be replaced while setup runs. volatile: the compiler must
// read the bytes the builder wrote, not the zeros it compiled.
extern "C" volatile const unsigned char g_payloadBinding[48] = {'S', 'B', '.', 'P', 'A', 'Y', 'L', 'O', 'A', 'D', '.', 'B', 'I', 'N', 'D', '1'};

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
    // The builder ends the file at a multiple of 8, so signing adds no padding
    // and the footer ends right where the signature starts.
    if (end < sizeof(f) || !ReadAt(pi.file, end - sizeof(f), &f, sizeof(f))) return false;
    if (memcmp(f.magic, kFooterMagic, sizeof(f.magic)) != 0) return false;
    ULONGLONG tableEnd = f.tableOffset + (ULONGLONG)f.chunkCount * sizeof(ChunkInfo);
    if (f.dataOffset > f.tableOffset || tableEnd > end - sizeof(f) || f.chunkCount > (1u << 24)) return false;
    pi.chunks.resize(f.chunkCount);
    if (f.chunkCount && !ReadAt(pi.file, f.tableOffset, pi.chunks.data(), f.chunkCount * sizeof(ChunkInfo))) return false;
    // The table and footer must be the ones the builder bound to this image;
    // each chunk is then checked against its SHA-256 in the table.
    {
        std::vector<BYTE> bound(f.chunkCount * sizeof(ChunkInfo) + sizeof(f));
        if (f.chunkCount) memcpy(bound.data(), pi.chunks.data(), f.chunkCount * sizeof(ChunkInfo));
        memcpy(bound.data() + f.chunkCount * sizeof(ChunkInfo), &f, sizeof(f));
        uint8_t digest[32];
        if (!Sha256(bound.data(), bound.size(), digest)) return false;
        unsigned diff = 0;
        for (int i = 0; i < 32; ++i) diff |= digest[i] ^ g_payloadBinding[16 + i];
        if (diff) {
            Log(L"The setup data does not belong to this setup program");
            return false;
        }
    }
    ULONGLONG data = 0, raw = 0;
    for (auto& c : pi.chunks) {
        if (c.rawSize > kChunkSize || c.compSize > kChunkSize) return false;
        data += c.compSize;
        raw += c.rawSize;
    }
    // LZMA2: the table lists verification blocks of one compressed stream, with
    // no raw sizes (see kAlgLzma2); otherwise the chunks add up to the tar size.
    if (f.algorithm == kAlgLzma2 ? (raw != 0 || !f.rawSize) : raw != f.rawSize) return false;
    if (!f.sliceCount) return f.dataOffset + data == f.tableOffset;
    if (!f.sliceSize || f.dataOffset != 0 || (data + f.sliceSize - 1) / f.sliceSize != f.sliceCount) return false;
    return FindSlices(pi, data);
}

#ifndef SB_NO_DECODER
static void* LzAlloc(ISzAllocPtr, size_t n) { return malloc(n); }
static void LzFree(ISzAllocPtr, void* p) { free(p); }
static const ISzAlloc kLzAlloc = {LzAlloc, LzFree};

// Compression=lzma2: one LZMA2 stream (its first byte is the dictionary-size
// property), read in verification blocks. Each block is checked against the
// table before any of it reaches the decoder, and the decoder's output is fed
// to the tar extractor in pieces as it comes.
static int ExtractLzma2(PayloadInfo& pi, InstallState& st, Extractor& x) {
    const PayloadFooter& f = pi.footer;
    CLzma2Dec d;
    Lzma2Dec_CONSTRUCT(&d);
    bool allocated = false;
    std::vector<BYTE> comp, out(1u << 20);
    ULONGLONG offset = 0, fed = 0;
    int lastPm = -1, result = RESULT_OK;
    bool finished = false;
    for (uint32_t i = 0; i < f.chunkCount && result == RESULT_OK; ++i) {
        const ChunkInfo& c = pi.chunks[i];
        comp.resize(c.compSize);
        uint8_t digest[32];
        if (!ReadData(pi, offset, comp.data(), comp.size()) ||
            !Sha256(comp.data(), comp.size(), digest) || memcmp(digest, c.sha256, sizeof(digest)) != 0) {
            st.error = kCorrupt;
            result = RESULT_FAILED;
            break;
        }
        offset += c.compSize;
        const BYTE* in = comp.data();
        size_t left = comp.size();
        if (!allocated) {
            // The dictionary (what setup's memory use depends on) is the size the builder chose (Lzma2Dictionary).
            if (!left || in[0] > 40) { st.error = kCorrupt; result = RESULT_FAILED; break; }
            if (Lzma2Dec_Allocate(&d, in[0], &kLzAlloc) != SZ_OK) {
                st.error = L"Not enough memory to decompress the setup files.";
                result = RESULT_FAILED;
                break;
            }
            allocated = true;
            Lzma2Dec_Init(&d);
            ++in;
            --left;
        }
        while (left && result == RESULT_OK) {
            if (g_cancel) { result = RESULT_CANCELLED; break; }
            if (finished) { st.error = kCorrupt; result = RESULT_FAILED; break; }  // data after the end mark
            SizeT outLen = out.size(), inLen = left;
            ELzmaStatus status;
            if (Lzma2Dec_DecodeToBuf(&d, out.data(), &outLen, in, &inLen, LZMA_FINISH_ANY, &status) != SZ_OK) {
                st.error = kCorrupt;
                result = RESULT_FAILED;
                break;
            }
            in += inLen;
            left -= inLen;
            finished = status == LZMA_STATUS_FINISHED_WITH_MARK;
            if (outLen && !x.Feed(out.data(), outLen)) { result = RESULT_FAILED; break; }
            fed += outLen;
            if (!inLen && !outLen && !finished) { st.error = kCorrupt; result = RESULT_FAILED; break; }
            int pm = (int)(std::min(fed, f.rawSize) * 1000 / f.rawSize);
            if (pm != lastPm) { lastPm = pm; NotifyProgress(pm); }
        }
    }
    // The decoder may still hold output after the last input byte.
    while (result == RESULT_OK && allocated && !finished) {
        SizeT outLen = out.size(), inLen = 0;
        ELzmaStatus status;
        if (Lzma2Dec_DecodeToBuf(&d, out.data(), &outLen, nullptr, &inLen, LZMA_FINISH_ANY, &status) != SZ_OK || !outLen) {
            st.error = kCorrupt;
            result = RESULT_FAILED;
            break;
        }
        finished = status == LZMA_STATUS_FINISHED_WITH_MARK;
        if (!x.Feed(out.data(), outLen)) { result = RESULT_FAILED; break; }
        fed += outLen;
    }
    if (allocated) Lzma2Dec_Free(&d, &kLzAlloc);
    if (result == RESULT_OK && (!finished || fed != f.rawSize)) { st.error = kCorrupt; result = RESULT_FAILED; }
    return result;
}
#endif

static int ExtractPayload(InstallState& st) {
    PayloadInfo pi;
    if (!OpenPayload(pi)) { st.error = pi.error; return RESULT_FAILED; }
    const PayloadFooter& f = pi.footer;
    if (f.algorithm == kAlgLzma2) {
#ifndef SB_NO_DECODER
        NotifyText(WM_APP_STATUS, L"Extracting files...");
        NotifyProgress(0);
        Extractor x(st);
        int r = ExtractLzma2(pi, st, x);
        if (r == RESULT_OK && !x.Finished()) { st.error = kCorrupt; r = RESULT_FAILED; }
        return r;
#else
        st.error = kCorrupt;  // uninstall runtimes have no decoder and no payload
        return RESULT_FAILED;
#endif
    }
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
        uint8_t digest[32];
        if (!ReadData(pi, offset, comp.data(), comp.size()) ||
            !Sha256(comp.data(), comp.size(), digest) || memcmp(digest, c.sha256, sizeof(digest)) != 0) {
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
    std::wstring dir = s.workDir.empty() ? FolderOf(target) : ExpandConstants(s.workDir);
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

    std::wstring uninst = PathIn(st.dir, L"uninstall.exe");
    // Use the first installed program a shortcut points to as the list icon; fall back to the uninstaller.
    std::wstring icon = uninst;
    for (auto& sc : cfg.shortcuts) {
        std::wstring t = ExpandConstants(sc.target);
        if (t.size() > 4 && IEquals(t.substr(t.size() - 4), L".exe") && IStartsWith(t, PathIn(st.dir, L"")) && Exists(t)) { icon = t; break; }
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
    // Installers built with 2.8.2 and earlier registered "D:\\uninstall.exe" for an app in a drive root.
    if (!IStartsWith(sp::Trim(cmd), L"\"" + PathIn(g.installDir, L"uninstall.exe") + L"\"") &&
        !IStartsWith(sp::Trim(cmd), L"\"" + g.installDir + L"\\uninstall.exe\"")) {
        Log(L"Apps list entry now belongs to another installation; left in place: " + recorded);
        return;
    }
    LSTATUS s = RegDeleteKeyExW(root, sub.c_str(), KEY_WOW64_64KEY, 0);
    Log((s == ERROR_SUCCESS ? L"Removed Apps list entry: " : L"Could not remove Apps list entry: ") + recorded);
}

// A file that exists but cannot be read is not the same as none: an update that
// took it for empty would forget what is installed, and an uninstall would
// remove nothing and report success. Brief locks are waited for; `err` gets a
// message for the user when it stays unreadable.
enum class LogFile { Missing, Read, Unreadable };
static LogFile ReadUninstallLog(const std::wstring& path, std::vector<std::pair<wchar_t, std::wstring>>& out, std::wstring* err = nullptr) {
    std::vector<BYTE> d;
    for (int tries = 0;;) {
        DWORD e = 0;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME) return LogFile::Missing;
        } else {
            LARGE_INTEGER size = {};
            DWORD got = 0;
            if (!GetFileSizeEx(h, &size)) e = GetLastError();
            else if (size.QuadPart > (256 << 20)) e = ERROR_FILE_TOO_LARGE;
            else {
                d.resize((size_t)size.QuadPart);
                if (!d.empty() && !ReadFile(h, d.data(), (DWORD)d.size(), &got, nullptr)) e = GetLastError();
                else if (got != d.size()) e = ERROR_HANDLE_EOF;
            }
            CloseHandle(h);
            if (!e) break;
        }
        if ((e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED) && WaitForBriefLock(tries)) continue;
        std::wstring reason = ErrText(e);
        Log(L"Could not read " + path + L": " + reason);
        if (err)
            *err = L"The list of installed files could not be read:\n" + path + L"\n\n" + reason +
                   L"\n\nNothing has been changed. Close any programs that are using this file, then try again.";
        return LogFile::Unreadable;
    }
    for (auto& ln : Split(DecodeText(d.data(), d.size()), L'\n')) {
        if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
        if (ln.size() <= 2 || ln[1] != L'\t') continue;
        std::wstring p = ln.substr(2);
        // "D:\\app.exe", as 2.8.2 and earlier wrote it for an app in a drive root,
        // is D:\app.exe: compared as text, an update would otherwise take the
        // file it has just installed for an obsolete one.
        if (ln[0] == L'F' || ln[0] == L'W' || ln[0] == L'D')
            while (p.size() > 3 && p[1] == L':' && p[2] == L'\\' && p[3] == L'\\') p.erase(3, 1);
        out.push_back({ln[0], p});
    }
    return LogFile::Read;
}

static bool WriteUninstallLog(const std::wstring& dat, const std::vector<std::pair<wchar_t, std::wstring>>& entries, std::wstring& err);

#ifndef SB_NO_DECODER
// Unpacks uninstall.exe from the UNINST resource. Its context (see lzmatools.h)
// comes from this setup's file and resources. The file could be replaced while
// setup runs, but the result must match the SHA-256 in the resource, which is mapped.
static bool LoadPackedUninstaller(const BYTE* res, DWORD n, std::vector<BYTE>& out) {
    UninstHeader h;
    if (n < sizeof(h)) return false;
    memcpy(&h, res, sizeof(h));
    HANDLE f = CreateFileW(g.exePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    std::vector<BYTE> head((size_t)std::min<ULONGLONG>((ULONGLONG)size.QuadPart, kStubHead)), ctx;
    bool ok = !head.empty() && ReadAt(f, 0, head.data(), head.size());
    CloseHandle(f);
    if (!ok || !AddProgramContext(head.data(), head.size(), ctx)) return false;
    for (int i = 1;; ++i) {  // the icon images
        HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(i), RT_ICON);
        const BYTE* d = r ? (const BYTE*)LockResource(LoadResource(nullptr, r)) : nullptr;
        if (!d) break;
        ctx.insert(ctx.end(), d, d + SizeofResource(nullptr, r));
    }
    if (h.flags) {
        const BYTE* ui; DWORD uiSize;
        if (!GetRes(kResWebUi, ui, uiSize)) return false;
        std::vector<BYTE> raw;
        if (h.flags & kUninstUiRaw) {
            if (!UnpackUiRes(ui, uiSize, raw)) return false;
            ctx.insert(ctx.end(), raw.begin(), raw.end());
        } else ctx.insert(ctx.end(), ui, ui + uiSize);
    }
    ctx.resize(ctx.size() + kUninstContextPad);
    return UnpackUninstaller(res, n, ctx, out);
}
#endif

static bool WriteUninstaller(InstallState& st) {
    NotifyText(WM_APP_STATUS, L"Creating uninstaller...");
    std::wstring exe = PathIn(st.dir, L"uninstall.exe"), dat = PathIn(st.dir, L"uninstall.dat");
    NotifyText(WM_APP_FILE, exe);

    // SetupBuilder embeds a ready-made uninstaller (the stub with this
    // product's config, icon and version info, but no payload).
    const BYTE* unData; DWORD unSize;
    if (!GetRes(kResUninstaller, unData, unSize)) {
        st.error = L"The uninstaller is missing from the setup files.";
        return false;
    }
#ifndef SB_NO_DECODER
    std::vector<BYTE> unpacked;
    if (unSize >= sizeof(UninstHeader) && !memcmp(unData, kUninstMagic, 4)) {
        if (!LoadPackedUninstaller(unData, unSize, unpacked)) {
            Log(L"The uninstaller could not be unpacked");
            st.error = kCorrupt;
            return false;
        }
        unData = unpacked.data();
        unSize = (DWORD)unpacked.size();
    }
#endif
    if (!BackupBeforeWrite(st, exe, st.error)) return false;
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
    // Entries of a previous version that this one no longer installs are noted
    // as obsolete; RemoveObsolete deletes them after the point of no return.
    std::vector<std::pair<wchar_t, std::wstring>> entries;
    const auto& old = st.oldLog;  // read by DoInstall, before anything was changed
    std::set<std::wstring> handledNow = st.touched, dirsNow;  // every path this setup wrote or deliberately kept
    handledNow.insert(Lower(dat));
    for (auto& d : st.uninstallDirs) dirsNow.insert(Lower(d));
    // Shortcuts this version still defines, wherever they could be created. A
    // shortcut of a previous version is obsolete only if it is not among them
    // (one the user chose not to create this time is left alone).
    std::set<std::wstring> definedLinks;
    for (auto& sc : cfg.shortcuts) {
        std::wstring folder = ShortcutFolder(sc.location);
        if (!folder.empty()) definedLinks.insert(Lower(folder + L"\\" + ExpandConstants(sc.name) + L".lnk"));
    }
    std::vector<std::wstring> linkRoots;
    for (REFKNOWNFOLDERID id : {FOLDERID_Programs, FOLDERID_CommonPrograms, FOLDERID_Desktop, FOLDERID_PublicDesktop,
                                FOLDERID_Startup, FOLDERID_CommonStartup}) {
        std::wstring r = KnownFolder(id);
        if (!r.empty()) linkRoots.push_back(Lower(r) + L"\\");
    }
    auto oldShortcut = [&](const std::wstring& lp) {
        if (lp.size() < 4 || lp.compare(lp.size() - 4, 4, L".lnk") != 0 || definedLinks.count(lp)) return false;
        for (auto& r : linkRoots)
            if (lp.compare(0, r.size(), r) == 0) return true;
        return false;
    };
    size_t dropped = 0;
    for (auto& [t, p] : old) {
        if (t == L'M' || t == L'C') continue;  // install scope and components: replaced below
        // "Inside" after resolving "..": C:\App\..\Windows\x is not in C:\App.
        bool inApp = IsInside(p, st.dir);
        // A log from a folder users could change (see PrepareAdminDir) may have
        // been edited: only its files and folders inside the install folder count.
        if (!st.oldLogTrusted && !((t == L'F' || t == L'W' || t == L'D') && (inApp || IEquals(p, st.dir)))) {
            ++dropped;
            continue;
        }
        entries.push_back({t, p});
        std::wstring lp = Lower(p);
        // Files: inside the install folder, of a deselected component, or shortcuts
        // the project no longer has.
        if (t == L'F' && !handledNow.count(lp) && (inApp || st.deselected.count(lp) || oldShortcut(lp))) st.obsoleteFiles.push_back(p);
        // Folders setup created: removed only if they have become empty.
        else if (t == L'D' && !dirsNow.count(lp)) st.obsoleteDirs.push_back(p);
    }
    if (dropped) Log(L"Ignored " + std::to_wstring(dropped) + L" record(s) of the earlier uninstall.dat");
    entries.insert(entries.begin(), {L'M', g.admin ? L"global" : L"user"});  // read by the uninstaller (elevation)
    // The component selection, so updates and the uninstaller know what is installed.
    for (auto& c : cfg.components)
        entries.insert(entries.begin() + 1, {L'C', c.name + L"\x1F" + (ComponentSelected(c.name) ? L"1" : L"0")});
    for (auto& f : st.installedFiles) entries.push_back({L'F', f});
    for (auto& d : st.uninstallDirs) entries.push_back({L'D', d});
    entries.push_back({L'F', dat});
    if (RegisterInAppsList()) entries.push_back({L'R', UninstallKeyName()});
    std::set<std::wstring> seen;
    st.logEntries.clear();
    for (auto& e : entries)
        if (seen.insert(std::wstring(1, e.first) + Lower(e.second)).second) st.logEntries.push_back(e);

    if (!BackupBeforeWrite(st, dat, st.error)) return false;
    bool datExisted = Exists(dat);
    if (!WriteUninstallLog(dat, st.logEntries, st.error)) return false;
    if (!datExisted) st.createdFiles.push_back(dat);
    Log(L"Uninstaller: " + exe);
    return true;
}

static bool WriteUninstallLog(const std::wstring& dat, const std::vector<std::pair<wchar_t, std::wstring>>& entries, std::wstring& err) {
    std::wstring text = L"\xFEFF";
    for (auto& [t, p] : entries) { text += t; text += L'\t'; text += p; text += L"\r\n"; }
    HANDLE h = OpenForWrite(dat, err);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w;
    BOOL ok = WriteFile(h, text.data(), (DWORD)(text.size() * sizeof(wchar_t)), &w, nullptr);
    CloseHandle(h);
    if (!ok) { err = L"Unable to write " + dat; return false; }
    return true;
}

// After the point of no return: the backups are no longer needed, and files of
// the previous version that this one does not install are removed.
static void FinishUpdate(InstallState& st) {
    if (!st.backups.empty()) {
        for (auto& b : st.backups) DeleteFileOrLater(b.saved);
        if (!RemoveDirectoryW(st.backupDir.c_str())) MoveFileExW(st.backupDir.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        Log(L"Replaced " + std::to_wstring(st.backups.size()) + L" existing file(s); backups removed");
    }
    if (st.obsoleteFiles.empty() && st.obsoleteDirs.empty()) return;
    std::set<std::wstring> gone;
    for (auto& f : st.obsoleteFiles) {
        if (!Exists(f)) { gone.insert(L"F" + Lower(f)); continue; }
        if (!GuardParent(f)) continue;  // stays in uninstall.dat
        SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(f.c_str())) {
            gone.insert(L"F" + Lower(f));
            Log(L"Removed obsolete file: " + f);
        } else {
            Log(L"Could not remove obsolete file (" + ErrText(GetLastError()) + L"): " + f);  // stays in uninstall.dat
        }
    }
    g_guard.ReleaseAll();  // the folders may be removed now
    std::sort(st.obsoleteDirs.begin(), st.obsoleteDirs.end(), [](const std::wstring& x, const std::wstring& y) { return x.size() > y.size(); });
    for (auto& d : st.obsoleteDirs) {
        if (!IsDir(d)) { gone.insert(L"D" + Lower(d)); continue; }
        if (!DirHasEntries(d) && RemoveDirectoryW(d.c_str())) {  // only when empty
            gone.insert(L"D" + Lower(d));
            Log(L"Removed obsolete folder: " + d);
        }
    }
    if (gone.empty() || st.logEntries.empty()) return;
    std::vector<std::pair<wchar_t, std::wstring>> keep;
    for (auto& e : st.logEntries)
        if (!gone.count(std::wstring(1, e.first) + Lower(e.second))) keep.push_back(e);
    st.logEntries = keep;
    st.logDirty = true;  // written by DoInstall together with the system changes
}

// ===========================================================================
// Registry, file associations and PATH (after the point of no return)
// ===========================================================================
// Each change is recorded in uninstall.dat so the uninstaller can undo it:
//   K  delete the key tree            E  delete the key if it is empty
//   V  delete a value (key \x1F name) O  delete the key tree if it still opens {app}
//   A  delete the default value of an extension key if it is still our ProgId
//   N  remove a folder from PATH (root \x1F folder)
static void AddLog(InstallState& st, wchar_t type, const std::wstring& path) {
    for (auto& e : st.logEntries)
        if (e.first == type && IEquals(e.second, path)) return;
    st.logEntries.push_back({type, path});
    st.logDirty = true;
}

static std::wstring RootName(HKEY root) { return root == HKEY_LOCAL_MACHINE ? L"HKLM" : L"HKCU"; }

static bool SetRegValue(HKEY k, const std::wstring& name, DWORD type, const std::wstring& data, std::wstring& err) {
    LSTATUS s;
    if (type == REG_DWORD) {
        DWORD v = (DWORD)ParseNumber(data);
        s = RegSetValueExW(k, name.c_str(), 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    } else if (type == REG_QWORD) {
        ULONGLONG v = ParseNumber(data);
        s = RegSetValueExW(k, name.c_str(), 0, REG_QWORD, (const BYTE*)&v, sizeof(v));
    } else if (type == REG_MULTI_SZ) {
        std::wstring m;
        for (auto& part : Split(data, L'\x1E')) { m += part; m += L'\0'; }
        m += L'\0';
        s = RegSetValueExW(k, name.c_str(), 0, REG_MULTI_SZ, (const BYTE*)m.data(), (DWORD)(m.size() * sizeof(wchar_t)));
    } else if (type == REG_NONE) {
        s = RegSetValueExW(k, name.c_str(), 0, REG_NONE, nullptr, 0);
    } else {
        s = RegSetValueExW(k, name.c_str(), 0, type, (const BYTE*)data.c_str(), (DWORD)((data.size() + 1) * sizeof(wchar_t)));
    }
    if (s != ERROR_SUCCESS) err = ErrText((DWORD)s);
    return s == ERROR_SUCCESS;
}

using LogRecords = std::vector<std::pair<wchar_t, std::wstring>>;
static void UndoSystemChanges(const LogRecords& entries);

// The uninstall.dat records an entry produces (see ApplyRegistry / ApplyAssociations).
static LogRecords RegRecords(const RegistryEntry& r) {
    HKEY root = r.root == L"hklm" || (r.root == L"hka" && g.admin) ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring where = RootName(root) + L"\\" + ExpandConstants(r.subkey);
    LogRecords out;
    bool whole = HasFlag(r.flags, L"uninsdeletekey"), value = HasFlag(r.flags, L"uninsdeletevalue");
    if (whole && IsSharedRegKey(ExpandConstants(r.subkey))) {  // never the whole key, only the value written there
        value |= r.type != L"none" || !r.name.empty();
        whole = false;
    }
    if (whole) out.push_back({L'K', where});
    else if (HasFlag(r.flags, L"uninsdeletekeyifempty")) out.push_back({L'E', where});
    if (value) out.push_back({L'V', where + L"\x1F" + ExpandConstants(r.name)});
    return out;
}

static LogRecords AssocRecords(const AssocEntry& a) {
    std::wstring rn = RootName(g.admin ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER) + L"\\Software\\Classes\\";
    LogRecords out = {{L'O', rn + (a.ext.empty() ? a.protocol : a.progId)}};
    if (!a.ext.empty()) {
        out.push_back({L'V', rn + a.ext + L"\\OpenWithProgids\x1F" + a.progId});
        out.push_back({L'A', rn + a.ext + L"\x1F" + a.progId});
        out.push_back({L'E', rn + a.ext + L"\\OpenWithProgids"});
        out.push_back({L'E', rn + a.ext});
    }
    return out;
}

// Undoes the registry entries and associations of components that a previous
// installation had but that are not selected now. Records that a selected
// entry also produces are left alone.
static void RemoveDeselected(InstallState& st) {
    auto key = [](const std::pair<wchar_t, std::wstring>& r) { return std::wstring(1, r.first) + Lower(r.second); };
    std::set<std::wstring> keep, drop;
    for (auto& r : cfg.registry)
        for (auto& rec : RegRecords(r)) (ComponentsSelected(r.components) ? keep : drop).insert(key(rec));
    for (auto& a : cfg.assocs)
        for (auto& rec : AssocRecords(a)) (ComponentsSelected(a.components) ? keep : drop).insert(key(rec));
    if (drop.empty()) return;
    LogRecords undo, rest;
    for (auto& e : st.logEntries) {
        bool remove = drop.count(key(e)) && !keep.count(key(e));
        (remove ? undo : rest).push_back(e);
    }
    if (undo.empty()) return;
    Log(L"Removing " + std::to_wstring(undo.size()) + L" registry change(s) of deselected components");
    UndoSystemChanges(undo);
    st.logEntries = rest;
    st.logDirty = true;
}

static void ApplyRegistry(InstallState& st) {
    for (auto& r : cfg.registry) {
        if (!ComponentsSelected(r.components)) continue;
        HKEY root = r.root == L"hklm" || (r.root == L"hka" && g.admin) ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
        std::wstring sub = ExpandConstants(r.subkey);
        std::wstring where = RootName(root) + L"\\" + sub;
        if (!CheckPasses(r.check, where)) continue;
        HKEY k;
        LSTATUS s = RegCreateKeyExW(root, sub.c_str(), 0, nullptr, 0, KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
        if (s != ERROR_SUCCESS) {
            st.warnings.push_back(L"Unable to create the registry key " + where + L":\n" + ErrText((DWORD)s));
            continue;
        }
        std::wstring name = ExpandConstants(r.name), err;
        bool write = r.type != L"none" || !r.name.empty();
        if (write && HasFlag(r.flags, L"createvalueifdoesntexist") &&
            RegQueryValueExW(k, name.c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
            write = false;
        if (write) {
            DWORD type = r.type == L"expandsz" ? REG_EXPAND_SZ : r.type == L"multisz" ? REG_MULTI_SZ : r.type == L"dword" ? REG_DWORD
                       : r.type == L"qword" ? REG_QWORD : r.type == L"none" ? REG_NONE : REG_SZ;
            std::wstring data = r.data;
            if (type == REG_MULTI_SZ) {  // "{break}" separates the strings
                for (size_t p; (p = Lower(data).find(L"{break}")) != std::wstring::npos;) data.replace(p, 7, L"\x1E");
            }
            data = ExpandConstants(data);
            if (SetRegValue(k, name, type, data, err)) Log(L"Registry: " + where + L"\\" + (name.empty() ? L"(Default)" : name));
            else st.warnings.push_back(L"Unable to write the registry value " + where + L"\\" + name + L":\n" + err);
        }
        RegCloseKey(k);
        for (auto& [type, path] : RegRecords(r)) AddLog(st, type, path);
    }
}

static bool SetDefault(HKEY root, const std::wstring& sub, const std::wstring& name, const std::wstring& value) {
    HKEY k;
    if (RegCreateKeyExW(root, sub.c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    std::wstring err;
    bool ok = SetRegValue(k, name, REG_SZ, value, err);
    RegCloseKey(k);
    return ok;
}

// A registration whose component is not selected, but that still opens this
// installation: one an earlier version made without recording it in
// uninstall.dat (for example by a script), which RemoveDeselected cannot undo.
static void RemoveUnrecordedAssociation(HKEY root, const AssocEntry& a, const std::wstring& dir) {
    std::wstring classes = L"Software\\Classes\\";
    std::wstring cls = classes + (a.ext.empty() ? a.protocol : a.progId);
    if (cls == classes) return;
    std::wstring cmd = Lower(ReadRegString(root, cls + L"\\shell\\open\\command", nullptr));
    if (cmd.empty() || cmd.find(Lower(dir) + L"\\") == std::wstring::npos) return;  // not ours
    if (RegDeleteTreeW(root, cls.c_str()) == ERROR_SUCCESS) RegDeleteKeyExW(root, cls.c_str(), KEY_WOW64_64KEY, 0);
    if (!a.ext.empty()) {
        std::wstring ext = classes + a.ext;
        HKEY k;
        if (RegOpenKeyExW(root, ext.c_str(), 0, KEY_READ | KEY_WRITE, &k) == ERROR_SUCCESS) {
            if (IEquals(ReadRegString(root, ext, nullptr), a.progId)) RegDeleteValueW(k, L"");
            RegCloseKey(k);
        }
        if (RegOpenKeyExW(root, (ext + L"\\OpenWithProgids").c_str(), 0, KEY_WRITE, &k) == ERROR_SUCCESS) {
            RegDeleteValueW(k, a.progId.c_str());
            RegCloseKey(k);
        }
        for (auto& key : {ext + L"\\OpenWithProgids", ext}) {  // only if nothing else is left in them
            DWORD subkeys = 1, values = 1;
            if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
            RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr);
            RegCloseKey(k);
            if (!subkeys && !values) RegDeleteKeyExW(root, key.c_str(), KEY_WOW64_64KEY, 0);
        }
    }
    Log(L"Removed the registration of " + (a.ext.empty() ? a.protocol + L":" : a.ext) + L" (its component is not selected)");
}

static void ApplyAssociations(InstallState& st) {
    if (cfg.assocs.empty()) return;
    HKEY root = g.admin ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring classes = L"Software\\Classes\\", rn = RootName(root) + L"\\";
    for (auto& a : cfg.assocs) {
        if (!ComponentsSelected(a.components)) {
            RemoveUnrecordedAssociation(root, a, st.dir);
            continue;
        }
        std::wstring target = ExpandConstants(a.target);
        std::wstring params = a.params.empty() ? L"\"%1\"" : ExpandConstants(a.params);
        std::wstring command = L"\"" + target + L"\" " + params;
        std::wstring icon = a.icon.empty() ? target + L",0" : ExpandConstants(a.icon);
        std::wstring desc = ExpandConstants(a.desc);
        std::wstring name = a.ext.empty() ? a.protocol + L":" : a.ext;
        if (!ComponentsSelected(a.components) || !CheckPasses(a.check, name)) continue;
        // The class key: a ProgId for extensions, the scheme itself for protocols.
        std::wstring cls = classes + (a.ext.empty() ? a.protocol : a.progId);
        bool ok = SetDefault(root, cls, L"", a.ext.empty() ? L"URL:" + desc : desc) &&
                  SetDefault(root, cls + L"\\DefaultIcon", L"", icon) &&
                  SetDefault(root, cls + L"\\shell\\open\\command", L"", command);
        if (ok && !a.ext.empty()) SetDefault(root, cls, L"FriendlyTypeName", desc);
        if (ok && a.ext.empty()) SetDefault(root, cls, L"URL Protocol", L"");
        if (!ok) {
            st.warnings.push_back(L"Unable to register " + name + L" (" + rn + cls + L")");
            continue;
        }
        AddLog(st, L'O', rn + cls);
        if (!a.ext.empty()) {
            // Offer the app in "Open with", and make it the default only if nothing else is.
            std::wstring ext = classes + a.ext;
            HKEY k;
            if (RegCreateKeyExW(root, (ext + L"\\OpenWithProgids").c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(k, a.progId.c_str(), 0, REG_NONE, nullptr, 0);
                RegCloseKey(k);
            }
            AddLog(st, L'V', rn + ext + L"\\OpenWithProgids\x1F" + a.progId);
            std::wstring cur = ReadRegString(root, ext, nullptr);
            if (cur.empty() || IEquals(cur, a.progId)) {
                SetDefault(root, ext, L"", a.progId);
                AddLog(st, L'A', rn + ext + L"\x1F" + a.progId);
            }
            AddLog(st, L'E', rn + ext + L"\\OpenWithProgids");
            AddLog(st, L'E', rn + ext);
        }
        Log(L"Registered " + name + L" -> " + command);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

static const wchar_t kEnvUser[] = L"Environment";
static const wchar_t kEnvMachine[] = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment";

static std::wstring NormPathDir(std::wstring d) {
    wchar_t buf[4096];
    if (ExpandEnvironmentStringsW(d.c_str(), buf, ARRAYSIZE(buf))) d = buf;
    d = Trim(d);
    while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    return Lower(d);
}

// Adds (add=true) or removes a folder in the user's or the machine's PATH.
// *added tells whether the folder was added now (false: it was already there).
static bool ChangePath(HKEY root, const std::wstring& dir, bool add, bool* added = nullptr) {
    if (added) *added = false;
    const wchar_t* sub = root == HKEY_LOCAL_MACHINE ? kEnvMachine : kEnvUser;
    HKEY k;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return false;
    DWORD type = REG_EXPAND_SZ, size = 0;
    std::wstring cur;
    // Read it whole, or not at all: writing back a PATH that could not be read
    // would replace it with just this folder.
    LSTATUS s = RegQueryValueExW(k, L"Path", nullptr, &type, nullptr, &size);
    for (int tries = 0; s == ERROR_SUCCESS && size && tries < 5; ++tries) {
        cur.assign(size / sizeof(wchar_t) + 1, L'\0');
        DWORD got = (DWORD)(cur.size() * sizeof(wchar_t));
        s = RegQueryValueExW(k, L"Path", nullptr, &type, (BYTE*)cur.data(), &got);
        if (s == ERROR_MORE_DATA) { size = got; s = ERROR_SUCCESS; cur.clear(); continue; }
        if (s == ERROR_SUCCESS) { cur.resize(got / sizeof(wchar_t)); break; }
    }
    if (s != ERROR_SUCCESS && s != ERROR_FILE_NOT_FOUND) { RegCloseKey(k); return false; }
    if (s == ERROR_SUCCESS && size && cur.empty()) { RegCloseKey(k); return false; }  // changed size five times
    while (!cur.empty() && cur.back() == L'\0') cur.pop_back();
    if (type != REG_SZ && type != REG_EXPAND_SZ) type = REG_EXPAND_SZ;
    std::wstring want = NormPathDir(dir), out;
    bool present = false, changed = false;
    auto folders = [](const std::wstring& list) {
        std::vector<std::wstring> v;
        for (auto& part : Split(list, L';'))
            if (!Trim(part).empty()) v.push_back(part);
        return v;
    };
    std::vector<std::wstring> parts = folders(cur);
    // Setups built with 2.8.2 and earlier added a folder with ";" in its name,
    // which became several entries in a row: remove all of them.
    if (!add && dir.find(L';') != std::wstring::npos) {
        std::vector<std::wstring> pieces = folders(dir);
        auto at = std::search(parts.begin(), parts.end(), pieces.begin(), pieces.end(),
                              [](const std::wstring& a, const std::wstring& b) { return NormPathDir(a) == NormPathDir(b); });
        if (!pieces.empty() && at != parts.end()) {
            parts.erase(at, at + pieces.size());
            changed = true;
        }
    }
    for (auto& part : parts) {
        bool same = NormPathDir(part) == want;
        present |= same;
        if (same && !add) { changed = true; continue; }
        out += (out.empty() ? L"" : L";") + part;
    }
    if (add && !present) {
        out += (out.empty() ? L"" : L";") + dir;
        changed = true;
        if (added) *added = true;
    }
    bool ok = true;
    if (changed)
        ok = RegSetValueExW(k, L"Path", 0, type, (const BYTE*)out.c_str(), (DWORD)((out.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (changed && ok) {
        DWORD_PTR r;
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 3000, &r);
    }
    return ok;
}

static void ApplyPath(InstallState& st) {
    std::wstring list = cfg.Get(L"AddToPath");
    if (list.empty()) return;
    HKEY root = g.admin ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    for (auto& d : Split(list, L';')) {
        std::wstring dir = ExpandConstants(Trim(d));
        if (dir.empty()) continue;
        // It would become two entries, neither of them this folder. (Quotes around
        // it do not help: not every program that reads PATH understands them.)
        if (dir.find(L';') != std::wstring::npos) {
            st.warnings.push_back(L"Not added to the PATH, because Windows reads the \";\" in it as the end of a folder: " + dir);
            continue;
        }
        // Every program of every user, and services, look in the system PATH
        // for DLLs and programs: a folder there that users can change would let
        // them plant one that runs with others' rights, up to SYSTEM.
        if (g.admin && !(IsAdminOnly(dir) && ChainCannotBeReplaced(dir))) {
            st.warnings.push_back(L"Not added to the system PATH, because users without administrator rights can change it: " + dir);
            Log(L"Not added to the system PATH (users can change it): " + dir);
            continue;
        }
        bool added = false;
        if (ChangePath(root, dir, true, &added)) {
            // Recorded for uninstall only when added now: a folder that was already
            // in PATH stays there. (An update keeps the record of an earlier install.)
            if (added) {
                Log(L"Added to " + std::wstring(g.admin ? L"the system" : L"the user") + L" PATH: " + dir);
                AddLog(st, L'N', RootName(root) + L"\x1F" + dir);
            } else {
                Log(L"Already in the PATH: " + dir);
            }
        } else {
            st.warnings.push_back(L"Unable to add " + dir + L" to the PATH");
        }
    }
}

// ===========================================================================
// Installation
// ===========================================================================
// An all-users installation is run, updated and uninstalled with administrator
// rights. If users could change its folder (C:\Tools, say, or a folder in
// ProgramData), any of them could replace uninstall.exe, which Settings > Apps
// starts elevated, plant links that redirect setup's writes, or edit
// uninstall.dat so the uninstaller deletes other files. So the folder must be
// one only administrators can change, as Program Files is (PrepareAdminDir).

static bool EnablePrivilege(const wchar_t* name) {
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return false;
    TOKEN_PRIVILEGES tp = {1};
    bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid);
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ok = ok && AdjustTokenPrivileges(t, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(t);
    return ok;
}

// Makes Administrators the owner of `path` and gives it the protected ACL `sd`,
// through a handle opened with backup semantics, so it works whatever the
// current ACL says (SeRestorePrivilege). Never follows a link: `link` is set
// for reparse points and files with more than one name (a hard link could point
// to a system file), which are left unchanged.
static bool ResetSecurity(const std::wstring& path, PSECURITY_DESCRIPTOR sd, bool& link, bool& isDir) {
    link = isDir = false;
    HANDLE h = CreateFileW(path.c_str(), WRITE_DAC | WRITE_OWNER | READ_CONTROL | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION fi;
    bool ok = GetFileInformationByHandle(h, &fi) != 0;
    if (ok) {
        isDir = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        link = (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || (!isDir && fi.nNumberOfLinks > 1);
        if (!link)
            ok = SetKernelObjectSecurity(h, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd) != 0;
    }
    CloseHandle(h);
    return ok;
}

static bool DeleteTreeNoFollow(const std::wstring& dir);

// Files that Windows runs or loads: in a taken-over folder, ones the old
// installation did not record are dropped (they could be planted DLLs).
static bool IsCodeFile(const std::wstring& name) {
    static const wchar_t* const kExt[] = {L".exe", L".dll", L".sys", L".ocx", L".cpl", L".scr", L".com", L".drv", L".efi",
                                          L".msi", L".msp", L".ps1", L".psm1", L".bat", L".cmd", L".vbs", L".vbe", L".js",
                                          L".jse", L".wsf", L".wsh", L".hta", L".lnk", L".msc", L".pif", L".appref-ms"};
    std::wstring l = Lower(name);
    for (auto* e : kExt) {
        size_t n = wcslen(e);
        if (l.size() > n && l.compare(l.size() - n, n, e) == 0) return true;
    }
    return false;
}

// Moves the contents of `from` (the old, user-changeable folder, renamed
// aside) into `to` (a new folder with the protected permissions, which its
// subfolders inherit). Folders are created new rather than moved, so a handle
// someone opened on an old folder still points at the old one. Moved files get
// the protected permissions. Links, files with several names and code files
// that `known` (the old uninstall.dat) does not list stay behind.
static bool MoveIntoProtected(const std::wstring& from, const std::wstring& to, const std::wstring& base,
                              const std::set<std::wstring>& known, PSECURITY_DESCRIPTOR sd, int depth) {
    if (depth > 64) return false;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((from + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        std::wstring src = from + L"\\" + fd.cFileName, dst = to + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { Log(L"Dropped link: " + src); continue; }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!CreateDirectoryW(dst.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) { ok = false; continue; }
            if (!MoveIntoProtected(src, dst, base, known, sd, depth + 1)) ok = false;
            continue;
        }
        std::wstring installedPath = Lower(base + dst.substr(base.size()));
        if (IsCodeFile(fd.cFileName) && !known.count(installedPath)) { Log(L"Dropped unrecorded program file: " + src); continue; }
        HANDLE h = CreateFileW(src.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION fi;
        bool single = h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &fi) && fi.nNumberOfLinks == 1;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!single) { Log(L"Dropped file with several names: " + src); continue; }
        bool link = false, isDir = false;
        if (!MoveFileExW(src.c_str(), dst.c_str(), 0) || !ResetSecurity(dst, sd, link, isDir) || link) {
            Log(L"Could not take over: " + src + L" (" + ErrText(GetLastError()) + L")");
            ok = false;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return ok;
}

// Takes over the folder of an all-users installation by an older SetupBuilder,
// which did not protect it: renamed aside, replaced by a new protected folder,
// and what can be trusted is moved back (see MoveIntoProtected).
static bool RebuildOldInstallDir(const std::wstring& dir, PSECURITY_DESCRIPTOR sd, std::wstring& err) {
    std::set<std::wstring> known;
    LogRecords old;
    if (ReadUninstallLog(PathIn(dir, L"uninstall.dat"), old, &err) == LogFile::Unreadable) return false;
    for (auto& [t, p] : old)
        if (t == L'F' || t == L'W') known.insert(Lower(p));
    known.insert(Lower(PathIn(dir, L"uninstall.exe")));
    std::wstring aside = dir + L".old-" + std::to_wstring(GetCurrentProcessId());
    if (!MoveFileExW(dir.c_str(), aside.c_str(), 0)) {
        err = L"Unable to set up the folder\n" + dir + L"\nso that only administrators can change it.\n\n" + ErrText(GetLastError()) +
              L"\n\nClose all programs that use files in it, then try again.";
        return false;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    bool ok = CreateDirectoryW(dir.c_str(), &sa) != 0;
    if (!ok) {
        MoveFileExW(aside.c_str(), dir.c_str(), 0);
        err = L"Unable to create the folder:\n" + dir + L"\n\n" + ErrText(GetLastError());
        return false;
    }
    if (!MoveIntoProtected(aside, dir, dir, known, sd, 0))
        Log(L"Warning: some files of the previous installation could not be taken over; they stay in " + aside);
    if (DeleteTreeNoFollow(aside)) Log(L"Removed " + aside);
    else MoveFileExW(aside.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return true;
}

// True when the folder `dir` contains nothing, or only `onlyName`.
static bool HoldsOnly(const std::wstring& dir, const std::wstring& onlyName) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool only = true;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..") && !IEquals(fd.cFileName, onlyName)) only = false;
    } while (only && FindNextFileW(f, &fd));
    FindClose(f);
    return only;
}

// Gives a folder above an all-users install folder the protected permissions,
// if it holds nothing but the way to the install folder. The folder is locked
// first (no FILE_SHARE_DELETE, so it can no longer be renamed) and checked
// through that handle.
static bool TakeOverParent(const std::wstring& dir, const std::wstring& nextName, PSECURITY_DESCRIPTOR sd) {
    EnablePrivilege(SE_RESTORE_NAME);
    EnablePrivilege(SE_TAKE_OWNERSHIP_NAME);
    HANDLE h = CreateFileW(dir.c_str(), WRITE_DAC | WRITE_OWNER | READ_CONTROL | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION fi;
    bool ok = GetFileInformationByHandle(h, &fi) && (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
              !(fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && HoldsOnly(dir, nextName) &&
              SetKernelObjectSecurity(h, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd);
    CloseHandle(h);
    return ok;
}

// The folders above an all-users install folder must not be replaceable by
// users either: whoever could rename C:\Tools could put their own
// C:\Tools\MyApp (with its uninstall.exe) where the Settings > Apps entry, the
// shortcuts and PATH point. Missing ones are created with the protected
// permissions; an existing one users can change is taken over if it holds
// nothing but the way to the install folder, and refused otherwise.
static bool PrepareParents(InstallState& st, PSECURITY_DESCRIPTOR sd, bool systemTree) {
    auto chain = FolderChain(st.dir);
    if (chain.empty()) {
        st.error = L"An installation for all users needs a folder on a local drive, such as one in Program Files:\n" + st.dir;
        return false;
    }
    chain.pop_back();  // the install folder itself: see PrepareAdminDir
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    for (size_t i = 0; i < chain.size(); ++i) {
        const std::wstring& dir = chain[i];
        std::wstring next = i + 1 < chain.size() ? chain[i + 1] : st.dir;
        DWORD attrs = GetFileAttributesW(dir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            if (CreateDirectoryW(dir.c_str(), systemTree ? nullptr : &sa)) st.createdDirs.push_back(dir);
            else if (GetLastError() != ERROR_ALREADY_EXISTS) {
                st.error = L"Unable to create the folder:\n" + dir + L"\n\n" + ErrText(GetLastError());
                return false;
            }
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            st.error = L"The folder\n" + dir + L"\nis a link to another folder. Choose another folder.";
            return false;
        }
        if (CannotBeReplaced(dir)) continue;
        if (!TakeOverParent(dir, next.substr(dir.size() + 1), sd) || !CannotBeReplaced(dir)) {
            st.error = L"Users without administrator rights can change the folder\n" + dir +
                       L"\nwhich contains the install folder, so installing for all users there would not be safe.\n\n"
                       L"Choose a folder in Program Files, or one whose parent folders only administrators can change.";
            return false;
        }
        Log(L"Protected " + dir + L" (users could change it, and it holds only the way to the install folder)");
    }
    return true;
}

// Creates or checks the install folder of an all-users installation (see above).
static bool PrepareAdminDir(InstallState& st) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kAdminDirSddl, SDDL_REVISION_1, &sd, nullptr)) {
        st.error = L"Unable to prepare the folder permissions.\n\n" + ErrText(GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
    bool ok = true;
    DWORD e = 0;
    // In Program Files or Windows, new folders get the protection they inherit.
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    bool systemTree = false;
    for (auto& root : {KnownFolder(FOLDERID_ProgramFiles), KnownFolder(FOLDERID_ProgramFilesX86), std::wstring(win)})
        systemTree |= !root.empty() && IsInside(st.dir, root);
    if (!PrepareParents(st, sd, systemTree)) {
        LocalFree(sd);
        return false;
    }
    DWORD attrs = GetFileAttributesW(st.dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        st.error = L"The folder\n" + st.dir + L"\nis a link to another folder. Choose another folder.";
        ok = false;
    } else if (attrs == INVALID_FILE_ATTRIBUTES) {
        // New folder: created with its protection (in Program Files, with the
        // protection it inherits), so there is no moment when users could add to it.
        if (!CreateDirectoryW(st.dir.c_str(), systemTree ? nullptr : &sa)) { e = GetLastError(); ok = false; }
        if (!ok) st.error = L"Unable to create the folder:\n" + st.dir + L"\n\n" + ErrText(e);
        else st.createdDirs.push_back(st.dir);
        if (ok && !IsAdminOnly(st.dir)) {  // a Program Files whose permissions were changed
            bool link, isDir;
            if (!ResetSecurity(st.dir, sd, link, isDir)) Log(L"Warning: could not protect " + st.dir);
        }
    } else if (!IsAdminOnly(st.dir)) {
        if (!DirHasEntries(st.dir)) {
            // Empty: replace it with a new, protected folder. (A handle someone
            // opened on the old one gives no access to the new one.)
            if (!RemoveDirectoryW(st.dir.c_str()) || !CreateDirectoryW(st.dir.c_str(), &sa)) {
                st.error = L"Unable to set up the folder\n" + st.dir + L"\nso that only administrators can change it.\n\n" +
                           ErrText(GetLastError());
                ok = false;
            } else {
                Log(L"Replaced " + st.dir + L" with a folder only administrators can change");
            }
        } else if (!Exists(PathIn(st.dir, L"uninstall.dat"))) {
            st.error = L"The folder\n" + st.dir + L"\nalready contains files, and users without administrator rights can change "
                       L"it, so installing for all users there would not be safe.\n\nChoose an empty folder or one in Program Files.";
            ok = false;
        } else {
            // An installation by an older SetupBuilder, which did not protect the
            // folder: take it over. Its uninstall.dat may have been edited, so
            // WriteUninstaller keeps only its records for files inside the folder.
            EnablePrivilege(SE_RESTORE_NAME);
            EnablePrivilege(SE_TAKE_OWNERSHIP_NAME);
            if (!RebuildOldInstallDir(st.dir, sd, st.error)) {
                ok = false;
            } else {
                st.oldLogTrusted = false;
                Log(L"Protected " + st.dir + L" (users could change it); records outside it in uninstall.dat are dropped");
            }
        }
    }
    if (ok && !ChainCannotBeReplaced(st.dir)) {
        st.error = L"Users without administrator rights could replace the folder\n" + st.dir +
                   L"\nor one that contains it, so installing for all users there would not be safe.\n\n"
                   L"Choose a folder in Program Files.";
        ok = false;
    }
    LocalFree(sd);
    return ok;
}
static bool CheckFilesInUse(const std::vector<std::wstring>& files, bool allowCancel);

// Before an update changes anything: programs that have files of the existing
// installation open are listed, and the user closes them, goes on or cancels.
// Only files inside the install folder are looked at.
static bool CheckInstallFilesInUse(const InstallState& st) {
    std::vector<std::wstring> files;
    for (auto& [t, p] : st.oldLog)
        if (t == L'F' && IsInside(p, st.dir)) files.push_back(p);
    if (files.empty()) return true;
    NotifyText(WM_APP_STATUS, L"Checking for programs that use the files...");
    return CheckFilesInUse(files, true);
}

static int DoInstall(InstallState& st) {
    Log(L"Destination: " + st.dir);
    NotifyText(WM_APP_STATUS, L"Preparing to install...");
    NotifyProgress(-1);

    // Checked before anything is changed: without the records of the existing
    // installation, the new uninstall.dat would forget what it installed.
    const std::wstring dat = PathIn(st.dir, L"uninstall.dat");
    auto readOldLog = [&] {
        st.oldLog.clear();
        std::wstring why;
        if (ReadUninstallLog(dat, st.oldLog, &why) != LogFile::Unreadable || !cfg.GetBool(L"Uninstaller", true)) return true;
        st.error = why;
        return false;
    };
    if (!readOldLog()) {
        if (!g_cancel) return RESULT_FAILED;
        st.untouched = true;
        return RESULT_CANCELLED;
    }
    // Readable now, but not when the component selection was taken from it: the
    // defaults shown (or used silently) could remove components.
    if (!g.compUnknownDir.empty() && CanonicalPath(g.compUnknownDir) == CanonicalPath(st.dir)) {
        st.error = L"The list of installed files could not be read when setup started:\n" + dat +
                   L"\n\nNothing has been changed. Please run setup again.";
        return RESULT_FAILED;
    }

    DWORD e;
    if (g.admin && g.elevated) {
        if (!PrepareAdminDir(st)) return RESULT_FAILED;
    } else if (!EnsureDir(st.dir, &st.createdDirs, e)) {
        st.error = L"Unable to create the folder:\n" + st.dir + L"\n\n" + ErrText(e);
        return RESULT_FAILED;
    }
    // Again, now that users can no longer change an all-users install folder.
    if (g.admin && g.elevated && !readOldLog()) return RESULT_FAILED;
    AddUninstallDirs(st, st.dir);
    // Folders above it that setup had to create ("Vendor" in Vendor\App) go with
    // the app too, when they are empty by then.
    for (auto& d : st.createdDirs)
        if (IsInside(st.dir, d) && !IEquals(d, KnownFolder(FOLDERID_UserProgramFiles))) st.uninstallDirs.insert(d);
    RemoveStaleBackups(st.dir);
    if (!CheckInstallFilesInUse(st)) {
        st.untouched = true;  // the rollback only removes the folders created above
        return RESULT_CANCELLED;
    }

    int r = ExtractPayload(st);
    if (r != RESULT_OK) return r;

    for (size_t i = 0; i < cfg.shortcuts.size(); ++i) {
        if (g_cancel) return RESULT_CANCELLED;
        const ShortcutEntry& s = cfg.shortcuts[i];
        std::wstring folder = ShortcutFolder(s.location);
        if (folder.empty()) { st.warnings.push_back(L"Unknown shortcut location: " + s.location); continue; }
        std::wstring lnk = folder + L"\\" + ExpandConstants(s.name) + L".lnk";
        if (!ComponentsSelected(s.components)) {  // removed if an earlier installation created it
            st.deselected.insert(Lower(lnk));
            continue;
        }
        if (i >= st.shortcutSelected.size() || !st.shortcutSelected[i]) continue;
        if (!CheckPasses(s.check, L"shortcut " + s.name)) continue;
        NotifyText(WM_APP_STATUS, L"Creating shortcuts...");
        NotifyText(WM_APP_FILE, lnk);
        std::vector<std::wstring> made;
        if (!EnsureDir(ParentDir(lnk), &made, e)) {
            st.warnings.push_back(L"Unable to create the shortcut " + lnk + L"\n" + ErrText(e));
            continue;
        }
        st.createdDirs.insert(st.createdDirs.end(), made.begin(), made.end());
        st.uninstallDirs.insert(made.begin(), made.end());
        std::wstring berr;
        size_t backups = st.backups.size();
        if (!BackupBeforeWrite(st, lnk, berr)) {
            st.warnings.push_back(L"Unable to replace the shortcut " + lnk);
            continue;
        }
        bool existed = Exists(lnk);
        HRESULT hr = CreateLink(lnk, s);
        if (FAILED(hr)) {
            if (!existed) DeleteFileW(lnk.c_str());  // an incomplete one
            bool kept = st.backups.size() > backups && RestoreLastBackup(st);
            st.warnings.push_back(L"Unable to create the shortcut " + lnk + L"\n" + ErrText((DWORD)hr) +
                                  (kept ? L"\nThe existing shortcut was kept." : L""));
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
    FinishUpdate(st);
    g_guard.ReleaseAll();  // all file work is done
    NotifyText(WM_APP_STATUS, L"Registering...");
    NotifyText(WM_APP_FILE, L"");
    RemoveDeselected(st);
    ApplyRegistry(st);
    ApplyAssociations(st);
    ApplyPath(st);
    if (st.logDirty && cfg.GetBool(L"Uninstaller", true)) {
        std::wstring err;
        if (!WriteUninstallLog(PathIn(st.dir, L"uninstall.dat"), st.logEntries, err)) st.warnings.push_back(err);
    }

    // Registered after the point of no return so a rollback never leaves a stale entry.
    if (RegisterInAppsList()) {
        std::wstring err;
        if (!WriteAppsListEntry(st, err)) st.warnings.push_back(err);
    }

    for (auto& run : cfg.run) {
        if (HasFlag(run.flags, L"postinstall")) continue;
        if (!ComponentsSelected(run.components) || !CheckPasses(run.check, run.file)) continue;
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
        if (!GuardParent(*it)) continue;
        SetFileAttributesW(it->c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(it->c_str());
    }
    // Put back the files an update replaced.
    size_t restored = 0;
    for (auto it = st.backups.rbegin(); it != st.backups.rend(); ++it) {
        if (!GuardParent(it->original)) {
            Log(L"Could not restore " + it->original + L"; the previous version is in " + it->saved);
            continue;
        }
        if (MoveFileExW(it->saved.c_str(), it->original.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
            SetFileAttributesW(it->original.c_str(), it->attrs);
            ++restored;
        } else {
            Log(L"Could not restore " + it->original + L" (" + ErrText(GetLastError()) + L"); the previous version is in " + it->saved);
        }
    }
    if (!st.backups.empty()) Log(L"Restored " + std::to_wstring(restored) + L" of " + std::to_wstring(st.backups.size()) + L" replaced file(s)");
    g_guard.ReleaseAll();  // the folders may be removed now
    if (!st.backupDir.empty() && restored == st.backups.size()) RemoveDirectoryW(st.backupDir.c_str());
    for (auto it = st.createdDirs.rbegin(); it != st.createdDirs.rend(); ++it) RemoveDirectoryW(it->c_str());
}

static DWORD WINAPI InstallThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = DoInstall(g_st);
    for (auto& w : g_st.warnings) Log(L"Warning: " + w);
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
    if (r.dir[1] == L':' && GetDriveTypeW(r.dir.substr(0, 3).c_str()) == DRIVE_NO_ROOT_DIR) {
        r.error = L"There is no drive " + r.dir.substr(0, 2) + L" on this computer. Choose another folder.";
        return r;
    }
    // An update stays in its folder: installing elsewhere would point the
    // Settings > Apps entry at the new folder and leave the old one (with its
    // uninstaller) behind, removable only by hand.
    if (!g.prevDir.empty() && CanonicalPath(r.dir) != CanonicalPath(g.prevDir)) {
        r.error = g.appName + L" is already installed in\n" + g.prevDir + L"\n\nTo move it to another folder, uninstall it first, then "
                  L"install it into the new folder.";
        return r;
    }
    r.existsNonEmpty = IsDir(r.dir) && DirHasEntries(r.dir) && !Exists(PathIn(r.dir, L"uninstall.dat"));
    if (g.admin && g.elevated) {  // the same rules as PrepareAdminDir and PrepareParents
        if (r.existsNonEmpty && !IsAdminOnly(r.dir)) {
            r.error = L"This folder already contains files, and users without administrator rights can change it, so "
                      L"installing for all users there would not be safe.\n\nChoose an empty folder or one in Program Files.";
            return r;
        }
        auto chain = FolderChain(r.dir);
        if (chain.empty()) {
            r.error = L"An installation for all users needs a folder on a local drive, such as one in Program Files.";
            return r;
        }
        for (size_t i = 0; i + 1 < chain.size(); ++i) {
            DWORD a = GetFileAttributesW(chain[i].c_str());
            if (a == INVALID_FILE_ATTRIBUTES) break;  // created with protection
            bool link = (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (link || (!CannotBeReplaced(chain[i]) && !HoldsOnly(chain[i], chain[i + 1].substr(chain[i].size() + 1)))) {
                r.error = L"Users without administrator rights can change the folder\n" + chain[i] +
                          L"\nwhich would contain the install folder, so installing for all users there would not be safe.\n\n"
                          L"Choose a folder in Program Files, or one whose parent folders only administrators can change.";
                return r;
            }
        }
    }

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
    if (g.comps) SendMessageW(g.comps, WM_SETFONT, (WPARAM)g.font, TRUE);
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
    if (g.comps) {
        MoveWindow(g.comps, x, S(118), w, lineY - S(36) - S(118), TRUE);
        RECT rc;
        GetClientRect(g.comps, &rc);
        int sizeW = S(80);
        ListView_SetColumnWidth(g.comps, 0, rc.right - sizeW);
        ListView_SetColumnWidth(g.comps, 1, sizeW);
    }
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
    if (!cfg.components.empty()) {
        s += L"\r\n\r\nSelected components:";
        for (auto& c : cfg.components)
            if (ComponentSelected(c.name)) s += L"\r\n      " + c.desc;
    }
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

// Whether Finish-page checkbox k is offered: its components were installed and
// its Check: passes. Evaluated once, after installing, so that a Check: can test
// for installed files (fileexists({app}\x.exe)) and use the chosen folder.
static bool RunOffered(size_t k) {
    if (g.runOffered.size() != g.runChecks.size()) {
        g.runOffered.clear();
        for (size_t i = 0; i < g.runChecks.size(); ++i) {
            const RunEntry& r = cfg.run[g.runEntry[i]];
            g.runOffered.push_back(ComponentsSelected(r.components) && CheckPasses(r.check, r.file));
        }
    }
    return g.runOffered[k];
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
    if (g.comps) show(g.comps, p == PG_COMPONENTS);
    show(g.memo, p == PG_READY);
    show(g.status, p == PG_INSTALL);
    show(g.file, p == PG_INSTALL);
    show(g.progress, p == PG_INSTALL);
    for (size_t k = 0; k < g.runChecks.size(); ++k)
        show(g.runChecks[k], p == PG_FINISH && g.success && RunOffered(k));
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
    COLORREF text = GetSysColor(COLOR_WINDOWTEXT);  // on COLOR_WINDOW: white, except in high contrast themes
    const std::wstring& app = g.appName;
    int p = CurPage();

    if (p == PG_WELCOME || p == PG_FINISH) {
        RECT body = {0, 0, W, lineY};
        FillRect(dc, &body, GetSysColorBrush(COLOR_WINDOW));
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
            for (size_t k = 0; k < g.runChecks.size(); ++k) {
                if (!RunOffered(k)) continue;
                MoveWindow(g.runChecks[k], x, y, w, S(20), TRUE);
                y += S(24);
            }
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
        FillRect(dc, &head, GetSysColorBrush(COLOR_WINDOW));
        int iconSize = GetSystemMetricsForDpi(SM_CXICON, g.dpi);
        DrawIconEx(dc, W - S(16) - iconSize, (S(kHeaderH) - iconSize) / 2, g.iconBig, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        int hw = W - S(80) - iconSize;
        std::wstring title, sub;
        switch (p) {
        case PG_LICENSE: title = L"License Agreement"; sub = L"Please read the following important information before continuing."; break;
        case PG_INFO:    title = L"Information"; sub = L"Please read the following important information before continuing."; break;
        case PG_DIR:     title = L"Select Destination Location"; sub = L"Where should " + app + L" be installed?"; break;
        case PG_COMPONENTS: title = L"Select Components"; sub = L"Which components should be installed?"; break;
        case PG_TASKS:   title = L"Select Additional Tasks"; sub = L"Which additional tasks should be performed?"; break;
        case PG_READY:   title = L"Ready to Install"; sub = L"Setup is now ready to begin installing " + app + L" on your computer."; break;
        default:         title = L"Installing"; sub = L"Please wait while Setup installs " + app + L" on your computer."; break;
        }
        DrawBlock(dc, g.bold, text, title, S(20), S(12), hw);
        DrawBlock(dc, g.font, text, sub, S(36), S(30), hw);
        text = GetSysColor(COLOR_BTNTEXT);  // the rest of the page is on COLOR_BTNFACE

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
        case PG_COMPONENTS:
            DrawBlock(dc, g.font, text, L"Select the components you want to install; clear the components you do not want "
                                        L"to install. Click Next when you are ready to continue.", x, y, w);
            DrawBlock(dc, g.font, text, L"Current selection requires at least " + FormatSize(g.requiredBytes) + L" of disk space.",
                      x, lineY - S(28), w);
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
    std::vector<BYTE> buf;
    if (!GetTextRes(res, buf) || buf.empty()) return nullptr;
    const BYTE* data = buf.data();
    DWORD size = (DWORD)buf.size();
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
        if (!HasFlag(r.flags, L"postinstall") || !pick(i, r) || !ComponentsSelected(r.components) || !CheckPasses(r.check, r.file)) continue;
        std::wstring err;
        bool asUser = !HasFlag(r.flags, L"runascurrentuser");
        AllowSetForegroundWindow(ASFW_ANY);  // it may open its window in front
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
                if (!HasFlag(r.flags, L"postinstall")) continue;  // Check: is evaluated after installing (RunOffered)
                HWND h = mk(L"BUTTON", RunCheckText(r), WS_TABSTOP | BS_AUTOCHECKBOX, IDC_RUN0 + (int)g.runChecks.size());
                SendMessageW(h, BM_SETCHECK, HasFlag(r.flags, L"unchecked") ? BST_UNCHECKED : BST_CHECKED, 0);
                g.runChecks.push_back(h);
                g.runEntry.push_back(i);
            }
        }

        if (!cfg.components.empty()) {
            g.comps = mk(WC_LISTVIEWW, L"", WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_NOCOLUMNHEADER | LVS_SHOWSELALWAYS,
                         IDC_COMPONENTS);
            ListView_SetExtendedListViewStyle(g.comps, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW col = {LVCF_WIDTH};
            col.cx = 100;
            ListView_InsertColumn(g.comps, 0, &col);
            col.mask |= LVCF_FMT;
            col.fmt = LVCFMT_RIGHT;
            ListView_InsertColumn(g.comps, 1, &col);
            g.compsLoading = true;
            for (size_t i = 0; i < cfg.components.size(); ++i) {
                const ComponentEntry& c = cfg.components[i];
                std::wstring text = c.desc + (HasFlag(c.flags, L"fixed") ? L" (required)" : L"");
                LVITEMW it = {LVIF_TEXT | LVIF_PARAM};
                it.iItem = (int)i;
                it.pszText = text.data();
                it.lParam = (LPARAM)i;
                ListView_InsertItem(g.comps, &it);
                ULONGLONG bytes = _wcstoui64(c.size.c_str(), nullptr, 10);
                std::wstring size = bytes ? FormatSize(bytes) : L"";
                ListView_SetItemText(g.comps, (int)i, 1, size.data());
                ListView_SetCheckState(g.comps, (int)i, ComponentSelected(c.name));
            }
            g.compsLoading = false;
        }

        g.pages = {PG_WELCOME};
        if (g.license) g.pages.push_back(PG_LICENSE);
        if (g.info) g.pages.push_back(PG_INFO);
        if (cfg.GetBool(L"AllowChangeDir", true)) g.pages.push_back(PG_DIR);
        if (g.comps) g.pages.push_back(PG_COMPONENTS);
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
        SetTextColor(dc, GetSysColor(white ? COLOR_WINDOWTEXT : COLOR_BTNTEXT));
        return (LRESULT)(white ? GetSysColorBrush(COLOR_WINDOW) : GetSysColorBrush(COLOR_BTNFACE));
    }
    case WM_NOTIFY: {
        NMHDR* nm = (NMHDR*)lp;
        if (g.comps && nm->hwndFrom == g.comps && (nm->code == LVN_ITEMCHANGING || nm->code == LVN_ITEMCHANGED)) {
            NMLISTVIEW* lv = (NMLISTVIEW*)lp;
            if (!(lv->uChanged & LVIF_STATE) || ((lv->uNewState ^ lv->uOldState) & LVIS_STATEIMAGEMASK) == 0) return FALSE;
            if (lv->iItem < 0 || lv->iItem >= (int)cfg.components.size()) return FALSE;
            const ComponentEntry& c = cfg.components[lv->iItem];
            bool checked = (lv->uNewState & LVIS_STATEIMAGEMASK) == INDEXTOSTATEIMAGEMASK(2);
            bool initializing = (lv->uOldState & LVIS_STATEIMAGEMASK) == 0;  // the list setting up its check boxes
            if (initializing || g.compsLoading) return FALSE;
            if (nm->code == LVN_ITEMCHANGING) return HasFlag(c.flags, L"fixed") && !checked;  // TRUE blocks unchecking a required component
            g.compSel[c.name] = checked;
            UpdateRequiredBytes();
            InvalidateRect(hwnd, nullptr, TRUE);  // "Current selection requires at least ..."
            return 0;
        }
        if (nm->code == EN_LINK) {
            ENLINK* link = (ENLINK*)lp;
            if (link->msg == WM_LBUTTONUP) OpenLink(RichEditLinkUrl(nm->hwndFrom, link->chrg), hwnd);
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
        if (g.success && !g_st.warnings.empty()) {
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
    LoadLibraryExW(L"Msftedit.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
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
static std::wstring g_uninstError;  // why the uninstaller stopped before removing anything
// NSIS-style in-place uninstall (`uninstall.exe _?=<dir>`): the caller waits for
// this process and deletes uninstall.exe itself afterwards.
static bool g_inPlaceUninstall = false;
// The stage-1 uninstall.exe is still running while stage 2 removes the files
// (it waits for the result), so DoUninstall leaves it and the folders that
// contain it for FinishDeferredRemoval, after stage 1 has exited.
static std::wstring g_deferredExe;
static std::vector<std::wstring> g_uninstDirs;  // deepest first
static bool g_uninstRan = false;
static bool g_closeApps = false;  // /CLOSEAPPS: silent runs ask programs using the files to close
static void DeleteTree(const std::wstring& dir);

// The component selection: each component's default, then what an existing
// installation in `dir` had (components it did not know keep their default),
// then /COMPONENTS= (exactly those, plus the fixed ones). Returns false if the
// list names an unknown component. `known`: the records of uninstall.dat, if
// the caller has read it.
static bool LoadComponents(const std::wstring& dir, const std::wstring& list, bool hasList, const LogRecords* known = nullptr) {
    g.compSel.clear();
    g.compInstalled.clear();
    g.compUnknownDir.clear();
    for (auto& c : cfg.components) g.compSel[c.name] = !HasFlag(c.flags, L"unchecked");
    LogRecords entries;
    if (known) entries = *known;
    else if (!cfg.components.empty() && ReadUninstallLog(PathIn(dir, L"uninstall.dat"), entries) == LogFile::Unreadable && !hasList)
        g.compUnknownDir = dir;
    bool remembered = false;
    for (auto& [t, p] : entries) {
        if (t != L'C') continue;
        size_t sep = p.find(L'\x1F');
        std::wstring name = Lower(p.substr(0, sep));
        if (sep != std::wstring::npos && g.compSel.count(name)) {
            g.compSel[name] = p.substr(sep + 1) == L"1";
            if (g.compSel[name]) g.compInstalled.insert(name);
            remembered = true;
        }
    }
    if (remembered) Log(L"Components of the existing installation: " + ComponentsSummary());
    bool ok = true;
    if (hasList) {
        for (auto& [n, sel] : g.compSel) sel = false;
        std::wstring spaced = list;
        std::replace(spaced.begin(), spaced.end(), L',', L' ');
        for (auto& n : Words(spaced)) {
            if (g.compSel.count(Lower(n))) {
                g.compSel[Lower(n)] = true;
            } else {
                Log(L"/COMPONENTS: unknown component \"" + n + L"\"");
                ok = false;
            }
        }
    }
    for (auto& c : cfg.components)
        if (HasFlag(c.flags, L"fixed")) g.compSel[c.name] = true;
    UpdateRequiredBytes();
    return ok;
}

// Undoes the registry, association and PATH changes recorded in uninstall.dat
// (see ApplyRegistry): values first, then key trees, then keys left empty.
static void UndoSystemChanges(const std::vector<std::pair<wchar_t, std::wstring>>& entries) {
    auto split = [](const std::wstring& s, std::wstring& a, std::wstring& b) {
        size_t p = s.find(L'\x1F');
        a = p == std::wstring::npos ? s : s.substr(0, p);
        b = p == std::wstring::npos ? L"" : s.substr(p + 1);
    };
    auto open = [](const std::wstring& path, HKEY& root, std::wstring& sub) {
        REGSAM view;
        return ParseRegPath(path, root, sub, view);
    };
    std::vector<std::wstring> empties;
    for (int pass = 0; pass < 2; ++pass)
        for (auto& [t, p] : entries) {
            HKEY root; std::wstring sub, key, extra;
            split(p, key, extra);
            if (pass == 0 && (t == L'V' || t == L'A')) {
                if (!open(key, root, sub)) continue;
                HKEY k;
                if (RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ | KEY_WRITE, &k) != ERROR_SUCCESS) continue;
                bool del = t == L'V';
                if (t == L'A') {  // the extension's default handler, only if it is still ours
                    wchar_t buf[512]; DWORD size = sizeof(buf), type = 0;
                    del = RegQueryValueExW(k, L"", nullptr, &type, (BYTE*)buf, &size) == ERROR_SUCCESS && type == REG_SZ &&
                          IEquals(buf, extra);
                }
                if (del && RegDeleteValueW(k, t == L'A' ? L"" : extra.c_str()) == ERROR_SUCCESS)
                    Log(L"Removed registry value: " + key + L"\\" + (t == L'A' || extra.empty() ? L"(Default)" : extra));
                RegCloseKey(k);
            } else if (pass == 0 && t == L'N') {
                HKEY r = IEquals(key, L"HKLM") ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
                if (ChangePath(r, extra, false)) Log(L"Removed from PATH: " + extra);
            } else if (pass == 1 && (t == L'K' || t == L'O')) {
                if (!open(key, root, sub) || sub.empty()) continue;
                if (IsSharedRegKey(sub)) {  // recorded by an installer of an older SetupBuilder
                    Log(L"Registry key is shared with other programs; left in place: " + key);
                    continue;
                }
                if (t == L'O') {  // a ProgId or protocol: only while it still opens this installation
                    std::wstring cmd = ReadRegString(root, sub + L"\\shell\\open\\command", nullptr);
                    if (!cmd.empty() && Lower(cmd).find(Lower(PathIn(g.installDir, L""))) == std::wstring::npos) {
                        Log(L"Registry key now belongs to another program; left in place: " + key);
                        continue;
                    }
                }
                if (RegDeleteTreeW(root, sub.c_str()) == ERROR_SUCCESS) {
                    RegDeleteKeyExW(root, sub.c_str(), KEY_WOW64_64KEY, 0);
                    Log(L"Removed registry key: " + key);
                }
            } else if (pass == 1 && t == L'E') {
                empties.push_back(key);
            }
        }
    std::sort(empties.begin(), empties.end(), [](const std::wstring& x, const std::wstring& y) { return x.size() > y.size(); });
    for (auto& key : empties) {
        HKEY root, k; std::wstring sub;
        if (!open(key, root, sub) || sub.empty() || RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        DWORD subkeys = 1, values = 1;
        RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr);
        RegCloseKey(k);
        if (!subkeys && !values && RegDeleteKeyExW(root, sub.c_str(), KEY_WOW64_64KEY, 0) == ERROR_SUCCESS)
            Log(L"Removed empty registry key: " + key);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

// ---- Files in use ----------------------------------------------------------
// The Restart Manager lists the programs that have any of the files open (or
// loaded, for an .exe or .dll). This process is never listed.
struct FilesInUse {
    DWORD session = 0;
    bool open = false;
    std::vector<RM_PROCESS_INFO> apps;

    explicit FilesInUse(const std::vector<std::wstring>& paths) {
        WCHAR key[CCH_RM_SESSION_KEY + 1] = {};
        if (RmStartSession(&session, 0, key) != ERROR_SUCCESS) return;
        open = true;
        std::vector<LPCWSTR> p;
        for (auto& s : paths) p.push_back(s.c_str());
        for (size_t i = 0; i < p.size(); i += 512) {
            UINT n = (UINT)std::min<size_t>(512, p.size() - i);
            if (RmRegisterResources(session, n, p.data() + i, 0, nullptr, 0, nullptr) != ERROR_SUCCESS) { Close(); return; }
        }
        Refresh();
    }
    ~FilesInUse() { Close(); }
    FilesInUse(const FilesInUse&) = delete;
    FilesInUse& operator=(const FilesInUse&) = delete;

    void Close() {
        if (open) RmEndSession(session);
        open = false;
    }
    // The same process (not a later one with a reused ID) and not yet exited.
    static bool StillRunning(const RM_UNIQUE_PROCESS& p) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.dwProcessId);
        if (!h) return GetLastError() == ERROR_ACCESS_DENIED;  // exists, but we may not look at it
        FILETIME created, exited, k, u;
        DWORD code = 0;
        bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
        if (alive && GetProcessTimes(h, &created, &exited, &k, &u))
            alive = CompareFileTime(&created, &p.ProcessStartTime) == 0;
        CloseHandle(h);
        return alive;
    }
    void Refresh() {
        apps.clear();
        if (!open) return;
        for (int tries = 0; tries < 5; ++tries) {
            UINT needed = 0, count = (UINT)apps.size();
            DWORD reasons = 0;
            DWORD r = RmGetList(session, &needed, &count, apps.empty() ? nullptr : apps.data(), &reasons);
            if (r == ERROR_SUCCESS) { apps.resize(count); break; }
            if (r != ERROR_MORE_DATA) { apps.clear(); break; }
            apps.resize(needed + 4);
        }
        // A session keeps listing programs after they exit (as RmStatusStopped or
        // RmStatusStoppedOther), so keep only those that are still running.
        DWORD self = GetCurrentProcessId();
        apps.erase(std::remove_if(apps.begin(), apps.end(), [&](const RM_PROCESS_INFO& a) {
                       return a.Process.dwProcessId == self || (a.AppStatus & (RmStatusStopped | RmStatusStoppedOther)) ||
                              !StillRunning(a.Process);
                   }),
                   apps.end());
    }
    std::wstring Names() const {
        std::set<std::wstring> seen;
        std::wstring s;
        for (auto& a : apps) {
            std::wstring n = a.strAppName[0] ? a.strAppName : L"Process " + std::to_wstring(a.Process.dwProcessId);
            if (!seen.insert(Lower(n)).second) continue;
            s += L"\n    " + n;
        }
        return s;
    }
    // Explorer, critical processes and services are never closed: nothing would
    // start Explorer again (no RmRestart), and a stopped service stays stopped.
    // Neither are programs of other signed-in users (an elevated all-users
    // setup could otherwise close them).
    static bool MayClose(const RM_PROCESS_INFO& a) {
        if (a.ApplicationType == RmExplorer || a.ApplicationType == RmCritical || a.ApplicationType == RmService) return false;
        DWORD mine = 0, theirs = 0;
        return ProcessIdToSessionId(GetCurrentProcessId(), &mine) && ProcessIdToSessionId(a.Process.dwProcessId, &theirs) &&
               mine == theirs;
    }
    bool AnyClosable() const {
        for (auto& a : apps) if (MayClose(a)) return true;
        return false;
    }
    // Asks the programs to close (as Windows does when it shuts down); true if they did.
    bool Shutdown() {
        if (!open) return false;
        // RmShutdown acts on what is using the files when it runs, so look again
        // right before it and exclude everything that may not be closed. Explorer
        // is excluded by name as well, in case it starts using a file in between.
        Refresh();
        wchar_t explorer[MAX_PATH];
        if (GetWindowsDirectoryW(explorer, MAX_PATH)) {
            std::wstring e = std::wstring(explorer) + L"\\explorer.exe";
            RmAddFilter(session, e.c_str(), nullptr, nullptr, RmNoShutdown);
        }
        for (auto& a : apps) {
            if (MayClose(a)) continue;
            RM_UNIQUE_PROCESS p = a.Process;
            RmAddFilter(session, nullptr, &p, nullptr, RmNoShutdown);
        }
        DWORD r = RmShutdown(session, 0, nullptr);
        Log(L"Asked the programs using the files to close: " + std::wstring(r == ERROR_SUCCESS ? L"done" : ErrText(r)));
        Refresh();
        return apps.empty();
    }
};

static HICON LoadMainIcon() {
    return (HICON)LoadImageW(g.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
}

static bool IsUninstaller() { return IEquals(cfg.Get(L"Mode"), L"uninstall"); }

// A task dialog over the setup or uninstaller window (or on its own for the classic uninstaller).
static int UninstallDialog(const std::wstring& main, const std::wstring& content, const TASKDIALOG_BUTTON* buttons, UINT count,
                           TASKDIALOG_COMMON_BUTTON_FLAGS common, int def) {
    std::wstring title = IsUninstaller() ? g.appName + L" Uninstall" : L"Setup - " + g.appName;
    TASKDIALOGCONFIG c = {sizeof(c)};
    c.hwndParent = g.wnd;
    c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW;
    c.pszWindowTitle = title.c_str();
    c.pszMainInstruction = main.c_str();
    c.pszContent = content.c_str();
    c.pButtons = buttons;
    c.cButtons = count;
    c.dwCommonButtons = common;
    c.nDefaultButton = def;
    c.cxWidth = 300;
    c.pszMainIcon = TD_WARNING_ICON;
    int pressed = 0;
    if (FAILED(TaskDialogIndirect(&c, &pressed, nullptr, nullptr))) return 0;
    return pressed;
}

// If programs have files of the app open, the user closes them (or lets
// setup or the uninstaller ask them to close), continues anyway, or - while
// nothing has been changed yet (allowCancel) - cancels. Returns false to cancel.
// Silent runs go on, after asking the programs to close with /CLOSEAPPS.
static bool CheckFilesInUse(const std::vector<std::wstring>& files, bool allowCancel) {
    // Asking the Restart Manager about every file is slow: it checks each one
    // against every process (about 30 s for 1,300 files). So first try to open
    // each file exclusively for writing, as replacing or deleting it will: that
    // takes milliseconds. Only files that fail are in use in a way that matters,
    // and only for those the Restart Manager finds the programs. (A program
    // that has a file open but lets others change it, such as a search
    // indexer, does not block anything and is not reported.)
    std::vector<std::wstring> check;
    for (auto& f : files) {
        if (g_inPlaceUninstall && IEquals(f, g.exePath)) continue;
        if (!g_deferredExe.empty() && IEquals(f, g_deferredExe)) continue;  // stage 1, which waits for this one
        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); continue; }  // free
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) continue;
        check.push_back(f);  // in use, or not writable (read-only): let the Restart Manager look
    }
    // A program that has just closed (an app that is being updated), or a virus
    // scanner, can hold a file a moment longer: wait for that before asking.
    for (int i = 0; i < 15 && !check.empty(); ++i) {
        Sleep(100);
        check.erase(std::remove_if(check.begin(), check.end(), [](const std::wstring& f) {
                        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                        return h != INVALID_HANDLE_VALUE;
                    }),
                    check.end());
    }
    if (check.empty()) return true;
    bool uninstalling = IsUninstaller();
    FilesInUse fu(check);
    while (!fu.apps.empty()) {
        Log(L"Files are in use by:" + fu.Names());
        if (g.silent) {
            if (g_closeApps && fu.AnyClosable() && fu.Shutdown()) break;
            // Uninstall: those files are reported as not removed. Setup: it fails
            // (and rolls back) on the first file it cannot replace.
            return true;
        }
        std::vector<TASKDIALOG_BUTTON> b;
        if (fu.AnyClosable())
            b.push_back({101, uninstalling ? L"Close the programs and continue\nThe uninstaller asks them to close. They may ask you to save your work."
                                           : L"Close the programs and continue\nSetup asks them to close. They may ask you to save your work."});
        b.push_back({102, uninstalling ? L"Continue without closing them\nFiles that are still in use are left behind."
                                       : L"Continue without closing them\nSetup asks again for each file it cannot replace."});
        int r = UninstallDialog(L"Some programs are using files of " + g.appName,
                                L"Close these programs, then click Retry:\n" + fu.Names(), b.data(), (UINT)b.size(),
                                TDCBF_RETRY_BUTTON | (allowCancel ? TDCBF_CANCEL_BUTTON : 0), b[0].nButtonID);
        if (r == 101) {
            if (fu.Shutdown()) break;
            continue;  // some are still running: ask again with what is left
        }
        if (r == IDRETRY) { fu.Refresh(); continue; }
        if (r == IDCANCEL && allowCancel) {
            Log(uninstalling ? L"Uninstall cancelled: files in use" : L"Setup cancelled: files in use");
            return false;
        }
        // 102, or the dialog could not be shown (0): go on rather than never uninstalling.
        Log(r == 102 ? L"Continuing with files in use" : L"Continuing with files in use (no answer from the dialog)");
        break;
    }
    return true;
}
// Deletes one file, asking what to do when it cannot be deleted.
// skipAll is set when the user chooses to skip every further failure.
static bool DeleteUninstallFile(const std::wstring& path, bool& skipAll) {
    for (;;) {
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        DWORD e = 0;
        for (int k = 0; k < 5; ++k) {
            if (DeleteFileW(path.c_str()) || (e = GetLastError()) == ERROR_FILE_NOT_FOUND) return true;
            Sleep(200);
        }
        if (g.silent || skipAll) return false;
        std::wstring content = path + L"\n\n" + ErrText(e);
        {
            FilesInUse fu({path});
            if (!fu.apps.empty()) content += L"\nIt is in use by:" + fu.Names() + L"\n\nClose it, then click Retry.";
        }
        TASKDIALOG_BUTTON b[] = {{103, L"Skip this file\nIt is left behind; you can delete it yourself later."},
                                 {104, L"Skip all files that cannot be removed"}};
        int r = UninstallDialog(L"A file could not be removed", content, b, ARRAYSIZE(b), TDCBF_RETRY_BUTTON, IDRETRY);
        if (r == IDRETRY) continue;
        if (r == 104) skipAll = true;
        return false;
    }
}

// ---- [UninstallDelete] ---------------------------------------------------------
// The folders involved may be writable by users (ProgramData, an older
// all-users {app}), while an all-users uninstall runs elevated, so the same
// LockedDir locking as g_guard is used (see there).

// Removes a folder and everything in it; a link or junction (at any depth) is
// removed itself. Returns false if something stayed.
static bool DeleteTreeNoFollow(const std::wstring& dir) {
    LockedDir lock(dir);
    if (!lock.ok()) return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
    if (lock.link || !lock.dir) {
        lock.Release();
        if (lock.dir) return RemoveDirectoryW(dir.c_str()) || DeleteFileW(dir.c_str());
        SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
        return DeleteFileW(dir.c_str()) != 0;
    }
    bool all = true;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring p = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                all &= DeleteTreeNoFollow(p);  // checks again through its own handle
            } else {  // a file, or a file symlink: DeleteFile removes the name only
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                all &= DeleteFileW(p.c_str()) != 0;
            }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    lock.Release();
    return RemoveDirectoryW(dir.c_str()) && all;
}

static bool IsPerUserConstant(const std::wstring& root) {
    return IEquals(root, L"{localappdata}") || IEquals(root, L"{appdata}") || IEquals(root, L"{userdocs}");
}

// [UninstallDelete]: files and folders the app created that setup did not
// install (logs, caches). Runs after the installed files are removed.
static void DeleteExtras() {
    for (auto& d : cfg.uninstallDelete) {
        if (!ComponentsSelected(d.components) || !CheckPasses(d.check, d.name)) continue;
        std::wstring err = UninstallDeleteError(d.type, d.name);
        if (!err.empty()) { Log(L"[UninstallDelete] skipped " + d.name + L": " + err); continue; }
        std::wstring name = d.name;
        std::replace(name.begin(), name.end(), L'/', L'\\');
        size_t sep = name.find(L'\\');
        std::wstring rootConst = name.substr(0, sep);
        // In an all-users uninstall, {localappdata} & co. would be the profile
        // of whoever runs it (an administrator, or SYSTEM), not the app's user.
        if (g.admin && IsPerUserConstant(rootConst)) {
            Log(L"[UninstallDelete] skipped " + d.name + L": per-user folders are not cleaned up by an all-users uninstall");
            continue;
        }
        std::wstring root = ExpandConstants(rootConst);
        while (root.size() > 3 && root.back() == L'\\') root.pop_back();
        bool absolute = root.size() >= 3 && ((iswalpha(root[0]) && root[1] == L':' && root[2] == L'\\') || IStartsWith(root, L"\\\\"));
        if (!absolute || root.size() <= 3) {  // never a drive root, never relative
            Log(L"[UninstallDelete] skipped " + d.name + L": " + rootConst + L" is not available");
            continue;
        }
        std::vector<std::wstring> parts = Split(name.substr(sep + 1), L'\\');
        std::wstring leaf = parts.back();
        parts.pop_back();
        // Hold every folder from the root down to the target's parent; give up
        // if any of them is a link (or missing: then there is nothing to delete).
        std::vector<std::unique_ptr<LockedDir>> held;
        std::wstring parent = root;
        bool safe = true;
        for (size_t i = 0; i <= parts.size() && safe; ++i) {
            if (i > 0) parent += L"\\" + parts[i - 1];
            held.push_back(std::make_unique<LockedDir>(parent));
            const LockedDir& l = *held.back();
            if (!l.ok() || !l.dir) safe = false;
            else if (l.link) {
                Log(L"[UninstallDelete] skipped " + d.name + L": " + parent + L" is a link or junction");
                safe = false;
            }
        }
        if (!safe) continue;
        std::wstring path = parent + L"\\" + leaf;
        if (d.type == L"dirifempty") {
            LockedDir t(path);
            if (!t.ok() || !t.dir) continue;
            if (t.link) { Log(L"[UninstallDelete] skipped " + path + L": it is a link or junction"); continue; }
            t.Release();
            if (RemoveDirectoryW(path.c_str())) Log(L"Removed folder: " + path);
            continue;
        }
        bool trees = d.type == L"filesandordirs";
        auto remove = [&](const std::wstring& p, DWORD attrs) {
            if (g_inPlaceUninstall && IEquals(p, g.exePath)) return;
            if (!g_deferredExe.empty() && IEquals(p, g_deferredExe)) return;
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                if (!trees) return;
                Log((DeleteTreeNoFollow(p) ? L"Removed: " : L"Could not remove everything in: ") + p);
            } else {
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (DeleteFileW(p.c_str())) Log(L"Deleted: " + p);
                else Log(L"Could not delete (" + ErrText(GetLastError()) + L"): " + p);
            }
        };
        if (leaf.find_first_of(L"*?") == std::wstring::npos) {
            DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES) remove(path, attrs);
            continue;
        }
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW(path.c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        std::vector<std::pair<std::wstring, DWORD>> found;
        do {
            if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
                found.push_back({parent + L"\\" + fd.cFileName, fd.dwFileAttributes});
        } while (FindNextFileW(f, &fd));
        FindClose(f);
        for (auto& [p, attrs] : found) remove(p, attrs);
    }
}

static int DoUninstall() {
    Log(L"Uninstalling from: " + g.installDir);
    g_uninstFailed.clear();
    g_uninstError.clear();
    NotifyProgress(-1);

    std::vector<std::pair<wchar_t, std::wstring>> entries;
    const std::wstring dat = PathIn(g.installDir, L"uninstall.dat");
    LogFile state = ReadUninstallLog(dat, entries, &g_uninstError);
    if (state == LogFile::Read && entries.empty())  // setup always writes some
        g_uninstError = L"The list of installed files is damaged:\n" + dat + L"\n\nNothing has been removed. Install " + g.appName +
                        L" again, then uninstall it.";
    if (!g_uninstError.empty()) {  // uninstall.exe stays, so the user can try again
        Log(L"Uninstall failed: " + g_uninstError);
        return RESULT_FAILED;
    }
    LoadComponents(g.installDir, L"", false, &entries);  // for [UninstallRun] entries with Components
    // With administrator rights, trust uninstall.dat only if users cannot change
    // it (an all-users installation by an older SetupBuilder outside Program Files
    // left it changeable). Otherwise remove only files and folders inside the
    // install folder, and none of the registry or PATH changes it lists.
    // The folders above it count too: whoever can replace one of them could
    // have put their own installation folder there.
    bool untrusted = g.elevated && !(IsAdminOnly(g.installDir) && IsAdminOnly(PathIn(g.installDir, L"uninstall.dat")) &&
                                     ChainCannotBeReplaced(g.installDir));
    if (untrusted) {
        size_t before = entries.size();
        entries.erase(std::remove_if(entries.begin(), entries.end(), [](const std::pair<wchar_t, std::wstring>& e) {
                          if (e.first == L'R' || e.first == L'M' || e.first == L'C') return false;
                          bool fileRecord = e.first == L'F' || e.first == L'W' || e.first == L'D';
                          return !(fileRecord && (IsInside(e.second, g.installDir) || IEquals(e.second, g.installDir)));
                      }),
                      entries.end());
        Log(L"Warning: users without administrator rights can change " + g.installDir + L"; ignored " +
            std::to_wstring(before - entries.size()) + L" record(s) of uninstall.dat outside it");
    }
    std::vector<std::wstring> files, dirs, regKeys;
    std::vector<std::pair<wchar_t, std::wstring>> system;  // registry, associations, PATH
    for (auto& [type, path] : entries) {
        if (type == L'D') dirs.push_back(path);
        else if (type == L'R') regKeys.push_back(path);
        else if (type == L'F' || type == L'W') files.push_back(path);  // W: written by the setup page
        else if (type != L'M') system.push_back({type, path});
    }
    // Nothing has been changed yet, so this is where the user can still cancel.
    if (!CheckFilesInUse(files, true)) return RESULT_CANCELLED;
    bool ranTasks = false;
    for (auto& r : cfg.uninstallRun) {
        if (!ComponentsSelected(r.components) || !CheckPasses(r.check, r.file)) continue;
        // Users can change the install folder: never run a program from it with
        // administrator rights.
        if (untrusted && (IsInside(ExpandConstants(r.file), g.installDir) || IsInside(ExpandConstants(r.workDir), g.installDir) ||
                          IEquals(ExpandConstants(r.workDir), g.installDir))) {
            Log(L"Skipped [UninstallRun] " + r.file + L": users can change the install folder");
            continue;
        }
        NotifyText(WM_APP_STATUS, L"Running uninstall tasks...");
        NotifyText(WM_APP_FILE, r.desc.empty() ? ExpandConstants(r.file) : StripAmp(r.desc));
        std::wstring err;
        if (!Execute(r, !HasFlag(r.flags, L"nowait"), false, err)) Log(L"Warning: " + err);
        ranTasks = true;
    }
    // [UninstallRun] may have started something that holds files; it has also
    // changed the installation, so cancelling is no longer offered.
    if (ranTasks) CheckFilesInUse(files, false);
    if (!system.empty()) {
        NotifyText(WM_APP_STATUS, L"Removing registry entries...");
        UndoSystemChanges(system);
    }
    NotifyText(WM_APP_STATUS, L"Removing files...");
    NotifyProgress(0);
    bool skipAll = false;
    for (size_t i = 0; i < files.size(); ++i) {
        const std::wstring& path = files[i];
        NotifyText(WM_APP_FILE, path);
        if (g_inPlaceUninstall && IEquals(path, g.exePath)) continue;  // running copy; the caller deletes it
        if (!g_deferredExe.empty() && IEquals(path, g_deferredExe)) continue;  // stage 1, still running
        if (Exists(path)) {
            // Elevated: never through a link someone put on the way (see PathGuard).
            bool ok = GuardParent(path) && DeleteUninstallFile(path, skipAll);
            Log((ok ? L"Deleted: " : L"Could not delete: ") + path);
            if (!ok) g_uninstFailed.push_back(path);
        }
        NotifyProgress((int)((i + 1) * 1000 / files.size()));
    }
    g_guard.ReleaseAll();  // the folders are removed next
    if (!cfg.uninstallDelete.empty()) {
        NotifyText(WM_APP_STATUS, L"Removing other files...");
        DeleteExtras();
    }
    NotifyText(WM_APP_STATUS, L"Removing folders and registration...");
    NotifyText(WM_APP_FILE, L"");
    std::sort(dirs.begin(), dirs.end(), [](const std::wstring& x, const std::wstring& y) { return x.size() > y.size(); });
    for (auto& d : dirs)
        if (RemoveDirectoryW(d.c_str())) Log(L"Removed folder: " + d);
    g_uninstDirs = dirs;
    g_uninstRan = true;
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

// Passed on when this program starts itself again with the same arguments: the
// full path of a relative /LOG=, which would mean another file in the folder
// that copy runs in. Empty when it is not needed.
static std::wstring g_logArg;

static bool HasVisibleWindow(DWORD pid) {
    struct Find { DWORD pid; bool found; } f = {pid, false};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        Find* q = (Find*)lp;
        DWORD p = 0;
        GetWindowThreadProcessId(w, &p);
        if (p == q->pid && IsWindowVisible(w)) q->found = true;
        return !q->found;
    }, (LPARAM)&f);
    return f.found;
}

static bool TakeForeground(HWND h);
static void FocusStartedProgram(const std::wstring& exe, DWORD ms);

// Whether a window of this process can be seen: not in a service or a remote
// management session, where waiting for an answer would hang.
static bool CanShowWindows() {
    USEROBJECTFLAGS f = {};
    HWINSTA s = GetProcessWindowStation();
    return s && GetUserObjectInformationW(s, UOI_FLAGS, &f, sizeof(f), nullptr) && (f.dwFlags & WSF_VISIBLE);
}

// /PAGESTATE=<hex of UTF-8>: passed to the elevated copy by setup.switchScope().
// The page gets it as data (JSON.parse of a string), never as script.
static constexpr size_t kMaxPageState = 4096;  // bytes; a command line holds 32,767 characters
static std::wstring EncodePageState(const std::wstring& json) {
    std::wstring hex;
    for (unsigned char c : WideToUtf8(json)) { hex += L"0123456789abcdef"[c >> 4]; hex += L"0123456789abcdef"[c & 15]; }
    return hex;
}
static std::wstring DecodePageState(const std::wstring& hex) {
    if (hex.size() % 2 || hex.size() > kMaxPageState * 2 || hex.find_first_not_of(L"0123456789abcdef") != std::wstring::npos) return L"";
    std::string bytes;
    auto digit = [](wchar_t c) { return c <= L'9' ? c - L'0' : c - L'a' + 10; };
    for (size_t i = 0; i < hex.size(); i += 2) bytes += (char)(digit(hex[i]) << 4 | digit(hex[i + 1]));
    return Utf8ToWide(bytes);
}

#ifndef SB_NO_WEBUI
#include "stub_webui.inl"
#else
// Classic-only runtime: SetupBuilder uses it when a setup or uninstaller has no web UI.
static const wchar_t kWebView2Download[] = L"https://go.microsoft.com/fwlink/p/?LinkId=2124703";
static struct {
    bool devTools = false, uninstallMode = false, hidden = false;
    std::wstring failReason = L"this program was built without web UI support";
} gw;
static bool HasWebUi() { return false; }
static bool WebView2Available(std::wstring&) { return false; }
static bool RunWebUi(int&) { return false; }
#endif

// ===========================================================================
// Uninstaller
// ===========================================================================
struct Args {
    bool silent = false, noRun = false, help = false, nativeUi = false, webDevTools = false, confirmed = false, updateOnly = false;
    bool allUsers = false, currentUser = false, hasComponents = false, closeApps = false, allowDowngrade = false;
    bool unelevated = false;  // restarted without administrator rights (see DropElevation)
    bool passive = false;
    std::wstring dir, log, logPath, uninstallDir, inPlaceDir, components, pageState;
    DWORD waitPid = 0;
    ULONG_PTR resultHandle = 0;  // uninstaller stage 2: inherited pipe to report the result to stage 1
};

// One setup or uninstaller per app at a time, named after AppId ("\" is not
// allowed in a mutex name; CreateMutex would fail and the check be skipped).
// Silent runs wait for the other one to finish; returns nullptr when busy.
static HANDLE AcquireSetupMutex(bool wait) {
    std::wstring name = cfg.Get(L"AppId", g.appName);
    for (wchar_t& ch : name) if (ch == L'\\') ch = L'_';
    // An all-users installation is one for the whole computer, so its setups
    // must not run at the same time in different sessions (or as SYSTEM):
    // Global, and only administrators may create or own that mutex. One that
    // someone else created first (to block setup) is ignored.
    HANDLE m = nullptr;
    if (g.admin && g.elevated) {
        PSECURITY_DESCRIPTOR sd = nullptr;
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAD:(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sd, nullptr);
        SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
        m = CreateMutexW(sd ? &sa : nullptr, TRUE, (L"Global\\SetupBuilder_" + name).c_str());
        DWORD e = GetLastError();
        LocalFree(sd);
        if (m && e == ERROR_ALREADY_EXISTS) {
            PSID owner = nullptr;
            PSECURITY_DESCRIPTOR osd = nullptr;
            bool adminsOwn = GetSecurityInfo(m, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &osd) ==
                                 ERROR_SUCCESS && owner && IsAdminSid(owner);
            LocalFree(osd);
            if (!adminsOwn) {
                Log(L"Ignoring a setup mutex that was not created by an administrator");
                CloseHandle(m);
                return CreateMutexW(nullptr, TRUE, nullptr);  // unnamed: nothing to wait for
            }
            SetLastError(ERROR_ALREADY_EXISTS);
        } else if (!m) {
            return nullptr;
        }
    } else {
        m = CreateMutexW(nullptr, TRUE, (L"Local\\SetupBuilder_" + name).c_str());
    }
    if (!m) return nullptr;
    if (GetLastError() != ERROR_ALREADY_EXISTS) return m;
    if (wait) {
        Log(L"Another setup of this app is running; waiting for it to finish");
        DWORD w = WaitForSingleObject(m, 30 * 60 * 1000);
        if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) return m;
    }
    CloseHandle(m);
    return nullptr;
}

// Brings a window of this thread to the front with the focus. Windows refuses
// that to a program the user was not just using, such as a setup whose app
// closed itself to be updated; sharing the input state of the window in front
// for a moment is accepted then. Not possible over a window with more rights.
static bool TakeForeground(HWND h) {
    if (SetForegroundWindow(h) && GetForegroundWindow() == h) return true;
    HWND front = GetForegroundWindow();
    DWORD me = GetCurrentThreadId(), other = front ? GetWindowThreadProcessId(front, nullptr) : 0;
    // Never with a window that hangs: this thread would wait for it.
    if (other && other != me && !IsHungAppWindow(front) && AttachThreadInput(me, other, TRUE)) {
        BringWindowToTop(h);
        SetForegroundWindow(h);
        AttachThreadInput(me, other, FALSE);
    }
    return GetForegroundWindow() == h;
}

// Windows shows the UAC prompt in front only when the program asking has the
// focus; otherwise it just blinks in the taskbar. A setup that asks before it
// has a window therefore owns an invisible one meanwhile.
struct PromptOwner {
    HWND h;
    PromptOwner() {
        h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, L"STATIC", g.appName.c_str(), WS_POPUP, GetSystemMetrics(SM_CXSCREEN) / 2,
                            GetSystemMetrics(SM_CYSCREEN) / 2, 1, 1, nullptr, nullptr, g.inst, nullptr);
        if (!h) return;
        SetLayeredWindowAttributes(h, 0, 0, LWA_ALPHA);
        ShowWindow(h, SW_SHOW);
        TakeForeground(h);
    }
    ~PromptOwner() { Close(); }
    void Close() { if (h) DestroyWindow(h); h = nullptr; }
    // Passes the focus on to the program that was started, and goes. It must not
    // stay while setup waits for that program: a window whose thread handles no
    // messages holds up other programs.
    void HandOver(HANDLE process) {
        DWORD pid = GetProcessId(process);
        for (ULONGLONG end = GetTickCount64() + 10000; h && GetTickCount64() < end && !HasVisibleWindow(pid);) {
            AllowSetForegroundWindow(pid);  // ends with the next input, so repeated
            if (MsgWaitForMultipleObjects(1, &process, FALSE, 100, QS_ALLINPUT) == WAIT_OBJECT_0) break;  // it has ended
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        }
        Close();
    }
};

// Waits (up to ms) for the window of a program setup just started, and gives
// it the focus, which Windows otherwise leaves where it is. Call this while
// setup is still in front.
static void FocusStartedProgram(const std::wstring& exe, DWORD ms) {
    struct Find { const std::wstring& exe; HWND h; } f = {exe, nullptr};
    for (ULONGLONG end = GetTickCount64() + ms; !f.h && GetTickCount64() < end; Sleep(50))
        EnumWindows([](HWND w, LPARAM lp) -> BOOL {
            Find* q = (Find*)lp;
            DWORD pid = 0;
            // Only a window that Alt+Tab shows. Some programs (Tauri's, say) first make
            // an invisible helper window that counts as visible: with the focus there,
            // the program seems active, but its real window is not.
            if (!IsWindowVisible(w) || IsIconic(w) || GetWindow(w, GW_OWNER) ||
                (GetWindowLongPtrW(w, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) || !GetWindowThreadProcessId(w, &pid))
                return TRUE;
            HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            wchar_t path[MAX_PATH * 2];
            DWORD n = ARRAYSIZE(path);
            if (p && QueryFullProcessImageNameW(p, 0, path, &n) && IEquals(path, q->exe)) q->h = w;
            if (p) CloseHandle(p);
            return !q->h;
        }, (LPARAM)&f);
    // The window may still be starting: until it has the focus, for a moment.
    int tries = 0;
    // (TakeForeground: setup may not have the focus itself, if the user clicked
    // somewhere else meanwhile.)
    for (; f.h && tries < 10 && GetForegroundWindow() != f.h; ++tries) {
        TakeForeground(f.h);
        Sleep(50);
    }
    Log(!f.h ? L"Focus: no window of " + exe + L" appeared in time"
             : GetForegroundWindow() == f.h ? L"Focus: passed on to " + exe + L" (tries: " + std::to_wstring(tries) + L")"
                                            : L"Focus: could not be passed on to " + exe);
}

// ---- Install scope and elevation --------------------------------------------
// Starts this program again with administrator rights and the same arguments
// (plus extra), waits for it and returns its exit code; -2 if the user declined
// the UAC prompt, -1 on other errors.
static int RelaunchElevated(const std::wstring& extra) {
    std::wstring params = g_logArg + L" " + PathGetArgsW(GetCommandLineW());  // first: "_?=<dir>" must stay last
    params += extra;
    Log(L"Restarting with administrator rights");
    if (g_log != INVALID_HANDLE_VALUE) {  // the elevated copy appends to the same log
        CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
    PromptOwner owner;
    SHELLEXECUTEINFOW sei = {sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = owner.h;
    sei.lpVerb = L"runas";
    sei.lpFile = g.exePath.c_str();
    sei.lpParameters = params.c_str();
    sei.lpDirectory = g.exeDir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return GetLastError() == ERROR_CANCELLED ? -2 : -1;
    DWORD code = 1;
    if (sei.hProcess) {
        owner.HandOver(sei.hProcess);
        WaitForSingleObject(sei.hProcess, INFINITE);
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
    }
    return (int)code;
}

// A per-user installation must not run with administrator rights: its folders
// can be changed by the user's other programs, and an elevated setup working in
// them could be redirected (junctions) or tricked by an edited uninstall.dat.
// So when started elevated by a UAC administrator ("Run as administrator"), it
// starts itself again as the signed-in user, waits and returns that exit code.
// Returns -1 when that is not needed, or 1 when it fails.
static int DropElevation(const Args& a, const std::wstring& extra) {
    if (g.admin || !g.elevated || a.unelevated || !HasLimitedToken()) return -1;
    // Extra arguments go first: an NSIS-style "_?=<dir>" must stay last.
    std::wstring cmdline = L"\"" + g.exePath + L"\" /UNELEVATED" + g_logArg + extra + L" " + PathGetArgsW(GetCommandLineW());
    Log(L"Installed for the current user only: restarting without administrator rights");
    if (g_log != INVALID_HANDLE_VALUE) {  // the restarted copy appends to the same log
        CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
    // Started in System32: a process cannot remove its own current folder (the uninstaller).
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    HANDLE p = StartAsShellUser(g.exePath, cmdline, sys);
    if (!p) {
        if (!g.silent)
            MessageBoxW(nullptr, (g.appName + L" is installed for the current user only. Start this program without "
                                              L"administrator rights.").c_str(),
                        (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONWARNING);
        return 1;
    }
    WaitForSingleObject(p, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(p, &code);
    CloseHandle(p);
    return (int)code;
}

static bool InstalledIn(HKEY root);

// Installing an older version over a newer one: asks first, or (silent) fails
// with kExitNewerInstalled unless /ALLOWDOWNGRADE. The installed version comes
// from the Settings > Apps entry. Returns -1 to go on, otherwise the exit code.
static int CheckDowngrade(bool allowed) {
    // Only an entry whose folder still exists counts as installed (as for /UPDATE).
    if (!RegisterInAppsList() || !InstalledIn(UninstallRoot())) return -1;
    std::wstring installed = Trim(ReadRegString(UninstallRoot(), UninstallSubkey(), L"DisplayVersion"));
    DWORD have[4], mine[4];
    if (installed.empty() || !LeadingVersion(installed, have) || !LeadingVersion(g.appVersion, mine)) return -1;
    if (CompareVersion(mine, have) >= 0) return -1;
    Log(L"A newer version (" + installed + L") is installed than this setup's " + g.appVersion);
    if (allowed) { Log(L"/ALLOWDOWNGRADE: installing the older version"); return -1; }
    if (g.silent) {
        Log(L"Not installing an older version over a newer one (use /ALLOWDOWNGRADE). Exit code: " + std::to_wstring(kExitNewerInstalled));
        return kExitNewerInstalled;
    }
    std::wstring m = L"A newer version of " + g.appName + L" (" + installed + L") is already installed.\n\nDo you want to replace it with version " +
                     g.appVersion + L"?";
    if (MessageBoxW(nullptr, m.c_str(), (L"Setup - " + g.appName).c_str(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
        Log(L"The user chose to install the older version");
        return -1;
    }
    Log(L"Not installing an older version. Exit code: 2");
    return 2;
}

static bool InstalledIn(HKEY root) {
    if (!RegisterInAppsList()) return false;
    std::wstring dir = Trim(ReadRegString(root, UninstallSubkey(), L"InstallLocation"));
    if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') dir = dir.substr(1, dir.size() - 2);
    return !dir.empty() && IsDir(dir);
}

// Returns 1 (only for me), 2 (all users) or 0 (cancelled).
static int AskScope(bool preferGlobal) {
    std::wstring title = L"Setup - " + g.appName, main = L"Who should " + g.appName + L" be installed for?";
    TASKDIALOG_BUTTON buttons[] = {
        {101, L"Only for me\nInstalled in your user profile. No administrator rights are needed."},
        {102, L"For all users of this computer\nRequires administrator rights."}};
    TASKDIALOGCONFIG c = {sizeof(c)};
    c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
    c.pszWindowTitle = title.c_str();
    c.pszMainInstruction = main.c_str();
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pButtons = buttons;
    c.cButtons = ARRAYSIZE(buttons);
    c.nDefaultButton = preferGlobal ? 102 : 101;
    c.cxWidth = 280;  // dialog units
    HICON icon = (HICON)LoadImageW(g.inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    if (icon) {
        c.dwFlags |= TDF_USE_HICON_MAIN;
        c.hMainIcon = icon;
    }
    c.pfCallback = [](HWND h, UINT n, WPARAM, LPARAM, LONG_PTR) -> HRESULT {
        if (n == TDN_CREATED && !g.elevated) SendMessageW(h, TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE, 102, TRUE);
        return S_OK;
    };
    int pressed = 0;
    HRESULT hr = TaskDialogIndirect(&c, &pressed, nullptr, nullptr);
    if (icon) DestroyIcon(icon);
    if (FAILED(hr)) return preferGlobal ? 2 : 1;
    return pressed == 101 ? 1 : pressed == 102 ? 2 : 0;
}

// CustomUISilent=yes: the page also runs, hidden, with /S and /P, and decides
// itself what to do and whether to show the window (setup.show()).
static bool PageRunsSilently(const Args& a) {
    return HasWebUi() && cfg.GetBool(L"CustomUISilent", false) && !(a.nativeUi && cfg.GetBool(L"CustomUIFallback", true));
}

// CustomUIAsksScope=yes: the page asks who to install for instead of AskScope.
// Not when the classic wizard will be shown, which cannot ask.
static bool PageAsksScope(const Args& a) {
    std::wstring version;
    return HasWebUi() && cfg.GetBool(L"CustomUIAsksScope", false) && !(a.nativeUi && cfg.GetBool(L"CustomUIFallback", true)) &&
           (!g.silent || PageRunsSilently(a)) && WebView2Available(version);
}

// Decides whether to install for all users (g.admin), restarting elevated when
// needed. Returns -1 to continue in this process, otherwise the exit code.
static int ChooseScope(const Args& a) {
    std::wstring scope = cfg.Get(L"Scope", L"user");
    if (scope == L"user") { g.admin = false; return -1; }
    if (scope == L"global") { g.admin = g.elevated; return -1; }  // the manifest already asked for elevation
    bool preferGlobal = scope == L"preferglobal";
    std::wstring title = L"Setup - " + g.appName;
    bool fromDialog = false, want;
    // DropElevation adds /CURRENTUSER itself; the page may still ask then.
    if (a.allUsers || (a.currentUser && !(a.unelevated && PageAsksScope(a)))) {
        want = a.allUsers;
    } else if (InstalledIn(HKEY_LOCAL_MACHINE) != InstalledIn(HKEY_CURRENT_USER)) {
        want = InstalledIn(HKEY_LOCAL_MACHINE);  // update the existing installation where it is
        Log(std::wstring(L"Existing installation found for ") + (want ? L"all users" : L"the current user"));
    } else if (PageAsksScope(a)) {
        Log(L"Install scope: the page decides (starting with the current user)");
        g.canSwitchScope = true;
        g.admin = false;
        return -1;
    } else if (!g.silent) {
        fromDialog = true;
        int r = AskScope(preferGlobal);
        if (!r) return 2;
        want = r == 2;
    } else {
        want = preferGlobal;
    }
    for (;;) {
        Log(std::wstring(L"Install scope: ") + (want ? L"all users" : L"current user"));
        if (!want || g.elevated) {
            g.admin = want;
            return -1;
        }
        int rc = RelaunchElevated(L" /ALLUSERS");
        if (rc >= 0) return rc;
        if (rc == -2 && fromDialog) {  // declined the UAC prompt: ask again
            int r = AskScope(preferGlobal);
            if (!r) return 2;
            want = r == 2;
            continue;
        }
        if (rc == -2 && preferGlobal && !a.allUsers && !InstalledIn(HKEY_LOCAL_MACHINE)) {
            Log(L"Administrator rights were not granted; installing for the current user");
            want = false;
            continue;
        }
        if (!g.silent)
            MessageBoxW(nullptr, (L"Installing " + g.appName + L" for all users requires administrator rights.").c_str(),
                        title.c_str(), MB_OK | MB_ICONWARNING);
        return rc == -2 ? 2 : 1;
    }
}

// The scope an installation was made with, from its uninstall.dat. `err` is set
// when that cannot be read.
static bool InstalledForAllUsers(const std::wstring& dir, std::wstring& err) {
    std::vector<std::pair<wchar_t, std::wstring>> entries;
    ReadUninstallLog(PathIn(dir, L"uninstall.dat"), entries, &err);
    for (auto& [t, p] : entries)
        if (t == L'M') return IEquals(p, L"global");
    for (auto& [t, p] : entries)  // older logs: an HKLM Apps-list entry
        if (t == L'R' && IStartsWith(p, L"HKLM\\")) return true;
    return false;
}

static void DeleteTree(const std::wstring& dir) {
    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {  // a junction or link: remove it, never what it points to
        if (!RemoveDirectoryW(dir.c_str())) DeleteFileW(dir.c_str());
        return;
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring p = dir + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) DeleteTree(p);
            else { SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(p.c_str()); }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryW(dir.c_str());
}

// Copies the running program to `dest`. Copying by path could copy another
// file: after an administrator approved the UAC prompt, uninstall.exe in a
// folder users can change could be swapped before the copy. So the file is
// locked first (no FILE_SHARE_WRITE or FILE_SHARE_DELETE: it can no longer be
// changed, renamed or replaced), and it must be the file this process was
// started from, by its current name (GetMappedFileName follows renames).
static bool CopySelf(const std::wstring& dest) {
    HANDLE src = CreateFileW(g.exePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (src == INVALID_HANDLE_VALUE) return false;
    wchar_t locked[MAX_PATH * 2], image[MAX_PATH * 2];
    DWORD n1 = GetFinalPathNameByHandleW(src, locked, ARRAYSIZE(locked), VOLUME_NAME_NT);
    DWORD n2 = K32GetMappedFileNameW(GetCurrentProcess(), (LPVOID)GetModuleHandleW(nullptr), image, ARRAYSIZE(image));
    if (!n1 || n1 >= ARRAYSIZE(locked) || !n2 || !IEquals(locked, image)) {
        Log(L"The uninstaller file was replaced while it ran: " + std::wstring(n1 ? locked : L"?") + L" is not " + std::wstring(n2 ? image : L"?"));
        CloseHandle(src);
        SetLastError(ERROR_FILE_INVALID);
        return false;
    }
    HANDLE dst = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = dst != INVALID_HANDLE_VALUE;
    std::vector<BYTE> buf(1 << 20);
    DWORD got = 0, wrote = 0;
    while (ok) {
        if (!ReadFile(src, buf.data(), (DWORD)buf.size(), &got, nullptr)) { ok = false; break; }
        if (!got) break;  // end of file
        ok = WriteFile(dst, buf.data(), got, &wrote, nullptr) && wrote == got;
    }
    DWORD e = GetLastError();
    if (dst != INVALID_HANDLE_VALUE) CloseHandle(dst);
    CloseHandle(src);
    if (!ok) { DeleteFileW(dest.c_str()); SetLastError(e); }
    return ok;
}

static int RunUninstaller(Args a) {
    bool stage1 = a.uninstallDir.empty();
    if (!a.inPlaceDir.empty()) {  // NSIS-style: uninstall synchronously in place, no temp copy
        g_inPlaceUninstall = true;
        a.uninstallDir = a.inPlaceDir;
    }
    // "D:" is the drive root here. Stage 1 passes it without the backslash,
    // which would escape the closing quote on the command line.
    if (a.uninstallDir.size() == 2 && a.uninstallDir[1] == L':') a.uninstallDir += L'\\';
    std::wstring title = g.appName + L" Uninstall";
    auto box = [&](const std::wstring& m, UINT flags) { return g.silent ? IDOK : MessageBoxW(nullptr, m.c_str(), title.c_str(), flags); };
    // An installation for all users needs administrator rights to remove. The
    // first stage restarts elevated; the temp copy it starts inherits that.
    std::wstring unreadable;
    g.admin = InstalledForAllUsers(stage1 && !g_inPlaceUninstall ? g.exeDir : a.uninstallDir, unreadable);  // for {autopf} etc.
    if (!unreadable.empty() && (stage1 || g_inPlaceUninstall)) {  // the temp copy reports it to stage 1 below
        box(unreadable, MB_OK | MB_ICONERROR);
        return g_inPlaceUninstall ? 2 : 1;  // failed
    }
    if ((stage1 || g_inPlaceUninstall) && !g.elevated && g.admin) {
        int rc = RelaunchElevated(L"");
        if (rc >= 0) return rc;
        box(L"Removing " + g.appName + L" requires administrator rights, because it is installed for all users.", MB_OK | MB_ICONWARNING);
        return rc == -2 ? 2 : 1;
    }
    // A per-user installation is removed without administrator rights.
    if (stage1 || g_inPlaceUninstall) {
        int rc = DropElevation(a, L"");
        if (rc >= 0) return rc;
    }
    auto confirmText = L"Are you sure you want to completely remove " + g.appName + L" and all of its components?";
    bool fallback = cfg.GetBool(L"CustomUIFallback", true);
    // The web UI (when present) asks for confirmation itself.
    bool webPossible = HasWebUi() && !g.silent && !(a.nativeUi && fallback);

    if (a.uninstallDir.empty()) {
        // Stage 1 (running from the app folder): confirm, then re-launch a temp copy
        // so that uninstall.exe itself and its folder can be deleted.
        std::wstring dir = g.exeDir;
        if (!Exists(PathIn(dir, L"uninstall.dat"))) {
            box(L"The file uninstall.dat is missing from:\n" + dir + L"\n\nUninstall cannot continue.", MB_OK | MB_ICONERROR);
            return 1;
        }
        if (!webPossible && box(confirmText, MB_YESNO | MB_ICONQUESTION) == IDNO) return 2;
        // The copy goes into a private folder (see PrivateTempDir), so that when
        // elevated nothing can replace it between copying and starting it.
        std::wstring tempDir = PrivateTempDir(L"uninst-");
        std::wstring temp = tempDir + L"\\uninstall.exe";
        if (tempDir.empty() || !CopySelf(temp)) {
            DWORD e = tempDir.empty() ? ERROR_CANNOT_MAKE : GetLastError();
            if (!tempDir.empty()) { UnlockPrivateDir(tempDir); RemoveDirectoryW(tempDir.c_str()); }
            box(L"Unable to start the uninstaller.\n\n" + ErrText(e), MB_OK | MB_ICONERROR);
            return 1;
        }
        // The copy reports its result through a pipe, so this process can exit
        // with it: "uninstall.exe /S" returns only once the app has been removed.
        SECURITY_ATTRIBUTES psa = {sizeof(psa), nullptr, TRUE};
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &psa, 0)) rd = wr = nullptr;
        if (rd) SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        std::wstring cmd = L"\"" + temp + L"\" \"/UNINSTALLDIR=" + dir + L"\" /WAITPID=" + std::to_wstring(GetCurrentProcessId());
        if (wr) cmd += L" /RESULT=" + std::to_wstring((ULONG_PTR)wr);
        if (a.silent) cmd += L" /S";
        if (a.closeApps) cmd += L" /CLOSEAPPS";
        if (!webPossible) cmd += L" /CONFIRMED";
        if (a.nativeUi) cmd += L" /NATIVEUI";
        if (a.webDevTools) cmd += L" /WEBDEVTOOLS";
        if (!a.log.empty()) cmd += L" \"/LOG=" + a.log + L"\"";
        // Only the pipe is inherited.
        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<BYTE> attrBuf(attrSize);
        auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
        bool inherit = wr && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                       UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), nullptr, nullptr);
        STARTUPINFOEXW si = {};
        si.StartupInfo.cb = sizeof(si);
        if (inherit) si.lpAttributeList = attrs;
        PROCESS_INFORMATION pi = {};
        // Without the pipe this process could not wait for the result (the copy
        // waits for it to exit first), and would report success too early.
        BOOL started = FALSE;
        DWORD startErr = ERROR_INVALID_HANDLE;
        if (rd && inherit) {
            // Its current folder must not be the install folder, which it removes.
            started = CreateProcessW(temp.c_str(), cmd.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                     tempDir.c_str(), &si.StartupInfo, &pi);
            startErr = GetLastError();
        }
        if (inherit) DeleteProcThreadAttributeList(attrs);
        if (wr) CloseHandle(wr);  // the copy has its own; the pipe breaks when the copy exits
        if (!started) {
            if (rd) CloseHandle(rd);
            box(L"Unable to start the uninstaller.\n\n" + ErrText(startErr), MB_OK | MB_ICONERROR);
            DeleteFileW(temp.c_str());
            UnlockPrivateDir(tempDir);
            RemoveDirectoryW(tempDir.c_str());
            return 1;
        }
        CloseHandle(pi.hThread);
        BYTE result = 1;
        DWORD got = 0;
        if (!ReadFile(rd, &result, 1, &got, nullptr) || got != 1) result = 1;  // the copy ended without reporting
        int rc = result;
        CloseHandle(rd);
        CloseHandle(pi.hProcess);
        return rc;
    }

    // Stage 2 (temp copy). With /RESULT, stage 1 waits for the result, so its
    // uninstall.exe is removed last (FinishDeferredRemoval).
    HANDLE resultPipe = a.resultHandle ? (HANDLE)a.resultHandle : nullptr;
    if (resultPipe) {
        // Not passed on to programs this copy starts ([UninstallRun], exec):
        // they could report a result to stage 1 in its place.
        SetHandleInformation(resultPipe, HANDLE_FLAG_INHERIT, 0);
        g_deferredExe = PathIn(a.uninstallDir, L"uninstall.exe");
    } else if (a.waitPid) {
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, a.waitPid);
        if (p) { WaitForSingleObject(p, 30000); CloseHandle(p); }
    }
    // One setup or uninstaller per app at a time (an update started right after
    // "uninstall.exe /S" waits until the removal has finished).
    HANDLE mutex = AcquireSetupMutex(g.silent);
    if (!mutex) {
        box(L"Setup is running. Close it, then uninstall " + g.appName + L" again.", MB_OK | MB_ICONWARNING);
        if (resultPipe) { BYTE b = 1; DWORD w; WriteFile(resultPipe, &b, 1, &w, nullptr); CloseHandle(resultPipe); }
        return 1;
    }
    g.installDir = a.uninstallDir;
    LoadComponents(g.installDir, L"", false);  // what is installed, for the web UI's info.components

    int rc = -1;
    if (!unreadable.empty()) {
        box(unreadable, MB_OK | MB_ICONERROR);
        rc = 1;
    }
    if (rc == -1 && webPossible && !a.confirmed) {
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
                    OpenLink(kWebView2Download, nullptr);  // as the signed-in user, never elevated
                rc = 1;
            }
        }
    }
    // In-place runs skipped stage 1, which normally asks for confirmation.
    if (rc == -1 && g_inPlaceUninstall && !webPossible && box(confirmText, MB_YESNO | MB_ICONQUESTION) == IDNO) rc = 2;
    if (rc == -1) {  // classic uninstaller: remove now, then report with a message box
        int r = DoUninstall();
        rc = r == RESULT_OK ? 0 : r == RESULT_CANCELLED ? 2 : 1;
        if (rc == 2) {
            box(L"Uninstall was cancelled. " + g.appName + L" has not been removed.", MB_OK | MB_ICONINFORMATION);
        } else if (rc == 0) {
            box(g.appName + L" was successfully removed from your computer.", MB_OK | MB_ICONINFORMATION);
        } else if (!g_uninstError.empty()) {
            box(g_uninstError, MB_OK | MB_ICONERROR);
        } else {
            std::wstring m = L"Uninstall complete.\n\nSome elements could not be removed. You can remove them manually:\n";
            for (size_t i = 0; i < g_uninstFailed.size() && i < 10; ++i) m += L"\n" + g_uninstFailed[i];
            box(m, MB_OK | MB_ICONWARNING);
        }
    }

    // NSIS exit codes: 0 removed, 1 cancelled, 2 failed. The caller deletes this exe.
    if (g_inPlaceUninstall) return rc == 0 ? 0 : rc == 2 ? 1 : 2;

    // Report to stage 1, wait for it to exit, then remove its uninstall.exe and
    // the folders that held it. The mutex is held until this process exits.
    if (resultPipe) {
        BYTE b = (BYTE)rc;
        DWORD w;
        WriteFile(resultPipe, &b, 1, &w, nullptr);
        CloseHandle(resultPipe);
        if (a.waitPid) {
            HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, a.waitPid);
            if (p) { WaitForSingleObject(p, 30000); CloseHandle(p); }
        }
        if (g_uninstRan) {
            // Another copy may still be running from it for a moment (the
            // elevated uninstall.exe that restarted itself without administrator
            // rights, see DropElevation), so retry for a while.
            SetFileAttributesW(g_deferredExe.c_str(), FILE_ATTRIBUTE_NORMAL);
            bool gone = false;
            for (int k = 0; k < 150 && !gone; ++k) {
                gone = DeleteFileW(g_deferredExe.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
                if (!gone) Sleep(200);
            }
            if (!gone) MoveFileExW(g_deferredExe.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            Log((gone ? L"Deleted: " : L"Could not delete: ") + g_deferredExe);
            for (auto& d : g_uninstDirs)
                if (RemoveDirectoryW(d.c_str())) Log(L"Removed folder: " + d);
        }
    }

    // Delete this temporary copy shortly after it exits (scheduled last, after
    // any message box, so the copy is no longer running when "del" executes).
    // Full paths only: cmd would look for a bare "ping" in its current folder first.
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring s = sys;
    // cmd expands %VAR% and !VAR! even inside quotes: a path with them (a TMP
    // the user set) could run something else, so such a copy is left behind.
    if (g.exePath.find_first_of(L"%!^\"") != std::wstring::npos) {
        Log(L"Not deleting the temporary copy (its path contains characters cmd would interpret): " + g.exePath);
        return rc;
    }
    std::wstring cmd = L"\"" + s + L"\\cmd.exe\" /d /c \"\"" + s + L"\\PING.EXE\" -n 3 127.0.0.1 >nul & del /f /q \"" + g.exePath + L"\"";
    // The copy runs from its own folder ("uninst-<pid>-<n>\uninstall.exe"); remove it if empty.
    if (IStartsWith(PathFindFileNameW(g.exeDir.c_str()), L"uninst-")) cmd += L" & rd \"" + g.exeDir + L"\"";
    cmd += L"\"";
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) {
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
        else if (IEquals(s, L"/UPDATE")) a.updateOnly = true;
        else if (IEquals(s, L"/ALLUSERS")) a.allUsers = true;
        else if (IEquals(s, L"/CURRENTUSER")) a.currentUser = true;
        else if (IEquals(s, L"/NATIVEUI")) a.nativeUi = true;
        else if (IEquals(s, L"/WEBDEVTOOLS")) a.webDevTools = true;
        else if (IEquals(s, L"/CONFIRMED")) a.confirmed = true;
        else if (IEquals(s, L"/CLOSEAPPS")) a.closeApps = true;
        else if (IEquals(s, L"/ALLOWDOWNGRADE")) a.allowDowngrade = true;
        else if (IEquals(s, L"/P")) a.silent = a.passive = true;  // NSIS "passive" (no prompts)
        else if (value(L"/PAGESTATE=", a.pageState)) {}  // see setup.switchScope()
        else if (IEquals(s, L"/?") || IEquals(s, L"/HELP") || IEquals(s, L"-h") || IEquals(s, L"--help")) a.help = true;
        else if (value(L"/DIR=", a.dir) || value(L"/D=", a.dir)) {}
        else if (value(L"/LOG=", a.log)) {}
        else if (value(L"/LOGPATH=", a.logPath)) {}  // see g_logArg
        else if (value(L"/COMPONENTS=", a.components)) a.hasComponents = true;
        else if (value(L"/UNINSTALLDIR=", a.uninstallDir)) {}
        else if (value(L"/WAITPID=", pid)) a.waitPid = wcstoul(pid.c_str(), nullptr, 10);
        else if (value(L"/RESULT=", pid)) a.resultHandle = (ULONG_PTR)_wcstoui64(pid.c_str(), nullptr, 10);
        else if (IEquals(s, L"/UNELEVATED")) a.unelevated = true;
    }
    LocalFree(argv);
    if (!a.logPath.empty()) a.log = a.logPath;
    // NSIS convention: `_?=<dir>` is last, unquoted, and may contain spaces.
    // Only a " _?=" outside quotes counts, not one inside a quoted /LOG= or /DIR= value.
    std::wstring raw = GetCommandLineW();
    size_t at = std::wstring::npos;
    bool quoted = false;
    for (size_t k = 0; k + 4 <= raw.size(); ++k) {
        if (raw[k] == L'"') quoted = !quoted;
        else if (!quoted && raw.compare(k, 4, L" _?=") == 0) { at = k; break; }
    }
    if (at != std::wstring::npos) {
        a.inPlaceDir = Trim(raw.substr(at + 4));
        if (a.inPlaceDir.size() > 1 && a.inPlaceDir.front() == L'"' && a.inPlaceDir.back() == L'"')
            a.inPlaceDir = a.inPlaceDir.substr(1, a.inPlaceDir.size() - 2);
        while (a.inPlaceDir.size() > 3 && a.inPlaceDir.back() == L'\\') a.inPlaceDir.pop_back();
    }
    return a;
}

// Installer /WAITPID=<pid>: an application that started its own update waits
// here until it has exited, so its files are no longer locked.
static void WaitForPid(DWORD pid) {
    if (!pid) return;
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) {
        Log(L"Process " + std::to_wstring(pid) + L" is not running");
        return;
    }
    Log(L"Waiting for process " + std::to_wstring(pid) + L" to exit");
    DWORD w = WaitForSingleObject(p, kWaitPidTimeoutMs);
    CloseHandle(p);
    Log(w == WAIT_OBJECT_0 ? L"Process " + std::to_wstring(pid) + L" has exited"
                           : L"Process " + std::to_wstring(pid) + L" is still running after " +
                                 std::to_wstring(kWaitPidTimeoutMs / 1000) + L" seconds; continuing");
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    // Load DLLs only from System32, never from the setup's own folder (see the
    // delay-load note at the top). This must come before anything else.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    g.inst = inst;
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
    g.exePath = self;
    g.exeDir = ParentDir(g.exePath);

    const BYTE* data; DWORD size;
    std::vector<BYTE> config;
    if (!GetRes(kResConfig, data, size)) {
        MessageBoxW(nullptr, L"This is the setup runtime used by SetupBuilder.\n\n"
                             L"Build an installer with:  SetupBuilder.exe <project.setup>",
                    L"Setup", MB_OK | MB_ICONINFORMATION);
        return 1;
    }
    if (!GetTextRes(kResConfig, config) || config.empty()) {
        MessageBoxW(nullptr, L"The setup files are damaged. Please download the setup again.", L"Setup", MB_OK | MB_ICONERROR);
        return 1;
    }
    cfg.Deserialize(DecodeText(config.data(), (DWORD)config.size()));
    g.appName = cfg.Get(L"AppName", L"Application");
    g.appVersion = cfg.Get(L"AppVersion", L"1.0");
    g.elevated = IsProcessElevated();
    std::wstring color = cfg.Get(L"WizardColor");
    if (color.size() == 7 && color[0] == L'#') {
        unsigned long c = wcstoul(color.c_str() + 1, nullptr, 16);
        g.wizColor = RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
    }

    Args a = ParseArgs();
    g.silent = a.silent;
    g.passive = a.passive;
    g.updateOnly = a.updateOnly;
    g.pageState = DecodePageState(a.pageState);
    g_closeApps = a.closeApps;
    g.noRun = a.noRun;
    InitializeCriticalSection(&g_logCs);
    if (!a.log.empty()) {
        // Relative to the folder setup was started in. Its other copies (elevated,
        // or the uninstaller's temporary one) run in another folder.
        wchar_t full[MAX_PATH * 4];
        DWORD n = GetFullPathNameW(a.log.c_str(), ARRAYSIZE(full), full, nullptr);
        if (n && n < ARRAYSIZE(full) && a.log != full) {
            a.log = full;
            if (a.log.back() != L'\\') g_logArg = L" \"/LOGPATH=" + a.log + L"\"";
        }
        // Shared for writing: the uninstaller's temporary copy appends to the
        // same log while stage 1 still has it open (it waits for the result).
        // Appends from several processes do not overwrite each other.
        // Elevated: the path comes from whoever started setup, so never append
        // through a link (a junction on the way, a symbolic link, or a hard
        // link to another file).
        if (!g.elevated || GuardParent(a.log)) {
            // FILE_READ_ATTRIBUTES: GetFileInformationByHandle below needs it.
            g_log = CreateFileW(a.log.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_ALWAYS, g.elevated ? FILE_FLAG_OPEN_REPARSE_POINT : 0, nullptr);
            BY_HANDLE_FILE_INFORMATION fi;
            if (g.elevated && g_log != INVALID_HANDLE_VALUE &&
                (!GetFileInformationByHandle(g_log, &fi) || (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || fi.nNumberOfLinks > 1)) {
                CloseHandle(g_log);
                g_log = INVALID_HANDLE_VALUE;
            }
            g_guard.ReleaseAll();
        }
        Log(L"Setup started: " + g.appName + L" " + g.appVersion + (g.elevated ? L" (elevated)" : L""));
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS | ICC_LISTVIEW_CLASSES};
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
                    L"/P\t\t\tThe same; a web UI may show its progress\n"
                    L"/DIR=\"path\"\t\tInstall to the given folder\n"
                    L"/NORUN\t\t\tDo not run any post-install programs\n"
                    L"/LOG=\"file\"\t\tWrite a log of the installation\n"
                    L"/WAITPID=pid\t\tFirst wait (up to 60 s) for that process to exit\n"
                    L"/UPDATE\t\t\tOnly update an existing installation (exit code 3 if none)\n"
                    L"/ALLUSERS, /CURRENTUSER\tInstall for all users or only for you (when the setup allows both)\n"
                    L"/COMPONENTS=\"a,b\"\tInstall exactly these components (plus the required ones)\n"
                    L"/CLOSEAPPS\t\tSilent: ask programs that use the app's files to close\n"
                    L"/ALLOWDOWNGRADE\tInstall even if a newer version is installed\n"
                    L"/NATIVEUI\t\tUse the classic wizard instead of the web UI\n"
                    L"/WEBDEVTOOLS\t\tEnable developer tools in the web UI (F12)\n\n"
                    L"Exit codes: 0 success, 1 failed, 2 cancelled, 3 not installed (/UPDATE), 4 newer version installed",
                    (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONINFORMATION);
        rc = 0;
    } else if (DWORD need[4], have[4]; ParseVersion(cfg.Get(L"MinVersion"), need) && WindowsVersion(have) && CompareVersion(have, need) < 0) {
        std::wstring m = g.appName + L" requires Windows " + cfg.Get(L"MinVersion") + L" or later. This computer has Windows " +
                         std::to_wstring(have[0]) + L"." + std::to_wstring(have[1]) + L"." + std::to_wstring(have[2]) + L".";
        Log(m);
        if (!g.silent) MessageBoxW(nullptr, m.c_str(), (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONERROR);
        rc = 1;
    } else if ((rc = ChooseScope(a)) >= 0) {
        // Cancelled, or the elevated copy did the installation.
    } else if ((rc = DropElevation(a, L" /CURRENTUSER")) >= 0) {
        // A per-user installation started elevated: done without administrator rights.
    } else {
        // One setup or uninstaller per app at a time; a silent setup waits for
        // one that is running (an uninstall started just before, say).
        HANDLE mutex = AcquireSetupMutex(g.silent);
        if (!mutex) {
            Log(L"Setup or the uninstaller of " + g.appName + L" is already running. Exit code: 1");
            if (!g.silent) MessageBoxW(nullptr, L"Setup is already running.", (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONWARNING);
            return 1;
        }
        // FilesBytes (builders from 2.5): the files' full size, which identical
        // files packed once make larger than the payload.
        ULONGLONG files = _wcstoui64(cfg.Get(L"FilesBytes").c_str(), nullptr, 10);
        g.payloadBytes = g.requiredBytes = files ? files : payload.footer.rawSize;
        CloseHandle(payload.file);
        payload.file = INVALID_HANDLE_VALUE;
        std::wstring prev;  // the previous install folder, from the Settings > Apps entry
        if (RegisterInAppsList()) {
            prev = Trim(ReadRegString(UninstallRoot(), UninstallSubkey(), L"InstallLocation"));
            if (prev.size() >= 2 && prev.front() == L'"' && prev.back() == L'"') prev = prev.substr(1, prev.size() - 2);  // NSIS quotes it
            if (!IsDir(prev)) prev.clear();
        }
        g.prevDir = prev;
        if (!prev.empty()) g.prevVersion = Trim(ReadRegString(UninstallRoot(), UninstallSubkey(), L"DisplayVersion"));
        g.installDir = a.dir;
        if (g.installDir.empty() && !prev.empty()) {  // upgrade: reuse the previous install folder
            g.installDir = prev;
            Log(L"Previous installation found: " + prev);
        }
        if (g.installDir.empty()) g.installDir = ExpandConstants(cfg.Get(L"DefaultDirName"));

        // /UPDATE: only update an existing installation, never install fresh.
        // Installed = a Settings > Apps entry whose folder exists, or uninstall.dat
        // in the target folder (for setups without the Apps entry).
        // A page that runs silently decides itself: it may take over an older
        // installation that another installer made (setup.info.update).
        bool pageSilent = g.silent && PageRunsSilently(a);
        if (a.updateOnly && !pageSilent && prev.empty() && !Exists(PathIn(g.installDir, L"uninstall.dat"))) {
            Log(L"/UPDATE: " + g.appName + L" is not installed, so there is nothing to update. Exit code: " +
                std::to_wstring(kExitNotInstalled));
            if (!g.silent)
                MessageBoxW(nullptr, (g.appName + L" is not installed, so it cannot be updated.").c_str(),
                            (L"Setup - " + g.appName).c_str(), MB_OK | MB_ICONINFORMATION);
            CloseHandle(mutex);
            if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
            CoUninitialize();
            return kExitNotInstalled;
        }
        if (a.updateOnly) Log(L"/UPDATE: updating the installation in " + g.installDir);
        if (int r = CheckDowngrade(a.allowDowngrade); r >= 0) {
            CloseHandle(mutex);
            if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
            CoUninitialize();
            return r;
        }
        if (!LoadComponents(g.installDir, a.components, a.hasComponents) && g.silent) {
            Log(L"Exit code: 1");
            CloseHandle(mutex);
            if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
            CoUninitialize();
            return 1;
        }
        if (!cfg.components.empty()) Log(L"Components: " + ComponentsSummary());
        WaitForPid(a.waitPid);

        bool fallback = cfg.GetBool(L"CustomUIFallback", true);
        if (g.silent && !pageSilent) {
            rc = RunSilent();
        } else if (!HasWebUi() || (a.nativeUi && fallback)) {
            rc = RunWizard(show);
        } else {
            gw.devTools = a.webDevTools;
            gw.hidden = g.silent;
            if (!RunWebUi(rc)) {
                if (fallback && g.silent) {
                    Log(L"Installing without the page.");
                    bool installed = !prev.empty() || Exists(PathIn(g.installDir, L"uninstall.dat"));
                    rc = a.updateOnly && !installed ? kExitNotInstalled : RunSilent();
                } else if (fallback) {
                    Log(L"Falling back to the classic wizard.");
                    rc = RunWizard(show);
                } else if (!CanShowWindows()) {
                    Log(L"The page is required (CustomUIFallback=no); nothing was installed.");
                    rc = 1;
                } else {
                    std::wstring m = L"This setup program could not display its user interface because " + gw.failReason +
                                     L".\n\nSetup requires the Microsoft Edge WebView2 Runtime. Would you like to download it now?";
                    if (MessageBoxW(nullptr, m.c_str(), (L"Setup - " + g.appName).c_str(), MB_YESNO | MB_ICONERROR) == IDYES)
                        OpenLink(kWebView2Download, nullptr);  // as the signed-in user, never elevated
                    rc = 1;
                }
            }
        }
        if (mutex) CloseHandle(mutex);
    }
    if (!g.tmpDir.empty()) {
        DeleteTree(g.tmpDir);  // the contents, while the folder is still locked in place
        UnlockPrivateDir(g.tmpDir);
        RemoveDirectoryW(g.tmpDir.c_str());
    }
    Log(L"Exit code: " + std::to_wstring(rc));
    if (g_log != INVALID_HANDLE_VALUE) CloseHandle(g_log);
    CoUninitialize();
    return rc;
}
