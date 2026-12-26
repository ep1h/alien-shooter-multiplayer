/**
 * @file dllmain.c
 * @brief Entry point of alien shooter multiplayer client.
 *
 */
#include <stdbool.h>
#include <windows.h>
#include "utils/console/console.h"
#include "multiplayer.h"

#define KEY_POLL_INTERVAL_MS 100
/* Time for the game thread to leave DLL code after the multiplayer component
   has been destroyed and before the DLL is unloaded. */
#define UNLOAD_GRACE_PERIOD_MS 500

static HINSTANCE instance_handle = 0;


/**
 * @brief Entry point into a DLL.
 *
 * @param[in] hinst    Base address of the DLL.
 * @param[in] reason   The reason for calling the DLL entry point.
 * @param[in] reserved For reason = DLL_PROCESS_ATTACH: NULL for dynamic loads
 *                     and non-NULL for static loads.
 *                     For reason = DLL_PROCESS_DETACH: NULL if FreeLibrary has
 *                     been called or the DLL load failed and non-NULL if the
 *                     process is terminating.
 *
 * @return Injection/uninjection result.
 */
BOOL WINAPI DllMain(HMODULE hinst, DWORD reason, LPVOID reserved);

/**
 * @brief Initialization of the components required for the DLL to work.
 *
 * @return true
 * @return false
 */
static bool dllmain_init(void);

/**
 * @brief Main loop of the DLL. Polls hotkeys and returns once the multiplayer
 *        component has been shut down.
 */
static void dllmain_loop(void);

/**
 * @brief Checks whether a key has been pressed since the previous call.
 *
 * @param[in]     vkey        Virtual key code.
 * @param[in,out] was_pressed Key state from the previous call.
 */
static bool is_key_just_pressed_(int vkey, bool* was_pressed);

/**
 * @brief Main thread of the DLL.
 */
static DWORD WINAPI dllmain_entry(LPVOID param);

static bool dllmain_init(void)
{
    if (console_init())
    {
        if (multiplayer_init())
        {
            return true;
        }
        console_destroy();
    }
    return false;
}

static bool is_key_just_pressed_(int vkey, bool* was_pressed)
{
    bool is_pressed = (GetAsyncKeyState(vkey) & 0x8000) != 0;
    bool result = is_pressed && !*was_pressed;
    *was_pressed = is_pressed;
    return result;
}

static void dllmain_loop(void)
{
    bool f6_pressed = false;
    bool f12_pressed = false;
    /* Game state is only modified on the game thread, so hotkeys are posted
       as commands instead of being executed here. */
    while (multiplayer_is_running())
    {
        Sleep(KEY_POLL_INTERVAL_MS);
        if (is_key_just_pressed_(VK_F6, &f6_pressed))
        {
            multiplayer_post_command(MULTIPLAYER_COMMAND_SPAWN_WEAPONS);
        }
        if (is_key_just_pressed_(VK_F12, &f12_pressed))
        {
            multiplayer_post_command(MULTIPLAYER_COMMAND_SHUTDOWN);
        }
    }
    Sleep(UNLOAD_GRACE_PERIOD_MS);
}

static DWORD WINAPI dllmain_entry(LPVOID param)
{
    (void)param;
    if (dllmain_init())
    {
        console_log("dllmain_entry()\n");
        dllmain_loop();
        console_destroy();
    }
    FreeLibraryAndExitThread(instance_handle, 0);
    return 0;
}

BOOL WINAPI DllMain(HMODULE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        DWORD thread_id = 0;
        instance_handle = hinst;
        CloseHandle(CreateThread(NULL, 0, dllmain_entry, 0x0, 0, &thread_id));
    }
    return TRUE;
}
