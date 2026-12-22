// condition.h - "Check:" expressions shared by SetupBuilder (validation) and the
// installer runtime (evaluation).
//
//   expr   := term ("or" term)*
//   term   := factor ("and" factor)*
//   factor := "not" factor | "(" expr ")" | name [ "(" args ")" ]
//
// Arguments are separated by commas; surrounding quotes are optional and
// removed. Every call is evaluated (no short-circuiting), so validation sees
// all of them. Functions have no side effects.
#pragma once
#include "common.h"
#include <functional>

namespace sp {

struct CondFunc {
    const wchar_t* name;
    int args;
};

// The functions Check expressions may call, and how many arguments each takes.
inline const CondFunc kCondFuncs[] = {
    {L"fileexists", 1},         // fileexists({sys}\vcruntime140_1.dll)
    {L"direxists", 1},          // direxists({commonappdata}\MyApp)
    {L"regkeyexists", 1},       // regkeyexists(HKLM\SOFTWARE\Vendor\Product)
    {L"regvalueexists", 2},     // regvalueexists(HKCU\Software\Vendor, Setting)
    {L"regdwordatleast", 3},    // regdwordatleast(HKLM\...\Runtimes\x64, Installed, 1)
    {L"fileversionatleast", 2}, // fileversionatleast({sys}\vcruntime140.dll, 14.40)
    {L"minversion", 1},         // minversion(10.0.22000): Windows 11 or later
    {L"isadmin", 0},            // setup runs with administrator rights
    {L"allusers", 0},           // installing for all users
    {L"currentuser", 0},        // installing for the current user only
    {L"silent", 0},             // silent install (/S)
    {L"component", 1},          // component(langde): that [Components] entry is selected
};

// Calls fn(name, args) for each function. fn returns 1 (true), 0 (false) or
// -1 (error, with err set). The result is 1, 0 or -1.
using CondFn = std::function<int(const std::wstring& name, const std::vector<std::wstring>& args, std::wstring& err)>;

class CondParser {
public:
    CondParser(const std::wstring& s, const CondFn& fn, std::wstring& err) : s_(s), fn_(fn), err_(err) {}

    int Run() {
        int r = Expr();
        if (r < 0) return -1;
        Skip();
        if (i_ < s_.size()) return Error(L"unexpected \"" + s_.substr(i_) + L"\"");
        return r;
    }

private:
    const std::wstring& s_;
    const CondFn& fn_;
    std::wstring& err_;
    size_t i_ = 0;

    int Error(const std::wstring& m) {
        if (err_.empty()) err_ = m;
        return -1;
    }
    void Skip() {
        while (i_ < s_.size() && iswspace(s_[i_])) ++i_;
    }
    std::wstring PeekWord() {
        Skip();
        size_t j = i_;
        while (j < s_.size() && (iswalnum(s_[j]) || s_[j] == L'_')) ++j;
        return Lower(s_.substr(i_, j - i_));
    }
    int Expr() {
        int r = Term();
        while (r >= 0 && PeekWord() == L"or") {
            i_ += 2;
            int b = Term();
            r = b < 0 ? -1 : (r || b);
        }
        return r;
    }
    int Term() {
        int r = Factor();
        while (r >= 0 && PeekWord() == L"and") {
            i_ += 3;
            int b = Factor();
            r = b < 0 ? -1 : (r && b);
        }
        return r;
    }
    int Factor() {
        Skip();
        if (i_ >= s_.size()) return Error(L"the expression ends too early");
        if (s_[i_] == L'(') {
            ++i_;
            int r = Expr();
            Skip();
            if (r < 0) return -1;
            if (i_ >= s_.size() || s_[i_] != L')') return Error(L"missing \")\"");
            ++i_;
            return r;
        }
        std::wstring w = PeekWord();
        if (w.empty()) return Error(L"expected a function name at \"" + s_.substr(i_) + L"\"");
        if (w == L"not") {
            i_ += 3;
            int r = Factor();
            return r < 0 ? -1 : !r;
        }
        i_ += w.size();
        std::vector<std::wstring> args;
        Skip();
        if (i_ < s_.size() && s_[i_] == L'(') {
            // Commas and parentheses inside quotes belong to the argument, and
            // unquoted parentheses must balance: fileexists({pf32}\App (x86)\a.exe).
            std::wstring cur;
            bool quoted = false, closed = false, any = false;
            int depth = 0;
            auto push = [&]() {
                std::wstring t = Trim(cur);
                if (t.size() >= 2 && t.front() == L'"' && t.back() == L'"') t = t.substr(1, t.size() - 2);
                args.push_back(t);
                cur.clear();
            };
            for (++i_; i_ < s_.size(); ++i_) {
                wchar_t ch = s_[i_];
                if (ch == L'"') quoted = !quoted;
                else if (!quoted && ch == L'(') ++depth;
                else if (!quoted && ch == L')') {
                    if (depth == 0) { closed = true; ++i_; break; }
                    --depth;
                } else if (!quoted && ch == L',' && depth == 0) { push(); any = true; continue; }
                cur += ch;
            }
            if (!closed) return Error(L"missing \")\" after " + w);
            if (any || !Trim(cur).empty()) push();
        }
        const CondFunc* f = nullptr;
        for (auto& c : kCondFuncs)
            if (w == c.name) f = &c;
        if (!f) return Error(L"unknown function \"" + w + L"\"");
        if ((int)args.size() != f->args)
            return Error(w + L" takes " + std::to_wstring(f->args) + L" argument" + (f->args == 1 ? L"" : L"s"));
        std::wstring e;
        int r = fn_(w, args, e);
        if (r < 0) return Error(e.empty() ? w + L": invalid arguments" : e);
        return r;
    }
};

inline int EvalCondition(const std::wstring& expr, const CondFn& fn, std::wstring& err) {
    if (Trim(expr).empty()) return 1;
    return CondParser(expr, fn, err).Run();
}

// "HKLM\Software\X" -> root + subkey + registry view. HKLM32/HKCU32 select the
// 32-bit view. Returns false for an unknown root.
inline bool ParseRegPath(const std::wstring& path, HKEY& root, std::wstring& sub, REGSAM& view) {
    size_t s = path.find(L'\\');
    std::wstring r = Lower(Trim(s == std::wstring::npos ? path : path.substr(0, s)));
    sub = s == std::wstring::npos ? L"" : path.substr(s + 1);
    view = KEY_WOW64_64KEY;
    if (r.size() > 2 && r.substr(r.size() - 2) == L"32") {
        view = KEY_WOW64_32KEY;
        r.resize(r.size() - 2);
    }
    if (r == L"hklm" || r == L"hkey_local_machine") root = HKEY_LOCAL_MACHINE;
    else if (r == L"hkcu" || r == L"hkey_current_user") root = HKEY_CURRENT_USER;
    else if (r == L"hkcr" || r == L"hkey_classes_root") root = HKEY_CLASSES_ROOT;
    else return false;
    return true;
}

// Keys (below HKCU or HKLM) that belong to Windows or hold the settings of many
// programs. The uninstaller never deletes one of them as a whole, and the
// builder warns about uninsdeletekey on them. Only these exact keys: a key of
// the app's own below them ("Software\MyApp") is not in the list.
inline bool IsSharedRegKey(const std::wstring& subkey) {
    std::vector<std::wstring> parts;
    for (auto& p : Split(Lower(subkey), L'\\')) if (!p.empty()) parts.push_back(p);
    std::wstring key;
    for (size_t i = 0; i < parts.size(); ++i) {
        // The 32-bit view: Software\WOW6432Node\X counts as Software\X.
        if (parts[i] == L"wow6432node" && i > 0 && i + 1 < parts.size()) continue;
        key += (key.empty() ? L"" : L"\\") + parts[i];
    }
    if (key.empty()) return true;  // the root itself
    static const wchar_t* const kShared[] = {
        L"software", L"software\\wow6432node", L"software\\classes", L"software\\classes\\wow6432node",
        L"software\\classes\\*", L"software\\classes\\*\\shell", L"software\\classes\\*\\shellex",
        L"software\\classes\\*\\shellex\\contextmenuhandlers", L"software\\classes\\allfilesystemobjects",
        L"software\\classes\\appid", L"software\\classes\\applications", L"software\\classes\\clsid",
        L"software\\classes\\directory", L"software\\classes\\directory\\background",
        L"software\\classes\\directory\\background\\shell", L"software\\classes\\directory\\shell",
        L"software\\classes\\directory\\shellex", L"software\\classes\\drive", L"software\\classes\\drive\\shell",
        L"software\\classes\\folder", L"software\\classes\\folder\\shell", L"software\\classes\\interface",
        L"software\\classes\\local settings", L"software\\classes\\mime", L"software\\classes\\protocols",
        L"software\\classes\\systemfileassociations", L"software\\classes\\typelib",
        L"software\\clients", L"software\\clients\\startmenuinternet", L"software\\microsoft",
        L"software\\microsoft\\internet explorer", L"software\\microsoft\\office",
        L"software\\microsoft\\windows", L"software\\microsoft\\windows\\currentversion",
        L"software\\microsoft\\windows\\currentversion\\app paths", L"software\\microsoft\\windows\\currentversion\\explorer",
        L"software\\microsoft\\windows\\currentversion\\policies", L"software\\microsoft\\windows\\currentversion\\run",
        L"software\\microsoft\\windows\\currentversion\\runonce", L"software\\microsoft\\windows\\currentversion\\uninstall",
        L"software\\microsoft\\windows nt", L"software\\microsoft\\windows nt\\currentversion",
        L"software\\policies", L"software\\policies\\microsoft", L"software\\registeredapplications",
        L"appevents", L"console", L"control panel", L"environment", L"eudc", L"keyboard layout", L"network", L"printers",
        L"system", L"volatile environment", L"hardware", L"sam", L"security",
        L"system\\currentcontrolset", L"system\\currentcontrolset\\control", L"system\\currentcontrolset\\enum",
        L"system\\currentcontrolset\\services", L"system\\currentcontrolset\\services\\eventlog",
        L"system\\currentcontrolset\\services\\eventlog\\application"};
    for (auto* s : kShared) if (key == s) return true;
    return false;
}

// A number as the builder accepts it: decimal, or hexadecimal with "0x". A
// leading zero is decimal ("010" is 10, not octal 8).
inline unsigned long long ParseNumber(const std::wstring& text) {
    std::wstring s = Trim(text);
    if (s.size() > 2 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) return _wcstoui64(s.c_str() + 2, nullptr, 16);
    return _wcstoui64(s.c_str(), nullptr, 10);
}

// "10.0.22000" -> {10, 0, 22000, 0}. Returns false if it is not 1-4 numbers.
inline bool ParseVersion(const std::wstring& v, DWORD out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    auto parts = Split(Trim(v), L'.');
    if (parts.empty() || parts.size() > 4) return false;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (parts[i].empty() || parts[i].find_first_not_of(L"0123456789") != std::wstring::npos || parts[i].size() > 9) return false;
        out[i] = (DWORD)wcstoul(parts[i].c_str(), nullptr, 10);
    }
    return true;
}

inline int CompareVersion(const DWORD a[4], const DWORD b[4]) {
    for (int i = 0; i < 4; ++i)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

// "2.6.1", "v2.6", "2.6.1 beta 3" -> the leading version numbers.
inline bool LeadingVersion(std::wstring s, DWORD v[4]) {
    s = Trim(s);
    if (!s.empty() && (s[0] == L'v' || s[0] == L'V')) s.erase(0, 1);
    size_t n = 0;
    while (n < s.size() && (iswdigit(s[n]) || s[n] == L'.')) ++n;
    s.resize(n);
    while (!s.empty() && s.back() == L'.') s.pop_back();
    return ParseVersion(s, v);
}

}  // namespace sp
