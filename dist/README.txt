SetupBuilder 2.4.1
================

SetupBuilder creates single-file Windows installers with a classic setup
wizard or your own HTML user interface, LZMS compression, shortcuts,
post-install programs, an uninstaller and an entry in Settings > Apps.

Getting started
---------------
1. Start SetupBuilder from the Start Menu.
2. File > Open... and pick Examples\Counter.setup (classic wizard) or
   Examples\CounterWeb.setup (HTML installer and uninstaller).
3. Press F9 to build, then F5 to run the installer you just built.
   The result is written to Examples\Output.

Or create your own project with File > New: set the application name on the
Application tab, add your files on the Files tab, then build.

Command line
------------
  SetupBuilderCmd.exe <project.setup> [/O<output.exe>] [/Q]

Exit code 0 means success, 1 a build error, 2 a usage error.

Installers you build accept:
  /S  /DIR="path"  /NORUN  /LOG="file"  /WAITPID=pid  /UPDATE
  /ALLUSERS  /CURRENTUSER  /COMPONENTS="a,b"  /NATIVEUI  /WEBDEVTOOLS  /?
Exit codes: 0 success, 1 failed, 2 cancelled, 3 not installed (/UPDATE).

Web user interfaces
-------------------
docs\webui.md describes the window.setup API available to custom installer and
uninstaller pages. Examples\webui and Examples\uninstallui are complete
starting points.

Third-party notices
-------------------
SetupBuilder, and the installers it builds with a web UI, contain the
Microsoft Edge WebView2 loader. See THIRD-PARTY-NOTICES.txt; include that
notice with installers you distribute.
