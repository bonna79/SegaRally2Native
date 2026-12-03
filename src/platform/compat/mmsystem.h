// macOS/Linux port: the part of <mmsystem.h> the game uses
#pragma once
#include <windows.h>

typedef UINT MMRESULT;
#define TIMERR_NOERROR 0
// The system timer's resolution: already fine-grained here
inline MMRESULT timeBeginPeriod(UINT) { return TIMERR_NOERROR; }
inline MMRESULT timeEndPeriod(UINT) { return TIMERR_NOERROR; }

#define SND_SYNC 0x0000
#define SND_ASYNC 0x0001
#define SND_NODEFAULT 0x0002
#define SND_MEMORY 0x0004
#define SND_LOOP 0x0008
#define SND_NOSTOP 0x0010
#define SND_PURGE 0x0040
#define SND_FILENAME 0x00020000
// A WAV file in memory (SND_MEMORY), played once; nullptr stops it.
// The achievement chime (achievement_toast.cpp)
BOOL PlaySoundW(LPCWSTR sound, HMODULE module, DWORD flags);
