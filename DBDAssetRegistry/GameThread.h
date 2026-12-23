#pragma once
#include "Windows.h"






/*
	Runs a callback on Unreal's game thread.

	Game objects are only safe to touch from the game thread, from any other thread the mod races with the engine
	and crashes at random (e.g. while the game is minimized or loading). The callback runs from a UObject::ProcessEvent
	hook, which the game thread calls many times every frame, at most once per interval.
*/
namespace GameThread
{
	using Callback = void(*)();

	/* Call once, after the game is initialized. Finding the game thread waits for the game window. */
	bool Install(Callback callback, ULONGLONG intervalMs);

	DWORD FindGameWindowThreadId();   // Owner of the "UnrealWindow" game window, 0 if there's none yet.
	DWORD FindFirstThreadId();        // Fallback: oldest thread of the process.
	DWORD FindGameThreadId();         // Tries the window for up to 30 s, then the fallback.
	void SafeRunCallback();           // Callback, survives exceptions.
	void __fastcall hkProcessEvent(void* object, void* function, void* parms);
}
