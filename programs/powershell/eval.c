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

/* variables */

struct scope global_scope = { NULL, NULL, NULL, TRUE };

/* one pointer for each name whatever its case */
const WCHAR *intern( const WCHAR *name )
{
    struct name { struct name *next; WCHAR text[1]; };
    static struct name *names[1024];
    unsigned int h = 5381;
    const WCHAR *p;
    struct name *n;
    WCHAR *q;

    for (p = name; *p; p++) h = h * 33 ^ lower( *p );
    for (n = names[h % ARRAY_SIZE(names)]; n; n = n->next) if (!compare_text( n->text, name, TRUE )) return n->text;
    n = xalloc( offsetof( struct name, text[wcslen( name ) + 1] ) );
    for (p = name, q = n->text; *p; p++) *q++ = lower( *p );
    n->next = names[h % ARRAY_SIZE(names)];
    names[h % ARRAY_SIZE(names)] = n;
    return n->text;
}

struct variable *find_variable( struct scope *scope, const WCHAR *key, BOOL parents )
{
    struct variable *v;
    for (; scope; scope = parents ? scope->parent : NULL)
        for (v = scope->variables; v; v = v->next) if (v->key == key) return v;
    return NULL;
}

/* the scope a prefix names; *name is set behind the prefix. NULL: no scope prefix */
static struct scope *prefix_scope( const WCHAR **name )
{
    struct scope *scope = ctx.scope;
    const WCHAR *colon = wcschr( *name, ':' );
    size_t len = colon ? colon - *name : 0;

    if (!colon) return NULL;
    if (len == 6 && starts_with( *name, L"global" )) scope = &global_scope;
    else if (len == 6 && starts_with( *name, L"script" )) while (!scope->script) scope = scope->parent;
    else if (!(len == 5 && starts_with( *name, L"local" )) && !(len == 7 && starts_with( *name, L"private" ))) return NULL;
    *name = colon + 1;
    return scope;
}

WCHAR *get_env( const WCHAR *name )
{
    DWORD size = GetEnvironmentVariableW( name, NULL, 0 );
    WCHAR *ret;
    if (!size) return NULL;
    ret = alloc_text( size );
    GetEnvironmentVariableW( name, ret, size );
    return ret;
}

WCHAR *current_directory(void)
{
    DWORD size = GetCurrentDirectoryW( 0, NULL );
    WCHAR *ret = alloc_text( size );
    GetCurrentDirectoryW( size, ret );
    return ret;
}

struct function *find_function( const WCHAR *name )
{
    struct scope *scope;
    struct function *f;

    if ((scope = prefix_scope( &name )))
    {
        for (f = scope->functions; f; f = f->next) if (same( f->name, name )) return f;
        return NULL;
    }
    for (scope = ctx.scope; scope; scope = scope->parent)
        for (f = scope->functions; f; f = f->next) if (same( f->name, name )) return f;
    return NULL;
}

void set_function( const WCHAR *name, struct value *block )
{
    struct scope *scope = prefix_scope( &name );
    struct function *f;

    if (!scope) scope = ctx.scope;
    for (f = scope->functions; f; f = f->next) if (same( f->name, name )) { f->block = block; return; }
    f = xalloc( sizeof(*f) );
    f->name = name;
    f->block = block;
    f->next = scope->functions;
    scope->functions = f;
}

struct value *get_variable( const WCHAR *name )
{
    struct scope *scope;
    struct variable *v;
    const WCHAR *rest = name;

    if (!wcsnicmp( name, L"env:", 4 )) return new_string( get_env( name + 4 ) );
    if (!wcsnicmp( name, L"variable:", 9 )) return get_variable( name + 9 );
    if (!wcsnicmp( name, L"using:", 6 )) return using_value( name + 6 );
    if (!wcsnicmp( name, L"function:", 9 ))
    {
        struct function *f = find_function( name + 9 );
        return f ? f->block : null;
    }
    if (one_of( name, L"true" )) return new_bool( TRUE );
    if (one_of( name, L"false" )) return new_bool( FALSE );
    if (one_of( name, L"null" )) return null;
    if (one_of( name, L"?" )) return new_bool( !last_failed );
    if (one_of( name, L"PID" )) return new_int( GetCurrentProcessId() );
    if (one_of( name, L"PWD" )) return location();
    if (one_of( name, L"Error|global:Error" )) return error_history;
    scope = prefix_scope( &rest );
    v = find_variable( scope ? scope : ctx.scope, intern( rest ), !scope );
    return v ? v->value : null;
}

void set_scope_variable( struct scope *scope, const WCHAR *name, struct value *value )
{
    const WCHAR *key = intern( name );
    struct variable *v = find_variable( scope, key, FALSE );

    if (!v)
    {
        v = xalloc( sizeof(*v) );
        v->key = key;
        v->next = scope->variables;
        scope->variables = v;
    }
    v->value = v->type ? convert_to( value, v->type ) : value;
}

void set_variable( const WCHAR *name, struct value *value )
{
    const WCHAR *rest = name;
    struct scope *scope;

    if (!wcsnicmp( name, L"env:", 4 ))
    {
        SetEnvironmentVariableW( name + 4, to_bool( new_string( to_string( value ) ) ) ? to_string( value ) : NULL );
        return;
    }
    if (!wcsnicmp( name, L"variable:", 9 )) { set_variable( name + 9, value ); return; }
    if (!wcsnicmp( name, L"function:", 9 ))
    {
        set_function( name + 9, convert_to( value, L"System.Management.Automation.ScriptBlock" ) );
        return;
    }
    if (one_of( name, L"true|false|null|?|PID" ))
    {
        if (same( name, L"null" )) return;
        throw_error( L"System.Management.Automation.SessionStateUnauthorizedAccessException", L"WriteError",
                     L"VariableNotWritable", new_string( name ),
                     L"Cannot overwrite variable %s because it is read-only or constant.", name );
    }
    scope = prefix_scope( &rest );
    set_scope_variable( scope ? scope : ctx.scope, rest, value == &empty_value ? null : value );
}

WCHAR *output_separator(void)
{
    struct variable *v = find_variable( ctx.scope, intern( L"OFS" ), TRUE );
    return v && v->value->type != V_NULL ? to_string( v->value ) : xstrdup( L" " );
}

struct scope *new_scope(void)
{
    struct scope *scope = xalloc( sizeof(*scope) );
    scope->parent = ctx.scope;
    return scope;
}

/* evaluation */

static struct value *eval_statement( struct node *n );

WCHAR *block_text( struct value *v )
{
    struct node *b = v->block;
    const WCHAR *start = b->start, *end = b->end;
    return start ? xstrndup( start, end - start ) : xstrdup( L"" );
}

struct value *new_block( struct node *n )
{
    struct value *v = new_value( V_BLOCK );
    v->block = n;
    return v;
}

/* a version such as 10.0.19041.1; NULL if the text is none */
struct value *new_version( const WCHAR *s )
{
    static const WCHAR *const names[] = { L"Major", L"Minor", L"Build", L"Revision" };
    struct value *v = new_object( L"System.Version" );
    const WCHAR *p = s;
    int i, parts = 0;

    while (iswspace( *p )) p++;
    v->obj->text = trimmed( s, s + wcslen( s ) );
    for (i = 0; i < 4; i++)
    {
        int part = -1;
        if (!i || (parts == i && *p == '.'))
        {
            if (i) p++;
            if (!iswdigit( *p )) return NULL;
            part = wcstol( p, (WCHAR **)&p, 10 );
            parts++;
        }
        object_set( v, names[i], new_int( part ) );
    }
    while (iswspace( *p )) p++;
    return *p || parts < 2 ? NULL : v;
}

static int compare_versions( struct value *a, struct value *b )
{
    unsigned int i;
    for (i = 0; i < 4; i++)
    {
        LONGLONG x = a->obj->props[i].value->i, y = b->obj->props[i].value->i;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

struct value *new_guid( const GUID *guid )
{
    struct value *v = new_object( L"System.Guid" );
    v->obj->text = format( L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", guid->Data1, guid->Data2, guid->Data3,
                           guid->Data4[0], guid->Data4[1], guid->Data4[2], guid->Data4[3], guid->Data4[4], guid->Data4[5],
                           guid->Data4[6], guid->Data4[7] );
    object_set( v, L"Guid", new_string( v->obj->text ) );
    return v;
}

static struct value *string_to_guid( const WCHAR *s )
{
    WCHAR digits[33];
    unsigned int count = 0, i;
    GUID guid;

    for (; *s; s++)
    {
        if (iswxdigit( *s ) && count < 32) digits[count++] = *s;
        else if (!wcschr( L"-{}() ", *s )) return NULL;
    }
    if (count != 32) return NULL;
    digits[32] = 0;
    {
        WCHAR part[9] = { 0 };
        memcpy( part, digits, 8 * sizeof(WCHAR) );
        guid.Data1 = wcstoul( part, NULL, 16 );
        memset( part, 0, sizeof(part) );
        memcpy( part, digits + 8, 4 * sizeof(WCHAR) );
        guid.Data2 = wcstoul( part, NULL, 16 );
        memcpy( part, digits + 12, 4 * sizeof(WCHAR) );
        guid.Data3 = wcstoul( part, NULL, 16 );
        memset( part, 0, sizeof(part) );
        for (i = 0; i < 8; i++)
        {
            memcpy( part, digits + 16 + i * 2, 2 * sizeof(WCHAR) );
            guid.Data4[i] = wcstoul( part, NULL, 16 );
        }
    }
    return new_guid( &guid );
}

struct value *new_list( const WCHAR *class_name )
{
    struct value *v = new_array();
    v->list = TRUE;
    v->class_name = class_name;
    return v;
}

struct value *hash_to_object( struct value *hash )
{
    struct value *obj = new_object( custom_object );
    unsigned int i;
    for (i = 0; i < hash->hash_count; i++) object_set( obj, to_string( hash->entries[i].key ), hash->entries[i].value );
    return obj;
}

struct value *new_regex( const WCHAR *pattern, int options )
{
    struct value *v = new_object( L"System.Text.RegularExpressions.Regex" );
    v->obj->data = regex_compile( pattern, options );
    v->obj->text = xstrdup( pattern );
    object_set( v, L"Options", new_enum( find_enumeration( L"System.Text.RegularExpressions.RegexOptions" ), options ) );
    return v;
}

/* [IntPtr] and [UIntPtr] of a value: one of the type itself, or an integer, as their constructors and conversion
 * operators take; a number that the pointer size cannot hold overflows. NULL: there is no conversion. */
static struct value *convert_pointer( struct value *v, const WCHAR *type )
{
    BOOL is_unsigned = same( type, L"System.UIntPtr" ), fits;

    if (is_pointer( v )) return same( v->class_name, type ) ? v : NULL;
    if (v->type != V_INT || v->enumeration) return NULL;
    if (is_unsigned) fits = (v->i >= 0 || v->kind == I_UINT64) && (sizeof(void *) == 8 || (ULONGLONG)v->i <= 0xffffffff);
    else fits = (v->i >= 0 || v->kind != I_UINT64) && (sizeof(void *) == 8 || (v->i >= INT_MIN && v->i <= INT_MAX));
    if (!fits) throw_convert( v, type, L"Arithmetic operation resulted in an overflow." );
    return new_pointer( v->i, is_unsigned );
}

/* the value converted to a type given by its full name; NULL: there is no conversion */
struct value *try_convert( struct value *v, const WCHAR *type )
{
    const struct enumeration *e;
    size_t len = wcslen( type );
    unsigned int i;

    if (len > 2 && !wcscmp( type + len - 2, L"[]" ))
    {
        WCHAR *element = xstrndup( type, len - 2 );
        struct value *r;
        if (v->type == V_NULL) return v;
        if (v->type == V_ARRAY && same( type_name( v ), type )) return v;
        if (same( element, L"System.Char" ) && v->type == V_STRING)
        {
            r = new_array();
            for (i = 0; i < v->len; i++) array_add( r, new_char( v->s[i] ) );
        }
        else if (same( element, L"System.Byte" ) && v->type == V_ARRAY)
        {
            r = new_bytes( NULL, 0 );
            r->bytes = xalloc_data( v->count + 1 );
            r->count = r->size = v->count;
            for (i = 0; i < v->count; i++) r->bytes[i] = convert_int( item( v, i ), I_BYTE )->i;
            return r;
        }
        else
        {
            r = new_array();
            for (i = 0; i < list_count( v ); i++) array_add( r, convert_to( list_item( v, i ), element ) );
        }
        r->class_name = same( element, L"System.Object" ) ? NULL : element;
        return r;
    }
    if (same( type, L"System.Object" ) || same( type, L"System.Management.Automation.PSObject" )) return v;
    if (same( type, L"System.Void" )) return &empty_value;
    if (same( type, L"System.String" ))
        return v->type == V_STRING ? v : v->type == V_NULL ? new_string( L"" ) : new_string( to_string( v ) );
    if (same( type, L"System.Boolean" ) || same( type, L"System.Management.Automation.SwitchParameter" ))
        return v->type == V_BOOL ? v : new_bool( to_bool( v ) );
    if (same( type, L"System.Array" ))
    {
        struct value *r;
        if (v->type == V_NULL || (v->type == V_ARRAY && !v->list)) return v;
        r = new_array();
        output_add( r, v );
        return r;
    }
    if (same( type, custom_object )) return v->type == V_HASH ? hash_to_object( v ) : v;
    for (i = 0; i < ARRAY_SIZE(int_types); i++) if (same( type, int_types[i] )) return convert_int( v, i );
    if (same( type, L"System.IntPtr" ) || same( type, L"System.UIntPtr" )) return convert_pointer( v, type );
    if (native_base_type( type ) && !find_enumeration( type )) return native_convert( type, v );
    for (i = 0; i < ARRAY_SIZE(float_types); i++)
    {
        struct value *r, *n;
        if (!same( type, float_types[i] )) continue;
        if (v->type == V_DOUBLE && v->kind == i) return v;
        if (!(n = as_number( v )))
            throw_convert( v, type, v->type == V_STRING ? L"Input string was not in a correct format." : NULL );
        r = new_double( to_double( n ) );
        if (i == F_SINGLE) r->d = (float)r->d;
        r->kind = i;
        return r;
    }
    if ((e = find_enumeration( type )))
    {
        LONGLONG number;
        if (v->type == V_INT) return v->enumeration == e ? v : new_enum( e, v->i );
        if (v->type == V_DOUBLE) return new_enum( e, round_even( v->d ) );
        if (!enum_parse( e, to_string( v ), &number ))
        {
            const WCHAR *pos = e->members;
            struct text names = { NULL };
            WCHAR name[64];
            LONGLONG value = 0;
            while (next_member( &pos, name, &value )) text_add( &names, format( names.len ? L",%s" : L"%s", name ) );
            throw_convert( v, type, format( L"Unable to match the identifier name %s to a valid enumerator name. "
                                            L"Specify one of the following enumerator names and try "
                                            L"again:\r\n%s", to_string( v ),
                                            names.s ) );
        }
        return new_enum( e, number );
    }
    if (v->type == V_NULL) return v;
    {
        struct script_type *t = find_script_type( type );
        if (t && !t->is_enum) return script_convert( v, t );
    }
    if (is_type( v, type )) return v;

    if (same( type, L"System.Char" ))
    {
        if (v->type == V_STRING && v->len == 1) return new_char( v->s[0] );
        if (v->type == V_INT) return new_char( v->i );
        if (v->type == V_STRING) throw_convert( v, type, L"String must be exactly one character long." );
    }
    else if (same( type, L"System.DateTime" ))
    {
        struct value *r;
        if (v->type == V_INT) return new_date( v->i, D_UNSPECIFIED );
        if (v->type == V_STRING)
        {
            if ((r = string_to_date( v->s ))) return r;
            throw_convert( v, type, L"String was not recognized as a valid DateTime." );
        }
    }
    else if (same( type, L"System.TimeSpan" ))
    {
        struct value *r;
        if (v->type == V_INT) return new_span( v->i );
        if (v->type == V_STRING)
        {
            if ((r = string_to_span( v->s ))) return r;
            throw_convert( v, type, L"String was not recognized as a valid TimeSpan." );
        }
    }
    else if (same( type, L"System.Collections.Hashtable" )) { if (v->type == V_HASH) return v; }
    else if (same( type, L"System.Collections.Specialized.OrderedDictionary" ))
    {
        if (v->type == V_HASH) { v->ordered = TRUE; return v; }
    }
    else if (same( type, L"System.Collections.ArrayList" ) || same( type, L"System.Collections.Generic.List`1" ))
    {
        struct value *r = new_list( type );
        output_add( r, v );
        return r;
    }
    else if (same( type, L"System.Management.Automation.ScriptBlock" ))
    {
        if (v->type == V_STRING) return new_block( parse_script( v->s, NULL, FALSE ) );
    }
    else if (same( type, L"System.Text.RegularExpressions.Regex" )) return new_regex( to_string( v ), 0 );
    else if (same( type, L"System.Version" ))
    {
        struct value *r = new_version( to_string( v ) );
        if (r) return r;
        throw_convert( v, type, L"Version string portion was too short or too long." );
    }
    else if (same( type, L"System.Guid" ))
    {
        struct value *r = string_to_guid( to_string( v ) );
        if (r) return r;
        throw_convert( v, type, L"Guid should contain 32 digits with 4 dashes (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx)." );
    }
    else if (same( type, L"System.Type" ))
    {
        const WCHAR *name = find_type( to_string( v ) );
        if (name) return new_type( name );
        throw_convert( v, type, NULL );
    }
    else if (same( type, L"System.Management.Automation.PSCredential" ) || starts_with( type, L"System.Text.Encoding" ))
        return NULL;
    else if (derives_from( type, L"System.Exception" )) return new_exception( type, to_string( v ), NULL );
    else if (one_of( type, L"System.IO.FileInfo|System.IO.DirectoryInfo|System.Uri|System.Net.WebClient|"
                           L"System.Security.Principal.WindowsPrincipal|System.Security.Principal.SecurityIdentifier" ))
        return new_net_object( type, &v, 1 );
    return NULL;
}

struct value *convert_to( struct value *v, const WCHAR *type )
{
    struct value *r = try_convert( v, type );
    if (!r) throw_convert( v, type, NULL );
    return r;
}

const WCHAR *resolve_type( const WCHAR *name )
{
    const WCHAR *type = find_type( name );
    if (!type)
    {
        FIXME( "type %s is not known\n", debugstr_w(name) );
        throw_error( runtime_exception, L"InvalidOperation", L"TypeNotFound", new_string( name ),
                     L"Unable to find type [%s].", name );
    }
    return type;
}

/* comparisons */

/* the order of two scalars after converting the right one to the type of the left one; FALSE if that is impossible */
static struct value *pointer_number( struct value *p, struct value *other, BOOL quiet );

BOOL compare_scalars( struct value *a, struct value *b, BOOL case_sensitive, BOOL equality, int *order )
{
    if (a->type == V_NULL || b->type == V_NULL)
    {
        if (a->type == b->type) *order = 0;
        else if (equality) return FALSE;
        else if (a->type == V_NULL) *order = as_number( b ) && as_number( b )->type == V_INT && to_int( b ) < 0 ? 1 : -1;
        else *order = as_number( a ) && as_number( a )->type == V_INT && to_int( a ) < 0 ? -1 : 1;
        return TRUE;
    }
    switch (a->type)
    {
    case V_BOOL:
        *order = a->i - to_bool( b );
        return TRUE;
    case V_INT:
        if (a->enumeration && b->type == V_STRING)
        {
            LONGLONG number;
            if (!enum_parse( a->enumeration, b->s, &number )) break;
            *order = a->i < number ? -1 : a->i > number;
            return TRUE;
        }
        /* fall through */
    case V_DOUBLE:
    {
        /* a pointer without a conversion to the number's type compares with nothing here; the operators raise that
         * error (compare_with()) */
        struct value *n = is_pointer( b ) ? pointer_number( b, a, TRUE ) : as_number( b );
        if (!n) { if (equality || is_pointer( b )) return FALSE; to_number( b ); }
        if (a->type == V_INT && n->type == V_INT) *order = a->i < n->i ? -1 : a->i > n->i;
        else
        {
            double x = to_double( a ), y = to_double( n );
            *order = x < y ? -1 : x > y;
            if (x != x || y != y) return FALSE;
        }
        return TRUE;
    }
    case V_CHAR:
        if (b->type == V_INT) { *order = a->i < b->i ? -1 : a->i > b->i; return TRUE; }
        break;
    case V_DATE: case V_SPAN:
        if (b->type != a->type)
        {
            b = b->type == V_STRING ? a->type == V_DATE ? string_to_date( b->s ) : string_to_span( b->s ) : NULL;
            if (!b) { if (equality) return FALSE; throw_error( runtime_exception, L"InvalidOperation",
                                                               L"ComparisonFailure", null,
                      L"Could not compare the values: the right operand is not a date or a time span." ); }
        }
        *order = a->i < b->i ? -1 : a->i > b->i;
        return TRUE;
    case V_OBJECT:
        if (is_script_instance( a ) && script_compare( a, b, equality, order )) return TRUE;
        if (equality && native_compare( a, b, order )) return TRUE;
        if (is_pointer( a ) && equality)  /* another one of its type, or an integer as one */
        {
            if (is_pointer( b )) *order = !(same( a->class_name, b->class_name ) && a->obj->num == b->obj->num);
            else *order = !(b->type == V_INT && !b->enumeration && a->obj->num == b->i);
            return TRUE;
        }
        if (same( a->class_name, L"System.Version" ))
        {
            if (b->type != V_OBJECT || !same( b->class_name, L"System.Version" )) b = new_version( to_string( b ) );
            if (!b) return FALSE;
            *order = compare_versions( a, b );
            return TRUE;
        }
        if (one_of( a->class_name, L"System.Guid|System.Uri" ) || b->type == V_STRING) break;
        if (!equality)
        {
            /* an object that is not IComparable is ordered only when it Equals() the other one */
            if (a == b || (b->type == V_OBJECT && a->obj == b->obj) ||
                (is_pointer( a ) && is_pointer( b ) && same( a->class_name, b->class_name ) &&
                 a->obj->num == b->obj->num) ||
                (native_compare( a, b, order ) && !*order))
            {
                *order = 0;
                return TRUE;
            }
            throw_error( runtime_exception, L"InvalidOperation", L"NotIcomparable", a,
                         L"Cannot compare \"%s\" because it is not IComparable.", to_string( a ) );
        }
        /* fall through */
    case V_BLOCK: case V_HASH: case V_COM: case V_ARRAY:
        *order = !(a == b || (a->type == V_OBJECT && b->type == V_OBJECT && a->obj == b->obj));
        return TRUE;
    case V_TYPE:
        *order = !same( a->s, b->type == V_TYPE ? b->s : to_string( b ) );
        return TRUE;
    }
    {
        WCHAR *x = to_string( a ), *y = to_string( b );
        *order = equality ? compare_text( x, y, !case_sensitive ) : collate_text( x, y, !case_sensitive );
        return TRUE;
    }
}

BOOL equal_values( struct value *a, struct value *b, BOOL case_sensitive )
{
    int order;
    return compare_scalars( a, b, case_sensitive, TRUE, &order ) && !order;
}

/* $matches */
static void set_matches( const struct regex *re, const WCHAR *text, const int *regs )
{
    struct value *hash = new_hash( FALSE );
    int i;
    for (i = 0; i < re->groups; i++)
        if (regs[i * 2] >= 0)
            hash_set( hash, re->names[i] ? new_string( re->names[i] ) : new_int( i ),
                      new_string_len( text + regs[i * 2], regs[i * 2 + 1] - regs[i * 2] ) );
    set_variable( L"matches", hash );
}

static BOOL compare_with( enum op op, struct value *a, struct value *b, BOOL cs, BOOL set )
{
    int order;

    /* a number compared with a pointer: the pointer is cast to the number's type, or the binder's error is raised */
    if (op >= OP_EQ && op <= OP_LE && is_pointer( b ) && (a->type == V_INT || a->type == V_DOUBLE))
        pointer_number( b, a, FALSE );

    switch (op)
    {
    case OP_EQ: return equal_values( a, b, cs );
    case OP_NE: return !equal_values( a, b, cs );
    case OP_GT: return compare_scalars( a, b, cs, FALSE, &order ) && order > 0;
    case OP_GE: return compare_scalars( a, b, cs, FALSE, &order ) && order >= 0;
    case OP_LT: return compare_scalars( a, b, cs, FALSE, &order ) && order < 0;
    case OP_LE: return compare_scalars( a, b, cs, FALSE, &order ) && order <= 0;
    case OP_LIKE: return wildcard_match( to_string( b ), to_string( a ), cs );
    case OP_NOTLIKE: return !wildcard_match( to_string( b ), to_string( a ), cs );
    case OP_MATCH: case OP_NOTMATCH:
    {
        struct regex *re = b->type == V_OBJECT && same( b->class_name, L"System.Text.RegularExpressions.Regex" ) ?
                           b->obj->data : regex_compile( to_string( b ), cs ? 0 : RE_ICASE );
        WCHAR *text = to_string( a );
        int *regs = regex_exec( re, text, wcslen( text ), 0 );
        if (regs && set) set_matches( re, text, regs );
        return (op == OP_MATCH) == (regs != NULL);
    }
    default: return FALSE;
    }
}

BOOL contains_value( struct value *list, struct value *v, BOOL cs, BOOL v_left )
{
    unsigned int i;
    if (list->type == V_NULL) return v->type == V_NULL;
    for (i = 0; i < list_count( list ); i++)
        if (v_left ? equal_values( v, list_item( list, i ), cs ) : equal_values( list_item( list, i ), v, cs )) return TRUE;
    return FALSE;
}

/* regular expression operations on strings */

struct value *regex_split( struct regex *re, const WCHAR *s, int max )
{
    struct value *out = new_array();
    int len = wcslen( s ), pos = 0, start = 0, i, *regs;

    while ((max <= 0 || out->count < max - 1) && (regs = regex_exec( re, s, len, pos )))
    {
        if (regs[1] == regs[0])  /* an empty match */
        {
            if (regs[0] >= len) break;
            pos = regs[1] + 1;
            if (!regs[0]) { array_add( out, new_string( L"" ) ); continue; }
        }
        else pos = regs[1];
        array_add( out, new_string_len( s + start, regs[0] - start ) );
        start = regs[1];
        for (i = 1; i < re->groups; i++)
            if (regs[i * 2] >= 0) array_add( out, new_string_len( s + regs[i * 2], regs[i * 2 + 1] - regs[i * 2] ) );
    }
    array_add( out, new_string( s + start ) );
    return out;
}

/* with: a string or a script block that gets the match */
WCHAR *regex_replace( const struct regex *re, const WCHAR *s, struct value *with, int max )
{
    struct text t = { NULL };
    int len = wcslen( s ), pos = 0, start = 0, *regs;

    while (max && (regs = regex_exec( re, s, len, pos )))
    {
        if (max > 0) max--;
        text_add_len( &t, s + start, regs[0] - start );
        if (with->type == V_BLOCK)
        {
            struct value *match = new_match( re, s, regs );
            text_add( &t, to_string( unwrap( invoke_block( with, &match, 1, NULL ) ) ) );
        }
        else regex_expand( &t, re, s, len, regs, to_string( with ) );
        start = pos = regs[1];
        if (regs[0] == regs[1])
        {
            if (pos >= len) break;
            pos++;
        }
    }
    text_add( &t, s + start );
    return t.s;
}

static struct value *split_operator( struct value *a, struct value *b, BOOL cs )
{
    struct value *out = new_array(), *by = list_count( b ) ? list_item( b, 0 ) : new_string( L"" );
    int max = list_count( b ) > 1 ? to_int( item( b, 1 ) ) : 0, options = cs ? 0 : RE_ICASE;
    unsigned int i;
    WCHAR *pattern;

    if (by->type == V_BLOCK)  /* splits at the characters the block is true for */
    {
        for (i = 0; i < list_count( a ); i++)
        {
            WCHAR *s = to_string( list_item( a, i ) ), *start = s;
            for (; *s; s++)
            {
                struct value *saved = get_variable( L"_" );
                BOOL hit;
                set_variable( L"_", new_char( *s ) );
                hit = to_bool( unwrap( invoke_block( by, NULL, 0, NULL ) ) );
                set_variable( L"_", saved );
                if (!hit) continue;
                array_add( out, new_string_len( start, s - start ) );
                start = s + 1;
            }
            array_add( out, new_string( start ) );
        }
        return out;
    }
    pattern = to_string( by );
    if (list_count( b ) > 2 && wcsstr( to_string( item( b, 2 ) ), L"SimpleMatch" ))
    {
        struct text t = { NULL };
        for (; *pattern; pattern++)
        {
            if (!is_name_char( *pattern )) text_char( &t, '\\' );
            text_char( &t, *pattern );
        }
        pattern = text_get( &t );
    }
    for (i = 0; i < list_count( a ); i++)
        output_add( out, regex_split( regex_compile( pattern, options ), to_string( list_item( a, i ) ), max ) );
    return out;
}

WCHAR *join_values( struct value *list, const WCHAR *separator )
{
    struct text t = { NULL };
    unsigned int i;
    for (i = 0; i < list_count( list ); i++)
    {
        if (i) text_add( &t, separator );
        text_add( &t, to_string( list_item( list, i ) ) );
    }
    return text_get( &t );
}

/* arithmetic */

struct value *number_result( LONGLONG i, enum int_kind a, enum int_kind b )
{
    if (a == I_INT64 || b == I_INT64) return new_number( i, I_INT64 );
    return new_int( i );
}

static void DECLSPEC_NORETURN throw_operator( struct value *a, const WCHAR *name )
{
    throw_error( runtime_exception, L"InvalidOperation", L"MethodNotFound", new_string( name ),
                 L"Method invocation failed because [%s] does not contain a method named '%s'.", type_name( a ), name );
}

/* An operator that has no numeric meaning for a pointer on its left (ParserOps.ImplicitOp): the operator method of
 * the right operand's type, which none has here, or an operation that is not defined when that is a primitive too */
static void DECLSPEC_NORETURN throw_pointer_operator( struct value *a, struct value *b, const WCHAR *method,
                                                      const WCHAR *op )
{
    if (b->type != V_NULL && b->type != V_BOOL && b->type != V_CHAR && b->type != V_INT && b->type != V_DOUBLE &&
        !is_pointer( b ))
        throw_operator( b, method );
    if (b->type == V_DOUBLE && b->kind == F_DECIMAL) throw_operator( b, method );
    throw_error( runtime_exception, L"InvalidOperation", L"NotADefinedOperationForType", null,
                 L"The operation '[%s] %s [%s]' is not defined.", type_name( a ), op,
                 b->type == V_NULL ? L"$null" : type_name( b ) );
}

/* An IntPtr or UIntPtr as an operand of a numeric operation. PowerShell's binder takes it as a primitive type whose
 * type code (Object) is below every number's, so the operation is done in the type of the other operand (Int32 when
 * that is smaller or another pointer), and the pointer is cast to that type through .NET's conversion operators:
 * IntPtr has them to Int32 and Int64, UIntPtr to UInt32 and UInt64; a 64-bit value that doesn't fit in 32 bits is
 * an OverflowException. */
static struct value *pointer_number( struct value *p, struct value *other, BOOL quiet )
{
    BOOL is_unsigned = same( p->class_name, L"System.UIntPtr" );
    struct value *n = is_pointer( other ) ? NULL : as_number( other );
    enum int_kind kind = I_INT32;
    LONGLONG i = p->obj->num;

    if (quiet)  /* NULL where the cast fails */
    {
        if (n && n->type == V_INT && !n->enumeration &&
            (n->kind == I_UINT32 || n->kind == I_INT64 || n->kind == I_UINT64))
            kind = n->kind;
        if ((n && n->type == V_DOUBLE) ||
            (is_unsigned ? kind != I_UINT32 && kind != I_UINT64 : kind != I_INT32 && kind != I_INT64) ||
            (kind == I_INT32 && i != (int)i) || (kind == I_UINT32 && (ULONGLONG)i > 0xffffffff))
            return NULL;
        return new_number( i, kind );
    }
    if (n && n->type == V_DOUBLE)
        throw_error( L"System.InvalidOperationException", L"NotSpecified", L"System.InvalidOperationException", null,
                     L"No coercion operator is defined between types '%s' and '%s'.", p->class_name,
                     float_types[n->kind] );
    if (n && n->type == V_INT && !n->enumeration && (n->kind == I_UINT32 || n->kind == I_INT64 || n->kind == I_UINT64))
        kind = n->kind;
    if (is_unsigned ? kind != I_UINT32 && kind != I_UINT64 : kind != I_INT32 && kind != I_INT64)
        throw_error( L"System.InvalidOperationException", L"NotSpecified", L"System.InvalidOperationException", null,
                     L"No coercion operator is defined between types '%s' and '%s'.", p->class_name, int_types[kind] );
    if ((kind == I_INT32 && i != (int)i) || (kind == I_UINT32 && (ULONGLONG)i > 0xffffffff))
        raise_statement_error( new_error( new_exception( L"System.OverflowException",
                                                         L"Arithmetic operation resulted in an overflow.", NULL ),
                                          L"NotSpecified", L"System.OverflowException", null ) );
    return new_number( i, kind );
}

struct value *arithmetic( enum op op, struct value *a, struct value *b )
{
    static const WCHAR *const names[] = { L"op_Addition", L"op_Subtraction", L"op_Multiply", L"op_Division",
                                          L"op_Modulus" };
    static const WCHAR *const symbols[] = { L"+", L"-", L"*", L"/", L"%" };
    struct value *x, *y, *r;
    unsigned int i;

    if (op == OP_ADD)
    {
        if (a->type == V_NULL) return b;
        if (a->type == V_ARRAY)
        {
            r = new_array();
            r->size = a->count + list_count( b ) + 1;
            r->items = xalloc( r->size * sizeof(*r->items) );
            output_add( r, a );
            output_add( r, b );
            return r;
        }
        if (a->type == V_HASH && b->type == V_HASH)
        {
            r = new_hash( FALSE );
            for (i = 0; i < a->hash_count; i++) hash_set( r, a->entries[i].key, a->entries[i].value );
            for (i = 0; i < b->hash_count; i++)
            {
                if (hash_find( r, b->entries[i].key ))
                    throw_error( L"System.ArgumentException", L"OperationStopped", L"System.ArgumentException", null,
                                 L"Item has already been added. Key in dictionary: '%s'  Key being added: '%s'",
                                 to_string( b->entries[i].key ), to_string( b->entries[i].key ) );
                hash_set( r, b->entries[i].key, b->entries[i].value );
            }
            return r;
        }
        if (a->type == V_STRING || a->type == V_CHAR)
        {
            struct text t = { NULL };
            text_add_len( &t, to_string( a ), a->type == V_STRING ? a->len : 1 );
            text_add_len( &t, to_string( b ), b->type == V_STRING ? b->len : wcslen( to_string( b ) ) );
            return new_string_len( t.s, t.len );
        }
        if (a->type == V_DATE) return new_date( a->i + convert_to( b, L"System.TimeSpan" )->i, a->kind );
        if (a->type == V_SPAN)
            return b->type == V_DATE ? new_date( a->i + b->i, b->kind ) :
                new_span( a->i + convert_to( b, L"System.TimeSpan" )->i );
    }
    if (op == OP_SUB)
    {
        if (a->type == V_DATE && b->type == V_SPAN) return new_date( a->i - b->i, a->kind );
        if (a->type == V_DATE) return new_span( a->i - convert_to( b, L"System.DateTime" )->i );
        if (a->type == V_SPAN) return new_span( a->i - convert_to( b, L"System.TimeSpan" )->i );
    }
    if (op == OP_MUL)
    {
        if (a->type == V_STRING)
        {
            LONGLONG count = to_int( b );
            struct text t = { NULL };
            if (count < 0) throw_operator( a, names[2] );
            while (count--) text_add_len( &t, a->s, a->len );
            return new_string_len( text_get( &t ), t.len );
        }
        if (a->type == V_ARRAY)
        {
            LONGLONG count = to_int( b );
            r = new_array();
            while (count-- > 0) output_add( r, a );
            return r;
        }
        if (a->type == V_NULL) return null;
    }
    if (is_pointer( a ))  /* a number, see pointer_number(); * is no numeric operation for it */
    {
        if (op == OP_MUL ||
            (b->type != V_NULL && b->type != V_BOOL && b->type != V_CHAR && b->type != V_INT && b->type != V_DOUBLE &&
             b->type != V_STRING && !is_pointer( b )))
            throw_pointer_operator( a, b, names[op - OP_ADD], symbols[op - OP_ADD] );
        x = pointer_number( a, b, FALSE );
        y = is_pointer( b ) ? pointer_number( b, a, FALSE ) : to_number( b );
    }
    else
    {
        if (a->type == V_ARRAY || a->type == V_HASH || a->type == V_OBJECT || a->type == V_BLOCK || a->type == V_TYPE ||
            a->type == V_DATE || a->type == V_SPAN || a->type == V_COM)
            throw_operator( a, names[op - OP_ADD] );
        x = to_number( a );
        y = is_pointer( b ) ? pointer_number( b, a, FALSE ) : to_number( b );
    }
    if (x->type == V_INT && y->type == V_INT)
    {
        LONGLONG result;
        switch (op)
        {
        case OP_ADD: if (__builtin_add_overflow( x->i, y->i, &result )) break; return number_result( result, x->kind,
                y->kind );
        case OP_SUB: if (__builtin_sub_overflow( x->i, y->i, &result )) break; return number_result( result, x->kind,
                y->kind );
        case OP_MUL:
            /* checked through doubles: 32-bit builds have no 128-bit multiplication */
            if (fabs( (double)x->i * (double)y->i ) > 9.2e18) break;
            return number_result( x->i * y->i, x->kind, y->kind );
        default:
            if (!y->i)
                raise_statement_error( new_error( new_exception( runtime_exception, L"Attempted to divide by zero.",
                    new_exception( L"System.DivideByZeroException", L"Attempted to divide by zero.", NULL ) ),
                    L"NotSpecified", L"RuntimeException", null ) );
            if (y->i == -1) return op == OP_DIV ? new_int( -x->i ) : new_int( 0 );
            if (op == OP_MOD) return number_result( x->i % y->i, x->kind, y->kind );
            if (!(x->i % y->i)) return number_result( x->i / y->i, x->kind, y->kind );
        }
    }
    {
        double p = to_double( x ), q = to_double( y );
        r = new_double( op == OP_ADD ? p + q : op == OP_SUB ? p - q : op == OP_MUL ? p * q : op == OP_DIV ? p / q :
                        fmod( p, q ) );
        if ((x->type == V_DOUBLE && x->kind == F_DECIMAL) || (y->type == V_DOUBLE && y->kind == F_DECIMAL))
        {
            if (!q && (op == OP_DIV || op == OP_MOD))
                throw_error( runtime_exception, L"NotSpecified", L"RuntimeException", null,
                             L"Attempted to divide by zero." );
            r->kind = F_DECIMAL;
        }
        return r;
    }
}

struct as_operands { struct value *v, *result; const WCHAR *type; };

static void convert_as( void *arg )
{
    struct as_operands *as = arg;
    as->result = try_convert( as->v, as->type );
}

/* converts without an error; NULL if it fails */
struct value *convert_quietly( struct value *v, const WCHAR *type )
{
    struct as_operands as = { v, NULL, type };
    unsigned int errors = error_history->count;

    if (protect( convert_as, &as ) == FLOW_NONE) return as.result;
    if (error_history->count > errors)
    {
        error_history->count--;
        memmove( error_history->items, error_history->items + 1, error_history->count * sizeof(*error_history->items) );
    }
    return NULL;
}

struct value *eval_binary( struct node *n )
{
    BOOL cs = n->flag;
    struct value *a = eval( n->kids[0] ), *b, *r;
    unsigned int i;

    if (n->op == OP_AND) return new_bool( to_bool( a ) && to_bool( eval( n->kids[1] ) ) );
    if (n->op == OP_OR) return new_bool( to_bool( a ) || to_bool( eval( n->kids[1] ) ) );
    b = eval( n->kids[1] );

    switch (n->op)
    {
    case OP_XOR: return new_bool( to_bool( a ) != to_bool( b ) );
    case OP_BAND: case OP_BOR: case OP_BXOR:
    {
        struct value *x = is_pointer( a ) ? pointer_number( a, b, FALSE ) : to_number( a ),
                     *y = is_pointer( b ) ? pointer_number( b, a, FALSE ) : to_number( b );
        LONGLONG p = to_int( x ), q = to_int( y ), result = n->op == OP_BAND ? p & q : n->op == OP_BOR ? p | q : p ^ q;
        if (x->type == V_INT && x->enumeration) return new_enum( x->enumeration, result );
        return number_result( result, x->kind, y->kind );
    }
    case OP_SHL: case OP_SHR:
    {
        struct value *x;
        LONGLONG p, shift;
        if (is_pointer( a ))
            throw_pointer_operator( a, b->type == V_STRING ? to_number( b ) : b,
                                    n->op == OP_SHL ? L"op_LeftShift" : L"op_RightShift",
                                    n->op == OP_SHL ? L"-shl" : L"-shr" );
        x = to_number( a );
        p = to_int( x );
        shift = is_pointer( b ) ? pointer_number( b, new_int( 0 ), FALSE )->i : to_int( b );
        if (x->kind == I_INT64) return new_number( n->op == OP_SHL ? p << (shift & 63) : p >> (shift & 63), I_INT64 );
        return new_int( n->op == OP_SHL ? (int)((unsigned int)p << (shift & 31)) : (int)p >> (shift & 31) );
    }
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: return arithmetic( n->op, a, b );
    case OP_RANGE:
    {
        LONGLONG from = convert_int( a, I_INT32 )->i, to = convert_int( b, I_INT32 )->i, step = from <= to ? 1 : -1;
        r = new_array();
        for (;; from += step)
        {
            array_add( r, new_int( from ) );
            if (from == to) return r;
        }
    }
    case OP_F:
        if (b->type != V_ARRAY) { r = new_array(); array_add( r, b ); b = r; }
        return string_value( format_string( to_string( a ), b ) );
    case OP_CONTAINS: return new_bool( contains_value( a, b, cs, FALSE ) );
    case OP_NOTCONTAINS: return new_bool( !contains_value( a, b, cs, FALSE ) );
    case OP_IN: return new_bool( contains_value( b, a, cs, TRUE ) );
    case OP_NOTIN: return new_bool( !contains_value( b, a, cs, TRUE ) );
    case OP_SPLIT: return split_operator( a, b, cs );
    case OP_JOIN: return string_value( join_values( a, to_string( b ) ) );
    case OP_REPLACE:
    {
        struct value *with = list_count( b ) > 1 ? item( b, 1 ) : new_string( L"" ), *by = list_count( b ) ?
            list_item( b, 0 ) : b;
        struct regex *re = by->type == V_OBJECT && same( by->class_name, L"System.Text.RegularExpressions.Regex" ) ?
                           by->obj->data : regex_compile( to_string( by ), cs ? 0 : RE_ICASE );
        if (with->type == V_BLOCK) with = new_string( block_text( with ) );
        if (a->type != V_ARRAY) return string_value( regex_replace( re, to_string( a ), with, -1 ) );
        r = new_array();
        for (i = 0; i < a->count; i++)
            array_add( r, string_value( regex_replace( re, to_string( item( a, i ) ), with, -1 ) ) );
        return r;
    }
    case OP_IS: case OP_ISNOT:
    {
        const WCHAR *type = b->type == V_TYPE ? b->s : resolve_type( to_string( b ) );
        return new_bool( is_type( a, type ) == (n->op == OP_IS) );
    }
    case OP_AS:
    {
        struct value *r = convert_quietly( a, b->type == V_TYPE ? b->s : resolve_type( to_string( b ) ) );
        return r ? r : null;
    }
    }

    if (a->type == V_ARRAY)  /* a comparison with a collection filters it */
    {
        r = new_array();
        for (i = 0; i < a->count; i++) if (compare_with( n->op, item( a, i ), b, cs, FALSE )) array_add( r, item( a, i ) );
        return r;
    }
    return new_bool( compare_with( n->op, a, b, cs, TRUE ) );
}

/* members */

/* the names of an object's properties */
struct value *property_names( struct value *v )
{
    struct value *names = new_array();
    unsigned int i;

    if (v->type == V_OBJECT)
    {
        const WCHAR *p = v->obj->class ? v->obj->class->names : L"";
        while (*p)
        {
            const WCHAR *end = wcschr( p, '|' );
            size_t len = end ? end - p : wcslen( p );
            array_add( names, new_string_len( p, len ) );
            p += len + (end != NULL);
        }
        for (i = 0; i < v->obj->count; i++)
            if (v->obj->props[i].kind != P_METHOD && !v->obj->props[i].hidden)
                array_add( names, new_string( v->obj->props[i].name ) );
    }
    else if (v->type == V_HASH)
    {
        static const WCHAR *const hash_names[] = { L"Count", L"Keys", L"Values" };
        for (i = 0; i < ARRAY_SIZE(hash_names); i++) array_add( names, new_string( hash_names[i] ) );
    }
    else if (v->type == V_STRING || v->type == V_ARRAY) array_add( names, new_string( L"Length" ) );
    else if (v->type == V_DATE)
    {
        static const WCHAR *const date_names[] = { L"DateTime", L"Date", L"Day", L"DayOfWeek", L"DayOfYear", L"Hour",
                                                   L"Kind",
            L"Millisecond", L"Minute", L"Month", L"Second", L"Ticks", L"TimeOfDay", L"Year" };
        for (i = 0; i < ARRAY_SIZE(date_names); i++) array_add( names, new_string( date_names[i] ) );
    }
    else if (v->type == V_SPAN)
    {
        static const WCHAR *const span_names[] = { L"Days", L"Hours", L"Minutes", L"Seconds", L"Milliseconds", L"Ticks",
            L"TotalDays", L"TotalHours", L"TotalMinutes", L"TotalSeconds", L"TotalMilliseconds" };
        for (i = 0; i < ARRAY_SIZE(span_names); i++) array_add( names, new_string( span_names[i] ) );
    }
    return names;
}

/* $x.PSObject */
struct value *ps_object( struct value *v )
{
    struct value *set = new_object( L"System.Management.Automation.PSMemberSet" ), *list = new_array(), *names,
        *types_list = new_array();
    const WCHAR *type;
    unsigned int i;

    names = property_names( v );
    for (i = 0; i < names->count; i++)
    {
        struct value *prop = new_object( L"System.Management.Automation.PSNoteProperty" );
        struct value *value = member_quietly( v, item( names, i )->s );
        object_set( prop, L"MemberType", new_string( v->type == V_OBJECT && !v->obj->class ? L"NoteProperty" :
                                                     L"Property" ) );
        object_set( prop, L"IsSettable", new_bool( TRUE ) );
        object_set( prop, L"IsGettable", new_bool( TRUE ) );
        object_set( prop, L"Value", value );
        object_set( prop, L"TypeNameOfValue", new_string( value->type == V_NULL ? L"System.Object" : type_name( value ) ) );
        object_set( prop, L"Name", item( names, i ) );
        object_set( prop, L"IsInstance", new_bool( TRUE ) );
        prop->obj->data = v;
        array_add( list, prop );
    }
    list->class_name = L"System.Management.Automation.PSMemberInfo";
    for (type = type_name( v ); type; type = base_type( type )) array_add( types_list, new_string( type ) );
    object_set( set, L"Properties", list );
    object_set( set, L"TypeNames", types_list );
    object_set( set, L"BaseObject", v );
    return set;
}

struct value *date_member( struct value *v, const WCHAR *name )
{
    struct date d;
    get_date( v->i, &d );
    if (same( name, L"Year" )) return new_int( d.year );
    if (same( name, L"Month" )) return new_int( d.month );
    if (same( name, L"Day" )) return new_int( d.day );
    if (same( name, L"Hour" )) return new_int( d.hour );
    if (same( name, L"Minute" )) return new_int( d.minute );
    if (same( name, L"Second" )) return new_int( d.second );
    if (same( name, L"Millisecond" )) return new_int( d.fraction / 10000 );
    if (same( name, L"Ticks" )) return new_number( v->i, I_INT64 );
    if (same( name, L"Date" )) return new_date( v->i - v->i % TICKS_PER_DAY, v->kind );
    if (same( name, L"TimeOfDay" )) return new_span( v->i % TICKS_PER_DAY );
    if (same( name, L"DayOfWeek" )) return new_enum( find_enumeration( L"System.DayOfWeek" ), d.weekday );
    if (same( name, L"DayOfYear" )) return new_int( days_before( d.year, d.month ) - days_before( d.year, 1 ) + d.day );
    if (same( name, L"Kind" )) return new_enum( find_enumeration( L"System.DateTimeKind" ), v->kind );
    if (same( name, L"DateTime" )) return string_value( format_date( v, L"F" ) );
    return null;
}

static struct value *span_member( struct value *v, const WCHAR *name )
{
    static const struct { const WCHAR *name; LONGLONG unit; int modulus; } parts[] =
    {
        { L"Days", TICKS_PER_DAY, 0 }, { L"Hours", TICKS_PER_SECOND * 3600, 24 }, { L"Minutes", TICKS_PER_SECOND * 60, 60 },
        { L"Seconds", TICKS_PER_SECOND, 60 }, { L"Milliseconds", TICKS_PER_SECOND / 1000, 1000 },
    };
    unsigned int i;
    if (same( name, L"Ticks" )) return new_number( v->i, I_INT64 );
    for (i = 0; i < ARRAY_SIZE(parts); i++)
    {
        LONGLONG n = v->i / parts[i].unit;
        if (same( name, parts[i].name )) return new_int( parts[i].modulus ? n % parts[i].modulus : n );
        if (starts_with( name, L"Total" ) && same( name + 5, parts[i].name ))
            return new_double( (double)v->i / parts[i].unit );
    }
    return null;
}

/* a property of a value; NULL if it has none of that name */
struct value *get_member( struct value *obj, const WCHAR *name )
{
    struct property *prop;
    struct value *r;
    unsigned int i;

    if (one_of( name, L"PSObject" ) && obj->type != V_NULL) return ps_object( obj );
    switch (obj->type)
    {
    case V_NULL: return one_of( name, L"Count|Length" ) ? new_int( 0 ) : NULL;
    case V_STRING: if (same( name, L"Length" )) return new_int( obj->len ); break;
    case V_DATE: r = date_member( obj, name ); if (r != null) return r; break;
    case V_SPAN: r = span_member( obj, name ); if (r != null) return r; break;
    case V_ARRAY:
        if (one_of( name, obj->list ? L"Count|Capacity" : L"Count|Length|LongLength" )) return new_int( obj->count );
        if (same( name, L"Rank" )) return new_int( 1 );
        if (one_of( name, L"IsReadOnly|IsFixedSize|IsSynchronized" ))
            return new_bool( same( name, L"IsFixedSize" ) && !obj->list );
        {
            BOOL found = FALSE;
            r = new_array();  /* member enumeration */
            for (i = 0; i < obj->count; i++)
            {
                struct value *v = get_member( item( obj, i ), name );
                if (!v) continue;
                found = TRUE;
                output_add( r, v );
            }
            return found ? unwrap( r ) : NULL;
        }
    case V_HASH:
        if ((r = hash_get( obj, name ))) return r;
        if (same( name, L"Count" )) return new_int( obj->hash_count );
        if (same( name, L"Keys" ) || same( name, L"Values" ))
        {
            r = new_array();
            for (i = 0; i < obj->hash_count; i++)
                array_add( r, upper( *name ) == 'K' ? obj->entries[i].key : obj->entries[i].value );
            return r;
        }
        if (one_of( name, L"IsReadOnly|IsFixedSize|IsSynchronized" )) return new_bool( FALSE );
        return NULL;
    case V_OBJECT:
        if ((prop = find_property( obj, name )))
        {
            /* a struct's field that is a struct gives a copy, as a .NET field of a value type does, and so does a
             * script class's property of a struct type */
            if (prop->kind == P_NOTE && is_script_instance( obj )) return script_get_property( obj, prop );
            if (prop->kind == P_NOTE) return native_copy_field( obj, prop->value );
            if (prop->kind == P_GETTER)
            {
                struct value *block = new_block( prop->value->block );
                block->block_this = obj;
                return unwrap( invoke_block( block, NULL, 0, NULL ) );
            }
            return new_string( type_name( prop->value ) );
        }
        if (obj->obj->class && (r = obj->obj->class->get( obj, name ))) return r;
        break;
    case V_TYPE:
        if (same( name, L"Name" )) return new_string( short_type( obj->s ) );
        if (same( name, L"FullName" )) return new_string( obj->s );
        if (same( name, L"Namespace" ))
        {
            const WCHAR *dot = wcsrchr( obj->s, '.' );
            return dot ? new_string_len( obj->s, dot - obj->s ) : null;
        }
        if (same( name, L"BaseType" )) return base_type( obj->s ) ? new_type( base_type( obj->s ) ) : null;
        if (same( name, L"IsArray" )) return new_bool( wcsstr( obj->s, L"[]" ) != NULL );
        if (same( name, L"IsEnum" )) return new_bool( find_enumeration( obj->s ) != NULL );
        break;
    case V_COM: return com_get( obj, name );
    case V_INT: if (obj->enumeration && same( name, L"value__" )) return new_int( obj->i ); break;
    default: break;
    }
    if (one_of( name, L"Count|Length" )) return new_int( 1 );
    return NULL;
}

struct value *member_of( struct value *obj, const WCHAR *name )
{
    struct value *v = get_member( obj, name );
    return v ? v : null;
}

struct member_read { struct value *obj, *result; const WCHAR *name; };

static void read_member( void *arg )
{
    struct member_read *read = arg;
    read->result = get_member( read->obj, read->name );
}

/* a member as what lists all of an object's properties reads it (formatting, Select-Object, CSV, CLIXML, JSON,
 * .PSObject): a property whose getter fails is $null there, without an error; NULL if there is no such member */
struct value *get_member_quietly( struct value *obj, const WCHAR *name )
{
    struct member_read read = { obj, NULL, name };
    unsigned int errors = error_history->count;
    enum flow flow;

    if ((flow = protect( read_member, &read )) == FLOW_NONE) return read.result;
    if (flow != FLOW_ERROR) raise_flow( flow );
    if (error_history->count > errors)
    {
        error_history->count--;
        memmove( error_history->items, error_history->items + 1, error_history->count * sizeof(*error_history->items) );
    }
    return null;
}

struct value *member_quietly( struct value *obj, const WCHAR *name )
{
    struct value *v = get_member_quietly( obj, name );
    return v ? v : null;
}

struct value *get_index( struct value *obj, struct value *index )
{
    unsigned int i;

    if (obj->type == V_NULL)
        throw_error( runtime_exception, L"InvalidOperation", L"NullArray", null, L"Cannot index into a null array." );
    if (obj->type == V_HASH)
    {
        struct entry *entry;
        if (index->type == V_ARRAY)
        {
            struct value *r = new_array();
            for (i = 0; i < index->count; i++) array_add( r, get_index( obj, item( index, i ) ) );
            return r;
        }
        if ((entry = hash_find( obj, index ))) return entry->value;
        if (obj->ordered && index->type == V_INT)
        {
            LONGLONG at = index->i < 0 ? index->i + obj->hash_count : index->i;
            if (at >= 0 && at < obj->hash_count) return obj->entries[at].value;
        }
        return null;
    }
    if (obj->type == V_COM) return call_method( obj, L"Item", &index, 1 );
    if (obj->type == V_OBJECT)
    {
        struct value *v = object_get( obj, L"Item" );
        if (v && v->type == V_HASH) return get_index( v, index );
        if (index->type == V_STRING && (v = get_member( obj, index->s ))) return v;
    }
    if (index->type == V_ARRAY)
    {
        struct value *r = new_array();
        for (i = 0; i < index->count; i++)
        {
            struct value *v = get_index( obj, item( index, i ) );
            if (v != &empty_value) array_add( r, v );
        }
        return r;
    }
    if (obj->type == V_ARRAY)
    {
        LONGLONG at;
        if (index->type == V_STRING && !as_number( index ))  /* a property, a regex group...: by its name */
        {
            for (i = 0; i < obj->count; i++)
                if (same( to_string( member_of( item( obj, i ), L"Name" ) ), index->s )) return item( obj, i );
            if (!obj->class_name) to_int( index );
            return null;
        }
        at = to_int( index );
        if (at < 0) at += obj->count;
        if (at >= 0 && at < obj->count)  /* an element of an array of structs is a copy */
            return obj->class_name && !obj->list ? native_copy( item( obj, at ) ) : item( obj, at );
        if (obj->list && (at < 0 || at >= obj->count)) return null;
        return &empty_value;
    }
    if (obj->type == V_STRING)
    {
        LONGLONG at = to_int( index );
        if (at < 0) at += obj->len;
        if (at < 0 || at >= obj->len) return &empty_value;
        return new_char( obj->s[at] );
    }
    if (index->type == V_INT && (index->i == 0 || index->i == -1)) return obj;
    throw_error( runtime_exception, L"InvalidOperation", L"CannotIndex", obj, L"Unable to index into an object of type %s.",
                 type_name( obj ) );
}

static WCHAR *member_name( struct node *n )
{
    return n->name ? n->name : to_string( eval( n->kids[1] ) );
}

/* assignment */

/* [ref]: its Value is the variable's */

static struct value *reference_get( struct value *obj, const WCHAR *name )
{
    struct variable *v = obj->obj->data;
    return same( name, L"Value" ) ? v->value : NULL;
}

static const struct class reference_class = { L"Value", reference_get };

static struct value *new_reference( struct node *target )
{
    struct value *ref = new_object( L"System.Management.Automation.PSReference" ), *value = eval( target );
    const WCHAR *name = target->name;
    struct scope *scope;

    if (value == &empty_value) value = null;
    if (target->type != N_VARIABLE || one_of( name, L"null|true|false" ))
    {
        object_set( ref, L"Value", value );
        return ref;
    }
    scope = prefix_scope( &name );
    ref->obj->data = find_variable( scope ? scope : ctx.scope, intern( name ), !scope );
    if (!ref->obj->data)
    {
        set_variable( target->name, value );
        ref->obj->data = find_variable( scope ? scope : ctx.scope, intern( name ), FALSE );
    }
    ref->obj->class = &reference_class;
    return ref;
}

void set_member( struct value *obj, const WCHAR *name, struct value *value )
{
    struct property *prop;

    if (obj->type == V_HASH) { hash_set( obj, new_string( name ), value ); return; }
    if (obj->type == V_COM) { com_set( obj, name, value ); return; }
    if (obj->type == V_ARRAY && obj->count)
    {
        unsigned int i;
        for (i = 0; i < obj->count; i++) set_member( item( obj, i ), name, value );
        return;
    }
    if (obj->type == V_OBJECT)
    {
        if ((prop = find_property( obj, name )) && prop->kind == P_NOTE)
        {
            if (is_script_instance( obj )) { script_set_property( obj, prop, value ); return; }
            if (native_set_field( obj, name, value )) return;
            prop->value = value;
            if (same( obj->class_name, L"System.Management.Automation.PSNoteProperty" ) && same( name, L"Value" ) &&
                obj->obj->data)
                set_member( obj->obj->data, to_string( object_get( obj, L"Name" ) ), value );
            return;
        }
        if (obj->obj->class == &reference_class && same( name, L"Value" ))
        {
            ((struct variable *)obj->obj->data)->value = value;
            return;
        }
        if (set_class_member( obj, name, value )) return;
    }
    if (obj->type == V_NULL)
        throw_error( runtime_exception, L"InvalidOperation", L"PropertyNotFound", null,
                     L"The property '%s' cannot be found on this object. Verify that the property exists and can be set.",
                     name );
    throw_error( runtime_exception, L"InvalidOperation", L"PropertyAssignmentException", null,
                 L"The property '%s' cannot be found on this object. Verify that the property exists and can be set.",
                 name );
}

/* a method call's object, name and arguments, evaluated once */
struct call_site
{
    struct node *node;
    struct value *obj, **args;
    WCHAR *name;
    unsigned int argc;
};

static void eval_call_site( struct node *n, struct call_site *s );
static struct value *invoke_call_site( struct call_site *s );
static void assign_call_site( struct call_site *s, struct value *value );

static void assign( struct node *target, struct value *value )
{
    unsigned int i;

    switch (target->type)
    {
    case N_VARIABLE: set_variable( target->name, native_copy( value ) ); return;
    case N_CAST:
    {
        const WCHAR *type = resolve_type( target->name );
        if (target->kids[0]->type == N_VARIABLE)
        {
            const WCHAR *name = target->kids[0]->name;
            struct scope *scope = prefix_scope( &name );
            struct variable *v;
            if (!scope) scope = ctx.scope;
            value = native_copy( convert_to( value, type ) );
            if ((v = find_variable( scope, intern( name ), FALSE ))) v->type = NULL;
            set_variable( target->kids[0]->name, value );
            if ((v = find_variable( scope, intern( name ), FALSE ))) v->type = type;
        }
        else assign( target->kids[0], convert_to( value, type ) );
        return;
    }
    case N_MEMBER:
        if (target->flag)
        {
            struct value *type = eval( target->kids[0] );
            WCHAR *name = member_name( target );
            if (type->type == V_TYPE && set_static( type->s, name, value )) return;
            throw_error( runtime_exception, L"InvalidOperation", L"PropertyNotFound", null,
                         L"The property '%s' cannot be found on this object. Verify that the property exists and can "
                         L"be set.", name );
        }
        set_member( eval( target->kids[0] ), member_name( target ), value );
        return;
    case N_CALL:
    {
        struct call_site s;
        eval_call_site( target, &s );
        assign_call_site( &s, value );
        return;
    }
    case N_INDEX:
    {
        struct value *obj = eval( target->kids[0] ), *index = eval( target->kids[1] );
        if (obj->type == V_HASH) { hash_set( obj, index, value ); return; }
        if (obj->type == V_ARRAY)
        {
            LONGLONG at = to_int( index );
            if (at < 0) at += obj->count;
            if (at < 0 || at >= obj->count)
                throw_error( L"System.IndexOutOfRangeException", L"OperationStopped", L"System.IndexOutOfRangeException",
                             null,
                             L"Index was outside the bounds of the array." );
            if (obj->bytes) { obj->bytes[at] = convert_int( value, I_BYTE )->i; return; }
            obj->items[at] = obj->class_name && !obj->list ? native_copy( convert_to( value, obj->class_name ) ) :
                value;
            return;
        }
        if (obj->type == V_NULL)
            throw_error( runtime_exception, L"InvalidOperation", L"NullArray", null, L"Cannot index into a null array." );
        if (obj->type == V_OBJECT && object_get( obj, L"Item" ))
        {
            hash_set( object_get( obj, L"Item" ), index, value );
            return;
        }
        throw_error( runtime_exception, L"InvalidOperation", L"CannotIndex", null,
                     L"Unable to index into an object of type %s.", type_name( obj ) );
    }
    case N_ARRAY:  /* $a, $b = ...: the last one takes what remains */
        for (i = 0; i < target->count; i++)
        {
            struct value *part = null;
            if (i + 1 < target->count) part = i < list_count( value ) ? list_item( value, i ) : null;
            else if (i < list_count( value ))
            {
                unsigned int j;
                struct value *rest = new_array();
                for (j = i; j < list_count( value ); j++) array_add( rest, list_item( value, j ) );
                part = unwrap( rest );
            }
            assign( target->kids[i], part );
        }
        return;
    default: return;
    }
}

static struct value *eval_assign( struct node *n )
{
    struct value *value = eval_statement( n->kids[1] );

    ctx.node = n;
    if (n->kids[0]->type == N_CALL)  /* the object and the arguments are evaluated once, for += too */
    {
        struct call_site s;
        eval_call_site( n->kids[0], &s );
        if (n->name[0] != '=')
        {
            static const WCHAR letters[] = L"+-*/%";
            struct value *old = invoke_call_site( &s );
            if (old == &empty_value) old = null;
            value = arithmetic( OP_ADD + (wcschr( letters, n->name[0] ) - letters), old, value );
        }
        else if (value == &empty_value) value = null;
        assign_call_site( &s, value );
        return value;
    }
    if (n->name[0] != '=')
    {
        static const WCHAR letters[] = L"+-*/%";
        value = arithmetic( OP_ADD + (wcschr( letters, n->name[0] ) - letters), eval( n->kids[0] ), value );
    }
    else if (value == &empty_value && n->kids[0]->type != N_VARIABLE) value = null;
    if (n->kids[0]->type == N_VARIABLE && value == &empty_value)
    {
        /* the variable keeps that there was no output */
        const WCHAR *name = n->kids[0]->name;
        struct variable *v;
        struct scope *scope;
        set_variable( name, null );
        scope = prefix_scope( &name );
        if ((v = find_variable( scope ? scope : ctx.scope, intern( name ), FALSE )) && !v->type) v->value = value;
        return value;
    }
    assign( n->kids[0], value );
    return value;
}

/* the script class of ([Base]$this), which calls the methods of that base class; NULL if it is not that */
static const struct script_type *base_call( struct node *target, struct value *obj )
{
    struct script_type *t;
    const struct script_type *c;

    if (target->type == N_PAREN && target->kids[0]->type == N_PIPELINE && target->kids[0]->count == 1)
        target = target->kids[0]->kids[0];
    if (target->type != N_CAST || target->kids[0]->type != N_VARIABLE || !same( target->kids[0]->name, L"this" ) ||
        !is_script_instance( obj ) || !(t = find_script_type( target->name )))
        return NULL;
    for (c = obj->obj->data; c; c = c->base_class) if (c == t) return t;
    return NULL;
}

static void eval_call_site( struct node *n, struct call_site *s )
{
    unsigned int i;

    s->node = n;
    s->obj = NULL;
    s->argc = n->count - 2;
    s->args = xalloc( (n->count + 1) * sizeof(*s->args) );
    if (!(n->flag && n->kids[0]->type == N_TYPE)) s->obj = eval( n->kids[0] );
    s->name = member_name( n );
    for (i = 0; i < s->argc; i++)
    {
        s->args[i] = eval( n->kids[i + 2] );
        if (s->args[i] == &empty_value) s->args[i] = null;
    }
}

static struct value *invoke_call_site( struct call_site *s )
{
    struct node *n = s->node;
    struct value *obj = s->obj, **args = s->args, *r;
    unsigned int argc = s->argc;
    const struct script_type *base = NULL;
    WCHAR *name = s->name;

    method_name = name;
    method_argc = argc;
    if (n->flag)
    {
        const WCHAR *type = obj ? obj->type == V_TYPE ? obj->s : type_name( obj ) : resolve_type( n->kids[0]->name );
        struct script_type *t = find_script_type( type );
        if (t && same( name, L"new" )) return script_construct( t, args, argc, TRUE );
        r = same( name, L"new" ) ? new_net_object( type, args, argc ) : static_call( type, name, args, argc );
        if (r) return r;
        FIXME( "method %s of type %s is not known\n", debugstr_w(name), debugstr_w(type) );
        throw_error( runtime_exception, L"InvalidOperation", L"MethodNotFound", new_string( name ),
                     L"Method invocation failed because [%s] does not contain a method named '%s'.", type, name );
    }
    if (obj && (base = base_call( n->kids[0], obj )) && (r = script_method( obj, base, name, args, argc ))) return r;
    return call_method( obj, name, args, argc );
}

static struct value *eval_call( struct node *n )
{
    struct call_site s;
    eval_call_site( n, &s );
    return invoke_call_site( &s );
}

/* $obj.Name( args ) = value. A parameterized property (Item of a collection, a COM property with arguments) is set;
 * as in PowerShell's binder, a method that is no such property is called with the arguments, and the value goes
 * nowhere. */
static void assign_call_site( struct call_site *s, struct value *value )
{
    if (s->node->flag || base_call( s->node->kids[0], s->obj ))
    {
        invoke_call_site( s );
        return;
    }
    method_name = s->name;
    method_argc = s->argc;
    set_parameterized( s->obj, s->name, s->args, s->argc, value );
}

struct value *eval( struct node *n )
{
    struct value *v;
    unsigned int i;

    switch (n->type)
    {
    case N_LITERAL: return n->value;
    case N_EXPANDABLE:
    {
        struct text t = { NULL };
        for (i = 0; i < n->count; i++)
        {
            v = eval( n->kids[i] );
            if (v->type == V_STRING) text_add_len( &t, v->s, v->len );
            else text_add( &t, to_string( v ) );
        }
        return new_string_len( text_get( &t ), t.len );
    }
    case N_VARIABLE: return get_variable( n->name );
    case N_UNARY:
        v = eval( n->kids[0] );
        if (same( n->name, L"not" )) return new_bool( !to_bool( v ) );
        if (same( n->name, L"bnot" ))
        {
            v = to_number( v );
            return v->kind == I_INT64 ? new_number( ~v->i, I_INT64 ) : new_int( ~to_int( v ) );
        }
        if (same( n->name, L"join" )) return string_value( join_values( v, L"" ) );
        if (same( n->name, L"split" ))
        {
            struct value *r = new_array(), *one;
            unsigned int j;
            for (i = 0; i < list_count( v ); i++)
            {
                WCHAR *s = to_string( list_item( v, i ) );
                one = regex_split( regex_compile( L"\\s+", 0 ), trimmed( s, s + wcslen( s ) ), 0 );
                for (j = 0; j < one->count; j++) array_add( r, item( one, j ) );
            }
            return r;
        }
        /* + and - of a pointer add it to 0 and subtract it from 0, as for other values that aren't numbers */
        if (is_pointer( v )) return arithmetic( n->name[0] == '+' ? OP_ADD : OP_SUB, new_int( 0 ), v );
        v = to_number( v );
        if (n->name[0] == '+') return v;
        if (v->type == V_DOUBLE) { struct value *r = new_double( -v->d ); r->kind = v->kind; return r; }
        return number_result( -v->i, v->kind, v->kind );
    case N_INCREMENT:
    {
        struct call_site s;
        struct value *old;
        if (n->kids[0]->type == N_CALL)
        {
            eval_call_site( n->kids[0], &s );
            old = invoke_call_site( &s );
            if (old == &empty_value) old = null;
        }
        else old = eval( n->kids[0] );
        if (old->type != V_NULL && old->type != V_INT && old->type != V_DOUBLE)
            throw_error( runtime_exception, L"InvalidOperation", L"OperatorRequiresNumber", null,
                         L"The '%s' operator works only on numbers. The operand is a '%s'.", n->name, type_name( old ) );
        v = arithmetic( n->name[0] == '+' ? OP_ADD : OP_SUB, old->type == V_NULL ? new_int( 0 ) : old, new_int( 1 ) );
        if (n->kids[0]->type == N_CALL) assign_call_site( &s, v );
        else assign( n->kids[0], v );
        return n->flag ? (old->type == V_NULL ? new_int( 0 ) : old) : v;
    }
    case N_BINARY: return eval_binary( n );
    case N_CAST:
    {
        const WCHAR *type = resolve_type( n->name );
        if (same( type, L"System.Collections.Specialized.OrderedDictionary" ) && n->kids[0]->type != N_HASH)
            throw_error( runtime_exception, L"ParserError", L"OrderedAttributeOnlyOnHashLiteralNode", null,
                         L"The ordered attribute can be specified only on a hash literal node." );
        if (same( type, L"System.Management.Automation.PSReference" )) return new_reference( n->kids[0] );
        v = eval( n->kids[0] );
        if (v == &empty_value) v = null;
        return convert_to( v, type );
    }
    case N_TYPE: return new_type( resolve_type( n->name ) );
    case N_MEMBER:
        if (n->flag)
        {
            WCHAR *name = member_name( n );
            const WCHAR *type;
            if (n->kids[0]->type == N_TYPE) type = resolve_type( n->kids[0]->name );
            else { v = eval( n->kids[0] ); type = v->type == V_TYPE ? v->s : type_name( v ); }
            v = static_member( type, name );
            if (!v) FIXME( "member %s of type %s is not known\n", debugstr_w(name), debugstr_w(type) );
            return v ? v : null;
        }
        return member_of( eval( n->kids[0] ), member_name( n ) );
    case N_CALL: return eval_call( n );
    case N_INDEX:
        v = eval( n->kids[0] );
        return get_index( v, eval( n->kids[1] ) );
    case N_SUBEXPR:
    {
        struct array_sink sink = { { array_sink_write }, new_array() };
        enum flow flow = exec_list( n->kids[0], &sink.sink );
        if (flow != FLOW_NONE) raise_flow( flow );
        return n->flag ? sink.array : unwrap( sink.array );
    }
    case N_PAREN: return eval_statement( n->kids[0] );
    case N_BLOCK: return new_block( n );
    case N_HASH:
        v = new_hash( FALSE );
        for (i = 0; i + 1 < n->count; i += 2)
        {
            struct value *key = eval( n->kids[i] ), *value = eval_statement( n->kids[i + 1] );
            if (key->type == V_NULL)
                throw_error( runtime_exception, L"InvalidOperation", L"InvalidNullKey", null,
                             L"A null key is not allowed in a hash literal." );
            if (hash_find( v, key ))
                throw_error( runtime_exception, L"InvalidOperation", L"DuplicateKeyInHashLiteral", key,
                             L"Duplicate keys '%s' are not allowed in hash literals.", to_string( key ) );
            hash_set( v, key, value == &empty_value ? null : value );
        }
        return v;
    case N_ARRAY:
        v = new_array();
        for (i = 0; i < n->count; i++)
        {
            struct value *one = eval( n->kids[i] );
            array_add( v, one == &empty_value ? null : one );
        }
        return v;
    default: return eval_statement( n );
    }
}

/* the value of a statement: that of an expression or assignment, or the output of anything else */
static struct value *eval_statement( struct node *n )
{
    struct array_sink sink = { { array_sink_write } };
    enum flow flow;

    if (n->type == N_ASSIGN) return eval_assign( n );
    if (n->type == N_PIPELINE && n->count == 1 && n->kids[0]->type != N_COMMAND) return eval( n->kids[0] );
    sink.array = new_array();
    if (n->type == N_PIPELINE) run_pipeline( n, &sink.sink );
    else
    {
        struct node list = { N_STATEMENTS };
        list.kids = &n;
        list.count = 1;
        if ((flow = exec_list( &list, &sink.sink )) != FLOW_NONE) raise_flow( flow );
    }
    return unwrap( sink.array );
}

/* statements */

static BOOL is_this_loop( struct node *n )
{
    return !unwinding.label || (n->name && same( n->name, unwinding.label ));
}

/* runs a loop's body; FALSE: the loop ends, with *flow as its result */
static BOOL loop_body( struct node *n, struct node *body, struct sink *out, enum flow *flow )
{
    *flow = exec_list( body, out );
    if (*flow == FLOW_NONE) return TRUE;
    if ((*flow == FLOW_BREAK || *flow == FLOW_CONTINUE) && is_this_loop( n ))
    {
        BOOL more = *flow == FLOW_CONTINUE;
        *flow = FLOW_NONE;
        return more;
    }
    return FALSE;
}

static BOOL condition( struct node *n )
{
    ctx.node = n;
    return to_bool( eval_statement( n ) );
}

static BOOL switch_matches( struct node *n, struct node *clause, struct value *v )
{
    struct value *want = eval( clause );

    if (want->type == V_BLOCK) return to_bool( unwrap( invoke_block( want, NULL, 0, NULL ) ) );
    if (n->op & SWITCH_REGEX) return compare_with( OP_MATCH, v, want, n->op & SWITCH_CASE, TRUE );
    if (n->op & SWITCH_WILDCARD) return compare_with( OP_LIKE, v, want, n->op & SWITCH_CASE, TRUE );
    return equal_values( v, want, n->op & SWITCH_CASE );
}

static enum flow exec_switch( struct node *n, struct sink *out )
{
    struct value *v = eval_statement( n->kids[0] ), *saved = get_variable( L"_" );
    enum flow flow = FLOW_NONE;
    unsigned int i, j, count;

    if (n->op & SWITCH_FILE) v = read_lines( to_string( v ) );
    count = v->type == V_NULL ? v != &empty_value : list_count( v );
    for (i = 0; i < count; i++)
    {
        struct value *one = v->type == V_ARRAY ? item( v, i ) : v;
        struct node *other = NULL;
        BOOL found = FALSE, more = TRUE;

        for (j = 1; j + 1 < n->count && more; j += 2)
        {
            set_variable( L"_", one );
            if (!n->kids[j]) { other = n->kids[j + 1]; continue; }
            if (!switch_matches( n, n->kids[j], one )) continue;
            found = TRUE;
            flow = exec_list( n->kids[j + 1], out );
            if (flow == FLOW_NONE) continue;
            if ((flow != FLOW_BREAK && flow != FLOW_CONTINUE) || !is_this_loop( n )) goto done;
            more = FALSE;
            if (flow == FLOW_BREAK) { flow = FLOW_NONE; goto done; }
            flow = FLOW_NONE;
        }
        if (found || !other) continue;
        set_variable( L"_", one );
        flow = exec_list( other, out );
        if (flow == FLOW_NONE) continue;
        if ((flow != FLOW_BREAK && flow != FLOW_CONTINUE) || !is_this_loop( n )) goto done;
        more = flow == FLOW_CONTINUE;
        flow = FLOW_NONE;
        if (!more) goto done;
    }
done:
    set_variable( L"_", saved );
    return flow;
}

static BOOL catches( struct node *catch_types, struct value *record )
{
    struct value *e = object_get( record, L"Exception" );
    unsigned int i;

    if (!catch_types->count) return TRUE;
    for (; e && e->type == V_OBJECT; e = object_get( e, L"InnerException" ))
    {
        for (i = 0; i < catch_types->count; i++)
        {
            const WCHAR *type = find_type( catch_types->kids[i]->name );
            if (type ? derives_from( e->class_name, type ) : same( e->class_name, catch_types->kids[i]->name )) return TRUE;
        }
        /* a wrapped exception is caught as itself */
        if (!derives_from( e->class_name, L"System.Management.Automation.RuntimeException" )) break;
    }
    return FALSE;
}

static enum flow exec_handler( struct node *block, struct value *record, struct sink *out )
{
    struct value *saved = get_variable( L"_" );
    enum flow flow;
    set_variable( L"_", record );
    set_variable( L"PSItem", record );
    flow = exec_list( block, out );
    set_variable( L"_", saved );
    set_variable( L"PSItem", saved );
    return flow;
}

static enum flow exec_try( struct node *n, struct sink *out )
{
    enum flow flow;
    unsigned int i;

    ctx.try_depth++;
    flow = exec_list( n->kids[0], out );
    ctx.try_depth--;
    if (flow == FLOW_ERROR)
    {
        struct value *record = unwinding.error;
        for (i = 1; i + 2 < n->count; i += 2)
        {
            if (!catches( n->kids[i], record )) continue;
            last_failed = FALSE;
            flow = exec_handler( n->kids[i + 1], record, out );
            break;
        }
    }
    if (n->kids[n->count - 1])
    {
        enum flow finally_flow;
        struct unwinding saved = unwinding;
        finally_flow = exec_list( n->kids[n->count - 1], out );
        if (finally_flow != FLOW_NONE) return finally_flow;
        unwinding = saved;
    }
    return flow;
}

static enum flow exec_statement( struct node *n, struct sink *out )
{
    enum flow flow = FLOW_NONE;
    unsigned int i;
    struct value *v;

    collect_garbage();
    process_events();
    switch (n->type)
    {
    case N_STATEMENTS: return exec_list( n, out );
    case N_PIPELINE:
        ctx.node = n;
        if (n->count == 1 && n->kids[0]->type != N_COMMAND)
        {
            v = eval( n->kids[0] );
            last_failed = FALSE;
            if (n->kids[0]->type != N_INCREMENT) emit_all( out, v );
        }
        else run_pipeline( n, out );
        return FLOW_NONE;
    case N_ASSIGN:
        ctx.node = n;
        eval_assign( n );
        n = n->kids[1];
        if (n->type == N_PIPELINE && n->kids[0]->type != N_COMMAND) last_failed = FALSE;
        return FLOW_NONE;
    case N_IF:
        for (i = 0; i + 1 < n->count; i += 2) if (condition( n->kids[i] )) return exec_list( n->kids[i + 1], out );
        if (n->count & 1) return exec_list( n->kids[n->count - 1], out );
        return FLOW_NONE;
    case N_WHILE:
        while (condition( n->kids[0] )) if (!loop_body( n, n->kids[1], out, &flow )) break;
        return flow;
    case N_DO:
        do if (!loop_body( n, n->kids[0], out, &flow )) break;
        while (condition( n->kids[1] ) != n->flag);
        return flow;
    case N_FOR:
        if (n->kids[0]) exec_statement( n->kids[0], &null_sink );
        while (!n->kids[1] || condition( n->kids[1] ))
        {
            if (!loop_body( n, n->kids[3], out, &flow )) break;
            if (n->kids[2]) exec_statement( n->kids[2], &null_sink );
        }
        return flow;
    case N_FOREACH:
    {
        unsigned int count;
        ctx.node = n->kids[1];
        v = enumerable( eval_statement( n->kids[1] ) );
        count = list_count( v );
        for (i = 0; i < count && i < list_count( v ); i++)
        {
            set_variable( n->kids[0]->name, native_copy( list_item( v, i ) ) );  /* assigned, so a struct is a copy */
            if (!loop_body( n, n->kids[2], out, &flow )) break;
        }
        return flow;
    }
    case N_SWITCH:
        ctx.node = n->kids[0];
        return exec_switch( n, out );
    case N_BREAK: case N_CONTINUE:
        unwinding.label = n->count ? to_string( eval( n->kids[0] ) ) : n->name;
        return n->type == N_BREAK ? FLOW_BREAK : FLOW_CONTINUE;
    case N_RETURN:
        if (ctx.method_result)  /* a method's value; it sends nothing to the pipeline */
        {
            *ctx.method_result = n->count ? eval_statement( n->kids[0] ) : &empty_value;
            return FLOW_RETURN;
        }
        if (n->count) exec_statement( n->kids[0], out );
        return FLOW_RETURN;
    case N_EXIT:
        exit_code = 0;
        if (n->count)
        {
            struct value *code = as_number( eval_statement( n->kids[0] ) );
            exit_code = code ? (int)to_int( code ) : 0;
        }
        return FLOW_EXIT;
    case N_THROW:
    {
        const WCHAR *action = to_string( get_variable( L"ErrorActionPreference" ) );
        v = n->count ? eval_statement( n->kids[0] ) : get_variable( L"_" );
        ctx.node = n;
        if (v->type == V_NULL) v = new_string( L"ScriptHalted" );
        if (v->type != V_OBJECT || !same( v->class_name, L"System.Management.Automation.ErrorRecord" ))
        {
            BOOL exception = v->type == V_OBJECT && derives_from( v->class_name, L"System.Exception" );
            WCHAR *message = exception ? to_string( object_get( v, L"Message" ) ) : to_string( v );
            struct call *call = ctx.call;
            ctx.call = NULL;
            v = new_error( exception ? v : new_exception( runtime_exception, message, NULL ), L"OperationStopped", message,
                           exception ? null : v );
            object_set( v, L"Thrown", new_bool( TRUE ) );
            ctx.call = call;
        }
        raise_error( v, !one_of( action, L"SilentlyContinue|Ignore" ) );
    }
    case N_TRY: return exec_try( n, out );
    case N_TRAP: return FLOW_NONE;
    case N_FUNCTION: set_function( n->name, new_block( n->kids[0] ) ); return FLOW_NONE;
    default:
        emit_all( out, eval( n ) );
        return FLOW_NONE;
    }
}

struct list_state
{
    struct node *list;
    struct sink *out;
    unsigned int pos;
    enum flow flow;
};

static void exec_list_statements( void *arg )
{
    struct list_state *state = arg;
    while (state->flow == FLOW_NONE && state->pos < state->list->count)
        state->flow = exec_statement( state->list->kids[state->pos++], state->out );
}

/* runs statements; after an error that ends only its statement the next one follows */
enum flow exec_list( struct node *list, struct sink *out )
{
    struct list_state state = { list, out };
    unsigned int i;

    if (!list) return FLOW_NONE;
    for (;;)
    {
        enum flow flow = protect( exec_list_statements, &state );
        if (flow == FLOW_NONE) return state.flow;
        if (flow != FLOW_ERROR) return flow;
        last_failed = TRUE;
        if (ctx.try_depth) return flow;
        for (i = 0; i < list->count; i++)
        {
            struct value *record = unwinding.error;
            if (list->kids[i]->type != N_TRAP || !catches( list->kids[i]->kids[0], record )) continue;
            flow = exec_handler( list->kids[i]->kids[1], record, out );
            if (flow == FLOW_NONE) show_error( record );
            else if (flow != FLOW_CONTINUE)
            {
                unwinding.error = record;
                unwinding.terminating = TRUE;
                return flow == FLOW_BREAK ? FLOW_ERROR : flow;
            }
            break;
        }
        if (i < list->count) continue;
        if (unwinding.terminating) return flow;
        show_error( unwinding.error );
        last_failed = TRUE;
    }
}
