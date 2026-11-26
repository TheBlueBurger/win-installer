#define UNICODE
#define _UNICODE
#include <windows.h>
#include <string>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

enum { ID_BUTTON = 1, ID_LABEL = 2 };

static int g_count = 0;
static HWND g_label = nullptr;

static void UpdateLabel() {
    std::wstring text = L"Count: " + std::to_wstring(g_count);
    SetWindowTextW(g_label, text.c_str());
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        g_label = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_CENTER,
                                20, 20, 240, 24, hwnd, (HMENU)ID_LABEL, nullptr, nullptr);
        HWND btn = CreateWindowW(L"BUTTON", L"Increment", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                 90, 60, 100, 30, hwnd, (HMENU)ID_BUTTON, nullptr, nullptr);
        SendMessageW(g_label, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
        UpdateLabel();
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == ID_BUTTON) {
            ++g_count;
            UpdateLabel();
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"CounterWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(wc.lpszClassName, L"Counter",
                              WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                              CW_USEDEFAULT, CW_USEDEFAULT, 300, 150,
                              nullptr, nullptr, hInst, nullptr);
    ShowWindow(hwnd, nCmdShow);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return (int)msg.wParam;
}
