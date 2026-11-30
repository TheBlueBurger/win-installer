// SetupBuilder core: project model, .setup file parsing/writing and the
// installer build. Shared by the GUI (SetupBuilder.exe) and the command-line
// compiler (SetupBuilderCmd.exe).
#pragma once
#include "common.h"
#include <atomic>
#include <functional>
#include <set>

namespace sb {

struct BuildError {
    std::wstring message;
};

struct FileEntry {
    std::wstring source;
    std::wstring destDir = L"{app}";
    bool recurse = false;
    std::wstring flags;  // other flags: onlyifdoesntexist, uninsneveruninstall
    std::wstring check;
    std::wstring components;
    int line = 0;
};

struct Project {
    std::wstring path;                            // full path of the .setup file; empty = untitled
    std::map<std::wstring, std::wstring> setup;   // [Setup] values, lower-case keys
    std::map<std::wstring, int> setupLines;
    std::vector<FileEntry> files;
    std::vector<sp::ShortcutEntry> shortcuts;
    std::vector<sp::RunEntry> run, uninstallRun;
    std::vector<sp::RegistryEntry> registry;
    std::vector<sp::AssocEntry> assocs;
    std::vector<sp::UninstallDeleteEntry> uninstallDelete;
    std::vector<sp::ComponentEntry> components;

    std::wstring Dir() const;
    std::wstring Get(const std::wstring& key, const std::wstring& def = L"") const;
    void Set(const std::wstring& key, const std::wstring& value);
};

// Canonical [Setup] directive names, in the order they are written.
extern const wchar_t* const kSetupKeys[];
extern const size_t kSetupKeyCount;

Project NewProject();
Project LoadProject(const std::wstring& path);                  // throws BuildError
std::wstring SerializeProject(const Project& p);
void SaveProject(Project& p, const std::wstring& path);          // rebases relative paths; throws BuildError

std::wstring ResolvePath(const Project& p, const std::wstring& path);  // relative -> absolute
std::wstring MakeRelative(const Project& p, const std::wstring& absPath);
std::wstring DefaultDirName(const Project& p);
// "user", "global", "preferuser" or "preferglobal" (from InstallScope, or the
// older PrivilegesRequired=lowest|admin). Empty if the value is invalid.
std::wstring InstallScope(const Project& p);
std::wstring OutputPath(const Project& p);
// Why a Check: expression is invalid, or "" if it is fine (components: lower-case names).
std::wstring CheckError(const std::wstring& expr, const std::set<std::wstring>& components);

// "{app}\..." paths of every file the project would install (best effort).
std::vector<std::wstring> ListInstalledFiles(const Project& p, size_t limit = 1000);

struct BuildCallbacks {
    std::function<void(const std::wstring&)> log;
    std::function<void(ULONGLONG done, ULONGLONG total)> progress;
    const std::atomic<bool>* cancel = nullptr;
    // Code signing: a command with $f for the file (quoted for you), run for
    // uninstall.exe before it is embedded and for the finished installer.
    // Empty: no signing. It is a setting of the person building, never of the
    // project, so opening someone else's project cannot run commands.
    std::wstring signTool;
};

// The sign command configured for this user: the SETUPBUILDER_SIGNTOOL
// environment variable, else the one saved in SetupBuilder (Build > Code Signing).
std::wstring ConfiguredSignTool();
void SaveSignTool(const std::wstring& command, bool enabled);
std::wstring SavedSignTool(bool* enabled);

struct BuildResult {
    std::wstring output;
    ULONGLONG filesSize = 0, payloadSize = 0, installerSize = 0;
    size_t fileCount = 0;
    double seconds = 0;
};

BuildResult Build(const Project& p, const std::wstring& outputOverride, const BuildCallbacks& cb);  // throws BuildError

}  // namespace sb
