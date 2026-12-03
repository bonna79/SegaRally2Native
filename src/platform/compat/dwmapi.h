// macOS/Linux port: <dwmapi.h>. There is no DWM: DwmGetCompositionTimingInfo
// gives the refresh period of the game window's display (SDL's display mode)
// but no real vblank (a fixed phase), and fails when the rate is unknown; the
// game's DisplayClock (app.cpp) then keeps its own estimate. (That estimate
// follows how often its own loop goes round, which it also paces itself: a
// slow moment can leave it at half the refresh rate for good)
#pragma once
#include <windows.h>

typedef ULONGLONG QPC_TIME;
typedef struct _DWM_TIMING_INFO {
    uint32_t cbSize;
    struct { uint32_t uiNumerator, uiDenominator; } rateRefresh;
    QPC_TIME qpcRefreshPeriod;
    struct { uint32_t uiNumerator, uiDenominator; } rateCompose;
    QPC_TIME qpcVBlank;
    ULONGLONG cRefresh;
    UINT cDXRefresh;
    QPC_TIME qpcCompose;
    ULONGLONG cFrame;
} DWM_TIMING_INFO;
HRESULT DwmGetCompositionTimingInfo(HWND, DWM_TIMING_INFO* info);   // win32_compat.cpp
inline HRESULT DwmFlush() { return E_NOTIMPL; }
