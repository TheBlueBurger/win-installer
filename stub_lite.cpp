// stub_lite.cpp - the installer runtime without the web UI: no WebView2 loader,
// only the classic wizard. SetupBuilder embeds it in setups (and uninstallers)
// that have no web UI folder or that turn the web UI off (UseCustomUI=no).
#define SB_NO_WEBUI
#include "stub.cpp"
