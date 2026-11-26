// SetupBuilder core - see buildcore.h.
#include "buildcore.h"
#include <compressapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <future>
#include <set>
#include <thread>

#pragma comment(lib, "cabinet.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

using namespace sp;

namespace sb {

const wchar_t* const kSetupKeys[] = {
    L"AppId", L"AppName", L"AppVersion", L"AppPublisher", L"AppCopyright", L"AppURL", L"DefaultDirName",
    L"PrivilegesRequired", L"OutputFile", L"LicenseFile", L"InfoBeforeFile", L"SetupIcon", L"WizardColor",
    L"Compression", L"DiskSliceSize", L"Uninstaller", L"CreateUninstallRegKey", L"AllowChangeDir",
    L"UseCustomUI", L"CustomUI", L"CustomUIFallback", L"CustomUISize", L"UninstallCustomUI", L"UninstallCustomUISize"};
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

static bool ReadAll(const std::wstring& path, std::vector<BYTE>& out) {
    Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!f.ok()) return false;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f.h, &size) || size.QuadPart > (1ll << 31)) return false;
    out.resize((size_t)size.QuadPart);
    size_t done = 0;
    while (done < out.size()) {
        DWORD got = 0;
        if (!ReadFile(f.h, out.data() + done, (DWORD)(out.size() - done), &got, nullptr) || !got) return false;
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
    p.Set(L"PrivilegesRequired", L"lowest");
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

static bool IsAdmin(const Project& p) { return IEquals(p.Get(L"PrivilegesRequired", L"lowest"), L"admin"); }

std::wstring DefaultDirName(const Project& p) {
    return p.Get(L"DefaultDirName", (IsAdmin(p) ? L"{pf}\\" : L"{userpf}\\") + p.Get(L"AppName", L"MyApp"));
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
                section != L"shortcuts")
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
            CheckKeys(kv, lineNo, {L"source", L"destdir", L"flags"});
            FileEntry f;
            f.source = KV(kv, L"source");
            f.destDir = KV(kv, L"destdir").empty() ? L"{app}" : KV(kv, L"destdir");
            for (auto& fl : Words(KV(kv, L"flags"))) {
                if (IEquals(fl, L"recursesubdirs")) f.recurse = true;
                else Fail(L"Line %d: unknown flag \"%s\"", lineNo, fl.c_str());
            }
            f.line = lineNo;
            p.files.push_back(f);
        } else if (section == L"shortcuts") {
            CheckKeys(kv, lineNo, {L"name", L"location", L"target", L"filename", L"parameters", L"workingdir",
                                   L"iconfilename", L"description", L"flags"});
            ShortcutEntry s;
            s.name = KV(kv, L"name");
            s.location = Lower(KV(kv, L"location"));
            s.target = KV(kv, L"target").empty() ? KV(kv, L"filename") : KV(kv, L"target");
            s.params = KV(kv, L"parameters");
            s.workDir = KV(kv, L"workingdir");
            s.icon = KV(kv, L"iconfilename");
            s.desc = KV(kv, L"description");
            s.flags = KV(kv, L"flags");
            s.line = lineNo;
            p.shortcuts.push_back(s);
        } else {
            CheckKeys(kv, lineNo, {L"filename", L"parameters", L"workingdir", L"description", L"flags"});
            RunEntry r{KV(kv, L"filename"), KV(kv, L"parameters"), KV(kv, L"workingdir"), KV(kv, L"description"),
                       KV(kv, L"flags"), lineNo};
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
        if (!v.empty()) s += std::wstring(kSetupKeys[i]) + L"=" + v + L"\r\n";
    }
    auto opt = [](const wchar_t* key, const std::wstring& v) { return v.empty() ? std::wstring() : std::wstring(L"; ") + key + L": " + Quote(v); };
    s += L"\r\n[Files]\r\n";
    for (auto& f : p.files)
        s += L"Source: " + Quote(f.source) + L"; DestDir: " + Quote(f.destDir) + (f.recurse ? L"; Flags: recursesubdirs" : L"") + L"\r\n";
    s += L"\r\n[Shortcuts]\r\n";
    for (auto& c : p.shortcuts)
        s += L"Name: " + Quote(c.name) + L"; Location: " + c.location + L"; Target: " + Quote(c.target) +
             opt(L"Parameters", c.params) + opt(L"WorkingDir", c.workDir) + opt(L"IconFilename", c.icon) +
             opt(L"Description", c.desc) + (Trim(c.flags).empty() ? L"" : L"; Flags: " + Trim(c.flags)) + L"\r\n";
    auto runs = [&](const wchar_t* title, const std::vector<RunEntry>& v) {
        s += std::wstring(L"\r\n[") + title + L"]\r\n";
        for (auto& r : v)
            s += L"Filename: " + Quote(r.file) + opt(L"Parameters", r.params) + opt(L"WorkingDir", r.workDir) +
                 opt(L"Description", r.desc) + (Trim(r.flags).empty() ? L"" : L"; Flags: " + Trim(r.flags)) + L"\r\n";
    };
    runs(L"Run", p.run);
    runs(L"UninstallRun", p.uninstallRun);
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
    std::wstring dest;  // relative to {app}, backslash separated
    ULONGLONG size;
    FILETIME mtime;
};

static bool HasWildcard(const std::wstring& s) { return s.find_first_of(L"*?") != std::wstring::npos; }

static void CollectDir(const std::wstring& dir, const std::wstring& mask, const std::wstring& destRel, bool recurse,
                       std::vector<FileItem>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\" + mask).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            out.push_back({dir + L"\\" + fd.cFileName, destRel.empty() ? fd.cFileName : destRel + L"\\" + fd.cFileName,
                           ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, fd.ftLastWriteTime});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!recurse) return;
    h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr,
                         FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        CollectDir(dir + L"\\" + fd.cFileName, mask, destRel.empty() ? fd.cFileName : destRel + L"\\" + fd.cFileName,
                   true, out);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static std::wstring DestRelative(const FileEntry& e) {
    std::wstring dest = e.destDir.empty() ? L"{app}" : e.destDir;
    if (!IStartsWith(dest, L"{app}"))
        Fail(L"%s: DestDir must be {app} or a folder inside it", Where(e.line, L"[Files]", e.source).c_str());
    std::wstring rel = dest.substr(5);
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    while (!rel.empty() && rel[0] == L'\\') rel.erase(0, 1);
    while (!rel.empty() && rel.back() == L'\\') rel.pop_back();
    for (auto& part : Split(rel, L'\\'))
        if (part == L".." || part.find(L':') != std::wstring::npos)
            Fail(L"%s: invalid DestDir", Where(e.line, L"[Files]", e.source).c_str());
    return rel;
}

static std::vector<FileItem> CollectFiles(const Project& p) {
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
            CollectDir(dir, full.substr(dir.size() + 1), rel, e.recurse, files);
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
                out.push_back(L"{app}\\" + f.dest);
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
    c.info.crc32 = Crc32(c.data.data(), c.data.size());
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
        if (!committed_) for (auto& f : files_) DeleteFileW(f.c_str());
    }

    void Write(const void* data, size_t n) {
        if (!external_ && exeEnd_ + written_ + n + kExeReserve > kMaxExeSize) MoveToSlices();
        if (external_) WriteSlices((const BYTE*)data, n);
        else WriteAll(exe_, data, n, exePath_);
        written_ += n;
    }

    void Finish() { CloseSlice(); }
    void Commit() { committed_ = true; }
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
            WriteAll(slice_, p, take, files_.back());
            sliceFill_ += take;
            p += take;
            n -= take;
        }
    }

    void OpenNextSlice() {
        CloseSlice();
        files_.push_back(prefix_ + L"-" + std::to_wstring(files_.size() + 1) + L".bin");
        slice_ = CreateFileW(files_.back().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (slice_ == INVALID_HANDLE_VALUE) Fail(L"Cannot create \"%s\": %s", files_.back().c_str(), ErrText(GetLastError()).c_str());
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

class PayloadWriter {
public:
    PayloadWriter(DataSink& sink, HANDLE exe, const std::wstring& path, DWORD alg, ULONGLONG total, const BuildCallbacks& cb)
        : sink_(sink), out_(exe), path_(path), alg_(alg), total_(total), cb_(cb) {
        unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        maxPending_ = std::min<size_t>(hw, 4);
        buf_.reserve(kChunkSize);
    }

    void Write(const void* data, size_t n) {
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

    void Finish() {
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
    }

    ~PayloadWriter() {
        for (auto& f : pending_) if (f.valid()) f.wait();  // never leave compressor threads running
    }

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

// ===========================================================================
// Tar writer (streams into the payload writer)
// ===========================================================================
static void Octal(char* p, size_t n, ULONGLONG v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%0*llo", (int)(n - 1), v);
    memcpy(p, tmp, n - 1);
    p[n - 1] = 0;
}

static void TarHeader(PayloadWriter& w, const std::string& name, ULONGLONG size, ULONGLONG mtime, char type) {
    char h[512] = {};
    memcpy(h, name.data(), std::min<size_t>(name.size(), 100));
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

static void TarAddFile(PayloadWriter& w, const FileItem& f, const BuildCallbacks& cb) {
    std::wstring dest = f.dest;
    std::replace(dest.begin(), dest.end(), L'\\', L'/');
    std::string name = WideToUtf8(dest);
    ULONGLONG ft = ((ULONGLONG)f.mtime.dwHighDateTime << 32) | f.mtime.dwLowDateTime;
    ULONGLONG mtime = ft > 116444736000000000ull ? (ft - 116444736000000000ull) / 10000000ull : 0;
    bool ascii = std::all_of(name.begin(), name.end(), [](char c) { return (unsigned char)c < 0x80; });
    bool bigSize = f.size >= 077777777777ull;
    if (name.size() > 100 || !ascii || bigSize) {
        std::string pax;
        if (name.size() > 100 || !ascii) pax += PaxRecord("path", name);
        if (bigSize) pax += PaxRecord("size", std::to_string(f.size));
        TarHeader(w, "PaxHeader", pax.size(), mtime, 'x');
        w.Write(pax.data(), pax.size());
        TarPad(w);
    }
    TarHeader(w, ascii && name.size() <= 100 ? name : std::string("file"), f.size, mtime, '0');

    Handle in(CreateFileW(f.src.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!in.ok()) Fail(L"Cannot read \"%s\": %s", f.src.c_str(), ErrText(GetLastError()).c_str());
    std::vector<BYTE> buf(4u << 20);
    ULONGLONG left = f.size;
    while (left) {
        if (cb.cancel && *cb.cancel) throw BuildError{L"Build cancelled."};
        DWORD want = (DWORD)std::min<ULONGLONG>(left, buf.size()), got = 0;
        if (!ReadFile(in.h, buf.data(), want, &got, nullptr))
            Fail(L"Cannot read \"%s\": %s", f.src.c_str(), ErrText(GetLastError()).c_str());
        if (!got) Fail(L"\"%s\" changed size while it was being packed", f.src.c_str());
        w.Write(buf.data(), got);
        left -= got;
    }
    TarPad(w);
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

static void WriteResources(const std::wstring& exe, const std::vector<NewRes>& add) {
    std::vector<ExistingRes> old;  // the stub's own manifest, version info and icons
    HMODULE m = LoadLibraryExW(exe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!m) Fail(L"Cannot open \"%s\": %s", exe.c_str(), ErrText(GetLastError()).c_str());
    for (LPCWSTR t : {RT_MANIFEST, RT_VERSION, RT_ICON, RT_GROUP_ICON})
        EnumResourceNamesW(m, t, CollectNamesForDelete, (LONG_PTR)&old);
    FreeLibrary(m);

    for (int attempt = 0;; ++attempt) {
        HANDLE h = BeginUpdateResourceW(exe.c_str(), FALSE);
        if (!h) Fail(L"Cannot update \"%s\": %s", exe.c_str(), ErrText(GetLastError()).c_str());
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
        Sleep(300);  // antivirus scanners briefly lock freshly written executables
    }
}

// webUi: the runtime with the WebView2 web UI (STUB); otherwise the smaller
// classic-only runtime (STUBLITE), which contains no WebView2 code.
static void WriteStub(const std::wstring& path, bool webUi) {
    HRSRC r = FindResourceW(nullptr, webUi ? L"STUB" : L"STUBLITE", RT_RCDATA);
    if (!r) Fail(L"The installer runtime is missing from this program");
    const BYTE* stub = (const BYTE*)LockResource(LoadResource(nullptr, r));
    Handle h(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
    if (!h.ok()) Fail(L"Cannot create \"%s\": %s", path.c_str(), ErrText(GetLastError()).c_str());
    WriteAll(h.h, stub, SizeofResource(nullptr, r), path);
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
    std::wstring priv = Lower(p.Get(L"PrivilegesRequired", L"lowest"));
    if (priv != L"lowest" && priv != L"admin") Fail(L"%s: PrivilegesRequired must be \"lowest\" or \"admin\"", at(L"PrivilegesRequired").c_str());
    bool admin = priv == L"admin";

    std::wstring comp = Lower(p.Get(L"Compression", L"lzms"));
    DWORD alg;
    if (comp == L"lzms") alg = COMPRESS_ALGORITHM_LZMS;
    else if (comp == L"xpress_huff") alg = COMPRESS_ALGORITHM_XPRESS_HUFF;
    else if (comp == L"xpress") alg = COMPRESS_ALGORITHM_XPRESS;
    else if (comp == L"mszip") alg = COMPRESS_ALGORITHM_MSZIP;
    else if (comp == L"none") alg = 0;
    else Fail(L"%s: Compression must be lzms, xpress_huff, xpress, mszip or none", at(L"Compression").c_str());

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
    for (auto* key : {L"Uninstaller", L"CreateUninstallRegKey", L"AllowChangeDir", L"UseCustomUI", L"CustomUIFallback"}) {
        std::wstring v = Lower(p.Get(key, L"yes"));
        if (v != L"yes" && v != L"no" && v != L"true" && v != L"false" && v != L"1" && v != L"0")
            Fail(L"%s: %s must be yes or no", at(key).c_str(), key);
    }

    cfg.values[L"AppName"] = appName;
    cfg.values[L"AppVersion"] = appVersion;
    cfg.values[L"AppPublisher"] = p.Get(L"AppPublisher");
    cfg.values[L"DefaultDirName"] = DefaultDirName(p);
    cfg.values[L"Admin"] = admin ? L"yes" : L"no";
    cfg.values[L"Uninstaller"] = p.Get(L"Uninstaller", L"yes");
    cfg.values[L"CreateUninstallRegKey"] = p.Get(L"CreateUninstallRegKey", L"yes");
    cfg.values[L"AppId"] = appId;
    cfg.values[L"AppURL"] = p.Get(L"AppURL");
    if (!cfg.GetBool(L"Uninstaller", true) && cfg.GetBool(L"CreateUninstallRegKey", true))
        log(L"Note: the Apps list entry needs the uninstaller, so it will not be created (Uninstaller=no)");
    cfg.values[L"AllowChangeDir"] = p.Get(L"AllowChangeDir", L"yes");
    cfg.values[L"CustomUIFallback"] = p.Get(L"CustomUIFallback", L"yes");
    if (!color.empty()) cfg.values[L"WizardColor"] = color;

    std::wstring output = outputOverride.empty() ? OutputPath(p) : FullPath(L"", outputOverride);
    std::wstring outLeafName = output.substr(output.find_last_of(L'\\') + 1);
    size_t outDot = outLeafName.find_last_of(L'.');
    std::wstring sliceBase = outDot == std::wstring::npos ? outLeafName : outLeafName.substr(0, outDot);
    std::wstring slicePrefix = ParentDir(output) + L"\\" + sliceBase;
    cfg.values[L"SliceBaseName"] = sliceBase;

    // ---- [Run] / [UninstallRun] / [Shortcuts] ------------------------------
    for (auto& r : p.run) {
        std::wstring w = Where(r.line, L"[Run]", r.file);
        if (Trim(r.file).empty()) Fail(L"%s: Filename is required", w.c_str());
        CheckFlags(r.flags, w, {L"postinstall", L"unchecked", L"nowait", L"hidewindow", L"skipifsilent",
                                L"runascurrentuser", L"runasoriginaluser"});
        cfg.run.push_back(r);
    }
    for (auto& r : p.uninstallRun) {
        std::wstring w = Where(r.line, L"[UninstallRun]", r.file);
        if (Trim(r.file).empty()) Fail(L"%s: Filename is required", w.c_str());
        CheckFlags(r.flags, w, {L"nowait", L"hidewindow"});
        cfg.uninstallRun.push_back(r);
    }
    for (auto s : p.shortcuts) {
        std::wstring w = Where(s.line, L"[Shortcuts]", s.name);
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
    std::vector<FileItem> files = CollectFiles(p);
    ULONGLONG filesSize = 0;
    for (auto& f : files) filesSize += f.size;

    std::set<std::wstring> packaged;
    for (auto& f : files) packaged.insert(Lower(L"{app}\\" + f.dest));
    auto checkTarget = [&](const std::wstring& t, const wchar_t* what) {
        if (IStartsWith(t, L"{app}\\") && !packaged.count(Lower(t)))
            log(std::wstring(L"Warning: ") + what + L" target \"" + t + L"\" is not one of the installed files");
    };
    for (auto& r : cfg.run) checkTarget(r.file, L"[Run]");
    for (auto& s : cfg.shortcuts) checkTarget(s.target, L"[Shortcuts]");

    // ---- Resources --------------------------------------------------------
    std::vector<NewRes> res;
    auto configRes = [](const Config& c) {
        std::wstring t = L"\xFEFF" + c.Serialize();  // BOM: decoded as UTF-16 by the stub
        return NewRes{RT_RCDATA, kResConfig, std::vector<BYTE>((BYTE*)t.data(), (BYTE*)t.data() + t.size() * sizeof(wchar_t))};
    };
    res.push_back(configRes(cfg));
    for (auto [key, name] : {std::pair{L"LicenseFile", kResLicense}, std::pair{L"InfoBeforeFile", kResInfo}}) {
        std::wstring f = p.Get(key);
        if (f.empty()) continue;
        std::vector<BYTE> d;
        if (!ReadAll(ResolvePath(p, f), d)) Fail(L"%s: cannot read \"%s\"", at(key).c_str(), f.c_str());
        if (d.empty()) Fail(L"%s: \"%s\" is empty", at(key).c_str(), f.c_str());
        res.push_back({RT_RCDATA, name, d});
    }
    // Optional web UIs: every file under the folder, served by the stub at https://setup.local/.
    // CustomUI is packed into the installer, UninstallCustomUI into uninstall.exe.
    auto packWebUi = [&](const wchar_t* key, const wchar_t* what) -> std::vector<BYTE> {
        std::wstring uiDir = ResolvePath(p, p.Get(key));
        while (uiDir.size() > 3 && uiDir.back() == L'\\') uiDir.pop_back();
        if (!IsDir(uiDir)) Fail(L"%s: %s web UI folder not found: %s", at(key).c_str(), what, uiDir.c_str());
        std::vector<FileItem> uiFiles;
        CollectDir(uiDir, L"*", L"", true, uiFiles);
        bool hasIndex = false;
        for (auto& f : uiFiles) hasIndex |= IEquals(f.dest, L"index.html");
        if (!hasIndex) Fail(L"%s: the %s web UI folder must contain index.html: %s", at(key).c_str(), what, uiDir.c_str());
        std::vector<BYTE> blob, data;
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
        DWORD uiAlg = alg;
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
    if (installerWeb) res.push_back({RT_RCDATA, kResWebUi, packWebUi(L"CustomUI", L"Installer")});
    std::vector<BYTE> uninstallUi;
    if (webEnabled && !p.Get(L"UninstallCustomUI").empty()) {
        if (!cfg.GetBool(L"Uninstaller", true)) log(L"Note: UninstallCustomUI is ignored because Uninstaller=no");
        else uninstallUi = packWebUi(L"UninstallCustomUI", L"Uninstaller");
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

    // The uninstaller: the stub with this product's config (in uninstall mode),
    // icon, manifest and version info, but no payload or wizard texts.
    if (cfg.GetBool(L"Uninstaller", true)) {
        log(L"Creating uninstaller");
        TempFile un{output + L".uninst.tmp"};
        WriteStub(un.path, !uninstallUi.empty());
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
        std::vector<NewRes> unRes = {configRes(unCfg)};
        if (!uninstallUi.empty()) unRes.push_back({RT_RCDATA, kResWebUi, uninstallUi});
        for (auto& r : res)
            if (r.type != RT_RCDATA && r.type != RT_VERSION) unRes.push_back(r);
        auto unStrings = strings;
        unStrings[1].second = appName + L" Uninstaller";
        unStrings[4].second = L"uninstall.exe";
        unRes.push_back({RT_VERSION, L"#1", BuildVersionInfo(appVersion, unStrings)});
        WriteResources(un.path, unRes);
        std::vector<BYTE> bytes;
        if (!ReadAll(un.path, bytes)) Fail(L"Cannot read \"%s\"", un.path.c_str());
        res.push_back({RT_RCDATA, kResUninstaller, bytes});
    }

    // ---- Installer executable + appended payload ---------------------------
    TempFile tmp{output + L".tmp"};
    WriteStub(tmp.path, installerWeb);
    if (!installerWeb) log(L"Installer runtime: classic UI only (no WebView2)");
    WriteResources(tmp.path, res);

    // Remove slice files left over from an earlier build of this installer.
    for (int i = 1;; ++i) {
        std::wstring stale = slicePrefix + L"-" + std::to_wstring(i) + L".bin";
        if (GetFileAttributesW(stale.c_str()) == INVALID_FILE_ATTRIBUTES) break;
        if (!DeleteFileW(stale.c_str())) Fail(L"Cannot delete old data file \"%s\": %s", stale.c_str(), ErrText(GetLastError()).c_str());
    }

    log(L"Compressing " + std::to_wstring(files.size()) + L" file(s), " + FormatSize(filesSize) + L" (" + comp + L")");
    ULONGLONG payloadSize;
    std::vector<std::wstring> sliceFiles;
    {
        Handle out(CreateFileW(tmp.path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!out.ok()) Fail(L"Cannot open \"%s\": %s", tmp.path.c_str(), ErrText(GetLastError()).c_str());
        LARGE_INTEGER zero = {}, end;
        SetFilePointerEx(out.h, zero, &end, FILE_END);
        ULONGLONG total = filesSize + files.size() * 1536ull + 1024;
        DataSink sink(out.h, tmp.path, (ULONGLONG)end.QuadPart, slicePrefix, sliceSize);
        {
            PayloadWriter w(sink, out.h, tmp.path, alg, total, cb);
            for (auto& f : files) {
                log(L"   " + f.dest + L"   " + FormatSize(f.size));
                TarAddFile(w, f, cb);
            }
            w.Zeros(1024);  // tar end-of-archive marker
            w.Finish();
        }
        payloadSize = sink.Written();
        sliceFiles = sink.Files();
        out.Close();
        if (!MoveFileExW(tmp.path.c_str(), output.c_str(), MOVEFILE_REPLACE_EXISTING))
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
