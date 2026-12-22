// SetupBuilder - graphical editor and compiler for .setup installer projects.
#include "buildcore.h"
#include "resource.h"
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <thread>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uxtheme.lib")

using namespace sb;
using sp::IEquals;
using sp::HasFlag;
using sp::RunEntry;
using sp::ShortcutEntry;
using Microsoft::WRL::ComPtr;

enum { WM_APP_LOG = WM_APP + 1, WM_APP_PROGRESS, WM_APP_DONE, WM_APP_RELAYOUT };
enum { WM_APP_SETMINVER = WM_APP + 10 };
enum { PAGE_APP, PAGE_FILES, PAGE_SHORTCUTS, PAGE_RUN, PAGE_COMPONENTS, PAGE_REGISTRY, PAGE_ASSOCS, PAGE_CLEANUP, PAGE_OPTIONS,
       PAGE_WEBUI, PAGE_COUNT };

struct DoneMsg {
    bool ok = false;
    std::wstring output, error;
};

static struct {
    HINSTANCE inst;
    HWND main, tab, log, progress;
    HWND pages[PAGE_COUNT];
    HACCEL accel;
    HICON icon, iconSmall, iconPreview;
    HBRUSH swatch;
    Project proj;
    bool dirty = false, loading = false, building = false;
    std::atomic<bool> cancel{false};
    std::thread worker;
    std::wstring lastOutput;
    COLORREF customColors[16];
} g;

static const wchar_t* const kCompValues[] = {L"lzms", L"lzma2", L"xpress_huff", L"xpress", L"mszip", L"none"};
static const wchar_t* const kCompLabels[] = {L"LZMS (Windows built-in)", L"LZMA2 (smallest)", L"XPRESS Huffman",
                                             L"XPRESS (fastest)", L"MSZIP", L"None (store only)"};
static const wchar_t* const kLocValues[] = {L"startmenu", L"desktop", L"startup"};
static const wchar_t* const kLocLabels[] = {L"Start Menu", L"Desktop", L"Startup folder"};
static const COLORREF kDefaultWizardColor = RGB(0, 90, 180);

static bool IsProjectFile(const std::wstring& path);
static bool ConfirmDiscard();
static void OpenProject(const std::wstring& path);
static void AddRecent(const std::wstring& path);
static void RefreshAllLists();

// ===========================================================================
// Small helpers
// ===========================================================================
static std::wstring GetText(HWND h) {
    std::wstring s(GetWindowTextLengthW(h), L'\0');
    GetWindowTextW(h, s.data(), (int)s.size() + 1);
    return s;
}
static std::wstring GetItemText(HWND dlg, int id) { return GetText(GetDlgItem(dlg, id)); }
static bool IsChecked(HWND dlg, int id) { return IsDlgButtonChecked(dlg, id) == BST_CHECKED; }
static void Check(HWND dlg, int id, bool on) { CheckDlgButton(dlg, id, on ? BST_CHECKED : BST_UNCHECKED); }

static std::wstring Raw(const wchar_t* key) {
    auto it = g.proj.setup.find(sp::Lower(key));
    return it == g.proj.setup.end() ? L"" : it->second;
}

static void Error(HWND owner, const std::wstring& msg) {
    MessageBoxW(owner, msg.c_str(), L"SetupBuilder", MB_OK | MB_ICONERROR);
}

static std::wstring ProjectName() {
    if (g.proj.path.empty()) return L"Untitled";
    return g.proj.path.substr(g.proj.path.find_last_of(L'\\') + 1);
}

static void UpdateTitle() {
    std::wstring t = ProjectName() + (g.dirty ? L"*" : L"") + L" - SetupBuilder";
    SetWindowTextW(g.main, t.c_str());
}

static void MarkDirty() {
    if (g.loading || g.dirty) return;
    g.dirty = true;
    UpdateTitle();
}

static void AppendLog(const std::wstring& s) {
    int len = GetWindowTextLengthW(g.log);
    SendMessageW(g.log, EM_SETSEL, len, len);
    SendMessageW(g.log, EM_REPLACESEL, FALSE, (LPARAM)(s + L"\r\n").c_str());
}

// ---- Shell file dialogs ----------------------------------------------------
static std::vector<std::wstring> OpenFiles(HWND owner, std::initializer_list<COMDLG_FILTERSPEC> filters, bool multi, bool folders = false) {
    std::vector<std::wstring> out;
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    opts |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
    if (multi) opts |= FOS_ALLOWMULTISELECT;
    if (folders) opts |= FOS_PICKFOLDERS;
    dlg->SetOptions(opts);
    if (!folders && filters.size()) dlg->SetFileTypes((UINT)filters.size(), filters.begin());
    if (!g.proj.path.empty()) {
        ComPtr<IShellItem> start;
        if (SUCCEEDED(SHCreateItemFromParsingName(g.proj.Dir().c_str(), nullptr, IID_PPV_ARGS(&start)))) dlg->SetFolder(start.Get());
    }
    if (FAILED(dlg->Show(owner))) return out;
    ComPtr<IShellItemArray> items;
    if (FAILED(dlg->GetResults(&items))) return out;
    DWORD n = 0;
    items->GetCount(&n);
    for (DWORD i = 0; i < n; ++i) {
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            out.push_back(path);
            CoTaskMemFree(path);
        }
    }
    return out;
}

static std::wstring PickFolder(HWND owner) {
    auto v = OpenFiles(owner, {}, false, true);
    return v.empty() ? L"" : v[0];
}

static std::wstring SaveFile(HWND owner, std::initializer_list<COMDLG_FILTERSPEC> filters, const wchar_t* ext, const std::wstring& initial) {
    ComPtr<IFileSaveDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return L"";
    dlg->SetFileTypes((UINT)filters.size(), filters.begin());
    dlg->SetDefaultExtension(ext);
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT);
    if (!initial.empty()) {
        size_t s = initial.find_last_of(L'\\');
        dlg->SetFileName((s == std::wstring::npos ? initial : initial.substr(s + 1)).c_str());
        ComPtr<IShellItem> folder;
        if (s != std::wstring::npos &&
            SUCCEEDED(SHCreateItemFromParsingName(initial.substr(0, s).c_str(), nullptr, IID_PPV_ARGS(&folder))))
            dlg->SetFolder(folder.Get());
    }
    if (FAILED(dlg->Show(owner))) return L"";
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return L"";
    std::wstring r = path;
    CoTaskMemFree(path);
    return r;
}

// ---- List views ------------------------------------------------------------
static void InitList(HWND page, std::initializer_list<std::pair<const wchar_t*, int>> columns) {
    HWND lv = GetDlgItem(page, IDC_LIST);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    SetWindowTheme(lv, L"Explorer", nullptr);
    int i = 0;
    for (auto& [title, dlu] : columns) {
        RECT r = {0, 0, dlu, 0};
        MapDialogRect(page, &r);
        LVCOLUMNW c = {LVCF_TEXT | LVCF_WIDTH};
        c.pszText = (LPWSTR)title;
        c.cx = r.right;
        ListView_InsertColumn(lv, i++, &c);
    }
}

static int Selected(HWND page) { return ListView_GetNextItem(GetDlgItem(page, IDC_LIST), -1, LVNI_SELECTED); }

static void UpdateListButtons(HWND page) {
    HWND lv = GetDlgItem(page, IDC_LIST);
    int sel = Selected(page), count = ListView_GetItemCount(lv);
    EnableWindow(GetDlgItem(page, IDC_EDIT), sel >= 0);
    EnableWindow(GetDlgItem(page, IDC_REMOVE), sel >= 0);
    EnableWindow(GetDlgItem(page, IDC_UP), sel > 0);
    EnableWindow(GetDlgItem(page, IDC_DOWN), sel >= 0 && sel < count - 1);
}

static void SetRows(HWND page, const std::vector<std::vector<std::wstring>>& rows, int select) {
    HWND lv = GetDlgItem(page, IDC_LIST);
    SendMessageW(lv, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(lv);
    for (size_t i = 0; i < rows.size(); ++i) {
        LVITEMW it = {LVIF_TEXT};
        it.iItem = (int)i;
        it.pszText = (LPWSTR)rows[i][0].c_str();
        ListView_InsertItem(lv, &it);
        for (size_t c = 1; c < rows[i].size(); ++c) ListView_SetItemText(lv, (int)i, (int)c, (LPWSTR)rows[i][c].c_str());
    }
    if (select >= 0 && select < (int)rows.size()) {
        ListView_SetItemState(lv, select, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(lv, select, FALSE);
    }
    SendMessageW(lv, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(lv, nullptr, TRUE);
    UpdateListButtons(page);
}

// Turns one flag on or off, keeping the others.
static void SetFlag(std::wstring& flags, const wchar_t* flag, bool on) {
    std::wstring out;
    for (auto& w : sp::Words(flags))
        if (!IEquals(w, flag)) out += (out.empty() ? L"" : L" ") + w;
    if (on) out += (out.empty() ? L"" : L" ") + std::wstring(flag);
    flags = out;
}

// The "Only when" column: components and condition of an entry.
static std::wstring OnlyWhen(const std::wstring& components, const std::wstring& check) {
    std::wstring s;
    if (!sp::Trim(components).empty()) s = L"with " + sp::Trim(components);
    if (!sp::Trim(check).empty()) s += (s.empty() ? L"if " : L"; if ") + sp::Trim(check);
    return s;
}

template <class T>
static bool MoveItem(std::vector<T>& v, int i, int delta) {
    int j = i + delta;
    if (i < 0 || j < 0 || i >= (int)v.size() || j >= (int)v.size()) return false;
    std::swap(v[i], v[j]);
    return true;
}

// Suggestions for "Target"/"Program" combo boxes: installed files, programs first.
static void FillFileCombo(HWND combo, const std::wstring& current, bool withSystem) {
    auto files = ListInstalledFiles(g.proj, 500);
    std::stable_partition(files.begin(), files.end(), [](const std::wstring& f) {
        std::wstring l = sp::Lower(f);
        for (auto* ext : {L".exe", L".bat", L".cmd", L".msi"})
            if (l.size() > 4 && l.compare(l.size() - 4, 4, ext) == 0) return true;
        return false;
    });
    if (withSystem) files.push_back(L"{sys}\\cmd.exe");
    for (auto& f : files) SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)f.c_str());
    SetWindowTextW(combo, current.c_str());
}

// ===========================================================================
// Application page
// ===========================================================================
static const struct { int id; const wchar_t* key; } kAppFields[] = {
    {IDC_APPNAME, L"AppName"}, {IDC_APPVERSION, L"AppVersion"}, {IDC_PUBLISHER, L"AppPublisher"},
    {IDC_COPYRIGHT, L"AppCopyright"}, {IDC_APPURL, L"AppURL"}, {IDC_DEFAULTDIR, L"DefaultDirName"},
    {IDC_OUTPUT, L"OutputFile"}, {IDC_ADDTOPATH, L"AddToPath"}};

// Suggestions for MinVersion; only the number before the first space is stored.
static const wchar_t* const kMinVersions[] = {
    L"10.0.17763   Windows 10 1809", L"10.0.19041   Windows 10 2004", L"10.0.19045   Windows 10 22H2",
    L"10.0.22000   Windows 11", L"10.0.22621   Windows 11 22H2", L"10.0.26100   Windows 11 24H2"};

static void UpdateCueBanners() {
    HWND p = g.pages[PAGE_APP];
    Project defaults = g.proj;
    defaults.setup.erase(L"defaultdirname");
    defaults.setup.erase(L"outputfile");
    std::wstring dir = DefaultDirName(defaults);
    std::wstring out = sp::Lower(g.proj.Get(L"AppName")).empty() ? L"Output\\Setup.exe" : MakeRelative(defaults, OutputPath(defaults));
    SendDlgItemMessageW(p, IDC_DEFAULTDIR, EM_SETCUEBANNER, TRUE, (LPARAM)dir.c_str());
    SendDlgItemMessageW(p, IDC_OUTPUT, EM_SETCUEBANNER, TRUE, (LPARAM)out.c_str());
    SendDlgItemMessageW(p, IDC_APPURL, EM_SETCUEBANNER, TRUE, (LPARAM)L"https://... (shown in Settings > Apps)");
    if (g.pages[PAGE_OPTIONS]) {
        std::wstring id = g.proj.Get(L"AppName");
        SendDlgItemMessageW(g.pages[PAGE_OPTIONS], IDC_APPID, EM_SETCUEBANNER, TRUE, (LPARAM)id.c_str());
    }
}

static const struct { const wchar_t* value; const wchar_t* text; } kScopes[] = {
    {L"user", L"Current user only (no administrator rights)"},
    {L"global", L"All users (requires administrator)"},
    {L"preferuser", L"Let the user choose; current user by default"},
    {L"preferglobal", L"Let the user choose; all users by default"},
};

static void FillAppPage() {
    HWND p = g.pages[PAGE_APP];
    for (auto& f : kAppFields) SetDlgItemTextW(p, f.id, Raw(f.key).c_str());
    std::wstring scope = InstallScope(g.proj);
    int sel = 0;
    for (int i = 0; i < (int)ARRAYSIZE(kScopes); ++i)
        if (scope == kScopes[i].value) sel = i;
    SendDlgItemMessageW(p, IDC_PRIVILEGES, CB_SETCURSEL, sel, 0);
    SetDlgItemTextW(p, IDC_MINVERSION, Raw(L"MinVersion").c_str());
    UpdateCueBanners();
}

static void FillWebUiPage();
static INT_PTR CALLBACK AppPageProc(HWND h, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
    case WM_INITDIALOG:
        EnableThemeDialogTexture(h, ETDT_ENABLETAB);
        for (auto& s : kScopes) SendDlgItemMessageW(h, IDC_PRIVILEGES, CB_ADDSTRING, 0, (LPARAM)s.text);
        for (auto* v : kMinVersions) SendDlgItemMessageW(h, IDC_MINVERSION, CB_ADDSTRING, 0, (LPARAM)v);
        SendDlgItemMessageW(h, IDC_MINVERSION, CB_SETCUEBANNER, 0, (LPARAM)L"(any) Windows 10 or later");
        SendDlgItemMessageW(h, IDC_ADDTOPATH, EM_SETCUEBANNER, TRUE, (LPARAM)L"e.g. {app}\\bin  (several: separate with ;)");
        return TRUE;
    case WM_APP_SETMINVER:  // after CBN_SELCHANGE: show just the version number
        SetDlgItemTextW(h, IDC_MINVERSION, Raw(L"MinVersion").c_str());
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDC_MINVERSION && (HIWORD(wp) == CBN_EDITCHANGE || HIWORD(wp) == CBN_SELCHANGE)) {
            std::wstring v;
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int sel = (int)SendDlgItemMessageW(h, id, CB_GETCURSEL, 0, 0);
                if (sel >= 0 && sel < (int)ARRAYSIZE(kMinVersions)) v = kMinVersions[sel];
                PostMessageW(h, WM_APP_SETMINVER, 0, 0);
            } else {
                v = GetItemText(h, id);
            }
            v = sp::Trim(v);
            v = v.substr(0, v.find(L' '));
            if (v.empty()) g.proj.setup.erase(L"minversion");
            else g.proj.Set(L"MinVersion", v);
            MarkDirty();
        } else if (HIWORD(wp) == EN_CHANGE) {
            for (auto& f : kAppFields)
                if (f.id == id) {
                    g.proj.Set(f.key, GetItemText(h, id));
                    MarkDirty();
                    if (id == IDC_APPNAME) UpdateCueBanners();
                }
        } else if (id == IDC_PRIVILEGES && HIWORD(wp) == CBN_SELCHANGE) {
            int sel = (int)SendDlgItemMessageW(h, IDC_PRIVILEGES, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < (int)ARRAYSIZE(kScopes)) {
                g.proj.setup.erase(L"privilegesrequired");  // replaced by InstallScope
                g.proj.Set(L"InstallScope", kScopes[sel].value);
                // Nothing to ask when the setup offers only one scope.
                if (!wcsstr(kScopes[sel].value, L"prefer")) g.proj.setup.erase(sp::Lower(L"CustomUIAsksScope"));
                if (g.pages[PAGE_WEBUI]) FillWebUiPage();
            }
            MarkDirty();
            UpdateCueBanners();
        } else if (id == IDC_OUTPUT_BROWSE) {
            std::wstring f = SaveFile(g.main, {{L"Programs (*.exe)", L"*.exe"}}, L"exe", OutputPath(g.proj));
            if (!f.empty()) SetDlgItemTextW(h, IDC_OUTPUT, MakeRelative(g.proj, f).c_str());
        }
        return TRUE;
    }
    }
    return FALSE;
}

// ===========================================================================
// Options page
// ===========================================================================
static COLORREF WizardColor() {
    std::wstring c = g.proj.Get(L"WizardColor");
    if (c.size() != 7 || c[0] != L'#') return kDefaultWizardColor;
    unsigned long v = wcstoul(c.c_str() + 1, nullptr, 16);
    return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

static void UpdateSwatch() {
    if (g.swatch) DeleteObject(g.swatch);
    g.swatch = CreateSolidBrush(WizardColor());
    InvalidateRect(GetDlgItem(g.pages[PAGE_OPTIONS], IDC_COLOR_SWATCH), nullptr, TRUE);
}

static void UpdateIconPreview() {
    HWND p = g.pages[PAGE_OPTIONS];
    int size = GetSystemMetricsForDpi(SM_CXICON, GetDpiForWindow(p));
    std::wstring file = g.proj.Get(L"SetupIcon");
    HICON icon = nullptr;
    if (!file.empty()) icon = (HICON)LoadImageW(nullptr, ResolvePath(g.proj, file).c_str(), IMAGE_ICON, size, size, LR_LOADFROMFILE);
    if (!icon) {  // what the installer gets by default: the Windows "software installer" icon
        SHSTOCKICONINFO sii = {sizeof(sii)};
        if (SUCCEEDED(SHGetStockIconInfo(SIID_SOFTWARE, SHGSI_ICONLOCATION, &sii)))
            SHDefExtractIconW(sii.szPath, sii.iIcon, 0, &icon, nullptr, MAKELONG(size, 0));
    }
    if (!icon) icon = CopyIcon(g.icon);
    HICON old = (HICON)SendDlgItemMessageW(p, IDC_ICON_PREVIEW, STM_SETICON, (WPARAM)icon, 0);
    if (old) DestroyIcon(old);
}

// The Apps-list entry needs the uninstaller; the App ID only matters when registering.
static void UpdateRegKeyControls() {
    HWND p = g.pages[PAGE_OPTIONS];
    bool un = IsChecked(p, IDC_UNINSTALLER);
    EnableWindow(GetDlgItem(p, IDC_REGKEY), un);
    EnableWindow(GetDlgItem(p, IDC_APPID), un && IsChecked(p, IDC_REGKEY));
}

// The LZMA2 level and dictionary apply only to Compression=lzma2.
// Empty means the default (level 9, a 128 MB dictionary).
static void UpdateLzmaControls() {
    HWND p = g.pages[PAGE_OPTIONS];
    bool lzma = IEquals(g.proj.Get(L"Compression", L"lzms"), L"lzma2");
    EnableWindow(GetDlgItem(p, IDC_LZMALEVEL), lzma);
    EnableWindow(GetDlgItem(p, IDC_LZMADICT), lzma);
}

static void FillOptionsPage() {
    HWND p = g.pages[PAGE_OPTIONS];
    SetDlgItemTextW(p, IDC_LICENSE, Raw(L"LicenseFile").c_str());
    SetDlgItemTextW(p, IDC_INFO, Raw(L"InfoBeforeFile").c_str());
    SetDlgItemTextW(p, IDC_SETUPICON, Raw(L"SetupIcon").c_str());
    SetDlgItemTextW(p, IDC_SLICESIZE, Raw(L"DiskSliceSize").c_str());
    std::wstring comp = g.proj.Get(L"Compression", L"lzms");
    int sel = 0;
    for (int i = 0; i < (int)ARRAYSIZE(kCompValues); ++i) if (IEquals(comp, kCompValues[i])) sel = i;
    SendDlgItemMessageW(p, IDC_COMPRESSION, CB_SETCURSEL, sel, 0);
    SetDlgItemTextW(p, IDC_LZMALEVEL, Raw(L"Lzma2Level").c_str());
    SetDlgItemTextW(p, IDC_LZMADICT, Raw(L"Lzma2Dictionary").c_str());
    UpdateLzmaControls();
    auto yes = [](const wchar_t* k) { std::wstring v = sp::Lower(g.proj.Get(k, L"yes")); return v == L"yes" || v == L"true" || v == L"1"; };
    Check(p, IDC_UNINSTALLER, yes(L"Uninstaller"));
    Check(p, IDC_REGKEY, yes(L"CreateUninstallRegKey"));
    Check(p, IDC_ALLOWDIR, yes(L"AllowChangeDir"));
    std::wstring hl = sp::Lower(g.proj.Get(L"HardLinks", L"no"));
    Check(p, IDC_HARDLINKS, hl == L"yes" || hl == L"true" || hl == L"1");
    SetDlgItemTextW(p, IDC_APPID, Raw(L"AppId").c_str());
    UpdateRegKeyControls();
    UpdateSwatch();
    UpdateIconPreview();
}

static void BrowseInto(HWND page, int editId, std::initializer_list<COMDLG_FILTERSPEC> filters) {
    auto files = OpenFiles(g.main, filters, false);
    if (!files.empty()) SetDlgItemTextW(page, editId, MakeRelative(g.proj, files[0]).c_str());
}

static INT_PTR CALLBACK OptionsPageProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG:
        EnableThemeDialogTexture(h, ETDT_ENABLETAB);
        for (auto* l : kCompLabels) SendDlgItemMessageW(h, IDC_COMPRESSION, CB_ADDSTRING, 0, (LPARAM)l);
        return TRUE;
    case WM_CTLCOLORSTATIC:
        if ((HWND)lp == GetDlgItem(h, IDC_COLOR_SWATCH)) return (INT_PTR)g.swatch;
        return FALSE;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        const wchar_t* key = id == IDC_LICENSE ? L"LicenseFile" : id == IDC_INFO ? L"InfoBeforeFile"
                           : id == IDC_SETUPICON ? L"SetupIcon" : id == IDC_SLICESIZE ? L"DiskSliceSize"
                           : id == IDC_APPID ? L"AppId" : id == IDC_LZMALEVEL ? L"Lzma2Level"
                           : id == IDC_LZMADICT ? L"Lzma2Dictionary" : nullptr;
        if (key && HIWORD(wp) == EN_CHANGE) {
            g.proj.Set(key, GetItemText(h, id));
            MarkDirty();
            if (id == IDC_SETUPICON) UpdateIconPreview();
        }
        switch (id) {
        case IDC_LICENSE_BROWSE:
        case IDC_INFO_BROWSE:
            BrowseInto(h, id - 1, {{L"Text and RTF files (*.txt;*.rtf)", L"*.txt;*.rtf"}, {L"All files", L"*.*"}});
            break;
        case IDC_ICON_BROWSE:
            BrowseInto(h, IDC_SETUPICON, {{L"Icons (*.ico)", L"*.ico"}});
            break;
        case IDC_COLOR_PICK: {
            CHOOSECOLORW cc = {sizeof(cc)};
            cc.hwndOwner = g.main;
            cc.rgbResult = WizardColor();
            cc.lpCustColors = g.customColors;
            cc.Flags = CC_FULLOPEN | CC_RGBINIT;
            if (ChooseColorW(&cc)) {
                wchar_t buf[8];
                swprintf_s(buf, L"#%02X%02X%02X", GetRValue(cc.rgbResult), GetGValue(cc.rgbResult), GetBValue(cc.rgbResult));
                g.proj.Set(L"WizardColor", buf);
                MarkDirty();
                UpdateSwatch();
            }
            break;
        }
        case IDC_COLOR_DEFAULT:
            g.proj.setup.erase(L"wizardcolor");
            MarkDirty();
            UpdateSwatch();
            break;
        case IDC_COMPRESSION:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int sel = (int)SendDlgItemMessageW(h, IDC_COMPRESSION, CB_GETCURSEL, 0, 0);
                if (sel >= 0) { g.proj.Set(L"Compression", kCompValues[sel]); MarkDirty(); }
                UpdateLzmaControls();
            }
            break;
        case IDC_UNINSTALLER:
        case IDC_REGKEY:
        case IDC_ALLOWDIR:
            g.proj.Set(id == IDC_UNINSTALLER ? L"Uninstaller" : id == IDC_REGKEY ? L"CreateUninstallRegKey" : L"AllowChangeDir",
                       IsChecked(h, id) ? L"yes" : L"no");
            MarkDirty();
            UpdateRegKeyControls();
            break;
        case IDC_HARDLINKS:
            if (IsChecked(h, id)) g.proj.Set(L"HardLinks", L"yes");
            else g.proj.setup.erase(L"hardlinks");
            MarkDirty();
            break;
        }
        return TRUE;
    }
    }
    return FALSE;
}

// ===========================================================================
// Web UI page
// ===========================================================================
static void UpdateWebUiControls() {
    HWND p = g.pages[PAGE_WEBUI];
    bool on = IsChecked(p, IDC_WEBUI_ENABLE);
    for (int id : {IDC_WEBUI_DIR, IDC_WEBUI_BROWSE, IDC_UWEBUI_DIR, IDC_UWEBUI_BROWSE}) EnableWindow(GetDlgItem(p, id), on);
    bool inst = on && !sp::Trim(GetItemText(p, IDC_WEBUI_DIR)).empty();
    bool uninst = on && !sp::Trim(GetItemText(p, IDC_UWEBUI_DIR)).empty();
    for (int id : {IDC_WEBUI_W, IDC_WEBUI_H}) EnableWindow(GetDlgItem(p, id), inst);
    for (int id : {IDC_UWEBUI_W, IDC_UWEBUI_H}) EnableWindow(GetDlgItem(p, id), uninst);
    EnableWindow(GetDlgItem(p, IDC_WEBUI_FALLBACK), inst || uninst);
    EnableWindow(GetDlgItem(p, IDC_WEBUI_SILENT), inst);
    std::wstring scope = InstallScope(g.proj);  // only a setup that offers both has something to ask
    EnableWindow(GetDlgItem(p, IDC_WEBUI_SCOPE), inst && (scope == L"preferuser" || scope == L"preferglobal"));
}

static void FillSize(HWND p, const wchar_t* key, int idW, int idH) {
    std::wstring size = g.proj.Get(key);
    size_t x = size.find(L'x');
    SetDlgItemTextW(p, idW, x == std::wstring::npos ? L"" : size.substr(0, x).c_str());
    SetDlgItemTextW(p, idH, x == std::wstring::npos ? L"" : size.substr(x + 1).c_str());
}

static void StoreSize(HWND h, const wchar_t* key, int idW, int idH, const wchar_t* defW, const wchar_t* defH) {
    std::wstring cw = sp::Trim(GetItemText(h, idW)), ch = sp::Trim(GetItemText(h, idH));
    if (cw.empty() && ch.empty()) g.proj.setup.erase(sp::Lower(key));
    else g.proj.Set(key, (cw.empty() ? std::wstring(defW) : cw) + L"x" + (ch.empty() ? std::wstring(defH) : ch));
    MarkDirty();
}

static void FillWebUiPage() {  // also after the install scope changed
    HWND p = g.pages[PAGE_WEBUI];
    SetDlgItemTextW(p, IDC_WEBUI_DIR, Raw(L"CustomUI").c_str());
    SetDlgItemTextW(p, IDC_UWEBUI_DIR, Raw(L"UninstallCustomUI").c_str());
    FillSize(p, L"CustomUISize", IDC_WEBUI_W, IDC_WEBUI_H);
    FillSize(p, L"UninstallCustomUISize", IDC_UWEBUI_W, IDC_UWEBUI_H);
    std::wstring fb = sp::Lower(g.proj.Get(L"CustomUIFallback", L"yes"));
    Check(p, IDC_WEBUI_FALLBACK, fb == L"yes" || fb == L"true" || fb == L"1");
    for (auto& [id, key] : {std::pair{IDC_WEBUI_SILENT, L"CustomUISilent"}, std::pair{IDC_WEBUI_SCOPE, L"CustomUIAsksScope"}}) {
        std::wstring v = sp::Lower(g.proj.Get(key, L"no"));
        Check(p, id, v == L"yes" || v == L"true" || v == L"1");
    }
    std::wstring use = sp::Lower(g.proj.Get(L"UseCustomUI", L"yes"));
    Check(p, IDC_WEBUI_ENABLE, use == L"yes" || use == L"true" || use == L"1");
    UpdateWebUiControls();
}

static INT_PTR CALLBACK WebUiPageProc(HWND h, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
    case WM_INITDIALOG:
        EnableThemeDialogTexture(h, ETDT_ENABLETAB);
        SendDlgItemMessageW(h, IDC_WEBUI_W, EM_SETCUEBANNER, TRUE, (LPARAM)L"640");
        SendDlgItemMessageW(h, IDC_WEBUI_H, EM_SETCUEBANNER, TRUE, (LPARAM)L"460");
        SendDlgItemMessageW(h, IDC_UWEBUI_W, EM_SETCUEBANNER, TRUE, (LPARAM)L"same");
        SendDlgItemMessageW(h, IDC_UWEBUI_H, EM_SETCUEBANNER, TRUE, (LPARAM)L"same");
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (HIWORD(wp) == EN_CHANGE && (id == IDC_WEBUI_DIR || id == IDC_UWEBUI_DIR)) {
            g.proj.Set(id == IDC_WEBUI_DIR ? L"CustomUI" : L"UninstallCustomUI", GetItemText(h, id));
            MarkDirty();
            UpdateWebUiControls();
        } else if (HIWORD(wp) == EN_CHANGE && (id == IDC_WEBUI_W || id == IDC_WEBUI_H)) {
            StoreSize(h, L"CustomUISize", IDC_WEBUI_W, IDC_WEBUI_H, L"640", L"460");
        } else if (HIWORD(wp) == EN_CHANGE && (id == IDC_UWEBUI_W || id == IDC_UWEBUI_H)) {
            StoreSize(h, L"UninstallCustomUISize", IDC_UWEBUI_W, IDC_UWEBUI_H, L"640", L"460");
        } else if (id == IDC_WEBUI_ENABLE) {
            // Folders stay in the project, so turning it back on restores them.
            if (IsChecked(h, id)) g.proj.setup.erase(sp::Lower(L"UseCustomUI"));
            else g.proj.Set(L"UseCustomUI", L"no");
            MarkDirty();
            UpdateWebUiControls();
        } else if (id == IDC_WEBUI_FALLBACK) {
            g.proj.Set(L"CustomUIFallback", IsChecked(h, id) ? L"yes" : L"no");
            MarkDirty();
        } else if (id == IDC_WEBUI_SILENT || id == IDC_WEBUI_SCOPE) {
            const wchar_t* key = id == IDC_WEBUI_SILENT ? L"CustomUISilent" : L"CustomUIAsksScope";
            if (IsChecked(h, id)) g.proj.Set(key, L"yes");
            else g.proj.setup.erase(sp::Lower(key));
            MarkDirty();
        } else if (id == IDC_WEBUI_BROWSE || id == IDC_UWEBUI_BROWSE) {
            std::wstring d = PickFolder(g.main);
            if (!d.empty()) {
                if (GetFileAttributesW((d + L"\\index.html").c_str()) == INVALID_FILE_ATTRIBUTES)
                    MessageBoxW(g.main, L"This folder has no index.html. Setup opens index.html as the first page, so add one before building.",
                                L"SetupBuilder", MB_OK | MB_ICONWARNING);
                SetDlgItemTextW(h, id == IDC_WEBUI_BROWSE ? IDC_WEBUI_DIR : IDC_UWEBUI_DIR, MakeRelative(g.proj, d).c_str());
            }
        }
        return TRUE;
    }
    }
    return FALSE;
}

// ===========================================================================
// Components: the checklist in the Files / Shortcuts / Run editors
// ===========================================================================
static std::wstring SpacedLower(std::wstring s) {
    std::replace(s.begin(), s.end(), L',', L' ');
    return L" " + sp::Lower(s) + L" ";
}

static bool ListHas(const std::wstring& list, const std::wstring& name) {
    return SpacedLower(list).find(L" " + sp::Lower(name) + L" ") != std::wstring::npos;
}

static void InitComponentChecks(HWND dlg, const std::wstring& selected) {
    HWND lv = GetDlgItem(dlg, IDC_E_COMPONENTS);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_CHECKBOXES);
    for (size_t i = 0; i < g.proj.components.size(); ++i) {
        const auto& c = g.proj.components[i];
        std::wstring text = c.desc.empty() ? c.name : c.desc;
        LVITEMW it = {LVIF_TEXT | LVIF_PARAM};
        it.iItem = (int)i;
        it.pszText = text.data();
        it.lParam = (LPARAM)i;
        ListView_InsertItem(lv, &it);
        ListView_SetCheckState(lv, (int)i, ListHas(selected, c.name));
    }
    bool none = g.proj.components.empty();
    EnableWindow(lv, !none);
    SetDlgItemTextW(dlg, IDC_E_COMPNOTE, none ? L"Add components on the Components tab to make this optional."
                                              : L"None ticked: always included. Several: included with any of them.");
}

static std::wstring ReadComponentChecks(HWND dlg) {
    HWND lv = GetDlgItem(dlg, IDC_E_COMPONENTS);
    std::wstring out;
    for (size_t i = 0; i < g.proj.components.size(); ++i)
        if (ListView_GetCheckState(lv, (int)i)) out += (out.empty() ? L"" : L" ") + g.proj.components[i].name;
    return out;
}

// ===========================================================================
// Conditions (Check:): the Condition field and its Insert menu in every editor
// ===========================================================================
static const struct { const wchar_t* label; const wchar_t* text; } kCondTemplates[] = {
    {L"Windows 11 or later", L"minversion(10.0.22000)"},
    {L"Windows version at least...", L"minversion(10.0.19041)"},
    {nullptr, nullptr},
    {L"File exists", L"fileexists({app}\\MyApp.exe)"},
    {L"Folder exists", L"direxists({commonappdata}\\MyApp)"},
    {L"File version at least", L"fileversionatleast({sys}\\vcruntime140.dll, 14.40)"},
    {nullptr, nullptr},
    {L"Registry key exists", L"regkeyexists(HKLM\\SOFTWARE\\Vendor\\Product)"},
    {L"Registry value exists", L"regvalueexists(HKCU\\Software\\Vendor\\Product, Setting)"},
    {L"Registry DWORD at least", L"regdwordatleast(HKLM\\SOFTWARE\\Vendor\\Product, Version, 1)"},
    {nullptr, nullptr},
    {L"Installing for all users", L"allusers"},
    {L"Installing for the current user only", L"currentuser"},
    {L"Setup runs as administrator", L"isadmin"},
    {L"Silent install (/S)", L"silent"},
    {nullptr, nullptr},
    {L"Visual C++ 2015-2022 runtime (x64) is missing",
     L"not regdwordatleast(HKLM\\SOFTWARE\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x64, Installed, 1)"},
};
enum { COND_COMPONENT = ID_COND_FIRST + 100, COND_NOT = ID_COND_FIRST + 99 };

static void InitCheckRow(HWND dlg, const std::wstring& check) {
    SetDlgItemTextW(dlg, IDC_E_CHECK, check.c_str());
    SendDlgItemMessageW(dlg, IDC_E_CHECK, EM_SETCUEBANNER, TRUE, (LPARAM)L"(always)  e.g. minversion(10.0.22000) and not silent");
}

// Shows the Insert menu under the button and adds the choice to the condition
// ("and" when there is one already). The inserted part is selected for editing.
static void InsertCondition(HWND dlg) {
    HMENU m = CreatePopupMenu(), comps = CreatePopupMenu();
    for (size_t i = 0; i < ARRAYSIZE(kCondTemplates); ++i) {
        if (!kCondTemplates[i].label) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        else AppendMenuW(m, MF_STRING, ID_COND_FIRST + i, kCondTemplates[i].label);
    }
    for (size_t i = 0; i < g.proj.components.size(); ++i) {
        const auto& c = g.proj.components[i];
        AppendMenuW(comps, MF_STRING, COND_COMPONENT + i, (c.desc.empty() ? c.name : c.desc).c_str());
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_POPUP | (g.proj.components.empty() ? MF_GRAYED : 0), (UINT_PTR)comps, L"Component is selected");
    std::wstring cur = sp::Trim(GetItemText(dlg, IDC_E_CHECK));
    AppendMenuW(m, MF_STRING | (cur.empty() ? MF_GRAYED : 0), COND_NOT, L"Turn the whole condition around (not ...)");
    RECT r;
    GetWindowRect(GetDlgItem(dlg, IDC_E_CHECK_INSERT), &r);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTALIGN | TPM_TOPALIGN, r.right, r.bottom, 0, dlg, nullptr);
    DestroyMenu(m);  // also destroys the submenu
    if (!cmd) return;
    HWND edit = GetDlgItem(dlg, IDC_E_CHECK);
    if (cmd == COND_NOT) {
        std::wstring s = L"not (" + cur + L")";
        SetWindowTextW(edit, s.c_str());
        SetFocus(edit);
        SendMessageW(edit, EM_SETSEL, 0, -1);
        return;
    }
    std::wstring add = cmd >= COND_COMPONENT ? L"component(" + g.proj.components[cmd - COND_COMPONENT].name + L")"
                                             : kCondTemplates[cmd - ID_COND_FIRST].text;
    std::wstring s = cur.empty() ? add : cur + L" and " + add;
    SetWindowTextW(edit, s.c_str());
    SetFocus(edit);
    SendMessageW(edit, EM_SETSEL, s.size() - add.size(), s.size());
}

// Reads and validates the condition; reports a problem and returns false.
static bool ReadCheckRow(HWND dlg, std::wstring& out) {
    out = sp::Trim(GetItemText(dlg, IDC_E_CHECK));
    if (out.empty()) return true;
    std::set<std::wstring> names;
    for (auto& c : g.proj.components) names.insert(sp::Lower(sp::Trim(c.name)));
    std::wstring err = CheckError(out, names);
    if (err.empty()) return true;
    Error(dlg, L"The condition is not valid:\n\n" + err +
                   L"\n\nUse Insert... for the available functions, combined with and, or, not and parentheses. "
                   L"docs\\project-file.md (Conditions) describes them.");
    SetFocus(GetDlgItem(dlg, IDC_E_CHECK));
    return false;
}

// Calls fn on every Components list in the project.
template <class Fn>
static void ForEachComponentList(Fn fn) {
    for (auto& f : g.proj.files) fn(f.components);
    for (auto& s : g.proj.shortcuts) fn(s.components);
    for (auto& r : g.proj.run) fn(r.components);
    for (auto& r : g.proj.uninstallRun) fn(r.components);
    for (auto& r : g.proj.registry) fn(r.components);
    for (auto& a : g.proj.assocs) fn(a.components);
    for (auto& d : g.proj.uninstallDelete) fn(d.components);
}

// Calls fn on every Check: expression in the project.
template <class Fn>
static void ForEachCheck(Fn fn) {
    for (auto& f : g.proj.files) fn(f.check);
    for (auto& s : g.proj.shortcuts) fn(s.check);
    for (auto& r : g.proj.run) fn(r.check);
    for (auto& r : g.proj.uninstallRun) fn(r.check);
    for (auto& r : g.proj.registry) fn(r.check);
    for (auto& a : g.proj.assocs) fn(a.check);
    for (auto& d : g.proj.uninstallDelete) fn(d.check);
}

// Rewrites component(from) in a condition as component(to); returns how many it found.
static int RenameInCheck(std::wstring& check, const std::wstring& from, const std::wstring* to) {
    int n = 0;
    std::wstring lower = sp::Lower(check);
    for (size_t pos = 0; (pos = lower.find(L"component", pos)) != std::wstring::npos;) {
        size_t open = pos + 9;
        while (open < lower.size() && iswspace(lower[open])) ++open;
        bool word = pos == 0 || !(iswalnum(lower[pos - 1]) || lower[pos - 1] == L'_');
        size_t close = open < lower.size() && lower[open] == L'(' ? lower.find(L')', open) : std::wstring::npos;
        if (!word || close == std::wstring::npos) { pos = open; continue; }
        std::wstring arg = check.substr(open + 1, close - open - 1);
        std::wstring bare = sp::Trim(arg);
        if (bare.size() >= 2 && bare.front() == L'"' && bare.back() == L'"') bare = sp::Trim(bare.substr(1, bare.size() - 2));
        if (IEquals(bare, from)) {
            ++n;
            if (to) {
                check.replace(open + 1, close - open - 1, *to);
                lower = sp::Lower(check);
                close = open + 1 + to->size();
            }
        }
        pos = close + 1;
    }
    return n;
}

static int ComponentCheckUses(const std::wstring& name) {
    int n = 0;
    ForEachCheck([&](std::wstring& c) { n += RenameInCheck(c, name, nullptr); });
    return n;
}

static int ComponentUses(const std::wstring& name) {
    int n = 0;
    ForEachComponentList([&](std::wstring& list) { n += ListHas(list, name); });
    return n;
}

// Renames (to = new name) or removes (to empty) a component in every list.
static void ReplaceComponentRefs(const std::wstring& from, const std::wstring& to) {
    ForEachComponentList([&](std::wstring& list) {
        if (!ListHas(list, from)) return;
        std::wstring spaced = list, out;
        std::replace(spaced.begin(), spaced.end(), L',', L' ');
        for (auto& n : sp::Words(spaced)) {
            std::wstring v = IEquals(n, from) ? to : n;
            if (!v.empty()) out += (out.empty() ? L"" : L" ") + v;
        }
        list = out;
    });
}

// ===========================================================================
// Components page
// ===========================================================================
static const wchar_t* const kCompModes[] = {L"Optional, selected by default", L"Optional, not selected by default",
                                            L"Required (always installed)"};

static int CompMode(const std::wstring& flags) { return HasFlag(flags, L"fixed") ? 2 : HasFlag(flags, L"unchecked") ? 1 : 0; }

static void RefreshComponents(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    const wchar_t* shortMode[] = {L"Selected", L"Not selected", L"Required"};
    for (auto& c : g.proj.components) {
        int uses = ComponentUses(c.name) + ComponentCheckUses(c.name);
        rows.push_back({c.desc, c.name, shortMode[CompMode(c.flags)], uses ? std::to_wstring(uses) : L"-"});
    }
    SetRows(g.pages[PAGE_COMPONENTS], rows, select);
}

struct CompEdit {
    sp::ComponentEntry e;
    int index;  // -1 = new
};

static INT_PTR CALLBACK ComponentEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    CompEdit* c = (CompEdit*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG:
        SetWindowLongPtrW(h, DWLP_USER, lp);
        c = (CompEdit*)lp;
        SetDlgItemTextW(h, IDC_E_DESC, c->e.desc.c_str());
        SetDlgItemTextW(h, IDC_E_NAME, c->e.name.c_str());
        SendDlgItemMessageW(h, IDC_E_DESC, EM_SETCUEBANNER, TRUE, (LPARAM)L"e.g. German language pack");
        SendDlgItemMessageW(h, IDC_E_NAME, EM_SETCUEBANNER, TRUE, (LPARAM)L"(from the description)");
        for (auto* m : kCompModes) SendDlgItemMessageW(h, IDC_E_COMPMODE, CB_ADDSTRING, 0, (LPARAM)m);
        SendDlgItemMessageW(h, IDC_E_COMPMODE, CB_SETCURSEL, CompMode(c->e.flags), 0);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK: {
            std::wstring desc = sp::Trim(GetItemText(h, IDC_E_DESC)), name = sp::Lower(sp::Trim(GetItemText(h, IDC_E_NAME)));
            if (desc.empty() && name.empty()) { Error(h, L"Please enter a description."); break; }
            if (name.empty()) {  // "German language pack" -> "german-language-pack"
                for (wchar_t ch : sp::Lower(desc)) {
                    if (iswalnum(ch) && ch < 128) name += ch;
                    else if (!name.empty() && name.back() != L'-') name += L'-';
                }
                while (!name.empty() && name.back() == L'-') name.pop_back();
                if (name.empty()) name = L"component";
            }
            if (name.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789_-.") != std::wstring::npos) {
                Error(h, L"The name may only contain letters a-z, digits, _ - and .");
                break;
            }
            bool taken = false;
            for (size_t i = 0; i < g.proj.components.size(); ++i)
                if ((int)i != c->index && IEquals(g.proj.components[i].name, name)) taken = true;
            if (taken) { Error(h, L"Another component already has this name."); break; }
            int mode = (int)SendDlgItemMessageW(h, IDC_E_COMPMODE, CB_GETCURSEL, 0, 0);
            c->e.desc = desc;
            c->e.name = name;
            c->e.flags = mode == 2 ? L"fixed" : mode == 1 ? L"unchecked" : L"";
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void EditComponent(int i, bool isNew) {
    CompEdit c;
    c.index = isNew ? -1 : i;
    if (!isNew) c.e = g.proj.components[i];
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_COMPONENT), g.main, ComponentEditProc, (LPARAM)&c) != IDOK) return;
    if (isNew) {
        g.proj.components.push_back(c.e);
        i = (int)g.proj.components.size() - 1;
    } else {
        std::wstring old = g.proj.components[i].name;
        if (!IEquals(old, c.e.name)) {
            ReplaceComponentRefs(old, c.e.name);
            ForEachCheck([&](std::wstring& check) { RenameInCheck(check, old, &c.e.name); });
        }
        g.proj.components[i] = c.e;
    }
    MarkDirty();
    RefreshAllLists();
    RefreshComponents(i);
}

static void RemoveComponent(int i) {
    if (i < 0) return;
    std::wstring name = g.proj.components[i].name;
    if (int checks = ComponentCheckUses(name)) {
        Error(g.main, std::to_wstring(checks) + L" condition" + (checks == 1 ? L" uses" : L"s use") + L" component(" + name +
                          L"). Change " + (checks == 1 ? L"it" : L"them") + L" first, then remove the component.");
        return;
    }
    int uses = ComponentUses(name);
    if (uses) {
        std::wstring q = std::to_wstring(uses) + L" entr" + (uses == 1 ? L"y uses" : L"ies use") + L" \"" +
                         g.proj.components[i].desc + L"\".\n\nRemove the component? Those entries are then no longer tied to it "
                         L"(an entry with no other component is always included).";
        if (MessageBoxW(g.main, q.c_str(), L"SetupBuilder", MB_YESNO | MB_ICONWARNING) != IDYES) return;
        ReplaceComponentRefs(name, L"");
    }
    g.proj.components.erase(g.proj.components.begin() + i);
    MarkDirty();
    RefreshAllLists();
    RefreshComponents(std::min(i, (int)g.proj.components.size() - 1));
}

// ===========================================================================
// Files page
// ===========================================================================
static void RefreshFiles(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    for (auto& f : g.proj.files) {
        std::wstring opt;
        auto add = [&](const wchar_t* s) { opt += (opt.empty() ? L"" : L", ") + std::wstring(s); };
        if (f.recurse) add(L"subfolders");
        if (HasFlag(f.flags, L"onlyifdoesntexist")) add(L"don't replace");
        if (HasFlag(f.flags, L"uninsneveruninstall")) add(L"keep on uninstall");
        rows.push_back({f.source, f.destDir, opt, OnlyWhen(f.components, f.check)});
    }
    SetRows(g.pages[PAGE_FILES], rows, select);
}

static INT_PTR CALLBACK FileEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    FileEntry* e = (FileEntry*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG:
        SetWindowLongPtrW(h, DWLP_USER, lp);
        e = (FileEntry*)lp;
        SetDlgItemTextW(h, IDC_E_SOURCE, e->source.c_str());
        SetDlgItemTextW(h, IDC_E_DEST, e->destDir.c_str());
        SendDlgItemMessageW(h, IDC_E_DEST, EM_SETCUEBANNER, TRUE, (LPARAM)L"{app}, {app}\\data, {appdata}\\MyApp, {tmp} ...");
        Check(h, IDC_E_RECURSE, e->recurse);
        Check(h, IDC_E_KEEPEXISTING, HasFlag(e->flags, L"onlyifdoesntexist"));
        Check(h, IDC_E_NEVERUNINST, HasFlag(e->flags, L"uninsneveruninstall"));
        InitComponentChecks(h, e->components);
        InitCheckRow(h, e->check);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_E_CHECK_INSERT: InsertCondition(h); break;
        case IDC_E_SOURCE_FILE: {
            auto f = OpenFiles(h, {{L"All files", L"*.*"}}, false);
            if (!f.empty()) SetDlgItemTextW(h, IDC_E_SOURCE, MakeRelative(g.proj, f[0]).c_str());
            break;
        }
        case IDC_E_SOURCE_FOLDER: {
            std::wstring d = PickFolder(h);
            if (!d.empty()) {
                SetDlgItemTextW(h, IDC_E_SOURCE, (MakeRelative(g.proj, d) + L"\\*").c_str());
                Check(h, IDC_E_RECURSE, true);
            }
            break;
        }
        case IDOK: {
            std::wstring src = sp::Trim(GetItemText(h, IDC_E_SOURCE)), dest = sp::Trim(GetItemText(h, IDC_E_DEST));
            if (src.empty()) { Error(h, L"Please enter a source file, folder or wildcard."); break; }
            if (dest.empty()) dest = L"{app}";
            if (dest[0] != L'{') {
                Error(h, L"The destination must start with a folder constant: {app} (or a folder inside it, e.g. {app}\\data), "
                         L"{appdata}, {localappdata}, {commonappdata}, {autoappdata}, {userdocs}, {pf}, {userpf}, {autopf} or {tmp}.");
                break;
            }
            std::wstring check;
            if (!ReadCheckRow(h, check)) break;
            e->source = src;
            e->destDir = dest;
            e->recurse = IsChecked(h, IDC_E_RECURSE);
            SetFlag(e->flags, L"onlyifdoesntexist", IsChecked(h, IDC_E_KEEPEXISTING));
            SetFlag(e->flags, L"uninsneveruninstall", IsChecked(h, IDC_E_NEVERUNINST));
            e->check = check;
            e->components = ReadComponentChecks(h);
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void AddFileEntries(const std::vector<std::wstring>& paths) {
    for (auto& p : paths) {
        DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) continue;
        FileEntry e;
        if (a & FILE_ATTRIBUTE_DIRECTORY) {
            e.source = MakeRelative(g.proj, p) + L"\\*";
            e.recurse = true;
            if (!g.proj.files.empty()) e.destDir = L"{app}\\" + p.substr(p.find_last_of(L'\\') + 1);
        } else {
            e.source = MakeRelative(g.proj, p);
        }
        g.proj.files.push_back(e);
    }
    MarkDirty();
    RefreshFiles((int)g.proj.files.size() - 1);
}

static void EditFile(int i) {
    if (i < 0) return;
    FileEntry e = g.proj.files[i];
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_FILE), g.main, FileEditProc, (LPARAM)&e) == IDOK) {
        g.proj.files[i] = e;
        MarkDirty();
        RefreshFiles(i);
    }
}

// ===========================================================================
// Shortcuts page
// ===========================================================================
static std::wstring LocationLabel(const std::wstring& v) {
    for (int i = 0; i < 3; ++i) if (IEquals(v, kLocValues[i])) return kLocLabels[i];
    return v;
}

static void RefreshShortcuts(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    for (auto& s : g.proj.shortcuts) {
        std::wstring opt = HasFlag(s.flags, L"optional") ? (HasFlag(s.flags, L"unchecked") ? L"Yes (unchecked)" : L"Yes") : L"";
        rows.push_back({s.name, LocationLabel(s.location), s.target, opt, OnlyWhen(s.components, s.check)});
    }
    SetRows(g.pages[PAGE_SHORTCUTS], rows, select);
}

static INT_PTR CALLBACK ShortcutEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    ShortcutEntry* e = (ShortcutEntry*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, DWLP_USER, lp);
        e = (ShortcutEntry*)lp;
        SetDlgItemTextW(h, IDC_E_NAME, e->name.c_str());
        int loc = 0;
        for (int i = 0; i < 3; ++i) {
            SendDlgItemMessageW(h, IDC_E_LOCATION, CB_ADDSTRING, 0, (LPARAM)kLocLabels[i]);
            if (IEquals(e->location, kLocValues[i])) loc = i;
        }
        SendDlgItemMessageW(h, IDC_E_LOCATION, CB_SETCURSEL, loc, 0);
        FillFileCombo(GetDlgItem(h, IDC_E_TARGET), e->target, false);
        SetDlgItemTextW(h, IDC_E_PARAMS, e->params.c_str());
        SetDlgItemTextW(h, IDC_E_WORKDIR, e->workDir.c_str());
        SendDlgItemMessageW(h, IDC_E_WORKDIR, EM_SETCUEBANNER, TRUE, (LPARAM)L"(default) the target's folder");
        FillFileCombo(GetDlgItem(h, IDC_E_ICON), e->icon, false);
        SendDlgItemMessageW(h, IDC_E_ICON, CB_SETCUEBANNER, 0, (LPARAM)L"(default) the target's icon");
        SetDlgItemTextW(h, IDC_E_DESC, e->desc.c_str());
        SendDlgItemMessageW(h, IDC_E_DESC, EM_SETCUEBANNER, TRUE, (LPARAM)L"(default) Create a desktop shortcut");
        InitCheckRow(h, e->check);
        Check(h, IDC_E_OPTIONAL, HasFlag(e->flags, L"optional"));
        Check(h, IDC_E_UNCHECKED, HasFlag(e->flags, L"unchecked"));
        EnableWindow(GetDlgItem(h, IDC_E_UNCHECKED), IsChecked(h, IDC_E_OPTIONAL));
        EnableWindow(GetDlgItem(h, IDC_E_DESC), IsChecked(h, IDC_E_OPTIONAL));
        InitComponentChecks(h, e->components);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_E_OPTIONAL:
            EnableWindow(GetDlgItem(h, IDC_E_UNCHECKED), IsChecked(h, IDC_E_OPTIONAL));
            EnableWindow(GetDlgItem(h, IDC_E_DESC), IsChecked(h, IDC_E_OPTIONAL));
            break;
        case IDC_E_CHECK_INSERT: InsertCondition(h); break;
        case IDOK: {
            std::wstring name = sp::Trim(GetItemText(h, IDC_E_NAME)), target = sp::Trim(GetItemText(h, IDC_E_TARGET));
            if (name.empty() || target.empty()) { Error(h, L"Please enter a name and a target."); break; }
            if (name.find(L"..") != std::wstring::npos || name.find(L':') != std::wstring::npos) {
                Error(h, L"The shortcut name cannot contain \"..\" or \":\".");
                break;
            }
            std::wstring check;
            if (!ReadCheckRow(h, check)) break;
            int loc = (int)SendDlgItemMessageW(h, IDC_E_LOCATION, CB_GETCURSEL, 0, 0);
            e->name = name;
            e->location = kLocValues[loc < 0 ? 0 : loc];
            e->target = target;
            e->params = GetItemText(h, IDC_E_PARAMS);
            e->workDir = sp::Trim(GetItemText(h, IDC_E_WORKDIR));
            e->icon = sp::Trim(GetItemText(h, IDC_E_ICON));
            e->check = check;
            bool optional = IsChecked(h, IDC_E_OPTIONAL);
            e->desc = optional ? GetItemText(h, IDC_E_DESC) : L"";
            e->flags = optional ? (IsChecked(h, IDC_E_UNCHECKED) ? L"optional unchecked" : L"optional") : L"";
            e->components = ReadComponentChecks(h);
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void EditShortcut(int i, bool isNew) {
    ShortcutEntry e;
    if (isNew) {
        e.name = g.proj.Get(L"AppName");
        e.location = L"startmenu";
    } else {
        e = g.proj.shortcuts[i];
    }
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_SHORTCUT), g.main, ShortcutEditProc, (LPARAM)&e) != IDOK) return;
    if (isNew) { g.proj.shortcuts.push_back(e); i = (int)g.proj.shortcuts.size() - 1; }
    else g.proj.shortcuts[i] = e;
    MarkDirty();
    RefreshShortcuts(i);
}

// ===========================================================================
// Run page (shows [Run] then [UninstallRun])
// ===========================================================================
enum { WHEN_INSTALL, WHEN_FINISH, WHEN_UNINSTALL };

struct RunRef { bool uninstall; size_t index; };

static std::vector<RunRef> RunRows() {
    std::vector<RunRef> v;
    for (size_t i = 0; i < g.proj.run.size(); ++i) v.push_back({false, i});
    for (size_t i = 0; i < g.proj.uninstallRun.size(); ++i) v.push_back({true, i});
    return v;
}

static std::wstring NoAmp(const std::wstring& s) {  // "&Launch" -> "Launch", "&&" -> "&"
    std::wstring r;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'&') { if (i + 1 < s.size() && s[i + 1] == L'&') r += s[++i]; continue; }
        r += s[i];
    }
    return r;
}

static void RefreshRun(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    for (auto& r : g.proj.run)
        rows.push_back({HasFlag(r.flags, L"postinstall") ? L"Finish page" : L"During install", r.file, r.params, NoAmp(r.desc),
                        OnlyWhen(r.components, r.check)});
    for (auto& r : g.proj.uninstallRun)
        rows.push_back({L"Before uninstall", r.file, r.params, NoAmp(r.desc), OnlyWhen(r.components, r.check)});
    SetRows(g.pages[PAGE_RUN], rows, select);
}

struct RunEdit {
    RunEntry e;
    int when;
};

static void UpdateRunControls(HWND h) {
    int when = (int)SendDlgItemMessageW(h, IDC_E_WHEN, CB_GETCURSEL, 0, 0);
    EnableWindow(GetDlgItem(h, IDC_E_WAIT), when != WHEN_FINISH);
    EnableWindow(GetDlgItem(h, IDC_E_ASORIGINAL), when == WHEN_INSTALL && !IsChecked(h, IDC_E_WAIT));
    EnableWindow(GetDlgItem(h, IDC_E_CHECKED), when == WHEN_FINISH);
    EnableWindow(GetDlgItem(h, IDC_E_SKIPSILENT), when == WHEN_FINISH);
    EnableWindow(GetDlgItem(h, IDC_E_ASADMIN), when == WHEN_FINISH);
    SetDlgItemTextW(h, IDC_E_DESC_LABEL, when == WHEN_FINISH ? L"Checkbox te&xt:" : L"Status te&xt:");
    SendDlgItemMessageW(h, IDC_E_DESC, EM_SETCUEBANNER, TRUE,
                        (LPARAM)(when == WHEN_FINISH ? L"(default) Run <program name>" : L"(optional) e.g. Installing runtime..."));
}

static INT_PTR CALLBACK RunEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    RunEdit* r = (RunEdit*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, DWLP_USER, lp);
        r = (RunEdit*)lp;
        for (auto* s : {L"During installation (after files are copied)", L"Finish page checkbox (after setup)",
                        L"Before uninstalling"})
            SendDlgItemMessageW(h, IDC_E_WHEN, CB_ADDSTRING, 0, (LPARAM)s);
        SendDlgItemMessageW(h, IDC_E_WHEN, CB_SETCURSEL, r->when, 0);
        FillFileCombo(GetDlgItem(h, IDC_E_FILENAME), r->e.file, true);
        SetDlgItemTextW(h, IDC_E_PARAMS, r->e.params.c_str());
        SetDlgItemTextW(h, IDC_E_WORKDIR, r->e.workDir.c_str());
        SendDlgItemMessageW(h, IDC_E_WORKDIR, EM_SETCUEBANNER, TRUE, (LPARAM)L"(default) the program's folder");
        SetDlgItemTextW(h, IDC_E_DESC, r->e.desc.c_str());
        Check(h, IDC_E_WAIT, !HasFlag(r->e.flags, L"nowait"));
        Check(h, IDC_E_HIDDEN, HasFlag(r->e.flags, L"hidewindow"));
        Check(h, IDC_E_CHECKED, !HasFlag(r->e.flags, L"unchecked"));
        Check(h, IDC_E_SKIPSILENT, HasFlag(r->e.flags, L"skipifsilent"));
        Check(h, IDC_E_ASADMIN, HasFlag(r->e.flags, L"runascurrentuser"));
        Check(h, IDC_E_ASORIGINAL, HasFlag(r->e.flags, L"runasoriginaluser"));
        UpdateRunControls(h);
        InitComponentChecks(h, r->e.components);
        InitCheckRow(h, r->e.check);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_E_WHEN:
            if (HIWORD(wp) == CBN_SELCHANGE) UpdateRunControls(h);
            break;
        case IDC_E_WAIT: UpdateRunControls(h); break;
        case IDC_E_CHECK_INSERT: InsertCondition(h); break;
        case IDOK: {
            std::wstring file = sp::Trim(GetItemText(h, IDC_E_FILENAME));
            if (file.empty()) { Error(h, L"Please enter the program to run."); break; }
            std::wstring check;
            if (!ReadCheckRow(h, check)) break;
            r->e.check = check;
            int when = (int)SendDlgItemMessageW(h, IDC_E_WHEN, CB_GETCURSEL, 0, 0);
            std::wstring flags;
            auto add = [&](const wchar_t* f) { if (!flags.empty()) flags += L' '; flags += f; };
            if (when == WHEN_FINISH) {
                add(L"postinstall");
                if (!IsChecked(h, IDC_E_CHECKED)) add(L"unchecked");
                if (IsChecked(h, IDC_E_SKIPSILENT)) add(L"skipifsilent");
                if (IsChecked(h, IDC_E_ASADMIN)) add(L"runascurrentuser");
            } else {
                if (!IsChecked(h, IDC_E_WAIT)) add(L"nowait");
                if (when == WHEN_INSTALL && !IsChecked(h, IDC_E_WAIT) && IsChecked(h, IDC_E_ASORIGINAL)) add(L"runasoriginaluser");
            }
            if (IsChecked(h, IDC_E_HIDDEN)) add(L"hidewindow");
            r->e.file = file;
            r->e.params = GetItemText(h, IDC_E_PARAMS);
            r->e.workDir = GetItemText(h, IDC_E_WORKDIR);
            r->e.desc = GetItemText(h, IDC_E_DESC);
            r->e.flags = flags;
            r->e.components = ReadComponentChecks(h);
            r->when = when;
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void EditRun(int row, bool isNew) {
    RunEdit r;
    RunRef ref = {false, 0};
    if (isNew) {
        r.when = WHEN_FINISH;
        r.e.flags = L"postinstall";
        r.e.desc = L"&Launch " + g.proj.Get(L"AppName");
    } else {
        ref = RunRows()[row];
        r.e = ref.uninstall ? g.proj.uninstallRun[ref.index] : g.proj.run[ref.index];
        r.when = ref.uninstall ? WHEN_UNINSTALL : HasFlag(r.e.flags, L"postinstall") ? WHEN_FINISH : WHEN_INSTALL;
    }
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_RUN), g.main, RunEditProc, (LPARAM)&r) != IDOK) return;
    bool toUninstall = r.when == WHEN_UNINSTALL;
    if (!isNew) {
        if (ref.uninstall == toUninstall) {
            (toUninstall ? g.proj.uninstallRun : g.proj.run)[ref.index] = r.e;
            MarkDirty();
            RefreshRun(row);
            return;
        }
        auto& from = ref.uninstall ? g.proj.uninstallRun : g.proj.run;  // moved between sections
        from.erase(from.begin() + ref.index);
    }
    auto& to = toUninstall ? g.proj.uninstallRun : g.proj.run;
    to.push_back(r.e);
    MarkDirty();
    RefreshRun(toUninstall ? (int)(g.proj.run.size() + g.proj.uninstallRun.size() - 1) : (int)g.proj.run.size() - 1);
}

// ===========================================================================
// Registry page
// ===========================================================================
static const wchar_t* const kRootValues[] = {L"HKA", L"HKCU", L"HKLM"};
static const wchar_t* const kRootLabels[] = {L"HKA: like the installation (HKLM for all users, else HKCU)",
                                             L"HKCU: the current user", L"HKLM: the computer (all-users installs only)"};
static const wchar_t* const kTypeValues[] = {L"none", L"string", L"expandsz", L"multisz", L"dword", L"qword"};
static const wchar_t* const kTypeLabels[] = {L"Key only (no value)", L"String", L"Expandable string (%VARIABLES%)",
                                             L"Multi-string (separate the strings with {break})", L"DWORD (32-bit number)",
                                             L"QWORD (64-bit number)"};

static std::wstring RegType(const sp::RegistryEntry& r) {
    std::wstring t = sp::Lower(sp::Trim(r.type));
    return !t.empty() ? t : r.name.empty() && r.data.empty() ? L"none" : L"string";
}

static void RefreshRegistry(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    for (auto& r : g.proj.registry) {
        std::wstring type = RegType(r);
        std::wstring value = type == L"none" ? L"(key only)" : r.name.empty() ? L"(Default)" : r.name;
        std::wstring root = sp::Trim(r.root);
        for (auto& c : root) c = towupper(c);
        rows.push_back({root + L"\\" + r.subkey, value, type == L"none" ? L"" : r.data, OnlyWhen(r.components, r.check)});
    }
    SetRows(g.pages[PAGE_REGISTRY], rows, select);
}

static void UpdateRegistryControls(HWND h) {
    int t = (int)SendDlgItemMessageW(h, IDC_E_VALTYPE, CB_GETCURSEL, 0, 0);
    bool value = t > 0;
    for (int id : {IDC_E_VALNAME, IDC_E_VALDATA, IDC_E_NOREPLACE}) EnableWindow(GetDlgItem(h, id), value);
    bool whole = IsChecked(h, IDC_E_DELKEY);
    EnableWindow(GetDlgItem(h, IDC_E_DELVALUE), value && !whole);
    EnableWindow(GetDlgItem(h, IDC_E_DELKEYEMPTY), !whole);
    const wchar_t* cue = t == 3 ? L"first{break}second" : t >= 4 ? L"a number, e.g. 1 or 0x10" : L"e.g. {app}";
    SendDlgItemMessageW(h, IDC_E_VALDATA, EM_SETCUEBANNER, TRUE, (LPARAM)cue);
}

static INT_PTR CALLBACK RegistryEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* e = (sp::RegistryEntry*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, DWLP_USER, lp);
        e = (sp::RegistryEntry*)lp;
        int root = 0, type = 1;
        for (int i = 0; i < 3; ++i) {
            SendDlgItemMessageW(h, IDC_E_ROOT, CB_ADDSTRING, 0, (LPARAM)kRootLabels[i]);
            if (IEquals(sp::Trim(e->root), kRootValues[i])) root = i;
        }
        std::wstring t = RegType(*e);
        for (int i = 0; i < (int)ARRAYSIZE(kTypeValues); ++i) {
            SendDlgItemMessageW(h, IDC_E_VALTYPE, CB_ADDSTRING, 0, (LPARAM)kTypeLabels[i]);
            if (t == kTypeValues[i]) type = i;
        }
        SendDlgItemMessageW(h, IDC_E_ROOT, CB_SETCURSEL, root, 0);
        SendDlgItemMessageW(h, IDC_E_VALTYPE, CB_SETCURSEL, type, 0);
        SetDlgItemTextW(h, IDC_E_SUBKEY, e->subkey.c_str());
        SendDlgItemMessageW(h, IDC_E_SUBKEY, EM_SETCUEBANNER, TRUE, (LPARAM)L"Software\\My Company\\My App");
        SetDlgItemTextW(h, IDC_E_VALNAME, e->name.c_str());
        SendDlgItemMessageW(h, IDC_E_VALNAME, EM_SETCUEBANNER, TRUE, (LPARAM)L"(empty) the key's default value");
        SetDlgItemTextW(h, IDC_E_VALDATA, e->data.c_str());
        Check(h, IDC_E_NOREPLACE, HasFlag(e->flags, L"createvalueifdoesntexist"));
        Check(h, IDC_E_DELVALUE, HasFlag(e->flags, L"uninsdeletevalue"));
        Check(h, IDC_E_DELKEYEMPTY, HasFlag(e->flags, L"uninsdeletekeyifempty"));
        Check(h, IDC_E_DELKEY, HasFlag(e->flags, L"uninsdeletekey"));
        InitComponentChecks(h, e->components);
        InitCheckRow(h, e->check);
        UpdateRegistryControls(h);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_E_VALTYPE:
            if (HIWORD(wp) == CBN_SELCHANGE) UpdateRegistryControls(h);
            break;
        case IDC_E_DELKEY: UpdateRegistryControls(h); break;
        case IDC_E_CHECK_INSERT: InsertCondition(h); break;
        case IDOK: {
            std::wstring sub = sp::Trim(GetItemText(h, IDC_E_SUBKEY));
            std::replace(sub.begin(), sub.end(), L'/', L'\\');
            while (!sub.empty() && sub.front() == L'\\') sub.erase(0, 1);
            while (!sub.empty() && sub.back() == L'\\') sub.pop_back();
            if (sub.empty()) { Error(h, L"Please enter the registry key, e.g. Software\\My Company\\My App."); break; }
            for (auto* r : {L"HKEY_", L"HKCU\\", L"HKLM\\", L"HKCR\\", L"HKU\\", L"HKCC\\", L"HKA\\"})
                if (sp::IStartsWith(sub, r)) { Error(h, L"Choose the root above and enter the key without it, e.g. Software\\My Company\\My App."); sub.clear(); break; }
            if (sub.empty()) break;
            int type = (int)SendDlgItemMessageW(h, IDC_E_VALTYPE, CB_GETCURSEL, 0, 0);
            std::wstring data = GetItemText(h, IDC_E_VALDATA);
            if (type >= 4 && data.find(L'{') == std::wstring::npos) {
                std::wstring d = sp::Trim(data);
                bool hex = sp::IStartsWith(d, L"0x");
                if (d.empty() || d.find_first_not_of(hex ? L"0123456789abcdefABCDEF" : L"0123456789", hex ? 2 : 0) != std::wstring::npos) {
                    Error(h, L"The value data must be a number, in decimal or as 0x hex.");
                    break;
                }
            }
            std::wstring check;
            if (!ReadCheckRow(h, check)) break;
            int root = (int)SendDlgItemMessageW(h, IDC_E_ROOT, CB_GETCURSEL, 0, 0);
            e->root = kRootValues[root < 0 ? 0 : root];
            e->subkey = sub;
            e->type = type > 0 ? kTypeValues[type] : (e->type.empty() ? L"" : L"none");
            e->name = type > 0 ? GetItemText(h, IDC_E_VALNAME) : L"";
            e->data = type > 0 ? data : L"";
            bool whole = IsChecked(h, IDC_E_DELKEY);
            SetFlag(e->flags, L"createvalueifdoesntexist", type > 0 && IsChecked(h, IDC_E_NOREPLACE));
            SetFlag(e->flags, L"uninsdeletevalue", type > 0 && !whole && IsChecked(h, IDC_E_DELVALUE));
            SetFlag(e->flags, L"uninsdeletekeyifempty", !whole && IsChecked(h, IDC_E_DELKEYEMPTY));
            SetFlag(e->flags, L"uninsdeletekey", whole);
            e->components = ReadComponentChecks(h);
            e->check = check;
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void EditRegistry(int i, bool isNew) {
    sp::RegistryEntry e;
    if (isNew) {
        std::wstring pub = sp::Trim(g.proj.Get(L"AppPublisher")), app = sp::Trim(g.proj.Get(L"AppName", L"My App"));
        e.root = L"HKA";
        e.subkey = L"Software\\" + (pub.empty() ? app : pub + L"\\" + app);
    } else {
        e = g.proj.registry[i];
    }
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_REGISTRY), g.main, RegistryEditProc, (LPARAM)&e) != IDOK) return;
    if (isNew) { g.proj.registry.push_back(e); i = (int)g.proj.registry.size() - 1; }
    else g.proj.registry[i] = e;
    MarkDirty();
    RefreshRegistry(i);
}

// ===========================================================================
// File types page ([Associations])
// ===========================================================================
static void RefreshAssocs(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    for (auto& a : g.proj.assocs)
        rows.push_back({a.ext.empty() ? a.protocol + L"://" : a.ext, a.desc, a.target, OnlyWhen(a.components, a.check)});
    SetRows(g.pages[PAGE_ASSOCS], rows, select);
}

static void UpdateAssocControls(HWND h) {
    bool proto = SendDlgItemMessageW(h, IDC_E_KIND, CB_GETCURSEL, 0, 0) == 1;
    SetDlgItemTextW(h, IDC_E_KEY_LABEL, proto ? L"Protoco&l:" : L"E&xtension:");
    SendDlgItemMessageW(h, IDC_E_KEY, EM_SETCUEBANNER, TRUE, (LPARAM)(proto ? L"myapp  (for myapp://... links)" : L".mydoc"));
    EnableWindow(GetDlgItem(h, IDC_E_PROGID), !proto);
    std::wstring app = g.proj.Get(L"AppName", L"MyApp");
    std::wstring cue = L"(default) " + (proto ? app : app + L" file");
    SendDlgItemMessageW(h, IDC_E_DESC, EM_SETCUEBANNER, TRUE, (LPARAM)cue.c_str());
}

static INT_PTR CALLBACK AssocEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* a = (sp::AssocEntry*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, DWLP_USER, lp);
        a = (sp::AssocEntry*)lp;
        SendDlgItemMessageW(h, IDC_E_KIND, CB_ADDSTRING, 0, (LPARAM)L"File type (extension)");
        SendDlgItemMessageW(h, IDC_E_KIND, CB_ADDSTRING, 0, (LPARAM)L"Link protocol (myapp://...)");
        bool proto = a->ext.empty() && !a->protocol.empty();
        SendDlgItemMessageW(h, IDC_E_KIND, CB_SETCURSEL, proto ? 1 : 0, 0);
        SetDlgItemTextW(h, IDC_E_KEY, (proto ? a->protocol : a->ext).c_str());
        SetDlgItemTextW(h, IDC_E_DESC, a->desc.c_str());
        FillFileCombo(GetDlgItem(h, IDC_E_TARGET), a->target, false);
        SetDlgItemTextW(h, IDC_E_PARAMS, a->params.c_str());
        SendDlgItemMessageW(h, IDC_E_PARAMS, EM_SETCUEBANNER, TRUE, (LPARAM)L"(default) \"%1\": the file or link");
        SetDlgItemTextW(h, IDC_E_ICON, a->icon.c_str());
        SendDlgItemMessageW(h, IDC_E_ICON, EM_SETCUEBANNER, TRUE, (LPARAM)L"(default) the target's icon; or file,index");
        SetDlgItemTextW(h, IDC_E_PROGID, a->progId.c_str());
        std::wstring id = g.proj.Get(L"AppId", g.proj.Get(L"AppName", L"MyApp"));
        id.erase(std::remove_if(id.begin(), id.end(), iswspace), id.end());  // as the builder does
        SendDlgItemMessageW(h, IDC_E_PROGID, EM_SETCUEBANNER, TRUE, (LPARAM)(L"(default) " + id + L".<extension>").c_str());
        InitComponentChecks(h, a->components);
        InitCheckRow(h, a->check);
        UpdateAssocControls(h);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_E_KIND:
            if (HIWORD(wp) == CBN_SELCHANGE) UpdateAssocControls(h);
            break;
        case IDC_E_CHECK_INSERT: InsertCondition(h); break;
        case IDOK: {
            bool proto = SendDlgItemMessageW(h, IDC_E_KIND, CB_GETCURSEL, 0, 0) == 1;
            std::wstring key = sp::Lower(sp::Trim(GetItemText(h, IDC_E_KEY))), target = sp::Trim(GetItemText(h, IDC_E_TARGET));
            if (proto) {
                if (key.size() > 3 && key.compare(key.size() - 3, 3, L"://") == 0) key.resize(key.size() - 3);
                if (key.empty() || !iswalpha(key[0]) || key.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789+-.") != std::wstring::npos) {
                    Error(h, L"The protocol must be a URL scheme such as myapp: letters, digits, + - and . only.");
                    break;
                }
                bool reserved = false;
                for (auto* r : {L"http", L"https", L"file", L"ftp", L"mailto", L"ms-settings"}) reserved |= key == r;
                if (reserved) { Error(h, L"The " + key + L" protocol belongs to Windows or the browser."); break; }
            } else {
                if (!key.empty() && key[0] != L'.') key = L"." + key;
                if (key.size() < 2 || key.find_first_of(L"\\/:*?\"<>| ", 0) != std::wstring::npos) {
                    Error(h, L"Please enter a file extension such as .mydoc.");
                    break;
                }
            }
            if (target.empty()) { Error(h, L"Please enter the program that opens it, e.g. {app}\\MyApp.exe."); break; }
            std::wstring progId = sp::Trim(GetItemText(h, IDC_E_PROGID));
            if (!proto && progId.find_first_of(L"\\/ ") != std::wstring::npos) { Error(h, L"The ProgId cannot contain \\, / or spaces."); break; }
            std::wstring check;
            if (!ReadCheckRow(h, check)) break;
            a->ext = proto ? L"" : key;
            a->protocol = proto ? key : L"";
            a->progId = proto ? L"" : progId;
            a->desc = sp::Trim(GetItemText(h, IDC_E_DESC));
            a->target = target;
            a->params = GetItemText(h, IDC_E_PARAMS);
            a->icon = sp::Trim(GetItemText(h, IDC_E_ICON));
            a->components = ReadComponentChecks(h);
            a->check = check;
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void EditAssoc(int i, bool isNew) {
    sp::AssocEntry a;
    if (isNew) {
        for (auto& f : ListInstalledFiles(g.proj, 500)) {
            std::wstring l = sp::Lower(f);
            if (l.size() > 4 && l.compare(l.size() - 4, 4, L".exe") == 0) { a.target = f; break; }
        }
    } else {
        a = g.proj.assocs[i];
    }
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_ASSOC), g.main, AssocEditProc, (LPARAM)&a) != IDOK) return;
    if (isNew) { g.proj.assocs.push_back(a); i = (int)g.proj.assocs.size() - 1; }
    else g.proj.assocs[i] = a;
    MarkDirty();
    RefreshAssocs(i);
}

// ===========================================================================
// Cleanup page ([UninstallDelete])
// ===========================================================================
static const wchar_t* const kDelTypeValues[] = {L"filesandordirs", L"files", L"dirifempty"};
static const wchar_t* const kDelTypeLabels[] = {L"Files and folders (with everything in them)", L"Files only",
                                                L"The folder, if it is empty"};

static std::wstring DelTypeLabel(const std::wstring& t) {
    const wchar_t* shortLabels[] = {L"Files and folders", L"Files", L"Folder if empty"};
    for (int i = 0; i < 3; ++i) if (IEquals(t, kDelTypeValues[i])) return shortLabels[i];
    return t;
}

static void RefreshCleanup(int select = -1) {
    std::vector<std::vector<std::wstring>> rows;
    for (auto& d : g.proj.uninstallDelete) rows.push_back({d.name, DelTypeLabel(d.type), OnlyWhen(d.components, d.check)});
    SetRows(g.pages[PAGE_CLEANUP], rows, select);
}

static INT_PTR CALLBACK CleanupEditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* d = (sp::UninstallDeleteEntry*)GetWindowLongPtrW(h, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, DWLP_USER, lp);
        d = (sp::UninstallDeleteEntry*)lp;
        int sel = 0;
        for (int i = 0; i < 3; ++i) {
            SendDlgItemMessageW(h, IDC_E_DELTYPE, CB_ADDSTRING, 0, (LPARAM)kDelTypeLabels[i]);
            if (IEquals(d->type, kDelTypeValues[i])) sel = i;
        }
        SendDlgItemMessageW(h, IDC_E_DELTYPE, CB_SETCURSEL, sel, 0);
        SetDlgItemTextW(h, IDC_E_DELNAME, d->name.c_str());
        SendDlgItemMessageW(h, IDC_E_DELNAME, EM_SETCUEBANNER, TRUE, (LPARAM)L"e.g. {localappdata}\\MyApp\\cache or {app}\\logs\\*.log");
        InitComponentChecks(h, d->components);
        InitCheckRow(h, d->check);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_E_CHECK_INSERT: InsertCondition(h); break;
        case IDOK: {
            int t = (int)SendDlgItemMessageW(h, IDC_E_DELTYPE, CB_GETCURSEL, 0, 0);
            std::wstring type = kDelTypeValues[t < 0 ? 0 : t], name = sp::Trim(GetItemText(h, IDC_E_DELNAME));
            std::replace(name.begin(), name.end(), L'/', L'\\');
            std::wstring err = sp::UninstallDeleteError(type, name);
            if (!err.empty()) { Error(h, err + L"."); SetFocus(GetDlgItem(h, IDC_E_DELNAME)); break; }
            std::wstring check;
            if (!ReadCheckRow(h, check)) break;
            d->type = type;
            d->name = name;
            d->components = ReadComponentChecks(h);
            d->check = check;
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void EditCleanup(int i, bool isNew) {
    sp::UninstallDeleteEntry d;
    if (isNew) {
        d.type = L"filesandordirs";
        d.name = L"{localappdata}\\" + sp::Trim(g.proj.Get(L"AppName", L"MyApp"));
    } else {
        d = g.proj.uninstallDelete[i];
    }
    if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_CLEANUP), g.main, CleanupEditProc, (LPARAM)&d) != IDOK) return;
    if (isNew) { g.proj.uninstallDelete.push_back(d); i = (int)g.proj.uninstallDelete.size() - 1; }
    else g.proj.uninstallDelete[i] = d;
    MarkDirty();
    RefreshCleanup(i);
}

// ===========================================================================
// List page procedure shared by Files / Shortcuts / Run
// ===========================================================================
static int PageIndexOf(HWND h) {
    for (int i = 0; i < PAGE_COUNT; ++i) if (g.pages[i] == h) return i;
    return -1;
}

static void ListAction(HWND h, int id) {
    int page = PageIndexOf(h), sel = Selected(h);
    if (page == PAGE_FILES) {
        switch (id) {
        case IDC_ADD: {
            auto f = OpenFiles(g.main, {{L"All files", L"*.*"}}, true);
            if (!f.empty()) AddFileEntries(f);
            break;
        }
        case IDC_ADD_FOLDER: {
            std::wstring d = PickFolder(g.main);
            if (d.empty()) break;
            FileEntry e;
            e.source = MakeRelative(g.proj, d) + L"\\*";
            e.recurse = true;
            if (DialogBoxParamW(g.inst, MAKEINTRESOURCEW(IDD_EDIT_FILE), g.main, FileEditProc, (LPARAM)&e) == IDOK) {
                g.proj.files.push_back(e);
                MarkDirty();
                RefreshFiles((int)g.proj.files.size() - 1);
            }
            break;
        }
        case IDC_EDIT: EditFile(sel); break;
        case IDC_REMOVE: if (sel >= 0) { g.proj.files.erase(g.proj.files.begin() + sel); MarkDirty(); RefreshFiles(std::min(sel, (int)g.proj.files.size() - 1)); } break;
        case IDC_UP: case IDC_DOWN:
            if (MoveItem(g.proj.files, sel, id == IDC_UP ? -1 : 1)) { MarkDirty(); RefreshFiles(sel + (id == IDC_UP ? -1 : 1)); }
            break;
        }
    } else if (page == PAGE_SHORTCUTS) {
        switch (id) {
        case IDC_ADD: EditShortcut(-1, true); break;
        case IDC_EDIT: if (sel >= 0) EditShortcut(sel, false); break;
        case IDC_REMOVE: if (sel >= 0) { g.proj.shortcuts.erase(g.proj.shortcuts.begin() + sel); MarkDirty(); RefreshShortcuts(std::min(sel, (int)g.proj.shortcuts.size() - 1)); } break;
        case IDC_UP: case IDC_DOWN:
            if (MoveItem(g.proj.shortcuts, sel, id == IDC_UP ? -1 : 1)) { MarkDirty(); RefreshShortcuts(sel + (id == IDC_UP ? -1 : 1)); }
            break;
        }
    } else if (page == PAGE_COMPONENTS) {
        switch (id) {
        case IDC_ADD: EditComponent(-1, true); break;
        case IDC_EDIT: if (sel >= 0) EditComponent(sel, false); break;
        case IDC_REMOVE: RemoveComponent(sel); break;
        case IDC_UP: case IDC_DOWN:
            if (MoveItem(g.proj.components, sel, id == IDC_UP ? -1 : 1)) { MarkDirty(); RefreshComponents(sel + (id == IDC_UP ? -1 : 1)); }
            break;
        }
    } else if (page == PAGE_REGISTRY) {
        switch (id) {
        case IDC_ADD: EditRegistry(-1, true); break;
        case IDC_EDIT: if (sel >= 0) EditRegistry(sel, false); break;
        case IDC_REMOVE: if (sel >= 0) { g.proj.registry.erase(g.proj.registry.begin() + sel); MarkDirty(); RefreshRegistry(std::min(sel, (int)g.proj.registry.size() - 1)); } break;
        case IDC_UP: case IDC_DOWN:
            if (MoveItem(g.proj.registry, sel, id == IDC_UP ? -1 : 1)) { MarkDirty(); RefreshRegistry(sel + (id == IDC_UP ? -1 : 1)); }
            break;
        }
    } else if (page == PAGE_ASSOCS) {
        switch (id) {
        case IDC_ADD: EditAssoc(-1, true); break;
        case IDC_EDIT: if (sel >= 0) EditAssoc(sel, false); break;
        case IDC_REMOVE: if (sel >= 0) { g.proj.assocs.erase(g.proj.assocs.begin() + sel); MarkDirty(); RefreshAssocs(std::min(sel, (int)g.proj.assocs.size() - 1)); } break;
        case IDC_UP: case IDC_DOWN:
            if (MoveItem(g.proj.assocs, sel, id == IDC_UP ? -1 : 1)) { MarkDirty(); RefreshAssocs(sel + (id == IDC_UP ? -1 : 1)); }
            break;
        }
    } else if (page == PAGE_CLEANUP) {
        switch (id) {
        case IDC_ADD: EditCleanup(-1, true); break;
        case IDC_EDIT: if (sel >= 0) EditCleanup(sel, false); break;
        case IDC_REMOVE: if (sel >= 0) { g.proj.uninstallDelete.erase(g.proj.uninstallDelete.begin() + sel); MarkDirty(); RefreshCleanup(std::min(sel, (int)g.proj.uninstallDelete.size() - 1)); } break;
        case IDC_UP: case IDC_DOWN:
            if (MoveItem(g.proj.uninstallDelete, sel, id == IDC_UP ? -1 : 1)) { MarkDirty(); RefreshCleanup(sel + (id == IDC_UP ? -1 : 1)); }
            break;
        }
    } else if (page == PAGE_RUN) {
        auto rows = RunRows();
        switch (id) {
        case IDC_ADD: EditRun(-1, true); break;
        case IDC_EDIT: if (sel >= 0) EditRun(sel, false); break;
        case IDC_REMOVE:
            if (sel >= 0) {
                auto& v = rows[sel].uninstall ? g.proj.uninstallRun : g.proj.run;
                v.erase(v.begin() + rows[sel].index);
                MarkDirty();
                RefreshRun(std::min(sel, (int)rows.size() - 2));
            }
            break;
        case IDC_UP: case IDC_DOWN: {
            if (sel < 0) break;
            int d = id == IDC_UP ? -1 : 1;
            auto& v = rows[sel].uninstall ? g.proj.uninstallRun : g.proj.run;
            if (MoveItem(v, (int)rows[sel].index, d)) { MarkDirty(); RefreshRun(sel + d); }
            break;
        }
        }
    }
}

static INT_PTR CALLBACK ListPageProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG:
        EnableThemeDialogTexture(h, ETDT_ENABLETAB);
        return TRUE;
    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED) ListAction(h, LOWORD(wp));
        return TRUE;
    case WM_NOTIFY: {
        NMHDR* nm = (NMHDR*)lp;
        if (nm->idFrom != IDC_LIST) return FALSE;
        if (nm->code == NM_DBLCLK) ListAction(h, Selected(h) >= 0 ? IDC_EDIT : IDC_ADD);
        else if (nm->code == LVN_ITEMCHANGED) UpdateListButtons(h);
        else if (nm->code == LVN_KEYDOWN) {
            WORD key = ((NMLVKEYDOWN*)lp)->wVKey;
            if (key == VK_DELETE) ListAction(h, IDC_REMOVE);
            else if (key == VK_RETURN) ListAction(h, IDC_EDIT);
        }
        return TRUE;
    }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        std::vector<std::wstring> paths;
        UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            std::wstring p(DragQueryFileW(drop, i, nullptr, 0), L'\0');
            DragQueryFileW(drop, i, p.data(), (UINT)p.size() + 1);
            paths.push_back(p);
        }
        DragFinish(drop);
        if (PageIndexOf(h) != PAGE_FILES) return TRUE;
        if (paths.size() == 1 && IsProjectFile(paths[0])) {  // a project: open it, or add it as a file
            int r = MessageBoxW(g.main, (L"Open the project " + paths[0] + L"?\n\nChoose No to add it to the installer as a file.").c_str(),
                                L"SetupBuilder", MB_YESNOCANCEL | MB_ICONQUESTION);
            if (r == IDCANCEL) return TRUE;
            if (r == IDYES) {
                if (!g.building && ConfirmDiscard()) OpenProject(paths[0]);
                return TRUE;
            }
        }
        AddFileEntries(paths);
        return TRUE;
    }
    }
    return FALSE;
}

// ===========================================================================
// Project commands
// ===========================================================================
// The lists whose "Only when" column shows component names, keeping their selection.
static void RefreshAllLists() {
    RefreshFiles(Selected(g.pages[PAGE_FILES]));
    RefreshShortcuts(Selected(g.pages[PAGE_SHORTCUTS]));
    RefreshRun(Selected(g.pages[PAGE_RUN]));
    RefreshRegistry(Selected(g.pages[PAGE_REGISTRY]));
    RefreshAssocs(Selected(g.pages[PAGE_ASSOCS]));
    RefreshCleanup(Selected(g.pages[PAGE_CLEANUP]));
}

static void FillAll() {
    g.loading = true;
    FillAppPage();
    FillOptionsPage();
    FillWebUiPage();
    RefreshFiles();
    RefreshShortcuts();
    RefreshRun();
    RefreshComponents();
    RefreshRegistry();
    RefreshAssocs();
    RefreshCleanup();
    g.loading = false;
    UpdateTitle();
}

static bool SaveAs() {
    std::wstring initial = g.proj.path.empty() ? g.proj.Get(L"AppName", L"Project") + L".setup" : g.proj.path;
    std::wstring path = SaveFile(g.main, {{L"SetupBuilder projects (*.setup)", L"*.setup"}}, L"setup", initial);
    if (path.empty()) return false;
    try {
        SaveProject(g.proj, path);
    } catch (const BuildError& e) {
        Error(g.main, e.message);
        return false;
    }
    g.dirty = false;
    FillAll();  // paths may have been rebased relative to the new location
    AddRecent(g.proj.path);
    return true;
}

static bool Save() {
    if (g.proj.path.empty()) return SaveAs();
    try {
        SaveProject(g.proj, g.proj.path);
    } catch (const BuildError& e) {
        Error(g.main, e.message);
        return false;
    }
    g.dirty = false;
    UpdateTitle();
    AddRecent(g.proj.path);
    return true;
}

static bool ConfirmDiscard() {
    if (!g.dirty) return true;
    std::wstring q = L"Do you want to save the changes to " + ProjectName() + L"?";
    int r = MessageBoxW(g.main, q.c_str(), L"SetupBuilder", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDCANCEL) return false;
    return r == IDNO || Save();
}

// ---- Recent projects (File menu), kept in HKCU\Software\SetupBuilder\Recent ----
static const wchar_t kSettingsKey[] = L"Software\\SetupBuilder";

static std::vector<std::wstring> LoadRecent() {
    std::vector<std::wstring> v;
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Recent", RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || !size)
        return v;
    std::wstring buf(size / sizeof(wchar_t) + 2, L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Recent", RRF_RT_REG_MULTI_SZ, nullptr, buf.data(), &size) != ERROR_SUCCESS)
        return v;
    for (const wchar_t* p = buf.c_str(); *p && v.size() < ID_FILE_MRU_LAST - ID_FILE_MRU_FIRST + 1; p += wcslen(p) + 1) v.push_back(p);
    return v;
}

static void SaveRecent(const std::vector<std::wstring>& v) {
    std::wstring multi;
    for (auto& s : v) multi += s + L'\0';
    multi += L'\0';
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    RegSetValueExW(k, L"Recent", 0, REG_MULTI_SZ, (const BYTE*)multi.data(), (DWORD)(multi.size() * sizeof(wchar_t)));
    RegCloseKey(k);
}

static std::wstring ShortPath(const std::wstring& p) {
    if (p.size() <= 60) return p;
    size_t leaf = p.find_last_of(L'\\');
    size_t parent = leaf == std::wstring::npos || leaf == 0 ? std::wstring::npos : p.find_last_of(L'\\', leaf - 1);
    return parent == std::wstring::npos ? p : p.substr(0, 3) + L"..." + p.substr(parent);
}

// Rebuilds the File menu: the fixed commands, then the recent projects.
static void UpdateRecentMenu() {
    HMENU file = GetSubMenu(GetMenu(g.main), 0);
    while (GetMenuItemCount(file) > 0) DeleteMenu(file, 0, MF_BYPOSITION);
    AppendMenuW(file, MF_STRING, ID_FILE_NEW, L"&New\tCtrl+N");
    AppendMenuW(file, MF_STRING, ID_FILE_OPEN, L"&Open...\tCtrl+O");
    AppendMenuW(file, MF_STRING, ID_FILE_SAVE, L"&Save\tCtrl+S");
    AppendMenuW(file, MF_STRING, ID_FILE_SAVEAS, L"Save &As...");
    auto recent = LoadRecent();
    if (!recent.empty()) {
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        for (size_t i = 0; i < recent.size(); ++i) {
            std::wstring label = L"&" + std::to_wstring(i + 1) + L"  " + ShortPath(recent[i]);
            std::wstring escaped;  // a literal & in a path
            for (size_t c = 0; c < label.size(); ++c) { escaped += label[c]; if (c > 0 && label[c] == L'&') escaped += L'&'; }
            AppendMenuW(file, MF_STRING | (g.building ? MF_GRAYED : 0), ID_FILE_MRU_FIRST + i, escaped.c_str());
        }
    }
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, ID_FILE_EXIT, L"E&xit");
    if (g.building) {
        EnableMenuItem(file, ID_FILE_NEW, MF_GRAYED);
        EnableMenuItem(file, ID_FILE_OPEN, MF_GRAYED);
    }
    DrawMenuBar(g.main);
}

static void AddRecent(const std::wstring& path) {
    if (path.empty()) return;
    auto v = LoadRecent();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const std::wstring& s) { return IEquals(s, path); }), v.end());
    v.insert(v.begin(), path);
    if (v.size() > ID_FILE_MRU_LAST - ID_FILE_MRU_FIRST + 1) v.resize(ID_FILE_MRU_LAST - ID_FILE_MRU_FIRST + 1);
    SaveRecent(v);
    UpdateRecentMenu();
}

static void RemoveRecent(const std::wstring& path) {
    auto v = LoadRecent();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const std::wstring& s) { return IEquals(s, path); }), v.end());
    SaveRecent(v);
    UpdateRecentMenu();
}

static bool IsProjectFile(const std::wstring& path) {
    std::wstring l = sp::Lower(path);
    return l.size() > 6 && l.compare(l.size() - 6, 6, L".setup") == 0 && !(GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_DIRECTORY);
}

static void OpenProject(const std::wstring& path) {
    try {
        g.proj = LoadProject(path);
    } catch (const BuildError& e) {
        Error(g.main, e.message);
        return;
    }
    AddRecent(g.proj.path);
    g.dirty = false;
    g.lastOutput.clear();  // that was the previous project's installer
    SetWindowTextW(g.log, L"");
    SendMessageW(g.progress, PBM_SETPOS, 0, 0);
    EnableWindow(GetDlgItem(g.main, IDC_TEST), FALSE);
    FillAll();
}

// ===========================================================================
// Building
// ===========================================================================
static void SetBuilding(bool on) {
    g.building = on;
    SetDlgItemTextW(g.main, IDC_BUILD, on ? L"&Cancel" : L"&Build");
    HMENU menu = GetMenu(g.main);
    for (UINT id : {ID_FILE_NEW, ID_FILE_OPEN, ID_BUILD_TEST})
        EnableMenuItem(menu, id, on ? MF_GRAYED : MF_ENABLED);
    ModifyMenuW(menu, ID_BUILD_BUILD, MF_BYCOMMAND | MF_STRING, ID_BUILD_BUILD, on ? L"&Cancel Build\tF9" : L"&Build Installer\tF9");
    EnableWindow(GetDlgItem(g.main, IDC_TEST), !on && !g.lastOutput.empty() && GetFileAttributesW(g.lastOutput.c_str()) != INVALID_FILE_ATTRIBUTES);
    UpdateRecentMenu();  // recent projects cannot be opened during a build
}

// ---- Code signing (a setting of this user, not of the project) -------------------
static INT_PTR CALLBACK SigningProc(HWND h, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
    case WM_INITDIALOG: {
        bool on = false;
        std::wstring cmd = SavedSignTool(&on);
        SetDlgItemTextW(h, IDC_SIGN_CMD, cmd.c_str());
        Check(h, IDC_SIGN_ENABLE, on);
        wchar_t env[8];
        if (GetEnvironmentVariableW(L"SETUPBUILDER_SIGNTOOL", env, ARRAYSIZE(env)))
            SetDlgItemTextW(h, IDC_SIGN_NOTE, L"The SETUPBUILDER_SIGNTOOL environment variable is set; its command is used instead of this one.");
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK: {
            std::wstring cmd = sp::Trim(GetItemText(h, IDC_SIGN_CMD));
            for (auto& c : cmd) if (c == L'\r' || c == L'\n') c = L' ';
            bool on = IsChecked(h, IDC_SIGN_ENABLE);
            if (on && cmd.find(L"$f") == std::wstring::npos) {
                Error(h, L"The command must contain $f where the file name goes, e.g.\n\n"
                         L"signtool sign /a /fd sha256 /tr http://timestamp.digicert.com /td sha256 $f");
                break;
            }
            try {
                SaveSignTool(cmd, on);
            } catch (const BuildError& e) {
                Error(h, e.message);
                break;
            }
            EndDialog(h, IDOK);
            break;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            break;
        }
        return TRUE;
    }
    return FALSE;
}

static void StartBuild() {
    if (g.building) {
        g.cancel = true;
        AppendLog(L"Cancelling...");
        return;
    }
    if (g.proj.path.empty() || g.dirty) {
        if (g.proj.path.empty() && MessageBoxW(g.main, L"The project must be saved before it can be built. Save it now?",
                                               L"SetupBuilder", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
            return;
        if (!Save()) return;
    }
    SetWindowTextW(g.log, L"");
    SendMessageW(g.progress, PBM_SETPOS, 0, 0);
    g.cancel = false;
    SetBuilding(true);
    if (g.worker.joinable()) g.worker.join();
    Project copy = g.proj;
    HWND wnd = g.main;
    std::wstring signTool = ConfiguredSignTool();
    g.worker = std::thread([copy, wnd, signTool]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        BuildCallbacks cb;
        cb.signTool = signTool;
        cb.log = [wnd](const std::wstring& s) { PostMessageW(wnd, WM_APP_LOG, 0, (LPARAM) new std::wstring(s)); };
        cb.progress = [wnd](ULONGLONG done, ULONGLONG total) {
            PostMessageW(wnd, WM_APP_PROGRESS, total ? (WPARAM)(done * 1000 / total) : 1000, 0);
        };
        cb.cancel = &g.cancel;
        DoneMsg* d = new DoneMsg;
        try {
            BuildResult r = Build(copy, L"", cb);
            d->ok = true;
            d->output = r.output;
        } catch (const BuildError& e) {
            d->error = e.message;
        } catch (const std::bad_alloc&) {
            d->error = L"Out of memory.";
        } catch (const std::exception& e) {
            d->error = sp::Utf8ToWide(e.what());
        }
        CoUninitialize();
        PostMessageW(wnd, WM_APP_DONE, 0, (LPARAM)d);
    });
}

static void TestInstaller() {
    std::wstring out = g.lastOutput.empty() ? OutputPath(g.proj) : g.lastOutput;
    if (GetFileAttributesW(out.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Error(g.main, L"The installer has not been built yet:\n" + out);
        return;
    }
    ShellExecuteW(g.main, L"open", out.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void OpenOutputFolder() {
    std::wstring out = g.lastOutput.empty() ? OutputPath(g.proj) : g.lastOutput;
    if (GetFileAttributesW(out.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring args = L"/select,\"" + out + L"\"";
        ShellExecuteW(g.main, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        std::wstring dir = out.substr(0, out.find_last_of(L'\\'));
        if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) dir = g.proj.Dir();
        ShellExecuteW(g.main, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

// ===========================================================================
// Main window
// ===========================================================================
static void LayoutPages() {
    RECT r;
    GetWindowRect(g.tab, &r);
    MapWindowPoints(nullptr, g.main, (POINT*)&r, 2);
    TabCtrl_AdjustRect(g.tab, FALSE, &r);
    for (HWND p : g.pages) SetWindowPos(p, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
}

static void ShowPage(int i) {
    if (i == PAGE_COMPONENTS) RefreshComponents(Selected(g.pages[PAGE_COMPONENTS]));  // "Used by" counts
    for (int k = 0; k < PAGE_COUNT; ++k) ShowWindow(g.pages[k], k == i ? SW_SHOW : SW_HIDE);
}

static INT_PTR CALLBACK MainProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        g.main = h;
        g.tab = GetDlgItem(h, IDC_TAB);
        g.log = GetDlgItem(h, IDC_LOG);
        g.progress = GetDlgItem(h, IDC_PROGRESS);
        SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)g.icon);
        SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)g.iconSmall);
        SendMessageW(g.log, EM_SETLIMITTEXT, 0, 0);
        SendMessageW(g.progress, PBM_SETRANGE32, 0, 1000);
        const wchar_t* titles[] = {L"Application", L"Files", L"Shortcuts", L"Run Programs", L"Components",
                                   L"Registry", L"File Types", L"Cleanup", L"Options", L"Web UI"};
        for (int i = 0; i < PAGE_COUNT; ++i) {
            TCITEMW ti = {TCIF_TEXT};
            ti.pszText = (LPWSTR)titles[i];
            TabCtrl_InsertItem(g.tab, i, &ti);
        }
        struct { int id; DLGPROC proc; } pages[] = {{IDD_PAGE_APP, AppPageProc}, {IDD_PAGE_FILES, ListPageProc},
                                                    {IDD_PAGE_SHORTCUTS, ListPageProc}, {IDD_PAGE_RUN, ListPageProc},
                                                    {IDD_PAGE_COMPONENTS, ListPageProc}, {IDD_PAGE_REGISTRY, ListPageProc},
                                                    {IDD_PAGE_ASSOCS, ListPageProc}, {IDD_PAGE_CLEANUP, ListPageProc},
                                                    {IDD_PAGE_OPTIONS, OptionsPageProc}, {IDD_PAGE_WEBUI, WebUiPageProc}};
        for (int i = 0; i < PAGE_COUNT; ++i)
            g.pages[i] = CreateDialogParamW(g.inst, MAKEINTRESOURCEW(pages[i].id), h, pages[i].proc, 0);
        InitList(g.pages[PAGE_FILES], {{L"Source", 135}, {L"Destination", 85}, {L"Options", 65}, {L"Only when", 70}});
        InitList(g.pages[PAGE_SHORTCUTS], {{L"Name", 80}, {L"Location", 55}, {L"Target", 115}, {L"Optional", 45}, {L"Only when", 60}});
        InitList(g.pages[PAGE_RUN], {{L"When", 60}, {L"Program", 115}, {L"Parameters", 65}, {L"Description", 55}, {L"Only when", 60}});
        InitList(g.pages[PAGE_COMPONENTS], {{L"Description", 150}, {L"Name", 80}, {L"Install", 80}, {L"Used by", 45}});
        InitList(g.pages[PAGE_REGISTRY], {{L"Key", 150}, {L"Value", 65}, {L"Data", 75}, {L"Only when", 65}});
        InitList(g.pages[PAGE_ASSOCS], {{L"Type", 60}, {L"Description", 95}, {L"Opens with", 125}, {L"Only when", 75}});
        InitList(g.pages[PAGE_CLEANUP], {{L"Path", 200}, {L"Removes", 75}, {L"Only when", 80}});
        DragAcceptFiles(h, TRUE);  // a .setup file dropped on the window opens it
        UpdateRecentMenu();
        DragAcceptFiles(g.pages[PAGE_FILES], TRUE);
        LayoutPages();
        ShowPage(0);
        FillAll();
        return TRUE;
    }
    case WM_NOTIFY: {
        NMHDR* nm = (NMHDR*)lp;
        if (nm->idFrom == IDC_TAB && nm->code == TCN_SELCHANGE) ShowPage(TabCtrl_GetCurSel(g.tab));
        return TRUE;
    }
    case WM_DPICHANGED:
        PostMessageW(h, WM_APP_RELAYOUT, 0, 0);
        return FALSE;  // let the dialog manager rescale
    case WM_APP_RELAYOUT:
        LayoutPages();
        UpdateIconPreview();
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_FILE_NEW:
            if (!g.building && ConfirmDiscard()) {
                g.proj = NewProject();
                g.dirty = false;
                g.lastOutput.clear();
                SetWindowTextW(g.log, L"");
                FillAll();
            }
            break;
        case ID_FILE_OPEN:
            if (!g.building && ConfirmDiscard()) {
                auto f = OpenFiles(h, {{L"SetupBuilder projects (*.setup)", L"*.setup"}, {L"All files", L"*.*"}}, false);
                if (!f.empty()) OpenProject(f[0]);
            }
            break;
        case ID_FILE_SAVE: Save(); break;
        case ID_FILE_SAVEAS: SaveAs(); break;
        case ID_FILE_EXIT: SendMessageW(h, WM_CLOSE, 0, 0); break;
        case IDC_BUILD:
        case ID_BUILD_BUILD: StartBuild(); break;
        case IDC_TEST:
        case ID_BUILD_TEST: if (!g.building) TestInstaller(); break;
        case ID_BUILD_FOLDER: OpenOutputFolder(); break;
        case ID_BUILD_SIGNING: DialogBoxW(g.inst, MAKEINTRESOURCEW(IDD_SIGNING), h, SigningProc); break;
        case ID_FILE_MRU_FIRST: case ID_FILE_MRU_FIRST + 1: case ID_FILE_MRU_FIRST + 2: case ID_FILE_MRU_FIRST + 3:
        case ID_FILE_MRU_FIRST + 4: case ID_FILE_MRU_FIRST + 5: case ID_FILE_MRU_FIRST + 6: case ID_FILE_MRU_LAST: {
            auto recent = LoadRecent();
            size_t i = LOWORD(wp) - ID_FILE_MRU_FIRST;
            if (g.building || i >= recent.size() || !ConfirmDiscard()) break;
            if (GetFileAttributesW(recent[i].c_str()) == INVALID_FILE_ATTRIBUTES) {
                Error(h, L"The project no longer exists:\n" + recent[i]);
                RemoveRecent(recent[i]);
                break;
            }
            OpenProject(recent[i]);
            break;
        }
        case ID_HELP_ABOUT:
            MessageBoxW(h, L"SetupBuilder 2.8.3\n\nBuilds Windows installers with a classic setup wizard, LZMS or LZMA2 "
                           L"compression, shortcuts, post-install programs, an uninstaller and an entry in "
                           L"Settings > Apps.\n\nCommand-line compiler: SetupBuilderCmd.exe <project.setup>",
                        L"About SetupBuilder", MB_OK | MB_ICONINFORMATION);
            break;
        }
        return TRUE;
    case WM_DROPFILES: {  // dropped anywhere but the Files list: open a project
        HDROP drop = (HDROP)wp;
        std::wstring p(DragQueryFileW(drop, 0, nullptr, 0), L'\0');
        DragQueryFileW(drop, 0, p.data(), (UINT)p.size() + 1);
        DragFinish(drop);
        if (!IsProjectFile(p)) {
            Error(h, L"Drop a .setup project here to open it. To add files to the installer, drop them on the list on the Files tab.");
        } else if (!g.building && ConfirmDiscard()) {
            OpenProject(p);
        }
        return TRUE;
    }
    case WM_APP_LOG: {
        std::wstring* s = (std::wstring*)lp;
        AppendLog(*s);
        delete s;
        return TRUE;
    }
    case WM_APP_PROGRESS:
        SendMessageW(g.progress, PBM_SETPOS, wp, 0);
        return TRUE;
    case WM_APP_DONE: {
        DoneMsg* d = (DoneMsg*)lp;
        if (g.worker.joinable()) g.worker.join();
        if (d->ok) {
            g.lastOutput = d->output;
            SendMessageW(g.progress, PBM_SETPOS, 1000, 0);
            AppendLog(L"\r\nSuccessful build. Output:\r\n" + d->output);
            MessageBeep(MB_OK);
        } else if (g.cancel) {
            SendMessageW(g.progress, PBM_SETPOS, 0, 0);
            AppendLog(L"Build cancelled.");
        } else {
            SendMessageW(g.progress, PBM_SETPOS, 0, 0);
            AppendLog(L"\r\nError: " + d->error + L"\r\nBuild failed.");
            Error(h, d->error);
        }
        delete d;
        SetBuilding(false);
        return TRUE;
    }
    case WM_CLOSE:
        if (g.building) {
            if (MessageBoxW(h, L"A build is in progress. Cancel it and exit?", L"SetupBuilder", MB_YESNO | MB_ICONQUESTION) != IDYES)
                return TRUE;
            g.cancel = true;
            if (g.worker.joinable()) g.worker.join();
            g.building = false;
        }
        if (ConfirmDiscard()) DestroyWindow(h);
        return TRUE;
    case WM_DESTROY:
        PostQuitMessage(0);
        return TRUE;
    }
    return FALSE;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);  // see build.cmd (SAFEDLL)
    g.inst = inst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    for (auto& c : g.customColors) c = RGB(255, 255, 255);

    g.icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    g.iconSmall = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!g.icon) g.icon = LoadIconW(nullptr, IDI_APPLICATION);
    if (!g.iconSmall) g.iconSmall = g.icon;

    g.proj = NewProject();
    g.accel = LoadAcceleratorsW(inst, MAKEINTRESOURCEW(IDR_ACCEL));
    if (!CreateDialogParamW(inst, MAKEINTRESOURCEW(IDD_MAIN), nullptr, MainProc, 0)) return 1;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc > 1) OpenProject(argv[1]);
    LocalFree(argv);

    ShowWindow(g.main, show);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (TranslateAcceleratorW(g.main, g.accel, &m)) continue;
        if (m.message == WM_KEYDOWN && m.wParam == VK_TAB && GetKeyState(VK_CONTROL) < 0 && IsChild(g.main, m.hwnd)) {
            int n = TabCtrl_GetItemCount(g.tab), cur = TabCtrl_GetCurSel(g.tab);
            int next = (cur + (GetKeyState(VK_SHIFT) < 0 ? n - 1 : 1)) % n;
            TabCtrl_SetCurSel(g.tab, next);
            ShowPage(next);
            continue;
        }
        if (IsDialogMessageW(g.main, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    return 0;
}
