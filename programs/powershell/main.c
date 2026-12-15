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

/* WINESKIN: an interpreter for the part of the Windows PowerShell 5.1 language that installers and programs run through
 * powershell.exe (electron-builder's NSIS scripts, for one: "Get-CimInstance -ClassName Win32_Process |
 * ? {$_.Path -and $_.Path.StartsWith('<dir>', 'CurrentCultureIgnoreCase')} | % { Stop-Process -Id $_.ProcessId
 * -Force }").
 *
 * Language: pipelines, whose stages run an item at a time; functions and filters with parameters (types, defaults,
 * switches, Mandatory, ValueFromPipeline, ValidateSet, Alias), begin/process/end blocks, script blocks, splatting and
 * scopes; if, switch, while, do, for, foreach with break, continue and labels; return, exit, throw, try/catch/finally,
 * trap; variables ($global:, $script:, $env:), typed variables, multiple and compound assignment; strings with
 * expansion, here-strings; numbers with suffixes; arrays, hash tables, [ordered], [pscustomobject], casts; the
 * operators; redirection of the streams 1 to 6 to files, $null and each other; classes and enums (classes.c).
 * Background jobs run in another powershell.exe ("-s"); events come from the engine, processes and their redirected
 * output, timers, file system watchers and WebClient's asynchronous calls (jobs.c). Add-Type takes the declarations
 * of a C# text that need no code compiled (pinvoke.c). Workflows and DSC configurations are refused; remoting fails
 * as without the WinRM service; modules are script files.
 *
 * Errors: records with category, position and id, shown as Windows PowerShell shows them; terminating and
 * non-terminating ones, $ErrorActionPreference, -ErrorAction, -ErrorVariable, $Error, $?.
 *
 * .NET: no runtime, but the members scripts use of the types in value.c's table: strings, numbers, dates, [Math],
 * [Convert], [Environment], [IO.Path], [IO.File], [IO.Directory], [regex], [guid], [version], collections, encodings,
 * processes, registry keys, WebClient... (dotnet.c), zip archives (archive.c), and COM objects through IDispatch.
 *
 * Commands: the cmdlets in cmdlets.c's table, aliases, functions, .ps1 files and programs. Output that no command
 * takes is formatted as tables and lists (output.c).
 *
 * Command line: -Command (-c) <text...>, -Command - (the script from standard input), -File <path> <arguments>,
 * -EncodedCommand <base64 UTF-16>, -NoExit (standard input gives further commands after the script, unless it
 * exits); the other options (-NoProfile, -NonInteractive, -ExecutionPolicy ...) are accepted and, but for
 * -ExecutionPolicy, ignored. An option may be given by its first letters.
 *
 * The exit code is the script's "exit n"; without it, with -Command and the like 1 when the last statement failed and
 * 0 otherwise, with -File 1 when an error ended the script and 0 otherwise. */

#include "powershell.h"

WINE_DEFAULT_DEBUG_CHANNEL(powershell);

/* running scripts */

struct parse_state
{
    struct parser ps;
    struct node *tree;
};

static void parse_text( void *arg )
{
    struct parse_state *state = arg;
    state->tree = parse_script_block( &state->ps, 0 );
    if (*state->ps.p)
        syntax_error( &state->ps, L"Unexpected token '%s' in expression or statement.", current_token( &state->ps ) );
}

/* the script block of a text. With incomplete_ok it is NULL when the text ends inside a statement; other errors are
 * raised. */
struct node *parse_script( const WCHAR *text, const WCHAR *file, BOOL incomplete_ok )
{
    struct source *source = xalloc( sizeof(*source) );
    struct parse_state state = { { NULL } };
    enum flow flow;

    while (*text == 0xfeff) text++;
    source->text = xstrdup( text );
    source->file = file;
    state.ps.p = source->text;
    state.ps.source = source;
    flow = protect( parse_text, &state );
    if (state.ps.incomplete && incomplete_ok) return NULL;
    if (flow == FLOW_ERROR) raise_error( unwinding.error, TRUE );
    if (state.ps.modules)
    {
        unsigned int i;
        for (i = 0; i < state.ps.modules->count; i++) using_module( to_string( item( state.ps.modules, i ) ), file );
    }
    if (state.ps.types) define_types( state.ps.types );
    return state.tree;
}

struct value *script_block_of_file( const WCHAR *path )
{
    WCHAR *text = read_script( path );
    if (!text)
        throw_error( L"System.IO.FileNotFoundException", L"ObjectNotFound", L"FileNotFound", new_string( path ),
                     L"Could not find file '%s'.", path );
    return new_block( parse_script( text, path, FALSE ) );
}

/* a script that runs at the top level */
struct script
{
    const WCHAR *text;
    const WCHAR *file;          /* NULL: not from a file */
    struct elements args;
    BOOL incomplete_ok, incomplete;
};

static struct value *stdin_lines(void)
{
    struct array_sink sink = { { array_sink_write }, new_array() };
    HANDLE input = GetStdHandle( STD_INPUT_HANDLE );
    DWORD mode, read, size = 0;
    char buffer[4096], *data = NULL;

    if (!input || GetConsoleMode( input, &mode )) return sink.array;
    while (ReadFile( input, buffer, sizeof(buffer), &read, NULL ) && read)
    {
        char *bigger = xalloc_data( size + read );
        if (size) memcpy( bigger, data, size );
        memcpy( bigger + size, buffer, read );
        data = bigger;
        size += read;
    }
    emit_lines( &sink.sink, decode_text( data, size, GetOEMCP() ) );
    return sink.array;
}

static void run_script_protected( void *arg )
{
    struct script *script = arg;
    struct invocation inv = { NULL };

    inv.block = parse_script( script->text, script->file, script->incomplete_ok );
    if (!inv.block) { script->incomplete = TRUE; return; }
    inv.out = &host_sink;
    start_invocation( &inv, &script->args, FALSE );
    if (wcsstr( script->text, L"$input" )) inv.input = stdin_lines();
    run_part( &inv, 1 );
    run_part( &inv, 2 );
    run_part( &inv, 3 );
}

static BOOL exited;     /* a script ran "exit" */

/* runs a script to its end; FLOW_NONE, FLOW_EXIT or FLOW_ERROR */
static enum flow run_script( struct script *script )
{
    enum flow flow;

    TRACE( "script %s\n", debugstr_w(script->text) );
    memset( &ctx, 0, sizeof(ctx) );
    ctx.scope = &global_scope;
    flow = protect( run_script_protected, script );
    if (script->incomplete) return FLOW_NONE;
    if (flow == FLOW_ERROR)
    {
        ctx.error_action = L"Continue";  /* shown whatever the preference */
        show_error( unwinding.error );
        ctx.error_action = NULL;
        last_failed = TRUE;
    }
    host_end();
    if (flow == FLOW_EXIT) exited = TRUE;
    return flow == FLOW_EXIT || flow == FLOW_ERROR ? flow : FLOW_NONE;
}

static int run_command_text( const WCHAR *text )
{
    struct script script = { text };
    enum flow flow;

    last_failed = FALSE;
    flow = run_script( &script );
    if (flow == FLOW_EXIT) return exit_code;
    return flow == FLOW_ERROR || last_failed ? 1 : 0;
}

/* the interactive prompt, written when standard input is a console */
static void prompt( BOOL several )
{
    DWORD mode;
    if (!GetConsoleMode( GetStdHandle( STD_INPUT_HANDLE ), &mode )) return;
    host_write( several ? L">> " : format( L"PS %s> ", to_string( location() ) ) );
}

/* runs standard input a statement at a time as its lines arrive, as for a program that writes commands to it and
 * reads their output; an empty line ends a statement of several lines. With prompts, as an interactive shell: a
 * prompt in front of each statement when standard input is a console. */
static int run_stdin( BOOL prompts )
{
    HANDLE input = GetStdHandle( STD_INPUT_HANDLE );
    struct text line = { NULL }, pending = { NULL };
    char bytes[8];
    BOOL several = FALSE, start = TRUE;
    DWORD read;

    for (;;)
    {
        unsigned int count = 0, need = 1;
        BOOL eof = FALSE;
        struct script script = { NULL };

        if (start && prompts) prompt( several );
        start = FALSE;

        while (count < need && !eof)  /* a UTF-8 character */
        {
            eof = !ReadFile( input, &bytes[count], 1, &read, NULL ) || !read;
            if (!eof && !count)
                need = (BYTE)bytes[0] < 0xc0 ? 1 : (BYTE)bytes[0] < 0xe0 ? 2 : (BYTE)bytes[0] < 0xf0 ? 3 : 4;
            if (!eof) count++;
        }
        if (count && bytes[0] != '\n') { text_add( &line, bytes_to_text( bytes, count, CP_UTF8 ) ); if (!eof) continue; }
        start = TRUE;
        if (line.len || !eof)
        {
            text_add( &pending, text_get( &line ) );
            text_char( &pending, '\n' );
        }
        if (pending.len && (!several || eof || !*trimmed( text_get( &line ), line.s + line.len )))
        {
            enum flow flow;
            script.text = pending.s;
            script.incomplete_ok = !eof;
            flow = run_script( &script );
            if (flow == FLOW_EXIT) return exit_code;
            several = script.incomplete;
            if (!script.incomplete) memset( &pending, 0, sizeof(pending) );
        }
        memset( &line, 0, sizeof(line) );
        if (eof) return last_failed ? 1 : 0;
    }
}

static int run_file( int argc, WCHAR **argv )
{
    struct script script = { NULL };
    struct value *invocation = new_object( L"System.Management.Automation.InvocationInfo" ), *info;
    WCHAR *path = full_path( argv[0] );
    enum flow flow;
    int i;

    if (!same( path_extension( path ), L".ps1" ) && GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES)
    {
        host_write_error( format( L"Processing -File '%s' failed because the file does not have a '.ps1' extension. "
                                  L"Specify a valid Windows PowerShell script file name, and then try again.\r\n",
                                  argv[0] ) );
        return 0xfffd0000;
    }
    if (!(script.text = read_script( path )))
    {
        host_write_error( format( L"The argument '%s' to the -File parameter does not exist. Provide the path to an "
                                  L"existing '.ps1' file as an argument to the -File parameter.\r\n", argv[0] ) );
        return 0xfffd0000;
    }
    script.file = path;
    for (i = 1; i < argc; i++)
    {
        WCHAR *colon = wcschr( argv[i], ':' );
        if (!is_dash( argv[i][0] ) || !iswalpha( argv[i][1] ))
            add_element( &script.args, NULL, new_string( argv[i] ), NULL );
        else if (!colon) add_element( &script.args, argv[i] + 1, NULL, NULL );
        else
        {
            WCHAR *value = colon + 1;
            add_element( &script.args, xstrndup( argv[i] + 1, colon - argv[i] - 1 ), one_of( value, L"$true|$false" ) ?
                         new_bool( same( value, L"$true" ) ) : new_string( value ), NULL );
        }
    }
    set_script_path( &global_scope, path );
    info = command_info( path_name( path ), L"ExternalScript", path );
    object_set( invocation, L"MyCommand", info );
    object_set( invocation, L"InvocationName", new_string( path ) );
    object_set( invocation, L"PositionMessage", new_string( L"" ) );
    object_set( invocation, L"Line", new_string( L"" ) );
    set_variable( L"MyInvocation", invocation );
    flow = run_script( &script );
    return flow == FLOW_EXIT ? exit_code : flow == FLOW_ERROR ? 1 : 0;
}

static void set_up_session(void)
{
    static const WCHAR *const preferences[][2] =
    {
        { L"ErrorActionPreference", L"Continue" }, { L"WarningPreference", L"Continue" },
        { L"VerbosePreference", L"SilentlyContinue" },
        { L"DebugPreference", L"SilentlyContinue" }, { L"InformationPreference", L"SilentlyContinue" },
        { L"ProgressPreference", L"Continue" },
        { L"ConfirmPreference", L"High" },
    };
    static const WCHAR functions[] =
        L"function mkdir { param([string[]]$Path, [string]$Name, [switch]$Force) New-Item -ItemType Directory "
        L"@PSBoundParameters }\n"
        L"function Pause { $null = Read-Host 'Press Enter to continue...' }\n";
    struct value *table = new_hash( FALSE ),
        *host = new_object( L"System.Management.Automation.Internal.Host.InternalHost" );
    struct value *ui = new_object( L"System.Management.Automation.Internal.Host.InternalHostUserInterface" ), *raw, *size,
        *v;
    struct script script = { functions };
    RTL_OSVERSIONINFOEXW os = { sizeof(os) };
    WCHAR path[MAX_PATH], *slash, *version;
    unsigned int i;

    memset( &ctx, 0, sizeof(ctx) );
    ctx.scope = &global_scope;
    error_history = new_list( NULL );
    for (i = 0; i < ARRAY_SIZE(preferences); i++) set_variable( preferences[i][0], new_string( preferences[i][1] ) );

    hash_set( table, new_string( L"PSVersion" ), new_version( L"5.1.19041.1" ) );
    hash_set( table, new_string( L"PSEdition" ), new_string( L"Desktop" ) );
    v = new_array();
    for (i = 0; i < 7; i++)
    {
        static const WCHAR *const versions[] = { L"1.0", L"2.0", L"3.0", L"4.0", L"5.0", L"5.1", L"5.1.19041.1" };
        array_add( v, new_version( versions[i] ) );
    }
    hash_set( table, new_string( L"PSCompatibleVersions" ), v );
    RtlGetVersion( &os );
    version = format( L"%lu.%lu.%lu.1", os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber );
    hash_set( table, new_string( L"BuildVersion" ), new_version( version ) );
    hash_set( table, new_string( L"CLRVersion" ), new_version( L"4.0.30319.42000" ) );
    hash_set( table, new_string( L"WSManStackVersion" ), new_version( L"3.0" ) );
    hash_set( table, new_string( L"PSRemotingProtocolVersion" ), new_version( L"2.3" ) );
    hash_set( table, new_string( L"SerializationVersion" ), new_version( L"1.1.0.1" ) );
    set_variable( L"PSVersionTable", table );

    object_set( host, L"Name", new_string( L"ConsoleHost" ) );
    object_set( host, L"Version", new_version( L"5.1.19041.1" ) );
    raw = new_object( L"System.Management.Automation.Internal.Host.InternalHostRawUserInterface" );
    size = new_object( L"System.Management.Automation.Host.Size" );
    object_set( size, L"Width", new_int( output_width() + 1 ) );
    object_set( size, L"Height", new_int( 25 ) );
    size->obj->text = format( L"%d,25", output_width() + 1 );
    object_set( raw, L"ForegroundColor", new_enum( find_enumeration( L"System.ConsoleColor" ), 7 ) );
    object_set( raw, L"BackgroundColor", new_enum( find_enumeration( L"System.ConsoleColor" ), 0 ) );
    object_set( raw, L"BufferSize", size );
    object_set( raw, L"WindowSize", size );
    object_set( raw, L"WindowTitle", new_string( L"Windows PowerShell" ) );
    object_set( ui, L"RawUI", raw );
    object_set( host, L"UI", ui );
    object_set( host, L"CurrentCulture", static_member( L"System.Globalization.CultureInfo", L"CurrentCulture" ) );
    object_set( host, L"CurrentUICulture", object_get( host, L"CurrentCulture" ) );
    set_variable( L"Host", host );

    set_variable( L"HOME", new_string( special_folder( CSIDL_PROFILE ) ) );
    GetModuleFileNameW( NULL, path, MAX_PATH );
    if ((slash = wcsrchr( path, '\\' ))) *slash = 0;
    set_variable( L"PSHOME", new_string( path ) );
    set_variable( L"ShellId", new_string( L"Microsoft.PowerShell" ) );
    set_variable( L"PSCulture", object_get( object_get( host, L"CurrentCulture" ), L"Name" ) );
    set_variable( L"PSUICulture", object_get( object_get( host, L"CurrentCulture" ), L"Name" ) );
    set_variable( L"PROFILE", new_string( format( L"%s\\WindowsPowerShell\\Microsoft.PowerShell_profile.ps1",
                                                  special_folder( CSIDL_PERSONAL ) ) ) );
    set_variable( L"PSSessionApplicationName", new_string( L"wsman" ) );
    set_variable( L"PSScriptRoot", new_string( L"" ) );
    set_variable( L"PSCommandPath", new_string( L"" ) );
    set_variable( L"LASTEXITCODE", null );
    set_variable( L"NestedPromptLevel", new_int( 0 ) );
    set_variable( L"OutputEncoding", new_encoding( 20127, FALSE ) );
    run_script( &script );
}

/* command line */

static WCHAR *join_args( int argc, WCHAR **argv, int first )
{
    struct text t = { NULL };
    int i;
    for (i = first; i < argc; i++) text_add( &t, format( i > first ? L" %s" : L"%s", argv[i] ) );
    return text_get( &t );
}

/* whether an option is a start of name, of at least the length of shortest, or one of the other names */
static BOOL is_option( const WCHAR *opt, const WCHAR *name, const WCHAR *shortest, const WCHAR *others )
{
    return (starts_with( name, opt ) && wcslen( opt ) >= wcslen( shortest )) || one_of( opt, others );
}

struct command_line { int argc; WCHAR **argv; int ret; };

/* with -NoExit, what standard input gives runs after the script, unless the script exited */
static int after_script( int ret, BOOL no_exit )
{
    if (!no_exit || exited) return ret;
    return run_stdin( TRUE );
}

static int run_command_line( int argc, WCHAR **argv )
{
    BOOL no_exit = FALSE;
    int i;

    set_up_session();
    for (i = 1; i < argc; i++)
    {
        const WCHAR *opt = argv[i];

        if (!is_dash( opt[0] ) && opt[0] != '/')
            return after_script( run_command_text( join_args( argc, argv, i ) ), no_exit );
        opt++;
        if (is_dash( *opt )) opt++;
        if (!*opt) return run_stdin( FALSE );
        if (is_option( opt, L"Command", L"c", L"" ))
        {
            if (i + 1 < argc && !wcscmp( argv[i + 1], L"-" )) return run_stdin( FALSE );
            return after_script( run_command_text( join_args( argc, argv, i + 1 ) ), no_exit );
        }
        if (is_option( opt, L"EncodedCommand", L"e", L"ec" ) && !same( opt, L"ex" ))
        {
            struct value *bytes = i + 1 < argc ? from_base64( argv[i + 1] ) : NULL;
            if (!bytes)
            {
                host_write_error( L"Cannot process the command because the value specified with -EncodedCommand is not "
                                  L"properly encoded. The value must be Base64 encoded.\r\n" );
                return 0xfffd0000;
            }
            return after_script( run_command_text( xstrndup( (WCHAR *)bytes->bytes, bytes->count / sizeof(WCHAR) ) ),
                                 no_exit );
        }
        if (is_option( opt, L"File", L"f", L"" ))
        {
            if (i + 1 >= argc) return 0xfffd0000;
            if (!wcscmp( argv[i + 1], L"-" )) return run_stdin( FALSE );
            return after_script( run_file( argc - i - 1, argv + i + 1 ), no_exit );
        }
        if (is_option( opt, L"ExecutionPolicy", L"ex", L"ep" ) && i + 1 < argc)
        {
            process_policy = find_policy( argv[++i] );
            continue;
        }
        /* options with a value */
        if (is_option( opt, L"WindowStyle", L"w", L"" ) || is_option( opt, L"InputFormat", L"i", L"if" ) ||
            is_option( opt, L"OutputFormat", L"o", L"of" ) ||
            is_option( opt, L"Version", L"v", L"" ) || is_option( opt, L"ConfigurationName", L"config", L"" ) ||
                is_option( opt, L"PSConsoleFile", L"p", L"" ) ||
            is_option( opt, L"WorkingDirectory", L"wo", L"wd" ))
        {
            i++;
            continue;
        }
        if (is_option( opt, L"NoExit", L"noe", L"" )) no_exit = TRUE;
        if (!wcscmp( opt, L"s" ) || same( opt, L"ServerMode" )) return run_job_server();  /* the process of a job */
        /* -NoProfile, -NonInteractive, -NoLogo, -Sta, -Mta... */
    }
    /* an interactive shell: read commands from standard input */
    return run_stdin( TRUE );
}

static DWORD WINAPI shell_thread( void *arg )
{
    struct command_line *line = arg;
    line->ret = run_command_line( line->argc, line->argv );
    engine_exiting();
    return 0;
}

int __cdecl wmain( int argc, WCHAR *argv[] )
{
    /* a thread with a stack for deep recursion in scripts */
    struct command_line line = { argc, argv };
    HANDLE thread = CreateThread( NULL, sizeof(void *) == 8 ? 64 << 20 : 16 << 20, shell_thread, &line,
                                  STACK_SIZE_PARAM_IS_A_RESERVATION, NULL );

    WaitForSingleObject( thread, INFINITE );
    ExitProcess( line.ret );
}
