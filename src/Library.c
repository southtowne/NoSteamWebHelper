#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <wtsapi32.h>
#include <winternl.h>

#define MAX_HELPERS 64
#define MENU_COMMAND_ON 1
#define MENU_COMMAND_OFF 2

void *memset(void *dst, int value, size_t count)
{
    unsigned char *p = dst;
    while (count--)
        *p++ = (unsigned char)value;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t count)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (count--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t count)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (d < s)
        while (count--)
            *d++ = *s++;
    else
    {
        d += count;
        s += count;
        while (count--)
            *--d = *--s;
    }
    return dst;
}

static DWORD WINAPI RunTrayWindow(LPVOID lpParameter);
static DWORD WINAPI InitializeEventMonitoring(LPVOID lpParameter);

static LRESULT CALLBACK TrayWindowProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    static NOTIFYICONDATAW trayIcon = {
        .cbSize = sizeof(NOTIFYICONDATAW),
        .uCallbackMessage = WM_USER,
        .uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP,
        .szTip = L"Steam WebHelper"
    };
    static UINT taskbarCreatedMessage = WM_NULL;

    switch (uMsg)
    {
    case WM_CREATE:
        taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
        trayIcon.hWnd = hWnd;
        trayIcon.hIcon = LoadIconW(NULL, IDI_APPLICATION);
        Shell_NotifyIconW(NIM_ADD, &trayIcon);
        break;

    case WM_USER:
        if (lParam == WM_RBUTTONDOWN)
        {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, MENU_COMMAND_ON, L"On");
            AppendMenuW(menu, MF_STRING, MENU_COMMAND_OFF, L"Off");
            SetForegroundWindow(hWnd);

            POINT cursor = {0};
            GetCursorPos(&cursor);

            DWORD selection = TrackPopupMenu(
                menu,
                TPM_LEFTALIGN | TPM_TOPALIGN | TPM_LEFTBUTTON | TPM_RETURNCMD,
                cursor.x,
                cursor.y,
                0,
                hWnd,
                NULL
            );

            if (selection == MENU_COMMAND_ON || selection == MENU_COMMAND_OFF)
            {
                DWORD runningAppId = selection == MENU_COMMAND_ON ? TRUE : FALSE;
                RegSetKeyValueW(
                    HKEY_CURRENT_USER,
                    L"SOFTWARE\\Valve\\Steam",
                    L"RunningAppID",
                    REG_DWORD,
                    &runningAppId,
                    sizeof(runningAppId)
                );
            }

            DestroyMenu(menu);
        }
        break;

    default:
        if (uMsg == taskbarCreatedMessage)
            Shell_NotifyIconW(NIM_ADD, &trayIcon);
        break;
    }
    return DefWindowProcW(hWnd, uMsg, wParam, lParam);
}

#ifdef KILL_MODE

static VOID ThrottleSteamHelper(HANDLE process)
{
    TerminateProcess(process, EXIT_SUCCESS);
}

static VOID RestoreSteamHelper(HANDLE process)
{
    (VOID)process;
}

#else

static VOID ThrottleSteamHelper(HANDLE process)
{
    const PROCESS_POWER_THROTTLING_STATE powerThrottling = {
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
        .StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED
    };

    const MEMORY_PRIORITY_INFORMATION memoryPriority = {
        .MemoryPriority = MEMORY_PRIORITY_VERY_LOW
    };

    SetPriorityClass(process, BELOW_NORMAL_PRIORITY_CLASS);

    SetProcessInformation(
        process,
        ProcessPowerThrottling,
        (PVOID)&powerThrottling,
        sizeof(powerThrottling)
    );

    SetProcessInformation(
        process,
        ProcessMemoryPriority,
        (PVOID)&memoryPriority,
        sizeof(memoryPriority)
    );

    SetProcessWorkingSetSize(
        process,
        (SIZE_T)-1,
        (SIZE_T)-1
    );
}

static VOID RestoreSteamHelper(HANDLE process)
{
    const PROCESS_POWER_THROTTLING_STATE powerThrottling = {
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
        .StateMask = 0
    };

    const MEMORY_PRIORITY_INFORMATION memoryPriority = {
        .MemoryPriority = MEMORY_PRIORITY_NORMAL
    };

    SetPriorityClass(process, NORMAL_PRIORITY_CLASS);

    SetProcessInformation(
        process,
        ProcessPowerThrottling,
        (PVOID)&powerThrottling,
        sizeof(powerThrottling)
    );

    SetProcessInformation(
        process,
        ProcessMemoryPriority,
        (PVOID)&memoryPriority,
        sizeof(memoryPriority)
    );
}

#endif

static volatile LONG g_trayThreadStarted;
static volatile LONG g_monitorThreadStarted;

#ifdef KILL_MODE

#define OVERLAY_FILES 2

// Rename both renderer architectures to prevent games from loading them.
static const WCHAR *const g_overlayFiles[OVERLAY_FILES] = {
    L"GameOverlayRenderer.dll",
    L"GameOverlayRenderer64.dll"
};
static volatile LONG g_overlayFilesMoved[OVERLAY_FILES];
static volatile LONG g_overlayWorkerStarted;

static BOOL BuildOverlayPath(WCHAR *destination, DWORD capacity, const WCHAR *fileName)
{
    WCHAR modulePath[MAX_PATH];
    DWORD moduleLength = GetModuleFileNameW(NULL, modulePath, MAX_PATH);
    if (!moduleLength || moduleLength >= MAX_PATH)
        return FALSE;

    DWORD directoryLength = moduleLength;
    while (directoryLength && modulePath[directoryLength - 1] != L'\\')
        directoryLength--;
    if (!directoryLength)
        return FALSE;

    DWORD fileNameLength = 0;
    while (fileName[fileNameLength])
        fileNameLength++;

    if (directoryLength + fileNameLength + 1 > capacity)
        return FALSE;

    for (DWORD index = 0; index < directoryLength; index++)
        destination[index] = modulePath[index];
    for (DWORD index = 0; index < fileNameLength; index++)
        destination[directoryLength + index] = fileName[index];
    destination[directoryLength + fileNameLength] = 0;

    return TRUE;
}

static BOOL BuildOverlayBackupPath(WCHAR *destination, DWORD capacity, const WCHAR *sourcePath)
{
    static const WCHAR suffix[] = L".nswoff";
    DWORD sourceLength = 0;
    DWORD suffixLength = 0;

    while (sourcePath[sourceLength])
        sourceLength++;
    while (suffix[suffixLength])
        suffixLength++;

    if (sourceLength + suffixLength + 1 > capacity)
        return FALSE;

    for (DWORD index = 0; index < sourceLength; index++)
        destination[index] = sourcePath[index];
    for (DWORD index = 0; index < suffixLength; index++)
        destination[sourceLength + index] = suffix[index];
    destination[sourceLength + suffixLength] = 0;

    return TRUE;
}

static VOID DisableSteamOverlay(VOID)
{
    for (DWORD index = 0; index < OVERLAY_FILES; index++)
    {
        WCHAR overlayPath[MAX_PATH];
        WCHAR backupPath[MAX_PATH];

        if (!BuildOverlayPath(overlayPath, MAX_PATH, g_overlayFiles[index]))
            continue;
        if (!BuildOverlayBackupPath(backupPath, MAX_PATH, overlayPath))
            continue;

        if (MoveFileW(overlayPath, backupPath))
        {
            InterlockedExchange(&g_overlayFilesMoved[index], TRUE);
            continue;
        }

        if (GetFileAttributesW(overlayPath) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(backupPath) != INVALID_FILE_ATTRIBUTES)
            InterlockedExchange(&g_overlayFilesMoved[index], TRUE);
    }
}

static VOID RestoreSteamOverlay(VOID)
{
    for (DWORD index = 0; index < OVERLAY_FILES; index++)
    {
        if (!g_overlayFilesMoved[index])
            continue;

        WCHAR overlayPath[MAX_PATH];
        WCHAR backupPath[MAX_PATH];

        if (!BuildOverlayPath(overlayPath, MAX_PATH, g_overlayFiles[index]))
            continue;
        if (!BuildOverlayBackupPath(backupPath, MAX_PATH, overlayPath))
            continue;

        if (MoveFileW(backupPath, overlayPath))
            InterlockedExchange(&g_overlayFilesMoved[index], FALSE);
    }
}

static DWORD WINAPI DisableSteamOverlayWorker(LPVOID lpParameter)
{
    (VOID)lpParameter;
    DisableSteamOverlay();
    return EXIT_SUCCESS;
}

#endif

static DWORD ThrottleSteamHelpers(HANDLE *throttledProcesses)
{
    WTS_PROCESS_INFOW *processInformation = NULL;
    DWORD processCount = 0;

    if (!WTSEnumerateProcessesW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &processInformation, &processCount))
        return 0;

    DWORD processIds[MAX_HELPERS] = {0};
    DWORD parentProcessIds[MAX_HELPERS] = {0};
    DWORD helperCount = 0;

    for (DWORD index = 0; index < processCount && helperCount < MAX_HELPERS; index++)
    {
        if (CompareStringOrdinal(processInformation[index].pProcessName, -1, L"steamwebhelper.exe", -1, TRUE) != CSTR_EQUAL)
            continue;

        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processInformation[index].ProcessId);
        if (!process)
            continue;

        PROCESS_BASIC_INFORMATION basicInformation = {0};
        NTSTATUS status = NtQueryInformationProcess(process, ProcessBasicInformation, &basicInformation, sizeof(basicInformation), NULL);
        CloseHandle(process);

        if (status != 0)
            continue;

        processIds[helperCount] = processInformation[index].ProcessId;
        parentProcessIds[helperCount] = (DWORD)basicInformation.InheritedFromUniqueProcessId;
        helperCount++;
    }

    WTSFreeMemory(processInformation);

    BOOL belongsToSteam[MAX_HELPERS] = {0};
    for (DWORD index = 0; index < helperCount; index++)
        belongsToSteam[index] = parentProcessIds[index] == GetCurrentProcessId();

    for (DWORD pass = 0; pass < helperCount; pass++)
    {
        for (DWORD index = 0; index < helperCount; index++)
        {
            if (belongsToSteam[index])
                continue;

            for (DWORD parentIndex = 0; parentIndex < helperCount; parentIndex++)
            {
                if (!belongsToSteam[parentIndex])
                    continue;

                if (parentProcessIds[index] == processIds[parentIndex])
                {
                    belongsToSteam[index] = TRUE;
                    break;
                }
            }
        }
    }

    DWORD throttledProcessCount = 0;
    for (DWORD index = 0; index < helperCount && throttledProcessCount < MAX_HELPERS; index++)
    {
        if (!belongsToSteam[index])
            continue;

        // PROCESS_TERMINATE is only used by the kill mode build
#ifdef KILL_MODE
        const DWORD access = PROCESS_TERMINATE;
#else
        const DWORD access = PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION | PROCESS_SET_QUOTA;
#endif
        HANDLE process = OpenProcess(access, FALSE, processIds[index]);

        if (!process)
            continue;

        ThrottleSteamHelper(process);
        throttledProcesses[throttledProcessCount++] = process;
    }

    return throttledProcessCount;
}

static DWORD WINAPI MonitorSteamState(LPVOID lpParameter)
{
#ifdef KILL_MODE
    HANDLE steamThread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, (DWORD)(ULONG_PTR)lpParameter);
#else
    (VOID)lpParameter;
#endif

    HANDLE throttledProcesses[MAX_HELPERS] = {0};
    DWORD throttledProcessCount = 0;
    BOOL helpersThrottled = FALSE;

#ifndef KILL_MODE
    HANDLE changeEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
#endif

    for (;;)
    {
        HKEY steamKey = NULL;
        if (RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"SOFTWARE\\Valve\\Steam",
                REG_OPTION_NON_VOLATILE,
                KEY_NOTIFY | KEY_QUERY_VALUE,
                &steamKey
            ) != ERROR_SUCCESS)
        {
            Sleep(1000);
            continue;
        }

#ifdef KILL_MODE
        while (!RegNotifyChangeKeyValue(steamKey, FALSE, REG_NOTIFY_CHANGE_LAST_SET, NULL, FALSE))
        {
#else
        for (;;)
        {
            if (RegNotifyChangeKeyValue(steamKey, FALSE, REG_NOTIFY_CHANGE_LAST_SET, changeEvent, TRUE) != ERROR_SUCCESS)
                break;

            if (WaitForSingleObject(changeEvent, helpersThrottled ? 1000 : INFINITE) == WAIT_TIMEOUT)
            {
                for (DWORD index = 0; index < throttledProcessCount; index++)
                    SetProcessWorkingSetSize(throttledProcesses[index], (SIZE_T)-1, (SIZE_T)-1);
                continue;
            }
#endif
            BOOL isGameRunning = FALSE;
            DWORD valueSize = sizeof(isGameRunning);
            RegGetValueW(
                steamKey,
                NULL,
                L"RunningAppID",
                RRF_RT_REG_DWORD,
                NULL,
                (PVOID)&isGameRunning,
                &valueSize
            );

            if (isGameRunning)
            {
#ifdef KILL_MODE
                DisableSteamOverlay();
#endif
#ifdef KILL_MODE
                if (!helpersThrottled)
                    SuspendThread(steamThread);
#endif
                for (DWORD index = 0; index < throttledProcessCount; index++)
                    CloseHandle(throttledProcesses[index]);
                throttledProcessCount = ThrottleSteamHelpers(throttledProcesses);
                helpersThrottled = TRUE;
            }
            else if (helpersThrottled)
            {
#ifdef KILL_MODE
                ResumeThread(steamThread);
#endif
                for (DWORD index = 0; index < throttledProcessCount; index++)
                {
                    RestoreSteamHelper(throttledProcesses[index]);
                    CloseHandle(throttledProcesses[index]);
                }
                throttledProcessCount = 0;
                helpersThrottled = FALSE;
            }
        }
        RegCloseKey(steamKey);
    }
    return EXIT_SUCCESS;
}

static VOID CALLBACK SteamWindowEventProc(
    HWINEVENTHOOK eventHook,
    DWORD event,
    HWND window,
    LONG objectId,
    LONG childId,
    DWORD eventThreadId,
    DWORD eventTime
)
{
    (VOID)eventHook;
    (VOID)event;
    (VOID)objectId;
    (VOID)childId;
    (VOID)eventTime;

    WCHAR className[16] = {0};
    GetClassNameW(window, className, 16);

    if (CompareStringOrdinal(L"vguiPopupWindow", -1, className, -1, FALSE) != CSTR_EQUAL ||
        GetWindowTextLengthW(window) < 1)
        return;

#ifdef KILL_MODE
    if (!InterlockedCompareExchange(&g_overlayWorkerStarted, 1, 0))
    {
        HANDLE overlayThread = CreateThread(NULL, 0, DisableSteamOverlayWorker, NULL, 0, NULL);
        if (overlayThread)
            CloseHandle(overlayThread);
        else
            InterlockedExchange(&g_overlayWorkerStarted, 0);
    }
#endif

    if (!InterlockedCompareExchange(&g_trayThreadStarted, 1, 0))
    {
        HANDLE trayThread = CreateThread(NULL, 0, RunTrayWindow, NULL, 0, NULL);
        if (trayThread)
            CloseHandle(trayThread);
        else
            InterlockedExchange(&g_trayThreadStarted, 0);
    }

    if (!InterlockedCompareExchange(&g_monitorThreadStarted, 1, 0))
    {
        HANDLE monitorThread = CreateThread(NULL, 0, MonitorSteamState, (LPVOID)(ULONG_PTR)eventThreadId, 0, NULL);
        if (monitorThread)
            CloseHandle(monitorThread);
        else
            InterlockedExchange(&g_monitorThreadStarted, 0);
    }
}

static DWORD WINAPI InitializeEventMonitoring(LPVOID lpParameter)
{
    (VOID)lpParameter;

    HWINEVENTHOOK eventHook = SetWinEventHook(
        EVENT_OBJECT_CREATE,
        EVENT_OBJECT_CREATE,
        NULL,
        SteamWindowEventProc,
        GetCurrentProcessId(),
        0,
        WINEVENT_OUTOFCONTEXT
    );

    if (!eventHook)
        return EXIT_FAILURE;

    MSG message = {0};

    while (GetMessageW(&message, NULL, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    UnhookWinEvent(eventHook);
    return EXIT_SUCCESS;
}

static DWORD WINAPI RunTrayWindow(LPVOID lpParameter)
{
    (VOID)lpParameter;

    WNDCLASSW windowClass = {0};
    windowClass.lpszClassName = L" ";
    windowClass.hInstance = GetModuleHandleW(NULL);
    windowClass.lpfnWndProc = (WNDPROC)TrayWindowProc;
    ATOM classAtom = RegisterClassW(&windowClass);

    CreateWindowExW(
        WS_EX_LEFT | WS_EX_LTRREADING,
        (LPCWSTR)(ULONG_PTR)classAtom,
        NULL,
        WS_OVERLAPPED,
        0,
        0,
        0,
        0,
        NULL,
        NULL,
        GetModuleHandleW(NULL),
        NULL
    );

    MSG message = {0};
    while (GetMessageW(&message, NULL, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return EXIT_SUCCESS;
}

static BOOL IsSteamExecutable(VOID)
{
    WCHAR modulePath[MAX_PATH];
    DWORD pathLength = GetModuleFileNameW(NULL, modulePath, MAX_PATH);
    if (!pathLength || pathLength >= MAX_PATH)
        return FALSE;

    WCHAR *fileName = modulePath;
    for (WCHAR *character = modulePath; *character; character++)
    {
        if (*character == L'\\')
            fileName = character + 1;
    }

    return CompareStringOrdinal(fileName, -1, L"steam.exe", -1, TRUE) == CSTR_EQUAL;
}

BOOL WINAPI DllMainCRTStartup(HINSTANCE hLibModule, DWORD dwReason, LPVOID lpReserved)
{
    if (dwReason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hLibModule);
        if (IsSteamExecutable())
        {
            HANDLE monitorThread = CreateThread(NULL, 0, InitializeEventMonitoring, NULL, 0, NULL);
            if (monitorThread)
                CloseHandle(monitorThread);
        }
    }
#ifdef KILL_MODE
    else if (dwReason == DLL_PROCESS_DETACH)
    {
        RestoreSteamOverlay();
    }
#endif
    return TRUE;
}
