/* Send key presses to a window of the same Wine prefix through SendInput.
 * Usage: sendkey.exe <window title substring> <virtual key> [hold ms] [...]
 * Each key is given as a decimal or 0x-prefixed virtual-key code. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "windows.h"

static const char *wanted;
static HWND found;

static BOOL CALLBACK find_window(HWND window, LPARAM unused)
{
    char title[256];
    if (!IsWindowVisible(window) || !GetWindowTextA(window, title, sizeof(title))) return TRUE;
    if (!strstr(title, wanted)) return TRUE;
    found = window;
    return FALSE;
}

static void send_key(UINT vk, BOOL up)
{
    INPUT input = {0};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.wScan = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    input.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    if (vk >= VK_PRIOR && vk <= VK_DOWN) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    SendInput(1, &input, sizeof(input));
}

int main(int argc, char **argv)
{
    int i;
    if (argc < 3)
    {
        puts("usage: sendkey <window title substring> <virtual key> [hold ms] [<virtual key> [hold ms]]...");
        return 2;
    }
    wanted = argv[1];
    EnumWindows(find_window, 0);
    if (!found) { printf("no visible window titled \"%s\"\n", wanted); return 1; }
    SetForegroundWindow(found);
    Sleep(200);
    printf("window %p, foreground %p\n", found, GetForegroundWindow());
    for (i = 2; i < argc; i += 2)
    {
        UINT vk = strtoul(argv[i], NULL, 0);
        UINT hold = i + 1 < argc ? strtoul(argv[i + 1], NULL, 0) : 80;
        send_key(vk, FALSE);
        Sleep(hold);
        send_key(vk, TRUE);
        Sleep(150);
        printf("sent key %#x for %u ms\n", vk, hold);
    }
    return 0;
}
