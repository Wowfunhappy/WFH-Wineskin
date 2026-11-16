/*
 * Copyright 2017 Jactry Zeng for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <windows.h> /* WINESKIN: app_process_script */
#include <tlhelp32.h> /* WINESKIN */
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(powershell);

/* WINESKIN: electron-builder's NSIS installers (Bitwarden, Obsidian, Signal...) check and end the running app
 * with "Get-CimInstance -ClassName Win32_Process | ? {$_.Path -and $_.Path.StartsWith('<dir>', ...)}" followed by
 * ".Count -gt 0) { exit 0 } else { exit 1 }" or "| % { Stop-Process -Id $_.ProcessId [-Force] }". Exiting 0 for
 * everything said the app always ran, and the update never installed. Returns the exit code, or -1 for other
 * scripts. */
static int app_process_script( const WCHAR *script )
{
    static const WCHAR starts_with[] = L"$_.Path.StartsWith('";
    WCHAR dir[MAX_PATH], path[MAX_PATH];
    const WCHAR *start, *end;
    PROCESSENTRY32W entry = { .dwSize = sizeof(entry) };
    BOOL stop = wcsstr( script, L"Stop-Process" ) != NULL;
    DWORD self = GetCurrentProcessId(), size;
    HANDLE snapshot, process;
    int count = 0;

    if (!wcsstr( script, L"Win32_Process" ) || !(start = wcsstr( script, starts_with ))) return -1;
    if (!stop && !wcsstr( script, L".Count -gt 0" )) return -1;
    start += ARRAY_SIZE(starts_with) - 1;
    if (!(end = wcschr( start, '\'' )) || end - start >= ARRAY_SIZE(dir)) return -1;
    memcpy( dir, start, (end - start) * sizeof(WCHAR) );
    dir[end - start] = 0;

    if ((snapshot = CreateToolhelp32Snapshot( TH32CS_SNAPPROCESS, 0 )) == INVALID_HANDLE_VALUE) return -1;
    if (Process32FirstW( snapshot, &entry ))
    {
        do
        {
            if (entry.th32ProcessID == self) continue;
            if (!(process = OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION | (stop ? PROCESS_TERMINATE : 0), FALSE,
                                         entry.th32ProcessID ))) continue;
            size = ARRAY_SIZE(path);
            if (QueryFullProcessImageNameW( process, 0, path, &size ) && !wcsnicmp( path, dir, wcslen( dir ) ))
            {
                WINE_TRACE( "process %04lx %s\n", entry.th32ProcessID, wine_dbgstr_w( path ) );
                count++;
                if (stop) TerminateProcess( process, 1 );
            }
            CloseHandle( process );
        } while (Process32NextW( snapshot, &entry ));
    }
    CloseHandle( snapshot );
    WINE_TRACE( "%d processes in %s%s\n", count, wine_dbgstr_w( dir ), stop ? " stopped" : "" );
    if (stop) return 0;
    return count ? 0 : 1;
}

int __cdecl wmain(int argc, WCHAR *argv[])
{
    int i, ret; /* WINESKIN */

    for (i = 1; i < argc - 1; i++) /* WINESKIN: see app_process_script */
    {
        if (wcsicmp( argv[i], L"-c" ) && wcsicmp( argv[i], L"-command" )) continue;
        if ((ret = app_process_script( argv[i + 1] )) >= 0) return ret;
    }

    WINE_FIXME("stub.\n");
    for (i = 0; i < argc; i++)
    {
        WINE_FIXME("argv[%d] %s\n", i, wine_dbgstr_w(argv[i]));
        if (!wcsicmp(argv[i], L"-command") && i < argc - 1 && !wcscmp(argv[i + 1], L"-"))
        {
            char command[4096], *p;

            ++i;
            while (fgets(command, sizeof(command), stdin))
            {
                WINE_FIXME("command %s.\n", debugstr_a(command));
                p = command;
                while (*p && !isspace(*p)) ++p;
                *p = 0;
                if (!stricmp(command, "exit"))
                    break;
            }
        }
    }
    return 0;
}
