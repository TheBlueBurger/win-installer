// SetupBuilderCmd - command-line installer compiler.
//   SetupBuilderCmd.exe <project.setup> [/O<output.exe>] [/Q]
#include "buildcore.h"
#include <cstdio>
#include <fcntl.h>
#include <io.h>

int wmain(int argc, wchar_t** argv) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);  // see build.cmd (SAFEDLL)
    _setmode(_fileno(stdout), _O_U8TEXT);
    _setmode(_fileno(stderr), _O_U8TEXT);

    std::wstring project, output, sign;
    bool quiet = false, hasSign = false, noSign = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (sp::IEquals(a, L"/Q") || sp::IEquals(a, L"-q")) quiet = true;
        else if (sp::IStartsWith(a, L"/SIGN=")) { sign = a.substr(6); hasSign = true; }
        else if (sp::IEquals(a, L"/NOSIGN")) noSign = true;
        else if (sp::IStartsWith(a, L"/O")) output = a.substr(2);
        else if (project.empty() && a[0] != L'/') project = a;
        else { fwprintf(stderr, L"Unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (project.empty()) {
        fwprintf(stderr, L"SetupBuilderCmd - builds a Windows installer from a .setup project file\n\n"
                         L"Usage: SetupBuilderCmd.exe <project.setup> [/O<output.exe>] [/Q] [/SIGN=\"command\" | /NOSIGN]\n\n"
                         L"  /O<file>          Override OutputFile from the project\n"
                         L"  /Q                Quiet: only print warnings and errors\n"
                         L"  /SIGN=\"command\"   Sign uninstall.exe and the installer; $f is the file, e.g.\n"
                         L"                    /SIGN=\"signtool sign /a /fd sha256 /tr http://timestamp.digicert.com /td sha256 $f\"\n"
                         L"                    Default: the SETUPBUILDER_SIGNTOOL environment variable, else the\n"
                         L"                    command set in SetupBuilder (Build > Code Signing)\n"
                         L"  /NOSIGN           Do not sign\n\n"
                         L"Exit codes: 0 success, 1 build error, 2 usage error\n");
        return 2;
    }

    sb::BuildCallbacks cb;
    cb.signTool = noSign ? L"" : hasSign ? sp::Trim(sign) : sb::ConfiguredSignTool();
    cb.log = [&](const std::wstring& s) {
        bool warn = s.rfind(L"Warning:", 0) == 0;
        if (!quiet || warn) fwprintf(warn ? stderr : stdout, L"%s\n", s.c_str());
    };
    int lastPct = -1;
    cb.progress = [&](ULONGLONG done, ULONGLONG total) {
        int pct = total ? (int)(done * 100 / total) : 100;
        if (!quiet && pct != lastPct) { lastPct = pct; fwprintf(stdout, L"   ... %d%%\n", pct); }
    };
    try {
        sb::Project p = sb::LoadProject(project);
        sb::BuildResult r = sb::Build(p, output, cb);
        if (!quiet) fwprintf(stdout, L"\nSuccessful compile. Output:\n%s\n", r.output.c_str());
        return 0;
    } catch (const sb::BuildError& e) {
        fwprintf(stderr, L"\nError: %s\n\nCompile aborted.\n", e.message.c_str());
    } catch (const std::bad_alloc&) {
        fwprintf(stderr, L"\nError: out of memory\n\nCompile aborted.\n");
    } catch (const std::exception& e) {  // e.g. std::system_error when a thread cannot be started
        fwprintf(stderr, L"\nError: %s\n\nCompile aborted.\n", sp::Utf8ToWide(e.what()).c_str());
    }
    return 1;
}
