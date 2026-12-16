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
#include "initguid.h"
#include "wbemcli.h"

WINE_DEFAULT_DEBUG_CHANNEL(powershell);

/* cmdlets for objects */

/* the items a cmdlet works on: -InputObject or the pipeline */
static struct value *input_objects( struct call *c )
{
    struct value *input = arg( c, L"InputObject" ), *list;
    if (!input || c->input->count) return c->input;
    if (input->type == V_ARRAY) return input;
    list = new_array();
    array_add( list, input );
    return list;
}

void begin_foreach( struct call *c )
{
    struct value *process = arg( c, L"Process" ), *blocks = new_array();
    unsigned int i;

    if (process) output_add( blocks, process );
    for (i = 0; i < blocks->count && item( blocks, i )->type == V_BLOCK; i++) ;
    if (i == blocks->count && i)
    {
        /* { process }, { begin } { process } or { begin } { process } { end } */
        c->state[0] = item( blocks, i > 1 && !arg( c, L"Begin" ) );
        if (i > 1 && !arg( c, L"Begin" )) run_item_block( item( blocks, 0 ), NULL, c->out );
        if (i > 2) c->state[1] = item( blocks, i - 1 );
    }
    if (arg( c, L"Begin" )) run_item_block( arg( c, L"Begin" ), NULL, c->out );
    if (arg( c, L"End" )) c->state[1] = arg( c, L"End" );
}

static void item_foreach( struct call *c, struct value *v )
{
    struct value *member = arg( c, L"MemberName" ), *process = arg( c, L"Process" );

    if (c->state[0]) { run_item_block( c->state[0], v, c->out ); return; }
    if (!member && process && process->type == V_ARRAY && process->count) member = item( process, 0 );
    if (!member) member = process;
    if (member)  /* the member of each item, or the result of its method */
    {
        struct value *r = get_member( v, to_string( member ) ), *args = arg( c, L"ArgumentList" );
        if (!r || args)
        {
            struct value **list = xalloc( (list_count( args ) + 1) * sizeof(*list) );
            unsigned int i;
            for (i = 0; i < list_count( args ); i++) list[i] = list_item( args, i );
            if (v->type == V_HASH || (v->type == V_OBJECT && same( v->class_name, custom_object ) && !args)) r = null;
            else r = call_method( v, to_string( member ), list, i );
        }
        emit_all( c->out, r );
    }
}

static void cmd_foreach( struct call *c )
{
    if (!c->has_input)
    {
        struct value *input = arg( c, L"InputObject" );
        if (input) item_foreach( c, input );
        else if (c->state[0] && !arg( c, L"InputObject" )) run_item_block( c->state[0], null, c->out );
    }
    if (c->state[1]) run_item_block( c->state[1], NULL, c->out );
}

static void item_where( struct call *c, struct value *v )
{
    static const struct { const WCHAR *name; enum op op; } tests[] =
    {
        { L"EQ", OP_EQ }, { L"NE", OP_NE }, { L"GT", OP_GT }, { L"GE", OP_GE }, { L"LT", OP_LT }, { L"LE", OP_LE },
        { L"Like", OP_LIKE },
        { L"NotLike", OP_NOTLIKE }, { L"Match", OP_MATCH }, { L"NotMatch", OP_NOTMATCH }, { L"Contains", OP_CONTAINS },
        { L"NotContains", OP_NOTCONTAINS }, { L"In", OP_IN }, { L"NotIn", OP_NOTIN }, { L"Is", OP_IS },
        { L"IsNot", OP_ISNOT },
    };
    struct value *filter = arg( c, L"FilterScript" ), *value = arg( c, L"Value" ), *left;
    unsigned int i;
    BOOL keep = FALSE;

    if (!filter) return;
    if (filter->type == V_BLOCK) keep = to_bool( item_block_value( filter, v ) );
    else
    {
        left = member_of( v, to_string( filter ) );
        if (!value) value = null;
        for (i = 0; i < ARRAY_SIZE(tests); i++)
        {
            BOOL cs = FALSE;
            struct node n = { N_BINARY }, a = { N_LITERAL }, b = { N_LITERAL }, *kids[2] = { &a, &b };
            if (!flag_arg( c, tests[i].name ))
            {
                if (i > 13 || !flag_arg( c, format( L"C%s", tests[i].name ) )) continue;
                cs = TRUE;
            }
            a.value = left;
            b.value = value;
            n.kids = kids;
            n.count = 2;
            n.op = tests[i].op;
            n.flag = cs;
            keep = to_bool( eval_binary( &n ) );
            break;
        }
        if (i == ARRAY_SIZE(tests)) keep = to_bool( left );
    }
    if (keep) emit( c, v );
}

static void cmd_where( struct call *c )
{
    if (!c->has_input && arg( c, L"InputObject" ))
        emit_all( &((struct stage *)CONTAINING_RECORD( c, struct stage, call ))->sink, arg( c, L"InputObject" ) );
}

static struct value *select_properties( struct call *c, struct value *v )
{
    struct value *props = arg( c, L"Property" ), *exclude = arg( c, L"ExcludeProperty" ), *r;
    const WCHAR *class_name = type_name( v );
    unsigned int i, j;

    if (starts_with( class_name, L"Selected." ) || same( class_name, custom_object ))
        r = new_object( same( class_name, custom_object ) ? L"Selected.System.Management.Automation.PSCustomObject" :
                        class_name );
    else r = new_object( format( L"Selected.%s", class_name ) );
    for (i = 0; i < list_count( props ); i++)
    {
        struct value *p = list_item( props, i );
        if (p->type != V_HASH && p->type != V_BLOCK && has_wildcards( to_string( p ) ))
        {
            struct value *names = property_names( v );
            for (j = 0; j < names->count; j++)
            {
                WCHAR *name = item( names, j )->s;
                if (wildcard_match( to_string( p ), name, FALSE ) && !(exclude && matches_any( exclude, name )))
                    object_set( r, name, member_quietly( v, name ) );
            }
        }
        else
        {
            const WCHAR *name = calculated_name( p );
            struct value *value = p->type == V_HASH || p->type == V_BLOCK ? calculated_value( p, v ) :
                                  member_quietly( v, to_string( p ) ), *names = property_names( v );
            for (j = 0; p->type != V_HASH && j < names->count; j++)
                if (same( item( names, j )->s, name )) name = item( names, j )->s;
            if (!(exclude && matches_any( exclude, name ))) object_set( r, name, value == &empty_value ? null : value );
        }
    }
    return r;
}

static void emit_selected( struct call *c, struct value *v )
{
    struct value *expand = arg( c, L"ExpandProperty" );

    if (flag_arg( c, L"Unique" ))
    {
        struct value *shown = arg( c, L"Property" ) ? select_properties( c, v ) : expand ?
            member_of( v, to_string( expand ) ) : v;
        WCHAR *key = to_string( shown );
        if (!c->state[1]) c->state[1] = new_array();
        if (contains_value( c->state[1], new_string( key ), TRUE, FALSE )) return;
        array_add( c->state[1], new_string( key ) );
    }
    if (expand)
    {
        struct value *r = get_member( v, to_string( expand ) );
        if (!r)
            write_error( L"System.Management.Automation.PSArgumentException", L"InvalidArgument",
                         L"ExpandPropertyNotFound", v, L"Property \"%s\" cannot be found.", to_string( expand ) );
        else emit_all( c->out, r );
    }
    else emit( c, arg( c, L"Property" ) || arg( c, L"ExcludeProperty" ) ? select_properties( c, v ) : v );
}

static void item_select( struct call *c, struct value *v )
{
    struct value *first = arg( c, L"First" ), *skip = arg( c, L"Skip" );

    if (arg( c, L"ExcludeProperty" ) && !arg( c, L"Property" )) c->args[0] = new_string( L"*" );
    if (arg( c, L"Last" ) || arg( c, L"Index" ) || arg( c, L"SkipLast" ))
    {
        if (!c->state[0]) c->state[0] = new_array();
        array_add( c->state[0], v );
        return;
    }
    c->count++;
    if (skip && c->count <= to_int( skip )) return;
    if (first && c->count > to_int( first ) + (skip ? to_int( skip ) : 0)) return;
    emit_selected( c, v );
    if (first && c->count == to_int( first ) + (skip ? to_int( skip ) : 0) && !flag_arg( c, L"Wait" )) stop_pipeline( c );
}

static void cmd_select( struct call *c )
{
    struct value *all = c->state[0], *index = arg( c, L"Index" );
    unsigned int i, start, end;

    if (!c->has_input && arg( c, L"InputObject" )) item_select( c, arg( c, L"InputObject" ) );
    if (!(all = c->state[0])) return;
    if (index)
    {
        for (i = 0; i < all->count; i++)
            if (contains_value( index, new_int( i ), FALSE, FALSE )) emit_selected( c, item( all, i ) );
        return;
    }
    start = arg( c, L"Skip" ) ? min( to_int( arg( c, L"Skip" ) ), all->count ) : 0;
    end = all->count;
    if (arg( c, L"SkipLast" ))
        end = all->count > to_int( arg( c, L"SkipLast" ) ) ? all->count - to_int( arg( c, L"SkipLast" ) ) : 0;
    if (arg( c, L"Last" ))
    {
        unsigned int last = to_int( arg( c, L"Last" ) ), head = arg( c, L"First" ) ? to_int( arg( c, L"First" ) ) : 0;
        /* with -Last the skipped ones are at the end */
        if (start && !arg( c, L"First" )) { end -= min( start, end ); start = 0; }
        for (i = start; i < end && i < start + head; i++) emit_selected( c, item( all, i ) );
        start = max( i, end > last ? end - last : 0 );
    }
    for (i = start; i < end; i++) emit_selected( c, item( all, i ) );
}

struct sort_entry { struct value *v; struct value **keys; };

struct sort_comparison { struct value *a, *b; BOOL cs, compared; int order; };

static void compare_sort_keys( void *arg )
{
    struct sort_comparison *sc = arg;
    sc->compared = compare_scalars( sc->a, sc->b, sc->cs, FALSE, &sc->order );
}

/* an error of a comparison that Sort-Object's comparer catches (ObjectCommandComparer: InvalidCastException and
 * ArgumentException): LanguagePrimitives.Compare() raises them for values it can't convert to the first one's type
 * (here conversion errors, PSInvalidCastException inside a RuntimeException) and for one that isn't IComparable */
static BOOL is_comparison_failure( struct value *record )
{
    struct value *e = object_get( record, L"Exception" ), *inner, *id = object_get( record, L"FullyQualifiedErrorId" );
    const WCHAR *name = id ? to_string( id ) : L"";
    static const WCHAR *const ids[] = { L"NotIcomparable", L"ComparisonFailure", L"ConvertToFinalInvalidCastException" };
    unsigned int i;

    if (e && e->type == V_OBJECT)
    {
        if (derives_from( e->class_name, L"System.ArgumentException" ) ||
            derives_from( e->class_name, L"System.InvalidCastException" ))
            return TRUE;
        inner = object_get( e, L"InnerException" );
        if (same( e->class_name, runtime_exception ) && inner && inner->type == V_OBJECT &&
            derives_from( inner->class_name, L"System.InvalidCastException" ))
            return TRUE;
    }
    for (i = 0; i < ARRAY_SIZE(ids); i++)
    {
        size_t len = wcslen( ids[i] );
        if (!wcsncmp( name, ids[i], len ) && (!name[len] || name[len] == ',')) return TRUE;
    }
    return FALSE;
}

/* the order of two values as ObjectCommandComparer has it: LanguagePrimitives.Compare() of their BaseObjects, whose
 * numbers compare as Double.CompareTo() does (NaN first); values it can't compare are ordered by their text. The
 * BaseObject of every PSCustomObject is one object, equal to itself. */
static int compare_sort_values( struct value *a, struct value *b, BOOL cs )
{
    struct sort_comparison sc = { a, b, cs, FALSE, 0 };
    unsigned int errors = error_history->count;
    enum flow flow;

    if (a->type == V_OBJECT && b->type == V_OBJECT && same( a->class_name, custom_object ) &&
        same( b->class_name, custom_object ))
        return 0;
    /* two strings, or two numbers: a comparison that raises nothing */
    if ((a->type == V_STRING && b->type == V_STRING) ||
        ((a->type == V_INT || a->type == V_DOUBLE) && (b->type == V_INT || b->type == V_DOUBLE)))
    {
        compare_sort_keys( &sc );
        flow = FLOW_NONE;
    }
    else flow = protect( compare_sort_keys, &sc );
    /* hash tables, arrays, script blocks, types, COM objects: not IComparable, ordered only when they are one */
    if (flow == FLOW_NONE && sc.compared && sc.order &&
        (a->type == V_HASH || a->type == V_ARRAY || a->type == V_BLOCK || a->type == V_TYPE || a->type == V_COM))
        sc.compared = FALSE;
    if (flow == FLOW_ERROR && is_comparison_failure( unwinding.error ))
    {
        if (error_history->count > errors)
        {
            error_history->count--;
            memmove( error_history->items, error_history->items + 1, error_history->count * sizeof(*error_history->items) );
        }
    }
    else if (flow != FLOW_NONE) raise_flow( flow );
    else if (sc.compared) return sc.order;
    else if (as_number( a ) && as_number( b ) && a->type != V_STRING && b->type != V_STRING)
    {
        double x = to_double( a ), y = to_double( b );
        if (x != x || y != y) return (x == x) - (y == y);
    }
    return collate_text( to_string( a ), to_string( b ), !cs );
}

static int compare_entries( struct call *c, struct value *props, const struct sort_entry *a, const struct sort_entry *b )
{
    unsigned int i, count = max( list_count( props ), 1 );
    BOOL cs = flag_arg( c, L"CaseSensitive" );
    for (i = 0; i < count; i++)
    {
        struct value *p = list_count( props ) ? list_item( props, i ) : null;
        BOOL descending = flag_arg( c, L"Descending" );
        int order;
        if (p->type == V_HASH)
        {
            if (hash_get( p, L"Descending" )) descending = to_bool( hash_get( p, L"Descending" ) );
            if (hash_get( p, L"Ascending" )) descending = !to_bool( hash_get( p, L"Ascending" ) );
        }
        order = compare_sort_values( a->keys[i], b->keys[i], cs );
        if (order) return descending ? -order : order;
    }
    return 0;
}

static void cmd_sort( struct call *c )
{
    struct value *input = input_objects( c ), *props = arg( c, L"Property" );
    unsigned int count = input->count, keys = max( list_count( props ), 1 ), i, j, width;
    struct sort_entry *list = xalloc( count * sizeof(*list) + 1 ), *from = list, *to = xalloc( count * sizeof(*to) + 1 );

    for (i = 0; i < count; i++)
    {
        list[i].v = item( input, i );
        list[i].keys = xalloc( keys * sizeof(*list[i].keys) );
        for (j = 0; j < keys; j++)
            list[i].keys[j] = list_count( props ) ? calculated_value( list_item( props, j ), list[i].v ) : list[i].v;
    }
    for (width = 1; width < count; width *= 2)  /* a merge sort keeps the order of equal items */
    {
        struct sort_entry *swap;
        for (i = 0; i < count; i += width * 2)
        {
            unsigned int a = i, mid = min( i + width, count ), b = mid, end = min( i + width * 2, count ), out = i;
            while (a < mid || b < end)
                if (b >= end || (a < mid && compare_entries( c, props, &from[a], &from[b] ) <= 0)) to[out++] = from[a++];
                else to[out++] = from[b++];
        }
        swap = from;
        from = to;
        to = swap;
    }
    for (i = 0; i < count; i++)
        if (!i || !flag_arg( c, L"Unique" ) || compare_entries( c, props, &from[i - 1], &from[i] )) emit( c, from[i].v );
}

static void cmd_group( struct call *c )
{
    struct value *input = input_objects( c ), *props = arg( c, L"Property" ), *groups = new_hash( TRUE );
    unsigned int i, j;

    for (i = 0; i < input->count; i++)
    {
        struct value *v = item( input, i ), *key, *group;
        struct text name = { NULL };
        for (j = 0; j < list_count( props ); j++)
            text_add( &name, format( j ? L", %s" : L"%s", to_string( calculated_value( list_item( props, j ), v ) ) ) );
        key = list_count( props ) == 1 && flag_arg( c, L"AsHashTable" ) && !flag_arg( c, L"AsString" ) ?
            calculated_value( list_item( props, 0 ), v ) :
              new_string( list_count( props ) ? text_get( &name ) : to_string( v ) );
        if (!(group = hash_find( groups, key ) ? hash_find( groups, key )->value : NULL))
            hash_set( groups, key, group = new_list( L"System.Collections.ObjectModel.Collection`1" ) );
        array_add( group, v );
    }
    if (flag_arg( c, L"AsHashTable" )) { groups->ordered = FALSE; emit( c, groups ); return; }
    for (i = 0; i < groups->hash_count; i++)
    {
        struct value *g = new_object( flag_arg( c, L"NoElement" ) ? L"Microsoft.PowerShell.Commands.GroupInfoNoElement" :
                                      L"Microsoft.PowerShell.Commands.GroupInfo" );
        struct value *values = new_array();
        array_add( values, groups->entries[i].key );
        object_set( g, L"Values", values );
        object_set( g, L"Count", new_int( groups->entries[i].value->count ) );
        object_set( g, L"Group", flag_arg( c, L"NoElement" ) ? new_array() : groups->entries[i].value );
        object_set( g, L"Name", new_string( to_string( groups->entries[i].key ) ) );
        emit( c, g );
    }
}

static void cmd_measure( struct call *c )
{
    struct value *input = input_objects( c ), *props = arg( c, L"Property" ), *obj;
    unsigned int i, j, count = 0;

    if (flag_arg( c, L"Line" ) || flag_arg( c, L"Word" ) || flag_arg( c, L"Character" ))
    {
        LONGLONG lines = 0, words = 0, characters = 0;
        for (i = 0; i < input->count; i++)
        {
            WCHAR *s = to_string( item( input, i ) );
            lines++;
            characters += wcslen( s );
            while (*s) { while (iswspace( *s )) s++; if (*s) words++; while (*s && !iswspace( *s )) s++; }
        }
        obj = new_object( L"Microsoft.PowerShell.Commands.TextMeasureInfo" );
        object_set( obj, L"Lines", flag_arg( c, L"Line" ) ? new_int( lines ) : null );
        object_set( obj, L"Words", flag_arg( c, L"Word" ) ? new_int( words ) : null );
        object_set( obj, L"Characters", flag_arg( c, L"Character" ) ? new_int( characters ) : null );
        object_set( obj, L"Property", null );
        emit( c, obj );
        return;
    }
    for (j = 0; j < max( list_count( props ), 1 ); j++)
    {
        struct value *p = list_count( props ) ? list_item( props, j ) : NULL;
        BOOL numbers = flag_arg( c, L"Sum" ) || flag_arg( c, L"Average" );
        double sum = 0, hi = 0, lo = 0;
        for (i = count = 0; i < input->count; i++)
        {
            struct value *v = p ? get_member( item( input, i ), to_string( p ) ) : item( input, i );
            double d;
            if (!v || v->type == V_NULL) continue;
            if (!as_number( v ))
            {
                if (numbers)
                    write_error( L"System.Management.Automation.PSInvalidCastException", L"InvalidType",
                                 L"NonNumericInputObject", v, L"Input object \"%s\" is not numeric.", to_string( v ) );
                else count++;
                continue;
            }
            d = to_double( v );
            sum += d;
            if (!count || d > hi) hi = d;
            if (!count || d < lo) lo = d;
            count++;
        }
        obj = new_object( L"Microsoft.PowerShell.Commands.GenericMeasureInfo" );
        object_set( obj, L"Count", new_int( count ) );
        object_set( obj, L"Average", flag_arg( c, L"Average" ) && count ? new_double( sum / count ) : null );
        object_set( obj, L"Sum", flag_arg( c, L"Sum" ) && count ? new_double( sum ) : null );
        object_set( obj, L"Maximum", flag_arg( c, L"Maximum" ) && count ? new_double( hi ) : null );
        object_set( obj, L"Minimum", flag_arg( c, L"Minimum" ) && count ? new_double( lo ) : null );
        object_set( obj, L"Property", p ? p : null );
        emit( c, obj );
    }
}

static void cmd_unique( struct call *c )
{
    struct value *input = input_objects( c );
    unsigned int i;
    for (i = 0; i < input->count; i++)
        if (!i || !equal_values( item( input, i - 1 ), item( input, i ), TRUE )) emit( c, item( input, i ) );
}

static void cmd_new_object( struct call *c )
{
    struct value *com = arg( c, L"ComObject" ), *props = arg( c, L"Property" ), *list = arg( c, L"ArgumentList" ), **args,
        *v;
    const WCHAR *type;
    unsigned int i;

    if (com) v = new_com_object( to_string( com ) );
    else
    {
        if (!arg( c, L"TypeName" ))
            throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                         L"Cannot process command because of one or more missing mandatory parameters: TypeName." );
        type = find_type( string_arg( c, L"TypeName" ) );
        args = xalloc( (list_count( list ) + 1) * sizeof(*args) );
        for (i = 0; i < list_count( list ); i++) args[i] = list_item( list, i );
        method_name = L".ctor";
        method_argc = i;
        if (!type)
        {
            FIXME( "type %s is not known\n", debugstr_w(string_arg( c, L"TypeName" )) );
            throw_error( L"System.Management.Automation.PSArgumentException", L"InvalidType", L"TypeNotFound", null,
                         L"Cannot find type [%s]: verify that the assembly containing this type is loaded.",
                         string_arg( c, L"TypeName" ) );
        }
        if (!(v = new_net_object( type, args, i )))
            throw_error( L"System.Management.Automation.PSArgumentException", L"InvalidOperation",
                         L"CannotFindAppropriateCtor", null,
                         L"A constructor was not found. Cannot find an appropriate constructor for type %s.", type );
    }
    for (i = 0; props && props->type == V_HASH && i < props->hash_count; i++)
    {
        WCHAR *name = to_string( props->entries[i].key );
        if (v->type == V_OBJECT && same( v->class_name, custom_object )) object_set( v, name, props->entries[i].value );
        else set_member( v, name, props->entries[i].value );
    }
    emit( c, v );
}

static void cmd_add_member( struct call *c )
{
    struct value *input = input_objects( c ), *members = arg( c, L"NotePropertyMembers" ),
        *type = arg( c, L"MemberType" ), *name = arg( c, L"Name" ), *value = arg( c, L"Value" );
    unsigned int i, j;

    if (arg( c, L"NotePropertyName" ))
    {
        name = arg( c, L"NotePropertyName" );
        value = arg( c, L"NotePropertyValue" );
        type = new_string( L"NoteProperty" );
    }
    if (type && type->type == V_HASH) { members = type; type = NULL; }
    else if (type && !one_of( to_string( type ), L"NoteProperty|ScriptProperty|ScriptMethod|AliasProperty|MemberSet|"
                                                 L"PropertySet|CodeProperty|Property" ))
    {
        value = name;       /* Add-Member name value */
        name = type;
        type = NULL;
    }
    for (i = 0; i < input->count; i++)
    {
        struct value *v = item( input, i );
        if (v->type == V_HASH && !members && name)
        {
            hash_set( v, name, value ? value : null );
            if (flag_arg( c, L"PassThru" )) emit( c, v );
            continue;
        }
        if (v->type == V_OBJECT)
        {
            for (j = 0; members && members->type == V_HASH && j < members->hash_count; j++)
                object_set( v, to_string( members->entries[j].key ), members->entries[j].value );
            if (name)
            {
                struct property *old = find_property( v, to_string( name ) );
                WCHAR *kind = type ? to_string( type ) : xstrdup( L"NoteProperty" );
                if (old && !flag_arg( c, L"Force" ))
                    write_error( L"System.InvalidOperationException", L"InvalidOperation", L"MemberAlreadyExists", v,
                                 L"Cannot add a member with the name \"%s\" because a member with that name already "
                                 L"exists. To overwrite the member anyway, add the Force parameter to your "
                                 L"command.", to_string( name ) );
                else
                {
                    object_set( v, xstrdup( to_string( name ) ), same( kind, L"AliasProperty" ) ?
                                member_of( v, to_string( value ) ) : value ? value : null );
                    find_property( v, to_string( name ) )->kind = same( kind, L"ScriptProperty" ) ? P_GETTER :
                        same( kind, L"ScriptMethod" ) ? P_METHOD : P_NOTE;
                }
            }
            if (arg( c, L"TypeName" )) v->class_name = string_arg( c, L"TypeName" );
        }
        if (flag_arg( c, L"PassThru" ) || arg( c, L"TypeName" )) if (flag_arg( c, L"PassThru" )) emit( c, v );
    }
}

static void cmd_get_member( struct call *c )
{
    struct value *input = input_objects( c ), *names = arg( c, L"Name" ), *kinds = arg( c, L"MemberType" ),
        *seen = new_array();
    unsigned int i, j;

    if (!input->count)
        throw_error( L"System.InvalidOperationException", L"CloseError", L"NoObjectInGetMember", null,
                     L"You must specify an object for the Get-Member cmdlet." );
    for (i = 0; i < input->count; i++)
    {
        struct value *v = item( input, i ), *list, *type = new_string( type_name( v ) );
        if (v->type == V_NULL || contains_value( seen, type, FALSE, FALSE )) continue;
        array_add( seen, type );
        list = object_get( ps_object( v ), L"Properties" );
        for (j = 0; j < list->count; j++)
        {
            struct value *p = item( list, j ), *m = new_object( L"Microsoft.PowerShell.Commands.MemberDefinition" );
            const WCHAR *type_text;
            WCHAR *kind = to_string( object_get( p, L"MemberType" ) ), *name = to_string( object_get( p, L"Name" ) );
            if (names && !matches_any( names, name )) continue;
            if (kinds && !matches_any( kinds, kind ) && !matches_any( kinds, L"Properties" ) &&
                !matches_any( kinds, L"All" ))
                continue;
            object_set( m, L"TypeName", type );
            object_set( m, L"Name", new_string( name ) );
            object_set( m, L"MemberType", new_string( kind ) );
            type_text = type_alias( to_string( object_get( p, L"TypeNameOfValue" ) ) );
            object_set( m, L"Definition", new_string( same( kind, L"NoteProperty" ) ?
                        format( L"%s %s=%s", type_text, name, to_string( object_get( p, L"Value" ) ) ) :
                        format( is_script_instance( v ) ? L"%s %s {get;set;}" : L"%s %s {get;}", type_text, name ) ) );
            emit( c, m );
        }
    }
}

static void cmd_select_string( struct call *c )
{
    struct value *patterns = arg( c, L"Pattern" ), *paths = arg( c, L"Path" ) || arg( c, L"LiteralPath" ) ?
        target_paths( c, FALSE ) : NULL;
    BOOL simple = flag_arg( c, L"SimpleMatch" ), cs = flag_arg( c, L"CaseSensitive" );
    unsigned int i, j, k;

    if (!paths && c->input->count && item( c->input, 0 )->type == V_OBJECT && get_member( item( c->input, 0 ), L"PSPath" ))
        paths = target_paths( c, FALSE );
    for (i = 0; i < (paths ? paths->count : 1); i++)
    {
        struct value *lines = paths ? read_lines( item( paths, i )->s ) : input_objects( c );
        for (j = 0; j < lines->count; j++)
        {
            WCHAR *line = to_string( item( lines, j ) );
            struct value *matches = new_array(), *m;
            BOOL found = FALSE;
            for (k = 0; k < list_count( patterns ) && !found; k++)
            {
                WCHAR *pattern = to_string( list_item( patterns, k ) );
                if (simple) found = find_text( line, pattern, 0, !cs ) >= 0;
                else
                {
                    const struct regex *re = regex_compile( pattern, cs ? 0 : RE_ICASE );
                    int *regs = regex_exec( re, line, wcslen( line ), 0 );
                    if (!regs) continue;
                    found = TRUE;
                    if (flag_arg( c, L"AllMatches" )) matches = regex_matches( re, line );
                    else array_add( matches, new_match( re, line, regs ) );
                }
            }
            if (found == flag_arg( c, L"NotMatch" )) continue;
            if (flag_arg( c, L"Quiet" )) { emit( c, new_bool( TRUE ) ); return; }
            m = new_object( L"Microsoft.PowerShell.Commands.MatchInfo" );
            object_set( m, L"IgnoreCase", new_bool( !cs ) );
            object_set( m, L"LineNumber", new_int( j + 1 ) );
            object_set( m, L"Line", new_string( line ) );
            object_set( m, L"Filename", new_string( paths ? path_name( item( paths, i )->s ) : L"InputStream" ) );
            object_set( m, L"Path", new_string( paths ? item( paths, i )->s : L"InputStream" ) );
            object_set( m, L"Pattern", list_item( patterns, 0 ) );
            object_set( m, L"Matches", matches );
            m->obj->text = paths ? format( L"%s:%u:%s", item( paths, i )->s, j + 1, line ) : line;
            emit( c, m );
            if (flag_arg( c, L"List" )) break;
        }
    }
    if (flag_arg( c, L"Quiet" )) emit( c, new_bool( FALSE ) );
}

/* JSON, laid out as Windows PowerShell does: what is in a bracket is indented four columns from it */

static void json_string( struct text *t, const WCHAR *s )
{
    text_char( t, '"' );
    for (; *s; s++)
    {
        if (*s == '"' || *s == '\\') { text_char( t, '\\' ); text_char( t, *s ); }
        else if (*s == '\n') text_add( t, L"\\n" );
        else if (*s == '\r') text_add( t, L"\\r" );
        else if (*s == '\t') text_add( t, L"\\t" );
        else if (*s == '\b') text_add( t, L"\\b" );
        else if (*s == '\f') text_add( t, L"\\f" );
        else if (*s < 32 || wcschr( L"<>&'", *s )) text_add( t, format( L"\\u%04x", *s ) );
        else text_char( t, *s );
    }
    text_char( t, '"' );
}

static void json_value( struct text *t, struct value *v, int column, int depth, BOOL compress )
{
    struct value *names = NULL;
    BOOL array = v->type == V_ARRAY;
    unsigned int i, count;

    switch (v->type)
    {
    case V_NULL: text_add( t, L"null" ); return;
    case V_BOOL: text_add( t, v->i ? L"true" : L"false" ); return;
    case V_INT: text_add( t, format( L"%I64d", v->i ) ); return;
    case V_DOUBLE:
    {
        WCHAR *s = double_to_string( v );
        text_add( t, s );
        if (!wcspbrk( s, L".EN" ) && fabs( v->d ) < 1e15) text_add( t, L".0" );
        return;
    }
    case V_DATE: text_add( t, format( L"\"\\/Date(%I64d)\\/\"",
                                      ((v->kind == D_UTC ? v->i : local_to_utc( v->i )) - UNIX_EPOCH) / 10000 ) ); return;
    case V_ARRAY: case V_HASH: break;
    /* fall through */
    case V_OBJECT: if (same( v->class_name, custom_object ) || starts_with( v->class_name, L"Selected." ) ||
                       !v->obj->text) break;
    default: json_string( t, to_string( v ) ); return;
    }
    if (depth < 0) { json_string( t, array ? join_values( v, L" " ) : to_string( v ) ); return; }
    if (v->type == V_OBJECT) names = property_names( v );
    count = array ? v->count : names ? names->count : v->hash_count;
    text_char( t, array ? '[' : '{' );
    if (!compress) text_add( t, L"\r\n" );
    for (i = 0; i < count; i++)
    {
        int at = column + 4;
        struct value *one;
        if (!compress) text_pad( t, at );
        if (array) one = item( v, i );
        else
        {
            size_t before = t->len;
            WCHAR *name = names ? item( names, i )->s : to_string( v->entries[i].key );
            json_string( t, name );
            text_add( t, compress ? L":" : L":  " );
            one = names ? member_quietly( v, name ) : v->entries[i].value;
            at += t->len - before;
        }
        json_value( t, one, at, depth - 1, compress );
        if (i + 1 < count) text_char( t, ',' );
        if (!compress) text_add( t, L"\r\n" );
    }
    if (!compress) { if (!count) text_add( t, L"\r\n" ); text_pad( t, column ); }
    text_char( t, array ? ']' : '}' );
}

static void cmd_convert_to_json( struct call *c )
{
    struct value *input = arg( c, L"InputObject" ) && !c->input->count ? arg( c, L"InputObject" ) : unwrap( c->input );
    struct text t = { NULL };
    json_value( &t, input, 0, arg( c, L"Depth" ) ? to_int( arg( c, L"Depth" ) ) : 2, flag_arg( c, L"Compress" ) );
    emit( c, new_string( text_get( &t ) ) );
}

static void DECLSPEC_NORETURN json_error( const WCHAR *at )
{
    throw_error( L"System.ArgumentException", L"NotSpecified", L"System.ArgumentException", null,
                 L"Invalid JSON primitive: %.*s.", (int)wcscspn( at, L" ,}]\r\n" ), at );
}

static struct value *parse_json( const WCHAR **p )
{
    const WCHAR *s = *p, *end;
    struct value *v;

    while (iswspace( *s )) s++;
    if (*s == '{' || *s == '[')
    {
        WCHAR close = *s == '{' ? '}' : ']';
        v = close == '}' ? new_object( custom_object ) : new_array();
        s++;
        for (;;)
        {
            struct value *key = NULL, *one;
            while (iswspace( *s )) s++;
            if (*s == close) break;
            if (!*s) json_error( s );
            if (close == '}')
            {
                if (*s != '"' && *s != '\'') json_error( s );
                key = parse_json( &s );
                while (iswspace( *s )) s++;
                if (*s++ != ':') json_error( s - 1 );
            }
            one = parse_json( &s );
            if (key) object_set( v, key->s, one ); else array_add( v, one );
            while (iswspace( *s )) s++;
            if (*s == ',') s++;
            else if (*s != close) json_error( s );
        }
        *p = s + 1;
        return v;
    }
    if (*s == '"' || *s == '\'')
    {
        struct text t = { NULL };
        WCHAR quote = *s++;
        for (; *s != quote; s++)
        {
            if (!*s) json_error( *p );
            if (*s != '\\') { text_char( &t, *s ); continue; }
            s++;
            if (*s == 'u')
            {
                text_char( &t, wcstol( xstrndup( s + 1, 4 ), NULL, 16 ) );
                s += 4;
            }
            else
                text_char( &t, *s == 'n' ? '\n' : *s == 'r' ? '\r' : *s == 't' ? '\t' : *s == 'b' ? '\b' : *s == 'f' ?
                           '\f' : *s );
        }
        *p = s + 1;
        if (t.len > 8 && starts_with( t.s, L"/Date(" ))
            return new_date( UNIX_EPOCH + _wcstoi64( t.s + 6, NULL, 10 ) * 10000, D_UTC );
        return new_string( text_get( &t ) );
    }
    if (iswdigit( *s ) || *s == '-')
    {
        v = parse_number( s, &end );
        if (!v) json_error( s );
        if (v->type == V_DOUBLE && !wcspbrk( xstrndup( s, end - s ), L"eE" )) v->kind = F_DECIMAL;
        *p = end;
        return v;
    }
    if (starts_with( s, L"true" )) { *p = s + 4; return new_bool( TRUE ); }
    if (starts_with( s, L"false" )) { *p = s + 5; return new_bool( FALSE ); }
    if (starts_with( s, L"null" )) { *p = s + 4; return null; }
    json_error( s );
}

static struct value *convert_json( const WCHAR *s )
{
    struct value *v = parse_json( &s );
    while (iswspace( *s )) s++;
    if (*s) json_error( s );
    return v;
}

static void cmd_convert_from_json( struct call *c )
{
    emit( c, convert_json( join_values( input_objects( c ), L"\r\n" ) ) );
}

static void cmd_string_data( struct call *c )
{
    struct value *input = arg( c, L"StringData" ), *hash = new_hash( FALSE );
    WCHAR *s = to_string( input ? input : unwrap( c->input ) );

    if (!input) s = join_values( c->input, L"\n" );
    while (*s)
    {
        WCHAR *end = s + wcscspn( s, L"\r\n" ), *line = trimmed( s, end ), *equals = wcschr( line, '=' );
        s = end + wcsspn( end, L"\r\n" );
        if (*line == '#' || !equals) continue;
        hash_set( hash, new_string( trimmed( line, equals ) ),
                  new_string( replace_text( trimmed( equals + 1, line + wcslen( line ) ), L"\\\\", L"\\" ) ) );
    }
    emit( c, hash );
}

/* output */

static void cmd_write_output( struct call *c )
{
    struct value *v = arg( c, L"InputObject" );
    unsigned int i;
    for (i = 0; i < c->input->count; i++) emit( c, item( c->input, i ) );
    if (!v || c->input->count) return;
    if (v->type == V_ARRAY && v->count == 1) v = item( v, 0 );  /* one argument */
    if (v->type == V_NULL) { emit( c, v ); return; }
    if (flag_arg( c, L"NoEnumerate" )) emit( c, v );
    else for (i = 0; i < list_count( v ); i++) emit( c, list_item( v, i ) );
}

static WCHAR *host_text( struct value *v, const WCHAR *separator )
{
    struct text t = { NULL };
    unsigned int i;
    if (v->type != V_ARRAY) return v->type == V_DATE ? format_date( v, L"G" ) : to_string( v );
    for (i = 0; i < v->count; i++)
    {
        if (i) text_add( &t, separator );
        text_add( &t, host_text( item( v, i ), separator ) );
    }
    return text_get( &t );
}

/* writes text of the streams 3...6 where the stream goes */
static void write_stream( int stream, const WCHAR *text )
{
    if (ctx.streams[stream]) ctx.streams[stream]->write( ctx.streams[stream], new_string( text ) );
    else { host_flush_tables(); host_write( text ); }
}

static void cmd_write_host( struct call *c )
{
    struct value *v = arg( c, L"Object" ), *separator = arg( c, L"Separator" );
    const WCHAR *between = separator ? to_string( separator ) : L" ";
    struct text t = { NULL };

    if (!v || c->input->count) v = c->input;
    if (v == c->input) text_add( &t, host_text( v, c->input->count ? L"\r\n" : L"" ) );
    else text_add( &t, host_text( v, between ) );
    if (!flag_arg( c, L"NoNewline" ) && !ctx.streams[6]) text_add( &t, L"\r\n" );
    write_stream( 6, text_get( &t ) );
}

static void cmd_write_message( struct call *c )
{
    static const struct { const WCHAR *name, *prefix, *preference; int stream; } kinds[] =
    {
        { L"Write-Warning", L"WARNING: ", L"WarningPreference", 3 },
        { L"Write-Verbose", L"VERBOSE: ", L"VerbosePreference", 4 },
        { L"Write-Debug", L"DEBUG: ", L"DebugPreference", 5 },
        { L"Write-Information", L"", L"InformationPreference", 6 },
    };
    struct value *v = arg( c, L"Message" );
    unsigned int i;
    WCHAR *preference, *text;

    for (i = 0; !same( c->cmdlet->name, kinds[i].name ); i++) ;
    preference = to_string( get_variable( kinds[i].preference ) );
    if ((i == 1 && flag_arg( c, L"Verbose" )) || (i == 2 && flag_arg( c, L"Debug" ))) preference = xstrdup( L"Continue" );
    text = to_string( v ? v : unwrap( c->input ) );
    if (one_of( preference, L"SilentlyContinue|Ignore" ) && !(i == 3 && ctx.streams[6])) return;
    write_stream( kinds[i].stream, ctx.streams[kinds[i].stream] ? text : format( L"%s%s\r\n", kinds[i].prefix, text ) );
    if (same( preference, L"Stop" ))
        throw_error( L"System.Management.Automation.ActionPreferenceStopException", L"OperationStopped",
                     L"ActionPreferenceStop", null,
                     L"The running command stopped because the preference variable \"%s\" or common parameter is set "
                     L"to Stop: %s", kinds[i].preference, text );
}

static void cmd_write_error( struct call *c )
{
    struct value *record = arg( c, L"ErrorRecord" ), *exception = arg( c, L"Exception" ), *message = arg( c, L"Message" ),
        *invocation, *command, *info;
    WCHAR *category = string_arg( c, L"Category" ), *id = string_arg( c, L"ErrorId" );

    if (!message && !exception && !record) message = unwrap( c->input );
    if (message && message->type == V_OBJECT && same( message->class_name, L"System.Management.Automation.ErrorRecord" ))
        record = message;
    if (!record)
    {
        if (!exception)
            exception = new_exception( L"Microsoft.PowerShell.Commands.WriteErrorException", to_string( message ), NULL );
        record = new_error( exception, category ? category : L"NotSpecified", id ? id :
                            L"Microsoft.PowerShell.Commands.WriteErrorException",
                            arg( c, L"TargetObject" ) ? arg( c, L"TargetObject" ) : null );
        object_set( record, L"FullyQualifiedErrorId",
                    new_string( id ? id : L"Microsoft.PowerShell.Commands.WriteErrorException" ) );
        /* shown as an error of the function or script that writes it */
        invocation = get_variable( L"MyInvocation" );
        command = member_of( member_of( invocation, L"MyCommand" ), L"Name" );
        info = object_get( record, L"InvocationInfo" );
        if (to_bool( command ))
        {
            object_set( info, L"WriteError", command );
            object_set( info, L"PositionMessage", member_of( invocation, L"PositionMessage" ) );
            object_set( record, L"FullyQualifiedErrorId",
                        new_string( format( L"%s,%s", to_string( object_get( record, L"FullyQualifiedErrorId" ) ),
                                            to_string( command ) ) ) );
        }
        else
        {
            object_set( info, L"WriteError",
                        new_string( c->node ? xstrndup( c->node->start, c->node->end - c->node->start ) : L"" ) );
            object_set( info, L"PositionMessage", new_string( L"" ) );
        }
    }
    report_error( record );
}

static void cmd_nothing( struct call *c ) {}
static void item_nothing( struct call *c, struct value *v ) {}

static void cmd_out_host( struct call *c )
{
    struct value *input = input_objects( c );
    unsigned int i;
    for (i = 0; i < input->count; i++) host_sink.write( &host_sink, item( input, i ) );
}

static void cmd_out_string( struct call *c )
{
    int width = arg( c, L"Width" ) ? to_int( arg( c, L"Width" ) ) : output_width();
    WCHAR *text = objects_to_text( input_objects( c ), width );
    if (flag_arg( c, L"Stream" )) emit_lines( c->out, text );
    else emit( c, new_string( text ) );
}

static void cmd_format( struct call *c )
{
    struct formatter f = { NULL };
    struct value *input = input_objects( c ), *props = arg( c, L"Property" ), *lines = new_object( format_class ),
        *rows = new_array(), *text = new_array();
    BOOL list = same( c->cmdlet->name, L"Format-List" ), wide = same( c->cmdlet->name, L"Format-Wide" );
    WCHAR *group = string_arg( c, L"GroupBy" ), *all;
    struct array_sink sink = { { array_sink_write }, NULL };
    unsigned int i, j;
    const struct view *view;

    for (i = 0; i < input->count; i++)  /* a hash table shows as its entries */
    {
        struct value *v = item( input, i );
        if (v->type == V_HASH) for (j = 0; j < v->hash_count; j++) array_add( rows, hash_entry( v, j ) );
        else if (v->type != V_NULL) array_add( rows, v );
    }
    if (!rows->count) return;
    f.line = text_line;
    f.width = output_width();
    if (wide && !props) props = new_string( get_member( item( rows, 0 ), L"Name" ) ? L"Name" : L"Length" );
    if (list || (!props && item( rows, 0 )->type != V_OBJECT && item( rows, 0 )->type != V_SPAN))
    {
        for (i = 0; i < rows->count; i++)
        {
            struct value *v = item( rows, i );
            if (v->type != V_OBJECT && v->type != V_SPAN && !props) { format_object( &f, v ); continue; }
            if (f.shape != SHAPE_LIST) start_shape( &f, SHAPE_LIST, L"" );
            write_list( &f, v, props ? props : displayed_properties( v ) );
        }
    }
    else
    {
        start_shape( &f, SHAPE_TABLE, L"" );
        view = props ? NULL : find_view( type_name( item( rows, 0 ) ) );
        if (view)
        {
            view_columns( &f, view );
            f.group_property = view->group_property;
            f.group_label = view->group_label;
            if (flag_arg( c, L"AutoSize" )) for (i = 0; i < f.column_count; i++) f.columns[i].width = 0;
        }
        else add_columns( &f, props ? props : displayed_properties( item( rows, 0 ) ), item( rows, 0 ) );
        if (group)
        {
            f.group_property = group;
            f.group_label = format( L"   %s: ", group );
        }
        f.hide_header = flag_arg( c, L"HideTableHeaders" ) || wide;
        f.wrap = flag_arg( c, L"Wrap" );
        for (i = 0; f.column_count && i < rows->count; i++) add_row( &f, item( rows, i ) );
    }
    end_shape( &f );
    all = text_get( &f.text );
    sink.array = text;
    emit_lines( &sink.sink, all );
    object_set( lines, L"Lines", text );
    emit( c, lines );
}

/* the system */

/* a WQL filter of the form "Name = 'x'" / "Name LIKE 'x%'" / "ProcessId = 12", with AND/OR */
static BOOL wql_match( struct value *obj, const WCHAR *filter )
{
    WCHAR prop[64], value[MAX_PATH * 2];
    const WCHAR *p = filter;
    BOOL result = TRUE, have = FALSE, use_or = FALSE;

    while (*p)
    {
        unsigned int len = 0;
        BOOL like = FALSE, ne = FALSE, match;
        struct value *v;

        while (iswspace( *p )) p++;
        if (!*p) break;
        while (is_name_char( *p ) && len < ARRAY_SIZE(prop) - 1) prop[len++] = *p++;
        prop[len] = 0;
        while (iswspace( *p )) p++;
        if (!wcsnicmp( p, L"like", 4 )) { like = TRUE; p += 4; }
        else if (p[0] == '<' && p[1] == '>') { ne = TRUE; p += 2; }
        else if (p[0] == '!' && p[1] == '=') { ne = TRUE; p += 2; }
        else if (*p == '=') p++;
        else return FALSE;
        while (iswspace( *p )) p++;
        len = 0;
        if (*p == '\'' || *p == '"')
        {
            WCHAR q = *p++;
            while (*p && *p != q && len < ARRAY_SIZE(value) - 1)
            {
                if (*p == '\\' && p[1]) p++;
                value[len++] = *p++;
            }
            if (*p) p++;
        }
        else while (*p && !iswspace( *p ) && len < ARRAY_SIZE(value) - 1) value[len++] = *p++;
        value[len] = 0;

        v = object_get( obj, prop );
        if (!v) match = FALSE;
        else if (like)
        {
            WCHAR pattern[ARRAY_SIZE(value)], *q;
            wcscpy( pattern, value );
            for (q = pattern; *q; q++) if (*q == '%') *q = '*'; else if (*q == '_') *q = '?';
            match = wildcard_match( pattern, to_string( v ), FALSE );
        }
        else match = !wcsicmp( to_string( v ), value );
        if (ne) match = !match;

        result = !have ? match : use_or ? (result || match) : (result && match);
        have = TRUE;
        while (iswspace( *p )) p++;
        if (!wcsnicmp( p, L"and", 3 ) && iswspace( p[3] )) { use_or = FALSE; p += 3; }
        else if (!wcsnicmp( p, L"or", 2 ) && iswspace( p[2] )) { use_or = TRUE; p += 2; }
        else if (*p) return FALSE;
    }
    return result;
}

/* a WMI date such as 20261202083000.000000+060 */
static struct value *wmi_date( const WCHAR *s )
{
    int f[6], i;
    const WCHAR *p = s;
    if (wcslen( s ) != 25) return new_string( s );
    for (i = 0; i < 6; i++) if (!parse_int( &p, i ? 2 : 4, i ? 2 : 4, &f[i] )) return new_string( s );
    return new_date( make_ticks( f[0], max( f[1], 1 ), max( f[2], 1 ), f[3], f[4], f[5] ), D_LOCAL );
}

/* runs a query against the WMI service */
static struct value *wmi_query( struct call *c, const WCHAR *space, const WCHAR *query, const WCHAR *class_name )
{
    BOOL cim = same( c->cmdlet->name, L"Get-CimInstance" );
    IEnumWbemClassObject *list = NULL;
    struct value *out = new_array();
    IWbemServices *services = NULL;
    IWbemLocator *locator = NULL;
    BSTR str, language;
    HRESULT hr;

    init_com();
    hr = CoCreateInstance( &CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER, &IID_IWbemLocator, (void **)&locator );
    if (SUCCEEDED(hr))
    {
        str = SysAllocString( space );
        hr = IWbemLocator_ConnectServer( locator, str, NULL, NULL, NULL, 0, NULL, NULL, &services );
        SysFreeString( str );
        IWbemLocator_Release( locator );
    }
    if (SUCCEEDED(hr))
    {
        str = SysAllocString( query );
        language = SysAllocString( L"WQL" );
        hr = IWbemServices_ExecQuery( services, language, str, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                      NULL, &list );
        SysFreeString( str );
        SysFreeString( language );
    }
    while (SUCCEEDED(hr))
    {
        IWbemClassObject *row = NULL;
        struct value *obj;
        ULONG count = 0;
        BSTR name;
        VARIANT var;
        CIMTYPE type;

        hr = IEnumWbemClassObject_Next( list, WBEM_INFINITE, 1, &row, &count );
        if (hr != S_OK || !count) break;
        obj = new_object( class_name );
        IWbemClassObject_BeginEnumeration( row, WBEM_FLAG_NONSYSTEM_ONLY );
        while (IWbemClassObject_Next( row, 0, &name, &var, &type, NULL ) == S_OK)
        {
            struct value *v = variant_to_value( &var );
            if (type == CIM_DATETIME && cim && v->type == V_STRING) v = wmi_date( v->s );
            if ((type == CIM_UINT64 || type == CIM_SINT64) && v->type == V_STRING)
                v = convert_int( v, type == CIM_UINT64 ? I_UINT64 : I_INT64 );
            object_set( obj, xstrdup( name ), v );
            SysFreeString( name );
        }
        IWbemClassObject_EndEnumeration( row );
        IWbemClassObject_Release( row );
        array_add( out, obj );
    }
    if (list) IEnumWbemClassObject_Release( list );
    if (services) IWbemServices_Release( services );
    if (FAILED(hr))
    {
        if (cim)
            write_error( L"Microsoft.Management.Infrastructure.CimException", L"ObjectNotFound", L"HRESULT 0x80041010",
                         new_string( space ), L"Invalid class " );
        else
            write_error( L"System.Management.ManagementException", L"InvalidType", L"GetWMIManagementException", null,
                         L"Invalid class \"%s\"", class_name );
    }
    return out;
}

static void cmd_get_cim_instance( struct call *c )
{
    BOOL cim = same( c->cmdlet->name, L"Get-CimInstance" );
    WCHAR *class_name = string_arg( c, L"ClassName" ), *filter = string_arg( c, L"Filter" ),
        *query = string_arg( c, L"Query" ), *space = string_arg( c, L"Namespace" );
    struct value *all, *props = arg( c, L"Property" );
    unsigned int i;

    if (query && !class_name)
    {
        const struct regex *re = regex_compile( L"\\bfrom\\s+(\\w+)(?:\\s+where\\s+(.*))?$", RE_ICASE );
        int *regs = regex_exec( re, query, wcslen( query ), 0 );
        if (regs)
        {
            class_name = xstrndup( query + regs[2], regs[3] - regs[2] );
            if (regs[4] >= 0) filter = xstrndup( query + regs[4], regs[5] - regs[4] );
        }
    }
    if (!class_name)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: ClassName." );
    if (same( class_name, L"Win32_Process" ))
    {
        all = list_processes( TRUE );
        for (i = 0; i < all->count; i++) if (!filter || wql_match( item( all, i ), filter )) emit( c, item( all, i ) );
        return;
    }
    if (!query)
    {
        struct text t = { NULL };
        text_add( &t, L"SELECT " );
        if (props && !cim) text_add( &t, join_values( props, L"," ) ); else text_char( &t, '*' );
        text_add( &t, format( filter ? L" FROM %s WHERE %s" : L" FROM %s", class_name, filter ) );
        query = t.s;
    }
    all = wmi_query( c, space ? space : L"ROOT\\CIMV2", query, class_name );
    for (i = 0; i < all->count; i++) emit( c, item( all, i ) );
}

static void cmd_get_process( struct call *c )
{
    struct value *name = arg( c, L"Name" ), *id = arg( c, L"Id" ), *all = list_processes( FALSE ), *list,
        *input = arg( c, L"InputObject" );
    unsigned int i, j;

    if (!input && c->input->count) { if (item( c->input, 0 )->type == V_OBJECT) input = c->input; else name = c->input; }
    if (input) { for (i = 0; i < list_count( input ); i++) emit( c, list_item( input, i ) ); return; }
    list = name ? name : id;
    if (!list) { for (i = 0; i < all->count; i++) emit( c, item( all, i ) ); return; }
    for (j = 0; j < list_count( list ); j++)
    {
        struct value *want = list_item( list, j );
        BOOL found = FALSE;
        for (i = 0; i < all->count; i++)
        {
            struct value *p = item( all, i );
            if (name ? !wildcard_match( to_string( want ), to_string( process_get( p, L"Name" ) ), FALSE ) :
                to_int( want ) != p->obj->num)
                continue;
            emit( c, p );
            found = TRUE;
        }
        if (found || (name && has_wildcards( to_string( want ) ))) continue;
        if (name)
            write_error( L"Microsoft.PowerShell.Commands.ProcessCommandException", L"ObjectNotFound",
                         L"NoProcessFoundForGivenName", want,
                               L"Cannot find a process with the name \"%s\". Verify the process name and call the "
                               L"cmdlet again.", to_string( want ) );
        else
            write_error( L"Microsoft.PowerShell.Commands.ProcessCommandException", L"ObjectNotFound",
                         L"NoProcessFoundForGivenId", want,
                          L"Cannot find a process with the process identifier %s.", to_string( want ) );
    }
}

static void stop_process( struct call *c, DWORD pid, const WCHAR *name )
{
    HANDLE process;

    if (flag_arg( c, L"WhatIf" ))
    {
        host_line( format( L"What if: Performing the operation \"Stop-Process\" on target \"%s (%lu)\".", name, pid ) );
        return;
    }
    if (!(process = OpenProcess( PROCESS_TERMINATE, FALSE, pid )))
    {
        write_error( L"Microsoft.PowerShell.Commands.ProcessCommandException", L"ObjectNotFound",
                     L"NoProcessFoundForGivenId", new_int( pid ),
                     L"Cannot find a process with the process identifier %lu.", pid );
        return;
    }
    TRACE( "stopping %04lx\n", pid );
    if (!TerminateProcess( process, (UINT)-1 ))
        write_error( L"Microsoft.PowerShell.Commands.ProcessCommandException", L"CloseError", L"CouldNotStopProcess",
                     new_int( pid ),
                     L"Cannot stop process \"%s (%lu)\" because of the following error: %s", name, pid,
                     system_message( GetLastError() ) );
    CloseHandle( process );
}

static void cmd_stop_process( struct call *c )
{
    struct value *id = arg( c, L"Id" ), *name = arg( c, L"Name" ), *objects = arg( c, L"InputObject" );
    unsigned int i, j;

    if (id && id->type == V_OBJECT) { objects = id; id = NULL; }
    if (!objects && !id && !name) objects = c->input;
    for (i = 0; i < list_count( id ); i++)
    {
        struct value *one = list_item( id, i );
        if (one->type == V_OBJECT) stop_process( c, one->obj->num, L"" );
        else stop_process( c, to_int( one ), L"" );
    }
    for (j = 0; j < list_count( name ); j++)
    {
        struct value *all = list_processes( FALSE );
        WCHAR *want = to_string( list_item( name, j ) );
        BOOL found = FALSE;
        for (i = 0; i < all->count; i++)
        {
            WCHAR *process = to_string( process_get( item( all, i ), L"Name" ) );
            if (!wildcard_match( want, process, FALSE )) continue;
            stop_process( c, item( all, i )->obj->num, process );
            found = TRUE;
        }
        if (!found && !has_wildcards( want ))
            write_error( L"Microsoft.PowerShell.Commands.ProcessCommandException", L"ObjectNotFound",
                         L"NoProcessFoundForGivenName", new_string( want ),
                         L"Cannot find a process with the name \"%s\". Verify the process name and call the cmdlet "
                         L"again.", want );
    }
    for (i = 0; i < list_count( objects ); i++)
    {
        struct value *obj = list_item( objects, i ), *pid;
        if (obj->type != V_OBJECT) { stop_process( c, to_int( obj ), L"" ); continue; }
        if (!(pid = object_get( obj, L"Id" )) && !(pid = object_get( obj, L"ProcessId" ))) continue;
        stop_process( c, to_int( pid ), to_string( member_of( obj, L"Name" ) ) );
        if (flag_arg( c, L"PassThru" )) emit( c, obj );
    }
}

static void cmd_wait_process( struct call *c )
{
    struct value *id = arg( c, L"Id" ), *name = arg( c, L"Name" ), *list = new_array(), *timeout = arg( c, L"Timeout" ),
        *objects = arg( c, L"InputObject" ), *all;
    DWORD end = GetTickCount() + (timeout ? to_int( timeout ) * 1000 : 0);
    unsigned int i;

    if (objects) output_add( list, objects ); else output_add( list, c->input );
    if (id || name) list->count = 0;
    for (i = 0; i < list_count( id ); i++) array_add( list, list_item( id, i ) );
    if (name)
        for (i = 0, all = list_processes( FALSE ); i < all->count; i++)
            if (matches_any( name, to_string( process_get( item( all, i ), L"Name" ) ) )) array_add( list, item( all, i ) );
    host_flush_tables();
    for (i = 0; i < list->count; i++)
    {
        struct value *v = item( list, i );
        HANDLE process = v->type == V_OBJECT && same( v->class_name, L"System.Diagnostics.Process" ) ?
            open_process( v, SYNCHRONIZE ) : OpenProcess( SYNCHRONIZE, FALSE, to_int( v ) );
        DWORD now = GetTickCount();
        if (!process)
        {
            if (v->type != V_OBJECT)
                write_error( L"Microsoft.PowerShell.Commands.ProcessCommandException", L"ObjectNotFound",
                             L"NoProcessFoundForGivenId", v, L"Cannot find a process with the process identifier %s.",
                             to_string( v ) );
            continue;
        }
        if (WaitForSingleObject( process, timeout ? (int)(end - now) > 0 ? end - now : 0 : INFINITE ))
            write_error( L"System.TimeoutException", L"CloseError", L"ProcessNotTerminated", v,
                         L"This command stopped operation because process \"%s\" is not stopped in the specified "
                         L"time-out.", to_string( v ) );
        CloseHandle( process );
    }
}

static HANDLE redirect_file( struct call *c, const WCHAR *name, DWORD std )
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    WCHAR *path = string_arg( c, name );
    HANDLE file;

    if (!path) return GetStdHandle( std );
    file = CreateFileW( full_path( path ), std == STD_INPUT_HANDLE ? GENERIC_READ : GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                        std == STD_INPUT_HANDLE ? OPEN_EXISTING : CREATE_ALWAYS, 0, NULL );
    if (file == INVALID_HANDLE_VALUE)
        throw_error( L"System.IO.FileNotFoundException", L"InvalidOperation", L"FileNotFoundException", null,
                     L"Could not find file '%s'.", full_path( path ) );
    return file;
}

static void cmd_start_process( struct call *c )
{
    SHELLEXECUTEINFOW info = { .cbSize = sizeof(info) };
    struct value *file = arg( c, L"FilePath" ), *arguments = arg( c, L"ArgumentList" ),
        *dir = arg( c, L"WorkingDirectory" ), *verb = arg( c, L"Verb" ), *obj;
    WCHAR *style = string_arg( c, L"WindowStyle" ), *path;
    BOOL redirected = arg( c, L"RedirectStandardOutput" ) || arg( c, L"RedirectStandardError" ) ||
        arg( c, L"RedirectStandardInput" );
    DWORD code;

    if (!file || !*to_string( file ))
        throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationError", null,
                     L"Cannot validate argument on parameter 'FilePath'. The argument is null or empty. Provide an "
                     L"argument that is not null or empty, and then try the command again." );
    host_flush_tables();
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    info.lpFile = to_string( file );
    info.lpParameters = arguments ? join_values( arguments, L" " ) : NULL;  /* Windows PowerShell adds no quotes */
    info.lpDirectory = dir ? full_path( to_string( dir ) ) : NULL;
    info.lpVerb = verb && !same( to_string( verb ), L"RunAs" ) ? to_string( verb ) : NULL;
    info.nShow = SW_SHOWNORMAL;
    if (style && same( style, L"Hidden" )) info.nShow = SW_HIDE;
    else if (style && same( style, L"Minimized" )) info.nShow = SW_SHOWMINNOACTIVE;
    else if (style && same( style, L"Maximized" )) info.nShow = SW_SHOWMAXIMIZED;
    TRACE( "%s %s\n", debugstr_w(info.lpFile), debugstr_w(info.lpParameters) );

    path = find_program( info.lpFile );
    if ((redirected || flag_arg( c, L"NoNewWindow" )) && path)
    {
        STARTUPINFOW si = { .cb = sizeof(si) };
        PROCESS_INFORMATION pi;
        struct text cmdline = { NULL };
        const WCHAR *ext = wcsrchr( path, '.' );
        BOOL batch = ext && one_of( ext, L".bat|.cmd" ), ok;

        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = redirect_file( c, L"RedirectStandardInput", STD_INPUT_HANDLE );
        si.hStdOutput = redirect_file( c, L"RedirectStandardOutput", STD_OUTPUT_HANDLE );
        si.hStdError = redirect_file( c, L"RedirectStandardError", STD_ERROR_HANDLE );
        if (batch) text_add( &cmdline, L"cmd.exe /c \"" );
        text_add( &cmdline, format( L"\"%s\"", path ) );
        if (info.lpParameters) text_add( &cmdline, format( L" %s", info.lpParameters ) );
        if (batch) text_char( &cmdline, '"' );
        ok = CreateProcessW( batch ? NULL : path, cmdline.s, NULL, NULL, TRUE, 0, NULL, info.lpDirectory, &si, &pi );
        code = GetLastError();
        if (arg( c, L"RedirectStandardInput" )) CloseHandle( si.hStdInput );
        if (arg( c, L"RedirectStandardOutput" )) CloseHandle( si.hStdOutput );
        if (arg( c, L"RedirectStandardError" )) CloseHandle( si.hStdError );
        if (ok) { CloseHandle( pi.hThread ); info.hProcess = pi.hProcess; }
    }
    else
    {
        code = ShellExecuteExW( &info ) ? 0 : GetLastError();
    }
    if (!info.hProcess && code)
        throw_error( L"System.InvalidOperationException", L"InvalidOperation", L"InvalidOperationException", null,
                     L"This command cannot be run due to the error: %s.", system_message( code ) );
    if (!info.hProcess) return;
    if (flag_arg( c, L"Wait" )) WaitForSingleObject( info.hProcess, INFINITE );
    obj = new_process( GetProcessId( info.hProcess ), path_name( info.lpFile ), info.hProcess, 0 );
    if (flag_arg( c, L"PassThru" )) emit( c, obj );
    else CloseHandle( info.hProcess );
}

static void cmd_service( struct call *c )
{
    static const struct { const WCHAR *verb; DWORD access, state; } actions[] =
    {
        { L"Start-", SERVICE_START, SERVICE_RUNNING }, { L"Stop-", SERVICE_STOP, SERVICE_STOPPED },
        { L"Restart-", SERVICE_START | SERVICE_STOP, SERVICE_RUNNING },
        { L"Set-", SERVICE_CHANGE_CONFIG, 0 },
    };
    struct value *names = arg( c, L"Name" ), *all, *display = arg( c, L"DisplayName" );
    int action = -1;
    unsigned int i, j;
    SC_HANDLE manager;

    for (i = 0; i < ARRAY_SIZE(actions); i++) if (starts_with( c->cmdlet->name, actions[i].verb )) action = i;
    if (!names && c->input->count) names = c->input;
    all = list_services();
    if (action < 0 && !names) names = new_string( L"*" );
    manager = OpenSCManagerW( NULL, NULL, SC_MANAGER_CONNECT );
    for (j = 0; j < list_count( names ); j++)
    {
        WCHAR *want = to_string( list_item( names, j ) );
        BOOL found = FALSE;
        for (i = 0; i < all->count; i++)
        {
            struct value *s = item( all, i );
            WCHAR *name = to_string( object_get( s, L"Name" ) );
            SERVICE_STATUS status;
            SC_HANDLE service;
            int tries;
            BOOL ok = TRUE;

            if (!wildcard_match( want, name, FALSE ) &&
                (has_wildcards( want ) || !same( want, to_string( object_get( s, L"DisplayName" ) ) )))
                continue;
            if (display && action < 0 && !matches_any( display, to_string( object_get( s, L"DisplayName" ) ) ))
            {
                found = TRUE;
                continue;
            }
            found = TRUE;
            if (action < 0) { emit( c, s ); continue; }
            if (!(service = OpenServiceW( manager, name, actions[action].access | SERVICE_QUERY_STATUS ))) ok = FALSE;
            else if (action == 3)
            {
                WCHAR *type = string_arg( c, L"StartupType" );
                DWORD start = !type ? SERVICE_NO_CHANGE : same( type, L"Automatic" ) ? SERVICE_AUTO_START :
                    same( type, L"Manual" ) ? SERVICE_DEMAND_START : SERVICE_DISABLED;
                ok = ChangeServiceConfigW( service, SERVICE_NO_CHANGE, start, SERVICE_NO_CHANGE, NULL, NULL, NULL, NULL,
                                           NULL, NULL, string_arg( c, L"DisplayName" ) );
            }
            else
            {
                if (actions[action].access & SERVICE_STOP)
                {
                    ok = ControlService( service, SERVICE_CONTROL_STOP, &status ) ||
                        GetLastError() == ERROR_SERVICE_NOT_ACTIVE;
                    for (tries = 0; ok && tries < 300 && QueryServiceStatus( service, &status ) &&
                         status.dwCurrentState != SERVICE_STOPPED; tries++)
                        Sleep( 100 );
                }
                if (ok && actions[action].access & SERVICE_START)
                {
                    ok = StartServiceW( service, 0, NULL ) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
                    for (tries = 0; ok && tries < 300 && QueryServiceStatus( service, &status ) &&
                         status.dwCurrentState == SERVICE_START_PENDING; tries++)
                        Sleep( 100 );
                }
            }
            if (!ok)
                write_error( L"Microsoft.PowerShell.Commands.ServiceCommandException", L"OpenError",
                             L"CouldNotControlService", s,
                             L"Service '%s (%s)' cannot be controlled due to the following error: %s",
                             to_string( object_get( s, L"DisplayName" ) ), name, system_message( GetLastError() ) );
            if (service) CloseServiceHandle( service );
            if (flag_arg( c, L"PassThru" )) emit( c, s );
        }
        if (!found && !has_wildcards( want ))
            write_error( L"Microsoft.PowerShell.Commands.ServiceCommandException", L"ObjectNotFound",
                         L"NoServiceFoundForGivenName", new_string( want ),
                         L"Cannot find any service with service name '%s'.", want );
    }
    if (manager) CloseServiceHandle( manager );
}

static void cmd_start_sleep( struct call *c )
{
    struct value *s = arg( c, L"Seconds" ), *ms = arg( c, L"Milliseconds" );
    if (!s && !ms && c->input->count) s = item( c->input, 0 );
    if (!s && !ms)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Seconds." );
    host_flush_tables();
    {
        DWORD left = ms ? to_int( ms ) : to_int( s ) * 1000;
        while (left)  /* events are handled while it sleeps */
        {
            DWORD part = min( left, 50 );
            process_events();
            Sleep( part );
            left -= part;
        }
    }
}

static void cmd_get_date( struct call *c )
{
    static const struct { const WCHAR *name; int part; } parts[] =
        { { L"Year", 0 }, { L"Month", 1 }, { L"Day", 2 }, { L"Hour", 3 }, { L"Minute", 4 }, { L"Second", 5 } };
    struct value *v = arg( c, L"Date" );
    WCHAR *fmt = string_arg( c, L"Format" ), *uformat = string_arg( c, L"UFormat" );
    struct date d;
    int f[6];
    unsigned int i;
    BOOL changed = FALSE;

    if (!v && c->input->count) v = item( c->input, 0 );
    v = v ? convert_to( v, L"System.DateTime" ) : new_date( utc_to_local( utc_now() ), D_LOCAL );
    get_date( v->i, &d );
    f[0] = d.year; f[1] = d.month; f[2] = d.day; f[3] = d.hour; f[4] = d.minute; f[5] = d.second;
    for (i = 0; i < ARRAY_SIZE(parts); i++)
        if (arg( c, parts[i].name )) { f[parts[i].part] = to_int( arg( c, parts[i].name ) ); changed = TRUE; }
    if (changed)
        v = new_date( make_ticks( f[0], f[1], min( f[2], days_in_month( f[0], f[1] ) ), f[3], f[4], f[5] ) + d.fraction,
                      v->kind );
    if (uformat)
    {
        static const struct { WCHAR letter; const WCHAR *fmt; } letters[] =
        {
            { 'Y', L"yyyy" }, { 'y', L"yy" }, { 'm', L"MM" }, { 'd', L"dd" }, { 'H', L"HH" }, { 'M', L"mm" },
            { 'S', L"ss" }, { 'I', L"hh" }, { 'p', L"tt" },
            { 'A', L"dddd" }, { 'a', L"ddd" }, { 'B', L"MMMM" }, { 'b', L"MMM" }, { 'T', L"HH:mm:ss" },
            { 'D', L"MM/dd/yy" }, { 'F', L"yyyy-MM-dd" }, { 'R', L"HH:mm" },
            { 'Z', L"zz" },
        };
        struct text t = { NULL };
        for (; *uformat; uformat++)
        {
            if (*uformat == '+' && !t.len) continue;
            if (*uformat != '%' || !uformat[1]) { text_char( &t, *uformat ); continue; }
            uformat++;
            for (i = 0; i < ARRAY_SIZE(letters); i++)
                if (*uformat == letters[i].letter) text_add( &t, format_date( v, letters[i].fmt ) );
            if (*uformat == 's') text_add( &t, format( L"%I64d", (v->i - UNIX_EPOCH) / TICKS_PER_SECOND ) );
            if (*uformat == 'j') text_add( &t, format( L"%03d", (int)to_int( date_member( v, L"DayOfYear" ) ) ) );
            if (*uformat == '%') text_char( &t, '%' );
        }
        emit( c, new_string( text_get( &t ) ) );
    }
    else
        emit( c, fmt ? new_string( format_date( v, one_of( fmt, L"FileDate" ) ? L"yyyyMMdd" :
                                                one_of( fmt, L"FileDateTime" ) ? L"yyyyMMddTHHmmssffff" : fmt ) ) : v );
}

static void cmd_new_timespan( struct call *c )
{
    struct value *start = arg( c, L"Start" ), *end = arg( c, L"End" );
    LONGLONG ticks = 0, now = utc_to_local( utc_now() );
    if (start || end)
        ticks = (end ? convert_to( end, L"System.DateTime" )->i : now) -
                (start ? convert_to( start, L"System.DateTime" )->i : now);
    if (arg( c, L"Days" )) ticks += to_int( arg( c, L"Days" ) ) * TICKS_PER_DAY;
    if (arg( c, L"Hours" )) ticks += to_int( arg( c, L"Hours" ) ) * 3600 * TICKS_PER_SECOND;
    if (arg( c, L"Minutes" )) ticks += to_int( arg( c, L"Minutes" ) ) * 60 * TICKS_PER_SECOND;
    if (arg( c, L"Seconds" )) ticks += to_int( arg( c, L"Seconds" ) ) * TICKS_PER_SECOND;
    emit( c, new_span( ticks ) );
}

static void cmd_get_random( struct call *c )
{
    struct value *input = input_objects( c ), *hi = arg( c, L"Maximum" ), *lo = arg( c, L"Minimum" );
    unsigned int bits, i, count = arg( c, L"Count" ) ? to_int( arg( c, L"Count" ) ) : 1;

    if (input->count)
    {
        struct value *left = new_list( NULL );
        output_add( left, input );
        for (i = 0; i < count && left->count; i++)
        {
            rand_s( &bits );
            emit( c, item( left, bits % left->count ) );
            remove_at( left, bits % left->count );
        }
        return;
    }
    rand_s( &bits );
    if ((hi && to_number( hi )->type == V_DOUBLE) || (lo && to_number( lo )->type == V_DOUBLE))
        emit( c, new_double( (lo ? to_double( lo ) : 0) + bits / 4294967296.0 * ((hi ? to_double( hi ) : 1) - (lo ?
                to_double( lo ) : 0)) ) );
    else
    {
        LONGLONG from = lo ? to_int( lo ) : 0, to = hi ? to_int( hi ) : INT_MAX;
        emit( c, new_int( from + (LONGLONG)(bits / 4294967296.0 * (to - from)) ) );
    }
}

/* commands */

struct value *command_info( const WCHAR *name, const WCHAR *type, const WCHAR *definition )
{
    struct value *obj = new_object( format( L"System.Management.Automation.%sInfo", type ) );
    BOOL file = one_of( type, L"Application|ExternalScript" );
    object_set( obj, L"CommandType", new_string( type ) );
    object_set( obj, L"Name", new_string( name ) );
    object_set( obj, L"Version", one_of( type, L"Cmdlet" ) ? new_version( L"3.1.0.0" ) : file ?
                new_version( L"0.0.0.0" ) : null );
    object_set( obj, L"Source", new_string( file ? definition : one_of( type, L"Cmdlet" ) ? L"Microsoft.PowerShell.Core" :
                                            L"" ) );
    object_set( obj, L"Definition", new_string( definition ) );
    object_set( obj, L"ModuleName", object_get( obj, L"Source" ) );
    if (file) object_set( obj, L"Path", new_string( definition ) );
    obj->obj->text = xstrdup( name );
    return obj;
}

static void cmd_get_command( struct call *c )
{
    struct value *names = arg( c, L"Name" ), *kinds = arg( c, L"CommandType" ), *out = new_array();
    unsigned int i, j;

    if (!names && c->input->count) names = c->input;
    if (!names) names = new_string( L"*" );
    for (j = 0; j < list_count( names ); j++)
    {
        WCHAR *name = to_string( list_item( names, j ) ), *path;
        unsigned int found = out->count;
        struct scope *scope;
        struct function *f;

        for (i = 0; i < alias_count; i++)
            if (wildcard_match( name, aliases[i].alias, FALSE ))
                array_add( out, command_info( aliases[i].alias, L"Alias", aliases[i].cmdlet ) );
        for (i = 0; user_aliases && i < user_aliases->hash_count; i++)
            if (wildcard_match( name, to_string( user_aliases->entries[i].key ), FALSE ))
                array_add( out, command_info( to_string( user_aliases->entries[i].key ), L"Alias",
                                              to_string( user_aliases->entries[i].value ) ) );
        for (scope = ctx.scope; scope; scope = scope->parent)
            for (f = scope->functions; f; f = f->next)
                if (wildcard_match( name, f->name, FALSE ))
                {
                    struct value *info = command_info( f->name, L"Function", to_string( f->block ) );
                    object_set( info, L"ScriptBlock", f->block );
                    array_add( out, info );
                }
        for (i = 0; i < cmdlet_count; i++)
            if (wildcard_match( name, cmdlets[i].name, FALSE ))
                array_add( out, command_info( cmdlets[i].name, L"Cmdlet", cmdlets[i].name ) );
        if (out->count == found && !has_wildcards( name ) && (path = find_program( name )))
            array_add( out, command_info( path_name( path ), same( path_extension( path ), L".ps1" ) ? L"ExternalScript" :
                                          L"Application", path ) );
        if (out->count == found && !has_wildcards( name ))
            write_error( L"System.Management.Automation.CommandNotFoundException", L"ObjectNotFound",
                         L"CommandNotFoundException", new_string( name ),
                         L"The term '%s' is not recognized as the name of a cmdlet, function, script file, or operable "
                         L"program. Check the spelling of the name, or if a path was included, verify that the path is "
                         L"correct and try again.", name );
    }
    for (i = 0; i < out->count; i++)
        if (!kinds || matches_any( kinds, to_string( object_get( item( out, i ), L"CommandType" ) ) ) ||
            matches_any( kinds, L"All" ))
            emit( c, item( out, i ) );
}

static void cmd_alias( struct call *c )
{
    struct value *name = arg( c, L"Name" ), *value;
    unsigned int i;
    BOOL found = FALSE;

    if (!same( c->cmdlet->name, L"Get-Alias" ))
    {
        value = arg( c, L"Value" );
        if (!name || !value)
            throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                         L"Cannot process command because of one or more missing mandatory parameters: Name Value." );
        if (!user_aliases) user_aliases = new_hash( FALSE );
        hash_set( user_aliases, new_string( to_string( name ) ), new_string( to_string( value ) ) );
        return;
    }
    for (i = 0; i < alias_count; i++)
        if (!name || matches_any( name, aliases[i].alias ))
        {
            emit( c, command_info( aliases[i].alias, L"Alias", aliases[i].cmdlet ) );
            found = TRUE;
        }
    for (i = 0; user_aliases && i < user_aliases->hash_count; i++)
        if (!name || matches_any( name, to_string( user_aliases->entries[i].key ) ))
        {
            emit( c, command_info( to_string( user_aliases->entries[i].key ), L"Alias",
                                   to_string( user_aliases->entries[i].value ) ) );
            found = TRUE;
        }
    if (!found && !has_wildcards( to_string( name ) ))
        write_error( item_not_found, L"ObjectNotFound", L"ItemNotFoundException", name,
                     L"This command cannot find a matching alias because an alias with the name '%s' does not exist.",
                     to_string( name ) );
}

static struct scope *scope_arg( struct call *c )
{
    WCHAR *name = string_arg( c, L"Scope" );
    struct scope *scope = ctx.scope;
    int up;
    if (!name || same( name, L"Local" )) return ctx.scope;
    if (same( name, L"Global" )) return &global_scope;
    if (same( name, L"Script" )) { while (!scope->script) scope = scope->parent; return scope; }
    for (up = _wtoi( name ); up > 0 && scope->parent; up--) scope = scope->parent;
    return scope;
}

static void cmd_variable( struct call *c )
{
    const WCHAR *command = c->cmdlet->name;
    struct value *names = arg( c, L"Name" ), *value;
    struct scope *scope = scope_arg( c );
    struct variable **v;
    unsigned int i;

    if (starts_with( command, L"Remove" ) || starts_with( command, L"Clear" ))
    {
        for (i = 0; i < list_count( names ); i++)
        {
            const WCHAR *key = intern( to_string( list_item( names, i ) ) );
            for (v = &scope->variables; *v; v = &(*v)->next) if ((*v)->key == key) break;
            if (!*v)
                write_error( item_not_found, L"ObjectNotFound", L"VariableNotFound", list_item( names, i ),
                             L"Cannot find a variable with the name '%s'.", key );
            else if (starts_with( command, L"Clear" )) (*v)->value = null;
            else *v = (*v)->next;
        }
        return;
    }
    if (!starts_with( command, L"Get" ))
    {
        value = arg( c, L"Value" );
        if (!value) value = unwrap( c->input );
        for (i = 0; i < list_count( names ); i++)
            set_scope_variable( scope, to_string( list_item( names, i ) ), value == &empty_value ? null : value );
        if (!flag_arg( c, L"PassThru" )) return;
    }
    for (i = 0; i < (names ? list_count( names ) : 1); i++)
    {
        WCHAR *name = names ? to_string( list_item( names, i ) ) : xstrdup( L"*" );
        struct variable *found = find_variable( scope, intern( name ), !arg( c, L"Scope" ) );
        struct value *list = new_array();
        unsigned int j;

        if (one_of( name, L"true|false|null|PID|PWD|Error" ) && !found)
            array_add( list, new_entry( name, get_variable( name ) ) );
        if (found) array_add( list, new_entry( name, found->value ) );
        else if (has_wildcards( name ))
        {
            struct scope *s;
            struct variable *one;
            for (s = scope; s; s = s->parent)
                for (one = s->variables; one; one = one->next)
                    if (wildcard_match( name, one->key, FALSE )) array_add( list, new_entry( one->key, one->value ) );
        }
        else if (!list->count)
            write_error( item_not_found, L"ObjectNotFound", L"VariableNotFound", new_string( name ),
                         L"Cannot find a variable with the name '%s'.", name );
        for (j = 0; j < list->count; j++)
        {
            struct value *entry = item( list, j );
            entry->class_name = L"System.Management.Automation.PSVariable";
            emit( c, starts_with( command, L"Get" ) && flag_arg( c, L"ValueOnly" ) ? object_get( entry, L"Value" ) :
                  entry );
        }
    }
}

static void cmd_invoke_expression( struct call *c )
{
    struct value *command = arg( c, L"Command" );
    unsigned int i;
    for (i = 0; i < (command ? 1 : c->input->count); i++)
        run_item_block( new_block( parse_script( to_string( command ? command : item( c->input, i ) ), NULL, FALSE ) ),
                        NULL, c->out );
}

static void cmd_invoke_command( struct call *c )
{
    struct value *block = arg( c, L"ScriptBlock" ), *list = arg( c, L"ArgumentList" ),
        **args = xalloc( (list_count( list ) + 1) * sizeof(*args) );
    unsigned int i;

    if (arg( c, L"ComputerName" ) || arg( c, L"Session" ))
    {
        remote_failure( c, arg( c, L"ComputerName" ) ? arg( c, L"ComputerName" ) : arg( c, L"Session" ) );
        return;
    }
    if (flag_arg( c, L"AsJob" ))
        throw_error( binding_exception, L"InvalidArgument", L"AmbiguousParameterSet", null,
                     L"Parameter set cannot be resolved using the specified named parameters." );
    for (i = 0; i < list_count( list ); i++) args[i] = list_item( list, i );
    if (!block || block->type != V_BLOCK)
        throw_convert( block ? block : null, L"System.Management.Automation.ScriptBlock", NULL );
    emit_all( c->out, invoke_block( block, args, i, c->has_input ? c->input : NULL ) );
}

static void cmd_measure_command( struct call *c )
{
    LONGLONG start = performance_ticks();
    if (arg( c, L"Expression" ))
        run_item_block( convert_to( arg( c, L"Expression" ), L"System.Management.Automation.ScriptBlock" ), NULL,
                        &null_sink );
    emit( c, new_span( performance_ticks() - start ) );
}

/* Modules. A path names a module's file (.psm1, .ps1, or a .psd1 manifest) or its folder; a name is a folder of
 * $env:PSModulePath that holds <name>.psd1 or <name>.psm1, directly or in a version folder (the highest version).
 * A manifest's NestedModules and RootModule (ModuleToProcess in older ones) are imported, from its folder. A module's
 * script runs in the global scope; binary modules (.dll) can't be loaded. */

static BOOL is_file( const WCHAR *path )
{
    DWORD attr = GetFileAttributesW( path );
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL version_greater( const WCHAR *a, const WCHAR *b )
{
    while (*a || *b)
    {
        unsigned long x = wcstoul( a, (WCHAR **)&a, 10 ), y = wcstoul( b, (WCHAR **)&b, 10 );
        if (x != y) return x > y;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if (!iswdigit( *a ) && !iswdigit( *b )) break;
    }
    return FALSE;
}

static WCHAR *module_in_folder( const WCHAR *folder, const WCHAR *name )
{
    WCHAR *path, *best_version = NULL, *best = NULL;
    WIN32_FIND_DATAW data;
    HANDLE find;

    if (is_file( path = format( L"%s\\%s.psd1", folder, name ) )) return path;
    if (is_file( path = format( L"%s\\%s.psm1", folder, name ) )) return path;
    if ((find = FindFirstFileW( format( L"%s\\*", folder ), &data )) == INVALID_HANDLE_VALUE) return NULL;
    do
    {
        WCHAR *found;

        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !iswdigit( data.cFileName[0] )) continue;
        if (best_version && !version_greater( data.cFileName, best_version )) continue;
        if (!is_file( found = format( L"%s\\%s\\%s.psd1", folder, data.cFileName, name ) ) &&
            !is_file( found = format( L"%s\\%s\\%s.psm1", folder, data.cFileName, name ) ))
            continue;
        best_version = xstrdup( data.cFileName );
        best = found;
    } while (FindNextFileW( find, &data ));
    FindClose( find );
    return best;
}

/* the module file "name" stands for, a relative path being base_dir's (or the current location's); a name is also
 * base_dir's folder of that name when in_base is set (a manifest's modules); NULL if none */
static WCHAR *find_module( const WCHAR *name, const WCHAR *base_dir, BOOL in_base )
{
    DWORD attr, len;
    WCHAR *path, *list, *dir, *next, *found;

    if (wcschr( name, '\\' ) || wcschr( name, '/' ) || one_of( path_extension( name ), L".psm1|.ps1|.psd1" ))
    {
        BOOL relative = name[0] != '\\' && name[0] != '/' && !(name[0] && name[1] == ':');

        path = full_path( relative && base_dir ? format( L"%s\\%s", base_dir, name ) : name );
        if ((attr = GetFileAttributesW( path )) == INVALID_FILE_ATTRIBUTES) return NULL;
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return path;
        return module_in_folder( path, wcsrchr( path, '\\' ) ? wcsrchr( path, '\\' ) + 1 : path );
    }
    if (in_base && base_dir && (found = module_in_folder( format( L"%s\\%s", base_dir, name ), name ))) return found;
    if (!(len = GetEnvironmentVariableW( L"PSModulePath", NULL, 0 ))) return NULL;
    list = xalloc( len * sizeof(WCHAR) );
    GetEnvironmentVariableW( L"PSModulePath", list, len );
    for (dir = list; dir && *dir; dir = next)
    {
        if ((next = wcschr( dir, ';' ))) *next++ = 0;
        if (*dir && (found = module_in_folder( format( L"%s\\%s", dir, name ), name ))) return found;
    }
    return NULL;
}

static BOOL load_module( const WCHAR *path, struct sink *out )
{
    struct context saved = ctx;
    struct value *command_path, *script_root;

    if (same( path_extension( path ), L".psd1" ))
    {
        struct value *manifest, *list, *root;
        WCHAR *dir = path_parent( path ), *found;
        unsigned int i;
        BOOL ret = TRUE;

        manifest = unwrap( invoke_block( new_block( parse_script( read_script( path ), path, FALSE ) ), NULL, 0, NULL ) );
        if (manifest->type != V_HASH) return FALSE;
        list = hash_get( manifest, L"NestedModules" );
        for (i = 0; list && i < list_count( list ); i++)
        {
            if ((found = find_module( to_string( list_item( list, i ) ), dir, TRUE ))) ret = load_module( found, out ) && ret;
            else ret = FALSE;
        }
        if (!(root = hash_get( manifest, L"RootModule" ))) root = hash_get( manifest, L"ModuleToProcess" );
        if (root && root->type != V_NULL && *to_string( root ))
        {
            WCHAR *name = to_string( root );
            if (!*path_extension( name ))
            {
                if (is_file( found = format( L"%s\\%s.psm1", dir, name ) )) return load_module( found, out ) && ret;
                if (is_file( found = format( L"%s\\%s.ps1", dir, name ) )) return load_module( found, out ) && ret;
            }
            if (!(found = find_module( name, dir, TRUE ))) return FALSE;
            return load_module( found, out ) && ret;
        }
        return ret;
    }
    if (!one_of( path_extension( path ), L".psm1|.ps1" ))
    {
        FIXME( "binary module %s is not loaded\n", debugstr_w(path) );
        return FALSE;
    }
    ctx.scope = &global_scope;
    command_path = get_variable( L"PSCommandPath" );
    script_root = get_variable( L"PSScriptRoot" );
    set_script_path( &global_scope, path );
    run_item_block( script_block_of_file( path ), NULL, out );
    set_scope_variable( &global_scope, L"PSCommandPath", command_path );
    set_scope_variable( &global_scope, L"PSScriptRoot", script_root );
    ctx = saved;
    return TRUE;
}

/* using module <name or path> of a text (from "file", or NULL): imported once a session, before the text's classes
 * are defined, so that its classes are there for them; a relative path is the file's folder's */
void using_module( const WCHAR *name, const WCHAR *file )
{
    static struct value *imported;
    WCHAR *path = find_module( name, file ? path_parent( full_path( file ) ) : NULL, FALSE );
    unsigned int i;

    if (!path)
        throw_error( L"System.Management.Automation.ParseException", L"ParserError", L"ModuleNotFoundDuringParse",
                     null, L"Could not find the module '%s'.", name );
    if (!imported) imported = new_array();
    for (i = 0; i < imported->count; i++) if (same( to_string( item( imported, i ) ), path )) return;
    array_add( imported, new_string( path ) );
    if (!load_module( path, &null_sink ))
        throw_error( L"System.Management.Automation.ParseException", L"ParserError", L"ModuleNotFoundDuringParse",
                     null, L"Could not find the module '%s'.", name );
}

static void cmd_import_module( struct call *c )
{
    struct value *names = arg( c, L"Name" );
    unsigned int i;

    if (!names) names = c->input;
    for (i = 0; i < list_count( names ); i++)
    {
        WCHAR *name = to_string( list_item( names, i ) ), *path;

        if (starts_with( name, L"Microsoft.PowerShell." ) || one_of( name, L"CimCmdlets|BitsTransfer|PSReadLine" ))
            continue;
        if (!(path = find_module( name, NULL, FALSE )) || !load_module( path, c->out ))
            write_error( L"System.IO.FileNotFoundException", L"ResourceUnavailable", L"Modules_ModuleNotFound",
                         new_string( name ),
                         L"The specified module '%s' was not loaded because no valid module file was found in any "
                         L"module directory.", name );
    }
}

/* the C# compiler's /unsafe in -CompilerParameters' CompilerOptions (a CompilerParameters object, or a hash table of
 * its properties): unsafe code compiles only with it */
static BOOL unsafe_option( struct value *parameters )
{
    struct value *options = !parameters ? NULL :
                            parameters->type == V_HASH ? hash_get( parameters, L"CompilerOptions" ) :
                            parameters->type == V_OBJECT ? object_get( parameters, L"CompilerOptions" ) : NULL;
    const WCHAR *p, *start;
    BOOL ret = FALSE;
    WCHAR *token;

    if (!options || options->type == V_NULL) return FALSE;
    for (p = to_string( options ); *p;)
    {
        while (iswspace( *p )) p++;
        start = p;
        while (*p && !iswspace( *p )) p++;
        if (p == start) break;
        token = xstrndup( start, p - start );
        if (one_of( token, L"/unsafe|-unsafe|/unsafe+|-unsafe+" )) ret = TRUE;
        else if (one_of( token, L"/unsafe-|-unsafe-" )) ret = FALSE;
    }
    return ret;
}

static void cmd_add_type( struct call *c )
{
    WCHAR *members = string_arg( c, L"MemberDefinition" ), *definition = string_arg( c, L"TypeDefinition" );
    struct value *types;
    unsigned int i;

    if (!definition && !members && !arg( c, L"Path" ) && !arg( c, L"LiteralPath" )) return;
    if (!definition && !members)  /* C# source files; assemblies are not loaded */
    {
        struct value *paths = arg( c, L"Path" ) ? arg( c, L"Path" ) : arg( c, L"LiteralPath" );
        struct text source = { NULL };

        for (i = 0; i < list_count( paths ); i++)
        {
            WCHAR *path = full_path( to_string( list_item( paths, i ) ) ), *text;
            if (!same( path_extension( path ), L".cs" )) break;
            if (!(text = read_script( path ))) throw_file_error( GetLastError(), path );
            text_add( &source, text );
            text_char( &source, '\n' );
        }
        if (i && i == list_count( paths )) definition = text_get( &source );
    }
    if (!definition && !members)
    {
        FIXME( "assemblies are not loaded\n" );
        throw_error( L"System.InvalidOperationException", L"InvalidData", L"SOURCE_CODE_ERROR", null,
                     L"Cannot add type. Compilation errors occurred." );
    }
    types = add_native_types( members, string_arg( c, L"Name" ), string_arg( c, L"Namespace" ), definition,
                              unsafe_option( arg( c, L"CompilerParameters" ) ) );
    if (flag_arg( c, L"PassThru" )) for (i = 0; i < types->count; i++) emit( c, item( types, i ) );
}

static void cmd_get_host( struct call *c ) { emit( c, get_variable( L"Host" ) ); }
static void cmd_get_culture( struct call *c )
{ emit( c, static_member( L"System.Globalization.CultureInfo", L"CurrentCulture" ) ); }

static void cmd_read_host( struct call *c )
{
    WCHAR *prompt = string_arg( c, L"Prompt" );
    host_flush_tables();
    if (prompt) host_write( format( L"%s: ", prompt ) );
    emit( c, call_method( input_reader(), L"ReadLine", NULL, 0 ) );
}

static void cmd_transcript( struct call *c )
{
    static WCHAR *path;
    SYSTEMTIME now;

    if (same( c->cmdlet->name, L"Stop-Transcript" ))
    {
        if (!transcript)
            throw_error( L"System.Management.Automation.PSInvalidOperationException", L"InvalidOperation",
                         L"InvalidOperation", null, L"An error occurred stopping transcription: The host is not "
                                                    L"currently transcribing." );
        host_line( format( L"Transcript stopped, output file is %s", path ) );
        CloseHandle( transcript );
        transcript = NULL;
        return;
    }
    GetLocalTime( &now );
    path = string_arg( c, L"Path" );
    if (!path) path = string_arg( c, L"LiteralPath" );
    if (!path)
        path = format( L"%s\\PowerShell_transcript.%04d%02d%02d%02d%02d%02d.txt", special_folder( CSIDL_PERSONAL ),
                       now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond );
    path = full_path( path );
    if (transcript) CloseHandle( transcript );
    transcript = CreateFileW( path, flag_arg( c, L"Append" ) ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              flag_arg( c, L"Append" ) ? OPEN_ALWAYS : CREATE_ALWAYS, 0, NULL );
    if (transcript == INVALID_HANDLE_VALUE)
    {
        transcript = NULL;
        throw_error( L"System.IO.IOException", L"OpenError", L"CannotStartTranscription", new_string( path ),
                     L"Transcription cannot be started: %s", system_message( GetLastError() ) );
    }
    emit( c, new_string( format( L"Transcript started, output file is %s", path ) ) );
}

/* the web */

/* a name or value of a form, as HttpUtility.UrlEncode() writes it */
static WCHAR *form_encoded( const WCHAR *s )
{
    struct value *bytes = encode_text( s, wcslen( s ), CP_UTF8 );
    struct text t = { NULL };
    unsigned int i;

    for (i = 0; i < bytes->count; i++)
    {
        BYTE b = bytes->bytes[i];
        if (b < 0x80 && (iswalnum( b ) || strchr( "-_.!*()", b ))) text_char( &t, b );
        else if (b == ' ') text_char( &t, '+' );
        else text_add( &t, format( L"%%%02x", b ) );
    }
    return text_get( &t );
}

static void cmd_web_request( struct call *c )
{
    struct value *uri = arg( c, L"Uri" ), *body = arg( c, L"Body" ), *headers = new_hash( FALSE ),
        *given = arg( c, L"Headers" ), *data = NULL, *v;
    BOOL rest = same( c->cmdlet->name, L"Invoke-RestMethod" );
    WCHAR *file = string_arg( c, L"OutFile" ), *method = string_arg( c, L"Method" ),
        *agent = string_arg( c, L"UserAgent" ), *type = string_arg( c, L"ContentType" ), *text;
    struct response r;
    unsigned int i;

    if (!uri)
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Uri." );
    if (method)  /* a name of WebRequestMethod, sent in capitals */
    {
        if (same( method, L"Default" )) method = NULL;
        else for (text = method = xstrdup( method ); *text; text++) *text = upper( *text );
    }
    for (i = 0; given && given->type == V_HASH && i < given->hash_count; i++)
        hash_set( headers, given->entries[i].key, given->entries[i].value );
    if (body)
    {
        struct text t = { NULL };
        if (body->type == V_HASH)
        {
            for (i = 0; i < body->hash_count; i++)
                text_add( &t, format( i ? L"&%s=%s" : L"%s=%s", form_encoded( to_string( body->entries[i].key ) ),
                                      form_encoded( to_string( body->entries[i].value ) ) ) );
            if (!type) type = xstrdup( L"application/x-www-form-urlencoded" );
        }
        else if (body->type != V_ARRAY) text_add( &t, to_string( body ) );
        data = body->type == V_ARRAY ? convert_to( body, L"System.Byte[]" ) : encode_text( text_get( &t ), t.len, CP_UTF8 );
    }
    if (type) hash_set( headers, new_string( L"Content-Type" ), new_string( type ) );
    r = http_request( to_string( uri ), method ? method : L"GET", headers, data ? data->bytes : NULL, data ? data->count :
                      0, agent ? agent : user_agent );
    if (r.error)
        throw_error( L"System.Net.WebException", L"InvalidOperation", L"WebCmdletWebResponseException", null, L"%s",
                     r.error );
    if (file)
    {
        WCHAR *path = full_path( file ), *message;
        const WCHAR *exception;
        if (!write_file( path, r.body->bytes, r.body->count, FALSE ))
        {
            exception = file_exception( GetLastError(), path, &message );
            throw_error( exception, L"NotSpecified", short_type( exception ), null, L"%s", message );
        }
        if (!flag_arg( c, L"PassThru" )) return;
    }
    text = response_text( &r );
    if (rest)
    {
        const WCHAR *p = text;
        while (iswspace( *p )) p++;
        emit( c, *p == '{' || *p == '[' ? convert_json( p ) : new_string( text ) );
        return;
    }
    v = new_object( L"Microsoft.PowerShell.Commands.BasicHtmlWebResponseObject" );
    object_set( v, L"StatusCode", new_int( r.status ) );
    object_set( v, L"StatusDescription", new_string( r.status == 200 ? L"OK" : L"" ) );
    object_set( v, L"Content", new_string( text ) );
    object_set( v, L"RawContent", new_string( text ) );
    object_set( v, L"Headers", r.headers );
    object_set( v, L"RawContentLength", new_int( r.body->count ) );
    emit( c, v );
}

static void cmd_bits_transfer( struct call *c )
{
    struct value *source = arg( c, L"Source" );
    WCHAR *to = string_arg( c, L"Destination" );
    unsigned int i;

    for (i = 0; i < list_count( source ); i++)
    {
        WCHAR *url = to_string( list_item( source, i ) ), *path = full_path( to ? to : L"." );
        struct response r = http_request( url, L"GET", NULL, NULL, 0, NULL );
        if (is_directory( path )) path = join_path( path, wcsrchr( url, '/' ) ? wcsrchr( url, '/' ) + 1 : url );
        if (r.error || !write_file( path, r.body->bytes, r.body->count, FALSE ))
            throw_error( L"System.Exception", L"InvalidOperation", L"StartBitsTransferCOMException", null, L"%s",
                         r.error ? r.error : system_message( GetLastError() ) );
    }
}

/* Execution policies, kept where Windows keeps them; this powershell.exe runs every script whatever the policy,
 * so the effective policy when no scope sets one is Unrestricted. */
static const WCHAR policy_key[] = L"Software\\Microsoft\\PowerShell\\1\\ShellIds\\Microsoft.PowerShell";
const WCHAR *process_policy;     /* -ExecutionPolicy, Set-ExecutionPolicy -Scope Process */

static BOOL scope_key( const WCHAR *scope, HKEY *root, const WCHAR **subkey )
{
    *root = one_of( scope, L"LocalMachine|MachinePolicy" ) ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    *subkey = one_of( scope, L"LocalMachine|CurrentUser" ) ? policy_key :
              L"Software\\Policies\\Microsoft\\Windows\\PowerShell";
    return one_of( scope, L"LocalMachine|MachinePolicy|CurrentUser|UserPolicy" );
}

static const WCHAR *scope_policy( const WCHAR *scope )
{
    WCHAR buffer[64];
    DWORD size = sizeof(buffer);
    const WCHAR *subkey;
    HKEY root;

    if (!wcsicmp( scope, L"Process" )) return process_policy ? process_policy : L"Undefined";
    if (!scope_key( scope, &root, &subkey )) return NULL;
    if (RegGetValueW( root, subkey, L"ExecutionPolicy", RRF_RT_REG_SZ, NULL, buffer, &size )) return L"Undefined";
    return xstrdup( buffer );
}

static void cmd_get_execution_policy( struct call *c )
{
    static const WCHAR *scopes[] = { L"MachinePolicy", L"UserPolicy", L"Process", L"CurrentUser", L"LocalMachine" };
    WCHAR *scope = string_arg( c, L"Scope" );
    const WCHAR *policy;
    unsigned int i;

    if (flag_arg( c, L"List" ))
    {
        for (i = 0; i < ARRAY_SIZE(scopes); i++)
        {
            struct value *obj = new_object( custom_object );
            object_set( obj, L"Scope", new_string( scopes[i] ) );
            object_set( obj, L"ExecutionPolicy", new_string( scope_policy( scopes[i] ) ) );
            emit( c, obj );
        }
        return;
    }
    if (scope)
    {
        if (!(policy = scope_policy( scope )))
            throw_error( binding_exception, L"InvalidArgument", L"CannotConvertArgumentNoMessage", null,
                         L"Cannot bind parameter 'Scope' to the value \"%s\".", scope );
        emit( c, new_string( policy ) );
        return;
    }
    for (i = 0; i < ARRAY_SIZE(scopes); i++)
    {
        policy = scope_policy( scopes[i] );
        if (!wcsicmp( policy, L"Undefined" )) continue;
        emit( c, new_string( policy ) );
        return;
    }
    emit( c, new_string( L"Unrestricted" ) );
}

/* the proper spelling of a policy, NULL if there is none of that name */
const WCHAR *find_policy( const WCHAR *policy )
{
    static const WCHAR *valid[] = { L"AllSigned", L"Bypass", L"Default", L"RemoteSigned", L"Restricted", L"Undefined",
                                    L"Unrestricted" };
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(valid); i++) if (!wcsicmp( policy, valid[i] )) return valid[i];
    return NULL;
}

static void cmd_set_execution_policy( struct call *c )
{
    WCHAR *policy = string_arg( c, L"ExecutionPolicy" ), *scope = string_arg( c, L"Scope" );
    const WCHAR *name = policy ? find_policy( policy ) : NULL, *subkey;
    HKEY root;

    if (!scope) scope = xstrdup( L"LocalMachine" );
    if (!name)
        throw_error( binding_exception, L"InvalidArgument", L"CannotConvertArgumentNoMessage", null,
                     L"Cannot bind parameter 'ExecutionPolicy'." );
    if (!wcsicmp( name, L"Default" )) name = L"Undefined";
    if (!wcsicmp( scope, L"Process" )) { process_policy = wcsicmp( name, L"Undefined" ) ? name : NULL; return; }
    if (!scope_key( scope, &root, &subkey ) || one_of( scope, L"MachinePolicy|UserPolicy" ))
        throw_error( L"System.InvalidOperationException", L"InvalidOperation", L"CantSetGroupPolicy", null,
                     L"Cannot set the execution policy of scope %s.", scope );
    if (!wcsicmp( name, L"Undefined" )) RegDeleteKeyValueW( root, subkey, L"ExecutionPolicy" );
    else if (RegSetKeyValueW( root, subkey, L"ExecutionPolicy", REG_SZ, name, (wcslen( name ) + 1) * sizeof(WCHAR) ))
        throw_error( L"System.UnauthorizedAccessException", L"PermissionDenied", L"System.UnauthorizedAccessException",
                     null, L"Access to the registry key was denied." );
}

#define PATHS L"Path:0 LiteralPath|PSPath|LP Filter Include Exclude Credential Force! "

const struct cmdlet cmdlets[] =
{
    { L"Add-Content", cmd_set_content, NULL, PATHS L"Value:1 PassThru! NoNewline! Encoding Stream" },
    { L"Add-Member", cmd_add_member, NULL, L"MemberType|Type:0 Name:1 Value:2 SecondValue:3 NotePropertyName "
      L"NotePropertyValue NotePropertyMembers TypeName InputObject Force! PassThru!" },
    { L"Add-Type", cmd_add_type, NULL, L"TypeDefinition:0 MemberDefinition Name Namespace AssemblyName|AN Path "
      L"LiteralPath Language ReferencedAssemblies|RA UsingNamespace OutputAssembly OutputType PassThru! "
      L"IgnoreWarnings! CompilerParameters" },
    { L"Clear-Content", cmd_clear_content, NULL, PATHS },
    { L"Clear-Host", cmd_nothing, NULL, L"" },
    { L"Clear-Variable", cmd_variable, NULL, L"Name:0 Include Exclude Force! PassThru! Scope" },
    { L"Compare-Object", cmd_compare_object, NULL, L"ReferenceObject:0 DifferenceObject:1 SyncWindow Property "
      L"ExcludeDifferent! IncludeEqual! PassThru! Culture CaseSensitive!" },
    { L"Compress-Archive", cmd_compress_archive, NULL, L"Path:0 DestinationPath:1 LiteralPath|PSPath CompressionLevel "
      L"Update! Force!" },
    { L"Convert-Path", cmd_resolve_path, NULL, L"Path:0 LiteralPath|PSPath|LP Relative!" },
    { L"ConvertFrom-Csv", cmd_convert_from_csv, NULL, L"InputObject:0 Delimiter:1 UseCulture! Header" },
    { L"ConvertFrom-Json", cmd_convert_from_json, NULL, L"InputObject:0" },
    { L"ConvertFrom-StringData", cmd_string_data, NULL, L"StringData:0" },
    { L"ConvertTo-Csv", cmd_convert_to_csv, item_convert_to_csv, L"InputObject:0 Delimiter:1 UseCulture! "
      L"NoTypeInformation|NTI!" },
    { L"ConvertTo-Json", cmd_convert_to_json, NULL, L"InputObject:0 Depth Compress!" },
    { L"Copy-Item", cmd_copy_item, NULL, PATHS L"Destination:1 Container! Recurse! PassThru! FromSession ToSession" },
    { L"Enter-PSSession", cmd_enter_pssession, NULL, L"ComputerName|Cn:0 Session Credential Port UseSSL! "
      L"ConfigurationName ApplicationName Authentication SessionOption CertificateThumbprint ConnectionUri|URI|CU "
      L"InstanceId Id Name VMName VMId ContainerId EnableNetworkAccess! RunAsAdministrator!" },
    { L"Expand-Archive", cmd_expand_archive, NULL, L"Path:0 DestinationPath:1 LiteralPath|PSPath Force!" },
    { L"Export-Clixml", cmd_export_clixml, NULL, L"Path:0 LiteralPath|PSPath InputObject Depth Force! "
      L"NoClobber|NoOverwrite! Encoding" },
    { L"Export-Csv", cmd_export_csv, item_export_csv, L"Path:0 Delimiter:1 LiteralPath|PSPath InputObject Force! "
      L"NoClobber|NoOverwrite! Encoding Append! UseCulture! NoTypeInformation|NTI!" },
    { L"Export-ModuleMember", cmd_nothing, item_nothing, L"Function:0* Cmdlet Variable Alias" },
    { L"ForEach-Object", cmd_foreach, item_foreach, L"Process:0* Begin End MemberName ArgumentList|Args InputObject "
      L"RemainingScripts" },
    { L"Format-List", cmd_format, NULL, L"Property:0 GroupBy View ShowError! DisplayError! Force! Expand InputObject "
      L"AutoSize! HideTableHeaders! Wrap!" },
    { L"Format-Table", cmd_format, NULL, L"Property:0 AutoSize! HideTableHeaders! Wrap! GroupBy View ShowError! "
      L"DisplayError! Force! Expand InputObject" },
    { L"Format-Wide", cmd_format, NULL, L"Property:0 AutoSize! Column GroupBy View ShowError! DisplayError! Force! "
      L"Expand InputObject HideTableHeaders! Wrap!" },
    { L"Get-Alias", cmd_alias, NULL, L"Name:0 Exclude Scope Definition Value" },
    { L"Get-ChildItem", cmd_get_child_item, NULL, L"Path:0 LiteralPath|PSPath|LP Filter:1 Include Exclude Recurse|s! "
      L"Depth Force! Name! Attributes Directory|ad! File|af! Hidden|ah! ReadOnly|ar! System|as! FollowSymlink!" },
    { L"Get-CimInstance", cmd_get_cim_instance, NULL, L"ClassName|Class:0 Filter Namespace Property Query "
      L"QueryDialect KeyOnly! Shallow! ComputerName OperationTimeoutSec CimSession InputObject" },
    { L"Get-Command", cmd_get_command, NULL, L"Name:0 CommandType|Type Module|PSSnapin Verb Noun ArgumentList|Args "
      L"All! ListImported! Syntax! TotalCount ParameterName ParameterType ShowCommandInfo! FullyQualifiedModule" },
    { L"Get-Content", cmd_get_content, NULL, PATHS L"TotalCount|First|Head Tail|Last Raw! Encoding ReadCount Wait! "
      L"Delimiter Stream" },
    { L"Get-Culture", cmd_get_culture, NULL, L"" },
    { L"Get-Date", cmd_get_date, NULL, L"Date|LastWriteTime:0 Format UFormat DisplayHint Year Month Day Hour Minute "
      L"Second Millisecond" },
    { L"Get-Event", cmd_get_event, NULL, L"SourceIdentifier:0 EventIdentifier|Id" },
    { L"Get-EventSubscriber", cmd_get_event_subscriber, NULL, L"SourceIdentifier:0 SubscriptionId|Id Force!" },
    { L"Get-ExecutionPolicy", cmd_get_execution_policy, NULL, L"Scope:0 List!" },
    { L"Get-FileHash", cmd_get_file_hash, NULL, L"Path:0 LiteralPath|PSPath Algorithm:1 InputStream" },
    { L"Get-Host", cmd_get_host, NULL, L"" },
    { L"Get-Item", cmd_get_item, NULL, PATHS L"Stream" },
    { L"Get-ItemProperty", cmd_get_item_property, NULL, L"Path:0 Name|PSProperty:1 LiteralPath|PSPath|LP Filter "
      L"Include Exclude Credential" },
    { L"Get-ItemPropertyValue", cmd_get_item_property, NULL,
      L"Path:0 Name|PSProperty:1 LiteralPath|PSPath|LP Filter Include Exclude Credential" },
    { L"Get-Job", cmd_get_job, NULL, L"Id:0 Name InstanceId State Command HasMoreData Before After ChildJobState "
      L"IncludeChildJob! Newest Filter" },
    { L"Get-Location", cmd_location, NULL, L"Path LiteralPath PSProvider PSDrive Stack! StackName PassThru!" },
    { L"Get-Member", cmd_get_member, NULL, L"Name:0 InputObject MemberType|Type View Static! Force!" },
    { L"Get-Module", cmd_nothing, item_nothing, L"Name:0 ListAvailable! All! Refresh! FullyQualifiedName PSEdition "
      L"PSSession" },
    { L"Get-PSDrive", cmd_drives, NULL, L"Name:0 Scope PSProvider Root LiteralName" },
    { L"Get-PSSession", cmd_nothing, NULL, L"ComputerName|Cn:0 Name Id InstanceId State ApplicationName "
      L"ConfigurationName Credential Port UseSSL! Authentication ConnectionUri|URI|CU ThrottleLimit SessionOption" },
    { L"Get-Process", cmd_get_process, NULL, L"Name|ProcessName:0 Id|PID ComputerName|Cn Module! "
      L"FileVersionInfo|FV|FVI! IncludeUserName! InputObject" },
    { L"Get-Random", cmd_get_random, NULL, L"Maximum:0 Minimum InputObject Count SetSeed" },
    { L"Get-Service", cmd_service, NULL, L"Name|ServiceName:0 DisplayName ComputerName|Cn DependentServices|DS! "
      L"RequiredServices|SDO! Include Exclude InputObject PassThru!" },
    { L"Get-UICulture", cmd_get_culture, NULL, L"" },
    { L"Get-Unique", cmd_unique, NULL, L"InputObject AsString! OnType!" },
    { L"Get-Variable", cmd_variable, NULL, L"Name:0 ValueOnly! Include Exclude Scope" },
    { L"Get-WmiObject", cmd_get_cim_instance, NULL, L"ClassName|Class:0 Property:1 Filter Namespace|NS Query "
      L"Amended! DirectRead! List! Recurse! ComputerName|Cn Credential Authentication Impersonation AsJob! "
      L"EnableAllPrivileges! Locale ThrottleLimit Authority" },
    { L"Group-Object", cmd_group, NULL, L"Property:0 NoElement! AsHashTable|AHT! AsString! InputObject Culture "
      L"CaseSensitive!" },
    { L"Import-Clixml", cmd_import_clixml, NULL, L"Path:0 LiteralPath|PSPath IncludeTotalCount! Skip First" },
    { L"Import-Csv", cmd_import_csv, NULL, L"Path:0 Delimiter:1 LiteralPath|PSPath UseCulture! Header Encoding" },
    { L"Import-Module", cmd_import_module, NULL, L"Name:0 Global! Prefix Function Cmdlet Variable Alias Force! "
      L"PassThru! AsCustomObject! MinimumVersion|Version MaximumVersion RequiredVersion ArgumentList|Args "
      L"DisableNameChecking! NoClobber|NoOverwrite! Scope" },
    { L"Invoke-Command", cmd_invoke_command, NULL, L"ScriptBlock|Command:0 ArgumentList|Args InputObject NoNewScope! "
      L"ComputerName|Cn Credential FilePath Session AsJob!" },
    { L"Invoke-Expression", cmd_invoke_expression, NULL, L"Command:0" },
    { L"Invoke-Item", cmd_invoke_item, NULL, PATHS },
    { L"Invoke-RestMethod", cmd_web_request, NULL, L"Uri:0 Method Headers Body ContentType OutFile UseBasicParsing! "
      L"UserAgent TimeoutSec PassThru! Credential UseDefaultCredentials! WebSession SessionVariable Proxy "
      L"MaximumRedirection DisableKeepAlive! InFile Certificate" },
    { L"Invoke-WebRequest", cmd_web_request, NULL, L"Uri:0 Method Headers Body ContentType OutFile UseBasicParsing! "
      L"UserAgent TimeoutSec PassThru! Credential UseDefaultCredentials! WebSession SessionVariable Proxy "
      L"MaximumRedirection DisableKeepAlive! InFile Certificate" },
    { L"Join-Path", cmd_join_path, NULL, L"Path|PSPath:0 ChildPath:1 Resolve! Credential" },
    { L"Measure-Command", cmd_measure_command, NULL, L"Expression:0 InputObject" },
    { L"Measure-Object", cmd_measure, NULL, L"Property:0 Sum! Average! Maximum! Minimum! Line! Word! Character! "
      L"IgnoreWhiteSpace! InputObject" },
    { L"Move-Item", cmd_move_item, NULL, PATHS L"Destination:1 PassThru!" },
    { L"New-Alias", cmd_alias, NULL, L"Name:0 Value:1 Description Option PassThru! Scope Force!" },
    { L"New-Event", cmd_new_event, NULL, L"SourceIdentifier:0 Sender:1 EventArguments:2 MessageData:3" },
    { L"New-Item", cmd_new_item, NULL, L"Path:0 Name ItemType|Type Value|Target Force! Credential" },
    { L"New-ItemProperty", cmd_set_item_property, NULL, L"Path:0 Name|PSProperty:1 LiteralPath|PSPath|LP "
      L"PropertyType|Type Value Force! Filter Include Exclude Credential InputObject PassThru!" },
    { L"New-Object", cmd_new_object, NULL, L"TypeName:0 ArgumentList|Args:1 Property ComObject Strict!" },
    { L"New-PSDrive", cmd_drives, NULL, L"Name:0 PSProvider:1 Root:2 Description Scope Persist! Credential" },
    { L"New-PSSession", cmd_new_pssession, NULL, L"ComputerName|Cn:0 Credential Name Port UseSSL! ConfigurationName "
      L"ApplicationName ThrottleLimit Authentication SessionOption CertificateThumbprint ConnectionUri|URI|CU "
      L"Session EnableNetworkAccess! VMName VMId ContainerId RunAsAdministrator!" },
    { L"New-TimeSpan", cmd_new_timespan, NULL, L"Start|LastWriteTime:0 End:1 Days Hours Minutes Seconds" },
    { L"New-Variable", cmd_variable, NULL, L"Name:0 Value:1 Description Option Visibility Force! PassThru! Scope" },
    { L"Out-Default", cmd_out_host, NULL, L"InputObject Transcript!" },
    { L"Out-File", cmd_out_file, NULL, L"FilePath:0 Encoding:1 LiteralPath|PSPath Append! Force! "
      L"NoClobber|NoOverwrite! Width NoNewline! InputObject" },
    { L"Out-Host", cmd_out_host, NULL, L"Paging! InputObject" },
    { L"Out-Null", cmd_nothing, item_nothing, L"InputObject:0" },
    { L"Out-String", cmd_out_string, NULL, L"Stream! Width InputObject" },
    { L"Pop-Location", cmd_location, NULL, L"Path LiteralPath PassThru! StackName" },
    { L"Push-Location", cmd_location, NULL, L"Path:0 LiteralPath|PSPath|LP PassThru! StackName" },
    { L"Read-Host", cmd_read_host, NULL, L"Prompt:0 AsSecureString!" },
    { L"Receive-Job", cmd_receive_job, NULL, L"Job:0 Id Name InstanceId Location ComputerName Session Keep! "
      L"NoRecurse! Force! Wait! AutoRemoveJob! WriteEvents! WriteJobInResults!" },
    { L"Register-EngineEvent", cmd_register_engine_event, NULL, L"SourceIdentifier:0 Action:1 MessageData "
      L"SupportEvent! Forward! MaxTriggerCount" },
    { L"Register-ObjectEvent", cmd_register_object_event, NULL, L"InputObject:0 EventName:1 SourceIdentifier:2 "
      L"Action:3 MessageData SupportEvent! Forward! MaxTriggerCount" },
    { L"Remove-Event", cmd_remove_event, NULL, L"SourceIdentifier:0 EventIdentifier" },
    { L"Remove-Item", cmd_remove_item, NULL, PATHS L"Recurse! Stream" },
    { L"Remove-ItemProperty", cmd_remove_item_property, NULL,
      L"Path:0 Name|PSProperty:1 LiteralPath|PSPath|LP Force! Filter Include Exclude Credential NewName" },
    { L"Remove-Job", cmd_remove_job, NULL, L"Job:0 Id Name InstanceId State Command Filter Force!" },
    { L"Remove-Module", cmd_nothing, NULL, L"Name:0 Force! FullyQualifiedName ModuleInfo" },
    { L"Remove-PSDrive", cmd_drives, NULL, L"Name:0 PSProvider Scope Force! LiteralName" },
    { L"Remove-PSSession", cmd_nothing, item_nothing, L"Session:0 Id ComputerName|Cn Name InstanceId" },
    { L"Remove-Variable", cmd_variable, NULL, L"Name:0 Include Exclude Force! Scope" },
    { L"Rename-Item", cmd_move_item, NULL, L"Path:0 NewName:1 LiteralPath|PSPath|LP Force! PassThru! Credential" },
    { L"Rename-ItemProperty", cmd_remove_item_property, NULL,
      L"Path:0 Name:1 NewName:2 LiteralPath|PSPath|LP PassThru! Force! Filter Include Exclude Credential" },
    { L"Resolve-Path", cmd_resolve_path, NULL, L"Path:0 LiteralPath|PSPath|LP Relative! Credential" },
    { L"Restart-Service", cmd_service, NULL, L"Name|ServiceName:0 DisplayName Force! PassThru! Include Exclude "
      L"InputObject" },
    { L"Select-Object", cmd_select, item_select, L"Property:0 ExcludeProperty ExpandProperty Unique! Last First Skip "
      L"SkipLast Wait! Index InputObject" },
    { L"Select-String", cmd_select_string, NULL, L"Pattern:0 Path:1 LiteralPath|PSPath SimpleMatch! CaseSensitive! "
      L"Quiet! List! Include Exclude NotMatch! AllMatches! Encoding Context InputObject" },
    { L"Set-Alias", cmd_alias, NULL, L"Name:0 Value:1 Description Option PassThru! Scope Force!" },
    { L"Set-Content", cmd_set_content, NULL, PATHS L"Value:1 PassThru! NoNewline! Encoding Stream" },
    { L"Set-ExecutionPolicy", cmd_set_execution_policy, NULL, L"ExecutionPolicy:0 Scope:1 Force!" },
    { L"Set-Item", cmd_set_item, NULL, PATHS L"Value:1 PassThru!" },
    { L"Set-ItemProperty", cmd_set_item_property, NULL, L"Path:0 Name|PSProperty:1 Value:2 LiteralPath|PSPath|LP "
      L"Type InputObject PassThru! Force! Filter Include Exclude Credential" },
    { L"Set-Location", cmd_location, NULL, L"Path:0 LiteralPath|PSPath|LP PassThru! StackName" },
    { L"Set-Service", cmd_service, NULL, L"Name|ServiceName:0 DisplayName Description StartupType|StartMode Status "
      L"PassThru! ComputerName InputObject" },
    { L"Set-StrictMode", cmd_nothing, NULL, L"Version Off!" },
    { L"Set-Variable", cmd_variable, NULL, L"Name:0 Value:1 Include Exclude Description Option Force! Visibility "
      L"PassThru! Scope" },
    { L"Sort-Object", cmd_sort, NULL, L"Property:0 Descending! Unique! InputObject Culture CaseSensitive!" },
    { L"Split-Path", cmd_split_path, NULL, L"Path:0 LiteralPath|PSPath Parent! Leaf! Qualifier! NoQualifier! "
      L"IsAbsolute! Resolve! Credential" },
    { L"Start-BitsTransfer", cmd_bits_transfer, NULL, L"Source:0 Destination:1 Description DisplayName Priority "
      L"TransferType Asynchronous! RetryInterval RetryTimeout" },
    { L"Start-Job", cmd_start_job, NULL, L"ScriptBlock|Command:0 InitializationScript:1 Name Credential FilePath "
      L"LiteralPath|PSPath Authentication RunAs32! PSVersion InputObject ArgumentList|Args DefinitionName "
      L"DefinitionPath Type" },
    { L"Start-Process", cmd_start_process, NULL, L"FilePath|PSPath:0 ArgumentList|Args:1 Credential WorkingDirectory "
      L"LoadUserProfile|Lup! NoNewWindow|nnw! PassThru! RedirectStandardError|RSE RedirectStandardInput|RSI "
      L"RedirectStandardOutput|RSO Verb WindowStyle Wait! UseNewEnvironment!" },
    { L"Start-Service", cmd_service, NULL, L"Name|ServiceName:0 DisplayName PassThru! Include Exclude InputObject" },
    { L"Start-Sleep", cmd_start_sleep, NULL, L"Seconds:0 Milliseconds" },
    { L"Start-Transcript", cmd_transcript, NULL, L"Path:0 LiteralPath|PSPath Append! Force! NoClobber|NoOverwrite! "
      L"IncludeInvocationHeader! OutputDirectory" },
    { L"Stop-Job", cmd_stop_job, NULL, L"Job:0 Id Name InstanceId State Filter PassThru!" },
    { L"Stop-Process", cmd_stop_process, NULL, L"Id:0 Name|ProcessName InputObject PassThru! Force!" },
    { L"Stop-Service", cmd_service, NULL, L"Name|ServiceName:0 DisplayName Force! NoWait! PassThru! Include Exclude "
      L"InputObject" },
    { L"Stop-Transcript", cmd_transcript, NULL, L"" },
    { L"Tee-Object", cmd_tee_object, NULL, L"FilePath:0 Variable Append! LiteralPath InputObject" },
    { L"Test-Path", cmd_test_path, NULL, L"Path:0 LiteralPath|PSPath|LP Filter Include Exclude PathType|Type "
      L"IsValid! Credential OlderThan NewerThan" },
    { L"Test-WSMan", cmd_test_wsman, NULL, L"ComputerName:0 Authentication Port UseSSL! ApplicationName Credential "
      L"CertificateThumbprint" },
    { L"Unblock-File", cmd_unblock_file, NULL, L"Path:0 LiteralPath|PSPath" },
    { L"Unregister-Event", cmd_unregister_event, NULL, L"SourceIdentifier:0 SubscriptionId|Id Force!" },
    { L"Wait-Event", cmd_wait_event, NULL, L"SourceIdentifier:0 Timeout" },
    { L"Wait-Job", cmd_wait_job, NULL, L"Job:0 Id Name InstanceId State Filter Any! Timeout|TimeoutSec Force!" },
    { L"Wait-Process", cmd_wait_process, NULL, L"Name|ProcessName:0 Id|PID|ProcessId Timeout|TimeoutSec InputObject" },
    { L"Where-Object", cmd_where, item_where, L"FilterScript|Property:0 Value:1 EQ|IEQ! CEQ! NE|INE! CNE! GT|IGT! "
      L"CGT! GE|IGE! CGE! LT|ILT! CLT! LE|ILE! CLE! Like|ILike! CLike! NotLike|INotLike! CNotLike! Match|IMatch! "
      L"CMatch! NotMatch|INotMatch! CNotMatch! Contains|IContains! CContains! NotContains|INotContains! "
      L"CNotContains! In|IIn! CIn! NotIn|INotIn! CNotIn! Is! IsNot! InputObject" },
    { L"Write-Debug", cmd_write_message, NULL, L"Message|Msg:0" },
    { L"Write-Error", cmd_write_error, NULL, L"Message|Msg:0 Exception ErrorRecord Category ErrorId TargetObject "
      L"RecommendedAction CategoryActivity|Activity CategoryReason|Reason CategoryTargetName|TargetName "
      L"CategoryTargetType|TargetType" },
    { L"Write-Host", cmd_write_host, NULL, L"Object:0* NoNewline! Separator ForegroundColor BackgroundColor" },
    { L"Write-Information", cmd_write_message, NULL, L"Message|MessageData|Msg:0 Tags:1" },
    { L"Write-Output", cmd_write_output, NULL, L"InputObject:0* NoEnumerate!" },
    { L"Write-Progress", cmd_nothing, NULL, L"Activity:0 Status:1 Id:2 PercentComplete SecondsRemaining "
      L"CurrentOperation ParentId Completed! SourceId" },
    { L"Write-Verbose", cmd_write_message, NULL, L"Message|Msg:0" },
    { L"Write-Warning", cmd_write_message, NULL, L"Message|Msg:0" },
};

const unsigned int cmdlet_count = ARRAY_SIZE(cmdlets);
