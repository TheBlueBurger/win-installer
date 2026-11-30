// Definitions shared by SetupBuilder (builder.cpp) and the installer stub (stub.cpp).
#pragma once
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

namespace sp {

// ---------------------------------------------------------------------------
// Payload layout. The compressed chunks are appended to the installer
// executable after the PE image (so they are never mapped into memory),
// followed by the chunk table and a fixed-size footer:
//
//   [PE image][chunk 0][chunk 1]...[ChunkInfo table][pad to 8][PayloadFooter]
//   [optional Authenticode certificate table appended by signtool]
//
// Windows refuses to start an .exe of 4 GiB or more, so larger payloads
// (or any payload when DiskSliceSize is set) are written to slice files next
// to the installer instead: "<name>-1.bin", "<name>-2.bin", ... The chunk
// table and footer always stay in the .exe; chunk offsets are then offsets
// into the concatenation of the slice files.
//
// Concatenating the decompressed chunks yields a tar stream.
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct PayloadFooter {
    char magic[8];         // "SPKFOOT5" (kFooterMagic)
    uint32_t algorithm;    // 0 = stored, kAlgLzma2, otherwise COMPRESS_ALGORITHM_*
    uint32_t chunkCount;
    uint64_t rawSize;      // total size of the tar stream
    uint64_t dataOffset;   // file offset of the first chunk in the .exe (0 when sliced)
    uint64_t tableOffset;  // file offset of ChunkInfo[chunkCount] in the .exe
    uint32_t sliceCount;   // 0 = data is inside the .exe
    uint32_t reserved;
    uint64_t sliceSize;    // bytes per slice file (the last one may be shorter)
};
struct ChunkInfo {
    uint32_t compSize;
    uint32_t rawSize;
    uint32_t stored;       // 1 = chunk kept uncompressed (did not shrink)
    // SHA-256 of the chunk's bytes as stored in the file. The table is inside the .exe, so a signature
    // on the .exe also protects slice files (which it does not cover itself).
    uint8_t sha256[32];
};
#pragma pack(pop)
static_assert(sizeof(PayloadFooter) % 8 == 0, "footer must keep 8-byte alignment for signing");

constexpr char kFooterMagic[8] = {'S', 'P', 'K', 'F', 'O', 'O', 'T', '5'};

// PayloadFooter::algorithm for Compression=lzma2. The other values are the
// Windows Compression API's COMPRESS_ALGORITHM_* (2-5) or 0 (stored).
// With LZMA2 the payload is NOT chunked: the whole tar stream is one LZMA2
// stream (preceded by its one-byte dictionary-size property), so the
// dictionary can see across the whole archive. The ChunkInfo table then
// describes verification blocks: consecutive pieces of the compressed data
// (kChunkSize each, the last one shorter) with rawSize 0, each checked against
// its SHA-256 before it is fed to the decoder.
constexpr uint32_t kAlgLzma2 = 0x4C32;  // "L2"

// The payload's chunk table and footer are bound to the installer's PE image:
// the stub has a 48-byte block in a data section, kBindMarker followed by 32
// zero bytes, and after writing the payload the builder puts the SHA-256 of
// the chunk table and footer (as written) there. The stub reads the block from
// its mapped image, which is what Windows (and an Authenticode signature)
// vouches for, so a payload swapped in on disk after the setup has started, or
// appended to another copy of the stub, does not match.
constexpr char kBindMarker[16] = {'S', 'B', '.', 'P', 'A', 'Y', 'L', 'O', 'A', 'D', '.', 'B', 'I', 'N', 'D', '1'};

// SHA-256 of a buffer (Windows 10 and later: no algorithm handle to open).
inline bool Sha256(const void* p, size_t n, uint8_t out[32]) {
    return n <= 0xFFFFFFFFu && BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)p, (ULONG)n, out, 32) == 0;
}
constexpr uint64_t kMaxExeSize = 0xFFFFFFFFull;          // Windows will not start a 4 GiB .exe
constexpr uint64_t kExeReserve = 16ull << 20;             // room for chunk table, footer and a signature
constexpr uint64_t kDefaultSliceSize = 2048ull << 20;     // 2 GiB slice files by default
constexpr uint32_t kChunkSize = 64u << 20;
constexpr WORD kResLang = MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL);
constexpr const wchar_t* kResConfig = L"CONFIG";
constexpr const wchar_t* kResLicense = L"LICENSE";
constexpr const wchar_t* kResInfo = L"INFO";
constexpr const wchar_t* kResUninstaller = L"UNINST";  // prebuilt uninstall.exe (stub without payload)
constexpr const wchar_t* kResWebUi = L"WEBUI";         // optional custom HTML user interface

// WEBUI resource: UiHeader followed by the (compressed) file blob. The raw blob
// is a sequence of { uint32 pathBytes, uint32 dataBytes, UTF-8 path using '/',
// data } records.
#pragma pack(push, 1)
struct UiHeader {
    char magic[4];       // "SPUI"
    uint32_t algorithm;  // 0 = stored, otherwise COMPRESS_ALGORITHM_*
    uint64_t rawSize;
};
#pragma pack(pop)
constexpr char kUiMagic[4] = {'S', 'P', 'U', 'I'};
constexpr uint64_t kMaxUiSize = 256ull << 20;

// CONFIG, LICENSE and INFO resources: either the raw text, or (when that is
// smaller) a UiHeader with this magic followed by the compressed text.
constexpr char kTextMagic[4] = {'S', 'P', 'T', 'X'};
constexpr uint64_t kMaxTextSize = 64ull << 20;
constexpr wchar_t kSep = L'\x1F';

// ---------------------------------------------------------------------------
// String helpers
// ---------------------------------------------------------------------------
inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Decodes UTF-16LE (with BOM), UTF-8 (with or without BOM) or ANSI text.
inline std::wstring DecodeText(const BYTE* d, size_t n) {
    if (n >= 2 && d[0] == 0xFF && d[1] == 0xFE) {
        std::wstring w((n - 2) / 2, L'\0');
        memcpy(w.data(), d + 2, w.size() * sizeof(wchar_t));
        return w;
    }
    if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) { d += 3; n -= 3; }
    if (!n) return {};
    UINT cp = CP_UTF8;
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (LPCCH)d, (int)n, nullptr, 0);
    if (len <= 0) {
        cp = CP_ACP;
        len = MultiByteToWideChar(CP_ACP, 0, (LPCCH)d, (int)n, nullptr, 0);
    }
    std::wstring w(len, L'\0');
    MultiByteToWideChar(cp, 0, (LPCCH)d, (int)n, w.data(), len);
    return w;
}

inline std::wstring Trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

inline std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

inline bool IEquals(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

inline bool IStartsWith(const std::wstring& s, const std::wstring& prefix) {
    return s.size() >= prefix.size() && _wcsnicmp(s.c_str(), prefix.c_str(), prefix.size()) == 0;
}

inline std::vector<std::wstring> Split(const std::wstring& s, wchar_t sep) {
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;) {
        size_t p = s.find(sep, start);
        out.push_back(s.substr(start, p == std::wstring::npos ? std::wstring::npos : p - start));
        if (p == std::wstring::npos) break;
        start = p + 1;
    }
    return out;
}

inline std::vector<std::wstring> Words(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (iswspace(c)) { if (!cur.empty()) out.push_back(cur), cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

inline bool HasFlag(const std::wstring& flags, const wchar_t* flag) {
    for (auto& w : Words(flags)) if (IEquals(w, flag)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Setup configuration (serialized into the CONFIG resource)
// ---------------------------------------------------------------------------
// `components` (on entries below) lists component names separated by spaces:
// the entry applies when any of them is selected. Empty = always.
struct RunEntry {
    std::wstring file, params, workDir, desc, flags, check, components;
    int line = 0;  // project file line (builder diagnostics only)
};

struct ShortcutEntry {
    std::wstring name, location, target, params, workDir, icon, desc, flags, check, components;
    int line = 0;
};

// [Registry]: root is HKCU, HKLM or HKA (HKLM for all-users installs, else HKCU).
struct RegistryEntry {
    std::wstring root, subkey, type, name, data, flags, check, components;
    int line = 0;
};

// [Associations]: a file extension (ext = ".myext") or a URL protocol
// (protocol = "myapp"), opened with target + params.
struct AssocEntry {
    std::wstring ext, protocol, progId, desc, target, params, icon, check, components;
    int line = 0;
};

// [UninstallDelete]: extra files or folders the uninstaller removes, such as
// logs or caches the app created. type: files, filesandordirs or dirifempty.
struct UninstallDeleteEntry {
    std::wstring type, name, check, components;
    int line = 0;
};

// Why an [UninstallDelete] Name is not allowed, or "" if it is. The builder and
// the uninstaller both check it, so a project can never make the uninstaller
// delete a whole profile folder (or whatever folder the user installed into):
// the path starts with {app} or a data folder constant, then names a folder or
// file below it without wildcards, has no "..", no part that Windows would
// trim (ending in a dot or space), and wildcards only in its last part.
inline std::wstring UninstallDeleteError(const std::wstring& type, const std::wstring& name) {
    if (type != L"files" && type != L"filesandordirs" && type != L"dirifempty")
        return L"Type must be files, filesandordirs or dirifempty";
    static const wchar_t* const roots[] = {L"{app}", L"{localappdata}", L"{appdata}", L"{commonappdata}", L"{autoappdata}", L"{userdocs}"};
    std::wstring n = name;
    for (auto& c : n) if (c == L'/') c = L'\\';
    const wchar_t* root = nullptr;
    for (auto* r : roots)
        if (IStartsWith(n, std::wstring(r) + L"\\")) root = r;
    if (!root) return L"Name must start with {app}, {localappdata}, {appdata}, {commonappdata}, {autoappdata} or {userdocs}, followed by \\";
    std::wstring rest = n.substr(wcslen(root) + 1);
    std::vector<std::wstring> parts;
    for (auto& p : Split(rest, L'\\')) parts.push_back(p);
    if (parts.empty() || parts[0].empty()) return L"Name must name a file or folder below " + std::wstring(root);
    for (size_t i = 0; i < parts.size(); ++i) {
        const std::wstring& p = parts[i];
        if (p.empty() || p == L"." || p == L"..") return L"Name cannot contain empty parts, \".\" or \"..\"";
        if (p.back() == L'.' || p.back() == L' ') return L"A part of Name cannot end with a dot or a space: \"" + p + L"\"";
        if (p.find_first_of(L"{}:\"<>|") != std::wstring::npos) return L"Name contains a character that is not allowed: " + p;
        bool wild = p.find_first_of(L"*?") != std::wstring::npos;
        if (wild && (i + 1 < parts.size() || type == L"dirifempty")) return L"Wildcards (* ?) are only allowed in the last part, and not with dirifempty";
        if (wild && i == 0)
            return IEquals(root, L"{app}") ? L"Name a folder inside {app} first, e.g. {app}\\logs\\* ({app} is the folder the user chose)"
                                           : L"Name the app's own folder first, e.g. " + std::wstring(root) + L"\\MyApp\\*";
    }
    return L"";
}

// Per-file options from [Files] (dest is the path inside the payload, e.g.
// "data\x.txt" or "{appdata}\MyApp\x.txt").
struct FileRule {
    std::wstring dest, flags, check, components;
};

// [Components]: optional or required parts the user can choose.
// flags: "fixed" (always installed), "unchecked" (off by default).
// size: bytes of the files that belong to it (filled in by the builder).
struct ComponentEntry {
    std::wstring name, desc, flags, size;
    int line = 0;
};

// Files installed as hard links to one another (HardLinks=yes), grouped by which
// components the copies belong to. members: one entry per copy, separated by
// '|'; each entry is that copy's component list (empty = always installed).
// size: total bytes of one copy of every file in the group. The files take
// space once however many of the copies are installed.
struct SharedEntry {
    std::wstring size, members;
};

struct Config {
    std::map<std::wstring, std::wstring> values;
    std::vector<SharedEntry> shared;
    std::vector<RunEntry> run, uninstallRun;
    std::vector<ShortcutEntry> shortcuts;
    std::vector<RegistryEntry> registry;
    std::vector<AssocEntry> assocs;
    std::vector<UninstallDeleteEntry> uninstallDelete;
    std::vector<FileRule> fileRules;
    std::vector<ComponentEntry> components;

    std::wstring Get(const std::wstring& key, const std::wstring& def = L"") const {
        auto it = values.find(key);
        return it == values.end() ? def : it->second;
    }
    bool GetBool(const std::wstring& key, bool def = false) const {
        auto it = values.find(key);
        if (it == values.end()) return def;
        std::wstring v = Lower(it->second);
        return v == L"yes" || v == L"true" || v == L"1";
    }

    std::wstring Serialize() const {
        std::wstring s;
        auto line = [&](const wchar_t* tag, std::initializer_list<const std::wstring*> fields) {
            s += tag;
            for (auto* f : fields) { s += kSep; s += *f; }
            s += L'\n';
        };
        for (auto& [k, v] : values) line(L"V", {&k, &v});
        for (auto& r : run) line(L"R", {&r.file, &r.params, &r.workDir, &r.desc, &r.flags, &r.check, &r.components});
        for (auto& r : uninstallRun) line(L"U", {&r.file, &r.params, &r.workDir, &r.desc, &r.flags, &r.check, &r.components});
        for (auto& c : shortcuts)
            line(L"S", {&c.name, &c.location, &c.target, &c.params, &c.workDir, &c.icon, &c.desc, &c.flags, &c.check, &c.components});
        for (auto& r : registry) line(L"G", {&r.root, &r.subkey, &r.type, &r.name, &r.data, &r.flags, &r.check, &r.components});
        for (auto& a : assocs)
            line(L"A", {&a.ext, &a.protocol, &a.progId, &a.desc, &a.target, &a.params, &a.icon, &a.check, &a.components});
        for (auto& d : uninstallDelete) line(L"D", {&d.type, &d.name, &d.check, &d.components});
        for (auto& f : fileRules) line(L"X", {&f.dest, &f.flags, &f.check, &f.components});
        for (auto& c : components) line(L"C", {&c.name, &c.desc, &c.flags, &c.size});
        for (auto& h : shared) line(L"H", {&h.size, &h.members});
        return s;
    }

    void Deserialize(const std::wstring& text) {
        for (auto& ln : Split(text, L'\n')) {
            auto f = Split(ln, kSep);
            if (f.empty()) continue;
            f.resize(12);
            if (f[0] == L"V") values[f[1]] = f[2];
            else if (f[0] == L"R") run.push_back({f[1], f[2], f[3], f[4], f[5], f[6], f[7]});
            else if (f[0] == L"U") uninstallRun.push_back({f[1], f[2], f[3], f[4], f[5], f[6], f[7]});
            else if (f[0] == L"S") shortcuts.push_back({f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10]});
            else if (f[0] == L"G") registry.push_back({f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]});
            else if (f[0] == L"A") assocs.push_back({f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9]});
            else if (f[0] == L"D") uninstallDelete.push_back({f[1], f[2], f[3], f[4]});
            else if (f[0] == L"X") fileRules.push_back({f[1], f[2], f[3], f[4]});
            else if (f[0] == L"C") components.push_back({f[1], f[2], f[3], f[4]});
            else if (f[0] == L"H") shared.push_back({f[1], f[2]});
        }
    }
};

}  // namespace sp
