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

WINE_DEFAULT_DEBUG_CHANNEL(powershell);

/* Background jobs as Windows PowerShell 5.1 runs them: Start-Job starts another powershell.exe with "-s", which reads
 * the job (script, arguments, input, $using: values) as CLIXML from its standard input, runs it in the Documents
 * folder and writes what it produces as CLIXML records to its standard output. A thread of this process reads them
 * into a buffer; they become the job's results when the job is looked at. */

#define RECORD_MARK 0x1e

/* what the reading thread fills; it holds no memory of the collector */
struct job_pipe
{
    HANDLE pipe, thread, process;
    CRITICAL_SECTION cs;
    char *data;
    size_t len, size;
    BOOL done;
};

struct job
{
    int id;
    struct value *object, *child;       /* the job and its child job */
    struct job_pipe *pipe;
    struct value *pending;              /* bytes of a record not complete yet */
    int state;                          /* JobState */
    BOOL stopped;
    struct value *results[7];           /* by stream: 1 output, 2 errors, 3 warnings, 4 verbose, 5 debug, 6 information */
    struct value *begin, *end, *reason, *instance;
    WCHAR *name, *command, *type, *location;
    struct value *action;               /* an event's action */
};

enum { JOB_NOT_STARTED, JOB_RUNNING, JOB_COMPLETED, JOB_FAILED, JOB_STOPPED };

static struct value *jobs;              /* the jobs of the session, an array of job objects */
static int last_job_id;
struct value *using_values;             /* in a job's process: the $using: values */

static const WCHAR job_type[] = L"System.Management.Automation.PSRemotingJob";

static DWORD WINAPI job_reader( void *arg )
{
    struct job_pipe *p = arg;
    char buffer[4096];
    DWORD read;

    while (ReadFile( p->pipe, buffer, sizeof(buffer), &read, NULL ) && read)
    {
        EnterCriticalSection( &p->cs );
        if (p->len + read > p->size)
        {
            size_t size = max( p->size * 2, p->len + read + 4096 );
            char *bigger = realloc( p->data, size );
            if (bigger) { p->data = bigger; p->size = size; }
        }
        if (p->len + read <= p->size)
        {
            memcpy( p->data + p->len, buffer, read );
            p->len += read;
        }
        LeaveCriticalSection( &p->cs );
    }
    EnterCriticalSection( &p->cs );
    p->done = TRUE;
    LeaveCriticalSection( &p->cs );
    return 0;
}

static BOOL is_finished( int state ) { return state == JOB_COMPLETED || state == JOB_FAILED || state == JOB_STOPPED; }

static void add_result( struct job *job, int stream, struct value *v )
{
    if (!job->results[stream]) job->results[stream] = new_list( NULL );
    array_add( job->results[stream], v );
}

static void finish_job( struct job *job, int state )
{
    if (is_finished( job->state )) return;
    job->state = state;
    job->end = new_date( utc_to_local( utc_now() ), D_LOCAL );
}

static void handle_record( struct job *job, const char *line, size_t len )
{
    WCHAR *text = bytes_to_text( line + 2, len - 2, CP_UTF8 );
    WCHAR kind = line[1];

    if (kind == 'X')
    {
        int state = same( to_string( clixml_read( text, FALSE ) ), L"Failed" ) ? JOB_FAILED : JOB_COMPLETED;
        finish_job( job, job->stopped ? JOB_STOPPED : state );
        return;
    }
    switch (kind)
    {
    case 'O': add_result( job, 1, clixml_read( text, FALSE ) ); break;
    case 'E':
    {
        struct value *v = clixml_read( text, FALSE );
        if (v->type == V_OBJECT && same( v->class_name, L"System.Management.Automation.ErrorRecord" ))
        {
            add_result( job, 2, v );
            job->reason = object_get( v, L"Exception" );
        }
        break;
    }
    case 'W': add_result( job, 3, clixml_read( text, FALSE ) ); break;
    case 'V': add_result( job, 4, clixml_read( text, FALSE ) ); break;
    case 'D': add_result( job, 5, clixml_read( text, FALSE ) ); break;
    case 'I': add_result( job, 6, clixml_read( text, FALSE ) ); break;
    }
}

/* takes what the job's process wrote since the last time */
static void update_job( struct job *job )
{
    struct job_pipe *p = job->pipe;
    char *data = NULL;
    size_t len, start, i;
    BOOL done;
    BYTE *bytes;

    if (!p) return;
    EnterCriticalSection( &p->cs );
    len = p->len;
    if (len)
    {
        data = xalloc_data( len );
        memcpy( data, p->data, len );
        p->len = 0;
    }
    done = p->done;
    LeaveCriticalSection( &p->cs );
    if (len)
    {
        struct value *all = new_bytes( NULL, 0 );
        size_t before = job->pending ? job->pending->count : 0;
        all->bytes = xalloc_data( before + len + 1 );
        if (before) memcpy( all->bytes, job->pending->bytes, before );
        memcpy( all->bytes + before, data, len );
        all->count = before + len;
        job->pending = all;
    }
    if (job->pending)
    {
        bytes = job->pending->bytes;
        for (start = i = 0; i < job->pending->count; i++)
        {
            if (bytes[i] != '\n') continue;
            if (i - start > 2 && bytes[start] == RECORD_MARK) handle_record( job, (char *)bytes + start, i - start );
            start = i + 1;
        }
        if (start)
        {
            memmove( bytes, bytes + start, job->pending->count - start );
            job->pending->count -= start;
        }
    }
    if (done)
    {
        WaitForSingleObject( p->thread, INFINITE );
        CloseHandle( p->thread );
        CloseHandle( p->pipe );
        CloseHandle( p->process );
        job->pipe = NULL;
        finish_job( job, job->stopped ? JOB_STOPPED : JOB_FAILED );
    }
}

static struct job *job_of( struct value *v )
{
    return v->type == V_OBJECT && v->obj->data && (same( v->class_name, job_type ) ||
           same( v->class_name, L"System.Management.Automation.PSRemotingChildJob" ) ||
           same( v->class_name, L"System.Management.Automation.PSEventJob" )) ? v->obj->data : NULL;
}

static BOOL has_more_data( struct job *job )
{
    unsigned int i;
    if (!is_finished( job->state ) && !job->action) return TRUE;
    for (i = 1; i < 7; i++) if (job->results[i] && job->results[i]->count) return TRUE;
    return FALSE;
}

static struct value *empty_collection( struct value *v )
{
    struct value *list = new_list( L"System.Management.Automation.PSDataCollection`1" );
    if (v) output_add( list, v );
    return list;
}

static struct value *job_get( struct value *obj, const WCHAR *name )
{
    struct job *job = obj->obj->data;
    BOOL child = same( obj->class_name, L"System.Management.Automation.PSRemotingChildJob" );
    static const WCHAR *const streams[] = { NULL, L"Output", L"Error", L"Warning", L"Verbose", L"Debug", L"Information" };
    unsigned int i;

    update_job( job );
    if (same( name, L"State" ))
        return new_enum( find_enumeration( L"System.Management.Automation.JobState" ), job->state );
    if (same( name, L"HasMoreData" )) return new_bool( has_more_data( job ) );
    if (same( name, L"StatusMessage" )) return new_string( L"" );
    if (same( name, L"Location" )) return new_string( job->location );
    if (same( name, L"Command" )) return new_string( job->command );
    if (same( name, L"JobStateInfo" ))
    {
        struct value *info = new_object( L"System.Management.Automation.JobStateInfo" );
        object_set( info, L"State", new_enum( find_enumeration( L"System.Management.Automation.JobState" ), job->state ) );
        object_set( info, L"Reason", job->reason ? job->reason : null );
        info->obj->text = to_string( object_get( info, L"State" ) );
        return info;
    }
    if (same( name, L"Finished" )) return new_string( L"System.Threading.ManualResetEvent" );
    if (same( name, L"InstanceId" )) return job->instance;
    if (same( name, L"Id" )) return new_int( job->id + child );
    if (same( name, L"Name" )) return new_string( child ? format( L"Job%d", job->id + 1 ) : job->name );
    if (same( name, L"ChildJobs" ))
    {
        struct value *list = new_list( L"System.Collections.Generic.List`1" );
        if (!child && job->child) array_add( list, job->child );
        return list;
    }
    if (same( name, L"PSBeginTime" )) return job->begin ? job->begin : null;
    if (same( name, L"PSEndTime" )) return job->end ? job->end : null;
    if (same( name, L"PSJobTypeName" )) return new_string( child ? L"" : job->type );
    if (same( name, L"Progress" )) return empty_collection( NULL );
    for (i = 1; i < 7; i++)
        if (same( name, streams[i] )) return empty_collection( child || !job->child ? job->results[i] : NULL );
    return NULL;
}

static const struct class job_class =
{
    L"State|HasMoreData|StatusMessage|Location|Command|JobStateInfo|Finished|InstanceId|Id|Name|ChildJobs|PSBeginTime|"
    L"PSEndTime|PSJobTypeName|Output|Error|Progress|Verbose|Debug|Warning|Information", job_get
};

static struct job *new_job( const WCHAR *type, const WCHAR *command, const WCHAR *name, BOOL child )
{
    struct job *job = xalloc( sizeof(*job) );
    GUID guid;

    job->id = ++last_job_id;
    if (child) last_job_id++;
    job->name = name ? xstrdup( name ) : format( L"Job%d", job->id );
    job->command = xstrdup( command );
    job->type = xstrdup( type );
    job->location = xstrdup( child ? L"localhost" : L"" );
    CoCreateGuid( &guid );
    job->instance = new_guid( &guid );
    job->object = new_object( child ? job_type : L"System.Management.Automation.PSEventJob" );
    job->object->obj->class = &job_class;
    job->object->obj->data = job;
    if (child)
    {
        job->child = new_object( L"System.Management.Automation.PSRemotingChildJob" );
        job->child->obj->class = &job_class;
        job->child->obj->data = job;
    }
    if (!jobs) jobs = new_array();
    array_add( jobs, job->object );
    return job;
}

/* the $using: variables of a script block and their values here */
static void collect_using( struct node *n, struct value *values )
{
    unsigned int i;
    if (!n) return;
    if (n->type == N_VARIABLE && starts_with( n->name, L"using:" ) && !hash_get( values, n->name + 6 ))
        hash_set( values, new_string( n->name + 6 ), get_variable( n->name + 6 ) );
    for (i = 0; i < n->count; i++) collect_using( n->kids[i], values );
}

struct value *using_value( const WCHAR *name )
{
    struct value *v = using_values ? hash_get( using_values, name ) : NULL;
    if (v) return v;
    throw_error( runtime_exception, L"InvalidOperation", L"UsingWithoutInvokeCommand", null,
                 L"A Using variable cannot be retrieved. A Using variable can be used only with Invoke-Command, "
                 L"Start-Job, or InlineScript in the script workflow. When it is used with Invoke-Command, the Using "
                 L"variable is valid only if the script block is invoked on a remote computer." );
}

/* starts the process of a job */
static BOOL start_server( struct job *job, const WCHAR *package, BOOL x86 )
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    STARTUPINFOW si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi;
    HANDLE in_read, in_write, out_read, out_write, nul;
    WCHAR exe[MAX_PATH], *dir;
    struct value *bytes;
    struct job_pipe *p;
    DWORD written;
    BOOL ok;

    GetModuleFileNameW( NULL, exe, MAX_PATH );
    if (x86 && sizeof(void *) == 8)
    {
        GetSystemWow64DirectoryW( exe, MAX_PATH );
        wcscat( exe, L"\\WindowsPowerShell\\v1.0\\powershell.exe" );
    }
    dir = special_folder( CSIDL_PERSONAL );
    if (!is_directory( dir )) dir = special_folder( CSIDL_PROFILE );
    if (!CreatePipe( &in_read, &in_write, &sa, 0 )) return FALSE;
    if (!CreatePipe( &out_read, &out_write, &sa, 0 ))
    {
        CloseHandle( in_read );
        CloseHandle( in_write );
        return FALSE;
    }
    SetHandleInformation( in_write, HANDLE_FLAG_INHERIT, 0 );
    SetHandleInformation( out_read, HANDLE_FLAG_INHERIT, 0 );
    nul = CreateFileW( L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL );
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_read;
    si.hStdOutput = out_write;
    si.hStdError = nul;
    ok = CreateProcessW( exe, format( L"\"%s\" -Version 5.1 -s -NoLogo -NoProfile", exe ), NULL, NULL, TRUE,
                         CREATE_NO_WINDOW, NULL, dir, &si, &pi );
    CloseHandle( in_read );
    CloseHandle( out_write );
    CloseHandle( nul );
    if (!ok)
    {
        CloseHandle( in_write );
        CloseHandle( out_read );
        return FALSE;
    }
    CloseHandle( pi.hThread );
    bytes = encode_text( package, wcslen( package ), CP_UTF8 );
    WriteFile( in_write, bytes->bytes, bytes->count, &written, NULL );
    CloseHandle( in_write );
    p = calloc( 1, sizeof(*p) );
    p->pipe = out_read;
    p->process = pi.hProcess;
    InitializeCriticalSection( &p->cs );
    p->thread = CreateThread( NULL, 0, job_reader, p, 0, NULL );
    job->pipe = p;
    return TRUE;
}

void cmd_start_job( struct call *c )
{
    struct value *block = arg( c, L"ScriptBlock" ), *args = arg( c, L"ArgumentList" ), *init = arg( c,
        L"InitializationScript" ), *input = arg( c, L"InputObject" ), *package = new_hash( FALSE ), *values;
    WCHAR *file = string_arg( c, L"FilePath" ), *text, *command;
    struct job *job;

    if (!file) file = string_arg( c, L"LiteralPath" );
    if (file)
    {
        WCHAR *path = full_path( file );
        if (!(text = read_script( path )))
            throw_error( L"System.Management.Automation.ItemNotFoundException", L"ObjectNotFound", L"PathNotFound",
                         new_string( file ), L"Cannot find path '%s' because it does not exist.", path );
        command = text;
        block = new_block( parse_script( text, path, FALSE ) );
    }
    else
    {
        if (!block)
            throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                         L"Cannot process command because of one or more missing mandatory parameters: ScriptBlock." );
        if (block->type != V_BLOCK) block = convert_to( block, L"System.Management.Automation.ScriptBlock" );
        command = text = block_text( block );
    }
    values = new_hash( FALSE );
    collect_using( block->block, values );
    if (c->has_input) input = c->input;
    hash_set( package, new_string( L"Script" ), new_string( text ) );
    hash_set( package, new_string( L"Args" ), args ? args : null );
    hash_set( package, new_string( L"Input" ), input ? input : null );
    hash_set( package, new_string( L"HasInput" ), new_bool( input != NULL ) );
    hash_set( package, new_string( L"Using" ), values );
    hash_set( package, new_string( L"Init" ), init ? new_string( block_text( convert_to( init,
              L"System.Management.Automation.ScriptBlock" ) ) ) : null );
    job = new_job( L"BackgroundJob", command, string_arg( c, L"Name" ), TRUE );
    job->begin = new_date( utc_to_local( utc_now() ), D_LOCAL );
    job->state = JOB_RUNNING;
    if (!start_server( job, clixml_write( package, 3, FALSE ), flag_arg( c, L"RunAs32" ) ))
    {
        job->reason = new_exception( L"System.Management.Automation.Remoting.PSRemotingTransportException",
                                     system_message( GetLastError() ), NULL );
        finish_job( job, JOB_FAILED );
    }
    emit( c, job->object );
}

/* the jobs a cmdlet names with -Job (or the pipeline), -Id, -Name, -InstanceId, -State or -Command; all with none */
static struct value *selected_jobs( struct call *c, BOOL all_by_default )
{
    struct value *given = arg( c, L"Job" ), *ids = arg( c, L"Id" ), *names = arg( c, L"Name" ),
        *instances = arg( c, L"InstanceId" ), *state = arg( c, L"State" ), *command = arg( c, L"Command" ),
        *out = new_array(), *by_id = NULL, *by_name = NULL;
    unsigned int i, j;

    if (!given && c->input->count) given = c->input;
    if (given)
    {
        for (i = 0; i < list_count( given ); i++)  /* jobs, or by position their ids or names */
        {
            struct value *v = list_item( given, i );
            if (job_of( v )) array_add( out, v );
            else if (v->type == V_INT) { if (!by_id) by_id = new_array(); array_add( by_id, v ); }
            else if (v->type == V_STRING) { if (!by_name) by_name = new_array(); array_add( by_name, v ); }
            else throw_convert( v, L"System.Management.Automation.Job", NULL );
        }
        if (!by_id && !by_name) return out;
        ids = by_id;
        names = by_name;
    }
    for (i = 0; i < list_count( ids ); i++)
    {
        LONGLONG id = to_int( list_item( ids, i ) );
        BOOL found = FALSE;
        for (j = 0; jobs && j < jobs->count; j++)
        {
            struct job *job = item( jobs, j )->obj->data;
            if (job->id == id) { array_add( out, item( jobs, j ) ); found = TRUE; }
            else if (job->child && job->id + 1 == id) { array_add( out, job->child ); found = TRUE; }
        }
        if (!found)
            write_error( L"System.ArgumentException", L"ObjectNotFound", L"JobWithSpecifiedSessionIdNotFound",
                         new_int( id ), L"The command cannot find a job with the job ID %I64d. Verify the value of the "
                         L"Id parameter and then try the command again.", id );
    }
    for (i = 0; i < list_count( names ); i++)
    {
        WCHAR *name = to_string( list_item( names, i ) );
        BOOL found = FALSE;
        for (j = 0; jobs && j < jobs->count; j++)
            if (wildcard_match( name, ((struct job *)item( jobs, j )->obj->data)->name, FALSE ))
            {
                array_add( out, item( jobs, j ) );
                found = TRUE;
            }
        if (!found && !has_wildcards( name ))
            write_error( L"System.ArgumentException", L"ObjectNotFound", L"JobWithSpecifiedNameNotFound",
                         new_string( name ), L"The command cannot find the job because the job name %s was not found. "
                         L"Verify the value of the Name parameter, and then try the command again.", name );
    }
    for (i = 0; i < list_count( instances ); i++)
        for (j = 0; jobs && j < jobs->count; j++)
            if (same( to_string( ((struct job *)item( jobs, j )->obj->data)->instance ),
                      to_string( list_item( instances, i ) ) ))
                array_add( out, item( jobs, j ) );
    if (ids || names || instances || !all_by_default) return out;
    for (j = 0; jobs && j < jobs->count; j++)
    {
        struct job *job = item( jobs, j )->obj->data;
        update_job( job );
        if (state && !same( to_string( state ), enum_to_string( find_enumeration(
                L"System.Management.Automation.JobState" ), job->state ) ))
            continue;
        if (command && !wildcard_match( to_string( command ), job->command, FALSE )) continue;
        array_add( out, item( jobs, j ) );
    }
    return out;
}

void cmd_get_job( struct call *c )
{
    struct value *list = selected_jobs( c, TRUE ), *more = arg( c, L"HasMoreData" );
    unsigned int i;
    for (i = 0; i < list->count; i++)
    {
        struct job *job = job_of( item( list, i ) );
        update_job( job );
        if (more && to_bool( more ) != has_more_data( job )) continue;
        emit( c, item( list, i ) );
        if (flag_arg( c, L"IncludeChildJob" ) && job->child && item( list, i ) != job->child) emit( c, job->child );
    }
}

void process_events(void);

void cmd_wait_job( struct call *c )
{
    struct value *list = selected_jobs( c, FALSE ), *timeout = arg( c, L"Timeout" );
    LONGLONG limit = timeout ? to_int( timeout ) : -1;
    DWORD start = GetTickCount();
    BOOL any = flag_arg( c, L"Any" );
    unsigned int i;

    host_flush_tables();
    for (;;)
    {
        unsigned int done = 0;
        for (i = 0; i < list->count; i++)
        {
            struct job *job = job_of( item( list, i ) );
            update_job( job );
            if (is_finished( job->state ) || (job->action && job->state != JOB_NOT_STARTED)) done++;
        }
        if (done == list->count || (any && done))
        {
            for (i = 0; i < list->count; i++)
            {
                struct job *job = job_of( item( list, i ) );
                if (!any || is_finished( job->state )) emit( c, item( list, i ) );
                if (any && is_finished( job->state )) break;
            }
            return;
        }
        if (limit >= 0 && GetTickCount() - start >= limit * 1000) return;
        process_events();
        Sleep( 20 );
    }
}

/* writes a job's results where Receive-Job writes them: output, errors, verbose, debug, warnings, information */
static void receive_results( struct call *c, struct job *job, BOOL keep )
{
    static const struct { int stream; const WCHAR *prefix, *preference; } streams[] =
    {
        { 4, L"VERBOSE: ", L"VerbosePreference" }, { 5, L"DEBUG: ", L"DebugPreference" },
        { 3, L"WARNING: ", L"WarningPreference" }, { 6, L"", L"InformationPreference" },
    };
    struct value *list;
    unsigned int i, j;

    if ((list = job->results[1]))
    {
        if (!keep) job->results[1] = NULL;
        for (i = 0; i < list->count; i++)
        {
            struct value *v = item( list, i );
            if (v->type == V_OBJECT && !job->action)
            {
                object_set( v, L"PSComputerName", new_string( L"localhost" ) );
                object_set( v, L"RunspaceId", job->instance );
                object_set( v, L"PSShowComputerName", new_bool( FALSE ) );
                find_property( v, L"PSShowComputerName" )->hidden = TRUE;
            }
            emit( c, v );
        }
    }
    if ((list = job->results[2]))
    {
        if (!keep) job->results[2] = NULL;
        for (i = 0; i < list->count; i++) report_error( item( list, i ) );
    }
    for (j = 0; j < ARRAY_SIZE(streams); j++)
    {
        WCHAR *preference = to_string( get_variable( streams[j].preference ) );
        if (!(list = job->results[streams[j].stream])) continue;
        if (!keep) job->results[streams[j].stream] = NULL;
        for (i = 0; i < list->count; i++)
        {
            WCHAR *text = to_string( item( list, i ) );
            if (streams[j].stream != 6 && one_of( preference, L"SilentlyContinue|Ignore" )) continue;
            if (ctx.streams[streams[j].stream])
                ctx.streams[streams[j].stream]->write( ctx.streams[streams[j].stream], new_string( text ) );
            else
            {
                host_flush_tables();
                host_write( format( L"%s%s\r\n", streams[j].prefix, text ) );
            }
        }
    }
}

static void remove_job( struct job *job )
{
    unsigned int i;
    for (i = 0; jobs && i < jobs->count; i++)
        if (item( jobs, i )->obj->data == job)
        {
            memmove( jobs->items + i, jobs->items + i + 1, (jobs->count - i - 1) * sizeof(*jobs->items) );
            jobs->count--;
            return;
        }
}

void cmd_receive_job( struct call *c )
{
    struct value *list = selected_jobs( c, FALSE );
    BOOL wait = flag_arg( c, L"Wait" ), keep = flag_arg( c, L"Keep" );
    unsigned int i;

    for (i = 0; i < list->count; i++)
    {
        struct job *job = job_of( item( list, i ) );
        for (;;)
        {
            update_job( job );
            receive_results( c, job, keep );
            if (!wait || is_finished( job->state ) || job->action) break;
            process_events();
            Sleep( 20 );
        }
        if (wait && flag_arg( c, L"AutoRemoveJob" )) remove_job( job );
    }
}

static void stop_job( struct job *job )
{
    update_job( job );
    if (is_finished( job->state )) return;
    job->stopped = TRUE;
    if (job->pipe) TerminateProcess( job->pipe->process, 1 );
    if (job->action) finish_job( job, JOB_STOPPED );
    else while (job->pipe) { update_job( job ); if (job->pipe) Sleep( 10 ); }
    finish_job( job, JOB_STOPPED );
}

void cmd_stop_job( struct call *c )
{
    struct value *list = selected_jobs( c, FALSE );
    unsigned int i;
    for (i = 0; i < list->count; i++)
    {
        stop_job( job_of( item( list, i ) ) );
        if (flag_arg( c, L"PassThru" )) emit( c, item( list, i ) );
    }
}

void unregister_job_event( struct job *job );

void cmd_remove_job( struct call *c )
{
    struct value *list = selected_jobs( c, FALSE );
    unsigned int i;

    if (!list->count && (arg( c, L"State" ) || arg( c, L"Command" ))) list = selected_jobs( c, TRUE );
    for (i = 0; i < list->count; i++)
    {
        struct job *job = job_of( item( list, i ) );
        update_job( job );
        if (!is_finished( job->state ) && !flag_arg( c, L"Force" ))
        {
            write_error( L"System.InvalidOperationException", L"InvalidOperation",
                         L"JobObjectNotFinishedCannotBeRemoved", item( list, i ), L"The command cannot remove the job "
                         L"with the job ID %d because the job is not finished. To remove the job, first stop the job, "
                         L"or use the Force parameter.", job->id );
            continue;
        }
        stop_job( job );
        if (job->action) unregister_job_event( job );
        remove_job( job );
    }
}

/* the process of a job: runs what its standard input describes and writes the records */

struct record_sink
{
    struct sink sink;
    WCHAR kind;
};

static void write_record( WCHAR kind, struct value *v )
{
    WCHAR *xml = clixml_write( v, 1, FALSE );
    struct value *bytes = encode_text( xml, wcslen( xml ), CP_UTF8 );
    HANDLE out = GetStdHandle( STD_OUTPUT_HANDLE );
    char head[4] = { '\n', RECORD_MARK, (char)kind, 0 };
    DWORD written;

    WriteFile( out, head, 3, &written, NULL );
    WriteFile( out, bytes->bytes, bytes->count, &written, NULL );
    WriteFile( out, "\n", 1, &written, NULL );
}

static void record_sink_write( struct sink *sink, struct value *v )
{
    write_record( ((struct record_sink *)sink)->kind, v );
}

struct job_run
{
    struct value *package;
    struct sink *out;
};

static void run_job_protected( void *arg )
{
    struct job_run *run = arg;
    struct value *init = hash_get( run->package, L"Init" ), *args = hash_get( run->package, L"Args" ),
        *input = hash_get( run->package, L"Input" );
    struct invocation inv = { NULL };
    struct elements e = { NULL };
    unsigned int i;

    if (init && init->type != V_NULL)
        run_item_block( new_block( parse_script( to_string( init ), NULL, FALSE ) ), NULL, &null_sink );
    for (i = 0; args && i < list_count( args ); i++) add_element( &e, NULL, list_item( args, i ), NULL );
    inv.block = parse_script( to_string( hash_get( run->package, L"Script" ) ), NULL, FALSE );
    inv.out = run->out;
    inv.piped = to_bool( hash_get( run->package, L"HasInput" ) );
    start_invocation( &inv, &e, TRUE );
    for (i = 0; input && i < list_count( input ); i++) array_add( inv.input, list_item( input, i ) );
    run_part( &inv, 1 );
    if (inv.block->kids[2] && inv.piped)
        for (i = 0; input && i < list_count( input ); i++)
        {
            set_scope_variable( inv.scope, L"_", list_item( input, i ) );
            set_scope_variable( inv.scope, L"PSItem", list_item( input, i ) );
            run_part( &inv, 2 );
        }
    else run_part( &inv, 2 );
    run_part( &inv, 3 );
}

int run_job_server(void)
{
    static struct record_sink sinks[7];
    HANDLE in = GetStdHandle( STD_INPUT_HANDLE );
    char buffer[4096], *data = NULL;
    DWORD read, size = 0;
    struct job_run run;
    enum flow flow;
    unsigned int i;

    while (ReadFile( in, buffer, sizeof(buffer), &read, NULL ) && read)
    {
        char *bigger = xalloc_data( size + read + 1 );
        if (size) memcpy( bigger, data, size );
        memcpy( bigger + size, buffer, read );
        data = bigger;
        size += read;
    }
    run.package = size ? clixml_read( bytes_to_text( data, size, CP_UTF8 ), FALSE ) : null;
    if (run.package->type != V_HASH) return 1;
    using_values = hash_get( run.package, L"Using" );
    for (i = 1; i < 7; i++)
    {
        sinks[i].sink.write = record_sink_write;
        sinks[i].kind = L" OEWVDI"[i];
    }
    memset( &ctx, 0, sizeof(ctx) );
    ctx.scope = &global_scope;
    for (i = 2; i < 7; i++) ctx.streams[i] = &sinks[i].sink;
    run.out = &sinks[1].sink;
    flow = protect( run_job_protected, &run );
    if (flow == FLOW_ERROR)
    {
        ctx.streams[2] = &sinks[2].sink;
        write_record( 'E', unwinding.error );
        write_record( 'X', new_string( L"Failed" ) );
    }
    else write_record( 'X', new_string( L"Completed" ) );
    return 0;
}

/* Events. Register-EngineEvent and New-Event raise events of the engine (PowerShell.Exiting when the shell ends);
 * Register-ObjectEvent takes the Exited event of processes and the OutputDataReceived and ErrorDataReceived events of
 * their redirected output (BeginOutputReadLine()), the Elapsed event of System.Timers.Timer objects, the
 * Created, Changed, Deleted and Renamed events of System.IO.FileSystemWatcher objects and the events of
 * System.Net.WebClient's asynchronous calls (queue_object_event()), the sources this shell has. Events go to the
 * queue (Get-Event, Wait-Event), or to the action of their subscription, which runs as an event job between statements
 * and while the shell waits. */

struct subscription
{
    int id;
    WCHAR *source_identifier, *event_name;
    struct value *source, *message_data, *object;
    struct job *job;                    /* of the action, or NULL */
    LONGLONG max_triggers, triggers;
    HANDLE process;                     /* a process whose Exited event it takes */
    BOOL watch_exit;                    /* it takes the Exited event of a process that has not been seen to run yet */
    BOOL support;
};

static struct value *subscriptions;     /* PSEventSubscriber objects */
static struct value *event_queue;       /* PSEventArgs objects */
static int last_subscription_id, last_event_id;
static BOOL in_action;

static struct value *subscriber_get( struct value *obj, const WCHAR *name )
{
    struct subscription *s = obj->obj->data;
    if (same( name, L"ComputerName" )) return null;
    if (same( name, L"RunspaceId" )) return static_member( L"System.Guid", L"Empty" );
    if (same( name, L"EventName" )) return new_string( s->event_name );
    if (same( name, L"SourceObject" )) return s->source ? s->source : null;
    if (same( name, L"SourceIdentifier" )) return new_string( s->source_identifier );
    if (same( name, L"Action" )) return s->job ? s->job->object : null;
    if (same( name, L"HandlerDelegate" )) return null;
    if (same( name, L"SupportEvent" )) return new_bool( s->support );
    if (same( name, L"ForwardEvent" )) return new_bool( FALSE );
    if (same( name, L"SubscriptionId" )) return new_int( s->id );
    return NULL;
}

static const struct class subscriber_class =
{
    L"SubscriptionId|SourceObject|EventName|SourceIdentifier|Action|HandlerDelegate|SupportEvent|ForwardEvent",
    subscriber_get
};

static struct subscription *find_subscription( const WCHAR *source_identifier )
{
    unsigned int i;
    for (i = 0; subscriptions && i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        if (same( s->source_identifier, source_identifier )) return s;
    }
    return NULL;
}

static void remove_subscription( struct subscription *s )
{
    unsigned int i;
    for (i = 0; subscriptions && i < subscriptions->count; i++)
        if (item( subscriptions, i )->obj->data == s)
        {
            memmove( subscriptions->items + i, subscriptions->items + i + 1,
                     (subscriptions->count - i - 1) * sizeof(*subscriptions->items) );
            subscriptions->count--;
            break;
        }
    if (s->process) CloseHandle( s->process );
    s->process = NULL;
    if (s->job) finish_job( s->job, JOB_STOPPED );
}

void unregister_job_event( struct job *job )
{
    unsigned int i;
    for (i = 0; subscriptions && i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        if (s->job == job) { remove_subscription( s ); return; }
    }
}

static struct value *new_event( const WCHAR *source_identifier, struct value *sender, struct value *event_args,
                                struct value *source_args, struct value *message_data )
{
    struct value *e = new_object( L"System.Management.Automation.PSEventArgs" );
    object_set( e, L"ComputerName", null );
    object_set( e, L"RunspaceId", static_member( L"System.Guid", L"Empty" ) );
    object_set( e, L"EventIdentifier", new_int( ++last_event_id ) );
    object_set( e, L"Sender", sender ? sender : null );
    object_set( e, L"SourceEventArgs", event_args ? event_args : null );
    object_set( e, L"SourceArgs", source_args ? source_args : new_array() );
    object_set( e, L"SourceIdentifier", new_string( source_identifier ) );
    object_set( e, L"TimeGenerated", new_date( utc_to_local( utc_now() ), D_LOCAL ) );
    object_set( e, L"MessageData", message_data ? message_data : null );
    return e;
}

static void run_action( struct subscription *s, struct value *e )
{
    struct value *block = s->job->action, *errors = new_list( NULL );
    struct array_sink out = { { array_sink_write }, new_array() }, err = { { array_sink_write }, errors };
    struct context saved = ctx;
    struct scope *scope;
    enum flow flow;
    unsigned int i;

    in_action = TRUE;
    ctx.scope = &global_scope;
    scope = new_scope();
    set_scope_variable( scope, L"Event", e );
    set_scope_variable( scope, L"EventSubscriber", s->object );
    set_scope_variable( scope, L"Sender", object_get( e, L"Sender" ) );
    set_scope_variable( scope, L"EventArgs", object_get( e, L"SourceEventArgs" ) );
    set_scope_variable( scope, L"SourceEventArgs", object_get( e, L"SourceEventArgs" ) );
    set_scope_variable( scope, L"SourceArgs", object_get( e, L"SourceArgs" ) );
    ctx.scope = scope;
    ctx.streams[2] = &err.sink;
    ctx.method_result = NULL;
    s->job->state = JOB_RUNNING;
    flow = exec_list( block->block->kids[3], &out.sink );
    if (flow == FLOW_ERROR) array_add( errors, unwinding.error );
    ctx = saved;
    in_action = FALSE;
    for (i = 0; i < out.array->count; i++) add_result( s->job, 1, item( out.array, i ) );
    for (i = 0; i < errors->count; i++) add_result( s->job, 2, item( errors, i ) );
}

/* an event of a subscription happens */
static void raise_event( struct subscription *s, struct value *sender, struct value *event_args )
{
    struct value *source_args = new_array(), *e;

    if (sender) array_add( source_args, sender );
    if (event_args) array_add( source_args, event_args );
    e = new_event( s->source_identifier, sender, event_args, source_args, s->message_data );
    s->triggers++;
    if (s->job) run_action( s, e );
    else
    {
        if (!event_queue) event_queue = new_array();
        array_add( event_queue, e );
    }
    if (s->max_triggers && s->triggers >= s->max_triggers) remove_subscription( s );
}

/* System.IO.FileSystemWatcher. While EnableRaisingEvents is set and a subscription takes one of its change events,
 * a ReadDirectoryChangesW() read stays pending on its directory, and process_events() raises what the read found.
 * The Filter matches an item's name (either name of a rename), "*.*" or "" every name, as in .NET. */

struct watch
{
    struct value *watcher;
    HANDLE dir;
    OVERLAPPED ov;
    WCHAR *path;                        /* what the pending read watches */
    BOOL subtree;
    DWORD filter;
    BOOL wanted;
    DWORD buffer[16384];
};

static struct watch **watches;
static unsigned int watch_count;

static const WCHAR *watcher_path( struct value *watcher )
{
    struct value *v = object_get( watcher, L"Path" );
    return v && v->type != V_NULL ? to_string( v ) : L"";
}

static BOOL watcher_matches( struct value *watcher, const WCHAR *name )
{
    struct value *v = object_get( watcher, L"Filter" );
    const WCHAR *filter = v && v->type != V_NULL ? to_string( v ) : L"", *base = wcsrchr( name, '\\' );

    if (!filter[0] || !wcscmp( filter, L"*.*" ) || !wcscmp( filter, L"*" )) return TRUE;
    return wildcard_match( filter, base ? base + 1 : name, FALSE );
}

static void stop_watch( struct watch *w )
{
    DWORD size;

    if (!w->dir) return;
    CancelIoEx( w->dir, &w->ov );
    GetOverlappedResult( w->dir, &w->ov, &size, TRUE );
    CloseHandle( w->dir );
    w->dir = NULL;
}

static HANDLE open_watched_dir( const WCHAR *path, BOOL overlapped )
{
    return CreateFileW( path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (overlapped ? FILE_FLAG_OVERLAPPED : 0), NULL );
}

static WCHAR *full_name( const WCHAR *dir, const WCHAR *name, size_t len )
{
    size_t dir_len = wcslen( dir );
    WCHAR *ret = xalloc( (dir_len + len + 2) * sizeof(WCHAR) );

    memcpy( ret, dir, dir_len * sizeof(WCHAR) );
    if (dir_len && dir[dir_len - 1] != '\\') ret[dir_len++] = '\\';
    memcpy( ret + dir_len, name, len * sizeof(WCHAR) );
    ret[dir_len + len] = 0;
    return ret;
}

/* the change records of a completed read, one call for each change (a rename's two records make one) */
static void parse_changes( const DWORD *buffer, DWORD size,
                           void (*report)( void *ctx, LONGLONG type, const WCHAR *name, const WCHAR *old_name ),
                           void *ctx )
{
    const FILE_NOTIFY_INFORMATION *fni = (const FILE_NOTIFY_INFORMATION *)buffer;
    WCHAR *name, *old_name = NULL;
    LONGLONG type;

    if (!size) return;
    for (;;)
    {
        name = xalloc( fni->FileNameLength + sizeof(WCHAR) );
        memcpy( name, fni->FileName, fni->FileNameLength );
        name[fni->FileNameLength / sizeof(WCHAR)] = 0;
        switch (fni->Action)
        {
        case FILE_ACTION_ADDED: type = 1; break;
        case FILE_ACTION_REMOVED: type = 2; break;
        case FILE_ACTION_MODIFIED: type = 4; break;
        case FILE_ACTION_RENAMED_OLD_NAME: type = 0; old_name = name; break;
        case FILE_ACTION_RENAMED_NEW_NAME: type = 8; break;
        default: type = 0; break;
        }
        if (type) report( ctx, type, name, type == 8 ? old_name : NULL );
        if (type) old_name = NULL;
        if (!fni->NextEntryOffset) break;
        fni = (const FILE_NOTIFY_INFORMATION *)((const char *)fni + fni->NextEntryOffset);
    }
}

static void raise_change( void *ctx, LONGLONG type, const WCHAR *name, const WCHAR *old_name )
{
    static const WCHAR *events[] = { NULL, L"Created", L"Deleted", NULL, L"Changed", NULL, NULL, NULL, L"Renamed" };
    struct value *watcher = ctx, *args;
    const WCHAR *path = watcher_path( watcher );
    unsigned int i, count;

    if (!watcher_matches( watcher, name ) && !(old_name && watcher_matches( watcher, old_name ))) return;
    args = new_object( old_name ? L"System.IO.RenamedEventArgs" : L"System.IO.FileSystemEventArgs" );
    object_set( args, L"ChangeType", new_enum( find_enumeration( L"System.IO.WatcherChangeTypes" ), type ) );
    object_set( args, L"FullPath", new_string( full_name( path, name, wcslen( name ) ) ) );
    object_set( args, L"Name", new_string( name ) );
    if (old_name)
    {
        object_set( args, L"OldFullPath", new_string( full_name( path, old_name, wcslen( old_name ) ) ) );
        object_set( args, L"OldName", new_string( old_name ) );
    }
    for (i = 0; subscriptions && i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        if (s->source != watcher || !same( s->event_name, events[type] )) continue;
        count = subscriptions->count;
        raise_event( s, watcher, args );
        if (subscriptions->count < count) i--;
    }
}

static void poll_watchers(void)
{
    unsigned int i, j;
    DWORD size;

    for (i = 0; i < watch_count; i++) watches[i]->wanted = FALSE;
    for (i = 0; subscriptions && i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        struct watch *w = NULL;

        if (!s->source || !same( s->source->class_name, L"System.IO.FileSystemWatcher" ) ||
            !one_of( s->event_name, L"Created|Changed|Deleted|Renamed" ))
            continue;
        for (j = 0; j < watch_count; j++) if (watches[j]->watcher == s->source) w = watches[j];
        if (!w)
        {
            w = xalloc( sizeof(*w) );
            memset( w, 0, sizeof(*w) );
            w->watcher = s->source;
            w->ov.hEvent = CreateEventW( NULL, TRUE, FALSE, NULL );
            watches = realloc( watches, (watch_count + 1) * sizeof(*watches) );
            watches[watch_count++] = w;
        }
        w->wanted = TRUE;
    }

    for (i = 0; i < watch_count; i++)
    {
        struct watch *w = watches[i];
        const WCHAR *path = watcher_path( w->watcher );
        BOOL subtree = to_bool( object_get( w->watcher, L"IncludeSubdirectories" ) );
        DWORD filter = to_int( object_get( w->watcher, L"NotifyFilter" ) );

        if (!w->wanted || !to_bool( object_get( w->watcher, L"EnableRaisingEvents" ) ) ||
            (w->dir && (wcscmp( w->path, path ) || w->subtree != subtree || w->filter != filter)))
            stop_watch( w );
        if (!w->wanted)
        {
            CloseHandle( w->ov.hEvent );
            watches[i--] = watches[--watch_count];
            continue;
        }
        if (!to_bool( object_get( w->watcher, L"EnableRaisingEvents" ) )) continue;
        if (w->dir)
        {
            if (!HasOverlappedIoCompleted( &w->ov )) continue;
            if (GetOverlappedResult( w->dir, &w->ov, &size, FALSE ))
                parse_changes( w->buffer, size, raise_change, w->watcher );
        }
        else
        {
            if ((w->dir = open_watched_dir( path, TRUE )) == INVALID_HANDLE_VALUE)
            {
                w->dir = NULL;
                continue;
            }
            w->path = xstrdup( path );
            w->subtree = subtree;
            w->filter = filter;
        }
        ResetEvent( w->ov.hEvent );
        if (!ReadDirectoryChangesW( w->dir, w->buffer, sizeof(w->buffer), w->subtree, w->filter, NULL, &w->ov, NULL ))
            stop_watch( w );
    }
}

/* events of objects that came about in a call, for process_events() to raise */
static struct value *queued_events;

void queue_object_event( struct value *source, const WCHAR *event, struct value *args )
{
    struct value *e = new_object( L"System.EventArgs" );

    object_set( e, L"Source", source );
    object_set( e, L"Name", new_string( event ) );
    object_set( e, L"Args", args );
    if (!queued_events) queued_events = new_array();
    array_add( queued_events, e );
}

static void raise_queued_events(void)
{
    struct value *queued = queued_events;
    unsigned int i, j, count;

    queued_events = NULL;
    for (i = 0; queued && i < queued->count; i++)
    {
        struct value *e = item( queued, i ), *source = object_get( e, L"Source" );
        const WCHAR *name = to_string( object_get( e, L"Name" ) );

        for (j = 0; subscriptions && j < subscriptions->count; j++)
        {
            struct subscription *s = item( subscriptions, j )->obj->data;
            if (s->source != source || !same( s->event_name, name )) continue;
            count = subscriptions->count;
            raise_event( s, source, object_get( e, L"Args" ) );
            if (subscriptions->count < count) j--;
        }
    }
}

/* looks at the sources of the subscriptions; actions run here */
void process_events(void)
{
    unsigned int i;

    poll_web_clients();
    poll_process_output();
    if (!subscriptions || !subscriptions->count) { queued_events = NULL; return; }  /* no one takes them */
    if (in_action) return;
    raise_queued_events();
    poll_watchers();
    for (i = 0; i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        unsigned int count = subscriptions->count;

        if (s->watch_exit && s->source->obj->data)  /* the process may start after the registration */
        {
            s->process = open_process( s->source, SYNCHRONIZE );
            s->watch_exit = FALSE;
        }
        if (s->process && !WaitForSingleObject( s->process, 0 ))
        {
            CloseHandle( s->process );
            s->process = NULL;
            raise_event( s, s->source, new_object( L"System.EventArgs" ) );
        }
        else if (s->source && same( s->source->class_name, L"System.Timers.Timer" ) && same( s->event_name, L"Elapsed" ))
        {
            struct value *timer = s->source;
            DWORD now = GetTickCount();
            if (!to_bool( object_get( timer, L"Enabled" ) )) { timer->obj->num = 0; continue; }
            if (!timer->obj->num) timer->obj->num = now + (DWORD)to_double( object_get( timer, L"Interval" ) );
            if ((LONG)(now - (DWORD)timer->obj->num) < 0) continue;
            timer->obj->num = to_bool( object_get( timer, L"AutoReset" ) ) ?
                now + (DWORD)to_double( object_get( timer, L"Interval" ) ) : 0;
            if (!to_bool( object_get( timer, L"AutoReset" ) )) object_set( timer, L"Enabled", new_bool( FALSE ) );
            {
                struct value *args = new_object( L"System.Timers.ElapsedEventArgs" );
                object_set( args, L"SignalTime", new_date( utc_to_local( utc_now() ), D_LOCAL ) );
                raise_event( s, timer, args );
            }
        }
        if (subscriptions->count < count) i--;
    }
}

static struct subscription *subscribe( struct call *c, const WCHAR *source_identifier, const WCHAR *event_name,
                                       struct value *source )
{
    struct subscription *s = xalloc( sizeof(*s) );
    struct value *action = arg( c, L"Action" ), *max = arg( c, L"MaxTriggerCount" );
    GUID guid;

    if (!source_identifier)
    {
        CoCreateGuid( &guid );
        source_identifier = to_string( new_guid( &guid ) );
    }
    if (find_subscription( source_identifier ))
        throw_error( L"System.ArgumentException", L"InvalidArgument", L"SUBSCRIBER_EXISTS", null,
                     L"Cannot subscribe to the specified event. A subscriber with the source identifier '%s' already "
                     L"exists.", source_identifier );
    s->id = ++last_subscription_id;
    s->source_identifier = xstrdup( source_identifier );
    s->event_name = event_name ? xstrdup( event_name ) : xstrdup( L"" );
    s->source = source;
    s->message_data = arg( c, L"MessageData" );
    s->max_triggers = max ? to_int( max ) : 0;
    s->support = flag_arg( c, L"SupportEvent" );
    s->object = new_object( L"System.Management.Automation.PSEventSubscriber" );
    s->object->obj->class = &subscriber_class;
    s->object->obj->data = s;
    if (action)
    {
        action = convert_to( action, L"System.Management.Automation.ScriptBlock" );
        s->job = new_job( L"", block_text( action ), s->source_identifier, FALSE );
        s->job->action = action;
        s->job->state = JOB_NOT_STARTED;
    }
    if (!subscriptions) subscriptions = new_array();
    array_add( subscriptions, s->object );
    if (s->job && !s->support) emit( c, s->job->object );
    return s;
}

void cmd_register_object_event( struct call *c )
{
    struct value *source = arg( c, L"InputObject" );
    WCHAR *event = string_arg( c, L"EventName" );
    struct subscription *s;
    BOOL known = FALSE;

    if (!source || source->type == V_NULL || !event)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: %s.",
                     event ? L"InputObject" : L"InputObject EventName" );
    if (source->type == V_OBJECT && same( source->class_name, L"System.Diagnostics.Process" ) &&
        one_of( event, L"Exited|OutputDataReceived|ErrorDataReceived" ))
        known = TRUE;
    else if (source->type == V_OBJECT && same( source->class_name, L"System.Timers.Timer" ) &&
             one_of( event, L"Elapsed|Disposed" ))
        known = TRUE;
    else if (source->type == V_OBJECT && same( source->class_name, L"System.IO.FileSystemWatcher" ) &&
             one_of( event, L"Created|Changed|Deleted|Renamed|Error|Disposed" ))
        known = TRUE;
    else if (source->type == V_OBJECT && same( source->class_name, L"System.Net.WebClient" ) &&
             one_of( event, L"DownloadProgressChanged|DownloadFileCompleted|DownloadStringCompleted|"
                            L"DownloadDataCompleted|UploadProgressChanged|UploadStringCompleted|Disposed" ))
        known = TRUE;
    else if (source->type == V_OBJECT && one_of( event, L"Disposed" )) known = TRUE;
    if (!known)
    {
        FIXME( "event %s of %s is not raised\n", debugstr_w(event), debugstr_w(type_name( source )) );
        throw_error( L"System.ArgumentException", L"InvalidArgument", L"INVALID_REGISTRATION", null,
                     L"Cannot register for the specified event. An event with the name '%s' does not exist.\r\n"
                     L"Parameter name: eventName", event );
    }
    s = subscribe( c, string_arg( c, L"SourceIdentifier" ), event, source );
    s->watch_exit = same( source->class_name, L"System.Diagnostics.Process" ) && same( event, L"Exited" );
}

void cmd_register_engine_event( struct call *c )
{
    WCHAR *id = string_arg( c, L"SourceIdentifier" );
    if (!id)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: SourceIdentifier." );
    subscribe( c, id, NULL, NULL );
}

void cmd_new_event( struct call *c )
{
    WCHAR *id = string_arg( c, L"SourceIdentifier" );
    struct subscription *s;
    struct value *e, *args = arg( c, L"EventArguments" );

    if (!id)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: SourceIdentifier." );
    if (args && args->type != V_ARRAY) { struct value *list = new_array(); array_add( list, args ); args = list; }
    e = new_event( id, arg( c, L"Sender" ), args && args->count ? item( args, 0 ) : NULL, args,
                   arg( c, L"MessageData" ) );
    if ((s = find_subscription( id )) && s->job)
    {
        s->triggers++;
        run_action( s, e );
        if (s->max_triggers && s->triggers >= s->max_triggers) remove_subscription( s );
    }
    else
    {
        if (!event_queue) event_queue = new_array();
        array_add( event_queue, e );
    }
    emit( c, e );
}

static BOOL event_matches( struct call *c, struct value *e )
{
    struct value *id = arg( c, L"SourceIdentifier" ), *number = arg( c, L"EventIdentifier" );
    if (id && !wildcard_match( to_string( id ), to_string( object_get( e, L"SourceIdentifier" ) ), FALSE )) return FALSE;
    if (number && to_int( number ) != to_int( object_get( e, L"EventIdentifier" ) )) return FALSE;
    return TRUE;
}

void cmd_get_event( struct call *c )
{
    unsigned int i, found = 0;
    for (i = 0; event_queue && i < event_queue->count; i++)
        if (event_matches( c, item( event_queue, i ) )) { emit( c, item( event_queue, i ) ); found++; }
    if (!found && arg( c, L"EventIdentifier" ))
        write_error( L"System.ArgumentException", L"InvalidArgument", L"INVALID_SOURCE_IDENTIFIER", null,
                     L"Event with identifier '%s' does not exist.", string_arg( c, L"EventIdentifier" ) );
}

void cmd_remove_event( struct call *c )
{
    unsigned int i, found = 0;
    struct value *input = c->input;

    for (i = 0; event_queue && i < event_queue->count; i++)
    {
        struct value *e = item( event_queue, i );
        BOOL match = input->count ? contains_value( input, e, FALSE, FALSE ) : event_matches( c, e );
        if (!match) continue;
        memmove( event_queue->items + i, event_queue->items + i + 1, (event_queue->count - i - 1) * sizeof(*event_queue->items) );
        event_queue->count--;
        i--;
        found++;
    }
    if (!found && !input->count)
        write_error( L"System.ArgumentException", L"InvalidArgument", L"INVALID_SOURCE_IDENTIFIER", null,
                     L"Event with source identifier '%s' does not exist.", arg( c, L"SourceIdentifier" ) ?
                     string_arg( c, L"SourceIdentifier" ) : string_arg( c, L"EventIdentifier" ) );
}

void cmd_wait_event( struct call *c )
{
    struct value *timeout = arg( c, L"Timeout" );
    LONGLONG limit = timeout ? to_int( timeout ) : -1;
    DWORD start = GetTickCount();
    unsigned int i;

    host_flush_tables();
    for (;;)
    {
        process_events();
        for (i = 0; event_queue && i < event_queue->count; i++)
            if (event_matches( c, item( event_queue, i ) )) { emit( c, item( event_queue, i ) ); return; }
        if (limit >= 0 && GetTickCount() - start >= limit * 1000) return;
        Sleep( 20 );
    }
}

void cmd_unregister_event( struct call *c )
{
    struct value *id = arg( c, L"SourceIdentifier" ), *number = arg( c, L"SubscriptionId" );
    unsigned int i, found = 0;

    if (c->input->count && !id && !number)
    {
        for (i = 0; i < c->input->count; i++)
            if (item( c->input, i )->type == V_OBJECT && item( c->input, i )->obj->class == &subscriber_class)
                remove_subscription( item( c->input, i )->obj->data );
        return;
    }
    for (i = 0; subscriptions && i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        if (id && !wildcard_match( to_string( id ), s->source_identifier, FALSE )) continue;
        if (number && to_int( number ) != s->id) continue;
        if (s->support && !flag_arg( c, L"Force" )) continue;
        remove_subscription( s );
        i--;
        found++;
    }
    if (!found)
        write_error( L"System.ArgumentException", L"InvalidArgument", L"INVALID_SOURCE_IDENTIFIER", null,
                     id ? L"Event subscription with source identifier '%s' does not exist." :
                     L"Event subscription with identifier '%s' does not exist.",
                     id ? to_string( id ) : to_string( number ) );
}

void cmd_get_event_subscriber( struct call *c )
{
    struct value *id = arg( c, L"SourceIdentifier" ), *number = arg( c, L"SubscriptionId" );
    unsigned int i, found = 0;
    for (i = 0; subscriptions && i < subscriptions->count; i++)
    {
        struct subscription *s = item( subscriptions, i )->obj->data;
        if (id && !wildcard_match( to_string( id ), s->source_identifier, FALSE )) continue;
        if (number && to_int( number ) != s->id) continue;
        if (s->support && !flag_arg( c, L"Force" )) continue;
        emit( c, s->object );
        found++;
    }
    if (!found && (id || number) && !(id && has_wildcards( to_string( id ) )))
        write_error( L"System.ArgumentException", L"InvalidArgument", L"INVALID_SOURCE_IDENTIFIER", null,
                     id ? L"Event subscription with source identifier '%s' does not exist." :
                     L"Event subscription with identifier '%s' does not exist.",
                     id ? to_string( id ) : to_string( number ) );
}

/* the PowerShell.Exiting event, when the shell ends */
void engine_exiting(void)
{
    struct subscription *s = find_subscription( L"PowerShell.Exiting" );
    if (s && s->job) run_action( s, new_event( L"PowerShell.Exiting", NULL, NULL, NULL, s->message_data ) );
}

/* a System.Timers.Timer */
struct value *new_timer( struct value **args, unsigned int argc )
{
    struct value *v = new_object( L"System.Timers.Timer" );
    object_set( v, L"AutoReset", new_bool( TRUE ) );
    object_set( v, L"Enabled", new_bool( FALSE ) );
    object_set( v, L"Interval", new_double( argc ? to_double( args[0] ) : 100 ) );
    object_set( v, L"Site", null );
    object_set( v, L"SynchronizingObject", null );
    object_set( v, L"Container", null );
    return v;
}

struct value *timer_method( struct value *obj, const WCHAR *name )
{
    if (same( name, L"Start" )) { object_set( obj, L"Enabled", new_bool( TRUE ) ); obj->obj->num = 0; return &empty_value; }
    if (one_of( name, L"Stop|Close|Dispose" )) { object_set( obj, L"Enabled", new_bool( FALSE ) ); return &empty_value; }
    return NULL;
}

static void check_watcher_path( const WCHAR *path )
{
    DWORD attr = GetFileAttributesW( path );
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
        throw_method( L"System.ArgumentException", L"The directory name %s is invalid.", path );
}

/* a System.IO.FileSystemWatcher: new FileSystemWatcher( [path [, filter]] ) */
struct value *new_watcher( struct value **args, unsigned int argc )
{
    struct value *v = new_object( L"System.IO.FileSystemWatcher" );
    const WCHAR *path = argc ? to_string( args[0] ) : L"";

    if (argc) check_watcher_path( path );
    object_set( v, L"Path", new_string( path ) );
    object_set( v, L"Filter", new_string( argc > 1 ? to_string( args[1] ) : L"*.*" ) );
    object_set( v, L"NotifyFilter", new_enum( find_enumeration( L"System.IO.NotifyFilters" ), 1 | 2 | 16 ) );
    object_set( v, L"IncludeSubdirectories", new_bool( FALSE ) );
    object_set( v, L"EnableRaisingEvents", new_bool( FALSE ) );
    object_set( v, L"InternalBufferSize", new_int( 8192 ) );
    object_set( v, L"Site", null );
    object_set( v, L"SynchronizingObject", null );
    object_set( v, L"Container", null );
    return v;
}

struct changed_result
{
    struct value *watcher;
    LONGLONG types;
    struct value *result;
};

static void take_change( void *ctx, LONGLONG type, const WCHAR *name, const WCHAR *old_name )
{
    struct changed_result *r = ctx;

    if (r->result || !(type & r->types)) return;
    if (!watcher_matches( r->watcher, name ) && !(old_name && watcher_matches( r->watcher, old_name ))) return;
    r->result = new_object( L"System.IO.WaitForChangedResult" );
    object_set( r->result, L"Name", new_string( name ) );
    object_set( r->result, L"OldName", old_name ? new_string( old_name ) : null );
    object_set( r->result, L"ChangeType", new_enum( find_enumeration( L"System.IO.WatcherChangeTypes" ), type ) );
    object_set( r->result, L"TimedOut", new_bool( FALSE ) );
}

/* WaitForChanged( changeType [, timeout] ): the first change of those types, or a result that timed out */
static struct value *wait_for_changed( struct value *obj, struct value **args, unsigned int argc )
{
    struct changed_result r = { obj };
    DWORD timeout = INFINITE, start = GetTickCount(), size, buffer[16384], ret;
    const WCHAR *path = watcher_path( obj );
    OVERLAPPED ov = { 0 };
    HANDLE dir;

    r.types = argc ? convert_to( args[0], L"System.IO.WatcherChangeTypes" )->i : 15;
    if (argc > 1 && to_int( args[1] ) >= 0) timeout = to_int( args[1] );
    check_watcher_path( path );
    if ((dir = open_watched_dir( path, TRUE )) == INVALID_HANDLE_VALUE)
        throw_method( L"System.ArgumentException", L"The directory name %s is invalid.", path );
    ov.hEvent = CreateEventW( NULL, TRUE, FALSE, NULL );
    while (!r.result)
    {
        DWORD elapsed = GetTickCount() - start;

        if (timeout != INFINITE && elapsed >= timeout) break;
        ResetEvent( ov.hEvent );
        if (!ReadDirectoryChangesW( dir, buffer, sizeof(buffer), to_bool( object_get( obj, L"IncludeSubdirectories" ) ),
                                    to_int( object_get( obj, L"NotifyFilter" ) ), NULL, &ov, NULL ))
            break;
        ret = WaitForSingleObject( ov.hEvent, timeout == INFINITE ? INFINITE : timeout - elapsed );
        if (ret != WAIT_OBJECT_0)
        {
            CancelIoEx( dir, &ov );
            GetOverlappedResult( dir, &ov, &size, TRUE );
            break;
        }
        if (GetOverlappedResult( dir, &ov, &size, FALSE )) parse_changes( buffer, size, take_change, &r );
    }
    CloseHandle( ov.hEvent );
    CloseHandle( dir );
    if (!r.result)
    {
        r.result = new_object( L"System.IO.WaitForChangedResult" );
        object_set( r.result, L"Name", null );
        object_set( r.result, L"OldName", null );
        object_set( r.result, L"ChangeType", new_enum( find_enumeration( L"System.IO.WatcherChangeTypes" ), 0 ) );
        object_set( r.result, L"TimedOut", new_bool( TRUE ) );
    }
    return r.result;
}

struct value *watcher_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    if (same( name, L"WaitForChanged" )) return wait_for_changed( obj, args, argc );
    if (one_of( name, L"Dispose|EndInit|BeginInit" ))
    {
        if (same( name, L"Dispose" )) object_set( obj, L"EnableRaisingEvents", new_bool( FALSE ) );
        return &empty_value;
    }
    return NULL;
}

/* Remoting: WS-Management has no service here, so connections fail as they do on a Windows where the WinRM service is
 * not running. */

static const WCHAR winrm_failure[] =
    L"Connecting to remote server %s failed with the following error message : The client cannot connect to the "
    L"destination specified in the request. Verify that the service on the destination is running and is accepting "
    L"requests. Consult the logs and documentation for the WS-Management service running on the destination, most "
    L"commonly IIS or WinRM. If the destination is the WinRM service, run the following command on the destination to "
    L"analyze and configure the WinRM service: \"winrm quickconfig\". For more information, see the "
    L"about_Remote_Troubleshooting Help topic.";

static const WCHAR transport_exception[] = L"System.Management.Automation.Remoting.PSRemotingTransportException";

/* the errors of Invoke-Command -ComputerName and -Session: one for each computer, shown as from that computer */
void remote_failure( struct call *c, struct value *computers )
{
    unsigned int i;
    for (i = 0; i < list_count( computers ); i++)
    {
        struct value *v = list_item( computers, i ), *record;
        WCHAR *name = to_string( v->type == V_OBJECT && get_member( v, L"ComputerName" ) ?
                                 get_member( v, L"ComputerName" ) : v );
        struct context saved = ctx;
        if (!*name || same( name, L"." )) name = xstrdup( L"localhost" );
        ctx.call = NULL;
        ctx.node = NULL;
        record = new_error( new_exception( transport_exception, format( L"[%s] %s", name, format( winrm_failure, name ) ),
                                           NULL ), L"OpenError", L"CannotConnect,PSSessionStateBroken",
                            new_string( name ) );
        ctx = saved;
        report_error( record );
    }
}

void cmd_new_pssession( struct call *c )
{
    struct value *computers = arg( c, L"ComputerName" );
    unsigned int i;

    if (!computers) computers = new_string( L"localhost" );
    for (i = 0; i < list_count( computers ); i++)
    {
        WCHAR *name = to_string( list_item( computers, i ) );
        struct value *runspace = new_object( L"System.Management.Automation.RemoteRunspace" ), *record;
        if (same( name, L"." )) name = xstrdup( L"localhost" );
        record = new_error( new_exception( transport_exception, format( L"[%s] %s", name, format( winrm_failure, name ) ),
                                           NULL ), L"OpenError", L"CannotConnect", runspace );
        object_set( record, L"FullyQualifiedErrorId", new_string( L"CannotConnect,PSSessionOpenFailed" ) );
        report_error( record );
    }
}

void cmd_enter_pssession( struct call *c )
{
    struct value *computer = arg( c, L"ComputerName" ), *record;
    WCHAR *name = computer ? to_string( computer ) : xstrdup( L"localhost" );

    record = new_error( new_exception( transport_exception, format( winrm_failure, name ), NULL ), L"InvalidArgument",
                        L"CreateRemoteRunspaceFailed", new_string( name ) );
    object_set( record, L"FullyQualifiedErrorId", new_string( L"CreateRemoteRunspaceFailed" ) );
    raise_statement_error( record );
}

void cmd_test_wsman( struct call *c )
{
    struct value *computer = arg( c, L"ComputerName" );
    WCHAR *name = computer ? to_string( computer ) : xstrdup( L"localhost" );
    throw_error( L"System.InvalidOperationException", L"InvalidOperation", L"WsManError", new_string( name ),
                 L"<f:WSManFault xmlns:f=\"http://schemas.microsoft.com/wbem/wsman/1/wsmanfault\" Code=\"2150858770\" "
                 L"Machine=\"%s\"><f:Message>The client cannot connect to the destination specified in the request. "
                 L"Verify that the service on the destination is running and is accepting requests. Consult the logs "
                 L"and documentation for the WS-Management service running on the destination, most commonly IIS or "
                 L"WinRM. If the destination is the WinRM service, run the following command on the destination to "
                 L"analyze and configure the WinRM service: \"winrm quickconfig\". </f:Message></f:WSManFault>",
                 name );
}
