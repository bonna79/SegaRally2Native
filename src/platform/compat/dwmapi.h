// macOS/Linux port: <dwmapi.h>. There is no DWM: DwmGetCompositionTimingInfo
// fails, and the game's DisplayClock (app.cpp) keeps its own estimate of the
// refresh, as it already does on Windows when DWM does not answer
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
inline HRESULT DwmGetCompositionTimingInfo(HWND, DWM_TIMING_INFO*) { return E_NOTIMPL; }
inline HRESULT DwmFlush() { return E_NOTIMPL; }
