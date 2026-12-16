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

#include "powershell.h"

/* sinks take a command's output */

void array_sink_write( struct sink *sink, struct value *v )
{
    array_add( ((struct array_sink *)sink)->array, v );
}

static void null_sink_write( struct sink *sink, struct value *v ) {}

struct sink null_sink = { null_sink_write };

/* a COM collection's items as an array; any other value as it is */
struct value *enumerable( struct value *v )
{
    struct value *items = v->type == V_COM ? com_items( v ) : NULL;
    return items ? items : v;
}

/* writes a value to a sink, enumerating an array */
void emit_all( struct sink *out, struct value *v )
{
    unsigned int i;

    v = enumerable( v );
    /* a struct goes down the pipeline as a copy, and so do the elements of an array of structs */
    if (v->type == V_ARRAY)
        for (i = 0; i < v->count; i++)
            out->write( out, v->class_name && !v->list ? native_copy( item( v, i ) ) : item( v, i ) );
    else if (v != &empty_value) out->write( out, native_copy( v ) );
}

/* the console streams */

UINT output_cp;  /* [Console]::OutputEncoding; 0: the console's */

void write_handle( HANDLE handle, const WCHAR *s )
{
    UINT cp = output_cp ? output_cp : GetConsoleOutputCP();
    DWORD mode, written;
    size_t len = wcslen( s );
    char *data;
    int size;

    if (!len) return;
    if (GetConsoleMode( handle, &mode ))
    {
        WriteConsoleW( handle, s, len, &written, NULL );
        return;
    }
    if (!cp) cp = GetOEMCP();
    size = WideCharToMultiByte( cp, 0, s, len, NULL, 0, NULL, NULL );
    data = xalloc_data( size + 1 );
    WideCharToMultiByte( cp, 0, s, len, data, size, NULL, NULL );
    WriteFile( handle, data, size, &written, NULL );
}

HANDLE transcript;      /* Start-Transcript's file, or NULL */

static void write_transcript( const WCHAR *s )
{
    struct value *text;
    DWORD written;

    if (!transcript) return;
    text = encode_text( s, wcslen( s ), CP_UTF8 );
    WriteFile( transcript, text->bytes, text->count, &written, NULL );
}

void host_write( const WCHAR *s )
{
    write_handle( GetStdHandle( STD_OUTPUT_HANDLE ), s );
    write_transcript( s );
}

void host_write_error( const WCHAR *s )
{
    write_handle( GetStdHandle( STD_ERROR_HANDLE ), s );
    write_transcript( s );
}
void host_line( const WCHAR *s ) { host_write( format( L"%s\r\n", s ) ); }

/* the width of the output, as Windows counts it: the console's columns but the last */
int output_width(void)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    static int width;

    if (!width)
    {
        HANDLE console = CreateFileW( L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                      OPEN_EXISTING, 0, NULL );
        width = 79;
        if (console != INVALID_HANDLE_VALUE)
        {
            if (GetConsoleScreenBufferInfo( console, &info ) && info.dwSize.X > 20) width = info.dwSize.X - 1;
            CloseHandle( console );
        }
    }
    return width;
}

/* error records */

struct parameter;

struct cmdlet;

/* the position of a node: "At line:1 char:5" and the line with the node's part underlined */
void set_position( struct value *info, struct node *node )
{
    const WCHAR *p, *line, *end, *text, *node_end;
    struct text t = { NULL };
    int number = 1, i;

    if (!node || !node->source || !node->start)
    {
        object_set( info, L"ScriptLineNumber", new_int( 0 ) );
        object_set( info, L"OffsetInLine", new_int( 0 ) );
        object_set( info, L"Line", new_string( L"" ) );
        object_set( info, L"ScriptName", null );
        object_set( info, L"PositionMessage", new_string( L"" ) );
        return;
    }
    text = line = node->source->text;
    for (p = text; p < node->start; p++) if (*p == '\n') { number++; line = p + 1; }
    for (end = line; *end && *end != '\n' && *end != '\r'; end++) ;
    node_end = min( node->end, end );
    object_set( info, L"ScriptLineNumber", new_int( number ) );
    object_set( info, L"OffsetInLine", new_int( node->start - line + 1 ) );
    object_set( info, L"Line", new_string_len( line, end - line ) );
    object_set( info, L"ScriptName", new_string( node->source->file ) );

    if (node->source->file)
        text_add( &t, format( L"At %s:%d char:%d\r\n", node->source->file, number, (int)(node->start - line + 1) ) );
    else text_add( &t, format( L"At line:%d char:%d\r\n", number, (int)(node->start - line + 1) ) );
    text_add( &t, L"+ " );
    if (node->start - line > 60)  /* a long line: the part around the node */
    {
        line = node->start - 40;
        text_add( &t, L"... " );
    }
    i = max( 120, node_end - line );
    if (end - line > i + 10)
    {
        text_add_len( &t, line, i );
        text_add( &t, L" ..." );
    }
    else text_add_len( &t, line, end - line );
    text_add( &t, L"\r\n+ " );
    if (line != text && line[-1] != '\n') text_pad( &t, 4 );
    text_pad( &t, node->start - line );
    for (i = max( 1, node_end - node->start ); i; i--) text_char( &t, '~' );
    object_set( info, L"PositionMessage", new_string( t.s ) );
}

struct value *new_exception( const WCHAR *class_name, const WCHAR *message, struct value *inner )
{
    struct value *e = new_object( class_name );
    object_set( e, L"Message", new_string( message ) );
    object_set( e, L"InnerException", inner ? inner : null );
    object_set( e, L"HResult", new_int( (int)0x80131501 ) );
    object_set( e, L"Data", new_hash( FALSE ) );
    object_set( e, L"Source", null );
    object_set( e, L"StackTrace", null );
    return e;
}

struct value *new_error( struct value *exception, const WCHAR *category, const WCHAR *id, struct value *target )
{
    struct value *record = new_object( L"System.Management.Automation.ErrorRecord" );
    struct value *info = new_object( L"System.Management.Automation.ErrorCategoryInfo" );
    struct value *invocation = new_object( L"System.Management.Automation.InvocationInfo" );
    const WCHAR *activity = ctx.call ? cmdlet_display_name( ctx.call->cmdlet ) : L"";
    const WCHAR *reason = short_type( exception->class_name ), *target_type = target->type == V_NULL ? L"" :
        short_type( type_name( target ) );
    WCHAR *target_text = to_string( target );
    size_t len = wcslen( target_text );

    if (len > 40) target_text = format( L"%.15s...%s", target_text, target_text + len - 15 );
    object_set( info, L"Category", new_string( category ) );
    object_set( info, L"Activity", new_string( activity ) );
    object_set( info, L"Reason", new_string( reason ) );
    object_set( info, L"TargetName", new_string( target_text ) );
    object_set( info, L"TargetType", new_string( target_type ) );
    info->obj->text = format( L"%s: (%s:%s) [%s], %s", category, target_text, target_type, activity, reason );

    set_position( invocation, ctx.node );
    object_set( invocation, L"MyCommand", new_string( ctx.call ? activity : NULL ) );
    object_set( invocation, L"InvocationName", new_string( ctx.call ? ctx.call->name : L"" ) );

    object_set( record, L"Exception", exception );
    object_set( record, L"TargetObject", target );
    object_set( record, L"CategoryInfo", info );
    object_set( record, L"FullyQualifiedErrorId",
                new_string( ctx.call ? format( L"%s,%s", id, cmdlet_class( ctx.call->cmdlet ) ) : id ) );
    object_set( record, L"ErrorDetails", null );
    object_set( record, L"InvocationInfo", invocation );
    object_set( record, L"ScriptStackTrace", new_string( L"at <ScriptBlock>, <No file>: line 1" ) );
    return record;
}

WCHAR *error_text( struct value *record )
{
    struct value *invocation = object_get( record, L"InvocationInfo" ), *command, *position, *id, *computer;
    struct text t = { NULL };
    WCHAR *message = to_string( member_of( object_get( record, L"Exception" ), L"Message" ) );

    command = member_of( invocation, L"MyCommand" );
    position = member_of( invocation, L"PositionMessage" );
    id = object_get( record, L"FullyQualifiedErrorId" );
    if (invocation->type == V_OBJECT && (position = object_get( invocation, L"WriteError" )))  /* from Write-Error */
    {
        text_add( &t, format( L"%s : %s\r\n", to_string( position ), message ) );
        position = member_of( invocation, L"PositionMessage" );
        if (to_bool( position )) text_add( &t, format( L"%s\r\n", to_string( position ) ) );
    }
    else
    {
        BOOL parse_error = same( object_get( record, L"Exception" )->class_name,
                                 L"System.Management.Automation.ParseException" );
        position = member_of( invocation, L"PositionMessage" );
        if (to_bool( command )) text_add( &t, format( L"%s : ", to_string( command ) ) );
        if (!parse_error) text_add( &t, format( L"%s\r\n", message ) );
        if (to_bool( position )) text_add( &t, format( L"%s\r\n", to_string( position ) ) );
        if (parse_error) text_add( &t, format( L"%s\r\n", message ) );
    }
    text_add( &t, format( L"    + CategoryInfo          : %s\r\n", to_string( object_get( record, L"CategoryInfo" ) ) ) );
    text_add( &t, format( L"    + FullyQualifiedErrorId : %s\r\n", to_string( id ) ) );
    if ((computer = object_get( record, L"PSComputerName" )))  /* from a job */
        text_add( &t, format( L"    + PSComputerName        : %s\r\n", to_string( computer ) ) );
    text_add( &t, L" \r\n" );
    return t.s;
}

WCHAR *error_action(void)
{
    return ctx.error_action ? xstrdup( ctx.error_action ) : to_string( get_variable( L"ErrorActionPreference" ) );
}

struct value *error_history;     /* $Error: an ArrayList, the newest first */

static void remember_error( struct value *record )
{
    if (error_history->count && item( error_history, 0 ) == record) return;
    array_add( error_history, null );
    memmove( error_history->items + 1, error_history->items, (error_history->count - 1) * sizeof(*error_history->items) );
    error_history->items[0] = record;
    if (error_history->count > 256) error_history->count = 256;
}

/* shows an error whose statement the script goes on after */
void show_error( struct value *record )
{
    WCHAR *action = error_action();

    last_failed = TRUE;
    if (same( action, L"Ignore" )) return;
    remember_error( record );
    if (ctx.error_list) array_add( ctx.error_list, record );
    if (same( action, L"SilentlyContinue" )) return;
    if (ctx.streams[2]) { ctx.streams[2]->write( ctx.streams[2], record ); return; }
    host_flush_tables();
    host_write_error( error_text( record ) );
}

void DECLSPEC_NORETURN raise_error( struct value *record, BOOL terminating )
{
    remember_error( record );
    unwinding.error = record;
    unwinding.terminating = terminating;
    raise_flow( FLOW_ERROR );
}

/* an error that ends the statement */
void DECLSPEC_NORETURN raise_statement_error( struct value *record )
{
    raise_error( record, same( to_string( get_variable( L"ErrorActionPreference" ) ), L"Stop" ) );
}

/* an error the command goes on after, unless the error action is Stop */
void report_error( struct value *record )
{
    if (same( error_action(), L"Stop" ))
    {
        last_failed = TRUE;
        raise_error( record, TRUE );
    }
    show_error( record );
}

void DECLSPEC_NORETURN throw_error( const WCHAR *exception, const WCHAR *category, const WCHAR *id,
                                           struct value *target, const WCHAR *fmt, ... )
{
    va_list args;
    WCHAR *message;
    va_start( args, fmt );
    message = vformat( fmt, args );
    va_end( args );
    raise_statement_error( new_error( new_exception( exception, message, NULL ), category, id, target ) );
}

void write_error( const WCHAR *exception, const WCHAR *category, const WCHAR *id, struct value *target,
                         const WCHAR *fmt, ... )
{
    va_list args;
    WCHAR *message;
    va_start( args, fmt );
    message = vformat( fmt, args );
    va_end( args );
    report_error( new_error( new_exception( exception, message, NULL ), category, id, target ) );
}

const WCHAR runtime_exception[] = L"System.Management.Automation.RuntimeException";
const WCHAR binding_exception[] = L"System.Management.Automation.ParameterBindingException";

/* the method being called, for its errors */
const WCHAR *method_name;
unsigned int method_argc;

/* an exception a .NET method throws */
void DECLSPEC_NORETURN throw_method( const WCHAR *exception, const WCHAR *fmt, ... )
{
    va_list args;
    WCHAR *message;
    va_start( args, fmt );
    message = vformat( fmt, args );
    va_end( args );
    raise_statement_error( new_error( new_exception( L"System.Management.Automation.MethodInvocationException",
        format( L"Exception calling \"%s\" with \"%u\" argument(s): \"%s\"", method_name, method_argc, message ),
        new_exception( exception, message, NULL ) ), L"NotSpecified", short_type( exception ), null ) );
}

/* an exception of a property's getter or setter (set), as PowerShell wraps it */
void DECLSPEC_NORETURN throw_property( BOOL set, const WCHAR *property, const WCHAR *exception, const WCHAR *fmt, ... )
{
    va_list args;
    WCHAR *message;
    va_start( args, fmt );
    message = vformat( fmt, args );
    va_end( args );
    raise_statement_error( new_error( new_exception(
        set ? L"System.Management.Automation.SetValueInvocationException" :
              L"System.Management.Automation.GetValueInvocationException",
        format( set ? L"Exception setting \"%s\": \"%s\"" : L"Exception getting \"%s\": \"%s\"", property, message ),
        new_exception( exception, message, NULL ) ), L"NotSpecified",
        set ? L"ExceptionWhenSetting" : L"ExceptionWhenGetting", null ) );
}

WCHAR *system_message( DWORD code )
{
    WCHAR buffer[1024];
    DWORD len = FormatMessageW( FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, buffer,
                                ARRAY_SIZE(buffer), NULL );
    while (len && iswspace( buffer[len - 1] )) len--;
    return len ? xstrndup( buffer, len ) : format( L"Unknown error (0x%lx)", code );
}

/* what .NET throws for a failed file operation */
const WCHAR *file_exception( DWORD code, const WCHAR *path, WCHAR **message )
{
    switch (code)
    {
    case ERROR_FILE_NOT_FOUND:
        *message = format( L"Could not find file '%s'.", path );
        return L"System.IO.FileNotFoundException";
    case ERROR_PATH_NOT_FOUND:
        *message = format( L"Could not find a part of the path '%s'.", path );
        return L"System.IO.DirectoryNotFoundException";
    case ERROR_ACCESS_DENIED:
        *message = format( L"Access to the path '%s' is denied.", path );
        return L"System.UnauthorizedAccessException";
    case ERROR_SHARING_VIOLATION:
        *message = format( L"The process cannot access the file '%s' because it is being used by another process.", path );
        return L"System.IO.IOException";
    case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS:
        *message = format( L"Cannot create '%s' because a file or directory with the same name already exists.", path );
        return L"System.IO.IOException";
    case ERROR_DIR_NOT_EMPTY:
        *message = format( L"The directory is not empty.\r\n" );
        return L"System.IO.IOException";
    default:
        *message = system_message( code );
        return L"System.IO.IOException";
    }
}

void DECLSPEC_NORETURN throw_file_error( DWORD code, const WCHAR *path )
{
    WCHAR *message;
    const WCHAR *exception = file_exception( code, path, &message );
    throw_method( exception, L"%s", message );
}

void DECLSPEC_NORETURN throw_convert( struct value *v, const WCHAR *type, const WCHAR *reason )
{
    WCHAR *message;
    if (reason)
        message = format( L"Cannot convert value \"%s\" to type \"%s\". Error: \"%s\"", to_string( v ), type, reason );
    else
        message = format( L"Cannot convert the \"%s\" value of type \"%s\" to type \"%s\".", to_string( v ),
                          type_name( v ), type );
    raise_statement_error( new_error( new_exception( runtime_exception, message, reason ?
        new_exception( L"System.Management.Automation.PSInvalidCastException", message, NULL ) : NULL ),
        L"InvalidArgument", reason ? L"InvalidCastFromStringToInteger" : L"ConvertToFinalInvalidCastException", null ) );
}
