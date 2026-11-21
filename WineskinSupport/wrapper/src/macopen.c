/* macopen.c -- the engine's notepad.exe, wordpad.exe, wmplayer.exe and winefile.exe (stage-engine.sh
 * installs it under each name).
 *
 * A wrapper's documents open in the Mac's applications: this program gives the file it is started with
 * to winebrowser, which has macOS open it in the user's application for it (TextEdit for text, unless
 * the user chose another), and ends. Switches (/p, /a, /play, ...) are skipped. A URL goes to winebrowser
 * as it is. A file that does not exist is created empty first, as the Windows editors offer to; a name
 * without an extension that does not exist is tried with ".txt", as Notepad does. Started with no file,
 * it opens TextEdit, or QuickTime Player as wmplayer.exe. As winefile.exe it gives the folder (C:\ with
 * none) to explorer.exe, which shows it in the Finder. It is built without the C runtime, to be a few
 * kilobytes. */
#include <windows.h>

static void run( WCHAR *command )
{
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;

    if (CreateProcessW( NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi ))
    {
        CloseHandle( pi.hThread );
        CloseHandle( pi.hProcess );
    }
}

static WCHAR *find_char( WCHAR *str, WCHAR ch )
{
    for (; *str; str++) if (*str == ch) return str;
    return NULL;
}

/* Whether this program runs under a name: the last part of its file name, without regard to case. */
static int named( const WCHAR *name )
{
    static WCHAR module[MAX_PATH];
    WCHAR *base;
    DWORD len = GetModuleFileNameW( NULL, module, MAX_PATH );

    if (!len || len >= MAX_PATH) return 0;
    for (base = module + len; base > module && base[-1] != '\\' && base[-1] != '/'; base--) /* nothing */;
    return !lstrcmpiW( base, name );
}

static int open_document( WCHAR *p )
{
    static WCHAR name[MAX_PATH], path[MAX_PATH + 8], command[2 * MAX_PATH + 64], system[MAX_PATH];
    int player = named( L"wmplayer.exe" ), folders = named( L"winefile.exe" );
    WCHAR *end, *q;
    DWORD len;
    HANDLE file;

    GetSystemDirectoryW( system, MAX_PATH );
    if (folders)
    {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '"')
        {
            p++;
            if ((end = find_char( p, '"' ))) *end = 0;
        }
        if (lstrlenW( p ) >= MAX_PATH) return 1;
        system[lstrlenW( system ) - lstrlenW( L"\\system32" )] = 0;
        wsprintfW( command, L"\"%s\\explorer.exe\" \"%s\"", system, *p ? p : L"C:\\" );
        run( command );
        return 0;
    }
    for (;;)
    {
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '/' && *p != '-') break;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    if (*p == '"')
    {
        p++;
        if ((end = find_char( p, '"' ))) *end = 0;
    }
    else
    {
        end = p + lstrlenW( p );
        while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
    }
    if (!*p || lstrlenW( p ) >= MAX_PATH)
    {
        wsprintfW( command, L"\"%s\\start.exe\" /unix /usr/bin/open -a \"%s\"", system,
                   player ? L"QuickTime Player" : L"TextEdit" );
        run( command );
        return 0;
    }
    for (q = p; *q && *q != ':'; q++) /* nothing */;
    if (q > p + 1 && q[0] == ':' && q[1] == '/' && q[2] == '/')
    {
        wsprintfW( command, L"\"%s\\winebrowser.exe\" \"%s\"", system, p );
        run( command );
        return 0;
    }
    lstrcpyW( name, p );
    if (!player && GetFileAttributesW( name ) == INVALID_FILE_ATTRIBUTES && lstrlenW( name ) < MAX_PATH - 4)
    {
        WCHAR *base = name + lstrlenW( name );

        while (base > name && base[-1] != '\\' && base[-1] != '/') base--;
        if (!find_char( base, '.' ))
        {
            lstrcatW( name, L".txt" );
            if (GetFileAttributesW( name ) == INVALID_FILE_ATTRIBUTES) name[lstrlenW( name ) - 4] = 0;
        }
    }
    len = GetFullPathNameW( name, MAX_PATH, path, NULL );
    if (!len || len >= MAX_PATH) return 1;
    if (player)
    {
        if (GetFileAttributesW( path ) == INVALID_FILE_ATTRIBUTES) return 1;
    }
    else
    {
        file = CreateFileW( path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL );
        if (file != INVALID_HANDLE_VALUE) CloseHandle( file );
    }
    wsprintfW( command, L"\"%s\\winebrowser.exe\" \"%s\"", system, path );
    run( command );
    return 0;
}

/* The program's entry point: there is no C runtime in it. */
void WINAPI entry(void)
{
    WCHAR *p = GetCommandLineW();

    /* past the program's own name */
    if (*p == '"')
    {
        for (p++; *p && *p != '"'; p++) /* nothing */;
        if (*p) p++;
    }
    else while (*p && *p != ' ' && *p != '\t') p++;
    ExitProcess( open_document( p ) );
}
