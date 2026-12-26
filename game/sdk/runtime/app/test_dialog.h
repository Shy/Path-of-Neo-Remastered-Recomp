// LOCAL (PON): self tests must never put a modal dialog on the user's screen. With XBE_NO_DIALOGS=1 (set by
// scripts/boot_test.ps1) or XBE_BACKGROUND (every self test), a message box is written to the log instead and answered
// with its safe default (No / OK): the test carries on or fails on its own, nothing waits for a click.
#pragma once
#include <windows.h>
#include <cstdlib>

#include "core/log.h"

namespace app {
inline bool NoDialogs() {
    static const bool v = [] {
        const char* a = std::getenv("XBE_NO_DIALOGS");
        return (a && *a && *a != '0') || std::getenv("XBE_BACKGROUND") != nullptr;
    }();
    return v;
}
inline int TestSafeMessageBoxW(HWND hwnd, const wchar_t* text, const wchar_t* title, UINT type) {
    if (!NoDialogs()) return MessageBoxW(hwnd, text, title, type);
    LOGE("dialog suppressed (test, XBE_NO_DIALOGS/XBE_BACKGROUND): %ls: %ls", title ? title : L"", text ? text : L"");
    const UINT buttons = type & MB_TYPEMASK;
    return (buttons == MB_YESNO || buttons == MB_YESNOCANCEL) ? IDNO : buttons == MB_OKCANCEL ? IDCANCEL : IDOK;
}
}  // namespace app
