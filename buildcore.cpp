// SetupBuilder core - see buildcore.h.
#include "buildcore.h"
#include "condition.h"
#include <bcrypt.h>
#include <compressapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <future>
#include <set>
#include <condition_variable>
#include <mutex>
#include <thread>
// LZMA SDK (deps\lzma\C, public domain), linked statically (build.cmd)
#include "Lzma2Enc.h"
#include "lzmatools.h"

// Parts of the SDK's LZMA encoder that Lzma2Enc.c uses as well (no header declares them).
extern "C" {
SRes LzmaEnc_MemPrepare(CLzmaEncHandle p, const Byte* src, SizeT srcLen, UInt32 keepWindowSize, ISzAllocPtr alloc, ISzAllocPtr allocBig);
SRes LzmaEnc_CodeOneMemBlock(CLzmaEncHandle p, BoolInt reInit, Byte* dest, size_t* destLen, UInt32 desiredPackSize, UInt32* unpackSize);
void LzmaEnc_Finish(CLzmaEncHandle p);
void LzmaEnc_SaveState(CLzmaEncHandle p);
void LzmaEnc_RestoreState(CLzmaEncHandle p);
}

#pragma comment(lib, "cabinet.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

using namespace sp;

namespace sb {

const wchar_t* const kSetupKeys[] = {
    L"AppId", L"AppName", L"AppVersion", L"AppPublisher", L"AppCopyright", L"AppURL", L"DefaultDirName",
    L"InstallScope", L"PrivilegesRequired", L"MinVersion", L"AddToPath", L"OutputFile", L"LicenseFile", L"InfoBeforeFile", L"SetupIcon", L"WizardColor",
    L"Compression", L"Lzma2Level", L"Lzma2Dictionary", L"DiskSliceSize", L"HardLinks", L"Uninstaller", L"CreateUninstallRegKey", L"AllowChangeDir",
    L"UseCustomUI", L"CustomUI", L"CustomUIFallback", L"CustomUISilent", L"CustomUIAsksScope", L"CustomUISize", L"UninstallCustomUI", L"UninstallCustomUISize"};
const size_t kSetupKeyCount = sizeof(kSetupKeys) / sizeof(kSetupKeys[0]);

// ===========================================================================
// Helpers
// ===========================================================================
[[noreturn]] static void Fail(const wchar_t* fmt, ...) {
    wchar_t buf[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    throw BuildError{buf};
}

static std::wstring ErrText(DWORD e) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&buf, 0, nullptr);
    std::wstring s = buf ? buf : L"Unknown error.";
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ')) s.pop_back();
    return s;
}

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { Close(); }
    void Close() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};

// Antivirus scanners and indexers briefly open freshly written files, above all
// executables. Repeats `action` for up to 5 seconds while it fails for that reason.
// `action` must set the last error when it returns false. Cancelling the build
// ends the wait, unless `cancel` is null.
template <class F>
static bool RetryWhileBusy(const std::atomic<bool>* cancel, F&& action) {
    for (int attempt = 0;; ++attempt) {
        if (action()) return true;
        DWORD e = GetLastError();
        bool busy = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_USER_MAPPED_FILE;
        if (!busy || attempt >= 25) {
            SetLastError(e);
            return false;
        }
        if (cancel && *cancel) throw BuildError{L"Build cancelled."};
        Sleep(200);
    }
}

// Sets the last error when it returns false.
static bool ReadAll(const std::wstring& path, std::vector<BYTE>& out) {
    Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!f.ok()) return false;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f.h, &size)) return false;
    if (size.QuadPart > (1ll << 31)) { SetLastError(ERROR_FILE_TOO_LARGE); return false; }
    out.resize((size_t)size.QuadPart);
    size_t done = 0;
    while (done < out.size()) {
        DWORD got = 0;
        if (!ReadFile(f.h, out.data() + done, (DWORD)(out.size() - done), &got, nullptr)) return false;
        if (!got) { SetLastError(ERROR_HANDLE_EOF); return false; }  // became shorter meanwhile
        done += got;
    }
    return true;
}

static void WriteAll(HANDLE h, const void* data, size_t n, const std::wstring& path) {
    const BYTE* p = (const BYTE*)data;
    while (n) {
        DWORD chunk = (DWORD)std::min<size_t>(n, 1u << 30), put = 0;
        if (!WriteFile(h, p, chunk, &put, nullptr) || put != chunk)
            Fail(L"Cannot write \"%s\": %s", path.c_str(), ErrText(GetLastError()).c_str());
        p += put;
        n -= put;
    }
}

static bool IsDir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static std::wstring ParentDir(const std::wstring& p) {
    size_t s = p.find_last_of(L'\\');
    return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}

static bool IsAbsolute(const std::wstring& p) {
    return (p.size() > 2 && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) ||
           (p.size() > 1 && (p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/'));
}

static std::wstring FullPath(const std::wstring& base, const std::wstring& p) {
    std::wstring joined = IsAbsolute(p) || base.empty() ? p : base + L"\\" + p;
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(joined.c_str(), ARRAYSIZE(buf), buf, nullptr);
    return n && n < ARRAYSIZE(buf) ? std::wstring(buf) : joined;
}

static std::wstring FormatSize(ULONGLONG b) {
    wchar_t buf[64];
    if (b >= (1ull << 30)) swprintf_s(buf, L"%.2f GB", b / 1073741824.0);
    else if (b >= (1ull << 20)) swprintf_s(buf, L"%.2f MB", b / 1048576.0);
    else swprintf_s(buf, L"%.1f KB", b / 1024.0);
    return buf;
}

static std::wstring Where(int line, const wchar_t* section, const std::wstring& what) {
    if (line > 0) return L"Line " + std::to_wstring(line);
    return std::wstring(section) + L" entry \"" + what + L"\"";
}

// ===========================================================================
// Project model
// ===========================================================================
std::wstring Project::Dir() const {
    if (!path.empty()) return ParentDir(path);
    wchar_t cwd[MAX_PATH * 2];
    GetCurrentDirectoryW(ARRAYSIZE(cwd), cwd);
    return cwd;
}

std::wstring Project::Get(const std::wstring& key, const std::wstring& def) const {
    auto it = setup.find(Lower(key));
    return it == setup.end() || Trim(it->second).empty() ? def : Trim(it->second);
}

void Project::Set(const std::wstring& key, const std::wstring& value) { setup[Lower(key)] = value; }

Project NewProject() {
    Project p;
    p.Set(L"AppName", L"My Application");
    p.Set(L"AppVersion", L"1.0");
    p.Set(L"InstallScope", L"user");
    p.Set(L"Compression", L"lzms");
    p.Set(L"Uninstaller", L"yes");
    p.Set(L"CreateUninstallRegKey", L"yes");
    p.Set(L"AllowChangeDir", L"yes");
    return p;
}

std::wstring ResolvePath(const Project& p, const std::wstring& path) {
    return path.empty() ? path : FullPath(p.Dir(), path);
}

std::wstring MakeRelative(const Project& p, const std::wstring& absPath) {
    if (p.path.empty() || !IsAbsolute(absPath)) return absPath;
    std::wstring dir = p.Dir() + L"\\";
    if (IStartsWith(absPath, dir)) return absPath.substr(dir.size());
    return absPath;
}

std::wstring InstallScope(const Project& p) {
    std::wstring s = Lower(p.Get(L"InstallScope"));
    if (s.empty()) {
        std::wstring priv = Lower(p.Get(L"PrivilegesRequired", L"lowest"));
        return priv == L"lowest" ? L"user" : priv == L"admin" ? L"global" : L"";
    }
    return s == L"user" || s == L"global" || s == L"preferuser" || s == L"preferglobal" ? s : L"";
}

// ---- Code signing -----------------------------------------------------------
static const wchar_t kSettingsKey[] = L"Software\\SetupBuilder";

std::wstring SavedSignTool(bool* enabled) {
    DWORD size = 0, on = 0, onSize = sizeof(on);
    std::wstring cmd;
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"SignTool", RRF_RT_REG_SZ, nullptr, nullptr, &size) == ERROR_SUCCESS && size) {
        cmd.resize(size / sizeof(wchar_t) + 1);
        if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"SignTool", RRF_RT_REG_SZ, nullptr, cmd.data(), &size) == ERROR_SUCCESS)
            cmd.resize(wcslen(cmd.c_str()));
        else
            cmd.clear();
    }
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"SignEnabled", RRF_RT_REG_DWORD, nullptr, &on, &onSize) != ERROR_SUCCESS)
        on = 0;
    if (enabled) *enabled = on != 0;
    return cmd;
}

void SaveSignTool(const std::wstring& command, bool enabled) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        Fail(L"Cannot save the setting in HKCU\\%s", kSettingsKey);
    DWORD on = enabled ? 1 : 0;
    RegSetValueExW(k, L"SignTool", 0, REG_SZ, (const BYTE*)command.c_str(), (DWORD)((command.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(k, L"SignEnabled", 0, REG_DWORD, (const BYTE*)&on, sizeof(on));
    RegCloseKey(k);
}

std::wstring ConfiguredSignTool() {
    DWORD n = GetEnvironmentVariableW(L"SETUPBUILDER_SIGNTOOL", nullptr, 0);
    if (n) {
        std::wstring env(n, L'\0');
        n = GetEnvironmentVariableW(L"SETUPBUILDER_SIGNTOOL", env.data(), n);
        env.resize(n);
        if (!Trim(env).empty()) return Trim(env);
    }
    bool on = false;
    std::wstring cmd = Trim(SavedSignTool(&on));
    return on ? cmd : L"";
}

// Runs the sign command for one file; its output goes to the build log.
static void SignFile(const std::wstring& command, const std::wstring& file, const wchar_t* what, const BuildCallbacks& cb) {
    auto log = [&](const std::wstring& s) { if (cb.log) cb.log(s); };
    std::wstring cmd;
    bool hasFile = false;
    for (size_t i = 0; i < command.size(); ++i) {
        if (command[i] == L'$' && i + 1 < command.size() && command[i + 1] == L'f') {
            // The path must end up inside quotes, also when the command already has
            // "$f" (or "...\$f"): outside them, & | < > in it would run commands.
            // The path has no quote itself (checked below), so inside a quoted part
            // it is inserted as it is, otherwise in its own quotes.
            bool insideQuotes = std::count(cmd.begin(), cmd.end(), L'"') % 2 == 1;
            cmd += insideQuotes ? file : L"\"" + file + L"\"";
            hasFile = true;
            ++i;
        }
        else if (command[i] == L'$' && i + 1 < command.size() && command[i + 1] == L'$') { cmd += L'$'; ++i; }
        else cmd += command[i];
    }
    if (!hasFile) Fail(L"The sign command must contain $f where the file name goes, e.g.\nsigntool sign /a /fd sha256 /tr http://timestamp.digicert.com /td sha256 $f");
    // The command runs through cmd, which expands %VAR% and !VAR! even inside
    // quotes and treats " specially: a file path with these cannot be passed safely.
    if (file.find_first_of(L"%!\"^") != std::wstring::npos)
        Fail(L"\"%s\" cannot be signed: its path contains %%, !, ^ or \". Choose an output path without them.", file.c_str());
    log(std::wstring(L"Signing ") + what);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) Fail(L"Cannot run the sign command: %s", ErrText(GetLastError()).c_str());
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    // A job, so that cancelling ends the command and everything it started.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring line = L"\"" + std::wstring(sys) + L"\\cmd.exe\" /d /s /c \"" + cmd + L"\"";
    // Only the pipe's write end is inherited, nothing else of this process.
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<BYTE> attrBuf(attrSize);
    auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
    bool listOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), nullptr, nullptr);
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
    si.StartupInfo.hStdInput = nullptr;
    si.lpAttributeList = listOk ? attrs : nullptr;
    PROCESS_INFORMATION pi;
    DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | (listOk ? EXTENDED_STARTUPINFO_PRESENT : 0);
    BOOL ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD err = GetLastError();
    if (listOk) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); if (job) CloseHandle(job); Fail(L"Cannot run the sign command: %s", ErrText(err).c_str()); }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    // Read while the command runs; stop when it has exited, even if something it
    // started still holds the pipe open. Cancel ends it.
    std::string out;
    char buf[4096];
    bool cancelled = false;
    auto drain = [&] {
        DWORD avail = 0, got = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
               ReadFile(rd, buf, (DWORD)std::min<size_t>(sizeof(buf), avail), &got, nullptr) && got)
            out.append(buf, got);
    };
    while (WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT) {
        drain();
        if (cb.cancel && *cb.cancel) { cancelled = true; break; }
    }
    drain();
    CloseHandle(rd);
    DWORD code = 1;
    if (!cancelled) GetExitCodeProcess(pi.hProcess, &code);
    if (job) CloseHandle(job);  // ends anything still running from the command
    else if (cancelled) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (cancelled) Fail(L"Build cancelled.");
    int wn = MultiByteToWideChar(CP_OEMCP, 0, out.data(), (int)out.size(), nullptr, 0);
    std::wstring wout(wn, L'\0');
    MultiByteToWideChar(CP_OEMCP, 0, out.data(), (int)out.size(), wout.data(), wn);
    for (auto& l : Split(wout, L'\n'))
        if (!Trim(l).empty()) log(L"   " + Trim(l));
    if (code != 0) Fail(L"Signing %s failed (the sign command exited with code %lu).", what, code);
}

// Validates with a stand-in for every function; the installer evaluates them.
std::wstring CheckError(const std::wstring& expr, const std::set<std::wstring>& components) {
    std::wstring err;
    int r = EvalCondition(expr, [&](const std::wstring& name, const std::vector<std::wstring>& args, std::wstring& e) {
        HKEY root; std::wstring sub; REGSAM view;
        if (name.compare(0, 3, L"reg") == 0 && args[0].find(L'{') == std::wstring::npos && !ParseRegPath(args[0], root, sub, view)) {
            e = name + L": the key must start with HKLM\\, HKCU\\ or HKCR\\ (or HKLM32\\, HKCU32\\)";
            return -1;
        }
        DWORD v[4];
        if (name == L"regdwordatleast" && args[2].find_first_not_of(L"0123456789") != std::wstring::npos &&
            !(args[2].size() > 2 && IStartsWith(args[2], L"0x"))) { e = L"regdwordatleast: the last argument must be a number"; return -1; }
        if (name == L"minversion" && !ParseVersion(args[0], v)) { e = L"minversion: use a version like 10.0.22000"; return -1; }
        if (name == L"fileversionatleast" && !ParseVersion(args[1], v)) { e = L"fileversionatleast: use a version like 14.40"; return -1; }
        if (name == L"component" && !components.count(Lower(args[0]))) { e = L"component: unknown component \"" + args[0] + L"\""; return -1; }
        return 0;
    }, err);
    return r < 0 ? err : L"";
}

std::wstring DefaultDirName(const Project& p) {
    std::wstring scope = InstallScope(p);
    const wchar_t* base = scope == L"global" ? L"{pf}\\" : scope == L"user" ? L"{userpf}\\" : L"{autopf}\\";
    // Characters no folder name can have would make every default install fail.
    // "\" and "/" stay: they work (as a subfolder), and installed copies are there.
    std::wstring name = p.Get(L"AppName", L"MyApp");
    for (wchar_t& ch : name)
        if (wcschr(L":*?\"<>|", ch)) ch = L'_';
    return p.Get(L"DefaultDirName", base + name);
}

static std::wstring SafeFileName(const std::wstring& s) {
    std::wstring r;
    for (wchar_t c : s) r += wcschr(L"\\/:*?\"<>|", c) ? L'_' : c;
    return r;
}

std::wstring OutputPath(const Project& p) {
    return ResolvePath(p, p.Get(L"OutputFile", L"Output\\" + SafeFileName(p.Get(L"AppName", L"Setup")) + L"Setup.exe"));
}

// Parses:  Name: value; Name: "quoted ""value"""; ...
static void ParseEntry(const std::wstring& s, int line, std::map<std::wstring, std::wstring>& kv) {
    size_t i = 0, n = s.size();
    for (;;) {
        while (i < n && iswspace(s[i])) ++i;
        if (i >= n) return;
        size_t colon = s.find(L':', i);
        if (colon == std::wstring::npos) Fail(L"Line %d: expected \"Name: value\"", line);
        std::wstring key = Lower(Trim(s.substr(i, colon - i)));
        if (key.empty() || key.find(L';') != std::wstring::npos) Fail(L"Line %d: expected \"Name: value\"", line);
        i = colon + 1;
        while (i < n && iswspace(s[i])) ++i;
        std::wstring val;
        if (i < n && s[i] == L'"') {
            ++i;
            for (;;) {
                if (i >= n) Fail(L"Line %d: unterminated quoted string", line);
                if (s[i] == L'"') {
                    if (i + 1 < n && s[i + 1] == L'"') { val += L'"'; i += 2; continue; }
                    ++i;
                    break;
                }
                val += s[i++];
            }
            while (i < n && iswspace(s[i])) ++i;
            if (i < n && s[i] != L';') Fail(L"Line %d: expected ';' after quoted value", line);
        } else {
            size_t semi = s.find(L';', i);
            if (semi == std::wstring::npos) semi = n;
            val = Trim(s.substr(i, semi - i));
            i = semi;
        }
        if (i < n && s[i] == L';') ++i;
        if (kv.count(key)) Fail(L"Line %d: parameter \"%s\" specified more than once", line, key.c_str());
        kv[key] = val;
    }
}

static void CheckKeys(const std::map<std::wstring, std::wstring>& kv, int line, std::initializer_list<const wchar_t*> allowed) {
    for (auto& [k, v] : kv) {
        bool ok = false;
        for (auto* a : allowed) ok |= k == a;
        if (!ok) Fail(L"Line %d: unknown parameter \"%s\"", line, k.c_str());
    }
}

static std::wstring KV(const std::map<std::wstring, std::wstring>& kv, const wchar_t* k) {
    auto it = kv.find(k);
    return it == kv.end() ? L"" : it->second;
}

Project LoadProject(const std::wstring& path) {
    Project p;
    p.path = FullPath(L"", path);
    std::vector<BYTE> bytes;
    if (!ReadAll(p.path, bytes)) Fail(L"Cannot read project file \"%s\": %s", p.path.c_str(), ErrText(GetLastError()).c_str());
    std::wstring text = DecodeText(bytes.data(), bytes.size());

    std::wstring section;
    int lineNo = 0;
    for (auto& raw : Split(text, L'\n')) {
        ++lineNo;
        std::wstring line = Trim(raw);
        if (line.empty() || line[0] == L';' || line.rfind(L"//", 0) == 0) continue;
        if (line[0] == L'[') {
            size_t close = line.find(L']');
            if (close == std::wstring::npos) Fail(L"Line %d: missing ']'", lineNo);
            section = Lower(Trim(line.substr(1, close - 1)));
            if (section != L"setup" && section != L"files" && section != L"run" && section != L"uninstallrun" &&
                section != L"shortcuts" && section != L"registry" && section != L"associations" && section != L"components" &&
                section != L"uninstalldelete")
                Fail(L"Line %d: unknown section [%s]", lineNo, section.c_str());
            continue;
        }
        if (section.empty()) Fail(L"Line %d: text outside of a section", lineNo);
        if (section == L"setup") {
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) Fail(L"Line %d: expected Name=Value", lineNo);
            std::wstring key = Lower(Trim(line.substr(0, eq))), val = Trim(line.substr(eq + 1));
            if (val.size() >= 2 && val.front() == L'"' && val.back() == L'"') val = val.substr(1, val.size() - 2);
            bool known = false;
            for (size_t k = 0; k < kSetupKeyCount; ++k) known |= IEquals(key, kSetupKeys[k]);
            if (!known) Fail(L"Line %d: unknown [Setup] directive \"%s\"", lineNo, key.c_str());
            p.setup[key] = val;
            p.setupLines[key] = lineNo;
            continue;
        }
        std::map<std::wstring, std::wstring> kv;
        ParseEntry(line, lineNo, kv);
        if (section == L"files") {
            CheckKeys(kv, lineNo, {L"source", L"destdir", L"flags", L"check", L"components"});
            FileEntry f;
            f.source = KV(kv, L"source");
            f.destDir = KV(kv, L"destdir").empty() ? L"{app}" : KV(kv, L"destdir");
            for (auto& fl : Words(KV(kv, L"flags"))) {
                if (IEquals(fl, L"recursesubdirs")) f.recurse = true;
                else if (IEquals(fl, L"onlyifdoesntexist") || IEquals(fl, L"uninsneveruninstall")) f.flags += (f.flags.empty() ? L"" : L" ") + Lower(fl);
                else Fail(L"Line %d: unknown flag \"%s\"", lineNo, fl.c_str());
            }
            f.check = KV(kv, L"check");
            f.components = KV(kv, L"components");
            f.line = lineNo;
            p.files.push_back(f);
        } else if (section == L"components") {
            CheckKeys(kv, lineNo, {L"name", L"description", L"flags"});
            p.components.push_back({KV(kv, L"name"), KV(kv, L"description"), KV(kv, L"flags"), L"", lineNo});
        } else if (section == L"registry") {
            CheckKeys(kv, lineNo, {L"root", L"subkey", L"valuetype", L"valuename", L"valuedata", L"flags", L"check", L"components"});
            RegistryEntry r{KV(kv, L"root"), KV(kv, L"subkey"), Lower(KV(kv, L"valuetype")), KV(kv, L"valuename"),
                            KV(kv, L"valuedata"), KV(kv, L"flags"), KV(kv, L"check"), KV(kv, L"components"), lineNo};
            p.registry.push_back(r);
        } else if (section == L"associations") {
            CheckKeys(kv, lineNo, {L"extension", L"protocol", L"progid", L"description", L"target", L"parameters",
                                   L"iconfilename", L"check", L"components"});
            AssocEntry a{KV(kv, L"extension"), KV(kv, L"protocol"), KV(kv, L"progid"), KV(kv, L"description"),
                         KV(kv, L"target"), KV(kv, L"parameters"), KV(kv, L"iconfilename"), KV(kv, L"check"),
                         KV(kv, L"components"), lineNo};
            p.assocs.push_back(a);
        } else if (section == L"uninstalldelete") {
            CheckKeys(kv, lineNo, {L"type", L"name", L"check", L"components"});
            p.uninstallDelete.push_back({Lower(KV(kv, L"type")), KV(kv, L"name"), KV(kv, L"check"), KV(kv, L"components"), lineNo});
        } else if (section == L"shortcuts") {
            CheckKeys(kv, lineNo, {L"name", L"location", L"target", L"filename", L"parameters", L"workingdir",
                                   L"iconfilename", L"description", L"flags", L"check", L"components"});
            ShortcutEntry s;
            s.name = KV(kv, L"name");
            s.location = Lower(KV(kv, L"location"));
            s.target = KV(kv, L"target").empty() ? KV(kv, L"filename") : KV(kv, L"target");
            s.params = KV(kv, L"parameters");
            s.workDir = KV(kv, L"workingdir");
            s.icon = KV(kv, L"iconfilename");
            s.desc = KV(kv, L"description");
            s.flags = KV(kv, L"flags");
            s.check = KV(kv, L"check");
            s.components = KV(kv, L"components");
            s.line = lineNo;
            p.shortcuts.push_back(s);
        } else {
            CheckKeys(kv, lineNo, {L"filename", L"parameters", L"workingdir", L"description", L"flags", L"check", L"components"});
            RunEntry r{KV(kv, L"filename"), KV(kv, L"parameters"), KV(kv, L"workingdir"), KV(kv, L"description"),
                       KV(kv, L"flags"), KV(kv, L"check"), KV(kv, L"components"), lineNo};
            (section == L"run" ? p.run : p.uninstallRun).push_back(r);
        }
    }
    return p;
}

static std::wstring Quote(const std::wstring& s) {
    std::wstring r = L"\"";
    for (wchar_t c : s) { r += c; if (c == L'"') r += L'"'; }
    return r + L"\"";
}

std::wstring SerializeProject(const Project& p) {
    std::wstring s = L"; SetupBuilder project file\r\n\r\n[Setup]\r\n";
    for (size_t i = 0; i < kSetupKeyCount; ++i) {
        std::wstring v = p.Get(kSetupKeys[i]);
        // Loading trims the value and removes one pair of surrounding quotes, so
        // quote values that would otherwise change: "x" or ones with outer spaces.
        if (v != Trim(v) || (v.size() >= 2 && v.front() == L'"' && v.back() == L'"')) v = L"\"" + v + L"\"";
        if (!v.empty()) s += std::wstring(kSetupKeys[i]) + L"=" + v + L"\r\n";
    }
    auto opt = [](const wchar_t* key, const std::wstring& v) { return v.empty() ? std::wstring() : std::wstring(L"; ") + key + L": " + Quote(v); };
    auto flags = [](const std::wstring& f) { return Trim(f).empty() ? std::wstring() : L"; Flags: " + Trim(f); };
    auto comps = [&](const std::wstring& c) { return opt(L"Components", Trim(c)); };
    if (!p.components.empty()) {
        s += L"\r\n[Components]\r\n";
        for (auto& c : p.components) s += L"Name: " + Quote(c.name) + opt(L"Description", c.desc) + flags(c.flags) + L"\r\n";
    }
    s += L"\r\n[Files]\r\n";
    for (auto& f : p.files) {
        std::wstring fl = Trim((f.recurse ? std::wstring(L"recursesubdirs ") : L"") + f.flags);
        s += L"Source: " + Quote(f.source) + L"; DestDir: " + Quote(f.destDir) + flags(fl) + comps(f.components) +
             opt(L"Check", f.check) + L"\r\n";
    }
    s += L"\r\n[Shortcuts]\r\n";
    for (auto& c : p.shortcuts)
        s += L"Name: " + Quote(c.name) + L"; Location: " + c.location + L"; Target: " + Quote(c.target) +
             opt(L"Parameters", c.params) + opt(L"WorkingDir", c.workDir) + opt(L"IconFilename", c.icon) +
             opt(L"Description", c.desc) + flags(c.flags) + comps(c.components) + opt(L"Check", c.check) + L"\r\n";
    auto runs = [&](const wchar_t* title, const std::vector<RunEntry>& v) {
        s += std::wstring(L"\r\n[") + title + L"]\r\n";
        for (auto& r : v)
            s += L"Filename: " + Quote(r.file) + opt(L"Parameters", r.params) + opt(L"WorkingDir", r.workDir) +
                 opt(L"Description", r.desc) + flags(r.flags) + comps(r.components) + opt(L"Check", r.check) + L"\r\n";
    };
    runs(L"Run", p.run);
    runs(L"UninstallRun", p.uninstallRun);
    if (!p.registry.empty()) {
        s += L"\r\n[Registry]\r\n";
        for (auto& r : p.registry)
            s += L"Root: " + r.root + L"; Subkey: " + Quote(r.subkey) + opt(L"ValueType", r.type) +
                 (r.name.empty() && r.type.empty() ? L"" : L"; ValueName: " + Quote(r.name)) + opt(L"ValueData", r.data) +
                 flags(r.flags) + comps(r.components) + opt(L"Check", r.check) + L"\r\n";
    }
    if (!p.assocs.empty()) {
        s += L"\r\n[Associations]\r\n";
        for (auto& a : p.assocs)
            s += (a.ext.empty() ? L"Protocol: " + Quote(a.protocol) : L"Extension: " + Quote(a.ext)) + opt(L"ProgId", a.progId) +
                 opt(L"Description", a.desc) + L"; Target: " + Quote(a.target) + opt(L"Parameters", a.params) +
                 opt(L"IconFilename", a.icon) + comps(a.components) + opt(L"Check", a.check) + L"\r\n";
    }
    if (!p.uninstallDelete.empty()) {
        s += L"\r\n[UninstallDelete]\r\n";
        for (auto& d : p.uninstallDelete)
            s += L"Type: " + d.type + L"; Name: " + Quote(d.name) + comps(d.components) + opt(L"Check", d.check) + L"\r\n";
    }
    return s;
}

void SaveProject(Project& p, const std::wstring& path) {
    std::wstring newPath = FullPath(L"", path);
    if (!IEquals(newPath, p.path)) {
        // Keep relative paths pointing at the same files from the new location.
        Project moved = p;
        moved.path = newPath;
        auto rebase = [&](std::wstring& v) { if (!v.empty()) v = MakeRelative(moved, ResolvePath(p, v)); };
        for (auto* key : {L"outputfile", L"licensefile", L"infobeforefile", L"setupicon", L"customui", L"uninstallcustomui"}) {
            auto it = moved.setup.find(key);
            if (it != moved.setup.end()) rebase(it->second);
        }
        for (auto& f : moved.files) rebase(f.source);
        p = moved;
    }
    std::string utf8 = "\xEF\xBB\xBF" + WideToUtf8(SerializeProject(p));
    std::wstring tmp = newPath + L".tmp";
    {
        Handle f(CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        if (!f.ok()) Fail(L"Cannot save \"%s\": %s", newPath.c_str(), ErrText(GetLastError()).c_str());
        WriteAll(f.h, utf8.data(), utf8.size(), newPath);
    }
    if (!MoveFileExW(tmp.c_str(), newPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD e = GetLastError();
        DeleteFileW(tmp.c_str());
        Fail(L"Cannot save \"%s\": %s", newPath.c_str(), ErrText(e).c_str());
    }
}

// ===========================================================================
// File collection
// ===========================================================================
struct FileItem {
    std::wstring src;
    std::wstring dest;  // relative to {app}, or "{appdata}\..." etc.; backslash separated
    ULONGLONG size;
    FILETIME mtime;
    std::wstring flags, check, components;  // from the [Files] entry
};

// Folders a [Files] DestDir may start with. {tmp} is setup's private temporary
// folder (deleted when setup exits), for prerequisite installers.
static const wchar_t* const kDestRoots[] = {L"{app}", L"{tmp}", L"{appdata}", L"{localappdata}", L"{commonappdata}",
                                            L"{autoappdata}", L"{userdocs}", L"{pf}", L"{pf32}", L"{userpf}", L"{autopf}"};

static bool HasWildcard(const std::wstring& s) { return s.find_first_of(L"*?") != std::wstring::npos; }

// `skipped` gets the subfolders whose files are left out, each with the reason.
static void CollectDir(const std::wstring& dir, const std::wstring& mask, const std::wstring& destRel, bool recurse,
                       std::vector<FileItem>& out, std::vector<std::wstring>* skipped = nullptr) {
    auto unreadable = [&](DWORD e) {
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_NO_MORE_FILES) return false;  // just no match
        if (skipped) skipped->push_back(L"\"" + dir + L"\" could not be read completely (" + ErrText(e) + L")");
        return true;
    };
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\" + mask).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            out.push_back({dir + L"\\" + fd.cFileName, destRel.empty() ? fd.cFileName : destRel + L"\\" + fd.cFileName,
                           ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, fd.ftLastWriteTime});
        } while (FindNextFileW(h, &fd));
        DWORD e = GetLastError();
        FindClose(h);
        if (unreadable(e)) return;
    } else if (unreadable(GetLastError())) {
        return;
    }
    if (!recurse) return;
    h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr,
                         FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) { unreadable(GetLastError()); return; }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            if (skipped) skipped->push_back(L"\"" + dir + L"\\" + fd.cFileName + L"\" is a link or junction, which is not followed");
            continue;
        }
        CollectDir(dir + L"\\" + fd.cFileName, mask, destRel.empty() ? fd.cFileName : destRel + L"\\" + fd.cFileName,
                   true, out, skipped);
    } while (FindNextFileW(h, &fd));
    DWORD e = GetLastError();
    FindClose(h);
    unreadable(e);
}

// The destination inside the payload: relative to {app} ("data\sub"), or
// "{root}\rest" for the other kDestRoots.
static std::wstring DestRelative(const FileEntry& e) {
    std::wstring dest = e.destDir.empty() ? L"{app}" : e.destDir;
    std::wstring root;
    for (auto* r : kDestRoots)
        if (IStartsWith(dest, r) && (dest.size() == wcslen(r) || dest[wcslen(r)] == L'\\' || dest[wcslen(r)] == L'/')) root = r;
    if (root.empty())
        Fail(L"%s: DestDir must start with {app}, {tmp}, {appdata}, {localappdata}, {commonappdata}, {autoappdata}, "
             L"{userdocs}, {pf}, {pf32}, {userpf} or {autopf}",
             Where(e.line, L"[Files]", e.source).c_str());
    std::wstring rel = dest.substr(root.size());
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    // Spelled as setup spells it when unpacking ("a\\b" and "a\.\b" are "a\b"):
    // it finds a file's Flags, Check and Components by this path.
    std::wstring clean;
    for (auto& part : Split(rel, L'\\')) {
        if (part.empty() || part == L".") continue;
        if (part == L".." || part.find_first_of(L":{}") != std::wstring::npos)
            Fail(L"%s: invalid DestDir", Where(e.line, L"[Files]", e.source).c_str());
        clean += (clean.empty() ? L"" : L"\\") + part;
    }
    rel = clean;
    if (root == L"{app}") return rel;
    root = Lower(root);
    return rel.empty() ? root : root + L"\\" + rel;
}

static std::wstring DestDisplay(const std::wstring& dest) { return dest[0] == L'{' ? dest : L"{app}\\" + dest; }

static std::vector<FileItem> CollectFiles(const Project& p, std::vector<std::wstring>* skipped = nullptr) {
    std::vector<FileItem> files;
    for (auto& e : p.files) {
        std::wstring where = Where(e.line, L"[Files]", e.source);
        if (Trim(e.source).empty()) Fail(L"%s: Source is required", where.c_str());
        std::wstring rel = DestRelative(e);
        std::wstring full = ResolvePath(p, e.source);
        size_t before = files.size();
        if (HasWildcard(full)) {
            std::wstring dir = ParentDir(full);
            if (HasWildcard(dir)) Fail(L"%s: wildcards are only allowed in the file name part of Source", where.c_str());
            if (!IsDir(dir)) Fail(L"%s: source folder not found: %s", where.c_str(), dir.c_str());
            size_t had = skipped ? skipped->size() : 0;
            CollectDir(dir, full.substr(dir.size() + 1), rel, e.recurse, files, skipped);
            for (size_t i = had; skipped && i < skipped->size(); ++i) (*skipped)[i] = where + L": " + (*skipped)[i];
        } else if (IsDir(full)) {
            Fail(L"%s: \"%s\" is a folder; use \"%s\\*\" with recursesubdirs", where.c_str(), e.source.c_str(), e.source.c_str());
        } else {
            WIN32_FILE_ATTRIBUTE_DATA ad;
            if (!GetFileAttributesExW(full.c_str(), GetFileExInfoStandard, &ad))
                Fail(L"%s: source file not found: %s", where.c_str(), full.c_str());
            std::wstring leaf = full.substr(full.find_last_of(L'\\') + 1);
            files.push_back({full, rel.empty() ? leaf : rel + L"\\" + leaf,
                             ((ULONGLONG)ad.nFileSizeHigh << 32) | ad.nFileSizeLow, ad.ftLastWriteTime});
        }
        if (files.size() == before) Fail(L"%s: no files match \"%s\"", where.c_str(), e.source.c_str());
        // A name in {app} that starts with "{" would be taken for a root such as {tmp}.
        if (rel.empty())
            for (size_t i = before; i < files.size(); ++i)
                if (files[i].dest[0] == L'{') files[i].dest = L"{app}\\" + files[i].dest;
        std::wstring comps = e.components;
        std::replace(comps.begin(), comps.end(), L',', L' ');
        std::wstring normalized;
        for (auto& n : Words(comps)) normalized += (normalized.empty() ? L"" : L" ") + Lower(n);
        for (size_t i = before; i < files.size(); ++i) {
            files[i].flags = e.flags;
            files[i].check = e.check;
            files[i].components = normalized;
        }
    }
    // Later entries override earlier ones with the same destination.
    std::map<std::wstring, size_t> byDest;
    for (size_t i = 0; i < files.size(); ++i) byDest[Lower(files[i].dest)] = i;
    std::vector<FileItem> unique;
    for (size_t i = 0; i < files.size(); ++i)
        if (byDest[Lower(files[i].dest)] == i) unique.push_back(std::move(files[i]));
    return unique;
}

std::vector<std::wstring> ListInstalledFiles(const Project& p, size_t limit) {
    std::vector<std::wstring> out;
    for (auto& e : p.files) {
        try {
            Project one = p;
            one.files = {e};
            for (auto& f : CollectFiles(one)) {
                out.push_back(DestDisplay(f.dest));
                if (out.size() >= limit) return out;
            }
        } catch (const BuildError&) {
        }
    }
    return out;
}

// ===========================================================================
// Compression pipeline (parallel, order preserving, bounded memory)
// ===========================================================================
static bool CompressWith(DWORD alg, DWORD blockSize, const BYTE* in, size_t n, std::vector<BYTE>& out) {
    COMPRESSOR_HANDLE h = nullptr;
    if (!CreateCompressor(alg, nullptr, &h)) return false;
    if (blockSize && !SetCompressorInformation(h, COMPRESS_INFORMATION_CLASS_BLOCK_SIZE, &blockSize, sizeof(blockSize))) {
        CloseCompressor(h);
        return false;
    }
    SIZE_T need = 0;
    Compress(h, in, n, nullptr, 0, &need);
    bool ok = false;
    if (need) {
        out.resize(need);
        SIZE_T got = 0;
        ok = Compress(h, in, n, out.data(), out.size(), &got) != 0;
        out.resize(got);
    }
    CloseCompressor(h);
    if (!ok) return false;
    DECOMPRESSOR_HANDLE d = nullptr;  // verify the round trip before trusting the output
    if (!CreateDecompressor(alg, nullptr, &d)) return false;
    std::vector<BYTE> back(n);
    SIZE_T got = 0;
    ok = Decompress(d, out.data(), out.size(), back.data(), back.size(), &got) && got == n && memcmp(back.data(), in, n) == 0;
    CloseDecompressor(d);
    return ok;
}

struct Compressed {
    std::vector<BYTE> data;
    ChunkInfo info = {};
};

static Compressed CompressChunk(std::vector<BYTE> raw, DWORD alg) {
    Compressed c;
    c.info.rawSize = (uint32_t)raw.size();
    std::vector<BYTE> best, trial;
    if (alg) {
        std::vector<DWORD> blocks = {0};
        if (alg == COMPRESS_ALGORITHM_LZMS) blocks = {0, 1u << 20};
        for (DWORD bs : blocks)
            if (CompressWith(alg, bs, raw.data(), raw.size(), trial) && (best.empty() || trial.size() < best.size()))
                best.swap(trial);
        if (best.empty()) Fail(L"Compression failed: %s", ErrText(GetLastError()).c_str());
    }
    if (best.empty() || best.size() >= raw.size()) {
        c.info.stored = 1;
        c.data = std::move(raw);
    } else {
        c.data = std::move(best);
    }
    c.info.compSize = (uint32_t)c.data.size();
    if (!Sha256(c.data.data(), c.data.size(), c.info.sha256)) Fail(L"Cannot compute a chunk hash.");
    return c;
}

// Receives compressed chunk data. It is appended to the installer .exe unless
// that would make the .exe too large for Windows to run (or slicing was
// requested), in which case everything goes to "<base>-N.bin" slice files.
class DataSink {
public:
    DataSink(HANDLE exe, const std::wstring& exePath, ULONGLONG exeEnd, const std::wstring& slicePrefix, ULONGLONG forcedSlice)
        : exe_(exe), exePath_(exePath), exeEnd_(exeEnd), prefix_(slicePrefix), sliceSize_(forcedSlice ? forcedSlice : kDefaultSliceSize) {
        if (forcedSlice) external_ = true;
    }
    DataSink(const DataSink&) = delete;
    DataSink& operator=(const DataSink&) = delete;
    ~DataSink() {
        CloseSlice();
        if (!committed_) for (auto& f : files_) DeleteFileW((f + L".tmp").c_str());
    }

    void Write(const void* data, size_t n) {
        if (!external_ && exeEnd_ + written_ + n + kExeReserve > kMaxExeSize) MoveToSlices();
        if (external_) WriteSlices((const BYTE*)data, n);
        else WriteAll(exe_, data, n, exePath_);
        written_ += n;
    }

    void Finish() { CloseSlice(); }
    // Slices are written as "<name>-N.bin.tmp", so a failed or cancelled build leaves
    // the previous installer and its slices intact. Called once the new .exe is
    // in place: gives the slices their names and deletes old ones beyond them.
    // Not interrupted by Cancel: stopping halfway would leave the .exe without its data.
    void Commit() {
        for (auto& f : files_)
            if (!RetryWhileBusy(nullptr, [&] { return MoveFileExW((f + L".tmp").c_str(), f.c_str(), MOVEFILE_REPLACE_EXISTING) != 0; }))
                Fail(L"Cannot write \"%s\": %s\nThe new installer does not work without this file. Close programs that use it, then build again.",
                     f.c_str(), ErrText(GetLastError()).c_str());
        committed_ = true;
        for (size_t i = files_.size() + 1;; ++i) {
            std::wstring stale = prefix_ + L"-" + std::to_wstring(i) + L".bin";
            if (GetFileAttributesW(stale.c_str()) == INVALID_FILE_ATTRIBUTES) break;
            if (!RetryWhileBusy(nullptr, [&] { return DeleteFileW(stale.c_str()) != 0; })) Fail(L"Cannot delete old data file \"%s\": %s", stale.c_str(), ErrText(GetLastError()).c_str());
        }
    }
    bool External() const { return external_; }
    ULONGLONG Written() const { return written_; }
    ULONGLONG SliceSize() const { return sliceSize_; }
    ULONGLONG ExeEnd() const { return exeEnd_; }
    const std::vector<std::wstring>& Files() const { return files_; }

private:
    void MoveToSlices() {
        external_ = true;
        std::vector<BYTE> buf(16u << 20);
        for (ULONGLONG done = 0; done < written_;) {  // copy what is already in the .exe
            size_t n = (size_t)std::min<ULONGLONG>(buf.size(), written_ - done);
            LARGE_INTEGER pos;
            pos.QuadPart = (LONGLONG)(exeEnd_ + done);
            DWORD got = 0;
            if (!SetFilePointerEx(exe_, pos, nullptr, FILE_BEGIN) || !ReadFile(exe_, buf.data(), (DWORD)n, &got, nullptr) || got != n)
                Fail(L"Cannot read \"%s\": %s", exePath_.c_str(), ErrText(GetLastError()).c_str());
            WriteSlices(buf.data(), n);
            done += n;
        }
        LARGE_INTEGER end;
        end.QuadPart = (LONGLONG)exeEnd_;
        if (!SetFilePointerEx(exe_, end, nullptr, FILE_BEGIN) || !SetEndOfFile(exe_))
            Fail(L"Cannot truncate \"%s\": %s", exePath_.c_str(), ErrText(GetLastError()).c_str());
    }

    void WriteSlices(const BYTE* p, size_t n) {
        while (n) {
            if (slice_ == INVALID_HANDLE_VALUE || sliceFill_ == sliceSize_) OpenNextSlice();
            size_t take = (size_t)std::min<ULONGLONG>(n, sliceSize_ - sliceFill_);
            WriteAll(slice_, p, take, files_.back() + L".tmp");
            sliceFill_ += take;
            p += take;
            n -= take;
        }
    }

    void OpenNextSlice() {
        CloseSlice();
        files_.push_back(prefix_ + L"-" + std::to_wstring(files_.size() + 1) + L".bin");
        std::wstring tmp = files_.back() + L".tmp";
        slice_ = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (slice_ == INVALID_HANDLE_VALUE) Fail(L"Cannot create \"%s\": %s", tmp.c_str(), ErrText(GetLastError()).c_str());
        sliceFill_ = 0;
    }

    void CloseSlice() {
        if (slice_ != INVALID_HANDLE_VALUE) CloseHandle(slice_);
        slice_ = INVALID_HANDLE_VALUE;
    }

    HANDLE exe_;
    std::wstring exePath_;
    ULONGLONG exeEnd_;
    std::wstring prefix_;
    ULONGLONG sliceSize_;
    bool external_ = false, committed_ = false;
    ULONGLONG written_ = 0, sliceFill_ = 0;
    HANDLE slice_ = INVALID_HANDLE_VALUE;
    std::vector<std::wstring> files_;
};

// Compression=lzma2 settings (Lzma2Level, Lzma2Dictionary).
struct Lzma2Options {
    int level = 9;
    UInt32 dictMB = 128;  // dictionary in MB: setup needs this much memory (less for a smaller payload)
};

// Incremental SHA-256 (Windows 10 and later: no algorithm handle to open).
class Sha256Stream {
public:
    Sha256Stream() {
        if (!BCRYPT_SUCCESS(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h_, nullptr, 0, nullptr, 0, 0))) h_ = nullptr;
    }
    ~Sha256Stream() { if (h_) BCryptDestroyHash(h_); }
    Sha256Stream(const Sha256Stream&) = delete;
    Sha256Stream& operator=(const Sha256Stream&) = delete;
    void Add(const void* p, size_t n) {
        while (n) {
            ULONG take = (ULONG)std::min<size_t>(n, 1u << 30);
            if (!h_ || !BCRYPT_SUCCESS(BCryptHashData(h_, (PUCHAR)p, take, 0))) Fail(L"Cannot compute a SHA-256 hash.");
            p = (const BYTE*)p + take;
            n -= take;
        }
    }
    std::vector<BYTE> Finish() {
        std::vector<BYTE> d(32);
        if (!h_ || !BCRYPT_SUCCESS(BCryptFinishHash(h_, d.data(), 32, 0))) Fail(L"Cannot compute a SHA-256 hash.");
        return d;
    }

private:
    BCRYPT_HASH_HANDLE h_ = nullptr;
};

class PayloadWriter {
public:
    PayloadWriter(DataSink& sink, HANDLE exe, const std::wstring& path, DWORD alg, ULONGLONG total, const BuildCallbacks& cb,
                  const Lzma2Options& lopt = Lzma2Options())
        : sink_(sink), out_(exe), path_(path), alg_(alg), total_(total), cb_(cb) {
        unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        maxPending_ = std::min<size_t>(hw, 4);
        if (alg_ == kAlgLzma2) {
            try {
                StartLzma2(lopt);
            } catch (...) {  // the destructor does not run for a constructor that throws
                if (enc_) Lzma2Enc_Destroy(enc_);
                if (decReady_) Lzma2Dec_Free(&dec_, &kLzAlloc);
                throw;
            }
        }
        else buf_.reserve(kChunkSize);
    }

    void Write(const void* data, size_t n) {
        if (alg_ == kAlgLzma2) { WriteLzma2(data, n); return; }
        const BYTE* p = (const BYTE*)data;
        while (n) {
            size_t take = std::min<size_t>(n, kChunkSize - buf_.size());
            buf_.insert(buf_.end(), p, p + take);
            p += take;
            n -= take;
            fed_ += take;
            if (buf_.size() == kChunkSize) Submit();
        }
    }

    void Zeros(size_t n) {
        static const BYTE zero[512] = {};
        while (n) { size_t t = std::min<size_t>(n, sizeof(zero)); Write(zero, t); n -= t; }
    }

    ULONGLONG Fed() const { return fed_; }

    // Writes the chunk table and footer; returns their SHA-256 (see kBindMarker).
    std::vector<BYTE> Finish() {
        if (alg_ == kAlgLzma2) FinishLzma2();
        if (!buf_.empty()) Submit();
        while (!pending_.empty()) WriteFront();
        sink_.Finish();
        // Chunk table and footer always go at the end of the .exe.
        LARGE_INTEGER zero = {}, end;
        SetFilePointerEx(out_, zero, &end, FILE_END);
        ULONGLONG tableOffset = (ULONGLONG)end.QuadPart;
        WriteAll(out_, infos_.data(), infos_.size() * sizeof(ChunkInfo), path_);
        ULONGLONG tableEnd = tableOffset + infos_.size() * sizeof(ChunkInfo);
        static const BYTE pad[8] = {};
        WriteAll(out_, pad, (size_t)((8 - tableEnd % 8) % 8), path_);
        PayloadFooter f = {};
        memcpy(f.magic, kFooterMagic, sizeof(f.magic));
        f.algorithm = alg_;
        f.chunkCount = (uint32_t)infos_.size();
        f.rawSize = rawDone_;
        f.dataOffset = sink_.External() ? 0 : sink_.ExeEnd();
        f.tableOffset = tableOffset;
        f.sliceCount = (uint32_t)sink_.Files().size();
        f.sliceSize = sink_.External() ? sink_.SliceSize() : 0;
        WriteAll(out_, &f, sizeof(f), path_);
        std::vector<BYTE> bound(infos_.size() * sizeof(ChunkInfo) + sizeof(f));
        if (!infos_.empty()) memcpy(bound.data(), infos_.data(), infos_.size() * sizeof(ChunkInfo));
        memcpy(bound.data() + infos_.size() * sizeof(ChunkInfo), &f, sizeof(f));
        std::vector<BYTE> digest(32);
        if (!Sha256(bound.data(), bound.size(), digest.data())) Fail(L"Cannot compute the payload hash.");
        return digest;
    }

    ~PayloadWriter() {
        for (auto& f : pending_) if (f.valid()) f.wait();  // never leave compressor threads running
        StopEncoder();
        if (enc_) Lzma2Enc_Destroy(enc_);
        if (decReady_) Lzma2Dec_Free(&dec_, &kLzAlloc);
    }

private:
    // ---- LZMA2: one stream, written as verification blocks (see kAlgLzma2) ----
    // The LZMA SDK encoder pulls its input, so it runs on its own thread: Write
    // queues the tar data, and the encoder's output is cut into blocks there.
    struct LzIn { ISeqInStream vt; PayloadWriter* self; };
    struct LzOut { ISeqOutStream vt; PayloadWriter* self; };
    static void* LzAlloc(ISzAllocPtr, size_t n) { return malloc(n); }
    static void LzFree(ISzAllocPtr, void* p) { free(p); }
    static constexpr ISzAlloc kLzAlloc = {LzAlloc, LzFree};
    static constexpr size_t kQueueBuf = 4u << 20, kQueueMax = 64u << 20;

    void StartLzma2(const Lzma2Options& o) {
        enc_ = Lzma2Enc_Create(&kLzAlloc, &kLzAlloc);
        if (!enc_) Fail(L"Not enough memory for LZMA2 compression.");
        CLzma2EncProps props;
        Lzma2EncProps_Init(&props);
        props.lzmaProps.level = o.level;
        props.lzmaProps.dictSize = o.dictMB << 20;
        props.lzmaProps.reduceSize = total_;  // a smaller dictionary for a smaller payload (less memory in setup)
        props.lzmaProps.numThreads = 2;       // the match finder runs on a second thread
        props.blockSize = LZMA2_ENC_PROPS_BLOCK_SIZE_SOLID;  // one stream: blocks would lose matches across them
        props.numBlockThreads_Max = 1;
        props.numTotalThreads = 2;
        Lzma2EncProps_Normalize(&props);
        if (Lzma2Enc_SetProps(enc_, &props) != SZ_OK) Fail(L"Invalid LZMA2 settings (Lzma2Level, Lzma2Dictionary).");
        Lzma2Enc_SetDataSize(enc_, total_);
        BYTE prop = Lzma2Enc_WriteProperties(enc_);
        Lzma2Dec_CONSTRUCT(&dec_);
        if (Lzma2Dec_Allocate(&dec_, prop, &kLzAlloc) != SZ_OK) Fail(L"Not enough memory for LZMA2 compression.");
        decReady_ = true;
        Lzma2Dec_Init(&dec_);
        check_.resize(1u << 20);
        block_.reserve(kChunkSize);
        block_.push_back(prop);  // the stream starts with its property byte
        skip_ = 1;
        dictUsed_ = prop >= 40 ? 0xFFFFFFFFu : (UInt32)(2 | (prop & 1)) << (prop / 2 + 11);  // as the decoder sees it
        inBuf_.reserve(kQueueBuf);
        encoder_ = std::thread([this] { RunEncoder(); });
    }

    void RunEncoder() {
        LzIn in = {{&LzRead}, this};
        LzOut out = {{&LzWrite}, this};
        SRes r = Lzma2Enc_Encode2(enc_, &out.vt, nullptr, nullptr, &in.vt, nullptr, 0, nullptr);
        std::lock_guard<std::mutex> lock(m_);
        encResult_ = r;
        encDone_ = true;
        cv_.notify_all();
    }

    static SRes LzRead(ISeqInStreamPtr p, void* buf, size_t* size) {
        PayloadWriter* w = ((const LzIn*)p)->self;
        std::unique_lock<std::mutex> lock(w->m_);
        while (w->queue_.empty() && !w->eof_ && !w->abort_) w->cv_.wait(lock);
        if (w->abort_) { *size = 0; return SZ_ERROR_READ; }
        if (w->queue_.empty()) { *size = 0; return SZ_OK; }  // end of the input
        std::vector<BYTE>& front = w->queue_.front();
        size_t n = std::min(*size, front.size() - w->frontPos_);
        memcpy(buf, front.data() + w->frontPos_, n);
        w->frontPos_ += n;
        if (w->frontPos_ == front.size()) {
            w->queued_ -= front.size();
            w->queue_.pop_front();
            w->frontPos_ = 0;
            w->cv_.notify_all();
        }
        *size = n;
        return SZ_OK;
    }

    static size_t LzWrite(ISeqOutStreamPtr p, const void* data, size_t n) {
        PayloadWriter* w = ((const LzOut*)p)->self;
        {
            std::lock_guard<std::mutex> lock(w->m_);
            if (w->abort_) return 0;  // cancelled: stop now rather than finish the queued input
        }
        try {
            w->AppendCompressed((const BYTE*)data, n);
            return n;
        } catch (...) {
            std::lock_guard<std::mutex> lock(w->m_);
            if (!w->encError_) w->encError_ = std::current_exception();
            w->abort_ = true;
            w->cv_.notify_all();
            return 0;  // the encoder stops with SZ_ERROR_WRITE
        }
    }

    void WriteLzma2(const void* data, size_t n) {
        rawHash_.Add(data, n);
        fed_ += n;
        rawDone_ += n;
        const BYTE* p = (const BYTE*)data;
        while (n) {
            size_t take = std::min(n, kQueueBuf - inBuf_.size());
            inBuf_.insert(inBuf_.end(), p, p + take);
            p += take;
            n -= take;
            if (inBuf_.size() == kQueueBuf) QueueInput();
        }
        if (rawDone_ - lastReport_ >= (8u << 20)) {
            lastReport_ = rawDone_;
            if (cb_.progress) cb_.progress(std::min(rawDone_, total_), total_);
            if (cb_.cancel && *cb_.cancel) throw BuildError{L"Build cancelled."};
        }
    }

    void QueueInput() {
        std::unique_lock<std::mutex> lock(m_);
        while (queued_ >= kQueueMax && !encDone_ && !abort_) cv_.wait(lock);
        if (encError_) std::rethrow_exception(encError_);
        if (encDone_ && encResult_ == SZ_ERROR_MEM)
            Fail(L"Not enough memory for LZMA2 compression with a %u MB dictionary (it needs about 11 times that). Set a smaller Lzma2Dictionary.",
                 (unsigned)(dictUsed_ >> 20));
        if (encDone_ || abort_) Fail(L"LZMA2 compression failed (error %d).", (int)encResult_);
        queued_ += inBuf_.size();
        queue_.push_back(std::move(inBuf_));
        inBuf_ = std::vector<BYTE>();
        inBuf_.reserve(kQueueBuf);
        cv_.notify_all();
    }

    // Called on the encoder thread only (and after it has finished).
    void AppendCompressed(const BYTE* p, size_t n) {
        while (n) {
            size_t take = std::min(n, (size_t)kChunkSize - block_.size());
            block_.insert(block_.end(), p, p + take);
            p += take;
            n -= take;
            if (block_.size() == kChunkSize) EmitBlock();
        }
    }

    // A verification block: written to the payload, listed in the table, and
    // decoded again, so the build fails if the stream does not reproduce the input.
    void EmitBlock() {
        if (block_.empty()) return;
        ChunkInfo info = {};
        info.compSize = (uint32_t)block_.size();
        if (!Sha256(block_.data(), block_.size(), info.sha256)) Fail(L"Cannot compute a block hash.");
        sink_.Write(block_.data(), block_.size());
        infos_.push_back(info);
        const BYTE* in = block_.data() + skip_;
        size_t left = block_.size() - skip_;
        skip_ = 0;
        while (left) {
            if (decFinished_) Fail(L"LZMA2 verification failed: data after the end of the stream");
            SizeT outLen = check_.size(), inLen = left;
            ELzmaStatus status;
            if (Lzma2Dec_DecodeToBuf(&dec_, check_.data(), &outLen, in, &inLen, LZMA_FINISH_ANY, &status) != SZ_OK)
                Fail(L"LZMA2 verification failed: the stream cannot be decoded");
            in += inLen;
            left -= inLen;
            decFinished_ = status == LZMA_STATUS_FINISHED_WITH_MARK;
            checkHash_.Add(check_.data(), outLen);
            checked_ += outLen;
            if (!inLen && !outLen && !decFinished_) Fail(L"LZMA2 verification failed: the decoder is stuck");
        }
        block_.clear();
    }

    void FinishLzma2() {
        if (!inBuf_.empty()) QueueInput();
        {
            std::lock_guard<std::mutex> lock(m_);
            eof_ = true;
            cv_.notify_all();
        }
        // Up to kQueueMax of input may still be compressing: stay cancellable.
        {
            std::unique_lock<std::mutex> lock(m_);
            while (!encDone_) {
                cv_.wait_for(lock, std::chrono::milliseconds(200));
                if (!encDone_ && cb_.cancel && *cb_.cancel) {
                    lock.unlock();
                    StopEncoder();
                    throw BuildError{L"Build cancelled."};
                }
            }
        }
        encoder_.join();
        if (encError_) std::rethrow_exception(encError_);
        if (encResult_ == SZ_ERROR_MEM)
            Fail(L"Not enough memory for LZMA2 compression with a %u MB dictionary (it needs about 11 times that). Set a smaller Lzma2Dictionary.",
                 (unsigned)(dictUsed_ >> 20));
        if (encResult_ != SZ_OK) Fail(L"LZMA2 compression failed (error %d).", (int)encResult_);
        EmitBlock();
        while (!decFinished_) {  // the decoder may still hold output
            SizeT outLen = check_.size(), inLen = 0;
            ELzmaStatus status;
            if (Lzma2Dec_DecodeToBuf(&dec_, check_.data(), &outLen, nullptr, &inLen, LZMA_FINISH_ANY, &status) != SZ_OK || !outLen)
                Fail(L"LZMA2 verification failed: the stream is incomplete");
            decFinished_ = status == LZMA_STATUS_FINISHED_WITH_MARK;
            checkHash_.Add(check_.data(), outLen);
            checked_ += outLen;
        }
        if (checked_ != rawDone_ || rawHash_.Finish() != checkHash_.Finish())
            Fail(L"LZMA2 verification failed: the compressed data does not reproduce the input");
        if (cb_.progress) cb_.progress(std::min(rawDone_, total_), total_);
    }

    void StopEncoder() {
        if (!encoder_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(m_);
            abort_ = true;
            cv_.notify_all();
        }
        encoder_.join();
    }

    CLzma2EncHandle enc_ = nullptr;
    CLzma2Dec dec_ = {};
    bool decReady_ = false, decFinished_ = false;
    std::thread encoder_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::vector<BYTE>> queue_;
    size_t queued_ = 0, frontPos_ = 0, skip_ = 0;
    bool eof_ = false, abort_ = false, encDone_ = false;
    SRes encResult_ = SZ_OK;
    std::exception_ptr encError_;
    std::vector<BYTE> inBuf_, check_, block_;
    Sha256Stream rawHash_, checkHash_;
    ULONGLONG checked_ = 0, lastReport_ = 0;
    UInt32 dictUsed_ = 0;

public:
    UInt32 DictionaryUsed() const { return dictUsed_; }

private:

    void Submit() {
        if (cb_.cancel && *cb_.cancel) throw BuildError{L"Build cancelled."};
        pending_.push_back(std::async(std::launch::async, CompressChunk, std::move(buf_), alg_));
        buf_ = std::vector<BYTE>();
        buf_.reserve(kChunkSize);
        while (pending_.size() >= maxPending_) WriteFront();
    }

    void WriteFront() {
        Compressed c = pending_.front().get();
        pending_.pop_front();
        sink_.Write(c.data.data(), c.data.size());
        infos_.push_back(c.info);
        rawDone_ += c.info.rawSize;
        if (cb_.progress) cb_.progress(std::min(rawDone_, total_), total_);
        if (cb_.cancel && *cb_.cancel) throw BuildError{L"Build cancelled."};
    }

    DataSink& sink_;
    HANDLE out_;
    std::wstring path_;
    DWORD alg_;
    ULONGLONG total_;
    const BuildCallbacks& cb_;
    ULONGLONG rawDone_ = 0, fed_ = 0;
    size_t maxPending_;
    std::vector<BYTE> buf_;
    std::deque<std::future<Compressed>> pending_;
    std::vector<ChunkInfo> infos_;
};

// Writes the payload hash into the stub's binding block (see kBindMarker). The
// block is searched for in the PE sections of the installer itself, never in
// .rsrc, which holds the uninstaller (another copy of the stub).
static void PatchPayloadBinding(HANDLE h, const std::wstring& path, const std::vector<BYTE>& digest) {
    auto readAt = [&](ULONGLONG off, void* p, DWORD n) {
        LARGE_INTEGER pos;
        pos.QuadPart = (LONGLONG)off;
        DWORD got = 0;
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) || !ReadFile(h, p, n, &got, nullptr) || got != n)
            Fail(L"Cannot read \"%s\": %s", path.c_str(), ErrText(GetLastError()).c_str());
    };
    IMAGE_DOS_HEADER dos;
    readAt(0, &dos, sizeof(dos));
    IMAGE_NT_HEADERS64 nt;
    readAt((ULONGLONG)dos.e_lfanew, &nt, sizeof(nt));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || nt.Signature != IMAGE_NT_SIGNATURE) Fail(L"\"%s\" is not a valid program.", path.c_str());
    std::vector<IMAGE_SECTION_HEADER> sections(nt.FileHeader.NumberOfSections);
    ULONGLONG secOff = (ULONGLONG)dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    if (!sections.empty()) readAt(secOff, sections.data(), (DWORD)(sections.size() * sizeof(IMAGE_SECTION_HEADER)));
    static const BYTE zeros[32] = {};
    std::vector<ULONGLONG> hits;
    for (auto& s : sections) {
        if (!memcmp(s.Name, ".rsrc", 6) || !s.SizeOfRawData) continue;
        std::vector<BYTE> raw(s.SizeOfRawData);
        readAt(s.PointerToRawData, raw.data(), s.SizeOfRawData);
        for (size_t i = 0; i + 48 <= raw.size(); ++i)
            if (!memcmp(&raw[i], kBindMarker, 16) && !memcmp(&raw[i + 16], zeros, 32)) hits.push_back(s.PointerToRawData + i + 16);
    }
    if (hits.size() != 1) Fail(L"The installer runtime has no payload binding block (found %d).", (int)hits.size());
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)hits[0];
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) Fail(L"Cannot write \"%s\"", path.c_str());
    WriteAll(h, digest.data(), digest.size(), path);
}

// ===========================================================================
// Tar writer (streams into the payload writer)
// ===========================================================================
static void Octal(char* p, size_t n, ULONGLONG v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%0*llo", (int)(n - 1), v);
    memcpy(p, tmp, n - 1);
    p[n - 1] = 0;
}

static void TarHeader(PayloadWriter& w, const std::string& name, ULONGLONG size, ULONGLONG mtime, char type,
                      const std::string& linkName = "") {
    char h[512] = {};
    memcpy(h, name.data(), std::min<size_t>(name.size(), 100));
    memcpy(h + 157, linkName.data(), std::min<size_t>(linkName.size(), 100));
    Octal(h + 100, 8, 0644);
    Octal(h + 108, 8, 0);
    Octal(h + 116, 8, 0);
    Octal(h + 124, 12, size < 077777777777ull ? size : 0);
    Octal(h + 136, 12, mtime);
    memset(h + 148, ' ', 8);
    h[156] = type;
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) sum += (unsigned char)h[i];
    snprintf(h + 148, 8, "%06o", sum);
    h[155] = ' ';
    w.Write(h, 512);
}

static void TarPad(PayloadWriter& w) { w.Zeros((size_t)((512 - w.Fed() % 512) % 512)); }

static std::string PaxRecord(const std::string& key, const std::string& value) {
    std::string body = " " + key + "=" + value + "\n";
    size_t len = body.size() + 1;
    while (std::to_string(len).size() + body.size() != len) ++len;
    return std::to_string(len) + body;
}

static std::string TarPath(const std::wstring& dest) {
    std::wstring d = dest;
    std::replace(d.begin(), d.end(), L'\\', L'/');
    return WideToUtf8(d);
}

static bool IsAscii(const std::string& s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return (unsigned char)c < 0x80; });
}

// How a file is stored in the payload. A file whose content is identical to an
// earlier one is stored as a tar hard-link entry ('1') naming that earlier file
// (its "target"), so the content is packed once. The installer then creates a
// hard link to the target, or copies it when `copy` is set (SB.copy) or a link
// is not possible. Targets carry SB.target so the installer keeps their content
// even when it does not install them (deselected component, false Check).
struct PackInfo {
    const FileItem* linkTo = nullptr;
    bool copy = false;
    bool target = false;
};

static const ISzAlloc kToolAlloc = {ToolAlloc, ToolFree};

// The part of a program to put through the x86 filter (see lzmatools.h): its
// largest code section, if a sample of it compresses better that way (.NET
// code, say, does not). `code` receives the filtered bytes.
static bool FilterCode(HANDLE h, ULONGLONG fileSize, ULONGLONG& offset, std::vector<BYTE>& code) {
    constexpr DWORD kMaxCode = 512u << 20;
    constexpr size_t kSample = 1u << 20;
    auto readAt = [&](ULONGLONG off, void* p, DWORD n) {
        LARGE_INTEGER pos;
        pos.QuadPart = (LONGLONG)off;
        DWORD got = 0;
        return SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) && ReadFile(h, p, n, &got, nullptr) && got == n;
    };
    IMAGE_DOS_HEADER dos;
    struct { DWORD signature; IMAGE_FILE_HEADER file; } nt;
    if (fileSize < 4096 || !readAt(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
        !readAt((ULONGLONG)dos.e_lfanew, &nt, sizeof(nt)) || nt.signature != IMAGE_NT_SIGNATURE ||
        (nt.file.Machine != IMAGE_FILE_MACHINE_AMD64 && nt.file.Machine != IMAGE_FILE_MACHINE_I386))
        return false;
    IMAGE_SECTION_HEADER best = {};
    for (unsigned i = 0; i < nt.file.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER s;
        if (!readAt((ULONGLONG)dos.e_lfanew + sizeof(nt) + nt.file.SizeOfOptionalHeader + i * sizeof(s), &s, sizeof(s))) return false;
        if ((s.Characteristics & IMAGE_SCN_MEM_EXECUTE) && s.SizeOfRawData > best.SizeOfRawData &&
            (ULONGLONG)s.PointerToRawData + s.SizeOfRawData <= fileSize)
            best = s;
    }
    if (best.SizeOfRawData < 4096 || best.SizeOfRawData > kMaxCode) return false;
    std::vector<BYTE> raw(best.SizeOfRawData);
    if (!readAt(best.PointerToRawData, raw.data(), best.SizeOfRawData)) return false;
    code = raw;
    UInt32 state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
    z7_BranchConvSt_X86_Enc(code.data(), code.size(), 0, &state);

    auto packedSize = [&](const std::vector<BYTE>& d) {
        size_t n = std::min(d.size(), kSample), at = (d.size() - n) / 2;
        CLzmaEncProps props;
        LzmaEncProps_Init(&props);
        props.level = 3;
        props.dictSize = (UInt32)kSample;
        props.numThreads = 1;
        std::vector<BYTE> out(n + n / 2 + 4096);
        Byte enc[LZMA_PROPS_SIZE];
        SizeT outLen = out.size(), encLen = sizeof(enc);
        SRes r = LzmaEncode(out.data(), &outLen, d.data() + at, n, &props, enc, &encLen, 0, nullptr, &kToolAlloc, &kToolAlloc);
        return r == SZ_OK ? (size_t)outLen : n;
    };
    if (packedSize(code) >= packedSize(raw) / 200 * 199) return false;

    // Decode it as setup will, in pieces, before trusting it.
    X86Decoder dec;
    size_t pos = 0, piece = 1;
    bool same = true;
    for (size_t at = 0; same && at < code.size(); piece = piece * 3 % 1000003 + 1) {
        size_t take = std::min(piece, code.size() - at);
        at += take;
        same = dec.Feed(code.data() + at - take, take, at == code.size(), [&](const BYTE* d, size_t k) {
            bool eq = pos + k <= raw.size() && !memcmp(raw.data() + pos, d, k);
            pos += k;
            return eq;
        });
    }
    if (!same || pos != raw.size()) Fail(L"The x86 filter does not reproduce its input");
    offset = best.PointerToRawData;
    return true;
}

// Returns true if the x86 filter was used (only with LZMA2: LZMS has its own).
static bool TarAddFile(PayloadWriter& w, const FileItem& f, const PackInfo& pk, bool filter, const BuildCallbacks& cb) {
    Handle in(pk.linkTo ? INVALID_HANDLE_VALUE
                        : CreateFileW(f.src.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!pk.linkTo && !in.ok()) Fail(L"Cannot read \"%s\": %s", f.src.c_str(), ErrText(GetLastError()).c_str());
    ULONGLONG codeAt = 0;
    std::vector<BYTE> code;
    bool filtered = filter && !pk.linkTo && FilterCode(in.h, f.size, codeAt, code);
    std::string name = TarPath(f.dest);
    std::string link = pk.linkTo ? TarPath(pk.linkTo->dest) : std::string();
    ULONGLONG size = pk.linkTo ? 0 : f.size;
    ULONGLONG ft = ((ULONGLONG)f.mtime.dwHighDateTime << 32) | f.mtime.dwLowDateTime;
    ULONGLONG mtime = ft > 116444736000000000ull ? (ft - 116444736000000000ull) / 10000000ull : 0;
    bool ascii = IsAscii(name), linkAscii = IsAscii(link);
    bool bigSize = size >= 077777777777ull;
    std::string pax;
    if (name.size() > 100 || !ascii) pax += PaxRecord("path", name);
    if (link.size() > 100 || !linkAscii) pax += PaxRecord("linkpath", link);
    if (bigSize) pax += PaxRecord("size", std::to_string(size));
    if (pk.target) pax += PaxRecord("SB.target", "1");
    if (pk.linkTo && pk.copy) pax += PaxRecord("SB.copy", "1");
    if (filtered) pax += PaxRecord("SB.x86", std::to_string(codeAt) + " " + std::to_string(code.size()));
    if (!pax.empty()) {
        TarHeader(w, "PaxHeader", pax.size(), mtime, 'x');
        w.Write(pax.data(), pax.size());
        TarPad(w);
    }
    if (pk.linkTo) {
        TarHeader(w, ascii && name.size() <= 100 ? name : std::string("file"), 0, mtime, '1',
                  linkAscii && link.size() <= 100 ? link : std::string("file"));
        return false;
    }
    TarHeader(w, ascii && name.size() <= 100 ? name : std::string("file"), f.size, mtime, '0');

    LARGE_INTEGER begin = {};
    if (!SetFilePointerEx(in.h, begin, nullptr, FILE_BEGIN)) Fail(L"Cannot read \"%s\": %s", f.src.c_str(), ErrText(GetLastError()).c_str());
    std::vector<BYTE> buf(4u << 20);
    ULONGLONG left = f.size, at = 0;
    while (left) {
        if (cb.cancel && *cb.cancel) throw BuildError{L"Build cancelled."};
        DWORD want = (DWORD)std::min<ULONGLONG>(left, buf.size()), got = 0;
        if (!ReadFile(in.h, buf.data(), want, &got, nullptr))
            Fail(L"Cannot read \"%s\": %s", f.src.c_str(), ErrText(GetLastError()).c_str());
        if (!got) Fail(L"\"%s\" changed size while it was being packed", f.src.c_str());
        if (filtered) {  // the code section goes in filtered
            ULONGLONG a = std::max<ULONGLONG>(at, codeAt), b = std::min<ULONGLONG>(at + got, codeAt + code.size());
            if (a < b) memcpy(buf.data() + (a - at), code.data() + (a - codeAt), (size_t)(b - a));
        }
        w.Write(buf.data(), got);
        left -= got;
        at += got;
    }
    TarPad(w);
    return filtered;
}

static std::string Sha256File(const std::wstring& path, const BuildCallbacks& cb) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) Fail(L"Cannot compute file hashes.");
    BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    Handle in(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!in.ok()) {
        BCryptDestroyHash(hash);
        BCryptCloseAlgorithmProvider(alg, 0);
        Fail(L"Cannot read \"%s\": %s", path.c_str(), ErrText(GetLastError()).c_str());
    }
    std::vector<BYTE> buf(4u << 20);
    DWORD got = 0;
    while (ReadFile(in.h, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) {
        if (cb.cancel && *cb.cancel) break;
        BCryptHashData(hash, buf.data(), got, 0);
    }
    std::string digest(32, '\0');
    BCryptFinishHash(hash, (PUCHAR)digest.data(), 32, 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (cb.cancel && *cb.cancel) throw BuildError{L"Build cancelled."};
    return digest;
}

static std::wstring DestRoot(const std::wstring& dest) {
    if (dest.empty() || dest[0] != L'{') return L"{app}";
    size_t close = dest.find(L'}');
    return Lower(dest.substr(0, close == std::wstring::npos ? dest.size() : close + 1));
}

// Files that programs commonly write to are copied, never hard-linked: writing
// to one hard link changes every other one.
static bool MayHardLink(const FileItem& f) {
    static const wchar_t* const kWritable[] = {L".ini", L".cfg", L".conf", L".config", L".json", L".xml", L".txt", L".log",
                                               L".sav", L".save", L".dat", L".db", L".sqlite", L".settings", L".bak", L".tmp"};
    if (f.size < (64u << 10) || HasFlag(f.flags, L"onlyifdoesntexist") || HasFlag(f.flags, L"uninsneveruninstall")) return false;
    if (DestRoot(f.dest) == L"{tmp}") return false;
    size_t dot = f.dest.find_last_of(L".\\");
    std::wstring ext = dot != std::wstring::npos && f.dest[dot] == L'.' ? Lower(f.dest.substr(dot)) : L"";
    for (auto* x : kWritable)
        if (ext == x) return false;
    return true;
}

// Finds files with identical content: each later copy links to the first one.
static std::vector<PackInfo> FindDuplicates(const std::vector<FileItem>& files, bool hardLinks, const BuildCallbacks& cb,
                                            size_t& dupCount, ULONGLONG& dupBytes) {
    std::vector<PackInfo> info(files.size());
    dupCount = 0;
    dupBytes = 0;
    std::map<ULONGLONG, std::vector<size_t>> bySize;
    for (size_t i = 0; i < files.size(); ++i)
        if (files[i].size) bySize[files[i].size].push_back(i);
    for (auto& [size, idx] : bySize) {
        if (idx.size() < 2) continue;
        std::map<std::string, size_t> first;
        for (size_t i : idx) {
            auto [it, isNew] = first.emplace(Sha256File(files[i].src, cb), i);
            if (isNew) continue;
            const FileItem& t = files[it->second];
            info[i].linkTo = &t;
            info[i].copy = !hardLinks || !MayHardLink(t) || !MayHardLink(files[i]) || DestRoot(t.dest) != DestRoot(files[i].dest);
            info[it->second].target = true;
            ++dupCount;
            dupBytes += size;
        }
    }
    return info;
}

// ===========================================================================
// Icons
// ===========================================================================
#pragma pack(push, 2)
struct IconDirHeader { WORD reserved, type, count; };
struct IconDirEntry { BYTE w, h, colors, reserved; WORD planes, bpp; DWORD bytes, offset; };
struct GrpIconDirEntry { BYTE w, h, colors, reserved; WORD planes, bpp; DWORD bytes; WORD id; };
#pragma pack(pop)

struct IconSet {
    std::vector<std::vector<BYTE>> images;
    std::vector<GrpIconDirEntry> entries;
    std::vector<BYTE> Group() const {
        IconDirHeader h = {0, 1, (WORD)entries.size()};
        std::vector<BYTE> g((BYTE*)&h, (BYTE*)&h + sizeof(h));
        for (size_t i = 0; i < entries.size(); ++i) {
            GrpIconDirEntry e = entries[i];
            e.id = (WORD)(i + 1);
            g.insert(g.end(), (BYTE*)&e, (BYTE*)&e + sizeof(e));
        }
        return g;
    }
};

static bool LoadIcoFile(const std::wstring& path, IconSet& set) {
    std::vector<BYTE> d;
    if (!ReadAll(path, d) || d.size() < sizeof(IconDirHeader)) return false;
    auto* h = (const IconDirHeader*)d.data();
    if (h->reserved != 0 || h->type != 1 || !h->count) return false;
    if (sizeof(IconDirHeader) + h->count * sizeof(IconDirEntry) > d.size()) return false;
    auto* e = (const IconDirEntry*)(d.data() + sizeof(IconDirHeader));
    for (WORD i = 0; i < h->count; ++i) {
        if ((ULONGLONG)e[i].offset + e[i].bytes > d.size()) return false;
        set.images.emplace_back(d.begin() + e[i].offset, d.begin() + e[i].offset + e[i].bytes);
        set.entries.push_back({e[i].w, e[i].h, e[i].colors, 0, e[i].planes, e[i].bpp, e[i].bytes, 0});
    }
    return true;
}

static BOOL CALLBACK CollectNames(HMODULE, LPCWSTR, LPWSTR name, LONG_PTR param) {
    auto* v = (std::vector<std::wstring>*)param;
    v->push_back(IS_INTRESOURCE(name) ? L"#" + std::to_wstring((ULONG_PTR)name) : std::wstring(name));
    return TRUE;
}

static LPCWSTR ResName(const std::wstring& n) {
    return n[0] == L'#' ? MAKEINTRESOURCEW(_wtoi(n.c_str() + 1)) : n.c_str();
}

// Copies the Windows "software installer" stock icon as the default setup icon.
static bool LoadStockSetupIcon(IconSet& set) {
    SHSTOCKICONINFO sii = {sizeof(sii)};
    if (FAILED(SHGetStockIconInfo(SIID_SOFTWARE, SHGSI_ICONLOCATION, &sii))) return false;
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    std::wstring file = sii.szPath;
    std::wstring leaf = file.substr(file.find_last_of(L'\\') + 1);
    for (const std::wstring& candidate : {file, std::wstring(win) + L"\\SystemResources\\" + leaf + L".mun"}) {
        HMODULE m = LoadLibraryExW(candidate.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        if (!m) continue;
        std::wstring group;
        if (sii.iIcon < 0) {
            group = L"#" + std::to_wstring(-sii.iIcon);
        } else {
            std::vector<std::wstring> names;
            EnumResourceNamesW(m, RT_GROUP_ICON, CollectNames, (LONG_PTR)&names);
            if ((size_t)sii.iIcon < names.size()) group = names[sii.iIcon];
        }
        HRSRC r = group.empty() ? nullptr : FindResourceW(m, ResName(group), RT_GROUP_ICON);
        if (r) {
            auto* h = (const IconDirHeader*)LockResource(LoadResource(m, r));
            auto* e = (const GrpIconDirEntry*)(h + 1);
            for (WORD i = 0; i < h->count; ++i) {
                HRSRC ir = FindResourceW(m, MAKEINTRESOURCEW(e[i].id), RT_ICON);
                if (!ir) continue;
                auto* p = (const BYTE*)LockResource(LoadResource(m, ir));
                set.images.emplace_back(p, p + SizeofResource(m, ir));
                set.entries.push_back(e[i]);
            }
        }
        FreeLibrary(m);
        if (!set.images.empty()) return true;
    }
    return false;
}

// ===========================================================================
// Version info and manifest
// ===========================================================================
class VersionWriter {
public:
    std::vector<BYTE> b;
    void Align() { while (b.size() % 4) b.push_back(0); }
    void W16(WORD v) { b.push_back(v & 0xFF); b.push_back(v >> 8); }
    void Str(const std::wstring& s) { for (wchar_t c : s) W16(c); W16(0); }
    size_t Begin(const std::wstring& key, WORD valueLen, WORD type) {
        Align();
        size_t start = b.size();
        W16(0); W16(valueLen); W16(type);
        Str(key);
        Align();
        return start;
    }
    void End(size_t start) {
        WORD len = (WORD)(b.size() - start);
        b[start] = len & 0xFF;
        b[start + 1] = len >> 8;
    }
};

static std::vector<BYTE> BuildVersionInfo(const std::wstring& version, const std::vector<std::pair<std::wstring, std::wstring>>& strings) {
    WORD v[4] = {};
    auto parts = Split(version, L'.');
    for (size_t i = 0; i < 4 && i < parts.size(); ++i) v[i] = (WORD)_wtoi(parts[i].c_str());
    VS_FIXEDFILEINFO ffi = {};
    ffi.dwSignature = 0xFEEF04BD;
    ffi.dwStrucVersion = 0x00010000;
    ffi.dwFileVersionMS = ffi.dwProductVersionMS = ((DWORD)v[0] << 16) | v[1];
    ffi.dwFileVersionLS = ffi.dwProductVersionLS = ((DWORD)v[2] << 16) | v[3];
    ffi.dwFileFlagsMask = VS_FFI_FILEFLAGSMASK;
    ffi.dwFileOS = VOS_NT_WINDOWS32;
    ffi.dwFileType = VFT_APP;

    VersionWriter w;
    size_t root = w.Begin(L"VS_VERSION_INFO", sizeof(ffi), 0);
    w.b.insert(w.b.end(), (BYTE*)&ffi, (BYTE*)&ffi + sizeof(ffi));
    size_t sfi = w.Begin(L"StringFileInfo", 0, 1);
    size_t table = w.Begin(L"040904B0", 0, 1);
    for (auto& [k, val] : strings) {
        size_t s = w.Begin(k, (WORD)(val.size() + 1), 1);
        w.Str(val);
        w.End(s);
    }
    w.End(table);
    w.End(sfi);
    size_t vfi = w.Begin(L"VarFileInfo", 0, 1);
    size_t var = w.Begin(L"Translation", 4, 0);
    w.W16(0x0409);
    w.W16(0x04B0);
    w.End(var);
    w.End(vfi);
    w.End(root);
    return w.b;
}

static std::string BuildManifest(bool admin) {
    return std::string(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\r\n"
        "  <dependency><dependentAssembly><assemblyIdentity type=\"win32\" name=\"Microsoft.Windows.Common-Controls\" "
        "version=\"6.0.0.0\" processorArchitecture=\"*\" publicKeyToken=\"6595b64144ccf1df\" language=\"*\"/>"
        "</dependentAssembly></dependency>\r\n"
        "  <trustInfo xmlns=\"urn:schemas-microsoft-com:asm.v3\"><security><requestedPrivileges>"
        "<requestedExecutionLevel level=\"") + (admin ? "requireAdministrator" : "asInvoker") +
        "\" uiAccess=\"false\"/></requestedPrivileges></security></trustInfo>\r\n"
        "  <compatibility xmlns=\"urn:schemas-microsoft-com:compatibility.v1\"><application>"
        "<supportedOS Id=\"{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}\"/></application></compatibility>\r\n"
        "  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\"><windowsSettings>"
        "<dpiAware xmlns=\"http://schemas.microsoft.com/SMI/2005/WindowsSettings\">true/pm</dpiAware>"
        "<dpiAwareness xmlns=\"http://schemas.microsoft.com/SMI/2016/WindowsSettings\">PerMonitorV2</dpiAwareness>"
        // Paths over 260 characters work where Windows allows them (LongPathsEnabled).
        "<longPathAware xmlns=\"http://schemas.microsoft.com/SMI/2016/WindowsSettings\">true</longPathAware>"
        "</windowsSettings></application>\r\n"
        "</assembly>\r\n";
}

// ===========================================================================
// Resource update
// ===========================================================================
struct ExistingRes { LPCWSTR type; std::wstring name; WORD lang; };
struct NewRes { LPCWSTR type; std::wstring name; std::vector<BYTE> data; };

static BOOL CALLBACK CollectLangs(HMODULE, LPCWSTR type, LPCWSTR name, WORD lang, LONG_PTR param) {
    auto* v = (std::vector<ExistingRes>*)param;
    v->push_back({type, IS_INTRESOURCE(name) ? L"#" + std::to_wstring((ULONG_PTR)name) : std::wstring(name), lang});
    return TRUE;
}

static BOOL CALLBACK CollectNamesForDelete(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR param) {
    EnumResourceLanguagesW(m, type, name, CollectLangs, param);
    return TRUE;
}

static void WriteResources(const std::wstring& exe, const std::vector<NewRes>& add, const std::atomic<bool>* cancel) {
    std::vector<ExistingRes> old;  // the stub's own manifest, version info and icons
    HMODULE m = nullptr;
    if (!RetryWhileBusy(cancel, [&] { return (m = LoadLibraryExW(exe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) != nullptr; }))
        Fail(L"Cannot open \"%s\": %s", exe.c_str(), ErrText(GetLastError()).c_str());
    for (LPCWSTR t : {RT_MANIFEST, RT_VERSION, RT_ICON, RT_GROUP_ICON})
        EnumResourceNamesW(m, t, CollectNamesForDelete, (LONG_PTR)&old);
    FreeLibrary(m);

    for (int attempt = 0;; ++attempt) {
        HANDLE h = nullptr;
        if (!RetryWhileBusy(cancel, [&] { return (h = BeginUpdateResourceW(exe.c_str(), FALSE)) != nullptr; }))
            Fail(L"Cannot update \"%s\": %s", exe.c_str(), ErrText(GetLastError()).c_str());
        for (auto& r : old) UpdateResourceW(h, r.type, ResName(r.name), r.lang, nullptr, 0);
        for (auto& r : add)
            if (!UpdateResourceW(h, r.type, ResName(r.name), kResLang, (LPVOID)r.data.data(), (DWORD)r.data.size())) {
                DWORD e = GetLastError();
                EndUpdateResourceW(h, TRUE);
                Fail(L"Cannot add resource %s: %s", r.name.c_str(), ErrText(e).c_str());
            }
        if (EndUpdateResourceW(h, FALSE)) return;
        DWORD e = GetLastError();
        if (attempt >= 10) Fail(L"Cannot write \"%s\": %s", exe.c_str(), ErrText(e).c_str());
        if (cancel && *cancel) throw BuildError{L"Build cancelled."};
        Sleep(300);  // antivirus scanners briefly lock freshly written executables
    }
}

// webUi: the runtime with the WebView2 web UI (STUB); otherwise the smaller
// classic-only runtime (STUBLITE), which contains no WebView2 code.
// uninstaller: the variant without the LZMA2 decoder (UNSTUB, UNSTUBLITE), as
// an uninstaller has no payload to decompress.
static std::vector<BYTE> StubBytes(bool webUi, bool uninstaller) {
    HRSRC r = FindResourceW(nullptr, webUi ? (uninstaller ? L"UNSTUB" : L"STUB") : (uninstaller ? L"UNSTUBLITE" : L"STUBLITE"), RT_RCDATA);
    if (!r) Fail(L"The installer runtime is missing from this program");
    const BYTE* stub = (const BYTE*)LockResource(LoadResource(nullptr, r));
    return std::vector<BYTE>(stub, stub + SizeofResource(nullptr, r));
}

static void WriteStub(const std::wstring& path, bool webUi, bool uninstaller) {
    std::vector<BYTE> stub = StubBytes(webUi, uninstaller);
    Handle h(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
    if (!h.ok()) Fail(L"Cannot create \"%s\": %s", path.c_str(), ErrText(GetLastError()).c_str());
    WriteAll(h.h, stub.data(), stub.size(), path);
}

// Compresses `data` with LZMA2, with `ctx` already in the dictionary. The
// context is encoded as well, to prepare the encoder, but thrown away. The SDK
// cannot end a block at an exact byte, so the context ends in zeros and the
// stream starts somewhere in them (`used`).
static std::vector<BYTE> PackWithContext(const std::vector<BYTE>& ctx, const std::vector<BYTE>& data, size_t& used, BYTE& dictProp) {
    constexpr size_t kTail = 3000;  // more than the encoder keeps free at the end of a block (2048 + 300)
    static_assert(kTail < kUninstContextPad, "the stream must start in the padding");
    std::vector<BYTE> all(ctx), out, buf(1u << 17);
    all.insert(all.end(), data.begin(), data.end());
    auto dictSize = [](unsigned p) { return (UInt32)(2 | (p & 1)) << (p / 2 + 11); };
    dictProp = 0;
    while (dictSize(dictProp) < all.size()) ++dictProp;

    struct Enc {
        CLzmaEncHandle h;
        ~Enc() { if (h) { LzmaEnc_Finish(h); LzmaEnc_Destroy(h, &kToolAlloc, &kToolAlloc); } }
    } enc{LzmaEnc_Create(&kToolAlloc)};
    CLzmaEncProps props;
    LzmaEncProps_Init(&props);
    props.level = 9;
    props.fb = 273;
    props.dictSize = dictSize(dictProp);
    props.numThreads = 1;
    Byte propBytes[LZMA_PROPS_SIZE];
    SizeT propSize = sizeof(propBytes);
    if (!enc.h || LzmaEnc_SetProps(enc.h, &props) != SZ_OK || LzmaEnc_WriteProperties(enc.h, propBytes, &propSize) != SZ_OK ||
        LzmaEnc_MemPrepare(enc.h, all.data(), all.size(), 0, &kToolAlloc, &kToolAlloc) != SZ_OK)
        Fail(L"Cannot compress the uninstaller.");

    size_t pos = 0, packed = 0;
    auto block = [&](bool reInit, size_t maxIn) {  // returns how much input it took
        packed = buf.size();
        UInt32 n = (UInt32)std::min<size_t>(maxIn, 1u << 21);
        SRes r = LzmaEnc_CodeOneMemBlock(enc.h, reInit, buf.data(), &packed, 1u << 16, &n);
        if ((r != SZ_OK && r != SZ_ERROR_OUTPUT_EOF) || !n) Fail(L"Cannot compress the uninstaller (error %d).", (int)r);
        if (r != SZ_OK) packed = buf.size();
        pos += n;
        return (size_t)n;
    };
    while (ctx.size() - pos > kTail) block(pos == 0, ctx.size() - pos);
    used = pos;

    bool needState = true;  // the first LZMA chunk resets the state and sets the properties
    while (pos < all.size()) {
        size_t start = pos;
        LzmaEnc_SaveState(enc.h);
        size_t n = block(needState, 1u << 21);
        if (packed + 2 >= n || packed > (1u << 16)) {  // does not compress: stored chunks
            for (size_t k = 0; k < n;) {
                size_t take = std::min<size_t>(n - k, 1u << 16);
                out.insert(out.end(), {(BYTE)2, (BYTE)((take - 1) >> 8), (BYTE)(take - 1)});
                out.insert(out.end(), all.begin() + start + k, all.begin() + start + k + take);
                k += take;
            }
            LzmaEnc_RestoreState(enc.h);
            continue;
        }
        size_t u = n - 1, c = packed - 1;
        out.insert(out.end(), {(BYTE)((needState ? 0xC0 : 0x80) | (u >> 16)), (BYTE)(u >> 8), (BYTE)u, (BYTE)(c >> 8), (BYTE)c});
        if (needState) out.push_back(propBytes[0]);
        out.insert(out.end(), buf.begin(), buf.begin() + packed);
        needState = false;
    }
    out.push_back(0);  // end mark
    return out;
}

// The UNINST resource for uninstall.exe (see lzmatools.h); `exe` itself if packing does not help.
static std::vector<BYTE> PackUninstaller(const std::vector<BYTE>& exe, const std::vector<BYTE>& ctx, uint32_t flags) {
    if (ctx.size() + exe.size() > kUninstMaxSize) return exe;
    UninstHeader h = {};
    memcpy(h.magic, kUninstMagic, 4);
    h.flags = flags;
    h.rawSize = (uint32_t)exe.size();
    h.contextSize = (uint32_t)ctx.size();
    size_t used = 0;
    BYTE prop = 0;
    std::vector<BYTE> packed = PackWithContext(ctx, exe, used, prop);
    h.contextUsed = (uint32_t)used;
    h.dictProp = prop;
    if (!Sha256(exe.data(), exe.size(), h.sha256)) Fail(L"Cannot compute the uninstaller's hash.");
    std::vector<BYTE> res((BYTE*)&h, (BYTE*)&h + sizeof(h)), back;
    res.insert(res.end(), packed.begin(), packed.end());
    if (!UnpackUninstaller(res.data(), res.size(), ctx, back) || back != exe) Fail(L"The packed uninstaller does not reproduce uninstall.exe");
    return res.size() < exe.size() ? res : exe;
}

struct TempFile {
    std::wstring path;
    ~TempFile() { if (!path.empty()) DeleteFileW(path.c_str()); }
};

// ===========================================================================
// Build
// ===========================================================================
static void CheckFlags(const std::wstring& flags, const std::wstring& where, std::initializer_list<const wchar_t*> allowed) {
    for (auto& f : Words(flags)) {
        bool ok = false;
        for (auto* a : allowed) ok |= IEquals(f, a);
        if (!ok) Fail(L"%s: unknown flag \"%s\"", where.c_str(), f.c_str());
    }
}

BuildResult Build(const Project& p, const std::wstring& outputOverride, const BuildCallbacks& cb) {
    ULONGLONG startTick = GetTickCount64();
    auto log = [&](const std::wstring& s) { if (cb.log) cb.log(s); };
    auto line = [&](const wchar_t* key) { auto it = p.setupLines.find(Lower(key)); return it == p.setupLines.end() ? 0 : it->second; };
    auto at = [&](const wchar_t* key) {
        int l = line(key);
        return l ? L"Line " + std::to_wstring(l) : std::wstring(L"[Setup] ") + key;
    };
    log(L"Project: " + (p.path.empty() ? std::wstring(L"(untitled)") : p.path));

    // ---- [Setup] ----------------------------------------------------------
    Config cfg;
    std::wstring appName = p.Get(L"AppName");
    if (appName.empty()) Fail(L"[Setup] AppName is required");
    std::wstring appVersion = p.Get(L"AppVersion", L"1.0");
    std::wstring scope = InstallScope(p);
    if (scope.empty()) {
        if (!p.Get(L"InstallScope").empty())
            Fail(L"%s: InstallScope must be user, global, preferuser or preferglobal", at(L"InstallScope").c_str());
        Fail(L"%s: PrivilegesRequired must be \"lowest\" or \"admin\"", at(L"PrivilegesRequired").c_str());
    }
    bool admin = scope == L"global";  // the manifest requires elevation only for global-only setups
    cfg.values[L"Scope"] = scope;
    std::wstring minVer = p.Get(L"MinVersion");
    if (!minVer.empty()) {
        DWORD v[4];
        if (!ParseVersion(minVer, v)) Fail(L"%s: MinVersion must look like 10.0.19041", at(L"MinVersion").c_str());
        cfg.values[L"MinVersion"] = minVer;
    }
    std::wstring addPath = p.Get(L"AddToPath");
    if (!addPath.empty()) {
        for (auto& d : Split(addPath, L';'))
            if (Trim(d).empty()) Fail(L"%s: AddToPath has an empty folder (separate folders with ;)", at(L"AddToPath").c_str());
            else if (!IStartsWith(Trim(d), L"{")) Fail(L"%s: AddToPath folders must start with a constant such as {app}", at(L"AddToPath").c_str());
            else if (InstallScope(p) != L"user" && !IStartsWith(Trim(d), L"{app}") && !IStartsWith(Trim(d), L"{pf}") &&
                     !IStartsWith(Trim(d), L"{pf32}") && !IStartsWith(Trim(d), L"{autopf}"))
                log(L"Warning: " + at(L"AddToPath") + L": " + Trim(d) + L" is not in the install folder or Program Files. An all-users "
                    L"install adds a folder to the system PATH only if users cannot change it, so this one may be skipped");
        cfg.values[L"AddToPath"] = addPath;
    }

    std::wstring comp = Lower(p.Get(L"Compression", L"lzms"));
    DWORD alg;
    if (comp == L"lzms") alg = COMPRESS_ALGORITHM_LZMS;
    else if (comp == L"xpress_huff") alg = COMPRESS_ALGORITHM_XPRESS_HUFF;
    else if (comp == L"xpress") alg = COMPRESS_ALGORITHM_XPRESS;
    else if (comp == L"mszip") alg = COMPRESS_ALGORITHM_MSZIP;
    else if (comp == L"none") alg = 0;
    else if (comp == L"lzma2") alg = kAlgLzma2;
    else Fail(L"%s: Compression must be lzms, lzma2, xpress_huff, xpress, mszip or none", at(L"Compression").c_str());
    Lzma2Options lopt;
    {
        auto number = [&](const wchar_t* key, int lo, int hi, int def) {
            std::wstring v = Trim(p.Get(key));
            if (v.empty()) return def;
            wchar_t* endp = nullptr;
            long n = wcstol(v.c_str(), &endp, 10);
            if (*endp || n < lo || n > hi) Fail(L"%s: %s must be a number from %d to %d", at(key).c_str(), key, lo, hi);
            return (int)n;
        };
        if (alg == kAlgLzma2) {  // validated only when they are used
            lopt.level = number(L"Lzma2Level", 1, 9, 9);
            lopt.dictMB = (UInt32)number(L"Lzma2Dictionary", 1, 1536, 128);
        } else
            for (const wchar_t* k : {L"Lzma2Level", L"Lzma2Dictionary"})
                if (!p.Get(k).empty()) log(std::wstring(L"Note: ") + k + L" is ignored because Compression is not lzma2");
    }

    std::wstring color = p.Get(L"WizardColor");
    if (!color.empty() && (color.size() != 7 || color[0] != L'#' ||
                           color.find_first_not_of(L"0123456789abcdefABCDEF", 1) != std::wstring::npos))
        Fail(L"%s: WizardColor must look like #0058B0", at(L"WizardColor").c_str());
    ULONGLONG sliceSize = 0;  // 0 = keep the data in the .exe whenever it fits
    std::wstring sliceText = p.Get(L"DiskSliceSize");
    if (!sliceText.empty()) {
        wchar_t* endp = nullptr;
        unsigned long mb = wcstoul(sliceText.c_str(), &endp, 10);
        if (*endp || mb < 1 || mb > 4095) Fail(L"%s: DiskSliceSize must be a number of megabytes from 1 to 4095", at(L"DiskSliceSize").c_str());
        sliceSize = (ULONGLONG)mb << 20;
    }
    std::wstring appId = p.Get(L"AppId", appName);
    if (appId.find_first_of(L"\\/") != std::wstring::npos || appId.size() > 200)
        Fail(L"%s: AppId cannot contain \\ or / and must be at most 200 characters", at(L"AppId").c_str());
    std::wstring uiSize = p.Get(L"CustomUISize");
    if (!uiSize.empty()) {
        int uw = 0, uh = 0;
        wchar_t extra = 0;
        if (swscanf_s(uiSize.c_str(), L"%dx%d%c", &uw, &uh, &extra, 1) != 2 || uw < 320 || uw > 3840 || uh < 240 || uh > 2160)
            Fail(L"%s: CustomUISize must look like 720x480 (320x240 to 3840x2160)", at(L"CustomUISize").c_str());
        cfg.values[L"CustomUISize"] = std::to_wstring(uw) + L"x" + std::to_wstring(uh);
    }
    for (auto* key : {L"Uninstaller", L"CreateUninstallRegKey", L"AllowChangeDir", L"UseCustomUI", L"CustomUIFallback", L"HardLinks", L"CustomUISilent",
                      L"CustomUIAsksScope"}) {
        std::wstring v = Lower(p.Get(key, L"yes"));
        if (v != L"yes" && v != L"no" && v != L"true" && v != L"false" && v != L"1" && v != L"0")
            Fail(L"%s: %s must be yes or no", at(key).c_str(), key);
    }
    // Identical files are always packed once; HardLinks=yes also installs the
    // copies as hard links to one file (see MayHardLink for the exceptions).
    std::wstring hl = Lower(p.Get(L"HardLinks", L"no"));
    bool hardLinks = hl == L"yes" || hl == L"true" || hl == L"1";

    cfg.values[L"AppName"] = appName;
    cfg.values[L"AppVersion"] = appVersion;
    cfg.values[L"AppPublisher"] = p.Get(L"AppPublisher");
    cfg.values[L"DefaultDirName"] = DefaultDirName(p);
    cfg.values[L"Uninstaller"] = p.Get(L"Uninstaller", L"yes");
    cfg.values[L"CreateUninstallRegKey"] = p.Get(L"CreateUninstallRegKey", L"yes");
    cfg.values[L"AppId"] = appId;
    cfg.values[L"AppURL"] = p.Get(L"AppURL");
    if (!cfg.GetBool(L"Uninstaller", true) && cfg.GetBool(L"CreateUninstallRegKey", true))
        log(L"Note: the Apps list entry needs the uninstaller, so it will not be created (Uninstaller=no)");
    cfg.values[L"AllowChangeDir"] = p.Get(L"AllowChangeDir", L"yes");
    cfg.values[L"CustomUIFallback"] = p.Get(L"CustomUIFallback", L"yes");
    for (auto* key : {L"CustomUISilent", L"CustomUIAsksScope"}) cfg.values[key] = p.Get(key, L"no");
    if (cfg.GetBool(L"CustomUIAsksScope", false) && scope != L"preferuser" && scope != L"preferglobal")
        Fail(L"%s: CustomUIAsksScope needs InstallScope=preferuser or preferglobal", at(L"CustomUIAsksScope").c_str());
    if (!color.empty()) cfg.values[L"WizardColor"] = color;

    std::wstring output = outputOverride.empty() ? OutputPath(p) : FullPath(L"", outputOverride);
    std::wstring outLeafName = output.substr(output.find_last_of(L'\\') + 1);
    size_t outDot = outLeafName.find_last_of(L'.');
    std::wstring sliceBase = outDot == std::wstring::npos ? outLeafName : outLeafName.substr(0, outDot);
    std::wstring slicePrefix = ParentDir(output) + L"\\" + sliceBase;
    cfg.values[L"SliceBaseName"] = sliceBase;

    // ---- [Components] -------------------------------------------------------
    std::set<std::wstring> compNames;
    for (auto c : p.components) {
        std::wstring w = Where(c.line, L"[Components]", c.name);
        c.name = Lower(Trim(c.name));
        if (c.name.empty()) Fail(L"%s: Name is required", w.c_str());
        if (c.name.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789_-.") != std::wstring::npos)
            Fail(L"%s: Name may only contain letters, digits, _ - and . (it is an identifier; use Description for the text)", w.c_str());
        if (!compNames.insert(c.name).second) Fail(L"%s: component \"%s\" is defined twice", w.c_str(), c.name.c_str());
        CheckFlags(c.flags, w, {L"fixed", L"unchecked"});
        if (HasFlag(c.flags, L"fixed") && HasFlag(c.flags, L"unchecked")) Fail(L"%s: a fixed component cannot be unchecked", w.c_str());
        if (c.desc.empty()) c.desc = c.name;
        cfg.components.push_back(c);
    }
    // "a, b c" -> "a b c", checking that every name is a defined component.
    auto normComps = [&](const std::wstring& list, const std::wstring& where) {
        std::wstring out;
        std::wstring spaced = list;
        std::replace(spaced.begin(), spaced.end(), L',', L' ');
        for (auto& n : Words(spaced)) {
            std::wstring l = Lower(n);
            if (!compNames.count(l))
                Fail(L"%s: unknown component \"%s\"%s", where.c_str(), n.c_str(), compNames.empty() ? L" (add it to [Components])" : L"");
            out += (out.empty() ? L"" : L" ") + l;
        }
        return out;
    };

    // ---- Check: expressions ------------------------------------------------
    // Validated here with a stand-in for every function; the installer evaluates them.
    auto validateCheck = [&](const std::wstring& expr, const std::wstring& where) {
        std::wstring err = CheckError(expr, compNames);
        if (!err.empty()) Fail(L"%s: Check: %s", where.c_str(), err.c_str());
    };

    // ---- [Run] / [UninstallRun] / [Shortcuts] ------------------------------
    for (auto& r : p.run) {
        std::wstring w = Where(r.line, L"[Run]", r.file);
        if (Trim(r.file).empty()) Fail(L"%s: Filename is required", w.c_str());
        CheckFlags(r.flags, w, {L"postinstall", L"unchecked", L"nowait", L"hidewindow", L"skipifsilent",
                                L"runascurrentuser", L"runasoriginaluser"});
        validateCheck(r.check, w);
        if (scope != L"user" && (IStartsWith(Trim(r.file), L"{src}") || IStartsWith(Trim(r.workDir), L"{src}")))
            log(L"Warning: " + w + L": an all-users setup does not run programs from {src} (the folder it was started from, "
                L"often Downloads) unless users cannot change that folder. Put the program in [Files] with DestDir: {tmp}");
        if (scope != L"user" && HasFlag(r.flags, L"runasoriginaluser") && !HasFlag(r.flags, L"nowait") && !HasFlag(r.flags, L"postinstall"))
            log(L"Warning: " + w + L": runasoriginaluser has no effect without nowait, so an all-users setup runs this program with "
                L"administrator rights. Add nowait to start it without them");
        RunEntry e = r;
        e.components = normComps(r.components, w);
        cfg.run.push_back(e);
    }
    for (auto& r : p.uninstallRun) {
        std::wstring w = Where(r.line, L"[UninstallRun]", r.file);
        if (Trim(r.file).empty()) Fail(L"%s: Filename is required", w.c_str());
        CheckFlags(r.flags, w, {L"nowait", L"hidewindow"});
        validateCheck(r.check, w);
        RunEntry e = r;
        e.components = normComps(r.components, w);  // runs only if the component was installed
        cfg.uninstallRun.push_back(e);
    }

    for (auto d : p.uninstallDelete) {
        std::wstring w = Where(d.line, L"[UninstallDelete]", d.name);
        d.type = Lower(Trim(d.type));
        d.name = Trim(d.name);
        std::replace(d.name.begin(), d.name.end(), L'/', L'\\');
        std::wstring err = UninstallDeleteError(d.type, d.name);
        if (!err.empty()) Fail(L"%s: %s", w.c_str(), err.c_str());
        validateCheck(d.check, w);
        d.components = normComps(d.components, w);  // only if the component was installed
        bool perUser = IStartsWith(d.name, L"{localappdata}\\") || IStartsWith(d.name, L"{appdata}\\") || IStartsWith(d.name, L"{userdocs}\\");
        if (perUser && scope != L"user")
            log(L"Warning: " + w + L": an all-users uninstall skips per-user folders ({localappdata}, {appdata}, {userdocs}); "
                L"it runs as an administrator, whose profile is not the app user's. Use {autoappdata} or {commonappdata} for shared data");
        cfg.uninstallDelete.push_back(d);
    }
    if (std::wstring un = Lower(p.Get(L"Uninstaller", L"yes")); !p.uninstallDelete.empty() && un != L"yes" && un != L"true" && un != L"1")
        log(L"Note: [UninstallDelete] is ignored because Uninstaller=no");

    // ---- [Registry] ---------------------------------------------------------
    bool anyMachineWide = false;
    for (auto r : p.registry) {
        std::wstring w = Where(r.line, L"[Registry]", r.subkey);
        std::wstring root = Lower(Trim(r.root));
        if (root != L"hkcu" && root != L"hklm" && root != L"hka") Fail(L"%s: Root must be HKCU, HKLM or HKA", w.c_str());
        r.root = root;
        anyMachineWide |= root == L"hklm";
        std::replace(r.subkey.begin(), r.subkey.end(), L'/', L'\\');
        while (!r.subkey.empty() && r.subkey.front() == L'\\') r.subkey.erase(0, 1);
        while (!r.subkey.empty() && r.subkey.back() == L'\\') r.subkey.pop_back();
        if (Trim(r.subkey).empty()) Fail(L"%s: Subkey is required", w.c_str());
        for (auto* hive : {L"HKEY_", L"HKCU\\", L"HKLM\\", L"HKCR\\", L"HKU\\", L"HKCC\\", L"HKA\\"})
            if (IStartsWith(r.subkey, hive))
                Fail(L"%s: Subkey must not start with a root key (%s); the root goes in Root:", w.c_str(), hive);
        if (r.type.empty()) r.type = r.name.empty() && r.data.empty() ? L"none" : L"string";
        if (r.type != L"string" && r.type != L"expandsz" && r.type != L"multisz" && r.type != L"dword" && r.type != L"qword" && r.type != L"none")
            Fail(L"%s: ValueType must be string, expandsz, multisz, dword, qword or none", w.c_str());
        if ((r.type == L"dword" || r.type == L"qword") && r.data.find(L'{') == std::wstring::npos) {
            std::wstring d = Trim(r.data);
            bool hex = IStartsWith(d, L"0x");
            if (d.empty() || d.find_first_not_of(hex ? L"0123456789abcdefABCDEF" : L"0123456789", hex ? 2 : 0) != std::wstring::npos)
                Fail(L"%s: ValueData must be a number (decimal or 0x hex) for %s", w.c_str(), r.type.c_str());
        }
        CheckFlags(r.flags, w, {L"uninsdeletevalue", L"uninsdeletekey", L"uninsdeletekeyifempty", L"createvalueifdoesntexist"});
        if (HasFlag(r.flags, L"uninsdeletekey") && IsSharedRegKey(r.subkey))
            log(L"Warning: " + w + L": other programs or Windows keep their settings in this key too, so the uninstaller does not delete it, "
                L"only the value this entry writes. Use uninsdeletekey on a key of your own, such as Software\\" + appName);
        validateCheck(r.check, w);
        r.components = normComps(r.components, w);
        cfg.registry.push_back(r);
    }
    if (anyMachineWide && scope == L"user")
        log(L"Warning: [Registry] writes to HKLM need administrator rights, which this per-user setup does not have; use HKA or InstallScope=global");

    // ---- [Associations] -----------------------------------------------------
    for (auto a : p.assocs) {
        std::wstring w = Where(a.line, L"[Associations]", a.ext.empty() ? a.protocol : a.ext);
        if (a.ext.empty() == a.protocol.empty()) Fail(L"%s: give either Extension or Protocol", w.c_str());
        if (Trim(a.target).empty()) Fail(L"%s: Target is required", w.c_str());
        if (!a.ext.empty()) {
            a.ext = Lower(Trim(a.ext));
            if (a.ext[0] != L'.') a.ext = L"." + a.ext;
            if (a.ext.size() < 2 || a.ext.find_first_of(L"\\/:*?\"<>| ", 0) != std::wstring::npos)
                Fail(L"%s: invalid Extension", w.c_str());
            if (a.progId.empty()) {  // e.g. "MyApp.myext". AppId may have spaces ("My App"), which a ProgId
                std::wstring id;     // cannot; only those are left out, so existing ProgIds stay the same.
                for (wchar_t c : appId) if (!iswspace(c)) id += c;
                a.progId = (id.empty() ? L"App" : id) + a.ext;
            }
        } else {
            a.protocol = Lower(Trim(a.protocol));
            if (!iswalpha(a.protocol[0]) || a.protocol.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789+-.") != std::wstring::npos)
                Fail(L"%s: Protocol must be a URL scheme such as \"myapp\" (letters, digits, + - .)", w.c_str());
            for (auto* reserved : {L"http", L"https", L"file", L"ftp", L"mailto", L"ms-settings"})
                if (a.protocol == reserved) Fail(L"%s: the %s protocol belongs to Windows or the browser", w.c_str(), reserved);
        }
        if (!a.progId.empty() && a.progId.find_first_of(L"\\/ ") != std::wstring::npos) Fail(L"%s: ProgId cannot contain \\, / or spaces", w.c_str());
        if (a.desc.empty()) a.desc = a.ext.empty() ? appName : appName + L" file";
        validateCheck(a.check, w);
        a.components = normComps(a.components, w);
        cfg.assocs.push_back(a);
    }

    for (auto s : p.shortcuts) {
        std::wstring w = Where(s.line, L"[Shortcuts]", s.name);
        validateCheck(s.check, w);
        s.components = normComps(s.components, w);
        s.location = Lower(s.location);
        CheckFlags(s.flags, w, {L"optional", L"unchecked"});
        if (Trim(s.name).empty() || Trim(s.target).empty()) Fail(L"%s: Name and Target are required", w.c_str());
        if (s.location != L"desktop" && s.location != L"startmenu" && s.location != L"startup")
            Fail(L"%s: Location must be desktop, startmenu or startup", w.c_str());
        if (s.name.find(L"..") != std::wstring::npos || s.name.find(L':') != std::wstring::npos)
            Fail(L"%s: invalid shortcut Name", w.c_str());
        if (HasFlag(s.flags, L"unchecked") && !HasFlag(s.flags, L"optional"))
            Fail(L"%s: \"unchecked\" requires \"optional\"", w.c_str());
        cfg.shortcuts.push_back(s);
    }

    // ---- [Files] ----------------------------------------------------------
    if (p.files.empty()) Fail(L"[Files] is empty; there is nothing to install");
    auto warnSkipped = [&](const std::vector<std::wstring>& skipped) {
        const size_t kShown = 10;  // a folder of packages can hold thousands of links
        for (size_t i = 0; i < skipped.size() && i < kShown; ++i)
            log(L"Warning: " + skipped[i] + L". Its files are not in the installer");
        if (skipped.size() > kShown) log(L"Warning: " + std::to_wstring(skipped.size() - kShown) + L" more folders were skipped");
    };
    std::vector<std::wstring> skipped;
    std::vector<FileItem> files = CollectFiles(p, &skipped);
    warnSkipped(skipped);
    ULONGLONG filesSize = 0;
    std::wstring unYes = Lower(p.Get(L"Uninstaller", L"yes"));
    bool hasUninstaller = unYes == L"yes" || unYes == L"true" || unYes == L"1";
    for (auto& f : files) {
        filesSize += f.size;
        // Setup refuses ":" (an alternate data stream) when installing; refuse it now.
        std::wstring rest = f.dest.size() > 1 && f.dest[0] == L'{' ? f.dest.substr(f.dest.find(L'}') + 1) : f.dest;
        if (rest.find(L':') != std::wstring::npos)
            Fail(L"[Files]: \"%s\" cannot be installed: a file name cannot contain \":\" (%s)", DestDisplay(f.dest).c_str(), f.src.c_str());
        if (hasUninstaller && (IEquals(f.dest, L"uninstall.exe") || IEquals(f.dest, L"uninstall.dat")))
            Fail(L"[Files]: %s would replace setup's own uninstaller files. Rename it, or install it into a subfolder.",
                 DestDisplay(f.dest).c_str());
    }
    // Windows limits paths to 260 characters unless long paths are turned on
    // (LongPathsEnabled), and the install folder comes in front of these.
    size_t longest = 0;
    std::wstring longestDest;
    for (auto& f : files)
        if (f.dest.size() > longest) { longest = f.dest.size(); longestDest = f.dest; }
    if (longest > 180)
        log(L"Warning: " + DestDisplay(longestDest) + L" is " + std::to_wstring(longest) + L" characters long. With the install "
            L"folder in front, it may exceed the 260-character path limit on PCs without long paths turned on");
    // Bytes of all files as installed. The payload is smaller when identical
    // files are packed once, so setup's disk-space estimate starts from this.
    cfg.values[L"FilesBytes"] = std::to_wstring(filesSize);

    for (auto& e : p.files) {
        validateCheck(e.check, Where(e.line, L"[Files]", e.source));
        normComps(e.components, Where(e.line, L"[Files]", e.source));
    }
    std::map<std::wstring, ULONGLONG> compSize;
    // Bytes per distinct Components list. A file in "a b" is installed while either
    // is selected, so setup subtracts it only when both are cleared.
    std::map<std::wstring, ULONGLONG> listSize;
    for (auto& f : files) {
        if (!f.components.empty()) {
            std::vector<std::wstring> names = Words(f.components);
            std::sort(names.begin(), names.end());
            names.erase(std::unique(names.begin(), names.end()), names.end());
            std::wstring key;
            for (auto& n : names) { compSize[n] += f.size; key += (key.empty() ? L"" : L" ") + n; }
            if (!key.empty()) listSize[key] += f.size;
        }
        if (!f.flags.empty() || !Trim(f.check).empty() || !f.components.empty())
            cfg.fileRules.push_back({f.dest, f.flags, f.check, f.components});
    }
    for (auto& c : cfg.components) c.size = std::to_wstring(compSize[c.name]);
    std::wstring listBytes;  // "a b=123|c=456"
    for (auto& [k, v] : listSize) listBytes += (listBytes.empty() ? L"" : L"|") + k + L"=" + std::to_wstring(v);
    if (!listBytes.empty()) cfg.values[L"ComponentBytes"] = listBytes;
    // A component without files is fine if it has shortcuts, registry entries,
    // associations, empty files, or is tested with component(...) in a Check.
    auto usedElsewhere = [&](const std::wstring& name) {
        auto has = [&](const std::wstring& list) { for (auto& w : Words(list)) if (w == name) return true; return false; };
        auto tested = [&](const std::wstring& check) {
            std::wstring c = Lower(check);
            c.erase(std::remove_if(c.begin(), c.end(), [](wchar_t ch) { return iswspace(ch) || ch == L'"'; }), c.end());
            return c.find(L"component(" + name + L")") != std::wstring::npos;
        };
        for (auto& f : cfg.fileRules) if (has(f.components) || tested(f.check)) return true;
        for (auto& r : cfg.run) if (tested(r.check)) return true;
        for (auto& r : cfg.uninstallRun) if (tested(r.check)) return true;
        for (auto& s : cfg.shortcuts) if (tested(s.check)) return true;
        for (auto& r : cfg.registry) if (tested(r.check)) return true;
        for (auto& a : cfg.assocs) if (tested(a.check)) return true;
        for (auto& d : cfg.uninstallDelete) if (tested(d.check)) return true;
        for (auto& r : cfg.run) if (has(r.components)) return true;
        for (auto& r : cfg.uninstallRun) if (has(r.components)) return true;
        for (auto& d : cfg.uninstallDelete) if (has(d.components)) return true;
        for (auto& s : cfg.shortcuts) if (has(s.components)) return true;
        for (auto& r : cfg.registry) if (has(r.components)) return true;
        for (auto& a : cfg.assocs) if (has(a.components)) return true;
        return false;
    };
    for (auto& c : cfg.components)
        if (!compSize[c.name] && !HasFlag(c.flags, L"fixed") && !usedElsewhere(c.name))
            log(L"Note: component \"" + c.name + L"\" is not used by any entry");

    // Identical files: packed once, and with HardLinks=yes installed as links.
    size_t dupCount = 0;
    ULONGLONG dupBytes = 0;
    std::vector<PackInfo> pack = FindDuplicates(files, hardLinks, cb, dupCount, dupBytes);
    if (dupCount)
        log(std::to_wstring(dupCount) + L" file(s) are identical to other files and are packed once (" + FormatSize(dupBytes) +
            L")" + (hardLinks ? L"; they are installed as hard links where possible" : L""));
    {
        // Hard-link groups, merged by which components their copies belong to,
        // so setup can tell how much space a component selection really needs.
        std::map<const FileItem*, std::vector<const FileItem*>> groups;
        for (size_t i = 0; i < files.size(); ++i)
            if (pack[i].linkTo && !pack[i].copy) groups[pack[i].linkTo].push_back(&files[i]);
        std::map<std::wstring, ULONGLONG> bySignature;
        for (auto& [target, copies] : groups) {
            std::vector<std::wstring> members = {target->components};
            for (auto* c : copies) members.push_back(c->components);
            std::sort(members.begin(), members.end());
            std::wstring sig;
            for (auto& m : members) sig += (sig.empty() ? L"" : L"|") + m;
            bySignature[sig] += target->size;
        }
        for (auto& [sig, bytes] : bySignature) cfg.shared.push_back({std::to_wstring(bytes), sig});
    }

    std::set<std::wstring> packaged;
    for (auto& f : files) packaged.insert(Lower(DestDisplay(f.dest)));
    auto checkTarget = [&](const std::wstring& t, const wchar_t* what) {
        if (IStartsWith(t, L"{app}\\") && !packaged.count(Lower(t)))
            log(std::wstring(L"Warning: ") + what + L" target \"" + t + L"\" is not one of the installed files");
    };
    for (auto& r : cfg.run) checkTarget(r.file, L"[Run]");
    for (auto& s : cfg.shortcuts) checkTarget(s.target, L"[Shortcuts]");
    for (auto& a : cfg.assocs) checkTarget(a.target, L"[Associations]");

    // ---- Resources --------------------------------------------------------
    std::vector<NewRes> res;
    // Texts are compressed with whichever Compression API algorithm makes them
    // smallest (the stub reads them with GetTextRes), or stored as they are.
    auto packText = [](std::vector<BYTE> raw) {
        std::vector<BYTE> best, trial;
        DWORD bestAlg = 0;
        for (DWORD a : {COMPRESS_ALGORITHM_MSZIP, COMPRESS_ALGORITHM_XPRESS_HUFF, COMPRESS_ALGORITHM_LZMS})
            if (CompressWith(a, 0, raw.data(), raw.size(), trial) && (!bestAlg || trial.size() < best.size())) {
                best.swap(trial);
                bestAlg = a;
            }
        if (!bestAlg || sizeof(UiHeader) + best.size() >= raw.size()) return raw;
        UiHeader h = {};
        memcpy(h.magic, kTextMagic, 4);
        h.algorithm = bestAlg;
        h.rawSize = raw.size();
        std::vector<BYTE> out((BYTE*)&h, (BYTE*)&h + sizeof(h));
        out.insert(out.end(), best.begin(), best.end());
        return out;
    };
    auto configRes = [&](const Config& c) {
        std::wstring t = L"\xFEFF" + c.Serialize();  // BOM: decoded as UTF-16 by the stub
        return NewRes{RT_RCDATA, kResConfig, packText(std::vector<BYTE>((BYTE*)t.data(), (BYTE*)t.data() + t.size() * sizeof(wchar_t)))};
    };
    res.push_back(configRes(cfg));
    for (auto [key, name] : {std::pair{L"LicenseFile", kResLicense}, std::pair{L"InfoBeforeFile", kResInfo}}) {
        std::wstring f = p.Get(key);
        if (f.empty()) continue;
        std::vector<BYTE> d;
        if (!ReadAll(ResolvePath(p, f), d)) Fail(L"%s: cannot read \"%s\"", at(key).c_str(), f.c_str());
        if (d.empty()) Fail(L"%s: \"%s\" is empty", at(key).c_str(), f.c_str());
        if (d.size() > kMaxTextSize) Fail(L"%s: \"%s\" is larger than 64 MB", at(key).c_str(), f.c_str());
        std::vector<BYTE> packed = packText(d);
        if (packed.size() < d.size()) log(std::wstring(key) + L": " + FormatSize(d.size()) + L" -> " + FormatSize(packed.size()));
        res.push_back({RT_RCDATA, name, std::move(packed)});
    }
    // Optional web UIs: every file under the folder, served by the stub at https://setup.local/.
    // CustomUI is packed into the installer, UninstallCustomUI into uninstall.exe.
    // `blob` receives the files before compression.
    auto packWebUi = [&](const wchar_t* key, const wchar_t* what, std::vector<BYTE>& blob) -> std::vector<BYTE> {
        std::wstring uiDir = ResolvePath(p, p.Get(key));
        while (uiDir.size() > 3 && uiDir.back() == L'\\') uiDir.pop_back();
        if (!IsDir(uiDir)) Fail(L"%s: %s web UI folder not found: %s", at(key).c_str(), what, uiDir.c_str());
        std::vector<FileItem> uiFiles;
        std::vector<std::wstring> uiSkipped;
        CollectDir(uiDir, L"*", L"", true, uiFiles, &uiSkipped);
        for (auto& x : uiSkipped) x = at(key) + L": " + x;
        warnSkipped(uiSkipped);
        bool hasIndex = false;
        for (auto& f : uiFiles) hasIndex |= IEquals(f.dest, L"index.html");
        if (!hasIndex) Fail(L"%s: the %s web UI folder must contain index.html: %s", at(key).c_str(), what, uiDir.c_str());
        std::vector<BYTE> data;
        for (auto& f : uiFiles) {
            if (f.size > kMaxUiSize || blob.size() + f.size > kMaxUiSize) Fail(L"The web UI folder is larger than 256 MB");
            if (!ReadAll(f.src, data)) Fail(L"Cannot read \"%s\": %s", f.src.c_str(), ErrText(GetLastError()).c_str());
            std::wstring rel = f.dest;
            std::replace(rel.begin(), rel.end(), L'\\', L'/');
            std::string path = WideToUtf8(rel);
            uint32_t lens[2] = {(uint32_t)path.size(), (uint32_t)data.size()};
            blob.insert(blob.end(), (BYTE*)lens, (BYTE*)lens + sizeof(lens));
            blob.insert(blob.end(), path.begin(), path.end());
            blob.insert(blob.end(), data.begin(), data.end());
        }
        std::vector<BYTE> packed;
        // The web UI is read with the Windows Compression API: lzma2 setups pack it with LZMS.
        DWORD uiAlg = alg == kAlgLzma2 ? COMPRESS_ALGORITHM_LZMS : alg;
        if (!uiAlg || !CompressWith(uiAlg, 0, blob.data(), blob.size(), packed) || packed.size() >= blob.size()) {
            uiAlg = 0;
            packed = blob;
        }
        UiHeader uh = {};
        memcpy(uh.magic, kUiMagic, 4);
        uh.algorithm = uiAlg;
        uh.rawSize = blob.size();
        std::vector<BYTE> resData((BYTE*)&uh, (BYTE*)&uh + sizeof(uh));
        resData.insert(resData.end(), packed.begin(), packed.end());
        log(std::wstring(what) + L" web UI: " + std::to_wstring(uiFiles.size()) + L" file(s), " + FormatSize(blob.size()) +
            L" -> " + FormatSize(packed.size()) +
            (cfg.GetBool(L"CustomUIFallback", true) ? L" (falls back to the classic UI)" : L" (WebView2 required, no fallback)"));
        return resData;
    };
    std::wstring useWeb = Lower(p.Get(L"UseCustomUI", L"yes"));
    bool webEnabled = useWeb == L"yes" || useWeb == L"true" || useWeb == L"1";
    if (!webEnabled && (!p.Get(L"CustomUI").empty() || !p.Get(L"UninstallCustomUI").empty()))
        log(L"Web UI is turned off (UseCustomUI=no): CustomUI and UninstallCustomUI are ignored");
    bool installerWeb = webEnabled && !p.Get(L"CustomUI").empty();
    if (!installerWeb)
        for (auto* key : {L"CustomUISilent", L"CustomUIAsksScope"})
            if (cfg.GetBool(key, false)) log(std::wstring(L"Warning: ") + key + L" has no effect without an installer web UI (CustomUI)");
    if (installerWeb && cfg.GetBool(L"CustomUISilent", false)) log(L"The page also runs with /S and /P (CustomUISilent=yes)");
    std::vector<BYTE> setupUi, setupUiRaw, uninstallUi, uninstallUiRaw;
    if (installerWeb) {
        setupUi = packWebUi(L"CustomUI", L"Installer", setupUiRaw);
        res.push_back({RT_RCDATA, kResWebUi, setupUi});
    }
    if (webEnabled && !p.Get(L"UninstallCustomUI").empty()) {
        if (!cfg.GetBool(L"Uninstaller", true)) log(L"Note: UninstallCustomUI is ignored because Uninstaller=no");
        else uninstallUi = packWebUi(L"UninstallCustomUI", L"Uninstaller", uninstallUiRaw);
    }

    IconSet icons;
    std::wstring iconFile = p.Get(L"SetupIcon");
    if (!iconFile.empty()) {
        if (!LoadIcoFile(ResolvePath(p, iconFile), icons)) Fail(L"%s: \"%s\" is not a valid .ico file", at(L"SetupIcon").c_str(), iconFile.c_str());
    } else if (!LoadStockSetupIcon(icons)) {
        log(L"Warning: could not load the default setup icon; the installer will use the generic program icon");
    }
    for (size_t i = 0; i < icons.images.size(); ++i) res.push_back({RT_ICON, L"#" + std::to_wstring(i + 1), icons.images[i]});
    if (!icons.images.empty()) res.push_back({RT_GROUP_ICON, L"#1", icons.Group()});
    std::string manifest = BuildManifest(admin);
    res.push_back({RT_MANIFEST, L"#1", std::vector<BYTE>(manifest.begin(), manifest.end())});
    std::wstring outLeaf = output.substr(output.find_last_of(L'\\') + 1);
    std::vector<std::pair<std::wstring, std::wstring>> strings = {
        {L"CompanyName", p.Get(L"AppPublisher")}, {L"FileDescription", appName + L" Setup"},
        {L"FileVersion", appVersion},             {L"LegalCopyright", p.Get(L"AppCopyright")},
        {L"OriginalFilename", outLeaf},           {L"ProductName", appName},
        {L"ProductVersion", appVersion},
    };
    res.push_back({RT_VERSION, L"#1", BuildVersionInfo(appVersion, strings)});

    std::wstring outDir = ParentDir(output);
    for (size_t i = 3; i <= outDir.size(); ++i)
        if (i == outDir.size() || outDir[i] == L'\\') CreateDirectoryW(outDir.substr(0, i).c_str(), nullptr);

    std::vector<BYTE> stubContext;
    // The uninstaller: the stub with this product's config (in uninstall mode),
    // icon, manifest and version info, but no payload or wizard texts.
    if (cfg.GetBool(L"Uninstaller", true)) {
        log(L"Creating uninstaller");
        TempFile un{output + L".uninst-tmp.exe"};  // .exe: some sign tools go by the extension
        WriteStub(un.path, !uninstallUi.empty(), true);
        if (uninstallUi.empty()) log(L"Uninstaller runtime: classic UI only (no WebView2)");
        Config unCfg = cfg;
        unCfg.values[L"Mode"] = L"uninstall";
        std::wstring unSize = p.Get(L"UninstallCustomUISize");
        if (!unSize.empty()) {
            int uw = 0, uh = 0;
            wchar_t extra = 0;
            if (swscanf_s(unSize.c_str(), L"%dx%d%c", &uw, &uh, &extra, 1) != 2 || uw < 320 || uw > 3840 || uh < 240 || uh > 2160)
                Fail(L"%s: UninstallCustomUISize must look like 600x420 (320x240 to 3840x2160)", at(L"UninstallCustomUISize").c_str());
            unCfg.values[L"CustomUISize"] = std::to_wstring(uw) + L"x" + std::to_wstring(uh);
        }
        // The web UI in the context uninstall.exe is packed with (see lzmatools.h).
        uint32_t unFlags = 0;
        const std::vector<BYTE>* uiContext = nullptr;
        if (!uninstallUi.empty() && uninstallUi == setupUi && setupUi.size() <= kUninstMaxUi) {
            unFlags = kUninstUiPacked;
            uiContext = &setupUi;
        } else if (!uninstallUi.empty() && !setupUi.empty() && setupUiRaw.size() + uninstallUiRaw.size() <= kUninstMaxUi) {
            // Different pages often share images. Those can only be found in the
            // installer's page if both are unpacked, so uninstall.exe then gets
            // its page uncompressed. Worth it if the installer shrinks by more
            // than uninstall.exe grows.
            std::vector<BYTE> c = setupUiRaw;
            c.resize(c.size() + kUninstContextPad);
            size_t used = 0;
            BYTE prop = 0;
            size_t own = PackWithContext(c, uninstallUiRaw, used, prop).size();
            if (own + uninstallUiRaw.size() < 2 * uninstallUi.size()) {
                UiHeader uh = {};
                memcpy(uh.magic, kUiMagic, 4);
                uh.rawSize = uninstallUiRaw.size();
                uninstallUi.assign((BYTE*)&uh, (BYTE*)&uh + sizeof(uh));
                uninstallUi.insert(uninstallUi.end(), uninstallUiRaw.begin(), uninstallUiRaw.end());
                unFlags = kUninstUiRaw;
                uiContext = &setupUiRaw;
            }
        }
        std::vector<NewRes> unRes = {configRes(unCfg)};
        if (!uninstallUi.empty()) unRes.push_back({RT_RCDATA, kResWebUi, uninstallUi});
        for (auto& r : res)
            if (r.type != RT_RCDATA && r.type != RT_VERSION) unRes.push_back(r);
        auto unStrings = strings;
        unStrings[1].second = appName + L" Uninstaller";
        unStrings[4].second = L"uninstall.exe";
        unRes.push_back({RT_VERSION, L"#1", BuildVersionInfo(appVersion, unStrings)});
        WriteResources(un.path, unRes, cb.cancel);
        // Signed before it is embedded: a signature added to the finished
        // installer cannot reach the uninstall.exe inside it.
        if (!cb.signTool.empty()) SignFile(cb.signTool, un.path, L"uninstall.exe", cb);
        std::vector<BYTE> bytes;
        if (!RetryWhileBusy(cb.cancel, [&] { return ReadAll(un.path, bytes); }))
            Fail(L"Cannot read \"%s\": %s", un.path.c_str(), ErrText(GetLastError()).c_str());
        // Packed against the installer's own program, icons and web UI.
        std::vector<BYTE> stub = StubBytes(installerWeb, false);
        if (!AddProgramContext(stub.data(), std::min(stub.size(), kStubHead), stubContext)) Fail(L"The installer runtime cannot be read.");
        std::vector<BYTE> ctx = stubContext;
        for (auto& i : icons.images) ctx.insert(ctx.end(), i.begin(), i.end());
        if (uiContext) ctx.insert(ctx.end(), uiContext->begin(), uiContext->end());
        ctx.resize(ctx.size() + kUninstContextPad);
        std::vector<BYTE> packed = PackUninstaller(bytes, ctx, unFlags);
        log(L"Uninstaller: " + FormatSize(bytes.size()) + L" -> " + FormatSize(packed.size()));
        res.push_back({RT_RCDATA, kResUninstaller, std::move(packed)});
    }

    // ---- Installer executable + appended payload ---------------------------
    TempFile tmp{output + L".tmp.exe"};
    WriteStub(tmp.path, installerWeb, false);
    if (!installerWeb) log(L"Installer runtime: classic UI only (no WebView2)");
    WriteResources(tmp.path, res, cb.cancel);
    if (!stubContext.empty()) {  // setup reads its program code from the finished file
        std::vector<BYTE> file, ctx;
        if (!RetryWhileBusy(cb.cancel, [&] { return ReadAll(tmp.path, file); })) Fail(L"Cannot read \"%s\": %s", tmp.path.c_str(), ErrText(GetLastError()).c_str());
        if (!AddProgramContext(file.data(), std::min(file.size(), kStubHead), ctx) || ctx != stubContext)
            Fail(L"The installer runtime changed while its resources were written.");
    }

    // Slice files of an earlier build are replaced or deleted only once the new
    // installer is complete (DataSink::Commit).

    std::wstring compText = comp;
    if (alg == kAlgLzma2) compText = L"lzma2 level " + std::to_wstring(lopt.level);
    log(L"Compressing " + std::to_wstring(files.size()) + L" file(s), " + FormatSize(filesSize) + L" (" + compText + L")");
    ULONGLONG payloadSize;
    std::vector<std::wstring> sliceFiles;
    {
        Handle out;
        if (!RetryWhileBusy(cb.cancel, [&] {
                out.h = CreateFileW(tmp.path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                return out.ok();
            }))
            Fail(L"Cannot open \"%s\": %s", tmp.path.c_str(), ErrText(GetLastError()).c_str());
        LARGE_INTEGER zero = {}, end;
        SetFilePointerEx(out.h, zero, &end, FILE_END);
        ULONGLONG total = filesSize + files.size() * 1536ull + 1024;
        DataSink sink(out.h, tmp.path, (ULONGLONG)end.QuadPart, slicePrefix, sliceSize);
        {
            PayloadWriter w(sink, out.h, tmp.path, alg, total, cb, lopt);
            if (alg == kAlgLzma2)
                log(L"LZMA2 dictionary: " + FormatSize(w.DictionaryUsed()) + L" (setup needs about this much memory to unpack)");
            size_t filtered = 0;
            for (size_t i = 0; i < files.size(); ++i) {
                auto& f = files[i];
                if (pack[i].linkTo)
                    log(L"   " + f.dest + L"   (same as " + pack[i].linkTo->dest + (pack[i].copy ? L", copied)" : L", hard link)"));
                else
                    log(L"   " + f.dest + L"   " + FormatSize(f.size));
                filtered += TarAddFile(w, f, pack[i], alg == kAlgLzma2, cb);
            }
            if (filtered) log(L"x86 filter: used for " + std::to_wstring(filtered) + L" program file(s)");
            w.Zeros(1024);  // tar end-of-archive marker
            PatchPayloadBinding(out.h, tmp.path, w.Finish());
        }
        payloadSize = sink.Written();
        sliceFiles = sink.Files();
        out.Close();
        if (!cb.signTool.empty()) {
            if (cb.cancel && *cb.cancel) Fail(L"Build cancelled.");
            SignFile(cb.signTool, tmp.path, L"the installer", cb);
        }
        if (!RetryWhileBusy(cb.cancel, [&] { return MoveFileExW(tmp.path.c_str(), output.c_str(), MOVEFILE_REPLACE_EXISTING) != 0; }))
            Fail(L"Cannot write \"%s\" (is it running?): %s", output.c_str(), ErrText(GetLastError()).c_str());
        tmp.path.clear();
        sink.Commit();
    }
    if (!sliceFiles.empty()) {
        log(L"The installer data was split into " + std::to_wstring(sliceFiles.size()) +
            L" file(s). Distribute them together with the installer:");
        for (auto& f : sliceFiles) log(L"   " + f.substr(f.find_last_of(L'\\') + 1));
    }

    BuildResult r;
    r.output = output;
    r.fileCount = files.size();
    r.filesSize = filesSize;
    r.payloadSize = payloadSize;
    WIN32_FILE_ATTRIBUTE_DATA ad;
    if (GetFileAttributesExW(output.c_str(), GetFileExInfoStandard, &ad))
        r.installerSize = ((ULONGLONG)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
    r.seconds = (GetTickCount64() - startTick) / 1000.0;
    wchar_t summary[512];
    swprintf_s(summary, L"Packed %s into %s (%.1f%%). Installer: %s. Done in %.1f s.", FormatSize(filesSize).c_str(),
               FormatSize(payloadSize).c_str(), filesSize ? 100.0 * payloadSize / filesSize : 100.0,
               FormatSize(r.installerSize).c_str(), r.seconds);
    log(summary);
    return r;
}

}  // namespace sb
