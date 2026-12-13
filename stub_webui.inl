// stub_webui.inl - optional HTML/CSS/JS user interface hosted in WebView2.
// Included by stub.cpp; shares its globals (g, cfg, g_st, ...) and helpers.
//
// The page is served from the WEBUI resource at https://setup.local/ and talks
// to setup through window.setup (see docs/webui.md). All install logic is the same
// code the native wizard uses.

using Microsoft::WRL::Callback;

// ===========================================================================
// Minimal JSON (messages from the page are small and trusted-shape-checked)
// ===========================================================================
struct JValue {
    enum Kind { kNull, kBool, kNum, kStr, kArr, kObj } t = kNull;
    bool b = false;
    double n = 0;
    std::wstring s;
    std::vector<JValue> a;
    std::vector<std::pair<std::wstring, JValue>> o;

    const JValue& operator[](const wchar_t* key) const {
        static const JValue none;
        if (t == kObj)
            for (auto& kv : o) if (kv.first == key) return kv.second;
        return none;
    }
    std::wstring Text(const std::wstring& def = L"") const { return t == kStr ? s : def; }
};

class JParser {
public:
    explicit JParser(const std::wstring& s) : p_(s.c_str()), e_(s.c_str() + s.size()) {}
    bool Parse(JValue& v) {
        if (!Value(v, 0)) return false;
        Ws();
        return p_ == e_;
    }

private:
    void Ws() { while (p_ < e_ && iswspace(*p_)) ++p_; }
    bool Lit(const wchar_t* w) {
        size_t n = wcslen(w);
        if ((size_t)(e_ - p_) < n || wcsncmp(p_, w, n) != 0) return false;
        p_ += n;
        return true;
    }
    bool String(std::wstring& out) {
        if (p_ >= e_ || *p_ != L'"') return false;
        ++p_;
        while (p_ < e_) {
            wchar_t c = *p_++;
            if (c == L'"') return true;
            if (c != L'\\') { out += c; continue; }
            if (p_ >= e_) return false;
            switch (wchar_t esc = *p_++) {
            case L'"': case L'\\': case L'/': out += esc; break;
            case L'b': out += L'\b'; break;
            case L'f': out += L'\f'; break;
            case L'n': out += L'\n'; break;
            case L'r': out += L'\r'; break;
            case L't': out += L'\t'; break;
            case L'u': {
                if (e_ - p_ < 4) return false;
                unsigned v = 0;
                for (int i = 0; i < 4; ++i) {
                    wchar_t h = *p_++;
                    v <<= 4;
                    if (h >= L'0' && h <= L'9') v |= h - L'0';
                    else if (h >= L'a' && h <= L'f') v |= h - L'a' + 10;
                    else if (h >= L'A' && h <= L'F') v |= h - L'A' + 10;
                    else return false;
                }
                out += (wchar_t)v;
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool Value(JValue& v, int depth) {
        if (depth > 64) return false;
        Ws();
        if (p_ >= e_) return false;
        wchar_t c = *p_;
        if (c == L'{' || c == L'[') {
            bool obj = c == L'{';
            wchar_t close = obj ? L'}' : L']';
            ++p_;
            v.t = obj ? JValue::kObj : JValue::kArr;
            Ws();
            if (p_ < e_ && *p_ == close) { ++p_; return true; }
            for (;;) {
                JValue item;
                std::wstring key;
                if (obj) {
                    Ws();
                    if (!String(key)) return false;
                    Ws();
                    if (p_ >= e_ || *p_ != L':') return false;
                    ++p_;
                }
                if (!Value(item, depth + 1)) return false;
                if (obj) v.o.emplace_back(std::move(key), std::move(item));
                else v.a.push_back(std::move(item));
                Ws();
                if (p_ >= e_) return false;
                if (*p_ == L',') { ++p_; continue; }
                if (*p_ == close) { ++p_; return true; }
                return false;
            }
        }
        if (c == L'"') { v.t = JValue::kStr; return String(v.s); }
        if (Lit(L"true")) { v.t = JValue::kBool; v.b = true; return true; }
        if (Lit(L"false")) { v.t = JValue::kBool; return true; }
        if (Lit(L"null")) return true;
        wchar_t* end = nullptr;
        v.n = wcstod(p_, &end);
        if (end == p_ || end > e_) return false;
        p_ = end;
        v.t = JValue::kNum;
        return true;
    }
    const wchar_t* p_;
    const wchar_t* e_;
};

static std::wstring JStr(const std::wstring& s) {
    std::wstring r = L"\"";
    for (wchar_t c : s) {
        switch (c) {
        case L'"': r += L"\\\""; break;
        case L'\\': r += L"\\\\"; break;
        case L'\n': r += L"\\n"; break;
        case L'\r': r += L"\\r"; break;
        case L'\t': r += L"\\t"; break;
        default:
            if (c < 0x20 || c == 0x2028 || c == 0x2029) {
                wchar_t b[8];
                swprintf_s(b, L"\\u%04x", (unsigned)c);
                r += b;
            } else {
                r += c;
            }
        }
    }
    return r + L"\"";
}
static std::wstring JBool(bool b) { return b ? L"true" : L"false"; }

// "a b" -> ["a","b"]
static std::wstring JsonNames(const std::wstring& list) {
    std::wstring r = L"[";
    for (auto& n : Words(list)) r += (r.size() > 1 ? L"," : L"") + JStr(n);
    return r + L"]";
}

// ===========================================================================
// State
// ===========================================================================
enum { WM_APP_WEBCMD = WM_APP + 20, WM_APP_WEBCLOSE, WM_APP_WEBFAIL, WM_APP_WEBREPLY, WM_APP_WEBSWITCHED, WM_APP_WEBEXIT };
enum { kLoadTimer = 1, kIdleTimer = 2 };
static const ULONGLONG kHiddenIdleMs = 120000;  // a hidden page that does nothing for this long is given up
static const wchar_t kWebOrigin[] = L"https://setup.local/";
static const wchar_t kWebView2Download[] = L"https://go.microsoft.com/fwlink/p/?LinkId=2124703";

static struct {
    HWND wnd = nullptr;
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> ctrl;
    ComPtr<ICoreWebView2> web;
    std::map<std::wstring, std::vector<BYTE>> files;  // lower-case path -> contents
    std::wstring userDataDir, failReason;
    bool failed = false, shown = false, devTools = false, uninstallMode = false;
    bool done = false, cancelled = false, closePending = false, closeRequestPending = false;
    bool hidden = false;     // started by /S or /P: no window until the page calls setup.show()
    bool visible = false, wantShow = false;
    bool finishing = false;
    bool switching = false;  // an elevated copy has been asked for or is running (setup.switchScope)
    int pendingExec = 0, exitCode = -1;  // exitCode: from setup.close({ exitCode }) or the elevated copy
    ULONGLONG lastCommand = 0;
} gw;

struct WebCmd {
    std::wstring id;  // JSON number text, empty for fire-and-forget messages
    std::wstring cmd;
    JValue args;
};

// ===========================================================================
// Runtime detection and UI files
// ===========================================================================
static bool WebView2Available(std::wstring& version) {
    LPWSTR v = nullptr;
    HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &v);
    bool ok = SUCCEEDED(hr) && v && *v;
    if (v) { version = v; CoTaskMemFree(v); }
    return ok;
}

static bool HasWebUi() {
    const BYTE* d; DWORD n;
    return GetRes(kResWebUi, d, n);
}

static bool LoadWebUiFiles() {
    const BYTE* d; DWORD n;
    if (!GetRes(kResWebUi, d, n) || n < sizeof(UiHeader)) return false;
    const UiHeader* h = (const UiHeader*)d;
    if (memcmp(h->magic, kUiMagic, 4) != 0 || h->rawSize > kMaxUiSize) return false;
    std::vector<BYTE> raw;
    if (h->algorithm) {
        DECOMPRESSOR_HANDLE dh = nullptr;
        if (!CreateDecompressor(h->algorithm, nullptr, &dh)) return false;
        raw.resize((size_t)h->rawSize);
        SIZE_T got = 0;
        bool ok = Decompress(dh, d + sizeof(UiHeader), n - sizeof(UiHeader), raw.data(), raw.size(), &got) && got == raw.size();
        CloseDecompressor(dh);
        if (!ok) return false;
    } else {
        raw.assign(d + sizeof(UiHeader), d + n);
    }
    size_t pos = 0;
    while (pos + 8 <= raw.size()) {
        uint32_t pathLen, dataLen;
        memcpy(&pathLen, raw.data() + pos, 4);
        memcpy(&dataLen, raw.data() + pos + 4, 4);
        pos += 8;
        if ((ULONGLONG)pos + pathLen + dataLen > raw.size()) return false;
        std::wstring path = Lower(Utf8ToWide(std::string((const char*)raw.data() + pos, pathLen)));
        pos += pathLen;
        gw.files[path].assign(raw.begin() + pos, raw.begin() + pos + dataLen);
        pos += dataLen;
    }
    return gw.files.count(L"index.html") > 0;
}

static const wchar_t* MimeType(const std::wstring& path) {
    static const struct { const wchar_t* ext; const wchar_t* mime; } kTypes[] = {
        {L".html", L"text/html; charset=utf-8"}, {L".htm", L"text/html; charset=utf-8"},
        {L".css", L"text/css; charset=utf-8"}, {L".js", L"text/javascript; charset=utf-8"},
        {L".mjs", L"text/javascript; charset=utf-8"}, {L".json", L"application/json"},
        {L".svg", L"image/svg+xml"}, {L".png", L"image/png"}, {L".jpg", L"image/jpeg"}, {L".jpeg", L"image/jpeg"},
        {L".gif", L"image/gif"}, {L".webp", L"image/webp"}, {L".avif", L"image/avif"}, {L".ico", L"image/x-icon"},
        {L".woff", L"font/woff"}, {L".woff2", L"font/woff2"}, {L".ttf", L"font/ttf"}, {L".otf", L"font/otf"},
        {L".txt", L"text/plain; charset=utf-8"}, {L".mp4", L"video/mp4"}, {L".webm", L"video/webm"},
        {L".mp3", L"audio/mpeg"}, {L".wav", L"audio/wav"}, {L".wasm", L"application/wasm"}};
    for (auto& t : kTypes) {
        size_t n = wcslen(t.ext);
        if (path.size() > n && path.compare(path.size() - n, n, t.ext) == 0) return t.mime;
    }
    return L"application/octet-stream";
}

// "https://setup.local/img/a%20b.png?x" -> "img/a b.png"
static std::wstring RequestPath(const std::wstring& uri) {
    if (!IStartsWith(uri, kWebOrigin)) return L"";
    std::wstring rest = uri.substr(wcslen(kWebOrigin));
    rest = rest.substr(0, rest.find_first_of(L"?#"));
    std::string bytes;
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == L'%' && i + 2 < rest.size() && iswxdigit(rest[i + 1]) && iswxdigit(rest[i + 2])) {
            bytes += (char)wcstoul(rest.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            bytes += WideToUtf8(std::wstring(1, rest[i]));
        }
    }
    std::wstring p = Utf8ToWide(bytes);
    if (p.empty() || p.back() == L'/') p += L"index.html";
    return Lower(p);
}

// Plain-text version of an RTF document (for pages that do not render RTF).
static std::wstring RtfToText(const BYTE* d, DWORD n) {
    HWND h = CreateWindowExW(0, MSFTEDIT_CLASS, L"", ES_MULTILINE, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g.inst, nullptr);
    if (!h) return L"";
    StreamCtx ctx = {d, n};
    EDITSTREAM es = {(DWORD_PTR)&ctx, 0, StreamIn};
    SendMessageW(h, EM_STREAMIN, SF_RTF, (LPARAM)&es);
    GETTEXTLENGTHEX gl = {GTL_DEFAULT | GTL_USECRLF, 1200};
    LRESULT len = SendMessageW(h, EM_GETTEXTLENGTHEX, (WPARAM)&gl, 0);
    std::wstring text((size_t)len + 1, L'\0');
    GETTEXTEX gt = {(DWORD)((len + 1) * sizeof(wchar_t)), GT_USECRLF, 1200, nullptr, nullptr};
    SendMessageW(h, EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)text.data());
    DestroyWindow(h);
    text.resize(wcslen(text.c_str()));
    std::wstring out;
    for (size_t i = 0; i < text.size(); ++i) if (text[i] != L'\r') out += text[i];
    return out;
}

// ===========================================================================
// Data handed to the page as setup.info
// ===========================================================================
static std::wstring TextDocJson(const wchar_t* res) {
    std::vector<BYTE> buf;
    if (!GetTextRes(res, buf) || buf.empty()) return L"null";
    const BYTE* d = buf.data();
    DWORD n = (DWORD)buf.size();
    if (n >= 5 && memcmp(d, "{\\rtf", 5) == 0)
        return L"{\"format\":\"rtf\",\"text\":" + JStr(RtfToText(d, n)) + L",\"rtf\":" + JStr(DecodeText(d, n)) + L"}";
    return L"{\"format\":\"text\",\"text\":" + JStr(DecodeText(d, n)) + L"}";
}

static std::wstring InfoJson() {
    std::wstring s = L"{";
    auto kv = [&](const wchar_t* k, const std::wstring& v) {
        if (s.size() > 1) s += L",";
        s += JStr(k) + L":" + v;
    };
    wchar_t color[8];
    swprintf_s(color, L"#%02X%02X%02X", GetRValue(g.wizColor), GetGValue(g.wizColor), GetBValue(g.wizColor));
    // 3: info.installed, done.canRetry. 4: show, switchScope, close({ exitCode }), exec asUser,
    // info.unattended, update, canSwitchScope, preferredScope and state.
    kv(L"apiVersion", L"4");
    kv(L"mode", gw.uninstallMode ? L"\"uninstall\"" : L"\"install\"");
    kv(L"appName", JStr(g.appName));
    kv(L"appVersion", JStr(g.appVersion));
    kv(L"publisher", JStr(cfg.Get(L"AppPublisher")));
    kv(L"url", JStr(cfg.Get(L"AppURL")));
    kv(L"installDir", JStr(g.installDir));
    kv(L"defaultDir", JStr(ExpandConstants(cfg.Get(L"DefaultDirName"))));
    // The existing installation (from its Settings > Apps entry), so a page can
    // say "Update" or "Reinstall". "relation" compares the leading version numbers.
    if (!gw.uninstallMode && !g.prevDir.empty()) {
        DWORD have[4], mine[4];
        std::wstring rel = L"null";
        if (LeadingVersion(g.prevVersion, have) && LeadingVersion(g.appVersion, mine)) {
            int c = CompareVersion(mine, have);
            rel = c > 0 ? L"\"upgrade\"" : c < 0 ? L"\"downgrade\"" : L"\"same\"";
        }
        kv(L"installed", L"{\"dir\":" + JStr(g.prevDir) + L",\"version\":" +
                             (g.prevVersion.empty() ? L"null" : JStr(g.prevVersion)) + L",\"relation\":" + rel + L"}");
    } else {
        kv(L"installed", L"null");
    }
    kv(L"requiredBytes", std::to_wstring(g.requiredBytes));
    kv(L"requiredText", JStr(FormatSize(g.requiredBytes)));
    kv(L"allowChangeDir", JBool(cfg.GetBool(L"AllowChangeDir", true)));
    kv(L"admin", JBool(g.admin));
    kv(L"scope", g.admin ? L"\"global\"" : L"\"user\"");
    kv(L"elevated", JBool(g.elevated));
    kv(L"canSwitchScope", JBool(g.canSwitchScope && !gw.uninstallMode));
    kv(L"preferredScope", cfg.Get(L"Scope") == L"preferglobal" || cfg.Get(L"Scope") == L"global" ? L"\"global\"" : L"\"user\"");
    kv(L"unattended", !gw.hidden ? L"null" : g.passive ? L"\"passive\"" : L"\"silent\"");
    kv(L"update", JBool(g.updateOnly));
    kv(L"state", g.pageState.empty() ? L"null" : JStr(g.pageState));  // parsed by the setup API
    kv(L"uninstaller", JBool(cfg.GetBool(L"Uninstaller", true)));
    kv(L"appsList", JBool(RegisterInAppsList()));
    kv(L"wizardColor", JStr(color));
    kv(L"license", TextDocJson(kResLicense));
    kv(L"info", TextDocJson(kResInfo));

    std::wstring tasks = L"[";
    for (size_t i = 0; i < cfg.shortcuts.size(); ++i) {
        const ShortcutEntry& sc = cfg.shortcuts[i];
        if (!HasFlag(sc.flags, L"optional")) continue;
        if (tasks.size() > 1) tasks += L",";
        tasks += L"{\"id\":" + std::to_wstring(i) + L",\"text\":" + JStr(StripAmp(ShortcutTaskText(sc))) +
                 L",\"location\":" + JStr(Lower(sc.location)) + L",\"checked\":" + JBool(!HasFlag(sc.flags, L"unchecked")) + L"}";
    }
    kv(L"tasks", tasks + L"]");

    std::wstring shortcuts = L"[";
    for (size_t i = 0; i < cfg.shortcuts.size(); ++i) {
        const ShortcutEntry& sc = cfg.shortcuts[i];
        if (shortcuts.size() > 1) shortcuts += L",";
        shortcuts += L"{\"id\":" + std::to_wstring(i) + L",\"name\":" + JStr(ExpandConstants(sc.name)) + L",\"location\":" +
                     JStr(Lower(sc.location)) + L",\"optional\":" + JBool(HasFlag(sc.flags, L"optional")) + L"}";
    }
    kv(L"shortcuts", shortcuts + L"]");

    std::wstring post = L"[";
    for (size_t i = 0; i < cfg.run.size() && !g.noRun; ++i) {
        const RunEntry& r = cfg.run[i];
        if (!HasFlag(r.flags, L"postinstall")) continue;  // Check: is evaluated after installing (see "done")
        if (post.size() > 1) post += L",";
        post += L"{\"id\":" + std::to_wstring(i) + L",\"text\":" + JStr(StripAmp(RunCheckText(r))) + L",\"checked\":" +
                JBool(!HasFlag(r.flags, L"unchecked")) + L",\"components\":" + JsonNames(r.components) + L"}";
    }
    kv(L"postInstall", post + L"]");

    std::wstring comps = L"[";
    for (auto& c : cfg.components) {
        if (comps.size() > 1) comps += L",";
        ULONGLONG bytes = _wcstoui64(c.size.c_str(), nullptr, 10);
        comps += L"{\"name\":" + JStr(c.name) + L",\"text\":" + JStr(c.desc) + L",\"checked\":" + JBool(ComponentSelected(c.name)) +
                 L",\"installed\":" + JBool(g.compInstalled.count(Lower(c.name)) > 0) +
                 L",\"fixed\":" + JBool(HasFlag(c.flags, L"fixed")) + L",\"size\":" + std::to_wstring(bytes) +
                 L",\"sizeText\":" + JStr(bytes ? FormatSize(bytes) : L"") + L"}";
    }
    kv(L"components", comps + L"]");

    std::wstring shared = L"[";
    for (auto& h : cfg.shared) {
        if (shared.size() > 1) shared += L",";
        shared += L"{\"size\":" + std::to_wstring(_wcstoui64(h.size.c_str(), nullptr, 10)) + L",\"members\":[";
        bool first = true;
        for (auto& m : Split(h.members, L'|')) {
            shared += (first ? L"" : L",") + JsonNames(m);
            first = false;
        }
        shared += L"]}";
    }
    kv(L"shared", shared + L"]");
    kv(L"sharedSavings", std::to_wstring(SharedSavings()));
    return s + L"}";
}

// The window.setup API (injected before any page script runs).
static const wchar_t kWebShim[] = LR"JS(
(() => {
  const wv = window.chrome && window.chrome.webview;
  if (!wv) return;
  const pending = new Map();
  const listeners = Object.create(null);
  let nextId = 1;
  const call = (cmd, args) => new Promise((resolve, reject) => {
    const id = nextId++;
    pending.set(id, { resolve, reject });
    wv.postMessage({ id, cmd, args: args || {} });
  });
  wv.addEventListener('message', (e) => {
    const m = e.data || {};
    if (m.id !== undefined) {
      const p = pending.get(m.id);
      if (p) { pending.delete(m.id); m.error !== undefined ? p.reject(new Error(m.error)) : p.resolve(m.result); }
      return;
    }
    if (!m.event) return;
    if (m.event === 'done' && m.data && Array.isArray(m.data.postInstall)) {
      const keep = new Set(m.data.postInstall);
      for (let i = info.postInstall.length - 1; i >= 0; i--)
        if (!keep.has(info.postInstall[i].id)) info.postInstall.splice(i, 1);
    }
    const ls = listeners[m.event] || [];
    if (ls.length === 0) {
      if (m.event === 'closerequest') wv.postMessage({ cmd: 'defaultClose', args: {} });
      if (m.event === 'done' && m.data && m.data.cancelled) wv.postMessage({ cmd: 'close', args: {} });
      return;
    }
    for (const fn of ls.slice()) { try { fn(m.data); } catch (err) { console.error(err); } }
  });
  const log = (message) => wv.postMessage({ cmd: 'log', args: { message: String(message) } });
  window.addEventListener('error', (e) => log(`error: ${e.message} (${e.filename}:${e.lineno}:${e.colno})`));
  window.addEventListener('unhandledrejection', (e) => log(`unhandled rejection: ${e.reason && e.reason.stack || e.reason}`));
  document.addEventListener('DOMContentLoaded', () => log(`page loaded: ${location.pathname}`));
  const info = window.__setupInfo;
  delete window.__setupInfo;
  try { info.state = info.state === null ? null : JSON.parse(info.state); } catch { info.state = null; }
  Object.defineProperty(window, 'setup', { value: Object.freeze({
    info: Object.freeze(info),
    on(event, fn) {
      (listeners[event] = listeners[event] || []).push(fn);
      return () => { listeners[event] = (listeners[event] || []).filter((f) => f !== fn); };
    },
    browseForFolder: (path) => call('browseForFolder', { path }),
    validateDir: (path) => call('validateDir', { path }),
    install: (options) => call('install', options),
    uninstall: () => call('uninstall'),
    exec: (options) => call('exec', typeof options === 'string' ? { file: options } : options),
    expand: (text) => call('expand', { text }),
    pathExists: (path) => call('pathExists', { path }),
    deletePath: (path, options) => call('deletePath', Object.assign({}, options, { path })),
    readTextFile: (path) => call('readTextFile', { path }),
    writeTextFile: (path, text, options) => call('writeTextFile', Object.assign({}, options, { path, text: String(text) })),
    getRegistryValue: (options) => call('getRegistryValue', options),
    setRegistryValue: (options) => call('setRegistryValue', options),
    cancel: () => call('cancel'),
    finish: (options) => call('finish', options),
    close: (options) => call('close', options),
    show: () => call('show'),
    switchScope: (scope, state) => call('switchScope', { scope, state: state === undefined ? '' : JSON.stringify(state) }),
    openUrl: (url) => call('openUrl', { url }),
    log,
  }) });
})();
)JS";

// ===========================================================================
// Page <-> setup messaging
// ===========================================================================
static void WebPost(const std::wstring& json) {
    if (gw.web) gw.web->PostWebMessageAsJson(json.c_str());
}
static void WebEvent(const wchar_t* name, const std::wstring& data = L"null") {
    WebPost(L"{\"event\":" + JStr(name) + L",\"data\":" + data + L"}");
}
static void WebReply(const WebCmd& c, const std::wstring& result) {
    if (!c.id.empty()) WebPost(L"{\"id\":" + c.id + L",\"result\":" + result + L"}");
}
static void WebFail(const WebCmd& c, const std::wstring& error) {
    if (!c.id.empty()) WebPost(L"{\"id\":" + c.id + L",\"error\":" + JStr(error) + L"}");
}

// ===========================================================================
// setup.exec / expand / pathExists / deletePath
// ===========================================================================
static void DeleteTree(const std::wstring& dir);

struct ExecJob {
    std::wstring id, file, args, cwd;
    bool wait = true, hidden = true, capture = false, elevate = false, asUser = false;
    DWORD timeout = 0;  // ms, 0 = no limit
};

static std::wstring DecodeConsole(const std::string& bytes) {
    if (bytes.empty()) return L"";
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), (int)bytes.size(), nullptr, 0);
    if (n <= 0) { cp = CP_OEMCP; n = MultiByteToWideChar(cp, 0, bytes.data(), (int)bytes.size(), nullptr, 0); }
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, bytes.data(), (int)bytes.size(), w.data(), n);
    std::wstring out;  // normalise CRLF
    for (wchar_t c : w) if (c != L'\r') out += c;
    return out;
}

// A program given without a folder ("tasklist.exe", "notepad") is looked up in
// System32, the Windows folder and the absolute folders of PATH, never in the
// setup's own folder (Downloads) or the current folder, where anyone could
// have put a program of that name. Returns "" if it is not found there.
static std::wstring ResolveProgram(const std::wstring& file) {
    if (file.find_first_of(L"\\/:") != std::wstring::npos) return file;  // a path or a URL
    std::vector<std::wstring> dirs;
    wchar_t buf[MAX_PATH];
    if (GetSystemDirectoryW(buf, MAX_PATH)) dirs.push_back(buf);
    if (GetWindowsDirectoryW(buf, MAX_PATH)) dirs.push_back(buf);
    DWORD n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    std::wstring path(n, L'\0');
    if (n) path.resize(GetEnvironmentVariableW(L"PATH", path.data(), n));
    for (auto& d : Split(path, L';')) {
        std::wstring t = Trim(d);
        if (t.size() >= 3 && iswalpha(t[0]) && t[1] == L':' && t[2] == L'\\') dirs.push_back(t);  // absolute only
    }
    std::vector<std::wstring> names = {file};
    if (file.find(L'.') == std::wstring::npos)
        for (const wchar_t* ext : {L".exe", L".com", L".bat", L".cmd"}) names.push_back(file + ext);
    for (auto& d : dirs)
        for (auto& nm : names) {
            std::wstring p = d + (d.back() == L'\\' ? L"" : L"\\") + nm;
            DWORD a = GetFileAttributesW(p.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return p;
        }
    return L"";
}

static std::wstring RunExecJob(ExecJob j) {
    auto fail = [](const std::wstring& e) { return L"{\"ok\":false,\"error\":" + JStr(e) + L"}"; };
    std::wstring resolved = ResolveProgram(j.file);
    if (resolved.empty()) return fail(L"Unable to run \"" + j.file + L"\": not found in the system folders or PATH. Use a full path.");
    j.file = resolved;
    // Default working directory: the program's folder (not the setup's).
    if (j.cwd.empty() && j.file.find(L'\\') != std::wstring::npos && !IStartsWith(j.file, L"http")) {
        j.cwd = ParentDir(j.file);
        if (!j.cwd.empty() && j.cwd.back() == L':') j.cwd += L'\\';
    }
    Log(L"Web UI exec: \"" + j.file + L"\" " + j.args);
    if (j.capture) {
        if (j.elevate) return fail(L"capture cannot be combined with elevate");
        SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &sa, 0)) return fail(ErrText(GetLastError()));
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        STARTUPINFOW si = {sizeof(si)};
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.hStdOutput = si.hStdError = wr;
        si.hStdInput = nul;
        si.wShowWindow = (WORD)(j.hidden ? SW_HIDE : SW_SHOWNORMAL);
        std::wstring cmd = L"\"" + j.file + L"\"" + (j.args.empty() ? L"" : L" " + j.args);
        PROCESS_INFORMATION pi = {};
        // Only the pipe and NUL are inherited, never other handles of setup
        // (such as the uninstaller's result pipe).
        HANDLE inherit[2] = {wr, nul};
        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<BYTE> attrBuf(attrSize);
        auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
        bool listOk = nul != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                      UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
        STARTUPINFOEXW six = {};
        six.StartupInfo = si;
        six.StartupInfo.cb = sizeof(six);
        six.lpAttributeList = attrs;
        BOOL started = listOk && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                                (j.hidden ? CREATE_NO_WINDOW : 0) | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                                j.cwd.empty() ? nullptr : j.cwd.c_str(), &six.StartupInfo, &pi);
        DWORD startErr = listOk ? GetLastError() : ERROR_INVALID_HANDLE;
        if (listOk) DeleteProcThreadAttributeList(attrs);
        CloseHandle(wr);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        if (!started) { CloseHandle(rd); return fail(L"Unable to run \"" + j.file + L"\": " + ErrText(startErr)); }
        std::string out;
        char buf[65536];
        bool timedOut = false;
        ULONGLONG start = GetTickCount64();
        for (;;) {
            DWORD avail = 0, got = 0;
            bool pipeOk = PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) != 0;
            if (pipeOk && avail) {
                if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr)) break;
                if (out.size() < (4u << 20)) out.append(buf, got);
                continue;
            }
            if (!pipeOk || WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
                while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
                       ReadFile(rd, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) && got)
                    if (out.size() < (4u << 20)) out.append(buf, got);
                if (!pipeOk) WaitForSingleObject(pi.hProcess, j.timeout ? j.timeout : INFINITE);
                break;
            }
            if (j.timeout && GetTickCount64() - start > j.timeout) {
                TerminateProcess(pi.hProcess, 1);
                timedOut = true;
                break;
            }
        }
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(rd);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Log(L"Web UI exec exit code: " + std::to_wstring(code));
        return L"{\"ok\":true,\"exitCode\":" + std::to_wstring((int)code) + L",\"output\":" + JStr(DecodeConsole(out)) +
               L",\"timedOut\":" + JBool(timedOut) + L"}";
    }
    if (j.asUser && g.elevated && HasLimitedToken()) {  // without administrator rights, or not at all
        HANDLE p = StartAsShellUser(j.file, L"\"" + j.file + L"\"" + (j.args.empty() ? L"" : L" " + j.args), j.cwd);
        if (!p) return fail(L"Unable to run \"" + j.file + L"\" without administrator rights: " + ErrText(GetLastError()));
        std::wstring exit = L"null";
        bool timedOut = false;
        DWORD code = 0;
        if (j.wait) {
            timedOut = WaitForSingleObject(p, j.timeout ? j.timeout : INFINITE) == WAIT_TIMEOUT;
            if (!timedOut && GetExitCodeProcess(p, &code)) exit = std::to_wstring((int)code);
        }
        CloseHandle(p);
        return L"{\"ok\":true,\"exitCode\":" + exit + L",\"output\":\"\",\"timedOut\":" + JBool(timedOut) + L"}";
    }
    SHELLEXECUTEINFOW sei = {sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = gw.visible ? gw.wnd : nullptr;
    sei.lpVerb = j.elevate ? L"runas" : nullptr;
    sei.lpFile = j.file.c_str();
    sei.lpParameters = j.args.empty() ? nullptr : j.args.c_str();
    sei.lpDirectory = j.cwd.empty() ? nullptr : j.cwd.c_str();
    sei.nShow = j.hidden ? SW_HIDE : SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return fail(L"Unable to run \"" + j.file + L"\": " + ErrText(GetLastError()));
    std::wstring exit = L"null";
    bool timedOut = false;
    if (sei.hProcess) {
        if (j.wait) {
            timedOut = WaitForSingleObject(sei.hProcess, j.timeout ? j.timeout : INFINITE) == WAIT_TIMEOUT;
            DWORD code = 0;
            if (!timedOut && GetExitCodeProcess(sei.hProcess, &code)) exit = std::to_wstring((int)code);
        }
        CloseHandle(sei.hProcess);
    }
    return L"{\"ok\":true,\"exitCode\":" + exit + L",\"output\":\"\",\"timedOut\":" + JBool(timedOut) + L"}";
}

static DWORD WINAPI ExecThread(LPVOID p) {
    ExecJob* j = (ExecJob*)p;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    auto* reply = new std::pair<std::wstring, std::wstring>(j->id, RunExecJob(*j));
    CoUninitialize();
    delete j;
    if (!PostMessageW(gw.wnd, WM_APP_WEBREPLY, 1, (LPARAM)reply)) delete reply;
    return 0;
}

// setup.switchScope("global", state): starts this setup again with administrator
// rights for all users, and the page there gets `state` as setup.info.state.
// Once it runs, this window disappears; it waits and passes on the exit code.
// When the user declines the UAC prompt, the page just goes on.
struct SwitchJob { std::wstring id, params; };

static DWORD WINAPI SwitchThread(LPVOID p) {
    SwitchJob* j = (SwitchJob*)p;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW sei = {sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = gw.visible ? gw.wnd : nullptr;
    sei.lpVerb = L"runas";
    sei.lpFile = g.exePath.c_str();
    sei.lpParameters = j->params.c_str();
    sei.lpDirectory = g.exeDir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        DWORD e = GetLastError();
        Log(L"Not restarted with administrator rights: " + ErrText(e));
        auto* reply = new std::pair<std::wstring, std::wstring>(
            j->id, L"{\"ok\":false,\"declined\":" + JBool(e == ERROR_CANCELLED) + L",\"error\":" + JStr(ErrText(e)) + L"}");
        if (!PostMessageW(gw.wnd, WM_APP_WEBREPLY, 2, (LPARAM)reply)) delete reply;
    } else {
        // This window goes only when the other one is there: hidden sooner, the
        // focus would pass to some other program, and Windows would not let the
        // new window take it back. A silent copy may never show one.
        DWORD pid = GetProcessId(sei.hProcess);
        for (int i = 0; i < 100 && WaitForSingleObject(sei.hProcess, 100) == WAIT_TIMEOUT; ++i) {
            AllowSetForegroundWindow(pid);  // ends with the next input, so repeated
            if (HasVisibleWindow(pid)) break;
        }
        PostMessageW(gw.wnd, WM_APP_WEBSWITCHED, 0, 0);
        WaitForSingleObject(sei.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
        PostMessageW(gw.wnd, WM_APP_WEBEXIT, code, 0);
    }
    CoUninitialize();
    delete j;
    return 0;
}

static void ShowPageWindow() {
    if (gw.visible) return;
    gw.visible = true;
    ShowWindow(gw.wnd, SW_SHOWNORMAL);
    // The control was created while the window was hidden; tell it it is visible now.
    RECT rc;
    GetClientRect(gw.wnd, &rc);
    gw.ctrl->put_Bounds(rc);
    gw.ctrl->put_IsVisible(FALSE);
    gw.ctrl->put_IsVisible(TRUE);
    if (!TakeForeground(gw.wnd)) {
        // Windows keeps the focus where the user is working. At least put the
        // window on top once, and flash its taskbar button.
        SetWindowPos(gw.wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(gw.wnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        FLASHWINFO fw = {sizeof(fw), gw.wnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&fw);
        Log(L"Web UI: the window could not take the focus");
    }
    gw.ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

static std::wstring NormalizePath(const std::wstring& p) {
    wchar_t full[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), ARRAYSIZE(full), full, nullptr);
    std::wstring r = n && n < ARRAYSIZE(full) ? full : p;
    while (r.size() > 3 && r.back() == L'\\') r.pop_back();
    return r;
}

// deletePath refuses drive roots and well-known system/user folders.
static bool IsProtectedPath(const std::wstring& path) {
    // Device paths (\\?\C:\Windows, \\.\C:\Windows) would get past the
    // comparisons below, which use normal paths: refuse them.
    if (IStartsWith(path, L"\\\\?\\") || IStartsWith(path, L"\\\\.\\") || IStartsWith(path, L"\\??\\")) return true;
    if (path.size() <= 3 || !(path.size() > 2 && path[1] == L':' && path[2] == L'\\') && path.rfind(L"\\\\", 0) != 0) return true;
    static const KNOWNFOLDERID* kIds[] = {
        &FOLDERID_Windows, &FOLDERID_System, &FOLDERID_SystemX86, &FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86,
        &FOLDERID_ProgramFilesCommon, &FOLDERID_ProgramData, &FOLDERID_UserProfiles, &FOLDERID_Profile,
        &FOLDERID_Desktop, &FOLDERID_PublicDesktop, &FOLDERID_Documents, &FOLDERID_Downloads, &FOLDERID_RoamingAppData,
        &FOLDERID_LocalAppData, &FOLDERID_LocalAppDataLow, &FOLDERID_UserProgramFiles, &FOLDERID_Programs,
        &FOLDERID_CommonPrograms, &FOLDERID_StartMenu, &FOLDERID_CommonStartMenu, &FOLDERID_Startup,
        &FOLDERID_CommonStartup, &FOLDERID_Pictures, &FOLDERID_Music, &FOLDERID_Videos, &FOLDERID_Public};
    for (auto* id : kIds) {
        std::wstring k = KnownFolder(*id);
        if (!k.empty() && IEquals(NormalizePath(k), path)) return true;
    }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    return IEquals(NormalizePath(tmp), path);
}

// ---- setup.readTextFile / writeTextFile / getRegistryValue / setRegistryValue ----
// Writing is allowed after a successful installation (the "done" event). What
// the page creates is recorded in uninstall.dat (when there is an uninstaller),
// so the uninstaller removes it. W records (files the page wrote) are deleted like F
// records, but an update never treats them as obsolete.
static bool WebMayWrite(const WebCmd& c, const wchar_t* what) {
    if (gw.uninstallMode) { WebFail(c, std::wstring(what) + L" is not available in the uninstaller."); return false; }
    if (!gw.done || !g.success) {
        WebFail(c, std::wstring(what) + L" is available after a successful installation (in the \"done\" event).");
        return false;
    }
    return true;
}

static void RecordInUninstallLog(const LogRecords& add) {
    if (add.empty()) return;
    std::wstring dat = g.installDir + L"\\uninstall.dat", err;
    // Without an uninstaller (Uninstaller=no) there is no uninstall.dat, and
    // creating one would make /UPDATE and the folder check think the app is
    // installed. Nothing removes the page's changes then.
    if (!cfg.GetBool(L"Uninstaller", true) || !Exists(dat)) return;
    LogRecords entries;
    ReadUninstallLog(dat, entries);
    for (auto& r : add) {
        bool have = false;
        for (auto& e : entries) have |= e.first == r.first && IEquals(e.second, r.second);
        if (!have) entries.push_back(r);
    }
    if (!WriteUninstallLog(dat, entries, err)) Log(L"Warning: " + err);
}

// An absolute path after expanding constants, or empty.
static std::wstring WebFilePath(const std::wstring& raw) {
    std::wstring p = ExpandConstants(raw);
    bool absolute = (p.size() > 2 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) || p.rfind(L"\\\\", 0) == 0;
    return absolute ? NormalizePath(p) : L"";
}

// "HKCU", "HKLM" or "HKA" (HKLM for all-users installations, else HKCU).
static bool WebRegRoot(const std::wstring& name, HKEY& root, std::wstring& err) {
    std::wstring n = Lower(Trim(name));
    if (n == L"hkcu" || n == L"hkey_current_user") root = HKEY_CURRENT_USER;
    else if (n == L"hklm" || n == L"hkey_local_machine") root = HKEY_LOCAL_MACHINE;
    else if (n == L"hka") root = g.admin ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    else { err = L"root must be HKCU, HKLM or HKA"; return false; }
    return true;
}

static const wchar_t kExitPrompt[] =
    L"Setup is not complete. If you exit now, the program will not be installed.\n\n"
    L"You may run Setup again at another time to complete the installation.\n\nExit Setup?";

// Used when the page does not handle "closerequest" itself.
static void WebDefaultClose() {
    if (gw.uninstallMode) {  // nothing to undo: close unless removal is running
        if (!g.installing) DestroyWindow(gw.wnd);
        return;
    }
    if (g.installing) {
        if (g_cancel || g_noReturn) return;
        if (MessageBoxW(gw.wnd, kExitPrompt, L"Exit Setup", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
            g_cancel = true;
            gw.closePending = true;
        }
        return;
    }
    if (gw.done || MessageBoxW(gw.wnd, kExitPrompt, L"Exit Setup", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
        DestroyWindow(gw.wnd);
}

static void HandleWebCommand(WebCmd& c) {
    gw.closeRequestPending = false;
    gw.lastCommand = GetTickCount64();
    const std::wstring& cmd = c.cmd;
    if (cmd == L"browseForFolder") {
        std::wstring p = PickInstallFolder(gw.wnd, c.args[L"path"].Text(g.installDir));
        WebReply(c, p.empty() ? L"null" : JStr(p));
    } else if (cmd == L"validateDir") {
        DirCheck d = CheckDir(c.args[L"path"].Text());
        WebReply(c, L"{\"ok\":" + JBool(d.ok) + L",\"dir\":" + JStr(d.dir) + L",\"error\":" + JStr(d.error) +
                        L",\"existsNonEmpty\":" + JBool(d.existsNonEmpty) + L",\"freeBytes\":" + std::to_wstring(d.freeBytes) +
                        L",\"freeText\":" + JStr(d.freeBytes ? FormatSize(d.freeBytes) : L"") +
                        L",\"requiredBytes\":" + std::to_wstring(g.requiredBytes) + L"}");
    } else if (cmd == L"uninstall") {
        if (!gw.uninstallMode) return WebFail(c, L"uninstall() is only available in the uninstaller.");
        if (g.installing || gw.done)  // resolves, like every other failure of uninstall()
            return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(L"Uninstall has already started.") + L"}");
        g.installing = true;
        HANDLE t = CreateThread(nullptr, 0, UninstallThread, nullptr, 0, nullptr);
        if (!t) {
            g.installing = false;
            return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(ErrText(GetLastError())) + L"}");
        }
        CloseHandle(t);
        WebReply(c, L"{\"ok\":true}");
    } else if (cmd == L"exec") {
        ExecJob* j = new ExecJob;
        j->id = c.id;
        j->file = ExpandConstants(c.args[L"file"].Text());
        j->args = ExpandConstants(c.args[L"args"].Text());
        j->cwd = ExpandConstants(c.args[L"cwd"].Text());
        if (c.args[L"wait"].t == JValue::kBool) j->wait = c.args[L"wait"].b;
        if (c.args[L"hidden"].t == JValue::kBool) j->hidden = c.args[L"hidden"].b;
        if (c.args[L"capture"].t == JValue::kBool) j->capture = c.args[L"capture"].b;
        if (c.args[L"elevate"].t == JValue::kBool) j->elevate = c.args[L"elevate"].b;
        if (c.args[L"asUser"].t == JValue::kBool) j->asUser = c.args[L"asUser"].b;
        if (j->asUser && (j->elevate || j->capture)) { delete j; return WebFail(c, L"exec: asUser cannot be combined with elevate or capture"); }
        if (c.args[L"timeout"].t == JValue::kNum && c.args[L"timeout"].n > 0)  // also infinity and NaN, without undefined casts
            j->timeout = c.args[L"timeout"].n < 4294967294.0 ? (DWORD)c.args[L"timeout"].n : INFINITE;
        if (j->file.empty()) { delete j; return WebFail(c, L"exec: 'file' is required"); }
        if (j->elevate && !g.elevated && gw.visible) TakeForeground(gw.wnd);  // or the prompt only blinks in the taskbar
        // Runs on a worker thread so the page stays responsive; replies via WM_APP_WEBREPLY.
        HANDLE t = CreateThread(nullptr, 0, ExecThread, j, 0, nullptr);
        if (!t) { delete j; return WebFail(c, L"exec: " + ErrText(GetLastError())); }
        ++gw.pendingExec;
        CloseHandle(t);
    } else if (cmd == L"expand") {
        WebReply(c, JStr(ExpandConstants(c.args[L"text"].Text())));
    } else if (cmd == L"pathExists") {
        std::wstring p = ExpandConstants(c.args[L"path"].Text());
        DWORD a = p.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(p.c_str());
        WebReply(c, L"{\"exists\":" + JBool(a != INVALID_FILE_ATTRIBUTES) + L",\"isDir\":" +
                        JBool(a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) + L",\"path\":" + JStr(p) + L"}");
    } else if (cmd == L"deletePath") {
        std::wstring raw = ExpandConstants(c.args[L"path"].Text());
        bool absolute = (raw.size() > 2 && iswalpha(raw[0]) && raw[1] == L':' && (raw[2] == L'\\' || raw[2] == L'/')) ||
                        raw.rfind(L"\\\\", 0) == 0;
        if (!absolute) return WebFail(c, L"deletePath needs an absolute path (or one starting with a constant such as {app}): \"" + raw + L"\"");
        std::wstring p = NormalizePath(raw);
        if (IsProtectedPath(p)) return WebFail(c, L"deletePath refuses to delete \"" + p + L"\"");
        DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) return WebReply(c, L"{\"ok\":true,\"existed\":false,\"path\":" + JStr(p) + L"}");
        if (a & FILE_ATTRIBUTE_DIRECTORY) {
            if (c.args[L"recursive"].t == JValue::kBool && c.args[L"recursive"].b) DeleteTree(p);
            else RemoveDirectoryW(p.c_str());
        } else {
            SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(p.c_str());
        }
        bool gone = GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES;
        Log((gone ? L"Web UI deleted: " : L"Web UI could not delete: ") + p);
        WebReply(c, L"{\"ok\":" + JBool(gone) + L",\"existed\":true,\"path\":" + JStr(p) +
                        (gone ? L"" : L",\"error\":" + JStr(L"Some items could not be deleted (in use or access denied).")) + L"}");
    } else if (cmd == L"readTextFile") {
        std::wstring p = WebFilePath(c.args[L"path"].Text());
        if (p.empty()) return WebFail(c, L"readTextFile needs an absolute path (or one starting with a constant such as {app})");
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            bool missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
            return WebReply(c, L"{\"ok\":" + JBool(missing) + L",\"exists\":false,\"text\":null,\"path\":" + JStr(p) +
                                   (missing ? L"" : L",\"error\":" + JStr(ErrText(e))) + L"}");
        }
        LARGE_INTEGER size = {};
        GetFileSizeEx(h, &size);
        if (size.QuadPart > (16 << 20)) { CloseHandle(h); return WebFail(c, L"readTextFile: the file is larger than 16 MB"); }
        std::vector<BYTE> d((size_t)size.QuadPart);
        DWORD got = 0;
        BOOL ok = d.empty() || ReadFile(h, d.data(), (DWORD)d.size(), &got, nullptr);
        CloseHandle(h);
        if (!ok) return WebReply(c, L"{\"ok\":false,\"exists\":true,\"text\":null,\"path\":" + JStr(p) + L",\"error\":" + JStr(ErrText(GetLastError())) + L"}");
        WebReply(c, L"{\"ok\":true,\"exists\":true,\"text\":" + JStr(DecodeText(d.data(), got)) + L",\"path\":" + JStr(p) + L"}");
    } else if (cmd == L"writeTextFile") {
        if (!WebMayWrite(c, L"writeTextFile")) return;
        std::wstring p = WebFilePath(c.args[L"path"].Text());
        if (p.empty()) return WebFail(c, L"writeTextFile needs an absolute path (or one starting with a constant such as {app})");
        if (IsProtectedPath(p) || IEquals(p, g.installDir + L"\\uninstall.dat") || IEquals(p, g.installDir + L"\\uninstall.exe"))
            return WebFail(c, L"writeTextFile refuses to write \"" + p + L"\"");
        if (c.args[L"text"].t != JValue::kStr) return WebFail(c, L"writeTextFile: 'text' must be a string");
        std::wstring enc = Lower(c.args[L"encoding"].Text(L"utf8"));
        if (enc != L"utf8" && enc != L"utf8bom" && enc != L"utf16") return WebFail(c, L"writeTextFile: encoding must be utf8, utf8bom or utf16");
        bool append = c.args[L"append"].t == JValue::kBool && c.args[L"append"].b;
        bool track = !(c.args[L"uninstall"].t == JValue::kBool && !c.args[L"uninstall"].b);
        bool existed = Exists(p);
        std::vector<std::wstring> made;
        DWORD e = 0;
        if (!EnsureDir(ParentDir(p), &made, e))
            return WebReply(c, L"{\"ok\":false,\"path\":" + JStr(p) + L",\"error\":" + JStr(L"Unable to create the folder: " + ErrText(e)) + L"}");
        std::string bytes;
        const std::wstring& text = c.args[L"text"].s;
        bool bom = !(append && existed);  // a byte order mark only at the start of a file
        if (enc == L"utf16") {
            if (bom) bytes = "\xFF\xFE";
            bytes.append((const char*)text.data(), text.size() * sizeof(wchar_t));
        } else {
            if (enc == L"utf8bom" && bom) bytes = "\xEF\xBB\xBF";
            bytes += WideToUtf8(text);
        }
        if (existed) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        HANDLE h = CreateFileW(p.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, 0, nullptr, append ? OPEN_ALWAYS : CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return WebReply(c, L"{\"ok\":false,\"path\":" + JStr(p) + L",\"error\":" + JStr(ErrText(GetLastError())) + L"}");
        DWORD w = 0;
        BOOL ok = bytes.empty() || WriteFile(h, bytes.data(), (DWORD)bytes.size(), &w, nullptr);
        DWORD we = GetLastError();
        CloseHandle(h);
        if (!ok) return WebReply(c, L"{\"ok\":false,\"path\":" + JStr(p) + L",\"error\":" + JStr(ErrText(we)) + L"}");
        Log(L"Web UI wrote: " + p);
        if (track) {  // a file this write created, and the folders it needed, go with the app
            LogRecords add;
            if (!existed) add.push_back({L'W', p});
            for (auto& d : made) add.push_back({L'D', d});
            RecordInUninstallLog(add);
        }
        WebReply(c, L"{\"ok\":true,\"existed\":" + JBool(existed) + L",\"path\":" + JStr(p) + L"}");
    } else if (cmd == L"getRegistryValue") {
        HKEY root;
        std::wstring err, key = ExpandConstants(c.args[L"key"].Text()), name = ExpandConstants(c.args[L"name"].Text());
        if (!WebRegRoot(c.args[L"root"].Text(), root, err)) return WebFail(c, L"getRegistryValue: " + err);
        if (key.empty()) return WebFail(c, L"getRegistryValue: 'key' is required");
        HKEY k;
        LSTATUS s = RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k);
        if (s != ERROR_SUCCESS)
            return WebReply(c, L"{\"ok\":" + JBool(s == ERROR_FILE_NOT_FOUND) + L",\"exists\":false,\"type\":null,\"data\":null" +
                                   (s == ERROR_FILE_NOT_FOUND ? L"" : L",\"error\":" + JStr(ErrText((DWORD)s))) + L"}");
        DWORD type = 0, size = 0;
        s = RegQueryValueExW(k, name.c_str(), nullptr, &type, nullptr, &size);
        std::vector<BYTE> d(size + 4);
        if (s == ERROR_SUCCESS) s = RegQueryValueExW(k, name.c_str(), nullptr, &type, d.data(), &size);
        RegCloseKey(k);
        if (s != ERROR_SUCCESS)
            return WebReply(c, L"{\"ok\":" + JBool(s == ERROR_FILE_NOT_FOUND) + L",\"exists\":false,\"type\":null,\"data\":null" +
                                   (s == ERROR_FILE_NOT_FOUND ? L"" : L",\"error\":" + JStr(ErrText((DWORD)s))) + L"}");
        std::wstring t, v;
        const wchar_t* ws = (const wchar_t*)d.data();
        size_t wn = size / sizeof(wchar_t);
        if (type == REG_SZ || type == REG_EXPAND_SZ) {
            std::wstring str(ws, wn);
            while (!str.empty() && str.back() == L'\0') str.pop_back();
            t = type == REG_SZ ? L"string" : L"expandstring";
            v = JStr(str);
        } else if (type == REG_DWORD && size >= 4) {
            t = L"dword";
            v = std::to_wstring(*(const DWORD*)d.data());
        } else if (type == REG_QWORD && size >= 8) {
            t = L"qword";
            v = std::to_wstring(*(const ULONGLONG*)d.data());
        } else if (type == REG_MULTI_SZ) {
            t = L"multistring";
            v = L"[";
            for (size_t i = 0; i < wn && ws[i];) {
                std::wstring part(ws + i);
                v += (v.size() > 1 ? L"," : L"") + JStr(part);
                i += part.size() + 1;
            }
            v += L"]";
        } else {
            t = L"other";
            v = L"null";
        }
        WebReply(c, L"{\"ok\":true,\"exists\":true,\"type\":" + JStr(t) + L",\"data\":" + v + L"}");
    } else if (cmd == L"setRegistryValue") {
        if (!WebMayWrite(c, L"setRegistryValue")) return;
        HKEY root;
        std::wstring err, key = ExpandConstants(c.args[L"key"].Text()), name = ExpandConstants(c.args[L"name"].Text());
        if (!WebRegRoot(c.args[L"root"].Text(), root, err)) return WebFail(c, L"setRegistryValue: " + err);
        while (!key.empty() && (key.back() == L'\\' || key.front() == L'\\')) key.erase(key.back() == L'\\' ? key.size() - 1 : 0, 1);
        if (key.empty()) return WebFail(c, L"setRegistryValue: 'key' is required");
        if (root == HKEY_LOCAL_MACHINE && !g.admin)
            return WebFail(c, L"setRegistryValue: HKLM needs an installation for all users (use HKA to follow the install scope)");
        std::wstring tn = Lower(c.args[L"type"].Text(L"string"));
        DWORD type = tn == L"string" ? REG_SZ : tn == L"expandstring" ? REG_EXPAND_SZ : tn == L"dword" ? REG_DWORD
                   : tn == L"qword" ? REG_QWORD : tn == L"multistring" ? REG_MULTI_SZ : 0;
        if (!type) return WebFail(c, L"setRegistryValue: type must be string, expandstring, dword, qword or multistring");
        const JValue& dv = c.args[L"data"];
        std::wstring data;
        if (type == REG_MULTI_SZ) {
            if (dv.t != JValue::kArr) return WebFail(c, L"setRegistryValue: a multistring needs 'data' as an array of strings");
            for (auto& part : dv.a) data += (data.empty() ? L"" : L"\x1E") + part.Text();  // SetRegValue's separator
        } else if (dv.t == JValue::kNum) {
            if (!(dv.n >= 0 && dv.n < 18446744073709551616.0) || dv.n != (double)(ULONGLONG)dv.n)  // NaN fails the first test
                return WebFail(c, L"setRegistryValue: numbers must be whole and not negative");
            data = std::to_wstring((ULONGLONG)dv.n);
        } else if (dv.t == JValue::kStr) {
            data = dv.s;
        } else {
            return WebFail(c, L"setRegistryValue: 'data' is required");
        }
        bool track = !(c.args[L"uninstall"].t == JValue::kBool && !c.args[L"uninstall"].b);
        // Which levels of the key are new, so the uninstaller can remove them once empty.
        std::vector<std::wstring> newKeys;
        {
            std::wstring path;
            for (auto& part : Split(key, L'\\')) {
                path += (path.empty() ? L"" : L"\\") + part;
                HKEY t;
                if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &t) == ERROR_SUCCESS) RegCloseKey(t);
                else newKeys.push_back(path);
            }
        }
        HKEY k;
        LSTATUS s = RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
        if (s != ERROR_SUCCESS) return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(ErrText((DWORD)s)) + L"}");
        bool existed = RegQueryValueExW(k, name.c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        bool ok = SetRegValue(k, name, type, data, err);
        RegCloseKey(k);
        if (!ok) return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(err) + L"}");
        std::wstring where = RootName(root) + L"\\" + key;
        Log(L"Web UI registry: " + where + L"\\" + (name.empty() ? L"(Default)" : name));
        if (track) {  // a value or keys this call created go with the app
            LogRecords add;
            if (!existed) add.push_back({L'V', where + L"\x1F" + name});
            for (auto& nk : newKeys) add.push_back({L'E', RootName(root) + L"\\" + nk});
            RecordInUninstallLog(add);
        }
        WebReply(c, L"{\"ok\":true,\"existed\":" + JBool(existed) + L"}");
    } else if (cmd == L"install") {
        if (gw.uninstallMode) return WebFail(c, L"install() is not available in the uninstaller.");
        if (gw.switching) return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(L"Setup is restarting with administrator rights.") + L"}");
        if (g.installing || gw.done)  // resolves, like every other failure of install()
            return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(g.installing ? L"Setup is already installing." : L"Setup has already finished.") + L"}");
        std::wstring path = cfg.GetBool(L"AllowChangeDir", true) ? c.args[L"dir"].Text(g.installDir) : g.installDir;
        DirCheck d = CheckDir(path);
        if (!d.ok) return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(d.error) + L"}");
        g.installDir = d.dir;
        std::vector<bool> sel(cfg.shortcuts.size());
        for (size_t i = 0; i < cfg.shortcuts.size(); ++i)
            sel[i] = !HasFlag(cfg.shortcuts[i].flags, L"optional") || !HasFlag(cfg.shortcuts[i].flags, L"unchecked");
        const JValue& tasks = c.args[L"tasks"];
        if (tasks.t == JValue::kArr) {
            for (size_t i = 0; i < cfg.shortcuts.size(); ++i)
                if (HasFlag(cfg.shortcuts[i].flags, L"optional")) sel[i] = false;
            for (auto& v : tasks.a)
                if (v.t == JValue::kNum && v.n >= 0 && (size_t)v.n < sel.size()) sel[(size_t)v.n] = true;
        }
        const JValue& comps = c.args[L"components"];
        if (comps.t == JValue::kArr) {  // exactly these, plus the required ones
            for (auto& comp : cfg.components) g.compSel[comp.name] = HasFlag(comp.flags, L"fixed");
            for (auto& v : comps.a) {
                std::wstring n = Lower(v.Text(L""));
                if (g.compSel.count(n)) g.compSel[n] = true;
                else return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(L"Unknown component: " + v.Text(L"")) + L"}");
            }
            UpdateRequiredBytes();
        }
        std::wstring err;
        if (!BeginInstall(sel, err)) return WebReply(c, L"{\"ok\":false,\"error\":" + JStr(err) + L"}");
        WebReply(c, L"{\"ok\":true,\"dir\":" + JStr(g.installDir) + L"}");
    } else if (cmd == L"cancel") {
        bool can = g.installing && !g_noReturn;
        if (can) g_cancel = true;
        WebReply(c, L"{\"cancelling\":" + JBool(can) + L"}");
    } else if (cmd == L"finish") {
        if (g.installing) return WebFail(c, L"Installation is still in progress.");
        if (gw.finishing) return WebReply(c, L"true");
        gw.finishing = true;
        std::wstring started;  // the last program, whose window gets the focus
        if (g.success && !g.noRun && !gw.uninstallMode) {
            const JValue& run = c.args[L"run"];
            RunPostInstallWhere([&](size_t i, const RunEntry& r) {
                bool pick = run.t != JValue::kArr && !HasFlag(r.flags, L"unchecked");
                if (run.t == JValue::kArr)
                    for (auto& v : run.a) pick |= v.t == JValue::kNum && v.n >= 0 && (size_t)v.n == i;
                if (pick) started = ExpandConstants(r.file);
                return pick;
            });
        }
        WebReply(c, L"true");
        // The window stays until the program's is there, so that the focus goes
        // from one to the other and not to whatever is behind them.
        bool wait = gw.visible && started.size() > 4 && IEquals(started.substr(started.size() - 4), L".exe");
        HANDLE t = wait ? CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            std::wstring* exe = (std::wstring*)p;
            FocusStartedProgram(*exe, 4000);
            delete exe;
            PostMessageW(gw.wnd, WM_APP_WEBCLOSE, 0, 0);
            return 0;
        }, new std::wstring(started), 0, nullptr) : nullptr;
        if (t) CloseHandle(t);
        else PostMessageW(gw.wnd, WM_APP_WEBCLOSE, 0, 0);
    } else if (cmd == L"close") {
        if (g.installing) return WebFail(c, L"Installation is in progress; call setup.cancel() first.");
        const JValue& code = c.args[L"exitCode"];
        if (code.t == JValue::kNum && code.n >= 0 && code.n <= 65535) gw.exitCode = (int)code.n;
        WebReply(c, L"true");
        PostMessageW(gw.wnd, WM_APP_WEBCLOSE, 0, 0);
    } else if (cmd == L"show") {
        if (!CanShowWindows()) return WebReply(c, L"false");
        if (!gw.visible && !gw.wantShow) {
            Log(L"The page shows its window");
            g.silent = false;  // someone can answer from now on
            if (gw.shown) ShowPageWindow();
            else gw.wantShow = true;  // as soon as the page has loaded
        }
        WebReply(c, L"true");
    } else if (cmd == L"switchScope") {
        if (c.args[L"scope"].Text() != L"global") return WebFail(c, L"switchScope: only \"global\" is supported; setup starts for the current user");
        if (!g.canSwitchScope) return WebFail(c, L"switchScope: the scope cannot be changed (see setup.info.canSwitchScope)");
        if (g.installing || gw.done || gw.switching) return WebReply(c, L"{\"ok\":false,\"declined\":false,\"error\":" + JStr(L"Setup is busy.") + L"}");
        std::wstring state = c.args[L"state"].Text();
        if (WideToUtf8(state).size() > kMaxPageState) return WebFail(c, L"switchScope: state is larger than 4 KB");
        if (!CanShowWindows()) return WebReply(c, L"{\"ok\":false,\"declined\":false,\"error\":" + JStr(L"Nobody can answer the permission prompt.") + L"}");
        SwitchJob* j = new SwitchJob{c.id, std::wstring(PathGetArgsW(GetCommandLineW())) + L" /ALLUSERS"};
        if (!state.empty()) j->params += L" /PAGESTATE=" + EncodePageState(state);
        Log(L"The page chose all users: restarting with administrator rights");
        gw.switching = true;
        if (gw.visible) TakeForeground(gw.wnd);  // or the prompt only blinks in the taskbar
        HANDLE t = CreateThread(nullptr, 0, SwitchThread, j, 0, nullptr);
        if (!t) { gw.switching = false; delete j; return WebFail(c, L"switchScope: " + ErrText(GetLastError())); }
        CloseHandle(t);
    } else if (cmd == L"openUrl") {
        std::wstring url = c.args[L"url"].Text();
        WebReply(c, JBool(OpenLink(url, gw.wnd)));  // http(s) and mailto only, never with administrator rights
    } else if (cmd == L"defaultClose") {
        WebDefaultClose();
    } else if (cmd == L"log") {
        Log(L"Web UI: " + c.args[L"message"].Text().substr(0, 2000));
    } else {
        WebFail(c, L"Unknown command: " + cmd);
    }
}

// ===========================================================================
// WebView2 setup
// ===========================================================================
static void WebFailedToStart(const std::wstring& why) {
    if (gw.shown) return;
    gw.failed = true;
    if (gw.failReason.empty()) gw.failReason = why;
    PostMessageW(gw.wnd, WM_APP_WEBFAIL, 0, 0);
}

static void OpenExternally(const std::wstring& uri) { OpenLink(uri, gw.wnd); }

static void ConfigureWebView(HWND h) {
    ComPtr<ICoreWebView2Settings> s;
    if (SUCCEEDED(gw.web->get_Settings(&s))) {
        s->put_AreDevToolsEnabled(gw.devTools);
        s->put_AreDefaultContextMenusEnabled(gw.devTools);
        s->put_IsStatusBarEnabled(FALSE);
        s->put_IsZoomControlEnabled(FALSE);
        s->put_AreHostObjectsAllowed(FALSE);
        ComPtr<ICoreWebView2Settings3> s3;
        if (SUCCEEDED(s.As(&s3))) s3->put_AreBrowserAcceleratorKeysEnabled(gw.devTools);
        ComPtr<ICoreWebView2Settings4> s4;
        if (SUCCEEDED(s.As(&s4))) { s4->put_IsPasswordAutosaveEnabled(FALSE); s4->put_IsGeneralAutofillEnabled(FALSE); }
        ComPtr<ICoreWebView2Settings6> s6;
        if (SUCCEEDED(s.As(&s6))) s6->put_IsSwipeNavigationEnabled(FALSE);
    }
    ComPtr<ICoreWebView2Controller2> c2;
    if (SUCCEEDED(gw.ctrl.As(&c2))) c2->put_DefaultBackgroundColor({255, 255, 255, 255});
    RECT r;
    GetClientRect(h, &r);
    gw.ctrl->put_Bounds(r);

    // Serve the bundled files from memory.
    gw.web->AddWebResourceRequestedFilter(L"https://setup.local/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    gw.web->add_WebResourceRequested(
        Callback<ICoreWebView2WebResourceRequestedEventHandler>([](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            ComPtr<ICoreWebView2WebResourceRequest> req;
            LPWSTR uri = nullptr;
            if (FAILED(args->get_Request(&req)) || FAILED(req->get_Uri(&uri))) return S_OK;
            std::wstring path = RequestPath(uri);
            CoTaskMemFree(uri);
            auto it = gw.files.find(path);
            ComPtr<ICoreWebView2WebResourceResponse> resp;
            if (it != gw.files.end()) {
                Log(L"Web UI: serving " + path + L" (" + std::to_wstring(it->second.size()) + L" bytes)");
                ComPtr<IStream> stream;
                stream.Attach(SHCreateMemStream(it->second.data(), (UINT)it->second.size()));
                std::wstring headers = std::wstring(L"Content-Type: ") + MimeType(path) + L"\r\nCache-Control: no-store";
                gw.env->CreateWebResourceResponse(stream.Get(), 200, L"OK", headers.c_str(), &resp);
            } else {
                Log(L"Web UI: file not found: " + path);
                gw.env->CreateWebResourceResponse(nullptr, 404, L"Not Found", L"Content-Type: text/plain", &resp);
            }
            if (resp) args->put_Response(resp.Get());
            return S_OK;
        }).Get(),
        nullptr);

    // Messages from window.setup.
    gw.web->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>([](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) {
            LPWSTR source = nullptr, json = nullptr;
            if (FAILED(args->get_Source(&source)) || !source) return S_OK;  // unknown sender: ignore
            bool trusted = IStartsWith(source, kWebOrigin);
            CoTaskMemFree(source);
            if (!trusted) return S_OK;
            if (FAILED(args->get_WebMessageAsJson(&json))) return S_OK;
            JValue msg;
            bool ok = JParser(json).Parse(msg);
            CoTaskMemFree(json);
            if (!ok || msg.t != JValue::kObj) return S_OK;
            WebCmd* c = new WebCmd;
            c->cmd = msg[L"cmd"].Text();
            if (msg[L"id"].t == JValue::kNum) {
                double n = msg[L"id"].n;  // the bridge's ids are small whole numbers; anything else gets 0
                c->id = std::to_wstring(n >= -9.0e15 && n <= 9.0e15 ? (long long)n : 0LL);
            }
            c->args = msg[L"args"];
            // Handle outside the WebView2 callback: commands may show modal dialogs.
            PostMessageW(gw.wnd, WM_APP_WEBCMD, 0, (LPARAM)c);
            return S_OK;
        }).Get(),
        nullptr);

    // Keep the page on setup.local; open other links in the default browser.
    gw.web->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>([](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR uri = nullptr;
            if (SUCCEEDED(args->get_Uri(&uri))) {
                std::wstring u = uri;
                CoTaskMemFree(uri);
                if (!IStartsWith(u, kWebOrigin)) {
                    args->put_Cancel(TRUE);
                    OpenExternally(u);
                }
            }
            return S_OK;
        }).Get(),
        nullptr);
    // Frames may show only setup's own pages (and blank or srcdoc ones), so
    // other content cannot be framed in next to the page.
    gw.web->add_FrameNavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>([](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR uri = nullptr;
            if (SUCCEEDED(args->get_Uri(&uri))) {
                std::wstring u = uri;
                CoTaskMemFree(uri);
                if (!IStartsWith(u, kWebOrigin) && !IEquals(u, L"about:blank") && !IEquals(u, L"about:srcdoc")) {
                    Log(L"Web UI: blocked a frame navigating to " + u);
                    args->put_Cancel(TRUE);
                }
            }
            return S_OK;
        }).Get(),
        nullptr);
    gw.web->add_NewWindowRequested(
        Callback<ICoreWebView2NewWindowRequestedEventHandler>([](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) {
            LPWSTR uri = nullptr;
            args->put_Handled(TRUE);
            if (SUCCEEDED(args->get_Uri(&uri))) { OpenExternally(uri); CoTaskMemFree(uri); }
            return S_OK;
        }).Get(),
        nullptr);

    // Show the window once the first page has loaded.
    gw.web->add_NavigationCompleted(
        Callback<ICoreWebView2NavigationCompletedEventHandler>([](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
            BOOL success = FALSE;
            args->get_IsSuccess(&success);
            if (gw.shown) return S_OK;
            if (!success) {
                COREWEBVIEW2_WEB_ERROR_STATUS st;
                args->get_WebErrorStatus(&st);
                WebFailedToStart(L"the page failed to load (error " + std::to_wstring((int)st) + L")");
                return S_OK;
            }
            gw.shown = true;
            KillTimer(gw.wnd, kLoadTimer);
            if (!gw.hidden || gw.wantShow) ShowPageWindow();
            Log(gw.visible ? L"Web UI loaded." : L"Web UI loaded, without showing it.");
            return S_OK;
        }).Get(),
        nullptr);

    gw.web->add_ProcessFailed(
        Callback<ICoreWebView2ProcessFailedEventHandler>([](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind;
            args->get_ProcessFailedKind(&kind);
            Log(L"Web UI: WebView2 process failed (kind " + std::to_wstring((int)kind) + L")");
            if (!gw.shown) { WebFailedToStart(L"the WebView2 process failed"); return S_OK; }
            if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
                kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
                gw.web->Reload();
            }
            return S_OK;
        }).Get(),
        nullptr);

    // Only the top-level page of setup gets the API and setup.info, not frames.
    std::wstring script = L"if (window === window.top && location.origin === 'https://setup.local') {\nwindow.__setupInfo = " + InfoJson() +
                          L";\n" + kWebShim + L"\n}";
    gw.web->AddScriptToExecuteOnDocumentCreated(
        script.c_str(),
        Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>([](HRESULT hr, LPCWSTR) {
            if (FAILED(hr)) { WebFailedToStart(L"could not inject the setup API"); return S_OK; }
            gw.web->Navigate(L"https://setup.local/index.html");
            return S_OK;
        }).Get());
}

// Removes WebView2 data folders left behind by setups that crashed or were killed
// ("SetupWebView2-<pid>-<tick>" whose process no longer exists).
static void CleanStaleWebViewFolders(const std::wstring& tempDir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((tempDir + L"SetupWebView2-*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        DWORD pid = wcstoul(fd.cFileName + wcslen(L"SetupWebView2-"), nullptr, 10);
        if (!pid || pid == GetCurrentProcessId()) continue;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (p) { CloseHandle(p); continue; }  // owner still running
        if (GetLastError() == ERROR_ACCESS_DENIED) continue;  // exists, but belongs to someone else
        std::wstring path = tempDir + fd.cFileName;
        // Lock the folder in place first (no junctions, and when elevated only
        // folders an elevated setup made), so it cannot be swapped for a link
        // to somewhere else while it is being deleted.
        HANDLE lock = LockDir(path, g.elevated);
        if (lock == INVALID_HANDLE_VALUE) continue;
        DeleteTreeNoFollow(path);  // links inside are removed, never followed
        CloseHandle(lock);
        RemoveDirectoryW(path.c_str());
        Log(L"Removed stale WebView2 folder: " + std::wstring(fd.cFileName));
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

static bool StartWebView(HWND h) {
    CleanStaleWebViewFolders(TempBase());
    // Elevated, the page must not be affected by settings the user can make:
    // these environment variables (also set in HKCU\Environment) would choose
    // another browser executable, add arguments such as a remote debugging
    // port through which anyone could drive the page, or move its data.
    if (g.elevated)
        for (auto* v : {L"WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", L"WEBVIEW2_USER_DATA_FOLDER",
                        L"WEBVIEW2_RELEASE_CHANNEL_PREFERENCE", L"WEBVIEW2_PIPE_FOR_SCRIPT_DEBUGGER"})
            SetEnvironmentVariableW(v, nullptr);
    // Started by an elevated setup, the browser drops administrator rights
    // itself, and then fails if it cannot write to its data folder.
    gw.userDataDir = PrivateTempDir(L"SetupWebView2-", true);
    if (gw.userDataDir.empty()) { gw.failReason = L"a temporary folder could not be created"; return false; }
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, gw.userDataDir.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([h](HRESULT result, ICoreWebView2Environment* env) {
            if (FAILED(result) || !env) { WebFailedToStart(L"could not create the WebView2 environment: " + ErrText((DWORD)result)); return S_OK; }
            gw.env = env;
            HRESULT r2 = env->CreateCoreWebView2Controller(
                h, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>([h](HRESULT result2, ICoreWebView2Controller* ctrl) {
                       if (FAILED(result2) || !ctrl) { WebFailedToStart(L"could not create the WebView2 control: " + ErrText((DWORD)result2)); return S_OK; }
                       gw.ctrl = ctrl;
                       gw.ctrl->get_CoreWebView2(&gw.web);
                       ConfigureWebView(h);
                       return S_OK;
                   }).Get());
            if (FAILED(r2)) WebFailedToStart(L"could not create the WebView2 control: " + ErrText((DWORD)r2));
            return S_OK;
        }).Get());
    if (FAILED(hr)) { gw.failReason = L"could not start WebView2: " + ErrText((DWORD)hr); return false; }
    return true;
}

// True when Windows' "app mode" is dark: the same setting the page sees as
// prefers-color-scheme.
static bool SystemAppsUseDarkTheme() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light == 0;
}

// Gives the window a dark or light title bar to match the page.
// DWMWA_USE_IMMERSIVE_DARK_MODE is 20 from Windows 10 20H1 on, and 19 before that.
static void ApplyTitleBarTheme(HWND h) {
    BOOL dark = SystemAppsUseDarkTheme();
    if (FAILED(DwmSetWindowAttribute(h, 20, &dark, sizeof(dark))))
        DwmSetWindowAttribute(h, 19, &dark, sizeof(dark));
}

static LRESULT CALLBACK WebWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SETTINGCHANGE:
        if (lp && !lstrcmpiW((LPCWSTR)lp, L"ImmersiveColorSet")) ApplyTitleBarTheme(h);
        break;
    case WM_SIZE:
        if (gw.ctrl) { RECT r; GetClientRect(h, &r); gw.ctrl->put_Bounds(r); }
        return 0;
    case WM_MOVE:
        if (gw.ctrl) gw.ctrl->NotifyParentWindowPositionChanged();
        return 0;
    case WM_DPICHANGED: {
        RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SETFOCUS:
        if (gw.ctrl) gw.ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_TIMER:
        if (wp == kLoadTimer) {
            KillTimer(h, kLoadTimer);
            WebFailedToStart(L"the page did not load within 20 seconds");
        } else if (wp == kIdleTimer) {
            // Nobody can see or close a hidden page that stopped (an error in its
            // script, say), and other setups would wait for it.
            if (gw.visible || gw.wantShow) KillTimer(h, kIdleTimer);
            else if (gw.shown && !g.installing && !gw.switching && !gw.pendingExec && GetTickCount64() - gw.lastCommand > kHiddenIdleMs) {
                Log(L"The hidden page did nothing for " + std::to_wstring(kHiddenIdleMs / 1000) + L" seconds; closing it");
                if (!g.success) gw.exitCode = 1;
                DestroyWindow(h);
            }
        }
        return 0;
    case WM_APP_WEBFAIL:
        if (!gw.shown) DestroyWindow(h);
        return 0;
    case WM_APP_WEBCMD: {
        WebCmd* c = (WebCmd*)lp;
        HandleWebCommand(*c);
        delete c;
        return 0;
    }
    case WM_APP_WEBCLOSE:
        DestroyWindow(h);
        return 0;
    case WM_APP_WEBSWITCHED:  // the elevated copy shows its own window
        KillTimer(h, kIdleTimer);
        ShowWindow(h, SW_HIDE);
        return 0;
    case WM_APP_WEBEXIT:
        gw.exitCode = (int)wp;
        DestroyWindow(h);
        return 0;
    case WM_APP_WEBREPLY: {
        if (wp == 1) --gw.pendingExec;
        else if (wp == 2) gw.switching = false;
        gw.lastCommand = GetTickCount64();
        auto* r = (std::pair<std::wstring, std::wstring>*)lp;
        if (!r->first.empty()) WebPost(L"{\"id\":" + r->first + L",\"result\":" + r->second + L"}");
        delete r;
        return 0;
    }
    case WM_APP_PROGRESS: {
        int pm = (int)(INT_PTR)wp;
        wchar_t buf[96];
        if (pm < 0) swprintf_s(buf, L"{\"indeterminate\":true}");
        else swprintf_s(buf, L"{\"indeterminate\":false,\"permille\":%d,\"percent\":%.1f}", pm, pm / 10.0);
        WebEvent(L"progress", buf);
        return 0;
    }
    case WM_APP_STATUS:
    case WM_APP_FILE: {
        std::wstring* s = (std::wstring*)lp;
        WebEvent(msg == WM_APP_STATUS ? L"status" : L"file", L"{\"text\":" + JStr(*s) + L"}");
        delete s;
        return 0;
    }
    case WM_APP_NORETURN:
        WebEvent(L"noreturn");
        return 0;
    case WM_APP_DONE: {
        gw.lastCommand = GetTickCount64();
        g.installing = false;
        gw.done = true;
        gw.cancelled = wp == RESULT_CANCELLED;
        g.success = wp == RESULT_OK;
        auto list = [](const std::vector<std::wstring>& v) {
            std::wstring s = L"[";
            for (auto& x : v) s += (s.size() > 1 ? L"," : L"") + JStr(x);
            return s + L"]";
        };
        // Finish-page programs still offered: their Check: is evaluated now that
        // the files are installed. The setup API drops the others from info.postInstall.
        std::wstring offered = L"[";
        for (size_t i = 0; i < cfg.run.size() && !g.noRun && g.success && !gw.uninstallMode; ++i) {
            const RunEntry& r = cfg.run[i];
            if (!HasFlag(r.flags, L"postinstall") || !ComponentsSelected(r.components) || !CheckPasses(r.check, r.file)) continue;
            offered += (offered.size() > 1 ? L"," : L"") + std::to_wstring(i);
        }
        offered += L"]";
        // Cancelled before anything changed (in the files-in-use dialog): the page
        // may call install() or uninstall() again. (A cancelled uninstall removes
        // nothing, as it asks only before it starts.)
        bool canRetry = gw.cancelled && (gw.uninstallMode || g_st.untouched);
        std::wstring error = g.success || gw.cancelled ? L""
                           : gw.uninstallMode ? L"Some items could not be removed. You can delete them manually."
                                              : g_st.error;
        WebEvent(L"done", L"{\"success\":" + JBool(g.success) + L",\"cancelled\":" + JBool(gw.cancelled) +
                              L",\"canRetry\":" + JBool(canRetry && !gw.closePending) +
                              L",\"error\":" + JStr(error) +
                              L",\"warnings\":" + list(gw.uninstallMode ? std::vector<std::wstring>() : g_st.warnings) +
                              L",\"failed\":" + list(gw.uninstallMode ? g_uninstFailed : std::vector<std::wstring>()) +
                              L",\"postInstall\":" + offered +
                              L",\"installDir\":" + JStr(g.installDir) + L"}");
        if (gw.cancelled && gw.closePending) DestroyWindow(h);
        if (canRetry) gw.done = false;
        return 0;
    }
    case WM_CLOSE:
        // Let the page decide (it receives "closerequest"); if it does not
        // react before the user tries again, use the built-in confirmation.
        if (!gw.shown || !gw.web) { DestroyWindow(h); return 0; }
        if (gw.closeRequestPending) { WebDefaultClose(); return 0; }
        gw.closeRequestPending = true;
        WebEvent(L"closerequest", L"{\"installing\":" + JBool(g.installing) + L",\"done\":" + JBool(gw.done) + L"}");
        return 0;
    case WM_DESTROY:
        KillTimer(h, kLoadTimer);
        KillTimer(h, kIdleTimer);
        if (gw.ctrl) gw.ctrl->Close();
        gw.web.Reset();
        gw.ctrl.Reset();
        gw.env.Reset();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Runs the web UI. Returns false (with gw.failReason set) if it could not be
// shown, so the caller can fall back to the native wizard.
static bool RunWebUi(int& rc) {
    std::wstring version;
    if (!WebView2Available(version)) { gw.failReason = L"the Microsoft Edge WebView2 Runtime is not installed"; return false; }
    if (!LoadWebUiFiles()) { gw.failReason = L"the web UI files are damaged"; return false; }
    Log(L"Starting web UI (WebView2 " + version + L")");
    LoadLibraryExW(L"Msftedit.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

    int cw = 640, ch = 460;
    std::wstring size = cfg.Get(L"CustomUISize");
    if (size.find(L'x') != std::wstring::npos) {
        cw = _wtoi(size.c_str());
        ch = _wtoi(size.c_str() + size.find(L'x') + 1);
    }

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WebWndProc;
    wc.hInstance = g.inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // Shown for a moment before the page paints, so match the theme.
    wc.hbrBackground = SystemAppsUseDarkTheme() ? CreateSolidBrush(RGB(32, 32, 32)) : (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"SetupWebWindow";
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    std::wstring caption = gw.uninstallMode ? g.appName + L" Uninstall" : L"Setup - " + g.appName;
    HWND h = CreateWindowExW(0, wc.lpszClassName, caption.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, 0, 0,
                             nullptr, nullptr, g.inst, nullptr);
    if (!h) { gw.failReason = L"could not create the window"; return false; }
    gw.wnd = g.wnd = h;
    ApplyTitleBarTheme(h);
    g.dpi = GetDpiForWindow(h);
    HICON big = LoadSetupIcon(GetSystemMetricsForDpi(SM_CXICON, g.dpi));
    HICON smallIcon = LoadSetupIcon(GetSystemMetricsForDpi(SM_CXSMICON, g.dpi));
    SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)big);
    SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)smallIcon);

    RECT r = {0, 0, MulDiv(cw, (int)g.dpi, 96), MulDiv(ch, (int)g.dpi, 96)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, g.dpi);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    SetWindowPos(h, nullptr, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2,
                 mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);

    SetTimer(h, kLoadTimer, 20000, nullptr);
    gw.lastCommand = GetTickCount64();
    if (gw.hidden) SetTimer(h, kIdleTimer, 10000, nullptr);
    if (!StartWebView(h)) DestroyWindow(h);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g.wnd = nullptr;
    DestroyIcon(big);
    DestroyIcon(smallIcon);

    // The browser processes exit shortly after the control is closed.
    // Its contents are deleted while the folder is still locked in place (see PrivateTempDir).
    for (int i = 0; i < 50 && !gw.userDataDir.empty() && IsDir(gw.userDataDir); ++i) {
        DeleteTreeNoFollow(gw.userDataDir);  // the user can change what is inside
        if (PathIsDirectoryEmptyW(gw.userDataDir.c_str())) break;
        Sleep(100);
    }
    if (!gw.userDataDir.empty()) {
        UnlockPrivateDir(gw.userDataDir);
        RemoveDirectoryW(gw.userDataDir.c_str());
    }

    if (!gw.shown) {
        Log(L"Web UI unavailable: " + gw.failReason);
        return false;
    }
    rc = gw.exitCode >= 0 ? gw.exitCode : g.success ? 0 : (gw.done && !gw.cancelled ? 1 : 2);
    return true;
}
