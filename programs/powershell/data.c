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

/* objects as data: CSV and Compare-Object, as Windows PowerShell 5.1 does them */

/* the items of -InputObject, or what came from the pipeline */
static struct value *input_items( struct call *c )
{
    struct value *input = arg( c, L"InputObject" ), *list;
    if (!input || c->input->count) return c->input;
    if (input->type == V_ARRAY) return input;
    list = new_array();
    array_add( list, input );
    return list;
}

/* CSV */

/* what .NET's ToString() of a property's value gives; NULL for null */
static WCHAR *csv_text( struct value *v )
{
    switch (v->type)
    {
    case V_NULL: return NULL;
    case V_DATE: return format_date( v, L"G" );
    case V_ARRAY: case V_HASH: return xstrdup( type_name( v ) );
    default: return to_string( v );
    }
}

static WCHAR csv_delimiter( struct call *c )
{
    struct value *v = arg( c, L"Delimiter" );
    WCHAR list[8];
    if (v) return v->type == V_CHAR ? (WCHAR)v->i : *to_string( v );
    if (flag_arg( c, L"UseCulture" ) && GetLocaleInfoW( LOCALE_USER_DEFAULT, LOCALE_SLIST, list, ARRAY_SIZE(list) ))
        return list[0];
    return ',';
}

/* the property names of an object as CSV has them */
static struct value *csv_names( struct value *v )
{
    if (v->type == V_HASH)
    {
        static const WCHAR *const names[] = { L"IsReadOnly", L"IsFixedSize", L"IsSynchronized", L"Keys", L"Values",
                                              L"SyncRoot", L"Count" };
        struct value *list = new_array();
        unsigned int i;
        for (i = 0; i < ARRAY_SIZE(names); i++) array_add( list, new_string( names[i] ) );
        return list;
    }
    return property_names( v );
}

static struct value *csv_member( struct value *v, const WCHAR *name )
{
    if (v->type == V_HASH)
    {
        if (one_of( name, L"IsReadOnly|IsFixedSize|IsSynchronized" )) return new_bool( FALSE );
        if (same( name, L"Keys" )) return new_string( L"System.Collections.Hashtable+KeyCollection" );
        if (same( name, L"Values" )) return new_string( L"System.Collections.Hashtable+ValueCollection" );
        if (same( name, L"SyncRoot" )) return new_string( L"System.Object" );
        if (same( name, L"Count" )) return new_int( v->hash_count );
        return null;
    }
    return member_of( v, name );
}

static void csv_field( struct text *t, const WCHAR *s )
{
    if (!s) return;
    text_char( t, '"' );
    for (; *s; s++)
    {
        if (*s == '"') text_char( t, '"' );
        text_char( t, *s );
    }
    text_char( t, '"' );
}

/* the state of ConvertTo-Csv and Export-Csv between items: state[0] the names, state[1] the lines */
static void csv_object( struct call *c, struct value *v, BOOL header )
{
    WCHAR delimiter = csv_delimiter( c );
    struct value *names = c->state[0];
    struct text t = { NULL };
    unsigned int i;

    if (v->type == V_NULL) return;
    if (!names)
    {
        names = c->state[0] = csv_names( v );
        if (header)
        {
            if (!flag_arg( c, L"NoTypeInformation" ))
                array_add( c->state[1], new_string( format( L"#TYPE %s", type_name( v ) ) ) );
            for (i = 0; i < names->count; i++)
            {
                if (i) text_char( &t, delimiter );
                csv_field( &t, item( names, i )->s );
            }
            array_add( c->state[1], new_string( text_get( &t ) ) );
            memset( &t, 0, sizeof(t) );
        }
    }
    for (i = 0; i < names->count; i++)
    {
        WCHAR *name = to_string( item( names, i ) );
        struct value *value = v->type == V_HASH ? csv_member( v, name ) : get_member_quietly( v, name );
        if (i) text_char( &t, delimiter );
        if (value) csv_field( &t, csv_text( value ) );
    }
    array_add( c->state[1], new_string( text_get( &t ) ) );
}

void item_convert_to_csv( struct call *c, struct value *v )
{
    unsigned int i;
    if (!c->state[1]) c->state[1] = new_array();
    csv_object( c, v, TRUE );
    for (i = 0; i < c->state[1]->count; i++) emit( c, item( c->state[1], i ) );
    c->state[1]->count = 0;
}

void cmd_convert_to_csv( struct call *c )
{
    struct value *input = arg( c, L"InputObject" );
    if (!c->has_input && input) item_convert_to_csv( c, input );
}

static void add_field( struct value *fields, struct text *current )
{
    array_add( fields, new_string( text_get( current ) ) );
    memset( current, 0, sizeof(*current) );
}

/* adds what follows up to the delimiter or the end of the line (without white space at its ends with trim); TRUE if
 * the record ends there */
static BOOL rest_of_field( const WCHAR **pos, struct text *current, WCHAR delimiter, BOOL trim )
{
    const WCHAR *p = *pos, *start = p;
    BOOL end = FALSE;

    while (*p && *p != delimiter && *p != '\r' && *p != '\n') p++;
    text_add( current, trim ? trimmed( start, p ) : xstrndup( start, p - start ) );
    if (*p == delimiter) p++;
    else
    {
        end = TRUE;
        if (*p == '\r') p++;
        if (*p == '\n' && p[-1] != '\n') p++;
    }
    *pos = p;
    return end;
}

/* the fields of the next record of a text, as Windows PowerShell reads them: white space in front of a field is
 * dropped, a quote opens a quoted part only at the start of a field; NULL at the end */
static struct value *csv_record( const WCHAR **pos, WCHAR delimiter )
{
    const WCHAR *p = *pos;
    struct value *fields;
    struct text current = { NULL };
    BOOL quoted = FALSE;

    if (!*p) return NULL;
    fields = new_array();
    for (;;)
    {
        WCHAR ch = *p;
        if (!ch)
        {
            if (current.len) add_field( fields, &current );
            break;
        }
        p++;
        if (ch == delimiter && !quoted) add_field( fields, &current );
        else if (ch == '"')
        {
            BOOL closing = quoted;
            if (quoted && *p == '"') { text_char( &current, '"' ); p++; continue; }
            if (!quoted && !current.len) { quoted = TRUE; continue; }
            if (!quoted) text_char( &current, ch );
            quoted = FALSE;
            if (rest_of_field( &p, &current, delimiter, closing ))
            {
                add_field( fields, &current );
                break;
            }
            add_field( fields, &current );
        }
        else if ((ch == ' ' || ch == '\t') && !quoted)
        {
            if (!current.len) continue;
            text_char( &current, ch );
            if (rest_of_field( &p, &current, delimiter, TRUE ))
            {
                add_field( fields, &current );
                break;
            }
            add_field( fields, &current );
        }
        else if ((ch == '\r' || ch == '\n') && !quoted)
        {
            if (ch == '\r' && *p == '\n') p++;
            add_field( fields, &current );
            break;
        }
        else text_char( &current, ch );
    }
    *pos = p;
    return fields;
}

/* objects of CSV text; names: the header, or NULL to take it from the text */
static void csv_parse( struct call *c, const WCHAR *text, struct value *names )
{
    WCHAR delimiter = csv_delimiter( c );
    const WCHAR *p = text;
    struct value *fields;
    BOOL warned = FALSE;
    unsigned int i, j;

    while (*p == '\r' || *p == '\n') p++;
    if (starts_with( p, L"#TYPE" ))
    {
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    if (!names)
    {
        do fields = csv_record( &p, delimiter ); while (fields && fields->count == 1 && !*item( fields, 0 )->s);
        if (!fields) return;
        names = fields;
    }
    names = convert_to( names, L"System.String[]" );
    for (i = 0; i < names->count; i++)
    {
        if (item( names, i )->type == V_NULL || !*to_string( item( names, i ) ))
        {
            names->items[i] = new_string( format( L"H%u", i + 1 ) );
            if (!warned)
            {
                struct value *msg = new_string( L"One or more headers were not specified. Default names starting with "
                                                L"\"H\" have been used in place of any missing headers." );
                if (ctx.streams[3]) ctx.streams[3]->write( ctx.streams[3], msg );
                else if (!one_of( to_string( get_variable( L"WarningPreference" ) ), L"SilentlyContinue|Ignore" ))
                {
                    host_flush_tables();
                    host_write( format( L"WARNING: %s\r\n", msg->s ) );
                }
                warned = TRUE;
            }
        }
        for (j = 0; j < i; j++)
            if (same( to_string( item( names, j ) ), to_string( item( names, i ) ) ))
                throw_error( L"System.Management.Automation.ExtendedTypeSystemException", L"NotSpecified",
                             L"AlreadyPresentPSMemberInfoInternalCollectionAdd", null,
                             L"The member \"%s\" is already present.", to_string( item( names, i ) ) );
    }
    while ((fields = csv_record( &p, delimiter )))
    {
        struct value *obj;
        if (fields->count == 1 && !*item( fields, 0 )->s) continue;
        if (!fields->count) continue;
        obj = new_object( custom_object );
        for (i = 0; i < names->count; i++)
            object_set( obj, to_string( item( names, i ) ), i < fields->count ? item( fields, i ) : null );
        emit( c, obj );
    }
}

void cmd_convert_from_csv( struct call *c )
{
    struct value *input = input_items( c );
    struct text t = { NULL };
    unsigned int i;

    for (i = 0; i < input->count; i++)
    {
        if (item( input, i )->type == V_NULL) continue;
        text_add( &t, to_string( item( input, i ) ) );
        text_add( &t, L"\r\n" );
    }
    csv_parse( c, text_get( &t ), arg( c, L"Header" ) );
}

void cmd_import_csv( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;

    for (i = 0; i < paths->count; i++)
    {
        WCHAR *path = item( paths, i )->s;
        DWORD size;
        char *data = read_file( path, &size );
        if (!data)
        {
            WCHAR *message;
            const WCHAR *exception = file_exception( GetLastError(), path, &message );
            write_error( exception, L"OpenError", L"FileOpenFailure", new_string( path ), L"%s", message );
            continue;
        }
        csv_parse( c, decode_text( data, size, parse_encoding( arg( c, L"Encoding" ), CP_ACP ).cp ),
                   arg( c, L"Header" ) );
    }
}

/* the names of an existing CSV file's header, NULL if it has none; *cp: its encoding */
static struct value *csv_file_header( const WCHAR *path, WCHAR delimiter, UINT *cp )
{
    DWORD size;
    char *data = read_file( path, &size );
    const WCHAR *p;
    WCHAR *text;
    struct value *fields;

    if (!data || !size) return NULL;
    if (size >= 2 && (BYTE)data[0] == 0xff && (BYTE)data[1] == 0xfe) *cp = 1200;
    else if (size >= 2 && (BYTE)data[0] == 0xfe && (BYTE)data[1] == 0xff) *cp = 1201;
    else if (size >= 3 && (BYTE)data[0] == 0xef && (BYTE)data[1] == 0xbb && (BYTE)data[2] == 0xbf) *cp = CP_UTF8;
    p = text = decode_text( data, size, *cp );
    while (*p == '\r' || *p == '\n') p++;
    if (starts_with( p, L"#TYPE" )) { while (*p && *p != '\n') p++; if (*p) p++; }
    fields = csv_record( &p, delimiter );
    return fields && fields->count ? fields : NULL;
}

/* the file of Export-Csv; with -Append to a file that has a header, state[2] is that header */
static WCHAR *export_path( struct call *c, struct encoding *encoding )
{
    struct value *paths;
    WCHAR *path;

    if (!arg( c, L"Path" ) && !arg( c, L"LiteralPath" ))
        throw_error( L"System.Management.Automation.PSInvalidOperationException", L"InvalidArgument",
                     L"CannotSpecifyPathAndLiteralPath", null,
                     L"You must specify either the -Path or -LiteralPath parameters, but not both." );
    paths = target_paths( c, TRUE );
    path = item( paths, 0 )->s;
    *encoding = parse_encoding( arg( c, L"Encoding" ), 20127 );
    if (!c->state[1])
    {
        BOOL exists = GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES;
        c->state[1] = new_array();
        if (exists && flag_arg( c, L"NoClobber" ) && !flag_arg( c, L"Append" ))
            throw_error( L"System.IO.IOException", L"ResourceExists", L"NoClobber", new_string( path ),
                         L"The file '%s' already exists.", path );
        if (exists && flag_arg( c, L"Append" ))
        {
            UINT cp = encoding->cp;
            struct value *header = csv_file_header( path, csv_delimiter( c ), &cp );
            if (header)
            {
                header->class_name = path;
                c->state[2] = header;
                if (!arg( c, L"Encoding" )) c->state[2]->kind = cp == 1200 ? 1 : cp == 1201 ? 2 : cp == CP_UTF8 ? 3 : 0;
            }
        }
    }
    if (c->state[2] && !arg( c, L"Encoding" ) && c->state[2]->kind)
        encoding->cp = c->state[2]->kind == 1 ? 1200 : c->state[2]->kind == 2 ? 1201 : CP_UTF8;
    return path;
}

void item_export_csv( struct call *c, struct value *v )
{
    struct encoding encoding;

    if (!c->state[1]) export_path( c, &encoding );
    if (v->type == V_NULL) return;
    if (!c->state[0] && c->state[2])  /* the rows go below the file's header, in its columns */
    {
        struct value *names = c->state[2];
        unsigned int i;
        for (i = 0; i < names->count; i++)
        {
            WCHAR *name = to_string( item( names, i ) );
            if (v->type == V_OBJECT && !get_member( v, name ) && !flag_arg( c, L"Force" ))
                throw_error( L"System.InvalidOperationException", L"InvalidData",
                             L"CannotAppendCsvWithMismatchedPropertyNames", v,
                             L"Cannot append CSV content to the following file: %s. The appended object does not have "
                             L"a property that corresponds to the following column: %s. To continue with mismatched "
                             L"properties, add the -Force parameter, and then retry the command.",
                             names->class_name, name );
        }
        c->state[0] = names;
    }
    csv_object( c, v, TRUE );
}

void cmd_export_csv( struct call *c )
{
    struct value *input = arg( c, L"InputObject" );
    struct encoding encoding;
    WCHAR *path = export_path( c, &encoding );
    struct text t = { NULL };
    unsigned int i;

    if (!c->has_input && input) item_export_csv( c, input );
    for (i = 0; i < c->state[1]->count; i++)
    {
        text_add( &t, item( c->state[1], i )->s );
        text_add( &t, L"\r\n" );
    }
    if (!write_text( path, text_get( &t ), t.len, encoding, flag_arg( c, L"Append" ) ))
    {
        WCHAR *message;
        const WCHAR *exception = file_exception( GetLastError(), path, &message );
        throw_error( exception, L"OpenError", L"FileOpenFailure", new_string( path ), L"%s", message );
    }
}

/* Compare-Object */

struct compare_entry
{
    struct value *v;
    struct value **keys;
};

static int compare_keys( struct call *c, struct compare_entry *a, struct compare_entry *b, unsigned int count )
{
    BOOL cs = flag_arg( c, L"CaseSensitive" );
    unsigned int i;

    for (i = 0; i < count; i++)
    {
        struct value *x = a->keys[i], *y = b->keys[i];
        int order = 0;
        if (x->type == V_NULL && y->type == V_NULL) continue;
        if ((x->type == V_OBJECT && !one_of( x->class_name, L"System.Version|System.Guid" )) ||
            x->type == V_HASH || x->type == V_ARRAY || x->type == V_BLOCK || x->type == V_COM)
            order = x == y || (x->type == V_OBJECT && y->type == V_OBJECT && x->obj == y->obj) ? 0 :
                collate_text( to_string( x ), to_string( y ), !cs );
        else if (!compare_scalars( x, y, cs, TRUE, &order ))
            order = collate_text( to_string( x ), to_string( y ), !cs );
        if (order) return order;
    }
    return 0;
}

struct comparison
{
    struct call *c;
    struct value *props;
    unsigned int keys;
    struct compare_entry *refs;
    unsigned int ref_count, ref_index;
    struct compare_entry **ref_backlog, **diff_backlog;
    unsigned int ref_backlog_count, diff_backlog_count;
    LONGLONG window;
};

static struct compare_entry *compare_entry( struct comparison *cmp, struct value *v )
{
    struct compare_entry *e = xalloc( sizeof(*e) );
    unsigned int i;
    e->v = v;
    e->keys = xalloc( cmp->keys * sizeof(*e->keys) );
    for (i = 0; i < cmp->keys; i++)
        e->keys[i] = list_count( cmp->props ) ? calculated_value( list_item( cmp->props, i ), v ) : v;
    return e;
}

static void compare_emit( struct comparison *cmp, struct compare_entry *e, const WCHAR *side )
{
    struct call *c = cmp->c;
    struct value *obj;
    unsigned int i;

    if (flag_arg( c, L"PassThru" ))
    {
        obj = e->v;
        if (obj->type == V_OBJECT) object_set( obj, L"SideIndicator", new_string( side ) );
        emit( c, obj );
        return;
    }
    obj = new_object( custom_object );
    if (!list_count( cmp->props )) object_set( obj, L"InputObject", e->v );
    else
        for (i = 0; i < cmp->keys; i++)
            object_set( obj, calculated_name( list_item( cmp->props, i ) ), e->keys[i] == &empty_value ? null :
                        e->keys[i] );
    object_set( obj, L"SideIndicator", new_string( side ) );
    emit( c, obj );
}

static void emit_match( struct comparison *cmp, struct compare_entry *e )
{
    if (flag_arg( cmp->c, L"IncludeEqual" )) compare_emit( cmp, e, L"==" );
}

static void emit_different( struct comparison *cmp, struct compare_entry *e, const WCHAR *side )
{
    if (!flag_arg( cmp->c, L"ExcludeDifferent" )) compare_emit( cmp, e, side );
}

static struct compare_entry *match_and_remove( struct comparison *cmp, struct compare_entry *e,
                                               struct compare_entry **list, unsigned int *count )
{
    unsigned int i;
    if (!e) return NULL;
    for (i = 0; i < *count; i++)
    {
        struct compare_entry *found = list[i];
        if (compare_keys( cmp->c, e, found, cmp->keys )) continue;
        memmove( list + i, list + i + 1, (*count - i - 1) * sizeof(*list) );
        (*count)--;
        return found;
    }
    return NULL;
}

static void add_backlog( struct comparison *cmp, struct compare_entry *e, struct compare_entry ***list,
                         unsigned int *count, const WCHAR *side )
{
    struct compare_entry **bigger;
    if (*count >= cmp->window)
    {
        emit_different( cmp, (*list)[0], side );
        memmove( *list, *list + 1, (*count - 1) * sizeof(**list) );
        (*count)--;
    }
    bigger = xalloc( (*count + 1) * sizeof(*bigger) );
    if (*count) memcpy( bigger, *list, *count * sizeof(*bigger) );
    bigger[(*count)++] = e;
    *list = bigger;
}

/* the order of Windows PowerShell: an item is compared with the reference item at its place, then with the backlogs
 * of the items that had no partner yet */
static void compare_one( struct comparison *cmp, struct compare_entry *diff )
{
    struct compare_entry *ref, *found;

    if (cmp->ref_index < cmp->ref_count)
    {
        ref = &cmp->refs[cmp->ref_index++];
        if (diff && !compare_keys( cmp->c, ref, diff, cmp->keys )) { emit_match( cmp, ref ); return; }
        if ((found = match_and_remove( cmp, diff, cmp->ref_backlog, &cmp->ref_backlog_count )))
        {
            emit_match( cmp, found );
            diff = NULL;
        }
        if ((found = match_and_remove( cmp, ref, cmp->diff_backlog, &cmp->diff_backlog_count )))
        {
            emit_match( cmp, ref );
            ref = NULL;
        }
        if (diff) add_backlog( cmp, diff, &cmp->diff_backlog, &cmp->diff_backlog_count, L"=>" );
        if (ref) add_backlog( cmp, ref, &cmp->ref_backlog, &cmp->ref_backlog_count, L"<=" );
    }
    else if (diff)
    {
        if ((found = match_and_remove( cmp, diff, cmp->ref_backlog, &cmp->ref_backlog_count ))) emit_match( cmp, found );
        else add_backlog( cmp, diff, &cmp->diff_backlog, &cmp->diff_backlog_count, L"=>" );
    }
}

void cmd_compare_object( struct call *c )
{
    struct value *reference = arg( c, L"ReferenceObject" ), *difference = arg( c, L"DifferenceObject" ), *window;
    struct comparison cmp = { c };
    unsigned int i;

    if (!reference || (!difference && !c->has_input))
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: %s.",
                     reference ? L"DifferenceObject" : L"ReferenceObject" );
    if (reference->type == V_NULL || (difference && difference->type == V_NULL && !c->has_input))
        throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationErrorNullNotAllowed", null,
                     L"Cannot bind argument to parameter '%s' because it is null.",
                     reference->type == V_NULL ? L"ReferenceObject" : L"DifferenceObject" );
    window = arg( c, L"SyncWindow" );
    cmp.window = window ? to_int( window ) : INT_MAX;
    if (cmp.window < 0)
        throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationError", null,
                     L"Cannot validate argument on parameter 'SyncWindow'. The %s argument is less than the minimum "
                     L"allowed range of 0. Supply an argument that is greater than or equal to 0 and then try the "
                     L"command again.", to_string( window ) );
    cmp.props = arg( c, L"Property" );
    cmp.keys = max( list_count( cmp.props ), 1 );
    cmp.ref_count = list_count( reference );
    cmp.refs = xalloc( (cmp.ref_count + 1) * sizeof(*cmp.refs) );
    for (i = 0; i < cmp.ref_count; i++) cmp.refs[i] = *compare_entry( &cmp, list_item( reference, i ) );
    if (c->has_input) difference = c->input;
    for (i = 0; i < list_count( difference ); i++) compare_one( &cmp, compare_entry( &cmp, list_item( difference, i ) ) );
    while (cmp.ref_index < cmp.ref_count) compare_one( &cmp, NULL );
    for (i = 0; i < cmp.diff_backlog_count; i++) emit_different( &cmp, cmp.diff_backlog[i], L"=>" );
    for (i = 0; i < cmp.ref_backlog_count; i++) emit_different( &cmp, cmp.ref_backlog[i], L"<=" );
}

/* CLIXML: objects as the PowerShell serializer writes them, for Export-Clixml, Import-Clixml and jobs. What comes back
 * is a deserialized object: primitive values, collections and hash tables as they were, other objects as property
 * bags whose type name has "Deserialized." in front. */

struct xml_writer
{
    struct text t;
    struct value *objects;              /* the objects written, for references */
    struct value *types;                /* the type lists written */
    unsigned int level;
    BOOL pretty;
};

static void xml_escaped( struct text *t, const WCHAR *s )
{
    for (; *s; s++)
    {
        if (*s == '&') text_add( t, L"&amp;" );
        else if (*s == '<') text_add( t, L"&lt;" );
        else if (*s == '>') text_add( t, L"&gt;" );
        else if (*s < 0x20 || *s == 0xfffe || *s == 0xffff ||
                 (*s == '_' && s[1] == 'x' && iswxdigit( s[2] ) && iswxdigit( s[3] ) && iswxdigit( s[4] ) &&
                  iswxdigit( s[5] ) && s[6] == '_'))
            text_add( t, format( L"_x%04X_", *s ) );
        else text_char( t, *s );
    }
}

static void xml_line( struct xml_writer *w, const WCHAR *s )
{
    if (w->pretty) text_pad( &w->t, w->level * 2 );
    text_add( &w->t, s );
    if (w->pretty) text_add( &w->t, L"\r\n" );
}

static WCHAR *name_attribute( const WCHAR *name )
{
    struct text t = { NULL };
    if (!name) return xstrdup( L"" );
    text_add( &t, L" N=\"" );
    for (; *name; name++)
    {
        if (*name == '"') text_add( &t, L"&quot;" );
        else if (*name == '&') text_add( &t, L"&amp;" );
        else if (*name == '<') text_add( &t, L"&lt;" );
        else text_char( &t, *name );
    }
    text_char( &t, '"' );
    return text_get( &t );
}

static void xml_element( struct xml_writer *w, const WCHAR *tag, const WCHAR *name, const WCHAR *value )
{
    struct text t = { NULL };
    text_add( &t, format( L"<%s%s>", tag, name_attribute( name ) ) );
    xml_escaped( &t, value );
    text_add( &t, format( L"</%s>", tag ) );
    xml_line( w, text_get( &t ) );
}

static WCHAR *xml_date( struct value *v )
{
    struct date d;
    WCHAR *s;
    get_date( v->i, &d );
    s = format( L"%04d-%02d-%02dT%02d:%02d:%02d.%07d", d.year, d.month, d.day, d.hour, d.minute, d.second, d.fraction );
    if (v->kind == D_UTC) return format( L"%sZ", s );
    if (v->kind == D_LOCAL)
    {
        LONGLONG offset = (v->i - local_to_utc( v->i )) / (60 * TICKS_PER_SECOND);
        return format( L"%s%c%02d:%02d", s, offset < 0 ? '-' : '+', (int)(llabs( offset ) / 60), (int)(llabs( offset ) % 60) );
    }
    return s;
}

static WCHAR *xml_duration( LONGLONG ticks )
{
    struct text t = { NULL };
    ULONGLONG u = ticks < 0 ? -ticks : ticks;
    if (ticks < 0) text_char( &t, '-' );
    text_char( &t, 'P' );
    if (u >= TICKS_PER_DAY) text_add( &t, format( L"%I64uD", u / TICKS_PER_DAY ) );
    text_char( &t, 'T' );
    if (u / (3600 * TICKS_PER_SECOND) % 24) text_add( &t, format( L"%dH", (int)(u / (3600 * TICKS_PER_SECOND) % 24) ) );
    if (u / (60 * TICKS_PER_SECOND) % 60) text_add( &t, format( L"%dM", (int)(u / (60 * TICKS_PER_SECOND) % 60) ) );
    if (u % (60 * TICKS_PER_SECOND) || u < TICKS_PER_SECOND)
    {
        text_add( &t, format( L"%d", (int)(u / TICKS_PER_SECOND % 60) ) );
        if (u % TICKS_PER_SECOND)
        {
            WCHAR *f = format( L"%07d", (int)(u % TICKS_PER_SECOND) );
            size_t len = wcslen( f );
            while (len && f[len - 1] == '0') f[--len] = 0;
            text_add( &t, format( L".%s", f ) );
        }
        text_char( &t, 'S' );
    }
    return text_get( &t );
}

/* <TN> with the type and its base types, or <TNRef> to a list written before */
static void xml_types( struct xml_writer *w, const WCHAR *type, BOOL deserialized )
{
    struct text names = { NULL };
    const WCHAR *t;
    unsigned int i;

    for (t = type; t; t = base_type( t )) { text_add( &names, t ); text_char( &names, '|' ); }
    for (i = 0; i < w->types->count; i++)
        if (!wcscmp( item( w->types, i )->s, text_get( &names ) ))
        {
            xml_line( w, format( L"<TNRef RefId=\"%u\" />", i ) );
            return;
        }
    array_add( w->types, new_string( text_get( &names ) ) );
    xml_line( w, format( L"<TN RefId=\"%u\">", w->types->count - 1 ) );
    w->level++;
    for (t = type; t; t = base_type( t ))
        xml_element( w, L"T", NULL, deserialized ? format( L"Deserialized.%s", t ) : t );
    w->level--;
    xml_line( w, L"</TN>" );
}

static void xml_value( struct xml_writer *w, struct value *v, const WCHAR *name, int depth );

static BOOL xml_reference( struct xml_writer *w, struct value *v, const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < w->objects->count; i++)
    {
        struct value *seen = item( w->objects, i );
        if (seen == v || (v->type == V_OBJECT && seen->type == V_OBJECT && seen->obj == v->obj))
        {
            xml_line( w, format( L"<Ref%s RefId=\"%u\" />", name_attribute( name ), i ) );
            return TRUE;
        }
    }
    array_add( w->objects, v );
    xml_line( w, format( L"<Obj%s RefId=\"%u\">", name_attribute( name ), w->objects->count - 1 ) );
    w->level++;
    return FALSE;
}

static void xml_end_object( struct xml_writer *w )
{
    w->level--;
    xml_line( w, L"</Obj>" );
}

static void xml_properties( struct xml_writer *w, const WCHAR *tag, struct value *v, int depth )
{
    struct value *names = property_names( v );
    unsigned int i;
    if (!names->count) return;
    xml_line( w, format( L"<%s>", tag ) );
    w->level++;
    for (i = 0; i < names->count; i++)
        xml_value( w, member_quietly( v, item( names, i )->s ), item( names, i )->s, depth );
    w->level--;
    xml_line( w, format( L"</%s>", tag ) );
}

static void xml_value( struct xml_writer *w, struct value *v, const WCHAR *name, int depth )
{
    static const WCHAR *const int_tags[] = { L"I32", L"I64", L"By", L"SB", L"I16", L"U16", L"U32", L"U64" };
    static const WCHAR *const float_tags[] = { L"Db", L"Sg", L"D" };
    unsigned int i;

    switch (v->type)
    {
    case V_NULL: xml_line( w, format( L"<Nil%s />", name_attribute( name ) ) ); return;
    case V_BOOL: xml_element( w, L"B", name, v->i ? L"true" : L"false" ); return;
    case V_CHAR: xml_element( w, L"C", name, format( L"%u", (unsigned int)v->i ) ); return;
    case V_STRING: xml_element( w, L"S", name, v->s ); return;
    case V_DOUBLE: xml_element( w, float_tags[v->kind], name, double_to_string( v ) ); return;
    case V_DATE: xml_element( w, L"DT", name, xml_date( v ) ); return;
    case V_SPAN: xml_element( w, L"TS", name, xml_duration( v->i ) ); return;
    case V_BLOCK: xml_element( w, L"SBK", name, block_text( v ) ); return;
    case V_TYPE: case V_COM: xml_element( w, L"S", name, to_string( v ) ); return;
    case V_INT:
        if (!v->enumeration) { xml_element( w, int_tags[v->kind], name, to_string( new_number( v->i, v->kind ) ) ); return; }
        if (xml_reference( w, v, name )) return;
        xml_types( w, v->enumeration->name, FALSE );
        xml_element( w, L"ToString", NULL, to_string( v ) );
        xml_element( w, L"I32", NULL, format( L"%I64d", v->i ) );
        xml_end_object( w );
        return;
    case V_ARRAY:
        if (v->bytes) { xml_element( w, L"BA", name, to_base64( v->bytes, v->count, FALSE ) ); return; }
        if (xml_reference( w, v, name )) return;
        xml_types( w, type_name( v ), FALSE );
        xml_line( w, L"<LST>" );
        w->level++;
        for (i = 0; i < v->count; i++) xml_value( w, item( v, i ), NULL, depth );
        w->level--;
        xml_line( w, L"</LST>" );
        xml_end_object( w );
        return;
    case V_HASH:
        if (xml_reference( w, v, name )) return;
        xml_types( w, type_name( v ), FALSE );
        xml_line( w, L"<DCT>" );
        w->level++;
        for (i = 0; i < v->hash_count; i++)
        {
            xml_line( w, L"<En>" );
            w->level++;
            xml_value( w, v->entries[i].key, L"Key", depth );
            xml_value( w, v->entries[i].value, L"Value", depth );
            w->level--;
            xml_line( w, L"</En>" );
        }
        w->level--;
        xml_line( w, L"</DCT>" );
        xml_end_object( w );
        return;
    case V_OBJECT:
        if (same( v->class_name, L"System.Version" )) { xml_element( w, L"Version", name, to_string( v ) ); return; }
        if (same( v->class_name, L"System.Guid" )) { xml_element( w, L"G", name, to_string( v ) ); return; }
        if (same( v->class_name, L"System.Uri" )) { xml_element( w, L"URI", name, to_string( v ) ); return; }
        if (same( v->class_name, L"System.Management.Automation.ErrorRecord" ))
        {
            struct value *e = member_of( v, L"Exception" ), *info = member_of( v, L"InvocationInfo" );
            if (xml_reference( w, v, name )) return;
            xml_types( w, v->class_name, FALSE );
            xml_element( w, L"ToString", NULL, to_string( member_of( e, L"Message" ) ) );
            xml_line( w, L"<MS>" );
            w->level++;
            xml_element( w, L"S", L"Exception_Type", type_name( e ) );
            xml_element( w, L"S", L"Exception_Message", to_string( member_of( e, L"Message" ) ) );
            xml_element( w, L"S", L"FullyQualifiedErrorId", to_string( member_of( v, L"FullyQualifiedErrorId" ) ) );
            xml_element( w, L"S", L"ErrorCategory_Category", to_string( member_of( member_of( v, L"CategoryInfo" ),
                                                                                    L"Category" ) ) );
            xml_element( w, L"S", L"ErrorCategory_Message", to_string( member_of( v, L"CategoryInfo" ) ) );
            xml_value( w, member_of( v, L"TargetObject" ), L"TargetObject", 0 );
            xml_element( w, L"S", L"InvocationInfo_Line", to_string( member_of( info, L"Line" ) ) );
            w->level--;
            xml_line( w, L"</MS>" );
            xml_end_object( w );
            return;
        }
        if (depth <= 0 && !same( v->class_name, custom_object ) && !starts_with( v->class_name, L"Selected." ))
        {
            xml_element( w, L"S", name, to_string( v ) );
            return;
        }
        if (xml_reference( w, v, name )) return;
        if (starts_with( v->class_name, L"Deserialized." ))
            xml_types( w, v->class_name + 13, TRUE );
        else xml_types( w, v->class_name, FALSE );
        if (same( v->class_name, custom_object ) || starts_with( v->class_name, L"Selected." ))
            xml_properties( w, L"MS", v, depth - 1 );
        else
        {
            xml_element( w, L"ToString", NULL, to_string( v ) );
            xml_properties( w, L"Props", v, depth - 1 );
        }
        xml_end_object( w );
        return;
    }
}

/* the CLIXML of a value; document: within <Objs>, laid out as Export-Clixml does */
WCHAR *clixml_write( struct value *v, int depth, BOOL document )
{
    struct xml_writer w = { { NULL } };
    unsigned int i;

    w.objects = new_array();
    w.types = new_array();
    w.pretty = document;
    if (document)
    {
        text_add( &w.t, L"<Objs Version=\"1.1.0.1\" xmlns=\"http://schemas.microsoft.com/powershell/2004/04\">\r\n" );
        w.level = 1;
        for (i = 0; i < v->count; i++) xml_value( &w, item( v, i ), NULL, depth );
        text_add( &w.t, L"</Objs>" );
    }
    else xml_value( &w, v, NULL, depth );
    return text_get( &w.t );
}

/* reading */

struct xml_node
{
    WCHAR *tag, *name, *ref;
    struct text text;
    struct xml_node **kids;
    unsigned int count;
};

static WCHAR *xml_unescaped( const WCHAR *start, const WCHAR *end )
{
    struct text t = { NULL };
    while (start < end)
    {
        if (*start == '&')
        {
            const WCHAR *semi = start;
            while (semi < end && *semi != ';') semi++;
            if (starts_with( start, L"&amp;" )) text_char( &t, '&' );
            else if (starts_with( start, L"&lt;" )) text_char( &t, '<' );
            else if (starts_with( start, L"&gt;" )) text_char( &t, '>' );
            else if (starts_with( start, L"&quot;" )) text_char( &t, '"' );
            else if (starts_with( start, L"&apos;" )) text_char( &t, '\'' );
            else if (start[1] == '#') text_char( &t, start[2] == 'x' ? wcstol( start + 3, NULL, 16 ) : wcstol( start + 2, NULL, 10 ) );
            start = semi < end ? semi + 1 : end;
            continue;
        }
        if (*start == '_' && end - start >= 7 && start[1] == 'x' && start[6] == '_' && iswxdigit( start[2] ) &&
            iswxdigit( start[3] ) && iswxdigit( start[4] ) && iswxdigit( start[5] ))
        {
            text_char( &t, wcstol( xstrndup( start + 2, 4 ), NULL, 16 ) );
            start += 7;
            continue;
        }
        text_char( &t, *start++ );
    }
    return text_get( &t );
}

static WCHAR *xml_attribute( const WCHAR *start, const WCHAR *end, const WCHAR *name )
{
    size_t len = wcslen( name );
    const WCHAR *p;
    for (p = start; p + len + 2 < end; p++)
        if (iswspace( p[-1] ) && !wcsncmp( p, name, len ) && p[len] == '=' && (p[len + 1] == '"' || p[len + 1] == '\''))
        {
            const WCHAR *q = p + len + 2, *close = q;
            while (close < end && *close != p[len + 1]) close++;
            return xml_unescaped( q, close );
        }
    return NULL;
}

/* the element at *p; NULL at its parent's end or the text's */
static struct xml_node *xml_parse( const WCHAR **p )
{
    struct xml_node *n;
    const WCHAR *s = *p, *end;

    for (;;)
    {
        while (iswspace( *s )) s++;
        if (s[0] == '<' && (s[1] == '?' || s[1] == '!'))
        {
            const WCHAR *close = wcschr( s, '>' );
            if (!close) return NULL;
            s = close + 1;
            continue;
        }
        break;
    }
    if (*s != '<' || s[1] == '/') { *p = s; return NULL; }
    n = xalloc( sizeof(*n) );
    for (end = ++s; *end && !iswspace( *end ) && *end != '>' && *end != '/'; end++) ;
    n->tag = xstrndup( s, end - s );
    s = end;
    end = wcschr( s, '>' );
    if (!end) { *p = s + wcslen( s ); return n; }
    n->name = xml_attribute( s, end, L"N" );
    n->ref = xml_attribute( s, end, L"RefId" );
    if (end[-1] == '/') { *p = end + 1; return n; }
    s = end + 1;
    for (;;)
    {
        const WCHAR *start = s;
        struct xml_node *kid;
        while (*s && *s != '<') s++;
        if (s > start) text_add( &n->text, xml_unescaped( start, s ) );
        if (!*s) break;
        if (s[1] == '/')
        {
            const WCHAR *close = wcschr( s, '>' );
            s = close ? close + 1 : s + wcslen( s );
            break;
        }
        if (!(kid = xml_parse( &s ))) break;
        if (!(n->count & (n->count + 1)))
        {
            struct xml_node **kids = xalloc( (n->count + 1) * 2 * sizeof(*kids) );
            if (n->count) memcpy( kids, n->kids, n->count * sizeof(*kids) );
            n->kids = kids;
        }
        n->kids[n->count++] = kid;
    }
    *p = s;
    return n;
}

struct xml_reader
{
    struct value *objects;              /* by RefId */
    struct value *types;
};

static struct xml_node *xml_kid( struct xml_node *n, const WCHAR *tag )
{
    unsigned int i;
    for (i = 0; i < n->count; i++) if (!wcscmp( n->kids[i]->tag, tag )) return n->kids[i];
    return NULL;
}

static struct value *xml_read_value( struct xml_reader *r, struct xml_node *n );

static struct value *parse_duration( const WCHAR *s )
{
    LONGLONG ticks = 0;
    BOOL negative = *s == '-', time = FALSE;
    if (negative) s++;
    if (*s++ != 'P') return new_span( 0 );
    while (*s)
    {
        WCHAR *end;
        double n;
        if (*s == 'T') { time = TRUE; s++; continue; }
        n = wcstod( s, &end );
        if (end == s) break;
        switch (*end)
        {
        case 'D': ticks += n * TICKS_PER_DAY; break;
        case 'H': ticks += n * 3600 * TICKS_PER_SECOND; break;
        case 'M': ticks += time ? n * 60 * TICKS_PER_SECOND : n * 30 * TICKS_PER_DAY; break;
        case 'S': ticks += llround( n * TICKS_PER_SECOND ); break;
        case 'Y': ticks += n * 365 * TICKS_PER_DAY; break;
        default: break;
        }
        s = *end ? end + 1 : end;
    }
    return new_span( negative ? -ticks : ticks );
}

/* an error record of a deserialized one */
struct value *clixml_error( struct value *v )
{
    struct value *record, *info;
    const WCHAR *type = to_string( member_of( v, L"Exception_Type" ) );
    struct context saved = ctx;

    ctx.call = NULL;
    ctx.node = NULL;
    record = new_error( new_exception( *type ? type : runtime_exception, to_string( member_of( v, L"Exception_Message" ) ),
                                       NULL ),
                        to_string( member_of( v, L"ErrorCategory_Category" ) ),
                        to_string( member_of( v, L"FullyQualifiedErrorId" ) ), member_of( v, L"TargetObject" ) );
    ctx = saved;
    info = object_get( record, L"CategoryInfo" );
    info->obj->text = to_string( member_of( v, L"ErrorCategory_Message" ) );
    object_set( record, L"PSComputerName", new_string( L"localhost" ) );
    return record;
}

static struct value *xml_read_object( struct xml_reader *r, struct xml_node *n )
{
    struct xml_node *tn = xml_kid( n, L"TN" ), *k;
    struct value *types = NULL, *v = NULL;
    const WCHAR *type = NULL, *text = NULL;
    unsigned int i, j;

    if (tn)
    {
        types = new_array();
        for (i = 0; i < tn->count; i++) array_add( types, new_string( text_get( &tn->kids[i]->text ) ) );
        if (tn->ref) hash_set( r->types, new_string( tn->ref ), types );
    }
    else if ((k = xml_kid( n, L"TNRef" )) && k->ref) types = hash_get( r->types, k->ref );
    if (types && types->count) type = item( types, 0 )->s;
    if (type && starts_with( type, L"Deserialized." )) type += 13;
    if ((k = xml_kid( n, L"ToString" ))) text = text_get( &k->text );
    if ((k = xml_kid( n, L"LST" )) || (k = xml_kid( n, L"IE" )) || (k = xml_kid( n, L"QUE" )) || (k = xml_kid( n, L"STK" )))
    {
        v = new_list( L"System.Collections.ArrayList" );
        for (i = 0; i < k->count; i++) array_add( v, xml_read_value( r, k->kids[i] ) );
        if (type && (!wcscmp( type + wcslen( type ) - 2, L"[]" ) || !wcscmp( type, L"System.Object[]" )))
        {
            v->list = FALSE;
            v->class_name = NULL;
        }
    }
    else if ((k = xml_kid( n, L"DCT" )))
    {
        v = new_hash( type && same( type, L"System.Collections.Specialized.OrderedDictionary" ) );
        for (i = 0; i < k->count; i++)
        {
            struct value *key = null, *value = null;
            for (j = 0; j < k->kids[i]->count; j++)
            {
                struct xml_node *e = k->kids[i]->kids[j];
                if (e->name && same( e->name, L"Key" )) key = xml_read_value( r, e );
                else if (e->name && same( e->name, L"Value" )) value = xml_read_value( r, e );
            }
            if (key->type != V_NULL) hash_set( v, key, value );
        }
    }
    else if (type && find_enumeration( type ) && (k = xml_kid( n, L"I32" )))
        v = new_enum( find_enumeration( type ), wcstol( text_get( &k->text ), NULL, 10 ) );
    else
    {
        BOOL custom = !type || same( type, custom_object ) || starts_with( type, L"Selected." );
        v = new_object( custom ? custom_object : format( L"Deserialized.%s", type ) );
        for (j = 0; j < 2; j++)
        {
            struct xml_node *props = xml_kid( n, j ? L"MS" : L"Props" );
            for (i = 0; props && i < props->count; i++)
                if (props->kids[i]->name) object_set( v, props->kids[i]->name, xml_read_value( r, props->kids[i] ) );
        }
        if (!custom && text) v->obj->text = xstrdup( text );
        if (type && same( type, L"System.Management.Automation.ErrorRecord" )) v = clixml_error( v );
        else if (!custom && !v->obj->count && text) v = new_string( text );
    }
    if (n->ref) hash_set( r->objects, new_string( n->ref ), v );
    return v;
}

static struct value *xml_read_value( struct xml_reader *r, struct xml_node *n )
{
    const WCHAR *tag = n->tag, *s = text_get( &n->text );
    static const WCHAR *const int_tags[] = { L"I32", L"I64", L"By", L"SB", L"I16", L"U16", L"U32", L"U64" };
    unsigned int i;

    if (!wcscmp( tag, L"Nil" )) return null;
    if (!wcscmp( tag, L"S" ) || !wcscmp( tag, L"SBK" ) || !wcscmp( tag, L"XD" )) return new_string( s );
    if (!wcscmp( tag, L"B" )) return new_bool( same( s, L"true" ) );
    if (!wcscmp( tag, L"C" )) return new_char( wcstol( s, NULL, 10 ) );
    for (i = 0; i < ARRAY_SIZE(int_tags); i++)
        if (!wcscmp( tag, int_tags[i] )) return new_number( i == 7 ? (LONGLONG)_wcstoui64( s, NULL, 10 ) :
                                                            _wcstoi64( s, NULL, 10 ), i );
    if (!wcscmp( tag, L"Db" ) || !wcscmp( tag, L"Sg" ) || !wcscmp( tag, L"D" ))
    {
        struct value *v = new_double( wcstod( s, NULL ) );
        v->kind = tag[0] == 'S' ? F_SINGLE : tag[1] ? F_DOUBLE : F_DECIMAL;
        if (same( s, L"NaN" )) v->d = NAN;
        else if (same( s, L"INF" ) || same( s, L"Infinity" )) v->d = INFINITY;
        else if (same( s, L"-INF" ) || same( s, L"-Infinity" )) v->d = -INFINITY;
        return v;
    }
    if (!wcscmp( tag, L"DT" ))
    {
        struct value *v = string_to_date( s );
        size_t len = wcslen( s );
        if (!v) return new_string( s );
        if (len && s[len - 1] == 'Z') return new_date( local_to_utc( v->i ), D_UTC );
        return v;
    }
    if (!wcscmp( tag, L"TS" )) return parse_duration( s );
    if (!wcscmp( tag, L"G" )) return convert_quietly( new_string( s ), L"System.Guid" );
    if (!wcscmp( tag, L"Version" )) return convert_quietly( new_string( s ), L"System.Version" );
    if (!wcscmp( tag, L"URI" )) { struct value *a = new_string( s ); return new_net_object( L"System.Uri", &a, 1 ); }
    if (!wcscmp( tag, L"BA" )) { struct value *b = from_base64( s ); return b ? b : new_bytes( NULL, 0 ); }
    if (!wcscmp( tag, L"Ref" ))
    {
        struct value *v = n->ref ? hash_get( r->objects, n->ref ) : NULL;
        return v ? v : null;
    }
    if (!wcscmp( tag, L"Obj" )) return xml_read_object( r, n );
    return new_string( s );
}

/* the values of CLIXML; document: the text is an <Objs> document, otherwise one value */
struct value *clixml_read( const WCHAR *text, BOOL document )
{
    struct xml_reader r;
    struct xml_node *n;
    const WCHAR *p = text;
    struct value *out = new_array();
    unsigned int i;

    r.objects = new_hash( FALSE );
    r.types = new_hash( FALSE );
    if (!(n = xml_parse( &p ))) return document ? out : null;
    if (!document) return xml_read_value( &r, n );
    if (wcscmp( n->tag, L"Objs" ))
        throw_error( L"System.Xml.XmlException", L"NotSpecified", L"System.Xml.XmlException", null,
                     L"Element 'Objs' with namespace name 'http://schemas.microsoft.com/powershell/2004/04' was not "
                     L"found." );
    for (i = 0; i < n->count; i++) array_add( out, xml_read_value( &r, n->kids[i] ) );
    return out;
}

void cmd_export_clixml( struct call *c )
{
    struct value *input = input_items( c ), *paths, *depth = arg( c, L"Depth" );
    struct encoding encoding = parse_encoding( arg( c, L"Encoding" ), 1200 );
    WCHAR *path, *text;

    if (!arg( c, L"Path" ) && !arg( c, L"LiteralPath" ))
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Path." );
    paths = target_paths( c, TRUE );
    path = item( paths, 0 )->s;
    if (flag_arg( c, L"NoClobber" ) && GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES)
        throw_error( L"System.IO.IOException", L"ResourceExists", L"NoClobber", new_string( path ),
                     L"The file '%s' already exists.", path );
    text = clixml_write( input, depth ? to_int( depth ) : 2, TRUE );
    if (!write_text( path, text, wcslen( text ), encoding, FALSE ))
    {
        WCHAR *message;
        const WCHAR *exception = file_exception( GetLastError(), path, &message );
        throw_error( exception, L"OpenError", L"FileOpenFailure", new_string( path ), L"%s", message );
    }
}

void cmd_import_clixml( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;

    for (i = 0; i < paths->count; i++)
    {
        DWORD size;
        char *data = read_file( item( paths, i )->s, &size );
        if (!data) continue;
        emit_all( c->out, clixml_read( decode_text( data, size, CP_UTF8 ), TRUE ) );
    }
}
