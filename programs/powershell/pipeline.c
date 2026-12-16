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

/* commands: cmdlets, functions, scripts and programs run as the stages of a pipeline, an item at a time */

const WCHAR *cmdlet_display_name( const struct cmdlet *cmdlet ) { return cmdlet->name; }

/* what stands behind the comma in an error's FullyQualifiedErrorId: a cmdlet's class or a function's name (the
 * commands of script modules are functions) */
const WCHAR *cmdlet_class( const struct cmdlet *cmdlet )
{
    const WCHAR *dash = wcschr( cmdlet->name, '-' );
    if (cmdlet < cmdlets || cmdlet >= cmdlets + cmdlet_count || !dash) return cmdlet->name;
    if (one_of( cmdlet->name, L"Compress-Archive|Expand-Archive" )) return cmdlet->name;
    return format( L"Microsoft.PowerShell.Commands.%.*s%sCommand", (int)(dash - cmdlet->name), cmdlet->name, dash + 1 );
}

static const WCHAR common_params[] =
    L"ErrorAction|ea ErrorVariable|ev OutVariable|ov WarningAction|wa WarningVariable|wv InformationAction|infa "
    L"InformationVariable|iv PipelineVariable|pv OutBuffer|ob Verbose|vb! Debug|db! WhatIf|wi! Confirm|cf!";

static void parse_parameter_list( struct parameters *params, const WCHAR *spec )
{
    while (*spec)
    {
        struct parameter *p = xalloc( sizeof(*p) ), **list;
        size_t len = wcscspn( spec, L" " );
        WCHAR *text = xstrndup( spec, len ), *q;

        p->position = -1;
        if ((q = wcschr( text, '*' ))) { p->rest = TRUE; *q = 0; }
        if ((q = wcschr( text, '!' ))) { p->is_switch = TRUE; *q = 0; }
        if ((q = wcschr( text, ':' ))) { p->position = _wtoi( q + 1 ); *q = 0; }
        if ((q = wcschr( text, '|' ))) { p->aliases = q + 1; *q = 0; }
        p->name = text;
        list = xalloc( (params->count + 1) * sizeof(*list) );
        if (params->count) memcpy( list, params->list, params->count * sizeof(*list) );
        list[params->count++] = p;
        params->list = list;
        spec += len;
        while (*spec == ' ') spec++;
    }
}

static struct parameters *cmdlet_parameters( const struct cmdlet *cmdlet )
{
    static struct parameters **cache;
    unsigned int i = cmdlet - cmdlets;
    if (!cache) cache = xalloc( cmdlet_count * sizeof(*cache) );
    if (!cache[i])
    {
        cache[i] = xalloc( sizeof(**cache) );
        parse_parameter_list( cache[i], cmdlet->params );
        cache[i]->common = cache[i]->count;
        parse_parameter_list( cache[i], common_params );
    }
    return cache[i];
}

/* the value of a cmdlet's parameter, NULL if it was not given */
struct value *arg( struct call *c, const WCHAR *name )
{
    struct parameters *params = cmdlet_parameters( c->cmdlet );
    unsigned int i;
    for (i = 0; i < params->count; i++) if (!wcscmp( params->list[i]->name, name )) return c->args[i];
    ERR( "%s has no parameter %s\n", debugstr_w(c->cmdlet->name), debugstr_w(name) );
    return NULL;
}

BOOL flag_arg( struct call *c, const WCHAR *name )
{
    struct value *v = arg( c, name );
    return v && to_bool( v );
}

WCHAR *string_arg( struct call *c, const WCHAR *name )
{
    struct value *v = arg( c, name );
    return v ? to_string( v ) : NULL;
}

void emit( struct call *c, struct value *v ) { c->out->write( c->out, v ); }

struct element *add_element( struct elements *e, const WCHAR *param, struct value *value, struct node *node )
{
    if (e->count == e->size)
    {
        struct element *list = xalloc( (e->size = max( e->size * 2, 8 )) * sizeof(*list) );
        if (e->count) memcpy( list, e->list, e->count * sizeof(*list) );
        e->list = list;
    }
    e->list[e->count].param = param;
    e->list[e->count].value = value;
    e->list[e->count].text = NULL;
    e->list[e->count].node = node;
    return &e->list[e->count++];
}

static void eval_elements( struct elements *e, struct node *cmd )
{
    unsigned int i, j;

    for (i = 1; i < cmd->count; i++)
    {
        struct node *n = cmd->kids[i];
        struct value *v;

        if (n->type == N_PARAM)
        {
            struct element *el = add_element( e, n->name, n->count ? eval( n->kids[0] ) : NULL, n );
            if (n->flag) el->text = n->name;    /* behind --% */
        }
        else if (n->type == N_SPLAT)
        {
            v = get_variable( n->name );
            if (v->type == V_HASH)
                for (j = 0; j < v->hash_count; j++)
                    add_element( e, to_string( v->entries[j].key ), v->entries[j].value, n );
            else
                for (j = 0; j < list_count( v ); j++)
                {
                    struct value *one = list_item( v, j );
                    /* $args keeps parameter names */
                    if (one->type == V_STRING && one->kind) add_element( e, one->s + 1, NULL, n );
                    else add_element( e, NULL, one, n );
                }
        }
        else
        {
            struct element *el;
            v = eval( n );
            el = add_element( e, NULL, v == &empty_value ? null : v, n );
            if (n->type == N_LITERAL && n->name) el->text = n->name;
        }
    }
}

static BOOL names_parameter( const struct parameter *p, const WCHAR *name )
{
    return same( p->name, name ) || (p->aliases && one_of( name, p->aliases ));
}

static int find_parameter( struct parameters *params, const WCHAR *name )
{
    unsigned int i;
    int found = -1;
    struct text matches = { NULL };

    for (i = 0; i < params->count; i++) if (names_parameter( params->list[i], name )) return i;
    for (i = 0; i < params->count; i++)
    {
        if (!starts_with( params->list[i]->name, name )) continue;
        if (found >= 0 && i >= params->common && found < params->common) continue;  /* its own ones come first */
        if (found >= 0)
        {
            if (!matches.len) text_add( &matches, format( L" -%s", params->list[found]->name ) );
            text_add( &matches, format( L" -%s", params->list[i]->name ) );
        }
        found = i;
    }
    if (matches.len)
        throw_error( binding_exception, L"InvalidArgument", L"AmbiguousParameter", null,
                     L"Parameter cannot be processed because the parameter name '%s' is ambiguous. Possible matches "
                     L"include:%s.", name, matches.s );
    return found;
}

/* binds arguments to parameters; what is left over goes to rest, or is an error without it */
static void bind_elements( struct parameters *params, struct elements *e, struct value **args, struct value *rest )
{
    BOOL *used = xalloc( e->count * sizeof(*used) + 1 );
    unsigned int i, j;

    for (i = 0; i < e->count; i++)
    {
        struct element *el = &e->list[i];
        struct parameter *p;
        int index;

        if (!el->param) continue;
        if ((index = find_parameter( params, el->param )) < 0)
        {
            struct value *name;
            if (!rest || params->count > params->common)
            {
                ctx.node = el->node;
                throw_error( binding_exception, L"InvalidArgument", L"NamedParameterNotFound", null,
                             L"A parameter cannot be found that matches parameter name '%s'.", el->param );
            }
            name = new_string( format( L"-%s", el->param ) );
            name->kind = 1;
            el->param = NULL;
            if (el->value)  /* -name:value */
            {
                struct elements more = { NULL };
                for (j = 0; j <= i; j++)
                    add_element( &more, e->list[j].param, j == i ? name : e->list[j].value, e->list[j].node );
                add_element( &more, NULL, el->value, el->node );
                for (j = i + 1; j < e->count; j++)
                    add_element( &more, e->list[j].param, e->list[j].value, e->list[j].node );
                *e = more;
                memset( args, 0, params->count * sizeof(*args) );
                bind_elements( params, e, args, rest );
                return;
            }
            el->value = name;
            continue;
        }
        p = params->list[index];
        used[i] = TRUE;
        if (args[index])
            throw_error( binding_exception, L"InvalidArgument", L"ParameterAlreadyBound", null,
                         L"Cannot bind parameter because parameter '%s' is specified more than once.", p->name );
        if (p->is_switch) args[index] = new_bool( !el->value || to_bool( el->value ) );
        else if (el->value) args[index] = el->value;
        else if (i + 1 < e->count && !e->list[i + 1].param)
        {
            args[index] = e->list[i + 1].value;
            used[++i] = TRUE;
            if (p->rest && index < params->common)
            {
                struct value *all = new_array();
                output_add( all, args[index] );
                while (i + 1 < e->count && !e->list[i + 1].param) { output_add( all, e->list[++i].value ); used[i] = TRUE; }
                args[index] = all;
            }
        }
        else
        {
            ctx.node = el->node;
            throw_error( binding_exception, L"InvalidArgument", L"MissingArgument", null,
                         L"Missing an argument for parameter '%s'. Specify a parameter of type '%s' and try "
                         L"again.", p->name, p->type ? find_type( p->type ) :
                         L"System.String" );
        }
    }
    for (i = 0; i < e->count; i++)  /* the other values go by position */
    {
        int best = -1;
        if (used[i]) continue;
        for (j = 0; j < params->common; j++)
            if (!args[j] && params->list[j]->position >= 0 && !params->list[j]->rest &&
                (best < 0 || params->list[j]->position < params->list[best]->position)) best = j;
        if (best < 0) for (j = 0; j < params->common; j++) if (params->list[j]->rest) best = j;
        if (best >= 0 && params->list[best]->rest)
        {
            if (!args[best]) args[best] = new_array();
            array_add( args[best], e->list[i].value );
        }
        else if (best >= 0) args[best] = e->list[i].value;
        else if (rest) array_add( rest, e->list[i].value );
        else
        {
            ctx.node = ctx.call ? ctx.call->node : e->list[i].node;
            throw_error( binding_exception, L"InvalidArgument", L"PositionalParameterNotFound", null,
                         L"A positional parameter cannot be found that accepts argument '%s'.",
                         to_string( e->list[i].value ) );
        }
    }
}

/* script blocks and functions */

static struct parameters block_parameters( struct node *block )
{
    struct parameters params = { NULL };
    unsigned int i;

    if (!block->kids[0]) return params;
    params.list = xalloc( (block->kids[0]->count + 16) * sizeof(*params.list) );
    for (i = 0; i < block->kids[0]->count; i++) params.list[params.count++] = block->kids[0]->kids[i]->param;
    params.common = params.count;
    if (block->kids[0]->flag) parse_parameter_list( &params, common_params );
    return params;
}

static void set_parameter( struct invocation *inv, unsigned int i, struct value *v )
{
    struct parameter *p = inv->params.list[i];
    unsigned int j;

    if (p->type && !p->is_switch)
    {
        const WCHAR *type = resolve_type( p->type );
        struct value *converted = try_convert( v, type );
        if (!converted)
            throw_error( binding_exception, L"InvalidData", L"ParameterArgumentTransformationError", null,
                         L"Cannot process argument transformation on parameter '%s'. Cannot convert the \"%s\" value "
                         L"of type \"%s\" to type \"%s\".", p->name, to_string( v ), type_name( v ), type );
        v = converted;
    }
    for (j = 0; p->valid && j < list_count( v ); j++)
        if (!contains_value( p->valid, list_item( v, j ), FALSE, FALSE ))
            throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationError", null,
                         L"Cannot validate argument on parameter '%s'. The argument \"%s\" does not belong to the set "
                         L"\"%s\" specified by the ValidateSet attribute. Supply an argument that is in the set and "
                         L"then try the command again.", p->name, to_string( list_item( v, j ) ),
                         join_values( p->valid, L"," ) );
    if (p->not_empty && (v->type == V_NULL || (v->type == V_STRING && !v->len) || (v->type == V_ARRAY && !v->count)))
        throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationError", null,
                     L"Cannot validate argument on parameter '%s'. The argument is null or empty. Provide an argument "
                     L"that is not null or empty, and then try the command again.", p->name );
    set_scope_variable( inv->scope, p->name, native_copy( v ) );  /* a struct argument is a copy */
}

/* makes the invocation's scope and binds its arguments */
void start_invocation( struct invocation *inv, struct elements *e, BOOL new_one )
{
    struct node *params = inv->block->kids[0];
    struct value *rest = new_array(), *bound = new_hash( FALSE );
    struct scope *scope = ctx.scope;
    unsigned int i;

    inv->scope = new_one ? new_scope() : ctx.scope;
    inv->params = block_parameters( inv->block );
    inv->args = xalloc( (inv->params.count + 1) * sizeof(*inv->args) );
    inv->input = new_array();
    bind_elements( &inv->params, e, inv->args, params && params->flag ? NULL : rest );
    ctx.scope = inv->scope;
    for (i = 0; i < inv->params.common; i++)
    {
        struct parameter *p = inv->params.list[i];
        if (inv->args[i])
        {
            set_parameter( inv, i, inv->args[i] );
            hash_set( bound, new_string( p->name ), inv->args[i] );
        }
        else if (p->initial) set_parameter( inv, i, eval( p->initial ) );
        else if (p->mandatory && !(inv->piped && (p->by_value || p->by_name)))
            throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                         L"Cannot process command because of one or more missing mandatory parameters: %s.", p->name );
        else if (p->is_switch) set_scope_variable( inv->scope, p->name, new_bool( FALSE ) );
        else if (p->type)
        {
            const WCHAR *type = resolve_type( p->type );
            if (same( type, L"System.String" ) || derives_from( type, L"System.ValueType" ))
                set_scope_variable( inv->scope, p->name, same( type, L"System.DateTime" ) ? null :
                                    convert_to( null, type ) );
            else set_scope_variable( inv->scope, p->name, null );
        }
        else set_scope_variable( inv->scope, p->name, null );
    }
    if (!params || !params->flag) set_scope_variable( inv->scope, L"args", rest );
    set_scope_variable( inv->scope, L"PSBoundParameters", bound );
    if (inv->params.count > inv->params.common)  /* the common parameters of an advanced function */
    {
        struct value *action = inv->args[inv->params.common];
        if (action) set_scope_variable( inv->scope, L"ErrorActionPreference", action );
        if ((action = inv->args[inv->params.common + 3])) set_scope_variable( inv->scope, L"WarningPreference", action );
        if ((action = inv->args[inv->params.common + 9]))
            set_scope_variable( inv->scope, L"VerbosePreference",
                                new_string( to_bool( action ) ? L"Continue" : L"SilentlyContinue" ) );
    }
    ctx.scope = scope;
}

/* runs a part of the block: 1 begin, 2 process, 3 end */
void run_part( struct invocation *inv, int part )
{
    struct context saved = ctx;
    enum flow flow;

    if (!inv->block->kids[part] || inv->exited) return;
    ctx.scope = inv->scope;
    ctx.call = NULL;
    ctx.error_action = NULL;
    ctx.method_result = NULL;
    if (++ctx.depth > 1000)
        throw_error( runtime_exception, L"InvalidOperation", L"CallDepthOverflow", null,
                     L"The script failed due to call depth overflow." );
    if (part == 3) set_scope_variable( inv->scope, L"input", inv->input );
    flow = exec_list( inv->block->kids[part], inv->out );
    ctx = saved;
    if (flow == FLOW_EXIT && inv->script)
    {
        set_scope_variable( &global_scope, L"LASTEXITCODE", new_int( exit_code ) );
        last_failed = exit_code != 0;
        inv->exited = TRUE;
    }
    else if (flow != FLOW_NONE && flow != FLOW_RETURN) raise_flow( flow );
}

static void invocation_item( struct invocation *inv, struct value *v )
{
    unsigned int i;
    if (!inv->block->kids[2])
    {
        array_add( inv->input, v );
        for (i = 0; i < inv->params.common; i++) if (!inv->args[i] && inv->params.list[i]->by_value) break;
        if (i == inv->params.common) return;
    }
    for (i = 0; i < inv->params.common; i++)
    {
        struct parameter *p = inv->params.list[i];
        struct value *one;
        if (inv->args[i]) continue;
        if (p->by_name && (one = get_member( v, p->name ))) set_parameter( inv, i, one );
        else if (p->by_value) set_parameter( inv, i, v );
    }
    set_scope_variable( inv->scope, L"_", v );
    set_scope_variable( inv->scope, L"PSItem", v );
    run_part( inv, 2 );
}

/* runs a script block to its end and returns its output. $_ is the caller's. */
static struct value *invoke_with( struct value *block, struct elements *e, struct value *input, BOOL new_one )
{
    struct array_sink sink = { { array_sink_write }, new_array() };
    struct invocation inv = { NULL };
    unsigned int i;

    inv.block = block->block;
    inv.out = &sink.sink;
    inv.piped = input != NULL;
    start_invocation( &inv, e, new_one );
    if (block->block_this) set_scope_variable( inv.scope, L"this", block->block_this );
    run_part( &inv, 1 );
    if (input) for (i = 0; i < input->count; i++) invocation_item( &inv, item( input, i ) );
    else run_part( &inv, 2 );
    run_part( &inv, 3 );
    return sink.array;
}

struct value *invoke_block( struct value *block, struct value **args, unsigned int argc, struct value *input )
{
    struct elements e = { NULL };
    unsigned int i;
    for (i = 0; i < argc; i++) add_element( &e, NULL, args[i], NULL );
    return invoke_with( block, &e, input, TRUE );
}

/* runs a block for an item of a pipeline, in the caller's scope with $_ set to the item */
void run_item_block( struct value *block, struct value *v, struct sink *out )
{
    struct context saved = ctx;
    struct value *old = NULL;
    const WCHAR *key = intern( L"_" );
    struct variable *var = find_variable( ctx.scope, key, FALSE );
    unsigned int i;

    if (var) old = var->value;
    if (v)
    {
        set_scope_variable( ctx.scope, L"_", v );
        set_scope_variable( ctx.scope, L"PSItem", v );
    }
    ctx.call = NULL;
    ctx.error_action = NULL;
    ctx.method_result = NULL;
    for (i = 1; i < 4; i++)
    {
        enum flow flow = exec_list( block->block->kids[i], out );
        if (flow == FLOW_RETURN) break;
        if (flow != FLOW_NONE) raise_flow( flow );
    }
    ctx = saved;
    if (v) set_scope_variable( ctx.scope, L"_", old ? old : null );
}

struct value *item_block_value( struct value *block, struct value *v )
{
    struct array_sink sink = { { array_sink_write }, new_array() };
    run_item_block( block, v, &sink.sink );
    return unwrap( sink.array );
}

/* a property given by its name, a script block or a hash table with Name/Label and Expression */
struct value *calculated_value( struct value *prop, struct value *v )
{
    if (prop->type == V_HASH)
    {
        unsigned int i;
        for (i = 0; i < prop->hash_count; i++)
            if (starts_with( L"Expression", to_string( prop->entries[i].key ) ))
                return calculated_value( prop->entries[i].value, v );
        return null;
    }
    if (prop->type == V_BLOCK) return item_block_value( prop, v );
    return member_of( v, to_string( prop ) );
}

const WCHAR *calculated_name( struct value *prop )
{
    if (prop->type == V_HASH)
    {
        unsigned int i;
        for (i = 0; i < prop->hash_count; i++)
        {
            WCHAR *key = to_string( prop->entries[i].key );
            if (starts_with( L"Name", key ) || starts_with( L"Label", key )) return to_string( prop->entries[i].value );
        }
        for (i = 0; i < prop->hash_count; i++)
            if (starts_with( L"Expression", to_string( prop->entries[i].key ) ))
                return calculated_name( prop->entries[i].value );
    }
    return to_string( prop );
}

/* programs */

/* appends an argument to a command line; like Windows PowerShell it quotes only what has white space, and leaves
 * quotes inside alone */
static void append_arg( struct text *cmdline, const WCHAR *arg )
{
    const WCHAR *p = arg;
    BOOL in_quotes = FALSE, space = !*arg;

    for (; *p; p++) if (*p == '"') in_quotes = !in_quotes; else if (iswspace( *p ) && !in_quotes) space = TRUE;
    if (cmdline->len) text_char( cmdline, ' ' );
    if (!space) { text_add( cmdline, arg ); return; }
    text_char( cmdline, '"' );
    text_add( cmdline, arg );
    if (*arg && p[-1] == '\\') text_char( cmdline, '\\' );
    text_char( cmdline, '"' );
}

static void append_value_args( struct text *cmdline, struct value *v )
{
    unsigned int i;
    if (v->type == V_ARRAY) for (i = 0; i < v->count; i++) append_value_args( cmdline, item( v, i ) );
    else if (v->type != V_NULL) append_arg( cmdline, to_string( v ) );
}

/* the file a command name runs: a path, or a name found in the search path with .ps1, .exe, .com, .bat or .cmd */
WCHAR *find_program( const WCHAR *name )
{
    static const WCHAR *const exts[] = { L".ps1", L".exe", L".com", L".bat", L".cmd" };
    WCHAR path[MAX_PATH * 2];
    BOOL has_path = wcspbrk( name, L"\\/:" ) != NULL;
    DWORD attr;
    unsigned int i;

    if (!*name || wcslen( name ) >= MAX_PATH) return NULL;
    if (has_path)
    {
        attr = GetFileAttributesW( name );
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY) &&
            GetFullPathNameW( name, ARRAY_SIZE(path), path, NULL )) return xstrdup( path );
        for (i = 0; i < ARRAY_SIZE(exts); i++)
        {
            WCHAR *file = format( L"%s%s", name, exts[i] );
            attr = GetFileAttributesW( file );
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY) &&
                GetFullPathNameW( file, ARRAY_SIZE(path), path, NULL )) return xstrdup( path );
        }
        return NULL;
    }
    {
        WCHAR *search = get_env( L"PATH" );
        BOOL has_ext = wcschr( name, '.' ) != NULL;
        if (!search) search = xstrdup( L"" );
        if (has_ext && SearchPathW( search, name, NULL, ARRAY_SIZE(path), path, NULL ) &&
            !(GetFileAttributesW( path ) & FILE_ATTRIBUTE_DIRECTORY)) return xstrdup( path );
        for (i = 0; i < ARRAY_SIZE(exts); i++)
            if (SearchPathW( search, format( L"%s%s", name, exts[i] ), NULL, ARRAY_SIZE(path), path, NULL ))
                return xstrdup( path );
    }
    return NULL;
}

static void DECLSPEC_NORETURN throw_not_found( struct node *cmd, const WCHAR *name )
{
    struct value *record;
    if (wcschr( name, '-' )) FIXME( "unsupported command %s\n", debugstr_w(name) );
    ctx.node = cmd && cmd->kids[0]->start ? cmd->kids[0] : cmd;
    ctx.call = NULL;
    record = new_error( new_exception( L"System.Management.Automation.CommandNotFoundException",
        format( L"The term '%s' is not recognized as the name of a cmdlet, function, script file, or operable program. "
                L"Check the spelling of the name, or if a path was included, verify that the path is correct and try "
                L"again.",
                name ), NULL ),
        L"ObjectNotFound", L"CommandNotFoundException", new_string( name ) );
    object_set( object_get( record, L"InvocationInfo" ), L"MyCommand", new_string( name ) );
    object_set( object_get( record, L"Exception" ), L"CommandName", new_string( name ) );
    raise_statement_error( record );
}

WCHAR *bytes_to_text( const char *data, size_t size, UINT cp )
{
    int len = size ? MultiByteToWideChar( cp, 0, data, size, NULL, 0 ) : 0;
    WCHAR *ret = alloc_text( len );
    if (len) MultiByteToWideChar( cp, 0, data, size, ret, len );
    return ret;
}

/* calls the sink with each line of a text */
void emit_lines( struct sink *out, WCHAR *text )
{
    while (*text)
    {
        WCHAR *end = text + wcscspn( text, L"\r\n" );
        out->write( out, new_string_len( text, end - text ) );
        if (*end == '\r') end++;
        if (*end == '\n') end++;
        text = end;
    }
}

struct feed { HANDLE pipe; char *data; DWORD size; };

static DWORD WINAPI feed_thread( void *arg )
{
    struct feed *feed = arg;
    DWORD written;
    WriteFile( feed->pipe, feed->data, feed->size, &written, NULL );
    CloseHandle( feed->pipe );
    return 0;
}

static BOOL is_gui_program( const WCHAR *path )
{
    HANDLE file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL );
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS32 nt;
    DWORD read;
    BOOL ret = FALSE;

    if (file == INVALID_HANDLE_VALUE) return FALSE;
    if (ReadFile( file, &dos, sizeof(dos), &read, NULL ) && read == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        SetFilePointer( file, dos.e_lfanew, NULL, FILE_BEGIN ) != INVALID_SET_FILE_POINTER &&
        ReadFile( file, &nt, sizeof(nt), &read, NULL ) && read == sizeof(nt) && nt.Signature == IMAGE_NT_SIGNATURE)
        ret = nt.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_GUI;  /* at the same place in PE32+ */
    CloseHandle( file );
    return ret;
}

struct output
{
    HANDLE pipe;
    struct sink *sink;
};

/* passes a program's output on as lines, as they come */
static void read_output( void *arg )
{
    struct output *output = arg;
    UINT cp = output_cp ? output_cp : GetOEMCP();
    char buffer[4096], *data = NULL;
    size_t size = 0, start, i;
    DWORD count;

    while (ReadFile( output->pipe, buffer, sizeof(buffer), &count, NULL ) && count)
    {
        char *bigger = xalloc_data( size + count );
        if (size) memcpy( bigger, data, size );
        memcpy( bigger + size, buffer, count );
        data = bigger;
        size += count;
        for (start = i = 0; i < size; i++)
        {
            size_t end = i;
            if (data[i] != '\n') continue;
            if (end > start && data[end - 1] == '\r') end--;
            output->sink->write( output->sink, string_value( bytes_to_text( data + start, end - start, cp ) ) );
            start = i + 1;
        }
        data += start;
        size -= start;
    }
    if (size) output->sink->write( output->sink, string_value( bytes_to_text( data, size, cp ) ) );
}

/* Runs a program with a command's arguments. Its output lines are the command's output, and $LASTEXITCODE is its exit
 * code. When the output goes to the console the program writes there itself, and a program with windows is not waited
 * for. */
static void run_native( const WCHAR *name, const WCHAR *path, struct elements *e, struct value *input, struct sink *out,
                        BOOL alone )
{
    STARTUPINFOW si = { .cb = sizeof(si) };
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    PROCESS_INFORMATION pi;
    struct text cmdline = { NULL };
    HANDLE read_pipe = NULL, write_pipe = NULL, stdin_read = NULL, thread = NULL, nul = NULL;
    const WCHAR *ext = wcsrchr( path, '.' ), *application = path;
    struct feed feed = { NULL };
    DWORD code = 1;
    BOOL direct = out == &host_sink, started, batch = ext && one_of( ext, L".bat|.cmd" );
    unsigned int i;

    if (batch)
    {
        WCHAR system[MAX_PATH];
        GetSystemDirectoryW( system, MAX_PATH );
        application = format( L"%s\\cmd.exe", system );
        append_arg( &cmdline, application );
        text_add( &cmdline, L" /c \"" );
        text_add( &cmdline, format( wcschr( path, ' ' ) ? L"\"%s\"" : L"%s", path ) );
    }
    else append_arg( &cmdline, path );
    for (i = 0; i < e->count; i++)
    {
        struct element *el = &e->list[i];
        if (el->param && el->text) { text_char( &cmdline, ' ' ); text_add( &cmdline, el->text ); }
        else if (el->param && el->value) append_arg( &cmdline, format( L"-%s:%s", el->param, to_string( el->value ) ) );
        else if (el->param) append_arg( &cmdline, format( L"-%s", el->param ) );
        else if (el->text) append_arg( &cmdline, el->text );
        else append_value_args( &cmdline, el->value );
    }
    if (batch) text_char( &cmdline, '"' );
    TRACE( "running %s\n", debugstr_w(cmdline.s) );

    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle( STD_INPUT_HANDLE );
    si.hStdOutput = GetStdHandle( STD_OUTPUT_HANDLE );
    si.hStdError = GetStdHandle( STD_ERROR_HANDLE );
    if (!direct)
    {
        if (!CreatePipe( &read_pipe, &write_pipe, &sa, 0 )) throw_file_error( GetLastError(), path );
        SetHandleInformation( read_pipe, HANDLE_FLAG_INHERIT, 0 );
        si.hStdOutput = write_pipe;
    }
    else host_flush_tables();
    if (ctx.streams[2] == &null_sink)
    {
        nul = CreateFileW( L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL );
        si.hStdError = nul;
    }
    else if (ctx.streams[2]) si.hStdError = si.hStdOutput;
    if (input)
    {
        struct text text = { NULL };
        UINT cp = GetOEMCP();
        HANDLE stdin_write;
        int size;
        for (i = 0; i < input->count; i++) { text_add( &text, to_string( item( input, i ) ) ); text_add( &text, L"\r\n" ); }
        size = text.len ? WideCharToMultiByte( cp, 0, text.s, text.len, NULL, 0, NULL, NULL ) : 0;
        feed.data = xalloc_data( size + 1 );
        if (size) WideCharToMultiByte( cp, 0, text.s, text.len, feed.data, size, NULL, NULL );
        feed.size = size;
        if (CreatePipe( &stdin_read, &stdin_write, &sa, 0 ))
        {
            SetHandleInformation( stdin_write, HANDLE_FLAG_INHERIT, 0 );
            si.hStdInput = stdin_read;
            feed.pipe = stdin_write;
        }
    }
    started = CreateProcessW( application, cmdline.s, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi );
    code = GetLastError();
    if (write_pipe) CloseHandle( write_pipe );
    if (stdin_read) CloseHandle( stdin_read );
    if (nul) CloseHandle( nul );
    if (!started)
    {
        if (read_pipe) CloseHandle( read_pipe );
        if (feed.pipe) CloseHandle( feed.pipe );
        if (code == ERROR_BAD_EXE_FORMAT || code == ERROR_ELEVATION_REQUIRED)  /* a document: its program opens it */
        {
            SHELLEXECUTEINFOW info = { .cbSize = sizeof(info), .fMask = SEE_MASK_FLAG_NO_UI, .lpFile = path,
                                       .nShow = SW_SHOWNORMAL };
            if (ShellExecuteExW( &info )) return;
            code = GetLastError();
        }
        throw_error( L"System.Management.Automation.ApplicationFailedException", L"ResourceUnavailable",
                     L"NativeCommandFailed", null,
                     L"Program '%s' failed to run: %s", name, system_message( code ) );
    }
    if (feed.pipe) thread = CreateThread( NULL, 0, feed_thread, &feed, 0, NULL );
    if (!direct)
    {
        struct output output = { read_pipe, out };
        enum flow flow = protect( read_output, &output );

        CloseHandle( read_pipe );
        if (flow != FLOW_NONE)  /* the pipeline ends, and the program with it */
        {
            TerminateProcess( pi.hProcess, 1 );
            CloseHandle( pi.hProcess );
            CloseHandle( pi.hThread );
            if (thread)
            {
                WaitForSingleObject( thread, INFINITE );
                CloseHandle( thread );
            }
            raise_flow( flow );
        }
    }
    if (!direct || !alone || !is_gui_program( path ))
    {
        WaitForSingleObject( pi.hProcess, INFINITE );
        GetExitCodeProcess( pi.hProcess, &code );
        set_scope_variable( &global_scope, L"LASTEXITCODE", new_int( (int)code ) );
        last_failed = code != 0;
    }
    if (thread)
    {
        WaitForSingleObject( thread, INFINITE );
        CloseHandle( thread );
    }
    CloseHandle( pi.hProcess );
    CloseHandle( pi.hThread );
}

/* names */

const struct alias aliases[] =
{
    { L"%", L"ForEach-Object" }, { L"?", L"Where-Object" }, { L"ac", L"Add-Content" }, { L"cat", L"Get-Content" },
    { L"cd", L"Set-Location" }, { L"chdir", L"Set-Location" }, { L"clc", L"Clear-Content" }, { L"clear", L"Clear-Host" },
    { L"cls", L"Clear-Host" }, { L"copy", L"Copy-Item" }, { L"cp", L"Copy-Item" }, { L"cpi", L"Copy-Item" },
    { L"curl", L"Invoke-WebRequest" }, { L"cvpa", L"Convert-Path" }, { L"del", L"Remove-Item" },
    { L"dir", L"Get-ChildItem" },
    { L"echo", L"Write-Output" }, { L"erase", L"Remove-Item" }, { L"fl", L"Format-List" },
    { L"foreach", L"ForEach-Object" },
    { L"ft", L"Format-Table" }, { L"fw", L"Format-Wide" }, { L"gal", L"Get-Alias" }, { L"gc", L"Get-Content" },
    { L"gci", L"Get-ChildItem" }, { L"gcim", L"Get-CimInstance" }, { L"gcm", L"Get-Command" }, { L"gi", L"Get-Item" },
    { L"gl", L"Get-Location" }, { L"gm", L"Get-Member" }, { L"gp", L"Get-ItemProperty" }, { L"gps", L"Get-Process" },
    { L"gpv", L"Get-ItemPropertyValue" }, { L"group", L"Group-Object" }, { L"gsv", L"Get-Service" },
    { L"gu", L"Get-Unique" },
    { L"gv", L"Get-Variable" }, { L"gwmi", L"Get-WmiObject" }, { L"icm", L"Invoke-Command" },
    { L"iex", L"Invoke-Expression" },
    { L"ii", L"Invoke-Item" }, { L"irm", L"Invoke-RestMethod" }, { L"iwr", L"Invoke-WebRequest" },
    { L"kill", L"Stop-Process" },
    { L"ls", L"Get-ChildItem" }, { L"measure", L"Measure-Object" }, { L"mi", L"Move-Item" }, { L"move", L"Move-Item" },
    { L"mp", L"Move-ItemProperty" }, { L"mv", L"Move-Item" }, { L"nal", L"New-Alias" }, { L"ndr", L"New-PSDrive" },
    { L"ni", L"New-Item" }, { L"nv", L"New-Variable" }, { L"oh", L"Out-Host" }, { L"popd", L"Pop-Location" },
    { L"ps", L"Get-Process" }, { L"pushd", L"Push-Location" }, { L"pwd", L"Get-Location" }, { L"rd", L"Remove-Item" },
    { L"rdr", L"Remove-PSDrive" }, { L"ren", L"Rename-Item" }, { L"ri", L"Remove-Item" }, { L"rm", L"Remove-Item" },
    { L"rmdir", L"Remove-Item" }, { L"rni", L"Rename-Item" }, { L"rnp", L"Rename-ItemProperty" },
    { L"rp", L"Remove-ItemProperty" },
    { L"rv", L"Remove-Variable" }, { L"rvpa", L"Resolve-Path" }, { L"sal", L"Set-Alias" }, { L"saps", L"Start-Process" },
    { L"sasv", L"Start-Service" }, { L"sc", L"Set-Content" }, { L"select", L"Select-Object" }, { L"set", L"Set-Variable" },
    { L"si", L"Set-Item" }, { L"sl", L"Set-Location" }, { L"sleep", L"Start-Sleep" }, { L"sls", L"Select-String" },
    { L"sort", L"Sort-Object" }, { L"sp", L"Set-ItemProperty" }, { L"spps", L"Stop-Process" }, { L"spsv", L"Stop-Service" },
    { L"start", L"Start-Process" }, { L"sv", L"Set-Variable" }, { L"tee", L"Tee-Object" }, { L"type", L"Get-Content" },
    { L"wget", L"Invoke-WebRequest" }, { L"where", L"Where-Object" }, { L"write", L"Write-Output" },
};

const unsigned int alias_count = ARRAY_SIZE(aliases);

struct value *user_aliases;      /* Set-Alias: a hash table */

const WCHAR *resolve_alias( const WCHAR *name )
{
    unsigned int i, depth;
    for (depth = 0; depth < 10; depth++)
    {
        struct value *v = user_aliases ? hash_get( user_aliases, name ) : NULL;
        const WCHAR *target = v ? to_string( v ) : NULL;
        for (i = 0; !target && i < ARRAY_SIZE(aliases); i++) if (same( name, aliases[i].alias )) target = aliases[i].cmdlet;
        if (!target) return name;
        name = target;
    }
    return name;
}

static const struct cmdlet *find_cmdlet( const WCHAR *name )
{
    unsigned int i;
    const WCHAR *slash = wcsrchr( name, '\\' );
    if (slash && starts_with( name, L"Microsoft.PowerShell." )) name = slash + 1;
    for (i = 0; i < cmdlet_count; i++) if (same( name, cmdlets[i].name )) return &cmdlets[i];
    if (!wcschr( name, '-' ) && iswalpha( *name ))  /* "Item" runs Get-Item */
    {
        WCHAR *get = format( L"Get-%s", name );
        for (i = 0; i < cmdlet_count; i++) if (same( get, cmdlets[i].name )) return &cmdlets[i];
    }
    return NULL;
}

/* pipelines */

struct pipeline;

struct pipeline
{
    struct stage *stages;
    unsigned int count;
    struct node *first;                 /* an expression in front, or NULL */
    struct sink *out;
};

/* makes a stage's settings current; returns the ones before */
static struct context enter_stage( struct stage *stage )
{
    struct context saved = ctx;
    ctx.node = stage->node;
    ctx.call = stage->kind == STAGE_CMDLET ? &stage->call : NULL;
    memcpy( ctx.streams, stage->streams, sizeof(ctx.streams) );
    ctx.error_action = stage->error_action;
    ctx.error_list = stage->error_list;
    return saved;
}

static void stage_write( struct sink *sink, struct value *v )
{
    struct stage *stage = CONTAINING_RECORD( sink, struct stage, sink );
    struct context saved;

    if (stage->ended) return;
    saved = enter_stage( stage );
    switch (stage->kind)
    {
    case STAGE_CMDLET:
        if (stage->call.cmdlet->item) stage->call.cmdlet->item( &stage->call, v );
        else array_add( stage->call.input, v );
        break;
    case STAGE_BLOCK: invocation_item( &stage->inv, v ); break;
    case STAGE_NATIVE: array_add( stage->call.input, v ); break;
    default: break;
    }
    ctx = saved;
}

static void variable_sink_write( struct sink *sink, struct value *v )
{
    struct stage *stage = CONTAINING_RECORD( sink, struct stage, variable.sink );
    array_add( stage->variable.array, v );
    stage->variable_out->write( stage->variable_out, v );
}

static void setup_redirections( struct stage *stage )
{
    struct redirection *r;
    int i, merge;

    memcpy( stage->streams, ctx.streams, sizeof(stage->streams) );
    for (merge = 0; merge < 2; merge++) for (r = stage->node->redirections; r; r = r->next)
    {
        struct sink *sink = &null_sink;
        if (r->merge != merge) continue;
        if (r->merge) sink = stage->out;
        else if (!(r->target->type == N_VARIABLE && same( r->target->name, L"null" )))
        {
            int index = r->from == '*' ? 1 : r->from - '0';
            stage->files[index].sink.write = array_sink_write;
            stage->files[index].array = new_array();
            sink = &stage->files[index].sink;
        }
        for (i = 1; i < 7; i++)
        {
            if (r->from != '*' && r->from != '0' + i) continue;
            if (i == 1) { if (!r->merge) stage->out = sink; }
            else stage->streams[i] = sink;
        }
    }
}

static void finish_redirections( struct stage *stage )
{
    struct redirection *r;
    for (r = stage->node->redirections; r; r = r->next)
    {
        int index = r->from == '*' ? 1 : r->from - '0';
        if (!r->merge && stage->files[index].array)
            write_redirected( to_string( unwrap( eval( r->target ) ) ), stage->files[index].array, r->append );
    }
}

static void take_common_parameters( struct stage *stage, struct value **args, struct parameters *params )
{
    struct value *v;
    unsigned int first = params->common;

    if (params->count == first) return;
    if ((v = args[first]))
        stage->error_action = enum_to_string( find_enumeration( L"System.Management.Automation.ActionPreference" ),
        convert_to( v, L"System.Management.Automation.ActionPreference" )->i );
    if (args[first + 1])
    {
        WCHAR *name = to_string( args[first + 1] );
        stage->error_list = new_list( NULL );
        if (*name == '+')
        {
            output_add( stage->error_list, get_variable( ++name ) );
            if (stage->error_list->count == 1 && item( stage->error_list, 0 )->type == V_NULL) stage->error_list->count = 0;
        }
        set_variable( name, stage->error_list );
    }
    if (args[first + 2])
    {
        stage->variable.sink.write = variable_sink_write;
        stage->variable.array = new_list( NULL );
        stage->variable_out = stage->out;
        stage->out = &stage->variable.sink;
        set_variable( to_string( args[first + 2] ), stage->variable.array );
    }
    if (args[first + 3] && one_of( to_string( args[first + 3] ), L"SilentlyContinue|Ignore|0|4" ))
        stage->streams[3] = &null_sink;
}

void set_script_path( struct scope *scope, const WCHAR *path )
{
    set_scope_variable( scope, L"PSCommandPath", new_string( path ) );
    set_scope_variable( scope, L"PSScriptRoot", new_string( path_parent( path ) ) );
}

/* finds what a stage runs and binds its arguments */
static void start_stage( struct stage *stage, struct pipeline *pipe, unsigned int index )
{
    struct node *cmd = stage->node;
    struct value *target = cmd->op == 1 ? eval( cmd->kids[0] ) : NULL, *block = NULL;
    const WCHAR *name, *script = NULL;
    struct function *f;
    BOOL piped = index || pipe->first;

    stage->sink.write = stage_write;
    stage->pipeline = pipe;
    setup_redirections( stage );
    if (cmd->op == 2)  /* a redirected expression */
    {
        stage->kind = STAGE_EXPRESSION;
        return;
    }
    if (!target) target = eval( cmd->kids[0] );
    name = to_string( target );
    if (target->type == V_BLOCK) block = target;
    else if (target->type == V_OBJECT && find_property( target, L"ScriptBlock" ))
        block = object_get( target, L"ScriptBlock" );
    else
    {
        if (target->type == V_NULL || !*name)
        {
            ctx.node = cmd;
            throw_error( runtime_exception, L"InvalidOperation", L"BadExpression", target,
                         L"The expression after '%c' in a pipeline element produced an object that was not valid. It "
                         L"must result in a command name, a script block, or a CommandInfo "
                         L"object.", cmd->flag ? '.' : '&' );
        }
        name = resolve_alias( name );
        if ((f = find_function( name ))) block = f->block;
        else if (!(stage->call.cmdlet = find_cmdlet( name )))
        {
            WCHAR *path = find_program( name );
            const WCHAR *ext = path ? wcsrchr( path, '.' ) : NULL;
            if (!path) throw_not_found( cmd, name );
            if (ext && same( ext, L".ps1" )) block = script_block_of_file( script = path );
            else stage->program = path;
        }
    }
    eval_elements( &stage->elements, cmd );
    stage->call.name = cmd->op == 1 || cmd->kids[0]->type != N_LITERAL ? name : to_string( cmd->kids[0]->value );
    stage->call.node = cmd;
    stage->call.input = new_array();
    stage->call.has_input = piped;
    stage->call.out = stage->out;
    stage->call.pipeline = pipe;
    stage->call.stage = index;
    if (block)
    {
        struct context saved;
        stage->kind = STAGE_BLOCK;
        stage->inv.name = script ? script : target->type == V_BLOCK ? L"" : name;
        stage->inv.block = block->block;
        stage->inv.piped = piped;
        stage->inv.script = script != NULL;
        saved = ctx;
        ctx.node = cmd;
        stage->function.name = script && wcsrchr( script, '\\' ) ? wcsrchr( script, '\\' ) + 1 : stage->inv.name;
        stage->call.cmdlet = &stage->function;
        if (*stage->function.name) ctx.call = &stage->call;
        start_invocation( &stage->inv, &stage->elements, !cmd->flag );
        ctx = saved;
        take_common_parameters( stage, stage->inv.args, &stage->inv.params );
        stage->inv.out = stage->out;
        if (script)
        {
            if (!cmd->flag) stage->inv.scope->script = TRUE;
            set_script_path( stage->inv.scope, script );
        }
        {
            struct value *invocation = new_object( L"System.Management.Automation.InvocationInfo" );
            struct value *info = command_info( script && wcsrchr( script, '\\' ) ? wcsrchr( script, '\\' ) + 1 :
                                               stage->inv.name,
                                               script ? L"ExternalScript" : L"Function", script ? script : L"" );
            if (script) object_set( info, L"Path", new_string( script ) );
            object_set( invocation, L"MyCommand", info );
            object_set( invocation, L"InvocationName", new_string( stage->call.name ) );
            object_set( invocation, L"BoundParameters", get_variable( L"PSBoundParameters" ) );
            set_position( invocation, cmd );
            object_set( invocation, L"PSScriptRoot", get_variable( L"PSScriptRoot" ) );
            object_set( invocation, L"PSCommandPath", get_variable( L"PSCommandPath" ) );
            if (!cmd->flag || script) set_scope_variable( stage->inv.scope, L"MyInvocation", invocation );
        }
    }
    else if (stage->call.cmdlet)
    {
        struct parameters *params = cmdlet_parameters( stage->call.cmdlet );
        struct context saved = ctx;
        stage->kind = STAGE_CMDLET;
        stage->call.args = xalloc( params->count * sizeof(*stage->call.args) );
        ctx.call = &stage->call;
        ctx.node = cmd;
        bind_elements( params, &stage->elements, stage->call.args, NULL );
        take_common_parameters( stage, stage->call.args, params );
        ctx = saved;
        stage->call.out = stage->out;
    }
    else stage->kind = STAGE_NATIVE;
}

static void feed_pipeline( void *arg )
{
    struct pipeline *pipe = arg;
    unsigned int i;

    for (i = 0; i < pipe->count; i++)
    {
        struct stage *stage = &pipe->stages[i];
        struct context saved = enter_stage( stage );
        if (stage->kind == STAGE_BLOCK) run_part( &stage->inv, 1 );
        else if (stage->kind == STAGE_CMDLET && same( stage->call.cmdlet->name, L"ForEach-Object" ))
            begin_foreach( &stage->call );
        ctx = saved;
    }
    if (pipe->first) emit_all( &pipe->stages[0].sink, eval( pipe->first ) );
    for (i = 0; i < pipe->count; i++)
    {
        struct stage *stage = &pipe->stages[i];
        struct context saved;

        if (stage->ended) continue;
        saved = enter_stage( stage );
        switch (stage->kind)
        {
        case STAGE_CMDLET: if (stage->call.cmdlet->run) stage->call.cmdlet->run( &stage->call ); break;
        case STAGE_BLOCK:
            if (!stage->inv.piped) run_part( &stage->inv, 2 );
            run_part( &stage->inv, 3 );
            break;
        case STAGE_NATIVE:
            run_native( stage->call.name, stage->program, &stage->elements, stage->call.has_input ? stage->call.input :
                        NULL,
                        stage->out, pipe->count == 1 && !pipe->first );
            break;
        case STAGE_EXPRESSION: emit_all( stage->out, eval( stage->node->kids[0] ) ); break;
        }
        stage->ended = TRUE;
        ctx = saved;
        finish_redirections( stage );
    }
}

void run_pipeline( struct node *n, struct sink *out )
{
    struct pipeline *pipe = xalloc( sizeof(*pipe) );
    unsigned int i, skip = n->kids[0]->type != N_COMMAND, stopped;

    ctx.node = n;
    pipe->out = out;
    pipe->count = n->count - skip;
    pipe->stages = xalloc( (pipe->count + 1) * sizeof(*pipe->stages) );
    if (skip) pipe->first = n->kids[0];
    for (i = 0; i < pipe->count; i++)
    {
        pipe->stages[i].node = n->kids[i + skip];
        pipe->stages[i].out = i + 1 < pipe->count ? &pipe->stages[i + 1].sink : out;
        start_stage( &pipe->stages[i], pipe, i );
    }
    last_failed = FALSE;
    for (;;)
    {
        enum flow flow = protect( feed_pipeline, pipe );
        if (flow == FLOW_NONE) return;
        if (flow != FLOW_STOP || unwinding.pipeline != pipe)
        {
            for (i = 0; i < pipe->count; i++)  /* what was written to files before the error stays there */
                if (!pipe->stages[i].ended)
                {
                    pipe->stages[i].ended = TRUE;
                    if (flow == FLOW_ERROR) finish_redirections( &pipe->stages[i] );
                }
            raise_flow( flow );
        }
        /* a stage has enough: the ones before it end at once, the ones behind it end as usual */
        stopped = unwinding.stage;
        for (i = 0; i <= stopped; i++) pipe->stages[i].ended = TRUE;
        for (i = 0; i <= stopped; i++) finish_redirections( &pipe->stages[i] );
        pipe->first = NULL;
        break;
    }
    for (i = stopped + 1; i < pipe->count; i++)
    {
        struct stage *stage = &pipe->stages[i];
        struct context saved = enter_stage( stage );
        if (stage->kind == STAGE_CMDLET && stage->call.cmdlet->run) stage->call.cmdlet->run( &stage->call );
        else if (stage->kind == STAGE_BLOCK) run_part( &stage->inv, 3 );
        else if (stage->kind == STAGE_NATIVE)
            run_native( stage->call.name, stage->program, &stage->elements, stage->call.input, stage->out, FALSE );
        ctx = saved;
        finish_redirections( stage );
    }
}

/* ends the pipeline's stages up to this one */
void DECLSPEC_NORETURN stop_pipeline( struct call *c )
{
    unwinding.pipeline = c->pipeline;
    unwinding.stage = c->stage;
    raise_flow( FLOW_STOP );
}
