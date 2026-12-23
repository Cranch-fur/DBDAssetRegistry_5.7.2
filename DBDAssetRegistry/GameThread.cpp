#include "GameThread.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <TlHelp32.h>
#include "MinHook.h"
#include "SDK.hpp"
#pragma comment(lib, "user32.lib")






namespace
{
	using ProcessEvent_t = void(__fastcall*)(void* object, void* function, void* parms);

	ProcessEvent_t oProcessEvent = nullptr;
	GameThread::Callback callback = nullptr;
	ULONGLONG intervalMs = 1000;
	ULONGLONG lastRunTick = 0;
	DWORD gameThreadId = 0;
	bool isRunning = false;
	bool hasLoggedFirstRun = false;
}




namespace GameThread
{
	DWORD FindGameWindowThreadId()
	{
		struct S_Search { DWORD processId; DWORD threadId; } search = { GetCurrentProcessId(), 0 };

		EnumWindows([](HWND hWnd, LPARAM lParam) -> BOOL
		{
			S_Search* search = reinterpret_cast<S_Search*>(lParam);

			DWORD windowProcessId = 0;
			DWORD windowThreadId = GetWindowThreadProcessId(hWnd, &windowProcessId);

			char className[64] = {};
			GetClassNameA(hWnd, className, sizeof(className));
			if (windowProcessId != search->processId || strcmp(className, "UnrealWindow") != 0)
				return TRUE;

			search->threadId = windowThreadId;
			return FALSE;
		}, reinterpret_cast<LPARAM>(&search));

		return search.threadId;
	}

	/* UE runs its game thread on the main thread, the first one created. Thread creation times are only ~15 ms precise. */
	DWORD FindFirstThreadId()
	{
		DWORD bestThreadId = 0;
		ULONGLONG bestCreationTime = ~0ull;

		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snapshot == INVALID_HANDLE_VALUE)
			return 0;

		THREADENTRY32 entry{};
		entry.dwSize = sizeof(entry);
		for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
		{
			if (entry.th32OwnerProcessID != GetCurrentProcessId())
				continue;

			HANDLE hThread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
			if (!hThread)
				continue;

			FILETIME creation{}, exitTime{}, kernel{}, user{};
			if (GetThreadTimes(hThread, &creation, &exitTime, &kernel, &user))
			{
				ULONGLONG time = (static_cast<ULONGLONG>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
				if (time != 0 && time < bestCreationTime)
				{
					bestCreationTime = time;
					bestThreadId = entry.th32ThreadID;
				}
			}
			CloseHandle(hThread);
		}

		CloseHandle(snapshot);
		return bestThreadId;
	}

	DWORD FindGameThreadId()
	{
		for (int attempt = 0; attempt < 300; attempt++)
		{
			if (DWORD threadId = FindGameWindowThreadId())
			{
				printf("[DBDAssetRegistry][GameThread] Game thread found via game window: %lu\n", threadId);
				return threadId;
			}
			Sleep(100);
		}

		DWORD threadId = FindFirstThreadId();
		printf("[DBDAssetRegistry][GameThread] Game window not found, assuming first thread is the game thread: %lu\n", threadId);
		return threadId;
	}

	void SafeRunCallback()
	{
		EXCEPTION_POINTERS* exceptionInfo = nullptr;
		__try
		{
			callback();
		}
		__except (exceptionInfo = GetExceptionInformation(), EXCEPTION_EXECUTE_HANDLER)
		{
			uintptr_t baseAddress = reinterpret_cast<uintptr_t>(GetModuleHandle(nullptr));
			uintptr_t crashAddress = reinterpret_cast<uintptr_t>(exceptionInfo->ExceptionRecord->ExceptionAddress);
			printf("[DBDAssetRegistry] Exception 0x%08lX at 0x%llX (module base 0x%llX, offset 0x%llX), continuing in 5 seconds...\n",
				static_cast<unsigned long>(exceptionInfo->ExceptionRecord->ExceptionCode), static_cast<unsigned long long>(crashAddress),
				static_cast<unsigned long long>(baseAddress), static_cast<unsigned long long>(crashAddress - baseAddress));
			lastRunTick = GetTickCount64() + 5000;
		}
	}

	void __fastcall hkProcessEvent(void* object, void* function, void* parms)
	{
		/* The game's call first, so the callback runs between the game's own calls, never in the middle of one. */
		oProcessEvent(object, function, parms);

		/* Game thread only, and never re-entered by the callback's own ProcessEvent calls. */
		if (isRunning || GetCurrentThreadId() != gameThreadId)
			return;

		ULONGLONG now = GetTickCount64();
		if (now < lastRunTick + intervalMs)
			return;
		lastRunTick = now;

		if (!hasLoggedFirstRun)
		{
			printf("[DBDAssetRegistry][GameThread] Running on the game thread (%lu)\n", gameThreadId);
			hasLoggedFirstRun = true;
		}

		isRunning = true;
		SafeRunCallback();
		isRunning = false;
	}
}




bool GameThread::Install(Callback newCallback, ULONGLONG newIntervalMs)
{
	callback = newCallback;
	intervalMs = newIntervalMs;

	gameThreadId = FindGameThreadId();
	if (gameThreadId == 0)
	{
		printf("[DBDAssetRegistry][GameThread] Couldn't determine the game thread\n");
		return false;
	}

	void* processEventAddress = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(GetModuleHandle(nullptr)) + SDK::Offsets::ProcessEvent);

	/*
		Only one mod installs its ProcessEvent hook at a time. Each mod has its own MinHook, so two mods hooking
		at the same moment can both copy the original bytes and the second patch overwrites the first.
		One at a time, each hook chains onto the previous one instead. Same mutex name in every DBD mod that hooks ProcessEvent.
	*/
	HANDLE hookMutex = CreateMutexW(nullptr, FALSE, L"Local\\DBD_ProcessEventHook");
	if (hookMutex != nullptr && WaitForSingleObject(hookMutex, 10000) == WAIT_TIMEOUT)
		printf("[DBDAssetRegistry][GameThread] Another mod held the ProcessEvent hook lock for 10 s, hooking anyway\n");

	MH_STATUS initStatus = MH_Initialize();
	bool isHooked = (initStatus == MH_OK || initStatus == MH_ERROR_ALREADY_INITIALIZED) &&
		MH_CreateHook(processEventAddress, reinterpret_cast<void*>(&hkProcessEvent), reinterpret_cast<void**>(&oProcessEvent)) == MH_OK &&
		MH_EnableHook(processEventAddress) == MH_OK;

	if (hookMutex != nullptr)
	{
		ReleaseMutex(hookMutex);
		CloseHandle(hookMutex);
	}

	if (!isHooked)
	{
		printf("[DBDAssetRegistry][GameThread] Failed to hook ProcessEvent at 0x%p (MH_Initialize: %d)\n", processEventAddress, static_cast<int>(initStatus));
		return false;
	}

	printf("[DBDAssetRegistry][GameThread] ProcessEvent hooked, game thread id %lu\n", gameThreadId);
	return true;
}
