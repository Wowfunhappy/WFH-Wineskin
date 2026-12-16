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

/* .NET methods */

static const WCHAR web_client_class[] = L"System.Net.WebClient";

static BOOL ignores_case( struct value *v )
{
    if (v->type == V_BOOL) return to_bool( v );
    if (v->type == V_INT) return v->i & 1;
    return wcsstr( to_string( v ), L"IgnoreCase" ) != NULL;
}

/* the position of b in a from start on, or -1 */
int find_text( const WCHAR *a, const WCHAR *b, int start, BOOL icase )
{
    int la = wcslen( a ), lb = wcslen( b ), i;
    for (i = start; i + lb <= la; i++) if (CompareStringOrdinal( a + i, lb, b, lb, icase ) == CSTR_EQUAL) return i;
    return -1;
}

static struct value *split_string( struct value *obj, struct value **args, unsigned int argc )
{
    struct value *r = new_array(), *by = argc ? args[0] : null;
    const WCHAR *s = obj->s, *start = s;
    BOOL remove_empty = FALSE, strings = FALSE;
    unsigned int i, max = 0;

    if (argc > 1 && args[argc - 1]->type != V_INT && args[argc - 1]->type != V_STRING && args[argc - 1]->type != V_CHAR)
        argc--;
    else if (argc > 1)
    {
        struct value *last = args[argc - 1];
        LONGLONG n;
        if (last->type == V_INT && last->enumeration) { remove_empty = last->i & 1; argc--; }
        else if (last->type == V_STRING && enum_parse( find_enumeration( L"System.StringSplitOptions" ), last->s, &n ) &&
                 last->len > 1)
        {
            remove_empty = n & 1;
            argc--;
        }
        if (argc > 1 && args[argc - 1]->type == V_INT) max = to_int( args[--argc] );
    }
    /* string[] separators are whole strings; a string or char[] holds separator characters */
    strings = by->type == V_ARRAY && by->count && (by->class_name ? same( by->class_name, L"System.String" ) :
                                                   item( by, 0 )->type == V_STRING);
    if (by->type == V_ARRAY && strings && !by->class_name)
    {
        strings = FALSE;
        for (i = 0; i < by->count; i++) if (wcslen( to_string( item( by, i ) ) ) > 1) strings = TRUE;
    }
    while (*s)
    {
        size_t hit = 0;
        if (max && r->count == max - 1) break;
        if (strings)
        {
            for (i = 0; i < by->count && !hit; i++)
            {
                WCHAR *one = to_string( item( by, i ) );
                if (*one && !wcsncmp( s, one, wcslen( one ) )) hit = wcslen( one );
            }
        }
        else if (by->type == V_NULL || (by->type != V_ARRAY && !*to_string( by ))) hit = iswspace( *s ) != 0;
        else
        {
            for (i = 0; i < argc && !hit; i++)
            {
                unsigned int j;
                for (j = 0; j < list_count( args[i] ) && !hit; j++)
                    if (wcschr( to_string( list_item( args[i], j ) ), *s )) hit = 1;
            }
        }
        if (!hit) { s++; continue; }
        if (s > start || !remove_empty) array_add( r, new_string_len( start, s - start ) );
        s += hit;
        start = s;
    }
    if (*start || !remove_empty) array_add( r, new_string( start ) );
    r->class_name = L"System.String";
    return r;
}

WCHAR *replace_text( const WCHAR *s, const WCHAR *a, const WCHAR *b )
{
    struct text t = { NULL };
    size_t la = wcslen( a );
    const WCHAR *hit;
    while ((hit = wcsstr( s, a )))
    {
        text_add_len( &t, s, hit - s );
        text_add( &t, b );
        s = hit + la;
    }
    text_add( &t, s );
    return t.s;
}

static struct value *string_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    WCHAR *s = obj->s, *a = argc ? to_string( args[0] ) : NULL, *r, *q;
    LONGLONG start, len;

    if (one_of( name, L"ToLower|ToLowerInvariant|ToUpper|ToUpperInvariant" ))
    {
        r = xstrdup( s );
        for (q = r; *q; q++) *q = starts_with( name, L"ToL" ) ? lower( *q ) : upper( *q );
        return string_value( r );
    }
    if (one_of( name, L"StartsWith|EndsWith" ) && a)
    {
        int la = wcslen( a ), at = upper( *name ) == 'S' ? 0 : (int)obj->len - la;
        if (la > obj->len) return new_bool( FALSE );
        return new_bool( CompareStringOrdinal( s + at, la, a, la, argc > 1 && ignores_case( args[1] ) ) == CSTR_EQUAL );
    }
    if (same( name, L"Contains" ) && a) return new_bool( find_text( s, a, 0, argc > 1 && ignores_case( args[1] ) ) >= 0 );
    if (same( name, L"Equals" ) && a) return new_bool( !compare_text( s, a, argc > 1 && ignores_case( args[1] ) ) );
    if (same( name, L"CompareTo" ) && a) return new_int( collate_text( s, a, FALSE ) );
    if (same( name, L"IndexOf" ) && a)
    {
        BOOL icase = argc > 1 && !(args[argc - 1]->type == V_INT && !args[argc - 1]->enumeration) &&
            ignores_case( args[argc - 1] );
        start = argc > 1 && args[1]->type == V_INT && !args[1]->enumeration ? args[1]->i : 0;
        if (start < 0 || start > obj->len)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"Index was out of range. Must be non-negative and less than the size of the "
                          L"collection.\r\nParameter name: startIndex" );
        return new_int( find_text( s, a, start, icase ) );
    }
    if (same( name, L"LastIndexOf" ) && a)
    {
        BOOL icase = argc > 1 && args[1]->type != V_INT && ignores_case( args[1] );
        int at = -1, next;
        for (next = -1; (next = find_text( s, a, next + 1, icase )) >= 0; ) at = next;
        return new_int( at );
    }
    if (same( name, L"IndexOfAny" ) && argc)
    {
        for (q = s; *q; q++) if (contains_value( args[0], new_char( *q ), TRUE, FALSE )) return new_int( q - s );
        return new_int( -1 );
    }
    if (one_of( name, L"Trim|TrimStart|TrimEnd" ))
    {
        struct text chars = { NULL };
        WCHAR *end = s + obj->len;
        unsigned int i, j;
        for (i = 0; i < argc; i++)
            for (j = 0; j < list_count( args[i] ); j++) text_add( &chars, to_string( list_item( args[i], j ) ) );
        if (!same( name, L"TrimEnd" )) while (s < end && (chars.len ? wcschr( chars.s, *s ) != NULL : iswspace( *s ))) s++;
        if (!same( name, L"TrimStart" ))
            while (end > s && (chars.len ? wcschr( chars.s, end[-1] ) != NULL : iswspace( end[-1] ))) end--;
        return new_string_len( s, end - s );
    }
    if (one_of( name, L"PadLeft|PadRight" ) && argc)
    {
        struct text t = { NULL };
        WCHAR c = argc > 1 ? *to_string( args[1] ) : ' ';
        len = to_int( args[0] ) - obj->len;
        if (upper( name[3] ) == 'R') text_add( &t, s );
        while (len-- > 0) text_char( &t, c );
        if (upper( name[3] ) == 'L') text_add( &t, s );
        return new_string( text_get( &t ) );
    }
    if (same( name, L"Replace" ) && argc > 1)
    {
        if (!*a)
            throw_method( L"System.ArgumentException", L"String cannot be of zero length.\r\nParameter name: oldValue" );
        return string_value( replace_text( s, a, to_string( args[1] ) ) );
    }
    if (one_of( name, L"Substring|Remove" ) && argc)
    {
        start = to_int( args[0] );
        if (start < 0 || start > obj->len)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"startIndex cannot be larger than length of string.\r\nParameter name: startIndex" );
        len = argc > 1 ? to_int( args[1] ) : obj->len - start;
        if (len < 0 || start + len > obj->len)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"Index and length must refer to a location within the string.\r\nParameter name: length" );
        if (upper( *name ) == 'S') return new_string_len( s + start, len );
        return new_string( format( L"%.*s%s", (int)start, s, s + start + len ) );
    }
    if (same( name, L"Insert" ) && argc > 1)
    {
        start = to_int( args[0] );
        if (start < 0 || start > obj->len)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"Specified argument was out of the range of valid values.\r\nParameter name: startIndex" );
        return new_string( format( L"%.*s%s%s", (int)start, s, to_string( args[1] ), s + start ) );
    }
    if (same( name, L"Split" )) return split_string( obj, args, argc );
    if (same( name, L"ToCharArray" )) return convert_to( obj, L"System.Char[]" );
    if (same( name, L"Normalize" ) || same( name, L"Clone" )) return obj;
    if (same( name, L"IsNormalized" )) return new_bool( TRUE );
    return NULL;
}

static void DECLSPEC_NORETURN throw_fixed_size(void)
{
    throw_method( L"System.NotSupportedException", L"Collection was of a fixed size." );
}

void remove_at( struct value *list, LONGLONG at )
{
    if (at < 0 || at >= list->count)
        throw_method( L"System.ArgumentOutOfRangeException",
                      L"Index was out of range. Must be non-negative and less than the size of the "
                      L"collection.\r\nParameter name: index" );
    memmove( list->items + at, list->items + at + 1, (list->count - at - 1) * sizeof(*list->items) );
    list->count--;
}

/* the collections that are an IList, whose Item( index ) is a parameterized property: arrays, and lists other than
 * queues, stacks and hash sets */
static BOOL is_ilist( struct value *v )
{
    const WCHAR *type = v->list ? v->class_name : NULL;
    return v->type == V_ARRAY && (!type || !(one_of( type, L"System.Collections.Queue|System.Collections.Stack" ) ||
                                             starts_with( type, L"System.Collections.Generic.HashSet" )));
}

static void DECLSPEC_NORETURN throw_bad_index( struct value *list, BOOL set )
{
    if (list->list)
        throw_property( set, L"Item", L"System.ArgumentOutOfRangeException", L"Index was out of range. Must be "
                        L"non-negative and less than the size of the collection.\r\nParameter name: index" );
    throw_property( set, L"Item", L"System.IndexOutOfRangeException", L"Index was outside the bounds of the array." );
}

/* what Array.SetValue() stores of a value in an array whose elements are of the type: a value of the type, or a
 * number of a primitive type that widens to it; NULL if the value can't be stored there */
static struct value *array_element( const WCHAR *type, struct value *v )
{
    static const struct { const WCHAR *from, *to; } widening[] =
    {
        { L"Char", L"UInt16|UInt32|Int32|UInt64|Int64|Single|Double" },
        { L"SByte", L"Int16|Int32|Int64|Single|Double" },
        { L"Byte", L"Char|UInt16|Int16|UInt32|Int32|UInt64|Int64|Single|Double" },
        { L"Int16", L"Int32|Int64|Single|Double" },
        { L"UInt16", L"Char|UInt32|Int32|UInt64|Int64|Single|Double" },
        { L"Int32", L"Int64|Single|Double" },
        { L"UInt32", L"UInt64|Int64|Single|Double" },
        { L"Int64", L"Single|Double" },
        { L"UInt64", L"Single|Double" },
        { L"Single", L"Double" },
    };
    const WCHAR *from = type_name( v );
    unsigned int i;

    if (v->type == V_NULL) return convert_to( v, type );
    if (is_type( v, type )) return v;
    if ((v->type != V_INT && v->type != V_CHAR && v->type != V_DOUBLE) || v->enumeration ||
        !starts_with( from, L"System." ) || !starts_with( type, L"System." ))
        return NULL;
    for (i = 0; i < ARRAY_SIZE(widening); i++)
        if (same( from + 7, widening[i].from ) && one_of( type + 7, widening[i].to )) return convert_to( v, type );
    return NULL;
}

/* IList's Item( index ): the element at the index, counted from the start only */
static struct value *ilist_get( struct value *obj, struct value *index )
{
    LONGLONG at = convert_int( index, I_INT32 )->i;

    if (at < 0 || at >= obj->count) throw_bad_index( obj, FALSE );
    return obj->class_name && !obj->list ? native_copy( item( obj, at ) ) : item( obj, at );
}

static void ilist_set( struct value *obj, struct value *index, struct value *value )
{
    LONGLONG at = convert_int( index, I_INT32 )->i;
    struct value *v = value;

    if (obj->list && obj->class_name && starts_with( obj->class_name, L"System.Collections.ObjectModel.ReadOnly" ))
        throw_property( TRUE, L"Item", L"System.NotSupportedException", L"Collection is read-only." );
    if (at < 0 || at >= obj->count) throw_bad_index( obj, TRUE );
    if (!obj->list && (obj->bytes || obj->class_name) &&
        !(v = array_element( obj->bytes ? L"System.Byte" : obj->class_name, value )))
        throw_property( TRUE, L"Item", L"System.InvalidCastException", L"Object cannot be stored in an array of this "
                        L"type." );
    if (obj->bytes) obj->bytes[at] = v->i;
    else obj->items[at] = obj->class_name && !obj->list ? native_copy( v ) : v;
}

static struct value *array_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    unsigned int i;
    LONGLONG at;

    if (is_ilist( obj ) && argc == 1 && (same( name, L"Item" ) || (obj->list && same( name, L"get_Item" ))))
        return ilist_get( obj, args[0] );
    if (obj->list && is_ilist( obj ) && argc == 2 && same( name, L"set_Item" ))
    {
        ilist_set( obj, args[0], args[1] );
        return &empty_value;
    }

    if (one_of( name, L"Contains" ) && argc)
    {
        for (i = 0; i < obj->count; i++)
            if (same_key( item( obj, i ), args[0] ) && equal_values( item( obj, i ), args[0], TRUE ))
                return new_bool( TRUE );
        return new_bool( FALSE );
    }
    if (one_of( name, L"IndexOf" ) && argc)
    {
        for (i = 0; i < obj->count; i++) if (equal_values( item( obj, i ), args[0], TRUE )) return new_int( i );
        return new_int( -1 );
    }
    if (one_of( name, L"GetLength|GetUpperBound|GetLowerBound" ))
        return new_int( wcsstr( name, L"Len" ) ? obj->count : wcsstr( name, L"Upper" ) ? (int)obj->count - 1 : 0 );
    if (one_of( name, L"GetValue" ) && argc) return get_index( obj, args[0] );
    if (one_of( name, L"ToArray|Clone" ))
    {
        struct value *r = new_array();
        output_add( r, obj );
        if (!obj->list) r->class_name = obj->class_name;
        return r;
    }
    if (one_of( name, L"ForEach" ) && argc)
    {
        struct value *r = new_array();
        for (i = 0; i < obj->count; i++)
            output_add( r, args[0]->type == V_BLOCK ? item_block_value( args[0], item( obj, i ) ) :
                        member_of( item( obj, i ), to_string( args[0] ) ) );
        return r;
    }
    if (one_of( name, L"Where" ) && argc)
    {
        struct value *r = new_array();
        BOOL first = argc > 1 && same( to_string( args[1] ), L"First" );
        for (i = 0; i < obj->count && !(first && r->count); i++)
            if (to_bool( item_block_value( args[0], item( obj, i ) ) )) array_add( r, item( obj, i ) );
        return r;
    }
    if (!obj->list && one_of( name, L"Add|AddRange|Clear|Insert|Remove|RemoveAt|RemoveRange|Enqueue|Push|Dequeue|Pop|"
                                    L"Peek|Sort|Reverse" ))
    {
        if (same( name, L"Clear" ))
        {
            for (i = 0; i < obj->count; i++) if (obj->bytes) obj->bytes[i] = 0;
            else obj->items[i] = null;
            return &empty_value;
        }
        if (one_of( name, L"Add|Insert|Remove|RemoveAt" )) throw_fixed_size();
        return NULL;
    }
    if (one_of( name, L"Add|Enqueue|Push" ) && argc)
    {
        if (same( name, L"Add" ) && derives_from( type_name( obj ), L"System.Collections.Generic.HashSet`1" ))
        {
            if (contains_value( obj, args[0], TRUE, FALSE )) return new_bool( FALSE );
            array_add( obj, args[0] );
            return new_bool( TRUE );
        }
        array_add( obj, args[0] );
        return same( name, L"Add" ) &&
            one_of( type_name( obj ), L"System.Collections.ArrayList|System.Collections.Specialized.StringCollection" ) ?
            new_int( obj->count - 1 ) : &empty_value;
    }
    if (one_of( name, L"AddRange" ) && argc) { output_add( obj, args[0] ); return &empty_value; }
    if (one_of( name, L"Clear" )) { obj->count = 0; return &empty_value; }
    if (one_of( name, L"Insert" ) && argc > 1)
    {
        at = to_int( args[0] );
        if (at < 0 || at > obj->count)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"Insertion index was out of range. Must be non-negative and less than or equal to "
                          L"size.\r\nParameter name: index" );
        array_add( obj, null );
        memmove( obj->items + at + 1, obj->items + at, (obj->count - at - 1) * sizeof(*obj->items) );
        obj->items[at] = args[1];
        return &empty_value;
    }
    if (one_of( name, L"RemoveAt" ) && argc) { remove_at( obj, to_int( args[0] ) ); return &empty_value; }
    if (one_of( name, L"RemoveRange" ) && argc > 1)
    {
        for (at = to_int( args[1] ); at > 0; at--) remove_at( obj, to_int( args[0] ) );
        return &empty_value;
    }
    if (one_of( name, L"Remove" ) && argc)
    {
        for (i = 0; i < obj->count; i++)
        {
            if (!equal_values( item( obj, i ), args[0], TRUE )) continue;
            remove_at( obj, i );
            return same( type_name( obj ), L"System.Collections.ArrayList" ) ? &empty_value : new_bool( TRUE );
        }
        return same( type_name( obj ), L"System.Collections.ArrayList" ) ? &empty_value : new_bool( FALSE );
    }
    if (one_of( name, L"Dequeue|Pop|Peek" ))
    {
        struct value *r;
        if (!obj->count)
            throw_method( L"System.InvalidOperationException", L"%s empty.",
                          same( type_name( obj ), L"System.Collections.Stack" ) ? L"Stack" : L"Queue" );
        at = same( type_name( obj ), L"System.Collections.Stack" ) ? obj->count - 1 : 0;
        r = item( obj, at );
        if (!same( name, L"Peek" )) remove_at( obj, at );
        return r;
    }
    if (one_of( name, L"Reverse" ))
    {
        for (i = 0; i < obj->count / 2; i++)
        {
            struct value *v = obj->items[i];
            obj->items[i] = obj->items[obj->count - 1 - i];
            obj->items[obj->count - 1 - i] = v;
        }
        return &empty_value;
    }
    if (one_of( name, L"Sort" ))
    {
        for (i = 1; i < obj->count; i++)
        {
            struct value *v = obj->items[i];
            unsigned int j = i;
            int order;
            while (j && compare_scalars( obj->items[j - 1], v, FALSE, FALSE, &order ) && order > 0)
            {
                obj->items[j] = obj->items[j - 1];
                j--;
            }
            obj->items[j] = v;
        }
        return &empty_value;
    }
    return NULL;
}

static struct value *hash_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    unsigned int i;

    if (one_of( name, L"ContainsKey|Contains" ) && argc) return new_bool( hash_find( obj, args[0] ) != NULL );
    if (one_of( name, L"ContainsValue" ) && argc)
    {
        for (i = 0; i < obj->hash_count; i++)
            if (equal_values( obj->entries[i].value, args[0], TRUE )) return new_bool( TRUE );
        return new_bool( FALSE );
    }
    if (one_of( name, L"Add" ) && argc > 1)
    {
        if (hash_find( obj, args[0] ))
            throw_method( L"System.ArgumentException", L"Item has already been added. Key in dictionary: '%s'  Key "
                                                       L"being added: '%s'",
                          to_string( args[0] ), to_string( args[0] ) );
        hash_set( obj, args[0], args[1] );
        return &empty_value;
    }
    if (one_of( name, L"Remove" ) && argc)
    {
        BOOL found = hash_find( obj, args[0] ) != NULL;
        hash_remove( obj, args[0] );
        return obj->class_name ? new_bool( found ) : &empty_value;
    }
    if (one_of( name, L"Clear" )) { obj->hash_count = 0; rebuild_buckets( obj ); return &empty_value; }
    if (one_of( name, L"Clone" ))
    {
        struct value *r = new_hash( obj->ordered );
        for (i = 0; i < obj->hash_count; i++) hash_set( r, obj->entries[i].key, obj->entries[i].value );
        return r;
    }
    if (one_of( name, L"GetEnumerator" ))
    {
        struct value *r = new_array();
        for (i = 0; i < obj->hash_count; i++) array_add( r, hash_entry( obj, i ) );
        return r;
    }
    if (one_of( name, L"Get_Item|Item" ) && argc) return get_index( obj, args[0] );
    if (one_of( name, L"Set_Item" ) && argc > 1) { hash_set( obj, args[0], args[1] ); return &empty_value; }
    return NULL;
}

static LONGLONG add_months( LONGLONG ticks, LONGLONG months )
{
    struct date d;
    LONGLONG month;
    get_date( ticks, &d );
    month = (LONGLONG)d.year * 12 + d.month - 1 + months;
    d.year = month / 12;
    d.month = month % 12 + 1;
    d.day = min( d.day, days_in_month( d.year, d.month ) );
    return make_ticks( d.year, d.month, d.day, 0, 0, 0 ) + ticks % TICKS_PER_DAY;
}

static struct value *date_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    static const struct { const WCHAR *name; LONGLONG unit; } units[] =
    {
        { L"AddDays", TICKS_PER_DAY }, { L"AddHours", TICKS_PER_SECOND * 3600 }, { L"AddMinutes", TICKS_PER_SECOND * 60 },
        { L"AddSeconds", TICKS_PER_SECOND }, { L"AddMilliseconds", TICKS_PER_SECOND / 1000 }, { L"AddTicks", 1 },
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(units); i++)
        if (same( name, units[i].name ) && argc)
            return new_date( obj->i + llround( to_double( args[0] ) * units[i].unit ), obj->kind );
    if (same( name, L"AddMonths" ) && argc) return new_date( add_months( obj->i, to_int( args[0] ) ), obj->kind );
    if (same( name, L"AddYears" ) && argc) return new_date( add_months( obj->i, to_int( args[0] ) * 12 ), obj->kind );
    if (same( name, L"Add" ) && argc) return new_date( obj->i + convert_to( args[0], L"System.TimeSpan" )->i, obj->kind );
    if (same( name, L"Subtract" ) && argc) return arithmetic( OP_SUB, obj, args[0] );
    if (same( name, L"ToUniversalTime" )) return obj->kind == D_UTC ? obj : new_date( local_to_utc( obj->i ), D_UTC );
    if (same( name, L"ToLocalTime" )) return obj->kind == D_LOCAL ? obj : new_date( utc_to_local( obj->i ), D_LOCAL );
    if (same( name, L"ToShortDateString" )) return string_value( format_date( obj, L"d" ) );
    if (same( name, L"ToLongDateString" )) return string_value( format_date( obj, L"D" ) );
    if (same( name, L"ToShortTimeString" )) return string_value( format_date( obj, L"t" ) );
    if (same( name, L"ToLongTimeString" )) return string_value( format_date( obj, L"T" ) );
    if (one_of( name, L"ToFileTime|ToFileTimeUtc" ))
        return new_number( (obj->kind == D_UTC ? obj->i : local_to_utc( obj->i )) - FILETIME_EPOCH, I_INT64 );
    if (one_of( name, L"CompareTo|Equals" ) && argc) return new_int( obj->i < args[0]->i ? -1 : obj->i > args[0]->i );
    return NULL;
}

/* regular expressions */

struct value *new_match( const struct regex *re, const WCHAR *text, const int *regs )
{
    struct value *v = new_object( L"System.Text.RegularExpressions.Match" ), *groups = new_array();
    int i;

    for (i = 0; i < re->groups; i++)
    {
        BOOL ok = regs && regs[i * 2] >= 0;
        struct value *g = i ? new_object( L"System.Text.RegularExpressions.Group" ) : v;
        struct value *captures = new_array();
        if (!i) object_set( g, L"Groups", groups );
        object_set( g, L"Success", new_bool( ok ) );
        object_set( g, L"Name", new_string( re->names[i] ? re->names[i] : format( L"%d", i ) ) );
        if (ok) array_add( captures, g );
        object_set( g, L"Captures", captures );
        object_set( g, L"Index", new_int( ok ? regs[i * 2] : 0 ) );
        object_set( g, L"Length", new_int( ok ? regs[i * 2 + 1] - regs[i * 2] : 0 ) );
        object_set( g, L"Value", ok ? new_string_len( text + regs[i * 2], regs[i * 2 + 1] - regs[i * 2] ) :
                    new_string( L"" ) );
        g->obj->text = object_get( g, L"Value" )->s;
        array_add( groups, g );
    }
    groups->class_name = L"System.Text.RegularExpressions.Group";
    v->obj->data = (void *)re;
    v->obj->num = regs ? regs[1] + (regs[0] == regs[1]) : 0;
    return v;
}

struct value *regex_matches( const struct regex *re, const WCHAR *text )
{
    struct value *r = new_array();
    int len = wcslen( text ), pos = 0, *regs;
    while (pos <= len && (regs = regex_exec( re, text, len, pos )))
    {
        array_add( r, new_match( re, text, regs ) );
        pos = regs[1] + (regs[0] == regs[1]);
    }
    r->class_name = L"System.Text.RegularExpressions.Match";
    return r;
}

static struct value *regex_method( const struct regex *re, const WCHAR *name, struct value **args, unsigned int argc )
{
    WCHAR *text = argc ? to_string( args[0] ) : xstrdup( L"" );
    int *regs;

    if (same( name, L"IsMatch" )) return new_bool( regex_exec( re, text, wcslen( text ), 0 ) != NULL );
    if (same( name, L"Match" ))
    {
        struct value *m;
        regs = regex_exec( re, text, wcslen( text ), argc > 1 ? to_int( args[1] ) : 0 );
        m = new_match( re, text, regs );
        object_set( m, L"Input", new_string( text ) );
        return m;
    }
    if (same( name, L"Matches" )) return regex_matches( re, text );
    if (same( name, L"Split" )) return regex_split( (struct regex *)re, text, argc > 1 ? to_int( args[1] ) : 0 );
    if (same( name, L"Replace" ) && argc > 1)
        return string_value( regex_replace( re, text, args[1], argc > 2 ? to_int( args[2] ) : -1 ) );
    if (same( name, L"GetGroupNames" ))
    {
        struct value *r = new_array();
        int i;
        for (i = 0; i < re->groups; i++) array_add( r, new_string( re->names[i] ? re->names[i] : format( L"%d", i ) ) );
        return r;
    }
    return NULL;
}

/* COM objects */

static void value_to_variant( struct value *v, VARIANT *var )
{
    VariantInit( var );
    switch (v->type)
    {
    case V_NULL: V_VT( var ) = VT_EMPTY; break;
    case V_BOOL: V_VT( var ) = VT_BOOL; V_BOOL( var ) = v->i ? VARIANT_TRUE : VARIANT_FALSE; break;
    case V_INT:
        if (v->kind == I_INT64) { V_VT( var ) = VT_I8; V_I8( var ) = v->i; }
        else { V_VT( var ) = VT_I4; V_I4( var ) = v->i; }
        break;
    case V_DOUBLE: V_VT( var ) = VT_R8; V_R8( var ) = v->d; break;
    case V_COM: V_VT( var ) = VT_DISPATCH; V_DISPATCH( var ) = v->com; IDispatch_AddRef( v->com ); break;
    case V_DATE:
        V_VT( var ) = VT_DATE;
        V_DATE( var ) = (double)(v->i - make_ticks( 1899, 12, 30, 0, 0, 0 )) / TICKS_PER_DAY;
        break;
    case V_ARRAY:
    {
        SAFEARRAY *array = SafeArrayCreateVector( VT_VARIANT, 0, v->count );
        LONG i;
        for (i = 0; i < v->count; i++)
        {
            VARIANT one;
            value_to_variant( item( v, i ), &one );
            SafeArrayPutElement( array, &i, &one );
            VariantClear( &one );
        }
        V_VT( var ) = VT_ARRAY | VT_VARIANT;
        V_ARRAY( var ) = array;
        break;
    }
    default:
        if (is_pointer( v ))  /* a number of the pointer's size */
        {
#ifdef _WIN64
            V_VT( var ) = VT_I8;
            V_I8( var ) = v->obj->num;
#else
            V_VT( var ) = VT_I4;
            V_I4( var ) = v->obj->num;
#endif
            break;
        }
        V_VT( var ) = VT_BSTR;
        V_BSTR( var ) = SysAllocString( to_string( v ) );
        break;
    }
}

static struct value *new_com( IDispatch *dispatch )
{
    struct value *v = new_value( V_COM );
    v->com = dispatch;
    return v;
}

struct value *variant_to_value( VARIANT *var )
{
    struct value *v;
    VARIANT copy;

    if (V_VT( var ) & VT_BYREF)
    {
        VariantInit( &copy );
        VariantCopyInd( &copy, var );
        return variant_to_value( &copy );
    }
    if (V_VT( var ) & VT_ARRAY)
    {
        VARTYPE vt = V_VT( var ) & VT_TYPEMASK;
        LONG i, lo, hi;
        v = new_array();
        if (!V_ARRAY( var ) || SafeArrayGetDim( V_ARRAY( var ) ) != 1) return v;
        SafeArrayGetLBound( V_ARRAY( var ), 1, &lo );
        SafeArrayGetUBound( V_ARRAY( var ), 1, &hi );
        for (i = lo; i <= hi; i++)
        {
            VARIANT one;
            memset( &one, 0, sizeof(one) );
            if (vt == VT_VARIANT) SafeArrayGetElement( V_ARRAY( var ), &i, &one );
            else { V_VT( &one ) = vt; SafeArrayGetElement( V_ARRAY( var ), &i, &V_I8( &one ) ); }
            array_add( v, variant_to_value( &one ) );
        }
        return v;
    }
    switch (V_VT( var ))
    {
    case VT_BOOL: return new_bool( V_BOOL( var ) != 0 );
    case VT_I1: return new_number( V_I1( var ), I_SBYTE );
    case VT_UI1: return new_number( V_UI1( var ), I_BYTE );
    case VT_I2: return new_number( V_I2( var ), I_INT16 );
    case VT_UI2: return new_number( V_UI2( var ), I_UINT16 );
    case VT_I4: case VT_INT: case VT_ERROR: return new_number( V_I4( var ), I_INT32 );
    case VT_UI4: case VT_UINT: return new_number( V_UI4( var ), I_UINT32 );
    case VT_I8: return new_number( V_I8( var ), I_INT64 );
    case VT_UI8: return new_number( V_UI8( var ), I_UINT64 );
    case VT_R4: return new_double( V_R4( var ) );
    case VT_R8: return new_double( V_R8( var ) );
    case VT_DATE: return new_date( make_ticks( 1899, 12, 30, 0, 0,
                                               0 ) + llround( V_DATE( var ) * 86400 ) * TICKS_PER_SECOND, D_UNSPECIFIED );
    case VT_BSTR: return new_string( V_BSTR( var ) ? V_BSTR( var ) : L"" );
    case VT_DISPATCH: return V_DISPATCH( var ) ? new_com( V_DISPATCH( var ) ) : null;
    case VT_UNKNOWN:
    {
        IDispatch *dispatch;
        if (V_UNKNOWN( var ) && SUCCEEDED(IUnknown_QueryInterface( V_UNKNOWN( var ), &IID_IDispatch, (void **)&dispatch )))
            return new_com( dispatch );
        return null;
    }
    }
    return null;
}

/* calls a member; NULL if the object has none of that name */
static struct value *com_invoke( struct value *obj, const WCHAR *name, WORD flags, struct value **args, unsigned int argc )
{
    VARIANT result, *vars = xalloc( (argc + 1) * sizeof(*vars) );
    DISPPARAMS params = { vars, NULL, argc, 0 };
    DISPID id, put = DISPID_PROPERTYPUT;
    EXCEPINFO info = { 0 };
    OLECHAR *names = (OLECHAR *)name;
    unsigned int i;
    HRESULT hr;

    if (FAILED(IDispatch_GetIDsOfNames( obj->com, &IID_NULL, &names, 1, LOCALE_USER_DEFAULT, &id )))
    {
        if (!same( name, L"Item" )) return NULL;
        id = DISPID_VALUE;
    }
    for (i = 0; i < argc; i++) value_to_variant( args[i], &vars[argc - 1 - i] );
    if (flags == DISPATCH_PROPERTYPUT) { params.cNamedArgs = 1; params.rgdispidNamedArgs = &put; }
    VariantInit( &result );
    hr = IDispatch_Invoke( obj->com, id, &IID_NULL, LOCALE_USER_DEFAULT, flags, &params, &result, &info, NULL );
    for (i = 0; i < argc; i++) VariantClear( &vars[i] );
    if (FAILED(hr))
    {
        WCHAR *message = hr == DISP_E_EXCEPTION && info.bstrDescription ? xstrdup( info.bstrDescription ) : NULL;
        if (hr == DISP_E_EXCEPTION && info.scode) hr = info.scode;
        if (!message) message = system_message( hr );
        throw_error( L"System.Runtime.InteropServices.COMException", L"OperationStopped",
                     L"System.Runtime.InteropServices.COMException",
                     null, L"%s", message );
    }
    if (V_VT( &result ) == VT_EMPTY && flags != DISPATCH_PROPERTYGET) return &empty_value;
    return variant_to_value( &result );
}

struct value *com_get( struct value *obj, const WCHAR *name )
{
    struct value *v = com_invoke( obj, name, DISPATCH_PROPERTYGET, NULL, 0 );
    return v;
}

void com_set( struct value *obj, const WCHAR *name, struct value *value )
{
    if (!com_invoke( obj, name, DISPATCH_PROPERTYPUT, &value, 1 ))
        throw_error( runtime_exception, L"InvalidOperation", L"PropertyAssignmentException", null,
                     L"The property '%s' cannot be found on this object. Verify that the property exists and can be set.",
                     name );
}

/* the items of a COM collection, or NULL */
struct value *com_items( struct value *obj )
{
    DISPPARAMS params = { NULL };
    IEnumVARIANT *list = NULL;
    struct value *r;
    VARIANT var;

    VariantInit( &var );
    if (FAILED(IDispatch_Invoke( obj->com, DISPID_NEWENUM, &IID_NULL, LOCALE_USER_DEFAULT,
                                 DISPATCH_PROPERTYGET | DISPATCH_METHOD, &params, &var, NULL, NULL )))
        return NULL;
    if ((V_VT( &var ) != VT_UNKNOWN && V_VT( &var ) != VT_DISPATCH) || !V_UNKNOWN( &var )) return NULL;
    IUnknown_QueryInterface( V_UNKNOWN( &var ), &IID_IEnumVARIANT, (void **)&list );
    VariantClear( &var );
    if (!list) return NULL;
    r = new_array();
    while (IEnumVARIANT_Next( list, 1, &var, NULL ) == S_OK) array_add( r, variant_to_value( &var ) );
    IEnumVARIANT_Release( list );
    return r;
}

void init_com(void)
{
    static BOOL done;
    if (!done) CoInitializeEx( NULL, COINIT_APARTMENTTHREADED );
    done = TRUE;
}

struct value *new_com_object( const WCHAR *progid )
{
    IDispatch *dispatch;
    CLSID clsid;
    HRESULT hr;

    init_com();
    hr = *progid == '{' ? CLSIDFromString( progid, &clsid ) : CLSIDFromProgID( progid, &clsid );
    if (SUCCEEDED(hr))
        hr = CoCreateInstance( &clsid, NULL, CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER, &IID_IDispatch,
                               (void **)&dispatch );
    if (FAILED(hr))
        throw_error( L"System.Runtime.InteropServices.COMException", L"ResourceUnavailable", L"NoCOMClassIdentified", null,
                     L"Retrieving the COM class factory for component with CLSID {%s} failed due to the following "
                     L"error: %08lx %s.",
                     hr == CO_E_CLASSSTRING || hr == REGDB_E_CLASSNOTREG ? L"00000000-0000-0000-0000-000000000000" :
                         progid, hr, system_message( hr ) );
    return new_com( dispatch );
}

/* downloads */

/* A request and its state in plain memory: a thread other than the shell's runs the asynchronous ones, and the
 * collector's memory belongs to the shell's thread (shell: this one runs on it, and its body is the collector's). */

enum transfer_error { TE_NONE, TE_URL, TE_RESOLVE, TE_CONNECT, TE_READ, TE_STATUS, TE_FILE, TE_CANCELLED };

struct transfer
{
    const WCHAR *url, *method, *headers, *agent;
    const WCHAR *file;                  /* where the body goes; NULL: into memory */
    const void *data;
    DWORD size;
    BOOL shell;
    CRITICAL_SECTION cs;                /* guards the handles and the counts */
    HINTERNET session, connect, request;
    HANDLE file_handle;
    BOOL cancelled;
    BOOL done;
    BOOL abandoned;                     /* the thread that runs it frees it at its end */
    LONGLONG received, length;          /* length: the Content-Length, or -1 */
    enum transfer_error error;
    DWORD code;                         /* of the error */
    DWORD status;
    WCHAR status_text[128];
    WCHAR *host, *raw_headers;
    BYTE *body;
    size_t total, capacity;
};

/* keeps a new handle where a cancellation finds it; FALSE if there is none, or the request has been cancelled */
static BOOL transfer_handle( struct transfer *t, HINTERNET *slot, HINTERNET handle )
{
    BOOL ok;

    EnterCriticalSection( &t->cs );
    *slot = handle;
    ok = handle && !t->cancelled;
    LeaveCriticalSection( &t->cs );
    return ok;
}

static void close_transfer_handles( struct transfer *t )
{
    EnterCriticalSection( &t->cs );
    if (t->request) InternetCloseHandle( t->request );
    if (t->connect) InternetCloseHandle( t->connect );
    if (t->session) InternetCloseHandle( t->session );
    t->request = t->connect = t->session = NULL;
    LeaveCriticalSection( &t->cs );
}

/* ends the request from another thread: nothing more is written to its file, and its handles are closed, which
 * makes its next call fail (one that waits for the server's data goes on waiting) */
static void cancel_transfer( struct transfer *t )
{
    EnterCriticalSection( &t->cs );
    t->cancelled = TRUE;
    if (t->file_handle != INVALID_HANDLE_VALUE) CloseHandle( t->file_handle );
    t->file_handle = INVALID_HANDLE_VALUE;
    LeaveCriticalSection( &t->cs );
    close_transfer_handles( t );
}

static BOOL transfer_cancelled( struct transfer *t )
{
    BOOL ret;

    EnterCriticalSection( &t->cs );
    ret = t->cancelled;
    LeaveCriticalSection( &t->cs );
    return ret;
}

static BOOL grow_body( struct transfer *t, size_t room )
{
    size_t capacity = t->capacity;
    BYTE *bigger;

    if (capacity - t->total >= room) return TRUE;
    while (capacity - t->total < room) capacity = capacity * 2 + room;
    if (t->shell)
    {
        bigger = xalloc_data( capacity );
        if (t->total) memcpy( bigger, t->body, t->total );
    }
    else if (!(bigger = realloc( t->body, capacity ))) return FALSE;
    t->body = bigger;
    t->capacity = capacity;
    return TRUE;
}

static void run_transfer( struct transfer *t )
{
    URL_COMPONENTSW uc = { sizeof(uc) };
    DWORD len, read, written, available, flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_UI;
    DWORD timeout = 15000;  /* wininet goes on trying this long after a refused connection */
    HINTERNET session, connect, request = NULL;
    WCHAR *path = NULL, length[32];
    BYTE *chunk = NULL;
    BOOL ok;

    if (t->file)
    {
        HANDLE file = CreateFileW( t->file, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL );

        EnterCriticalSection( &t->cs );
        if (t->cancelled && file != INVALID_HANDLE_VALUE) CloseHandle( file );
        else t->file_handle = file;
        LeaveCriticalSection( &t->cs );
        if (file == INVALID_HANDLE_VALUE)
        {
            t->error = TE_FILE;
            t->code = GetLastError();
            goto done;
        }
    }
    uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = 1;
    if (!InternetCrackUrlW( t->url, 0, 0, &uc ))
    {
        t->error = TE_URL;
        t->code = GetLastError();
        goto done;
    }
    if (!(t->host = calloc( uc.dwHostNameLength + 1, sizeof(WCHAR) )) ||
        !(path = calloc( uc.dwUrlPathLength + uc.dwExtraInfoLength + 2, sizeof(WCHAR) )))
    {
        t->error = TE_READ;
        t->code = ERROR_OUTOFMEMORY;
        goto done;
    }
    memcpy( t->host, uc.lpszHostName, uc.dwHostNameLength * sizeof(WCHAR) );
    if (uc.dwUrlPathLength) memcpy( path, uc.lpszUrlPath, uc.dwUrlPathLength * sizeof(WCHAR) );
    if (uc.dwExtraInfoLength)
        memcpy( path + uc.dwUrlPathLength, uc.lpszExtraInfo, uc.dwExtraInfoLength * sizeof(WCHAR) );
    if (wcschr( path, '#' )) *wcschr( path, '#' ) = 0;
    if (!*path) wcscpy( path, L"/" );

    t->error = TE_RESOLVE;
    session = InternetOpenW( t->agent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0 );
    if (!transfer_handle( t, &t->session, session )) goto done;
    InternetSetOptionW( session, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout) );
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) flags |= INTERNET_FLAG_SECURE;
    if (uc.nScheme == INTERNET_SCHEME_FTP)
    {
        request = InternetOpenUrlW( session, t->url, NULL, 0, flags, 0 );
        if (!transfer_handle( t, &t->request, request )) goto done;
    }
    else
    {
        connect = InternetConnectW( session, t->host, uc.nPort, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0 );
        if (!transfer_handle( t, &t->connect, connect )) goto done;
        request = HttpOpenRequestW( connect, t->method, path, NULL, NULL, NULL, flags, 0 );
        if (!transfer_handle( t, &t->request, request )) goto done;
        if (!HttpSendRequestW( request, t->headers, t->headers ? wcslen( t->headers ) : 0, (void *)t->data, t->size ))
        {
            t->error = TE_CONNECT;
            t->code = GetLastError();
            goto done;
        }
    }
    t->error = TE_NONE;
    len = sizeof(t->status);
    HttpQueryInfoW( request, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &t->status, &len, NULL );
    len = 0;
    if (!HttpQueryInfoW( request, HTTP_QUERY_RAW_HEADERS_CRLF, NULL, &len, NULL ) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && (t->raw_headers = calloc( 1, len + sizeof(WCHAR) )) &&
        !HttpQueryInfoW( request, HTTP_QUERY_RAW_HEADERS_CRLF, t->raw_headers, &len, NULL ))
        t->raw_headers[0] = 0;
    len = sizeof(length);
    if (HttpQueryInfoW( request, HTTP_QUERY_CONTENT_LENGTH, length, &len, NULL ))
    {
        EnterCriticalSection( &t->cs );
        t->length = _wcstoi64( length, NULL, 10 );
        LeaveCriticalSection( &t->cs );
    }
    if (t->status >= 400)
    {
        len = sizeof(t->status_text);
        if (!HttpQueryInfoW( request, HTTP_QUERY_STATUS_TEXT, t->status_text, &len, NULL )) t->status_text[0] = 0;
        t->error = TE_STATUS;
        if (t->file) goto done;  /* the file gets nothing of an error's page */
    }
    if (t->file && !(chunk = malloc( 65536 )))
    {
        t->error = TE_READ;
        t->code = ERROR_OUTOFMEMORY;
        goto done;
    }
    for (;;)
    {
        if (!t->file && !grow_body( t, 65536 ))
        {
            t->error = TE_READ;
            t->code = ERROR_OUTOFMEMORY;
            break;
        }
        /* what has arrived, so that the counts follow the download; all that fits where that isn't known */
        if (!InternetQueryDataAvailable( request, &available, 0, 0 ) || !available || available > 65536) available = 65536;
        if (!InternetReadFile( request, t->file ? chunk : t->body + t->total, available, &read ))
        {
            t->error = TE_READ;
            t->code = GetLastError();
            break;
        }
        if (!read) break;
        if (!t->file) t->total += read;
        ok = TRUE;
        EnterCriticalSection( &t->cs );
        if (t->file && !t->cancelled) ok = WriteFile( t->file_handle, chunk, read, &written, NULL ) && written == read;
        if (ok) t->received += read;
        LeaveCriticalSection( &t->cs );
        if (!ok)
        {
            t->error = TE_FILE;
            t->code = GetLastError();
            break;
        }
        if (transfer_cancelled( t )) break;
    }
done:
    close_transfer_handles( t );
    EnterCriticalSection( &t->cs );
    if (t->cancelled) t->error = TE_CANCELLED;
    if (t->file_handle != INVALID_HANDLE_VALUE) CloseHandle( t->file_handle );
    t->file_handle = INVALID_HANDLE_VALUE;
    LeaveCriticalSection( &t->cs );
    free( chunk );
    free( path );
}

/* the message of the WebException a failed request is, NULL if it didn't fail */
static const WCHAR *transfer_error_text( const struct transfer *t )
{
    switch (t->error)
    {
    case TE_NONE: return NULL;
    case TE_URL: return system_message( t->code );
    case TE_RESOLVE: return format( L"The remote name could not be resolved: '%s'", t->host ? t->host : L"" );
    case TE_CONNECT: return format( L"Unable to connect to the remote server: error %lu", t->code );
    case TE_READ: return format( L"The underlying connection was closed: error %lu", t->code );
    case TE_STATUS: return format( L"The remote server returned an error: (%lu) %s.", t->status, t->status_text );
    case TE_FILE: return L"An exception occurred during a WebClient request.";
    case TE_CANCELLED: return L"The request was aborted: The request was canceled.";  /* as the caller sees it */
    }
    return NULL;
}

static struct value *transfer_headers( const struct transfer *t )
{
    struct value *headers = new_hash( FALSE );
    WCHAR *line, *next;

    for (line = t->raw_headers; line && *line; line = next)
    {
        WCHAR *end = line + wcscspn( line, L"\r\n" ), *colon = wcschr( line, ':' );
        next = end + wcsspn( end, L"\r\n" );
        if (colon && colon < end)
            hash_set( headers, new_string_len( line, colon - line ), new_string( trimmed( colon + 1, end ) ) );
    }
    return headers;
}

static WCHAR *header_text( struct value *headers )
{
    struct text head = { NULL };
    unsigned int i;

    for (i = 0; headers && i < headers->hash_count; i++)
        text_add( &head, format( L"%s: %s\r\n", to_string( headers->entries[i].key ),
                                 to_string( headers->entries[i].value ) ) );
    return head.s;
}

struct response http_request( const WCHAR *url, const WCHAR *method, struct value *headers, const void *data, DWORD size,
                              const WCHAR *agent )
{
    struct transfer t = { 0 };
    struct response r = { 0 };

    t.url = wcsstr( url, L"://" ) ? url : format( L"http://%s", url );
    t.method = method;
    t.headers = header_text( headers );
    t.agent = agent;
    t.data = data;
    t.size = size;
    t.shell = TRUE;
    t.length = -1;
    t.file_handle = INVALID_HANDLE_VALUE;
    InitializeCriticalSection( &t.cs );
    run_transfer( &t );
    DeleteCriticalSection( &t.cs );
    r.status = t.status;
    r.headers = transfer_headers( &t );
    r.body = new_bytes( NULL, 0 );
    if (t.body)
    {
        r.body->bytes = t.body;
        r.body->count = r.body->size = t.total;
    }
    r.error = transfer_error_text( &t );
    free( t.host );
    free( t.raw_headers );
    return r;
}

WCHAR *response_text( const struct response *r )
{
    struct entry *type = hash_find( r->headers, new_string( L"Content-Type" ) );
    BOOL latin = type && wcsstr( to_string( type->value ), L"8859-1" );
    return decode_text( (char *)r->body->bytes, r->body->count, latin ? 28591 : CP_UTF8 );
}

const WCHAR user_agent[] = L"Mozilla/5.0 (Windows NT; Windows NT 10.0; en-US) WindowsPowerShell/5.1.19041.1";

/* System.Net.WebClient's asynchronous calls (DownloadFileAsync, DownloadStringAsync, DownloadDataAsync): a thread
 * runs the request while the script goes on. The shell's thread looks at it between statements and while it waits
 * (poll_web_clients()): it queues DownloadProgressChanged events for what has arrived since it last looked, and at
 * the end the call's completed event, whose Error is what failed (nothing is thrown) and whose Cancelled says that
 * CancelAsync() ended it. IsBusy is true from the call until then, and another call meanwhile is refused. */

struct async_call
{
    struct transfer *transfer;
    HANDLE thread;
    struct value *client, *user_state;
    const WCHAR *kind;                  /* "File", "String" or "Data" */
    LONGLONG reported;                  /* the bytes the last progress event told of */
};

static struct value *async_calls;       /* objects that hold a struct async_call each */

static struct async_call *find_async_call( struct value *client )
{
    unsigned int i;

    for (i = 0; async_calls && i < async_calls->count; i++)
    {
        struct async_call *call = item( async_calls, i )->obj->data;
        if (call->client->obj == client->obj) return call;
    }
    return NULL;
}

static void free_transfer( struct transfer *t )
{
    DeleteCriticalSection( &t->cs );
    free( (void *)t->url );
    free( (void *)t->headers );
    free( (void *)t->file );
    free( t->host );
    free( t->raw_headers );
    free( t->body );
    free( t );
}

static DWORD WINAPI transfer_thread( void *arg )
{
    struct transfer *t = arg;
    BOOL abandoned;

    run_transfer( t );
    EnterCriticalSection( &t->cs );
    t->done = TRUE;
    abandoned = t->abandoned;
    LeaveCriticalSection( &t->cs );
    if (abandoned) free_transfer( t );
    return 0;
}

static void start_async_call( struct value *client, const WCHAR *kind, const WCHAR *url, const WCHAR *file,
                              struct value *user_state )
{
    struct transfer *t = calloc( 1, sizeof(*t) );
    struct async_call *call = xalloc( sizeof(*call) );
    WCHAR *headers = header_text( object_get( client, L"Headers" ) );
    struct value *holder = new_object( L"System.Object" );

    if (!wcsstr( url, L"://" )) url = format( L"http://%s", url );
    if (t)
    {
        t->url = _wcsdup( url );
        t->method = L"GET";
        t->headers = headers ? _wcsdup( headers ) : NULL;
        t->file = file ? _wcsdup( file ) : NULL;
        t->length = -1;
        t->file_handle = INVALID_HANDLE_VALUE;
        InitializeCriticalSection( &t->cs );
    }
    memset( call, 0, sizeof(*call) );
    call->transfer = t;
    call->client = client;
    call->user_state = user_state;
    call->kind = kind;
    if (!t || !t->url || (headers && !t->headers) || (file && !t->file) ||
        !(call->thread = CreateThread( NULL, 0, transfer_thread, t, 0, NULL )))
    {
        if (t) free_transfer( t );
        throw_method( L"System.OutOfMemoryException", L"Insufficient memory to continue the execution of the program." );
    }
    holder->obj->data = call;
    if (!async_calls) async_calls = new_array();
    array_add( async_calls, holder );
}

static void queue_progress( struct async_call *call, LONGLONG received, LONGLONG length, int percentage )
{
    struct value *progress = new_object( L"System.Net.DownloadProgressChangedEventArgs" );

    object_set( progress, L"BytesReceived", new_number( received, I_INT64 ) );
    object_set( progress, L"TotalBytesToReceive", new_number( length, I_INT64 ) );
    object_set( progress, L"ProgressPercentage", new_int( percentage ) );
    object_set( progress, L"UserState", call->user_state );
    queue_object_event( call->client, L"DownloadProgressChanged", progress );
    call->reported = received;
}

/* looks at the asynchronous calls: queues the events of their progress and of those that have ended */
void poll_web_clients(void)
{
    unsigned int i;

    for (i = 0; async_calls && i < async_calls->count; i++)
    {
        struct async_call *call = item( async_calls, i )->obj->data;
        struct transfer *t = call->transfer;
        struct value *completed;
        const WCHAR *error;
        LONGLONG received, length;
        BOOL done, cancelled;

        /* a cancelled call is over at once; its thread may still wait for the server, and then ends on its own */
        EnterCriticalSection( &t->cs );
        received = t->received;
        length = t->length;
        done = t->done;
        cancelled = t->cancelled;
        if (cancelled && !done) t->abandoned = TRUE;
        LeaveCriticalSection( &t->cs );
        if (!done && !cancelled)
        {
            if (received != call->reported)
                queue_progress( call, received, length, length > 0 ? min( received * 100 / length, 100 ) : 0 );
            continue;
        }
        if (done) WaitForSingleObject( call->thread, INFINITE );
        CloseHandle( call->thread );
        error = cancelled ? L"The request was aborted: The request was canceled." : transfer_error_text( t );
        /* the last one tells of everything, whether or not the server gave a length */
        if (!error && (received != call->reported || length != received || !received))
            queue_progress( call, received, received, 100 );
        completed = new_object( same( call->kind, L"File" ) ? L"System.ComponentModel.AsyncCompletedEventArgs" :
                                same( call->kind, L"Data" ) ? L"System.Net.DownloadDataCompletedEventArgs" :
                                                              L"System.Net.DownloadStringCompletedEventArgs" );
        object_set( completed, L"Cancelled", new_bool( cancelled ) );
        object_set( completed, L"Error", error ? new_exception( L"System.Net.WebException", error, NULL ) : null );
        object_set( completed, L"UserState", call->user_state );
        if (!same( call->kind, L"File" ))
        {
            struct response r = { 0 };
            if (!error)
            {
                r.headers = transfer_headers( t );
                r.body = new_bytes( t->body, t->total );
            }
            object_set( completed, L"Result", error ? null : same( call->kind, L"Data" ) ? r.body :
                        new_string( response_text( &r ) ) );
        }
        queue_object_event( call->client, format( L"Download%sCompleted", call->kind ), completed );
        if (done) free_transfer( t );
        memmove( async_calls->items + i, async_calls->items + i + 1,
                 (async_calls->count - i - 1) * sizeof(*async_calls->items) );
        async_calls->count--;
        i--;
    }
}

static struct value *web_client_get( struct value *obj, const WCHAR *name )
{
    if (!same( name, L"IsBusy" )) return NULL;
    poll_web_clients();
    return new_bool( find_async_call( obj ) != NULL );
}

static const struct class web_client_members = { L"IsBusy", web_client_get };

static struct value *web_client_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    struct value *headers = object_get( obj, L"Headers" ), *body = NULL;
    const WCHAR *method = L"GET";
    struct async_call *call;
    struct response r;

    if (one_of( name, L"Dispose" )) return &empty_value;
    poll_web_clients();
    call = find_async_call( obj );
    if (same( name, L"CancelAsync" ))
    {
        if (call) cancel_transfer( call->transfer );
        return &empty_value;
    }
    if (!argc || !one_of( name, L"DownloadFile|DownloadString|DownloadData|UploadString|DownloadFileTaskAsync|"
                                L"DownloadFileAsync|DownloadStringAsync|DownloadDataAsync" ))
        return NULL;
    if (call)
        throw_method( L"System.NotSupportedException", L"WebClient does not support concurrent I/O operations." );
    if (same( name, L"DownloadFileAsync" ) && argc > 1)
    {
        start_async_call( obj, L"File", to_string( args[0] ), full_path( to_string( args[1] ) ), argc > 2 ? args[2] : null );
        return &empty_value;
    }
    if (one_of( name, L"DownloadStringAsync|DownloadDataAsync" ))
    {
        start_async_call( obj, same( name, L"DownloadStringAsync" ) ? L"String" : L"Data", to_string( args[0] ), NULL,
                          argc > 1 ? args[1] : null );
        return &empty_value;
    }
    if (same( name, L"UploadString" ) && argc > 1)
    {
        method = argc > 2 ? to_string( args[1] ) : L"POST";
        body = encode_text( to_string( args[argc - 1] ), wcslen( to_string( args[argc - 1] ) ), CP_UTF8 );
    }
    r = http_request( to_string( args[0] ), method, headers, body ? body->bytes : NULL, body ? body->count : 0, NULL );
    if (r.error) throw_method( L"System.Net.WebException", L"%s", r.error );
    if (same( name, L"DownloadData" )) return r.body;
    if (starts_with( name, L"DownloadFile" ) && argc > 1)
    {
        WCHAR *path = full_path( to_string( args[1] ) );
        if (!write_file( path, r.body->bytes, r.body->count, FALSE ))
            throw_method( L"System.Net.WebException", L"An exception occurred during a WebClient request." );
        return &empty_value;
    }
    return new_string( response_text( &r ) );
}

/* processes */

static struct value *start_process( struct value *info );

struct reader
{
    HANDLE handle;
    BOOL ahead;         /* next holds a character that is not taken yet */
    char next;
};

/* A process's redirected output read as it comes (BeginOutputReadLine(), BeginErrorReadLine()): the shell looks at
 * the pipe between statements and while it waits, takes what is there, and queues an OutputDataReceived or
 * ErrorDataReceived event for each line; at the pipe's end one whose Data is null. */

struct line_reader
{
    struct value *process;
    HANDLE pipe;
    BOOL is_error;
    char *pending;                      /* the start of a line whose end has not come */
    size_t len;
};

static struct value *line_readers;      /* objects that hold a struct line_reader each */

static void queue_line( struct line_reader *r, const char *line, size_t len )
{
    struct value *args = new_object( L"System.Diagnostics.DataReceivedEventArgs" );

    if (len && line[len - 1] == '\r') len--;
    object_set( args, L"Data", line ? new_string( bytes_to_text( line, len, GetOEMCP() ) ) : null );
    queue_object_event( r->process, r->is_error ? L"ErrorDataReceived" : L"OutputDataReceived", args );
}

void poll_process_output(void)
{
    unsigned int i;

    for (i = 0; line_readers && i < line_readers->count; i++)
    {
        struct line_reader *r = item( line_readers, i )->obj->data;
        DWORD available = 0, read = 0;
        BOOL open = PeekNamedPipe( r->pipe, NULL, 0, NULL, &available, NULL );
        char *data, *start, *end;

        if (open && !available) continue;
        if (open)
        {
            data = xalloc_data( r->len + available + 1 );
            if (r->len) memcpy( data, r->pending, r->len );
            if (!ReadFile( r->pipe, data + r->len, available, &read, NULL )) read = 0;
            r->len += read;
            for (start = data; (end = memchr( start, '\n', data + r->len - start )); start = end + 1)
                queue_line( r, start, end - start );
            r->len -= start - data;
            r->pending = xalloc_data( r->len + 1 );
            memcpy( r->pending, start, r->len );
            continue;
        }
        if (r->len) queue_line( r, r->pending, r->len );
        queue_line( r, NULL, 0 );
        memmove( line_readers->items + i, line_readers->items + i + 1,
                 (line_readers->count - i - 1) * sizeof(*line_readers->items) );
        line_readers->count--;
        i--;
    }
}

static struct line_reader *find_line_reader( struct value *process, BOOL is_error, BOOL remove )
{
    unsigned int i;

    for (i = 0; line_readers && i < line_readers->count; i++)
    {
        struct line_reader *r = item( line_readers, i )->obj->data;
        if (r->process->obj != process->obj || r->is_error != is_error) continue;
        if (remove)
        {
            memmove( line_readers->items + i, line_readers->items + i + 1,
                     (line_readers->count - i - 1) * sizeof(*line_readers->items) );
            line_readers->count--;
        }
        return r;
    }
    return NULL;
}

static struct value *process_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    HANDLE process;
    struct value *ret = NULL;
    DWORD wait;

    if (same( name, L"Refresh" )) { process_refresh( obj ); return &empty_value; }
    if (one_of( name, L"Dispose|Close" )) return &empty_value;
    if (one_of( name, L"BeginOutputReadLine|BeginErrorReadLine|CancelOutputRead|CancelErrorRead" ))
    {
        BOOL is_error = wcsstr( name, L"Error" ) != NULL;
        struct value *stream = object_get( obj, is_error ? L"StandardError" : L"StandardOutput" ), *holder;
        struct line_reader *r = find_line_reader( obj, is_error, starts_with( name, L"Cancel" ) );

        if (starts_with( name, L"Cancel" ))
        {
            if (!r) throw_method( L"System.InvalidOperationException", L"No async read operation is in progress on the stream." );
            return &empty_value;
        }
        if (!stream || stream->type != V_OBJECT)
            throw_method( L"System.InvalidOperationException", is_error ? L"StandardError has not been redirected." :
                          L"StandardOut has not been redirected or the process hasn't started yet." );
        if (r) throw_method( L"System.InvalidOperationException", L"An async read operation has already been started on the stream." );
        r = xalloc( sizeof(*r) );
        memset( r, 0, sizeof(*r) );
        r->process = obj;
        r->pipe = ((struct reader *)stream->obj->data)->handle;
        r->is_error = is_error;
        holder = new_object( L"System.Object" );
        holder->obj->data = r;
        if (!line_readers) line_readers = new_array();
        array_add( line_readers, holder );
        return &empty_value;
    }
    if (same( name, L"Kill" ))
    {
        if (!(process = open_process( obj, PROCESS_TERMINATE )))
            throw_method( L"System.ComponentModel.Win32Exception", L"Access is denied" );
        TerminateProcess( process, (UINT)-1 );
        CloseHandle( process );
        return &empty_value;
    }
    if (one_of( name, L"WaitForExit|WaitForInputIdle" ))
    {
        wait = argc ? to_int( args[0] ) : INFINITE;
        if (!(process = open_process( obj, SYNCHRONIZE ))) return argc ? new_bool( TRUE ) : &empty_value;
        if (same( name, L"WaitForInputIdle" )) wait = WaitForInputIdle( process, wait );
        else if (find_line_reader( obj, FALSE, FALSE ) || find_line_reader( obj, TRUE, FALSE ))
        {
            /* its output is taken meanwhile; without a time limit the wait ends when the output has ended too */
            DWORD start = GetTickCount();

            host_flush_tables();
            for (;;)
            {
                DWORD elapsed = GetTickCount() - start;

                poll_process_output();
                wait = WaitForSingleObject( process, 0 );
                if (!wait && (argc || (!find_line_reader( obj, FALSE, FALSE ) && !find_line_reader( obj, TRUE, FALSE ))))
                    break;
                if (argc && args[0]->type != V_NULL && to_int( args[0] ) >= 0 && elapsed >= to_int( args[0] )) break;
                Sleep( 10 );
            }
            poll_process_output();
        }
        else wait = WaitForSingleObject( process, wait );
        ret = argc || !same( name, L"WaitForExit" ) ? new_bool( !wait ) : &empty_value;
        CloseHandle( process );
    }
    return ret;
}

/* registry keys */

static struct value *reg_key_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    struct reg_data *data = obj->obj->data;
    WCHAR *a = argc && args[0]->type != V_NULL ? to_string( args[0] ) : xstrdup( L"" );
    struct value *r = NULL;
    struct path sub = data->path;
    LSTATUS status;
    HKEY key;

    if (one_of( name, L"Close|Dispose|Flush" )) return &empty_value;
    if (one_of( name, L"OpenSubKey|CreateSubKey|DeleteSubKey|DeleteSubKeyTree" ))
    {
        if (*a)
        {
            sub.subkey = *data->path.subkey ? format( L"%s\\%s", data->path.subkey, a ) : a;
            sub.name = format( L"%s\\%s", data->path.name, a );
        }
        if (same( name, L"OpenSubKey" )) status = open_key( &sub, KEY_READ | data->view, &key );
        else if (same( name, L"CreateSubKey" ))
            status = RegCreateKeyExW( sub.root, sub.subkey, 0, NULL, 0, KEY_READ | data->view, NULL, &key, NULL );
        else
        {
            status = same( name, L"DeleteSubKey" ) ? RegDeleteKeyExW( sub.root, sub.subkey, data->view, 0 ) :
                RegDeleteTreeW( sub.root, sub.subkey );
            if (status && !(argc > 1 && !to_bool( args[1] )))
                throw_method( L"System.ArgumentException", L"Cannot delete a subkey tree because the subkey does not "
                                                           L"exist." );
            return &empty_value;
        }
        if (status)
        {
            if (same( name, L"OpenSubKey" ) && status == ERROR_FILE_NOT_FOUND) return null;
            throw_method( L"System.Security.SecurityException", L"Requested registry access is not allowed." );
        }
        RegCloseKey( key );
        return new_reg_key_view( &sub, data->view );
    }
    if (one_of( name, L"SetValue|DeleteValue" ))
    {
        if ((status = open_key( &data->path, KEY_SET_VALUE | data->view, &key )))
            throw_method( L"System.UnauthorizedAccessException", L"Cannot write to the registry key." );
        if (same( name, L"SetValue" ) && argc > 1)
            set_reg_value( key, a, args[1], argc > 2 ? reg_type( to_string( args[2] ) ) : 0 );
        else status = RegDeleteValueW( key, a );
        RegCloseKey( key );
        if (status && same( name, L"DeleteValue" ) && !(argc > 1 && !to_bool( args[1] )))
            throw_method( L"System.ArgumentException", L"No value exists with that name." );
        return &empty_value;
    }
    if (!one_of( name, L"GetValue|GetValueNames|GetSubKeyNames|GetValueKind" )) return NULL;
    if ((status = open_key( &data->path, KEY_READ | data->view, &key )))
        throw_method( L"System.IO.IOException", L"Illegal operation attempted on a registry key that has been marked "
                                                L"for deletion.\r\n" );
    if (same( name, L"GetValueNames" ))
    {
        unsigned int i;
        r = value_names( key );
        for (i = 0; i < r->count; i++) if (same( item( r, i )->s, L"(default)" )) r->items[i] = new_string( L"" );
    }
    else if (same( name, L"GetSubKeyNames" )) r = subkey_names( key );
    else if (same( name, L"GetValueKind" ))
    {
        DWORD type = 0;
        if (query_value( key, a, FALSE, &type ))
            r = new_enum( find_enumeration( L"Microsoft.Win32.RegistryValueKind" ), type );
    }
    else r = query_value( key, a, !(argc > 2 && !same( to_string( args[2] ), L"None" ) && to_bool( args[2] )), NULL );
    RegCloseKey( key );
    if (!r) r = argc > 1 ? args[1] : null;
    return r;
}

static struct value *file_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    struct file_data *data = obj->obj->data;
    BOOL directory = same( obj->class_name, L"System.IO.DirectoryInfo" );
    WCHAR *a = argc ? to_string( args[0] ) : NULL;

    if (same( name, L"Refresh" ))
    {
        data->exists = GetFileAttributesExW( data->path, GetFileExInfoStandard, &data->attr );
        return &empty_value;
    }
    if (same( name, L"Delete" ))
    {
        if (directory && argc && to_bool( args[0] )) delete_tree( data->path, FALSE );
        else if (!(directory ? RemoveDirectoryW( data->path ) : DeleteFileW( data->path )) && directory)
            throw_file_error( GetLastError(), data->path );
        return &empty_value;
    }
    if (same( name, L"Create" ) && directory) { SHCreateDirectoryExW( NULL, data->path, NULL ); return &empty_value; }
    if (one_of( name, L"CopyTo|MoveTo" ) && a)
    {
        WCHAR *to = full_path( a );
        BOOL ok = same( name, L"CopyTo" ) ? CopyFileW( data->path, to, !(argc > 1 && to_bool( args[1] )) ) :
            MoveFileExW( data->path, to, MOVEFILE_COPY_ALLOWED );
        if (!ok) throw_file_error( GetLastError(), to );
        if (same( name, L"MoveTo" )) data->path = to;
        return same( name, L"CopyTo" ) ? new_file( to, to, NULL ) : &empty_value;
    }
    if (directory && one_of( name, L"GetFiles|GetDirectories|GetFileSystemInfos|EnumerateFiles|EnumerateDirectories" ))
        return list_directory( data->path, a ? a : L"*", argc > 1 && to_bool( args[1] ) && !same( to_string( args[1] ),
                L"TopDirectoryOnly" ),
                               wcsstr( name, L"Dir" ) ? 2 : wcsstr( name, L"System" ) ? 3 : 1 );
    return NULL;
}

static struct value *exception_method( struct value *obj, const WCHAR *name )
{
    if (same( name, L"GetBaseException" ))
    {
        struct value *inner;
        while ((inner = object_get( obj, L"InnerException" )) && inner->type == V_OBJECT) obj = inner;
        return obj;
    }
    return NULL;
}

static BOOL is_admin(void)
{
    SID_IDENTIFIER_AUTHORITY authority = { SECURITY_NT_AUTHORITY };
    BOOL ret = FALSE;
    PSID sid;
    if (!AllocateAndInitializeSid( &authority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0,
                                   &sid ))
        return FALSE;
    if (!CheckTokenMembership( NULL, sid, &ret )) ret = FALSE;
    FreeSid( sid );
    return ret;
}

/* a text stream that is read: standard input or a pipe from a process */
/* the next character, or -1 at the end */
static int read_char( struct reader *r, BOOL peek )
{
    DWORD read;
    if (!r->ahead && (!ReadFile( r->handle, &r->next, 1, &read, NULL ) || !read)) return -1;
    r->ahead = peek;
    return (BYTE)r->next;
}

static struct value *reader_get( struct value *obj, const WCHAR *name )
{
    return same( name, L"EndOfStream" ) ? new_bool( read_char( obj->obj->data, TRUE ) < 0 ) : NULL;
}

static const struct class reader_class = { L"EndOfStream", reader_get };

static struct value *new_reader( HANDLE handle )
{
    struct value *v = new_object( L"System.IO.TextReader" );
    struct reader *r = xalloc( sizeof(*r) );
    r->handle = handle;
    v->obj->data = r;
    v->obj->class = &reader_class;
    return v;
}

static struct value *new_writer( HANDLE handle )
{
    struct value *v = new_object( L"System.IO.TextWriter" );
    v->obj->data = handle;
    return v;
}

/* standard input */
struct value *input_reader(void)
{
    static struct value *reader;
    if (!reader) reader = new_reader( GetStdHandle( STD_INPUT_HANDLE ) );
    return reader;
}

struct stopwatch
{
    LONGLONG start;     /* 0: stopped */
    LONGLONG before;    /* what was measured up to the last stop */
};

LONGLONG performance_ticks(void)
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter( &now );
    QueryPerformanceFrequency( &frequency );
    return (double)now.QuadPart * TICKS_PER_SECOND / frequency.QuadPart;
}

static LONGLONG stopwatch_ticks( const struct stopwatch *watch )
{
    return watch->before + (watch->start ? performance_ticks() - watch->start : 0);
}

static struct value *stopwatch_get( struct value *obj, const WCHAR *name )
{
    struct stopwatch *watch = obj->obj->data;
    if (same( name, L"IsRunning" )) return new_bool( watch->start != 0 );
    if (same( name, L"Elapsed" )) return new_span( stopwatch_ticks( watch ) );
    if (same( name, L"ElapsedMilliseconds" )) return new_number( stopwatch_ticks( watch ) / 10000, I_INT64 );
    if (same( name, L"ElapsedTicks" )) return new_number( stopwatch_ticks( watch ), I_INT64 );
    return NULL;
}

static const struct class stopwatch_class = { L"IsRunning|Elapsed|ElapsedMilliseconds|ElapsedTicks", stopwatch_get };

/* the methods of System.IntPtr and System.UIntPtr */
static struct value *pointer_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    BOOL is_unsigned = same( obj->class_name, L"System.UIntPtr" );
    LONGLONG i = obj->obj->num;

    if (same( name, is_unsigned ? L"ToUInt32" : L"ToInt32" ))
    {
        if (is_unsigned ? (ULONGLONG)i > 0xffffffff : (i < INT_MIN || i > INT_MAX))
            throw_method( L"System.OverflowException", L"Arithmetic operation resulted in an overflow." );
        return new_number( i, is_unsigned ? I_UINT32 : I_INT32 );
    }
    if (same( name, is_unsigned ? L"ToUInt64" : L"ToInt64" )) return new_number( i, is_unsigned ? I_UINT64 : I_INT64 );
    if (same( name, L"ToString" ) && argc && !is_unsigned)
        return string_value( format_number( sizeof(void *) == 8 ? new_number( i, I_INT64 ) : new_int( i ),
                                            to_string( args[0] ) ) );
    if (same( name, L"Equals" ) && argc)
        return new_bool( is_pointer( args[0] ) && same( args[0]->class_name, obj->class_name ) &&
                         args[0]->obj->num == i );
    if (same( name, L"GetHashCode" )) return new_int( (int)i );
    return NULL;
}

static struct value *object_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    const WCHAR *class_name = obj->class_name;
    struct property *prop = find_property( obj, name );
    WCHAR *a = argc ? to_string( args[0] ) : NULL;

    if (prop && prop->kind == P_METHOD)
    {
        struct value *block = new_block( prop->value->block );
        block->block_this = obj;
        return unwrap( invoke_block( block, args, argc, NULL ) );
    }
    if (is_script_instance( obj )) return script_method( obj, NULL, name, args, argc );
    if (is_pointer( obj )) return pointer_method( obj, name, args, argc );
    if (same( class_name, L"System.Timers.Timer" )) return timer_method( obj, name );
    if (same( class_name, L"System.IO.FileSystemWatcher" )) return watcher_method( obj, name, args, argc );
    if (starts_with( class_name, L"System.IO.Compression." )) return archive_method( obj, name, args, argc );
    if (same( class_name, L"System.Text.RegularExpressions.Regex" ))
        return regex_method( obj->obj->data, name, args, argc );
    if (same( class_name, L"System.Diagnostics.Process" ))
    {
        struct process_data *data = obj->obj->data;
        if (same( name, L"Start" ))
        {
            struct value *started = start_process( object_get( obj, L"StartInfo" ) );
            struct value *info = object_get( obj, L"StartInfo" );
            *obj->obj = *started->obj;
            object_set( obj, L"StartInfo", info );
            return new_bool( TRUE );
        }
        if (!data && one_of( name, L"BeginOutputReadLine|BeginErrorReadLine" ))
            throw_method( L"System.InvalidOperationException", same( name, L"BeginErrorReadLine" ) ?
                          L"StandardError has not been redirected." :
                          L"StandardOut has not been redirected or the process hasn't started yet." );
        return data ? process_method( obj, name, args, argc ) : NULL;
    }
    if (same( class_name, L"Microsoft.Win32.RegistryKey" )) return reg_key_method( obj, name, args, argc );
    if (derives_from( class_name, L"System.IO.FileSystemInfo" )) return file_method( obj, name, args, argc );
    if (same( class_name, web_client_class )) return web_client_method( obj, name, args, argc );
    if (derives_from( class_name, L"System.Exception" )) return exception_method( obj, name );
    if (same( class_name, L"System.Net.WebHeaderCollection" )) return NULL;
    if (same( class_name, L"System.Text.RegularExpressions.Match" ))
    {
        if (same( name, L"NextMatch" ))
        {
            struct value *input = object_get( obj, L"Input" ), *next;
            const struct regex *re = obj->obj->data;
            if (!input) return NULL;
            next = new_match( re, input->s, obj->obj->num > input->len ? NULL : regex_exec( re, input->s, input->len,
                    obj->obj->num ) );
            object_set( next, L"Input", input );
            return next;
        }
        if (same( name, L"Result" ) && a)
        {
            struct text t = { NULL };
            const struct regex *re = obj->obj->data;
            struct value *input = object_get( obj, L"Input" );
            int start = to_int( object_get( obj, L"Index" ) );
            if (!input) return NULL;
            regex_expand( &t, re, input->s, input->len, regex_exec( re, input->s, input->len, start ), a );
            return new_string( text_get( &t ) );
        }
    }
    if (same( class_name, L"System.Text.StringBuilder" ))
    {
        struct text *t = obj->obj->data;
        if (one_of( name, L"Append|AppendLine|AppendFormat" ))
        {
            if (same( name, L"AppendFormat" ))
            {
                struct value *list = new_array();
                unsigned int i;
                for (i = 1; i < argc; i++) array_add( list, args[i] );
                a = format_string( a, list );
            }
            if (a) text_add( t, a );
            if (same( name, L"AppendLine" )) text_add( t, L"\r\n" );
        }
        else if (same( name, L"Clear" )) { t->len = 0; text_add( t, L"" ); }
        else if (same( name, L"Insert" ) && argc > 1)
        {
            WCHAR *old = xstrdup( text_get( t ) );
            LONGLONG at = to_int( args[0] );
            if (at < 0 || at > t->len)
                throw_method( L"System.ArgumentOutOfRangeException",
                              L"Specified argument was out of the range of valid values.\r\nParameter name: index" );
            t->len = at;
            text_add( t, to_string( args[1] ) );
            text_add( t, old + at );
        }
        else if (same( name, L"Replace" ) && argc > 1)
        {
            WCHAR *s = replace_text( text_get( t ), a, to_string( args[1] ) );
            t->len = 0;
            text_add( t, s );
        }
        else if (same( name, L"Remove" ) && argc > 1)
        {
            WCHAR *old = xstrdup( text_get( t ) );
            LONGLONG at = to_int( args[0] ), len = to_int( args[1] );
            if (at < 0 || len < 0 || at + len > t->len)
                throw_method( L"System.ArgumentOutOfRangeException",
                              L"Index was out of range. Must be non-negative and less than the size of the collection." );
            t->len = at;
            text_add( t, old + at + len );
        }
        else return NULL;
        obj->obj->text = text_get( t );
        object_set( obj, L"Length", new_int( t->len ) );
        return obj;
    }
    if (starts_with( class_name, L"System.Text." ) && wcsstr( class_name, L"Encoding" ))
    {
        UINT cp = obj->obj->num;
        if (same( name, L"GetBytes" ) && argc)
        {
            if (args[0]->type == V_ARRAY) a = join_values( args[0], L"" );
            return encode_text( a, wcslen( a ), cp );
        }
        if (same( name, L"GetByteCount" ) && argc) return new_int( encode_text( a, wcslen( a ), cp )->count );
        if (same( name, L"GetPreamble" ))
        {
            static const BYTE utf8[] = { 0xef, 0xbb, 0xbf }, utf16[] = { 0xff, 0xfe };
            return obj->obj->data ? new_bytes( cp == CP_UTF8 ? utf8 : utf16, cp == CP_UTF8 ? 3 : 2 ) : new_bytes( NULL, 0 );
        }
        if (same( name, L"GetString" ) && argc)
        {
            struct value *b = convert_to( args[0], L"System.Byte[]" );
            LONGLONG start = argc > 2 ? to_int( args[1] ) : 0, len = argc > 2 ? to_int( args[2] ) : b->count;
            if (start < 0 || len < 0 || start + len > b->count)
                throw_method( L"System.ArgumentOutOfRangeException",
                              L"Index and count must refer to a location within the buffer." );
            if (cp == 1200) return new_string_len( (WCHAR *)(b->bytes + start), len / 2 );
            return string_value( bytes_to_text( (char *)b->bytes + start, len, cp ) );
        }
    }
    if (same( class_name, L"System.Diagnostics.Stopwatch" ) && one_of( name, L"Stop|Start|Restart|Reset" ))
    {
        struct stopwatch *watch = obj->obj->data;
        if (same( name, L"Start" ) && watch->start) return &empty_value;
        watch->before = one_of( name, L"Stop|Start" ) ? stopwatch_ticks( watch ) : 0;
        watch->start = one_of( name, L"Start|Restart" ) ? performance_ticks() : 0;
        return &empty_value;
    }
    if (same( class_name, L"System.Security.Principal.WindowsPrincipal" ) && same( name, L"IsInRole" ) && argc)
    {
        LONGLONG role = args[0]->type == V_INT ? args[0]->i : 0;
        if (args[0]->type != V_INT && wcsstr( to_string( args[0] ), L"Administrator" )) role = 544;
        if (args[0]->type != V_INT && wcsstr( to_string( args[0] ), L"S-1-5-32-" ))
            role = _wtoi( wcsstr( to_string( args[0] ), L"S-1-5-32-" ) + 9 );
        return new_bool( role == 544 ? is_admin() : role == 545 );
    }
    if (same( class_name, L"System.Random" ))
    {
        double r;
        unsigned int bits;
        LONGLONG lo = 0, hi = INT_MAX;
        rand_s( &bits );
        r = bits / 4294967296.0;
        if (same( name, L"NextDouble" )) return new_double( r );
        if (same( name, L"Next" ))
        {
            if (argc == 1) hi = to_int( args[0] );
            if (argc > 1) { lo = to_int( args[0] ); hi = to_int( args[1] ); }
            return new_int( lo + (LONGLONG)(r * (hi - lo)) );
        }
    }
    if (same( class_name, L"Win32_Process" ) && same( name, L"Terminate" ))
    {
        HANDLE process = OpenProcess( PROCESS_TERMINATE, FALSE, to_int( object_get( obj, L"ProcessId" ) ) );
        struct value *r = new_object( L"System.Management.ManagementBaseObject" );
        BOOL ok = process && TerminateProcess( process, argc ? to_int( args[0] ) : 0 );
        if (process) CloseHandle( process );
        object_set( r, L"ReturnValue", new_int( ok ? 0 : 2 ) );
        return r;
    }
    if (same( class_name, L"System.Threading.Mutex" ))
    {
        HANDLE mutex = obj->obj->data;
        if (same( name, L"WaitOne" ))
            return new_bool( WaitForSingleObject( mutex, argc ? to_int( args[0] ) : INFINITE ) != WAIT_TIMEOUT );
        if (same( name, L"ReleaseMutex" )) { ReleaseMutex( mutex ); return &empty_value; }
        if (one_of( name, L"Close|Dispose" )) { CloseHandle( mutex ); return &empty_value; }
    }
    if (same( class_name, L"System.ServiceProcess.ServiceController" ) && one_of( name, L"Refresh|Close|Dispose" ))
        return &empty_value;
    if (same( class_name, L"System.IO.TextWriter" ) && one_of( name, L"Write|WriteLine|Flush|Close|Dispose" ))
    {
        if (one_of( name, L"Close|Dispose" )) { CloseHandle( obj->obj->data ); return &empty_value; }
        if (a) write_handle( obj->obj->data, a );
        if (same( name, L"WriteLine" )) write_handle( obj->obj->data, L"\r\n" );
        return &empty_value;
    }
    if (same( class_name, L"System.IO.TextReader" ) && one_of( name, L"ReadLine|ReadToEnd|Close|Dispose" ))
    {
        struct text t = { NULL };
        int c = 0;
        if (one_of( name, L"Close|Dispose" )) return &empty_value;
        while ((c = read_char( obj->obj->data, FALSE )) >= 0)
        {
            char byte = c;
            if (same( name, L"ReadLine" ) && c == '\n') return new_string( text_get( &t ) );
            if (!same( name, L"ReadLine" ) || c != '\r') text_add( &t, bytes_to_text( &byte, 1, GetOEMCP() ) );
        }
        return t.len || same( name, L"ReadToEnd" ) ? new_string( text_get( &t ) ) : null;
    }
    return NULL;
}

BOOL set_class_member( struct value *obj, const WCHAR *name, struct value *value )
{
    if (derives_from( obj->class_name, L"System.IO.FileSystemInfo" ))
    {
        struct file_data *data = obj->obj->data;
        BOOL ok = TRUE;
        if (same( name, L"IsReadOnly" ) || same( name, L"Attributes" ))
        {
            DWORD attr = data->attr.dwFileAttributes;
            if (same( name, L"Attributes" )) attr = convert_to( value, L"System.IO.FileAttributes" )->i;
            else attr = to_bool( value ) ? attr | FILE_ATTRIBUTE_READONLY : attr & ~FILE_ATTRIBUTE_READONLY;
            ok = SetFileAttributesW( data->path, attr );
        }
        else if (wcsstr( name, L"Time" ))
        {
            BOOL directory = obj->obj->class == &directory_class;
            HANDLE file = CreateFileW( data->path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                       OPEN_EXISTING, directory ? FILE_FLAG_BACKUP_SEMANTICS : 0, NULL );
            FILETIME ft;
            date_to_filetime( convert_to( value, L"System.DateTime" ), &ft );
            ok = file != INVALID_HANDLE_VALUE && SetFileTime( file, starts_with( name, L"Creation" ) ? &ft : NULL,
                 starts_with( name, L"LastAccess" ) ? &ft : NULL, starts_with( name, L"LastWrite" ) ? &ft : NULL );
            if (file != INVALID_HANDLE_VALUE) CloseHandle( file );
        }
        else return FALSE;
        if (!ok)
            throw_error( L"System.UnauthorizedAccessException", L"InvalidOperation", L"SetValueInvocationException", null,
                         L"Exception setting \"%s\": \"%s\"", name, system_message( GetLastError() ) );
        data->exists = GetFileAttributesExW( data->path, GetFileExInfoStandard, &data->attr );
        return TRUE;
    }
    if (same( obj->class_name, L"System.Diagnostics.Process" ) &&
        one_of( name, L"PriorityClass|EnableRaisingEvents|StartInfo" ))
    {
        if (same( name, L"StartInfo" )) object_set( obj, name, value );
        return TRUE;
    }
    return FALSE;
}

struct value *call_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc )
{
    struct value *r = NULL;
    unsigned int i;

    if (obj->type == V_NULL)
        throw_error( runtime_exception, L"InvalidOperation", L"InvokeMethodOnNull", null,
                     L"You cannot call a method on a null-valued expression." );
    if (same( name, L"GetType" ) && !argc) return new_type( type_name( obj ) );
    switch (obj->type)
    {
    case V_STRING: r = string_method( obj, name, args, argc ); break;
    case V_ARRAY:
        if (same( name, L"GetEnumerator" )) return obj;
        r = array_method( obj, name, args, argc );
        if (!r && same( name, L"ToString" )) return new_string( type_name( obj ) );
        if (!r && !one_of( name, L"Equals|GetHashCode" ))  /* a method of each item */
        {
            if (!obj->count) break;
            r = new_array();
            for (i = 0; i < obj->count; i++) output_add( r, call_method( item( obj, i ), name, args, argc ) );
            return unwrap( r );
        }
        break;
    case V_HASH: r = hash_method( obj, name, args, argc ); break;
    case V_DATE: r = date_method( obj, name, args, argc ); break;
    case V_SPAN:
        if (one_of( name, L"Add|Subtract" ) && argc) r = arithmetic( same( name, L"Add" ) ? OP_ADD : OP_SUB, obj, args[0] );
        else if (one_of( name, L"Duration|Negate" ))
            r = new_span( obj->i < 0 || same( name, L"Negate" ) ? -obj->i : obj->i );
        break;
    case V_BLOCK:
        if (one_of( name, L"Invoke|InvokeReturnAsIs" ))
        {
            r = invoke_block( obj, args, argc, NULL );
            return same( name, L"Invoke" ) ? r : unwrap( r );
        }
        if (same( name, L"GetNewClosure" )) return obj;
        break;
    case V_TYPE:
        if (same( name, L"IsAssignableFrom" ) && argc)
            r = new_bool( args[0]->type == V_TYPE && derives_from( args[0]->s, obj->s ) );
        break;
    case V_COM:
        if ((r = com_invoke( obj, name, DISPATCH_METHOD | DISPATCH_PROPERTYGET, args, argc ))) return r;
        break;
    case V_OBJECT:
        if (one_of( name, L"AddDays" )) break;
        r = object_method( obj, name, args, argc );
        break;
    default: break;
    }
    if (r) return r;
    if (same( name, L"ToString" ))
    {
        if (argc && args[0]->type != V_NULL)
            return string_value( format_value( obj, args[0]->type == V_STRING ? args[0]->s : L"" ) );
        if (obj->type == V_DATE) return string_value( format_date( obj, L"G" ) );
        if (obj->type == V_OBJECT && same( obj->class_name, custom_object )) return new_string( L"" );
        return new_string( to_string( obj ) );
    }
    if (same( name, L"Equals" ) && argc) return new_bool( equal_values( obj, args[0], TRUE ) );
    if (same( name, L"CompareTo" ) && argc)
    {
        int order = 0;
        compare_scalars( obj, args[0], TRUE, FALSE, &order );
        return new_int( order );
    }
    if (same( name, L"GetHashCode" )) return new_int( (int)hash_key( obj ) );
    if (starts_with( name, L"get_" )) return member_of( obj, name + 4 );
    if (same( name, L"HasFlag" ) && argc)
    {
        LONGLONG flag = to_int( convert_to( args[0], type_name( obj ) ) );
        return new_bool( (to_int( obj ) & flag) == flag );
    }
    throw_error( runtime_exception, L"InvalidOperation", L"MethodNotFound", new_string( name ),
                 L"Method invocation failed because [%s] does not contain a method named '%s'.", type_name( obj ), name );
}

/* $obj.Name( args ) = value: the setter of a parameterized property: Item of an IList or a dictionary, a COM
 * object's property with arguments. A method that is no such property is called with the arguments, and the value
 * goes nowhere, as PowerShell's binder does. */
void set_parameterized( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc,
                        struct value *value )
{
    if (obj->type == V_COM)
    {
        struct value **all = xalloc( (argc + 1) * sizeof(*all) );
        memcpy( all, args, argc * sizeof(*all) );
        all[argc] = value;
        if (com_invoke( obj, name, DISPATCH_PROPERTYPUT, all, argc + 1 )) return;
        throw_error( runtime_exception, L"InvalidOperation", L"MethodNotFound", new_string( name ),
                     L"Method invocation failed because [%s] does not contain a method named '%s'.", type_name( obj ),
                     name );
    }
    if (same( name, L"Item" ) && argc == 1)
    {
        if (is_ilist( obj )) { ilist_set( obj, args[0], value ); return; }
        if (obj->type == V_HASH)
        {
            struct value *key = args[0];
            if (obj->ordered && key->type == V_INT && !key->enumeration && key->kind == I_INT32)  /* Item( int ) */
            {
                if (key->i < 0 || key->i >= obj->hash_count)
                    throw_property( TRUE, L"Item", L"System.ArgumentOutOfRangeException", L"Specified argument was "
                                    L"out of the range of valid values.\r\nParameter name: index" );
                obj->entries[key->i].value = value;
                return;
            }
            if (key->type == V_NULL)
                throw_property( TRUE, L"Item", L"System.ArgumentNullException", L"Key cannot be null.\r\nParameter "
                                L"name: key" );
            hash_set( obj, key, value );
            return;
        }
    }
    call_method( obj, name, args, argc );
}

/* static members and constructors of .NET types */

struct value *new_encoding( UINT cp, BOOL bom )
{
    static const struct { UINT cp; const WCHAR *class_name, *name, *description; } known[] =
    {
        { CP_UTF8, L"System.Text.UTF8Encoding", L"utf-8", L"Unicode (UTF-8)" },
        { 1200, L"System.Text.UnicodeEncoding", L"utf-16", L"Unicode" },
        { 1201, L"System.Text.UnicodeEncoding", L"utf-16BE", L"Unicode (Big-Endian)" },
        { 20127, L"System.Text.ASCIIEncoding", L"us-ascii", L"US-ASCII" },
    };
    const WCHAR *class_name = L"System.Text.SBCSCodePageEncoding", *name = format( L"windows-%u", cp ), *description = name;
    struct value *v;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(known); i++)
        if (known[i].cp == cp)
        {
            class_name = known[i].class_name;
            name = known[i].name;
            description = known[i].description;
        }
    v = new_object( class_name );
    v->obj->num = cp;
    v->obj->data = bom ? v->obj : NULL;
    object_set( v, L"BodyName", new_string( name ) );
    object_set( v, L"EncodingName", new_string( description ) );
    object_set( v, L"HeaderName", new_string( name ) );
    object_set( v, L"WebName", new_string( name ) );
    object_set( v, L"CodePage", new_int( cp ) );
    return v;
}

static struct value *encoding_member( const WCHAR *name )
{
    if (same( name, L"UTF8" )) return new_encoding( CP_UTF8, TRUE );
    if (same( name, L"Unicode" )) return new_encoding( 1200, TRUE );
    if (same( name, L"BigEndianUnicode" )) return new_encoding( 1201, TRUE );
    if (same( name, L"ASCII" )) return new_encoding( 20127, FALSE );
    if (same( name, L"Default" )) return new_encoding( GetACP(), FALSE );
    return NULL;
}

WCHAR *special_folder( LONGLONG id )
{
    WCHAR path[MAX_PATH];
    if (FAILED(SHGetFolderPathW( NULL, id, NULL, SHGFP_TYPE_CURRENT, path ))) return xstrdup( L"" );
    return xstrdup( path );
}

static struct value *os_version(void)
{
    struct value *v = new_object( L"System.OperatingSystem" );
    RTL_OSVERSIONINFOEXW info = { sizeof(info) };
    RtlGetVersion( &info );
    object_set( v, L"Platform", new_enum( find_enumeration( L"System.PlatformID" ), 2 ) );
    object_set( v, L"ServicePack", new_string( info.szCSDVersion ) );
    object_set( v, L"Version", new_version( format( L"%lu.%lu.%lu.0", info.dwMajorVersion, info.dwMinorVersion,
                                                    info.dwBuildNumber ) ) );
    object_set( v, L"VersionString", new_string( format( L"Microsoft Windows NT %lu.%lu.%lu.0", info.dwMajorVersion,
                                                         info.dwMinorVersion, info.dwBuildNumber ) ) );
    v->obj->text = object_get( v, L"VersionString" )->s;
    return v;
}

static struct value *current_identity(void)
{
    struct value *v = new_object( L"System.Security.Principal.WindowsIdentity" ),
        *user = new_object( L"System.Security.Principal.SecurityIdentifier" );
    WCHAR name[256], domain[256], *sid;
    DWORD size = ARRAY_SIZE(name), needed;
    BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    HANDLE token;

    GetUserNameW( name, &size );
    size = ARRAY_SIZE(domain);
    GetComputerNameW( domain, &size );
    object_set( v, L"Name", new_string( format( L"%s\\%s", domain, name ) ) );
    if (OpenProcessToken( GetCurrentProcess(), TOKEN_QUERY, &token ))
    {
        if (GetTokenInformation( token, TokenUser, buffer, sizeof(buffer), &needed ) &&
            ConvertSidToStringSidW( ((TOKEN_USER *)buffer)->User.Sid, &sid ))
        {
            object_set( user, L"Value", new_string( sid ) );
            user->obj->text = xstrdup( sid );
            LocalFree( sid );
        }
        CloseHandle( token );
    }
    object_set( v, L"User", user );
    object_set( v, L"IsAuthenticated", new_bool( TRUE ) );
    object_set( v, L"IsSystem", new_bool( FALSE ) );
    return v;
}

static struct value *culture( const WCHAR *name )
{
    struct value *v = new_object( L"System.Globalization.CultureInfo" );
    object_set( v, L"LCID", new_int( LocaleNameToLCID( name, 0 ) ) );
    object_set( v, L"Name", new_string( name ) );
    object_set( v, L"DisplayName", new_string( *name ? name : L"Invariant Language (Invariant Country)" ) );
    object_set( v, L"TwoLetterISOLanguageName", new_string_len( *name ? name : L"iv", 2 ) );
    v->obj->text = xstrdup( name );
    return v;
}

static const struct { const WCHAR *type, *name; double value; } constants[] =
{
    { L"System.Math", L"PI", 3.14159265358979323846 }, { L"System.Math", L"E", 2.71828182845904523536 },
    { L"System.Double", L"MaxValue", 1.7976931348623157e308 }, { L"System.Double", L"MinValue", -1.7976931348623157e308 },
    { L"System.Double", L"Epsilon", 4.9406564584124654e-324 }, { L"System.Double", L"NaN", NAN },
    { L"System.Double", L"PositiveInfinity", INFINITY }, { L"System.Double", L"NegativeInfinity", -INFINITY },
};

struct value *static_member( const WCHAR *type, const WCHAR *name )
{
    static const struct { LONGLONG min, max; } limits[] =
    {
        { INT_MIN, INT_MAX }, { LLONG_MIN, LLONG_MAX }, { 0, 255 }, { -128, 127 }, { -32768, 32767 }, { 0, 65535 },
        { 0, 0xffffffff }, { 0, -1 },
    };
    const struct enumeration *e = find_enumeration( type );
    struct script_type *t = find_script_type( type );
    unsigned int i;

    if (t && !t->is_enum) return script_static_member( t, name );
    if (find_native_type( type ) && native_constant( find_native_type( type ), name ))
        return native_constant( find_native_type( type ), name );
    if (e)
    {
        const WCHAR *pos = e->members;
        WCHAR member[64];
        LONGLONG value = 0;
        while (next_member( &pos, member, &value )) if (same( member, name )) return new_enum( e, value );
        return NULL;
    }
    for (i = 0; i < ARRAY_SIZE(constants); i++)
        if (same( type, constants[i].type ) && same( name, constants[i].name )) return new_double( constants[i].value );
    for (i = 0; i < ARRAY_SIZE(int_types); i++)
        if (same( type, int_types[i] ) && one_of( name, L"MaxValue|MinValue" ))
            return new_number( upper( name[1] ) == 'A' ? limits[i].max : limits[i].min, i );
    if (same( type, L"System.String" ) && same( name, L"Empty" )) return new_string( L"" );
    if (same( type, L"System.Guid" ) && same( name, L"Empty" )) return new_guid( &GUID_NULL );
    if (same( type, L"System.DateTime" ))
    {
        LONGLONG now = utc_now();
        if (same( name, L"UtcNow" )) return new_date( now, D_UTC );
        now = utc_to_local( now );
        if (same( name, L"Now" )) return new_date( now, D_LOCAL );
        if (same( name, L"Today" )) return new_date( now - now % TICKS_PER_DAY, D_LOCAL );
        if (same( name, L"MinValue" )) return new_date( 0, D_UNSPECIFIED );
        if (same( name, L"MaxValue" ))
            return new_date( make_ticks( 9999, 12, 31, 23, 59, 59 ) + TICKS_PER_SECOND - 1, D_UNSPECIFIED );
    }
    if (same( type, L"System.TimeSpan" ) && same( name, L"Zero" )) return new_span( 0 );
    if (same( type, L"System.IntPtr" ) || same( type, L"System.UIntPtr" ))
    {
        if (same( name, L"Zero" )) return new_pointer( 0, same( type, L"System.UIntPtr" ) );
        if (same( name, L"Size" )) return new_int( sizeof(void *) );
    }
    if (derives_from( type, L"System.Text.Encoding" )) return encoding_member( name );
    if (same( type, L"System.IO.Path" ))
    {
        if (same( name, L"DirectorySeparatorChar" )) return new_char( '\\' );
        if (same( name, L"AltDirectorySeparatorChar" )) return new_char( '/' );
        if (same( name, L"PathSeparator" )) return new_char( ';' );
        if (same( name, L"VolumeSeparatorChar" )) return new_char( ':' );
    }
    if (same( type, L"System.Environment" ))
    {
        WCHAR buffer[256];
        DWORD size = ARRAY_SIZE(buffer);
        BOOL wow64 = FALSE;
        SYSTEM_INFO info;

        if (same( name, L"NewLine" )) return new_string( L"\r\n" );
        if (same( name, L"UserName" )) return GetUserNameW( buffer, &size ) ? new_string( buffer ) : new_string( L"" );
        if (one_of( name, L"MachineName|UserDomainName" ))
            return GetComputerNameW( buffer, &size ) ? new_string( buffer ) : new_string( L"" );
        if (same( name, L"CurrentDirectory" )) return new_string( current_directory() );
        if (same( name, L"SystemDirectory" )) return new_string( special_folder( CSIDL_SYSTEM ) );
        if (same( name, L"OSVersion" )) return os_version();
        if (same( name, L"Version" )) return new_version( L"4.0.30319.42000" );
        if (same( name, L"Is64BitProcess" )) return new_bool( sizeof(void *) == 8 );
        if (same( name, L"Is64BitOperatingSystem" ))
            return new_bool( sizeof(void *) == 8 || (IsWow64Process( GetCurrentProcess(), &wow64 ) && wow64) );
        if (same( name, L"ProcessorCount" )) { GetSystemInfo( &info ); return new_int( info.dwNumberOfProcessors ); }
        if (same( name, L"TickCount" )) return new_int( (int)GetTickCount() );
        if (same( name, L"ExitCode" )) return new_int( exit_code );
        if (same( name, L"UserInteractive" )) return new_bool( TRUE );
        if (same( name, L"CommandLine" )) return new_string( GetCommandLineW() );
        if (same( name, L"HasShutdownStarted" )) return new_bool( FALSE );
        if (same( name, L"StackTrace" )) return new_string( L"" );
    }
    if (same( type, L"System.Console" ))
    {
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (one_of( name, L"Out|Error" ))
            return new_writer( GetStdHandle( same( name, L"Out" ) ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE ) );
        if (same( name, L"In" )) return input_reader();
        if (one_of( name, L"OutputEncoding" ))
            return new_encoding( output_cp ? output_cp : GetConsoleOutputCP() ? GetConsoleOutputCP() : GetOEMCP(), FALSE );
        if (one_of( name, L"InputEncoding" )) return new_encoding( GetConsoleCP() ? GetConsoleCP() : GetOEMCP(), FALSE );
        if (one_of( name, L"WindowWidth|BufferWidth" )) return new_int( output_width() + 1 );
        if (one_of( name, L"WindowHeight|BufferHeight" ))
            return new_int( GetConsoleScreenBufferInfo( GetStdHandle( STD_OUTPUT_HANDLE ), &info ) ?
                            info.srWindow.Bottom - info.srWindow.Top + 1 : 25 );
        if (one_of( name, L"IsOutputRedirected|IsInputRedirected|IsErrorRedirected" ))
        {
            DWORD mode, id = wcsstr( name, L"Out" ) ? STD_OUTPUT_HANDLE : wcsstr( name, L"In" ) ? STD_INPUT_HANDLE :
                STD_ERROR_HANDLE;
            return new_bool( !GetConsoleMode( GetStdHandle( id ), &mode ) );
        }
        if (one_of( name, L"Title|ForegroundColor|BackgroundColor|CursorVisible" )) return new_string( L"" );
    }
    if (same( type, L"Microsoft.Win32.Registry" ))
    {
        static const struct { const WCHAR *name, *key; } keys[] =
        {
            { L"LocalMachine", L"HKEY_LOCAL_MACHINE" }, { L"CurrentUser", L"HKEY_CURRENT_USER" },
            { L"ClassesRoot", L"HKEY_CLASSES_ROOT" },
            { L"Users", L"HKEY_USERS" }, { L"CurrentConfig", L"HKEY_CURRENT_CONFIG" },
        };
        for (i = 0; i < ARRAY_SIZE(keys); i++)
            if (same( name, keys[i].name ))
            {
                struct path p = { P_REGISTRY };
                set_registry_path( &p, keys[i].key );
                return new_reg_key( &p );
            }
    }
    if (same( type, L"System.Globalization.CultureInfo" ))
    {
        WCHAR locale[LOCALE_NAME_MAX_LENGTH];
        if (same( name, L"InvariantCulture" )) return culture( L"" );
        if (one_of( name, L"CurrentCulture|CurrentUICulture|InstalledUICulture" ))
            return culture( GetUserDefaultLocaleName( locale, ARRAY_SIZE(locale) ) ? locale : L"en-US" );
    }
    if (same( type, L"System.Net.ServicePointManager" ))
    {
        if (same( name, L"SecurityProtocol" ))
            return new_enum( find_enumeration( L"System.Net.SecurityProtocolType" ), 3072 );
        return null;
    }
    if (same( type, L"System.Threading.Thread" ) && same( name, L"CurrentThread" ))
    {
        struct value *v = new_object( L"System.Threading.Thread" );
        object_set( v, L"ManagedThreadId", new_int( 1 ) );
        object_set( v, L"CurrentCulture", static_member( L"System.Globalization.CultureInfo", L"CurrentCulture" ) );
        object_set( v, L"CurrentUICulture", static_member( L"System.Globalization.CultureInfo", L"CurrentCulture" ) );
        return v;
    }
    if (same( type, L"System.Diagnostics.Stopwatch" ) && same( name, L"Frequency" ))
    {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency( &frequency );
        return new_number( frequency.QuadPart, I_INT64 );
    }
    return NULL;
}

BOOL set_static( const WCHAR *type, const WCHAR *name, struct value *value )
{
    struct script_type *t = find_script_type( type );
    if (t && !t->is_enum) return script_set_static( t, name, value );
    if (find_native_type( type ) && native_set_static( find_native_type( type ), name, value )) return TRUE;
    if (same( type, L"System.Console" ))
    {
        if (same( name, L"OutputEncoding" ) && value->type == V_OBJECT)
        {
            output_cp = value->obj->num;
            SetConsoleOutputCP( output_cp );
            return TRUE;
        }
        if (same( name, L"Title" )) { SetConsoleTitleW( to_string( value ) ); return TRUE; }
        return one_of( name, L"InputEncoding|ForegroundColor|BackgroundColor|CursorVisible|TreatControlCAsInput" );
    }
    if (same( type, L"System.Environment" ) && same( name, L"CurrentDirectory" ))
    {
        if (!SetCurrentDirectoryW( to_string( value ) )) throw_file_error( GetLastError(), to_string( value ) );
        return TRUE;
    }
    if (same( type, L"System.Environment" ) && same( name, L"ExitCode" )) { exit_code = to_int( value ); return TRUE; }
    return same( type, L"System.Net.ServicePointManager" );
}

static HKEY environment_key( struct value *target, REGSAM access )
{
    LONGLONG which = convert_to( target, L"System.EnvironmentVariableTarget" )->i;
    HKEY key;
    if (!which) return NULL;
    if (which == 1 ? RegCreateKeyExW( HKEY_CURRENT_USER, L"Environment", 0, NULL, 0, access, NULL, &key, NULL )
                   : RegOpenKeyExW( HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Control\\Session "
                                                        L"Manager\\Environment", 0, access, &key ))
        throw_method( L"System.Security.SecurityException", L"Requested registry access is not allowed." );
    return key;
}

struct value *all_environment(void)
{
    struct value *hash = new_hash( FALSE );
    WCHAR *block = GetEnvironmentStringsW(), *p;
    for (p = block; *p; p += wcslen( p ) + 1)
    {
        WCHAR *equals = wcschr( p + 1, '=' );
        if (*p != '=' && equals) hash_set( hash, new_string_len( p, equals - p ), new_string( equals + 1 ) );
    }
    FreeEnvironmentStringsW( block );
    return hash;
}

static struct value *environment_call( const WCHAR *name, struct value **args, unsigned int argc )
{
    WCHAR *a = argc ? to_string( args[0] ) : NULL;
    HKEY key;

    if (same( name, L"GetFolderPath" ) && argc)
        return new_string( special_folder( convert_to( args[0], L"System.Environment+SpecialFolder" )->i ) );
    if (same( name, L"GetEnvironmentVariable" ) && argc)
    {
        struct value *v;
        if (argc < 2 || !(key = environment_key( args[1], KEY_READ ))) return new_string( get_env( a ) );
        v = query_value( key, a, TRUE, NULL );
        RegCloseKey( key );
        return v ? v : null;
    }
    if (same( name, L"SetEnvironmentVariable" ) && argc > 1)
    {
        WCHAR *value = to_string( args[1] );
        if (argc < 3 || !(key = environment_key( args[2], KEY_WRITE ))) SetEnvironmentVariableW( a, *value ? value : NULL );
        else
        {
            if (*value)
                RegSetValueExW( key, a, 0, wcschr( value, '%' ) ? REG_EXPAND_SZ : REG_SZ, (BYTE *)value,
                                (wcslen( value ) + 1) * sizeof(WCHAR) );
            else RegDeleteValueW( key, a );
            RegCloseKey( key );
        }
        return &empty_value;
    }
    if (same( name, L"GetEnvironmentVariables" )) return all_environment();
    if (same( name, L"ExpandEnvironmentVariables" ) && argc)
    {
        DWORD size = ExpandEnvironmentStringsW( a, NULL, 0 );
        WCHAR *r = alloc_text( size );
        ExpandEnvironmentStringsW( a, r, size );
        return string_value( r );
    }
    if (same( name, L"Exit" ))
    {
        host_flush_tables();
        ExitProcess( argc ? to_int( args[0] ) : 0 );
    }
    if (same( name, L"GetLogicalDrives" ))
    {
        struct value *r = new_array();
        DWORD drives = GetLogicalDrives(), i;
        for (i = 0; i < 26; i++) if (drives & (1 << i)) array_add( r, new_string( format( L"%c:\\", 'A' + i ) ) );
        return r;
    }
    if (same( name, L"GetCommandLineArgs" ))
    {
        struct value *r = new_array();
        int count, i;
        WCHAR **list = CommandLineToArgvW( GetCommandLineW(), &count );
        for (i = 0; i < count; i++) array_add( r, new_string( list[i] ) );
        return r;
    }
    return NULL;
}

static struct value *path_call( const WCHAR *name, struct value **args, unsigned int argc )
{
    WCHAR *a = argc && args[0]->type != V_NULL ? to_string( args[0] ) : NULL, buffer[MAX_PATH];
    unsigned int i;

    if (same( name, L"Combine" ) && argc)
    {
        struct value *list = argc == 1 && args[0]->type == V_ARRAY ? args[0] : NULL;
        struct text t = { NULL };
        for (i = 0; i < (list ? list->count : argc); i++)
        {
            struct value *v = list ? item( list, i ) : args[i];
            WCHAR *part = to_string( v );
            if (v->type == V_NULL)
                throw_method( L"System.ArgumentNullException", L"Value cannot be null.\r\nParameter name: path%u", i + 1 );
            if (*part == '\\' || *part == '/' || (*part && part[1] == ':')) t.len = 0;
            else if (*part && t.len && !wcschr( L"\\/:", t.s[t.len - 1] )) text_char( &t, '\\' );
            text_add( &t, part );
        }
        return new_string( text_get( &t ) );
    }
    if (same( name, L"GetTempPath" )) { GetTempPathW( MAX_PATH, buffer ); return new_string( buffer ); }
    if (same( name, L"GetTempFileName" ))
    {
        WCHAR file[MAX_PATH];
        GetTempPathW( MAX_PATH, buffer );
        if (!GetTempFileNameW( buffer, L"tmp", 0, file )) throw_file_error( GetLastError(), buffer );
        return new_string( file );
    }
    if (same( name, L"GetRandomFileName" ))
    {
        for (i = 0; i < 12; i++)
        {
            unsigned int r;
            rand_s( &r );
            buffer[i] = L"abcdefghijklmnopqrstuvwxyz012345"[r & 31];
        }
        buffer[8] = '.';
        return new_string_len( buffer, 12 );
    }
    if (one_of( name, L"GetInvalidFileNameChars|GetInvalidPathChars" ))
    {
        static const WCHAR chars[] = L"\"<>|:*?\\/";
        struct value *r = new_array();
        for (i = 0; i < (wcsstr( name, L"File" ) ? 9 : 4); i++) array_add( r, new_char( chars[i] ) );
        for (i = 0; i < 32; i++) array_add( r, new_char( i ) );
        return r;
    }
    if (!argc) return NULL;
    if (!a) return one_of( name, L"HasExtension|IsPathRooted" ) ? new_bool( FALSE ) : null;
    if (same( name, L"GetFileName" ))
    {
        WCHAR *p = a + wcslen( a );
        while (p > a && !wcschr( L"\\/:", p[-1] )) p--;
        return new_string( p );
    }
    if (same( name, L"GetFileNameWithoutExtension" ))
    {
        WCHAR *p = a + wcslen( a ), *dot;
        while (p > a && !wcschr( L"\\/:", p[-1] )) p--;
        dot = wcsrchr( p, '.' );
        return new_string_len( p, dot ? dot - p : wcslen( p ) );
    }
    if (same( name, L"GetExtension" )) return new_string( path_extension( a ) );
    if (same( name, L"HasExtension" )) return new_bool( *path_extension( a ) != 0 );
    if (same( name, L"GetDirectoryName" ))
    {
        WCHAR *p = a + wcslen( a ), *q;
        while (p > a && !wcschr( L"\\/", p[-1] )) p--;
        if (p == a) return a[0] && a[1] == ':' && !a[2] ? null : new_string( L"" );
        if (p == a + 3 && a[1] == ':' && !*p) return null;
        for (; p > a + 1 && wcschr( L"\\/", p[-1] ) && p[-2] != ':'; p--) ;
        p = xstrndup( a, p - a );
        for (q = p; *q; q++) if (*q == '/') *q = '\\';
        return new_string( p );
    }
    if (same( name, L"GetFullPath" )) return new_string( full_path( a ) );
    if (same( name, L"IsPathRooted" )) return new_bool( *a == '\\' || *a == '/' || (*a && a[1] == ':') );
    if (same( name, L"GetPathRoot" ))
    {
        if (*a && a[1] == ':') return new_string_len( a, a[2] == '\\' || a[2] == '/' ? 3 : 2 );
        return new_string( *a == '\\' || *a == '/' ? L"\\" : L"" );
    }
    if (same( name, L"ChangeExtension" ) && argc > 1)
    {
        WCHAR *e = to_string( args[1] );
        const WCHAR *old = wcsrchr( path_name( a ), '.' ) ? wcsrchr( a, '.' ) : a + wcslen( a );
        if (args[1]->type == V_NULL) return new_string_len( a, old - a );
        return new_string( format( *e == '.' ? L"%.*s%s" : L"%.*s.%s", (int)(old - a), a, e ) );
    }
    return NULL;
}

static struct encoding encoding_arg( struct value **args, unsigned int argc, unsigned int i )
{
    struct encoding utf8 = { CP_UTF8, FALSE };
    return argc > i ? parse_encoding( args[i], CP_UTF8 ) : utf8;
}

static struct value *file_call( const WCHAR *name, struct value **args, unsigned int argc, BOOL directory )
{
    WCHAR *path, *text;
    DWORD attr, size;
    struct encoding encoding;

    if (same( name, L"GetCurrentDirectory" )) return new_string( current_directory() );
    if (!argc) return NULL;
    if (args[0]->type == V_NULL || !*to_string( args[0] ))
    {
        if (same( name, L"Exists" )) return new_bool( FALSE );
        throw_method( L"System.ArgumentNullException", L"Value cannot be null.\r\nParameter name: path" );
    }
    path = full_path( to_string( args[0] ) );
    attr = GetFileAttributesW( path );
    if (same( name, L"Exists" ))
        return new_bool( attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY) == !directory );
    if (directory)
    {
        if (same( name, L"CreateDirectory" ))
        {
            int error = SHCreateDirectoryExW( NULL, path, NULL );
            if (error && error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) throw_file_error( error, path );
            return new_file( path, to_string( args[0] ), NULL );
        }
        if (same( name, L"Delete" ))
        {
            if (argc > 1 && to_bool( args[1] ) && attr != INVALID_FILE_ATTRIBUTES) delete_tree( path, FALSE );
            else if (!RemoveDirectoryW( path ))
                throw_file_error( GetLastError() == ERROR_FILE_NOT_FOUND ? ERROR_PATH_NOT_FOUND : GetLastError(), path );
            return &empty_value;
        }
        if (same( name, L"SetCurrentDirectory" ))
        {
            if (!SetCurrentDirectoryW( path )) throw_file_error( GetLastError(), path );
            return &empty_value;
        }
        if (same( name, L"GetParent" ))
            return *path_parent( path ) ? new_file( path_parent( path ), path_parent( path ), NULL ) : null;
        if (one_of( name, L"GetFiles|GetDirectories|GetFileSystemEntries|EnumerateFiles|EnumerateDirectories" ))
        {
            struct value *r = list_directory( path, argc > 1 ? to_string( args[1] ) : L"*", argc > 2 &&
                                              !one_of( to_string( args[2] ), L"TopDirectoryOnly|0" ),
                                              wcsstr( name, L"Dir" ) ? 2 : wcsstr( name, L"Entries" ) ? 3 : 1 ),
                                                  *paths = new_array();
            unsigned int i;
            WCHAR *given = to_string( args[0] );
            if (attr == INVALID_FILE_ATTRIBUTES) throw_file_error( ERROR_PATH_NOT_FOUND, path );
            for (i = 0; i < r->count; i++)  /* with the directory as it was given */
            {
                struct file_data *file = item( r, i )->obj->data;
                array_add( paths, new_string( join_path( given, file->path + wcslen( path ) ) ) );
            }
            paths->class_name = L"System.String";
            return paths;
        }
    }
    else
    {
        if (one_of( name, L"ReadAllText|ReadAllLines|ReadLines|ReadAllBytes" ))
        {
            char *data = read_file( path, &size );
            if (!data) throw_file_error( GetLastError(), path );
            if (same( name, L"ReadAllBytes" )) return new_bytes( data, size );
            text = decode_text( data, size, encoding_arg( args, argc, 1 ).cp );
            if (same( name, L"ReadAllText" )) return new_string( text );
            {
                struct array_sink sink = { { array_sink_write }, new_array() };
                emit_lines( &sink.sink, text );
                sink.array->class_name = L"System.String";
                return sink.array;
            }
        }
        if (one_of( name, L"WriteAllText|AppendAllText|WriteAllLines|AppendAllLines" ) && argc > 1)
        {
            struct text t = { NULL };
            unsigned int i;
            encoding = encoding_arg( args, argc, 2 );
            if (wcsstr( name, L"Lines" ))
                for (i = 0; i < list_count( args[1] ); i++)
                {
                    text_add( &t, to_string( list_item( args[1], i ) ) );
                    text_add( &t, L"\r\n" );
                }
            else text_add( &t, to_string( args[1] ) );
            if (!write_text( path, text_get( &t ), t.len, encoding, starts_with( name, L"Append" ) ))
                throw_file_error( GetLastError(), path );
            return &empty_value;
        }
        if (same( name, L"WriteAllBytes" ) && argc > 1)
        {
            struct value *b = convert_to( args[1], L"System.Byte[]" );
            if (!write_file( path, b->bytes, b->count, FALSE )) throw_file_error( GetLastError(), path );
            return &empty_value;
        }
        if (same( name, L"Delete" ))
        {
            if (!DeleteFileW( path ) && GetLastError() != ERROR_FILE_NOT_FOUND) throw_file_error( GetLastError(), path );
            return &empty_value;
        }
        if (same( name, L"Copy" ) && argc > 1)
        {
            WCHAR *to = full_path( to_string( args[1] ) );
            if (!CopyFileW( path, to, !(argc > 2 && to_bool( args[2] )) ))
            {
                DWORD error = GetLastError();
                if (error == ERROR_FILE_EXISTS)
                    throw_method( L"System.IO.IOException", L"The file '%s' already exists.", to );
                throw_file_error( error, path );
            }
            return &empty_value;
        }
        if (same( name, L"Create" ) || same( name, L"CreateText" ))
        {
            if (!write_file( path, "", 0, FALSE )) throw_file_error( GetLastError(), path );
            return new_file( path, path, NULL );
        }
    }
    if (same( name, L"Move" ) && argc > 1)
    {
        WCHAR *to = full_path( to_string( args[1] ) );
        if (!MoveFileExW( path, to, MOVEFILE_COPY_ALLOWED )) throw_file_error( GetLastError(), path );
        return &empty_value;
    }
    if (same( name, L"GetAttributes" ))
    {
        if (attr == INVALID_FILE_ATTRIBUTES) throw_file_error( ERROR_FILE_NOT_FOUND, path );
        return new_enum( find_enumeration( L"System.IO.FileAttributes" ), attr );
    }
    if (same( name, L"SetAttributes" ) && argc > 1)
    {
        if (!SetFileAttributesW( path, convert_to( args[1], L"System.IO.FileAttributes" )->i ))
            throw_file_error( GetLastError(), path );
        return &empty_value;
    }
    if (one_of( name, L"GetLastWriteTime|GetCreationTime|GetLastAccessTime|GetLastWriteTimeUtc|GetCreationTimeUtc|"
                      L"GetLastAccessTimeUtc" ))
        return file_get( new_file( path, path, NULL ), name + 3 );
    return NULL;
}

static struct value *math_call( const WCHAR *name, struct value **args, unsigned int argc )
{
    static const struct { const WCHAR *name; double (__cdecl *func)( double ); } functions[] =
    {
        { L"Sqrt", sqrt }, { L"Exp", exp }, { L"Sin", sin }, { L"Cos", cos }, { L"Tan", tan }, { L"Asin", asin },
        { L"Acos", acos },
        { L"Atan", atan }, { L"Sinh", sinh }, { L"Cosh", cosh }, { L"Tanh", tanh }, { L"Log10", log10 },
    };
    struct value *a, *b;
    unsigned int i;

    if (!argc) return NULL;
    a = to_number( args[0] );
    b = argc > 1 ? to_number( args[1] ) : NULL;
    for (i = 0; i < ARRAY_SIZE(functions); i++)
        if (same( name, functions[i].name )) return new_double( functions[i].func( to_double( a ) ) );
    if (same( name, L"Pow" ) && b) return new_double( pow( to_double( a ), to_double( b ) ) );
    if (same( name, L"Atan2" ) && b) return new_double( atan2( to_double( a ), to_double( b ) ) );
    if (same( name, L"Log" ))
        return new_double( b ? log( to_double( a ) ) / log( to_double( b ) ) : log( to_double( a ) ) );
    if (same( name, L"Abs" ))
        return a->type == V_INT ? new_number( a->i < 0 ? -a->i : a->i, a->kind ) : new_double( fabs( a->d ) );
    if (same( name, L"Sign" )) return new_int( to_double( a ) < 0 ? -1 : to_double( a ) > 0 );
    if (one_of( name, L"Max|Min" ) && b)
    {
        BOOL first = to_double( a ) >= to_double( b );
        struct value *r = first == same( name, L"Max" ) ? a : b;
        if (a->type == V_DOUBLE || b->type == V_DOUBLE) return new_double( to_double( r ) );
        return number_result( r->i, a->kind, b->kind );
    }
    if (same( name, L"DivRem" ) && b) return arithmetic( OP_DIV, a, b );
    if (one_of( name, L"Floor|Ceiling|Truncate|Round" ))
    {
        double d = to_double( a ), r;
        LONGLONG digits = b && !b->enumeration ? to_int( b ) : 0;
        struct value *mode = argc > 1 ? args[argc - 1] : NULL, *ret;
        if (same( name, L"Floor" )) r = floor( d );
        else if (same( name, L"Ceiling" )) r = ceil( d );
        else if (same( name, L"Truncate" )) r = trunc( d );
        else
        {
            double scale = pow( 10, digits ), scaled = d * scale;
            BOOL away = mode && (mode->type == V_STRING ? same( mode->s, L"AwayFromZero" ) : mode->enumeration &&
                                 mode->i == 1);
            /* the digits count, not the binary remainder behind them */
            if (fabs( scaled ) < 1e15 && fabs( fabs( scaled - trunc( scaled ) ) - 0.5 ) < fabs( scaled ) * 1e-15 + 1e-300)
                scaled = trunc( scaled ) + (d < 0 ? -0.5 : 0.5);
            r = away ? (d < 0 ? ceil( scaled - 0.5 ) : floor( scaled + 0.5 )) : rint( scaled );
            r = fabs( scaled ) < 1e15 ? r / scale : d;
        }
        ret = new_double( r );
        if (a->type == V_DOUBLE) ret->kind = a->kind;
        return ret;
    }
    return NULL;
}

struct value *from_base64( const WCHAR *s )
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 0, digits = 0;
    BYTE *out = xalloc_data( wcslen( s ) + 4 );
    unsigned int acc = 0, bits = 0;

    for (; *s; s++)
    {
        const char *p;
        if (iswspace( *s ) || *s == '=') continue;
        if (*s > 127 || !(p = strchr( table, (char)*s ))) return NULL;
        acc = (acc << 6) | (p - table);
        bits += 6;
        digits++;
        if (bits >= 8) { bits -= 8; out[n++] = (acc >> bits) & 0xff; }
    }
    return digits % 4 == 1 ? NULL : new_bytes( out, n );
}

WCHAR *to_base64( const BYTE *b, size_t count, BOOL lines )
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    struct text t = { NULL };
    size_t i;
    for (i = 0; i < count; i += 3)
    {
        unsigned int n = b[i] << 16 | (i + 1 < count ? b[i + 1] << 8 : 0) | (i + 2 < count ? b[i + 2] : 0);
        if (lines && i && !(i % 57)) text_add( &t, L"\r\n" );
        text_char( &t, table[n >> 18] );
        text_char( &t, table[(n >> 12) & 63] );
        text_char( &t, i + 1 < count ? table[(n >> 6) & 63] : '=' );
        text_char( &t, i + 2 < count ? table[n & 63] : '=' );
    }
    return text_get( &t );
}

static struct value *convert_call( const WCHAR *name, struct value **args, unsigned int argc )
{
    static const struct { const WCHAR *name, *type; } targets[] =
    {
        { L"ToInt32", L"System.Int32" }, { L"ToInt64", L"System.Int64" }, { L"ToByte", L"System.Byte" },
        { L"ToInt16", L"System.Int16" },
        { L"ToUInt32", L"System.UInt32" }, { L"ToUInt64", L"System.UInt64" }, { L"ToUInt16", L"System.UInt16" },
        { L"ToDouble", L"System.Double" },
        { L"ToDecimal", L"System.Decimal" }, { L"ToSingle", L"System.Single" }, { L"ToBoolean", L"System.Boolean" },
        { L"ToChar", L"System.Char" },
        { L"ToDateTime", L"System.DateTime" }, { L"ToString", L"System.String" }, { L"ToSByte", L"System.SByte" },
    };
    unsigned int i;
    struct value *b;

    if (!argc) return NULL;
    if (same( name, L"FromBase64String" ))
    {
        if (!(b = from_base64( to_string( args[0] ) )))
            throw_method( L"System.FormatException", L"The input is not a valid Base-64 string as it contains a "
                                                     L"non-base 64 character, more than two padding characters, or an "
                                                     L"illegal character among the padding characters. " );
        return b;
    }
    if (same( name, L"ToBase64String" ))
    {
        b = convert_to( args[0], L"System.Byte[]" );
        return string_value( to_base64( b->bytes, b->count,
                                        argc > 1 && same( to_string( args[1] ), L"InsertLineBreaks" ) ) );
    }
    if (same( name, L"ChangeType" ) && argc > 1)
        return convert_to( args[0], args[1]->type == V_TYPE ? args[1]->s : resolve_type( to_string( args[1] ) ) );
    for (i = 0; i < ARRAY_SIZE(targets); i++)
    {
        if (!same( name, targets[i].name )) continue;
        if (argc > 1 && args[1]->type == V_INT && wcsstr( targets[i].type, L"Int" ) &&
            args[0]->type == V_STRING)  /* with a base */
        {
            WCHAR *end, *s = args[0]->s;
            ULONGLONG n;
            if (args[1]->i == 16 && s[0] == '0' && lower( s[1] ) == 'x') s += 2;
            n = wcstoull( s, &end, args[1]->i );
            if (*end || end == s) throw_method( L"System.FormatException", L"Could not find any recognizable digits." );
            return convert_int( new_number( same( name, L"ToInt32" ) ? (int)n : n, I_INT64 ), targets[i].type[7] == 'U' ?
                                i == 4 ? I_UINT32 : I_UINT64 :
                                i == 0 ? I_INT32 : i == 3 ? I_INT16 : I_INT64 );
        }
        if (same( name, L"ToByte" ) && argc > 1)
            return convert_int( new_int( wcstoul( to_string( args[0] ), NULL, to_int( args[1] ) ) ), I_BYTE );
        if (same( name, L"ToString" ) && argc > 1 && args[1]->type == V_INT)
        {
            WCHAR buffer[70];
            LONGLONG n = to_int( args[0] ), base = args[1]->i;
            if (base != 2 && base != 8 && base != 10 && base != 16)
                throw_method( L"System.ArgumentException", L"Invalid Base." );
            if (args[0]->type == V_INT && args[0]->kind != I_INT64 && n < 0 && base != 10) n = (unsigned int)n;
            _i64tow( n, buffer, base );
            return new_string( buffer );
        }
        return convert_to( args[0], targets[i].type );
    }
    return NULL;
}

/* starts what a ProcessStartInfo describes: through the shell, or with UseShellExecute off directly, with the standard
 * streams it asks for as StandardOutput, StandardError and StandardInput */
static struct value *start_process( struct value *info )
{
    SHELLEXECUTEINFOW ex = { .cbSize = sizeof(ex), .nShow = SW_SHOWNORMAL };
    BOOL hidden = same( to_string( member_of( info, L"WindowStyle" ) ), L"Hidden" );
    struct value *v;

    ex.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    ex.lpFile = to_string( member_of( info, L"FileName" ) );
    ex.lpParameters = to_string( member_of( info, L"Arguments" ) );
    if (to_bool( member_of( info, L"WorkingDirectory" ) ))
        ex.lpDirectory = to_string( member_of( info, L"WorkingDirectory" ) );
    if (to_bool( member_of( info, L"Verb" ) ) && !same( to_string( member_of( info, L"Verb" ) ), L"RunAs" ))
        ex.lpVerb = to_string( member_of( info, L"Verb" ) );
    if (hidden) ex.nShow = SW_HIDE;
    host_flush_tables();
    if (!to_bool( member_of( info, L"UseShellExecute" ) ))
    {
        static const struct { const WCHAR *flag, *name; DWORD id; } streams[] =
        {
            { L"RedirectStandardInput", L"StandardInput", STD_INPUT_HANDLE },
            { L"RedirectStandardOutput", L"StandardOutput", STD_OUTPUT_HANDLE },
            { L"RedirectStandardError", L"StandardError", STD_ERROR_HANDLE },
        };
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        STARTUPINFOW si = { .cb = sizeof(si) };
        HANDLE ours[3] = { NULL }, theirs[3], read_end, write_end;
        WCHAR *path = find_program( ex.lpFile );
        PROCESS_INFORMATION pi;
        DWORD error;
        BOOL ok;
        int i;

        for (i = 0; i < 3; i++)
        {
            theirs[i] = GetStdHandle( streams[i].id );
            if (!to_bool( member_of( info, streams[i].flag ) )) continue;
            if (!CreatePipe( &read_end, &write_end, &sa, 1 << 20 )) continue;
            ours[i] = i ? read_end : write_end;
            theirs[i] = i ? write_end : read_end;
            SetHandleInformation( ours[i], HANDLE_FLAG_INHERIT, 0 );
        }
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = ex.nShow;
        si.hStdInput = theirs[0];
        si.hStdOutput = theirs[1];
        si.hStdError = theirs[2];
        ok = CreateProcessW( NULL, format( L"\"%s\" %s", path ? path : ex.lpFile, ex.lpParameters ), NULL, NULL, TRUE,
                             to_bool( member_of( info, L"CreateNoWindow" ) ) ? CREATE_NO_WINDOW : 0, NULL,
                             ex.lpDirectory, &si, &pi );
        error = GetLastError();
        for (i = 0; i < 3; i++) if (ours[i]) CloseHandle( theirs[i] );
        if (!ok)
        {
            for (i = 0; i < 3; i++) if (ours[i]) CloseHandle( ours[i] );
            throw_method( L"System.ComponentModel.Win32Exception", L"%s", system_message( error ) );
        }
        CloseHandle( pi.hThread );
        v = new_process( pi.dwProcessId, path_name( ex.lpFile ), pi.hProcess, 0 );
        for (i = 0; i < 3; i++)
            if (ours[i]) object_set( v, streams[i].name, i ? new_reader( ours[i] ) : new_writer( ours[i] ) );
        return v;
    }
    if (!ShellExecuteExW( &ex ))
        throw_method( L"System.ComponentModel.Win32Exception", L"%s", system_message( GetLastError() ) );
    return new_process( ex.hProcess ? GetProcessId( ex.hProcess ) : 0, path_name( ex.lpFile ), ex.hProcess, 0 );
}

struct value *static_call( const WCHAR *type, const WCHAR *name, struct value **args, unsigned int argc )
{
    WCHAR *a = argc ? to_string( args[0] ) : NULL;
    struct script_type *t = find_script_type( type );
    const struct enumeration *e;
    unsigned int i;

    if (t && !t->is_enum) return script_static_call( t, name, args, argc );
    if (find_native_type( type )) return native_static_call( find_native_type( type ), name, args, argc );
    if (same( type, L"System.IO.Path" )) return path_call( name, args, argc );
    if (starts_with( type, L"System.IO.Compression." )) return archive_static_call( type, name, args, argc );
    if (same( type, L"System.IO.File" )) return file_call( name, args, argc, FALSE );
    if (same( type, L"System.IO.Directory" )) return file_call( name, args, argc, TRUE );
    if (same( type, L"System.Environment" )) return environment_call( name, args, argc );
    if (same( type, L"System.Math" )) return math_call( name, args, argc );
    if (same( type, L"System.Convert" )) return convert_call( name, args, argc );
    if (same( type, L"System.Guid" ))
    {
        GUID guid;
        if (same( name, L"NewGuid" )) { CoCreateGuid( &guid ); return new_guid( &guid ); }
        if (same( name, L"Parse" ) && argc) return convert_to( args[0], type );
    }
    if (same( type, L"System.String" ))
    {
        if (same( name, L"IsNullOrEmpty" )) return new_bool( !argc || !*a );
        if (same( name, L"IsNullOrWhiteSpace" )) return new_bool( !argc || !*trimmed( a, a + wcslen( a ) ) );
        if (same( name, L"Join" ) && argc > 1)
        {
            struct value *list = args[1];
            if (argc > 2) { list = new_array(); for (i = 1; i < argc; i++) array_add( list, args[i] ); }
            return string_value( join_values( list, a ) );
        }
        if (same( name, L"Concat" ))
        {
            struct text t = { NULL };
            for (i = 0; i < argc; i++)
                text_add( &t, args[i]->type == V_ARRAY ? join_values( args[i], L"" ) : to_string( args[i] ) );
            return new_string( text_get( &t ) );
        }
        if (same( name, L"Format" ) && argc)
        {
            struct value *list = new_array();
            if (argc == 2 && args[1]->type == V_ARRAY) list = args[1];
            else for (i = 1; i < argc; i++) array_add( list, args[i] );
            return string_value( format_string( a, list ) );
        }
        if (same( name, L"Compare" ) && argc > 1)
            return new_int( collate_text( a, to_string( args[1] ), argc > 2 && ignores_case( args[2] ) ) );
        if (same( name, L"Equals" ) && argc > 1)
            return new_bool( !compare_text( a, to_string( args[1] ), argc > 2 && ignores_case( args[2] ) ) );
        if (same( name, L"Copy" ) && argc) return new_string( a );
    }
    if (one_of( name, L"Parse|TryParse" ) && argc && !find_enumeration( type ) &&
        (same( type, L"System.Version" ) || (derives_from( type, L"System.ValueType" ) && !same( type, L"System.Enum" ))))
    {
        BOOL try_it = same( name, L"TryParse" ), valid = *trimmed( a, a + wcslen( a ) ) != 0;
        struct value *v = NULL, *ref = args[argc - 1];

        if (same( type, L"System.Boolean" )) valid = one_of( trimmed( a, a + wcslen( a ) ), L"true|false" );
        if (valid && same( type, L"System.Boolean" )) v = new_bool( same( trimmed( a, a + wcslen( a ) ), L"true" ) );
        else if (valid) v = convert_quietly( new_string( a ), type );
        if (!try_it)
        {
            if (v) return v;
            if (valid && as_number( new_string( a ) ))
                throw_method( L"System.OverflowException", L"Value was either too large or too small for an %s.",
                              short_type( type ) );
            throw_method( L"System.FormatException", same( type, L"System.Boolean" ) ?
                          L"String was not recognized as a valid Boolean." : L"Input string was not in a correct format." );
        }
        if (argc > 1 && ref->type == V_OBJECT && same( ref->class_name, L"System.Management.Automation.PSReference" ))
            set_member( ref, L"Value", v ? v : same( type, L"System.Version" ) ? null : new_net_object( type, NULL, 0 ) );
        return new_bool( v != NULL );
    }
    if (same( type, L"System.Char" ) && argc)
    {
        WCHAR c = args[0]->type == V_CHAR ? args[0]->i : *a;
        if (same( name, L"IsDigit" ) || same( name, L"IsNumber" )) return new_bool( iswdigit( c ) );
        if (same( name, L"IsLetter" )) return new_bool( iswalpha( c ) );
        if (same( name, L"IsLetterOrDigit" )) return new_bool( iswalnum( c ) );
        if (same( name, L"IsWhiteSpace" )) return new_bool( iswspace( c ) );
        if (same( name, L"IsUpper" )) return new_bool( iswupper( c ) );
        if (same( name, L"IsLower" )) return new_bool( iswlower( c ) );
        if (same( name, L"IsPunctuation" )) return new_bool( iswpunct( c ) );
        if (same( name, L"ToUpper" )) return new_char( upper( c ) );
        if (same( name, L"ToLower" )) return new_char( lower( c ) );
        if (same( name, L"ConvertFromUtf32" )) return convert_to( new_char( to_int( args[0] ) ), L"System.String" );
    }
    if (same( type, L"System.DateTime" ))
    {
        struct value *v;
        if (same( name, L"ParseExact" ) && argc > 1)
        {
            /* the digits of the format's fields, in order */
            WCHAR *fmt = to_string( args[1] ), *s = a;
            int field[6] = { 1, 1, 1, 0, 0, 0 };
            BOOL pm = FALSE;
            while (*fmt)
            {
                static const WCHAR letters[] = L"yMdHms";
                const WCHAR *at = wcschr( letters, *fmt == 'h' ? 'H' : *fmt );
                const WCHAR *p = s;
                WCHAR c = *fmt;
                int n = 0;
                if (c == '\'' ) { fmt++; continue; }
                while (fmt[n] == c) n++;
                if (at && n <= 4)
                {
                    if (c == 'M' && n > 2)
                    {
                        for (i = 0; i < 12; i++)
                            if (!wcsnicmp( s, month_names[i], n == 3 ? 3 : wcslen( month_names[i] ) )) break;
                        if (i == 12) goto bad_date;
                        field[1] = i + 1;
                        s += n == 3 ? 3 : wcslen( month_names[i] );
                    }
                    else
                    {
                        if (!parse_int( &p, n, max( n, 2 ), &field[at - letters] )) goto bad_date;
                        s = (WCHAR *)p;
                    }
                }
                else if (c == 't') { pm = upper( *s ) == 'P'; s += n; }
                else { if (wcsncmp( fmt, s, n )) goto bad_date; s += n; }
                fmt += n;
            }
            if (*s) goto bad_date;
            if (field[0] < 100) field[0] += 2000;
            if (pm && field[3] < 12) field[3] += 12;
            if (field[1] < 1 || field[1] > 12 || field[2] < 1 || field[2] > days_in_month( field[0], field[1] ) ||
                field[3] > 23)
                goto bad_date;
            return new_date( make_ticks( field[0], field[1], field[2], field[3], field[4], field[5] ), D_UNSPECIFIED );
        bad_date:
            throw_method( L"System.FormatException", L"String was not recognized as a valid DateTime." );
        }
        if (same( name, L"DaysInMonth" ) && argc > 1)
            return new_int( days_in_month( to_int( args[0] ), to_int( args[1] ) ) );
        if (same( name, L"IsLeapYear" ) && argc) return new_bool( days_in_month( to_int( args[0] ), 2 ) == 29 );
        if (one_of( name, L"FromFileTime|FromFileTimeUtc" ) && argc)
        {
            v = new_date( to_int( args[0] ) + FILETIME_EPOCH, D_UTC );
            return same( name, L"FromFileTime" ) ? new_date( utc_to_local( v->i ), D_LOCAL ) : v;
        }
    }
    if (same( type, L"System.TimeSpan" ) && argc && starts_with( name, L"From" ))
    {
        static const struct { const WCHAR *name; LONGLONG unit; } units[] =
        {
            { L"FromDays", TICKS_PER_DAY }, { L"FromHours", TICKS_PER_SECOND * 3600 },
            { L"FromMinutes", TICKS_PER_SECOND * 60 },
            { L"FromSeconds", TICKS_PER_SECOND }, { L"FromMilliseconds", TICKS_PER_SECOND / 1000 }, { L"FromTicks", 1 },
        };
        for (i = 0; i < ARRAY_SIZE(units); i++)
            if (same( name, units[i].name )) return new_span( llround( to_double( args[0] ) * units[i].unit ) );
    }
    if (same( type, L"System.Text.RegularExpressions.Regex" ) && argc)
    {
        if (same( name, L"Escape" ))
        {
            struct text t = { NULL };
            for (; *a; a++)
            {
                if (wcschr( L"\\*+?|{[()^$.# ", *a )) text_char( &t, '\\' );
                text_char( &t, *a == '\n' ? (text_char( &t, '\\' ), 'n') : *a == '\r' ? (text_char( &t, '\\' ), 'r') :
                           *a == '\t' ? (text_char( &t, '\\' ), 't') : *a );
            }
            return new_string( text_get( &t ) );
        }
        if (same( name, L"Unescape" ))
        {
            struct text t = { NULL };
            for (; *a; a++) { if (*a == '\\' && a[1]) a++; text_char( &t, *a ); }
            return new_string( text_get( &t ) );
        }
        if (argc > 1)
        {
            unsigned int fixed = same( name, L"Replace" ) ? 3 : 2;
            int options = argc > fixed ? convert_to( args[fixed], L"System.Text.RegularExpressions.RegexOptions" )->i : 0;
            struct value *rest[2] = { args[0], argc > 2 ? args[2] : NULL };
            return regex_method( regex_compile( to_string( args[1] ), options ), name, rest, fixed - 1 );
        }
    }
    if (derives_from( type, L"System.Text.Encoding" ) && same( name, L"GetEncoding" ) && argc)
    {
        static const struct { const WCHAR *name; UINT cp; } names[] =
        {
            { L"utf-8", CP_UTF8 }, { L"utf8", CP_UTF8 }, { L"unicode", 1200 }, { L"utf-16", 1200 },
            { L"us-ascii", 20127 }, { L"ascii", 20127 },
            { L"iso-8859-1", 28591 }, { L"latin1", 28591 }, { L"windows-1252", 1252 }, { L"ibm437", 437 },
            { L"shift_jis", 932 }, { L"gb2312", 936 },
        };
        if (as_number( args[0] )) return new_encoding( to_int( args[0] ) ? to_int( args[0] ) : GetACP(), FALSE );
        for (i = 0; i < ARRAY_SIZE(names); i++) if (same( a, names[i].name )) return new_encoding( names[i].cp, FALSE );
        throw_method( L"System.ArgumentException", L"'%s' is not a supported encoding name.\r\nParameter name: name", a );
    }
    if (same( type, L"System.Diagnostics.Process" ))
    {
        if (same( name, L"Start" ) && argc)
        {
            struct value *info = args[0];
            if (info->type != V_OBJECT)
            {
                info = new_object( L"System.Diagnostics.ProcessStartInfo" );
                object_set( info, L"FileName", new_string( a ) );
                object_set( info, L"Arguments", argc > 1 ? new_string( to_string( args[1] ) ) : new_string( L"" ) );
            }
            return start_process( info );
        }
        if (one_of( name, L"GetProcesses|GetProcessesByName|GetProcessById|GetCurrentProcess" ))
        {
            struct value *all = list_processes( FALSE ), *r = new_array();
            for (i = 0; i < all->count; i++)
            {
                struct value *p = item( all, i );
                if (same( name, L"GetProcessesByName" ) && !same( to_string( process_get( p, L"Name" ) ), a )) continue;
                if (same( name, L"GetProcessById" ) && p->obj->num != to_int( args[0] )) continue;
                if (same( name, L"GetCurrentProcess" ) && p->obj->num != GetCurrentProcessId()) continue;
                array_add( r, p );
            }
            if (same( name, L"GetCurrentProcess" )) return unwrap( r );
            if (same( name, L"GetProcessById" ) && !r->count)
                throw_method( L"System.ArgumentException", L"Process with an Id of %s is not running.", a );
            return same( name, L"GetProcessById" ) ? unwrap( r ) : r;
        }
    }
    if (same( type, L"System.Diagnostics.FileVersionInfo" ) && same( name, L"GetVersionInfo" ) && argc)
    {
        if (GetFileAttributesW( a ) == INVALID_FILE_ATTRIBUTES)
            throw_method( L"System.IO.FileNotFoundException", L"%s", a );
        return file_version_info( full_path( a ) );
    }
    if (same( type, L"System.Diagnostics.Stopwatch" ) && one_of( name, L"StartNew|GetTimestamp" ))
    {
        struct value *v = new_net_object( type, NULL, 0 );
        if (same( name, L"GetTimestamp" ))
        {
            LARGE_INTEGER now;
            QueryPerformanceCounter( &now );
            return new_number( now.QuadPart, I_INT64 );
        }
        call_method( v, L"Start", NULL, 0 );
        return v;
    }
    if (same( type, L"System.Console" ))
    {
        if (one_of( name, L"Write|WriteLine" ))
        {
            host_flush_tables();
            if (argc > 1 && args[0]->type == V_STRING)
            {
                struct value *list = new_array();
                for (i = 1; i < argc; i++) array_add( list, args[i] );
                a = format_string( a, list );
            }
            if (a) host_write( a );
            if (same( name, L"WriteLine" )) host_write( L"\r\n" );
            return &empty_value;
        }
        if (same( name, L"ReadLine" )) return call_method( input_reader(), L"ReadLine", NULL, 0 );
        if (one_of( name, L"ResetColor|Clear|Beep|SetCursorPosition" )) return &empty_value;
    }
    if (same( type, L"Microsoft.Win32.Registry" ) && argc > 1)
    {
        struct path p = { P_REGISTRY };
        struct value *v = NULL;
        HKEY key;
        set_registry_path( &p, a );
        if (same( name, L"GetValue" ))
        {
            if (open_key( &p, KEY_READ, &key )) return null;
            v = query_value( key, to_string( args[1] ), TRUE, NULL );
            RegCloseKey( key );
            return v ? v : argc > 2 ? args[2] : null;
        }
        if (same( name, L"SetValue" ) && argc > 2)
        {
            if (!p.root || RegCreateKeyExW( p.root, p.subkey, 0, NULL, 0, KEY_WRITE, NULL, &key, NULL ))
                throw_method( L"System.UnauthorizedAccessException", L"Access to the registry key '%s' is denied.", a );
            set_reg_value( key, to_string( args[1] ), args[2], argc > 3 ? reg_type( to_string( args[3] ) ) : 0 );
            RegCloseKey( key );
            return &empty_value;
        }
    }
    if (same( type, L"Microsoft.Win32.RegistryKey" ) && same( name, L"OpenBaseKey" ) && argc > 1)
    {
        static const struct { DWORD hive; const WCHAR *name; } bases[] =
        {
            { 0x80000000, L"HKEY_CLASSES_ROOT" }, { 0x80000001, L"HKEY_CURRENT_USER" },
            { 0x80000002, L"HKEY_LOCAL_MACHINE" },
            { 0x80000003, L"HKEY_USERS" }, { 0x80000005, L"HKEY_CURRENT_CONFIG" },
        };
        DWORD hive = convert_to( args[0], L"Microsoft.Win32.RegistryHive" )->i;
        struct path p = { P_REGISTRY };
        for (i = 0; i < ARRAY_SIZE(bases); i++) if (bases[i].hive == hive) set_registry_path( &p, bases[i].name );
        return new_reg_key_view( &p, convert_to( args[1], L"Microsoft.Win32.RegistryView" )->i );
    }
    if (same( type, L"System.Security.Principal.WindowsIdentity" ) && same( name, L"GetCurrent" ))
        return current_identity();
    if (same( type, L"System.Runtime.InteropServices.Marshal" ))
    {
        if (one_of( name, L"ReleaseComObject|FinalReleaseComObject" )) return new_int( 0 );
        if (same( name, L"GetLastWin32Error" )) return new_int( native_last_error() );
        return marshal_call( name, args, argc );
    }
    if (one_of( type, L"System.IntPtr|System.UIntPtr" ) && one_of( name, L"Add|Subtract" ) && argc == 2)
    {
        /* the pointer moved by an Int32 offset, wrapping at the pointer's size */
        BOOL is_unsigned = same( type, L"System.UIntPtr" );
        LONGLONG at = convert_to( args[0], type )->obj->num, offset = convert_int( args[1], I_INT32 )->i;
        at = same( name, L"Add" ) ? at + offset : at - offset;
        return new_pointer( is_unsigned ? (LONGLONG)(UINT_PTR)at : (LONGLONG)(INT_PTR)at, is_unsigned );
    }
    if (same( type, L"System.GC" ))
        return same( name, L"GetTotalMemory" ) ? new_number( bytes_live + bytes_allocated, I_INT64 ) : &empty_value;
    if (same( type, L"System.Threading.Thread" ) && same( name, L"Sleep" ) && argc)
    {
        host_flush_tables();
        Sleep( args[0]->type == V_SPAN ? args[0]->i / 10000 : to_int( args[0] ) );
        return &empty_value;
    }
    if (same( type, L"System.Reflection.Assembly" ))
    {
        struct value *v;
        if (!one_of( name, L"LoadWithPartialName|Load|LoadFrom|LoadFile|GetExecutingAssembly" )) return NULL;
        v = new_object( L"System.Reflection.RuntimeAssembly" );
        object_set( v, L"GlobalAssemblyCache", new_bool( TRUE ) );
        object_set( v, L"ImageRuntimeVersion", new_string( L"v4.0.30319" ) );
        object_set( v, L"FullName", new_string( a ? a : L"" ) );
        return v;
    }
    if (same( type, L"System.Activator" ) && same( name, L"CreateInstance" ) && argc && args[0]->type == V_TYPE)
        return new_net_object( args[0]->s, args + 1, argc - 1 );
    if (same( type, L"System.Type" ) && argc)
    {
        if (same( name, L"GetType" )) return find_type( a ) ? new_type( find_type( a ) ) : null;
        if (same( name, L"GetTypeFromProgID" ))
        {
            CLSID clsid;
            return SUCCEEDED(CLSIDFromProgID( a, &clsid )) ? new_type( L"System.__ComObject" ) : null;
        }
    }
    if (same( type, L"System.Array" ) && argc)
    {
        if (same( name, L"IndexOf" ) && argc > 1) return array_method( args[0], name, args + 1, 1 );
        if (one_of( name, L"Reverse|Sort" ) && args[0]->type == V_ARRAY && !args[0]->bytes)
        {
            BYTE list = args[0]->list;
            args[0]->list = TRUE;
            array_method( args[0], name, NULL, 0 );
            args[0]->list = list;
            return &empty_value;
        }
        if (same( name, L"CreateInstance" ) && argc > 1)
            return new_net_object( format( L"%s[]", args[0]->type == V_TYPE ? args[0]->s : find_type( a ) ), args + 1, 1 );
    }
    if (same( type, L"System.BitConverter" ) && argc)
    {
        struct value *b;
        LONGLONG n, start = argc > 1 ? to_int( args[1] ) : 0;
        if (same( name, L"GetBytes" ))
        {
            n = to_int( args[0] );
            return new_bytes( &n, args[0]->type == V_INT && args[0]->kind == I_INT64 ? 8 : 4 );
        }
        b = convert_to( args[0], L"System.Byte[]" );
        if (same( name, L"ToString" ))
        {
            struct text t = { NULL };
            for (i = 0; i < b->count; i++) text_add( &t, format( i ? L"-%02X" : L"%02X", b->bytes[i] ) );
            return new_string( text_get( &t ) );
        }
        n = 0;
        if (start < 0 || start >= b->count)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"Index was out of range. Must be non-negative and less than the size of the collection." );
        memcpy( &n, b->bytes + start, min( b->count - start, 8 ) );
        if (same( name, L"ToInt32" )) return new_number( (int)n, I_INT32 );
        if (same( name, L"ToUInt32" )) return new_number( (unsigned int)n, I_UINT32 );
        if (same( name, L"ToInt16" )) return new_number( (short)n, I_INT16 );
        if (same( name, L"ToUInt16" )) return new_number( (WORD)n, I_UINT16 );
        if (same( name, L"ToInt64" )) return new_number( n, I_INT64 );
    }
    if (same( type, L"System.Globalization.CultureInfo" ) && one_of( name, L"GetCultureInfo|CreateSpecificCulture" ) &&
        argc)
        return culture( a );
    if (same( type, L"System.Management.Automation.ScriptBlock" ) && same( name, L"Create" ) && argc)
        return convert_to( args[0], type );
    if (same( type, L"System.Enum" ) && argc && args[0]->type == V_TYPE)
    {
        e = find_enumeration( args[0]->s );
        if (e && one_of( name, L"GetNames|GetValues" ))
        {
            struct value *r = new_array();
            const WCHAR *pos = e->members;
            WCHAR member[64];
            LONGLONG value = 0;
            while (next_member( &pos, member, &value ))
                array_add( r, same( name, L"GetNames" ) ? new_string( member ) : new_enum( e, value ) );
            return r;
        }
        if (same( name, L"Parse" ) && argc > 1) return convert_to( args[1], args[0]->s );
        if (same( name, L"IsDefined" ) && argc > 1)
        {
            LONGLONG n;
            return new_bool( e && enum_parse( e, to_string( args[1] ), &n ) );
        }
    }
    return NULL;
}

struct value *new_net_object( const WCHAR *type, struct value **args, unsigned int argc )
{
    WCHAR *a = argc ? to_string( args[0] ) : NULL;
    size_t len = wcslen( type );
    struct script_type *t = find_script_type( type );
    struct value *v;
    unsigned int i;

    if (t) return script_construct( t, args, argc, FALSE );
    if (find_native_type( type )) return native_new( find_native_type( type ), argc );
    if (len > 2 && !wcscmp( type + len - 2, L"[]" ))  /* an array of a length */
    {
        WCHAR *element = xstrndup( type, len - 2 );
        LONGLONG count = argc ? to_int( args[0] ) : 0;
        struct value *initial = derives_from( element, L"System.ValueType" ) ? convert_to( new_int( 0 ), element ) : null;
        if (same( element, L"System.Byte" ))
        {
            v = new_bytes( NULL, 0 );
            v->bytes = xalloc_data( count + 1 );
            v->count = v->size = count;
            return v;
        }
        v = new_array();
        while (count-- > 0) array_add( v, initial );
        v->class_name = same( element, L"System.Object" ) ? NULL : element;
        return v;
    }
    if (one_of( type, L"System.Collections.ArrayList|System.Collections.Queue|System.Collections.Stack" ) ||
        starts_with( type, L"System.Collections.Generic.List" ) ||
        starts_with( type, L"System.Collections.Generic.HashSet" ))
    {
        v = new_list( type );
        if (argc && args[0]->type == V_ARRAY) output_add( v, args[0] );
        return v;
    }
    if (same( type, L"System.Collections.Hashtable" ) || same( type, L"System.Collections.Specialized.OrderedDictionary" ))
        return new_hash( same( type + 19, L"Specialized.OrderedDictionary" ) );
    if (starts_with( type, L"System.Collections.Generic.Dictionary" ))
    {
        v = new_hash( FALSE );
        v->class_name = type;
        return v;
    }
    if (same( type, custom_object ) || same( type, L"System.Management.Automation.PSObject" ))
        return argc && args[0]->type == V_HASH ? hash_to_object( args[0] ) : new_object( custom_object );
    if (same( type, L"System.Object" )) return new_object( L"System.Object" );
    if (same( type, L"System.String" ))
    {
        if (argc == 2)
        {
            struct text t = { NULL };
            for (i = 0; i < to_int( args[1] ); i++) text_add( &t, a );
            return new_string( text_get( &t ) );
        }
        return argc ? new_string( args[0]->type == V_ARRAY ? join_values( args[0], L"" ) : a ) : new_string( L"" );
    }
    if (same( type, L"System.Random" ) || same( type, L"System.Management.Automation.PSCredential" ))
    {
        v = new_object( type );
        if (argc > 1) { object_set( v, L"UserName", args[0] ); object_set( v, L"Password", args[1] ); }
        return v;
    }
    if (same( type, L"System.Text.StringBuilder" ))
    {
        struct text *t = xalloc( sizeof(*t) );
        v = new_object( type );
        if (argc && args[0]->type != V_INT) text_add( t, a );
        if (argc && args[0]->type == V_INT) object_set( v, L"Capacity", args[0] );
        else if (argc > 1 && args[1]->type == V_INT) object_set( v, L"Capacity", args[1] );
        v->obj->data = t;
        v->obj->text = text_get( t );
        object_set( v, L"Length", new_int( t->len ) );
        return v;
    }
    if (same( type, L"System.Text.UTF8Encoding" )) return new_encoding( CP_UTF8, argc && to_bool( args[0] ) );
    if (same( type, L"System.Text.UnicodeEncoding" ))
        return new_encoding( argc && to_bool( args[0] ) ? 1201 : 1200, argc < 2 || to_bool( args[1] ) );
    if (same( type, L"System.Text.ASCIIEncoding" )) return new_encoding( 20127, FALSE );
    if (same( type, L"System.Text.RegularExpressions.Regex" ) && argc)
        return new_regex( a, argc > 1 ? convert_to( args[1], L"System.Text.RegularExpressions.RegexOptions" )->i : 0 );
    if (same( type, L"System.Version" ) && argc)
    {
        struct text t = { NULL };
        for (i = 0; i < argc; i++) text_add( &t, format( i ? L".%s" : L"%s", to_string( args[i] ) ) );
        return convert_to( new_string( t.s ), type );
    }
    if (same( type, L"System.DateTime" ) && argc)
    {
        LONGLONG f[6] = { 1, 1, 1 };
        if (argc == 1) return new_date( to_int( args[0] ), D_UNSPECIFIED );
        for (i = 0; i < min( argc, 6 ); i++) f[i] = to_int( args[i] );
        if (f[0] < 1 || f[0] > 9999 || f[1] < 1 || f[1] > 12 || f[2] < 1 || f[2] > days_in_month( f[0], f[1] ) ||
            f[3] > 23 || f[4] > 59 || f[5] > 59)
            throw_method( L"System.ArgumentOutOfRangeException",
                          L"Year, Month, and Day parameters describe an un-representable DateTime." );
        return new_date( make_ticks( f[0], f[1], f[2], f[3], f[4], f[5] ), argc > 6 && same( to_string( args[argc - 1] ),
                L"Utc" ) ? D_UTC : D_UNSPECIFIED );
    }
    if (same( type, L"System.TimeSpan" ) && argc)
    {
        LONGLONG f[4] = { 0 };
        if (argc == 1) return new_span( to_int( args[0] ) );
        for (i = 0; i < min( argc, 4 ); i++) f[i + (argc == 3)] = to_int( args[i] );
        return new_span( f[0] * TICKS_PER_DAY + (f[1] * 3600 + f[2] * 60 + f[3]) * TICKS_PER_SECOND );
    }
    if (same( type, L"System.IO.FileInfo" ) || same( type, L"System.IO.DirectoryInfo" ))
    {
        if (!argc) return NULL;
        v = new_file( full_path( a ), a, NULL );
        v->class_name = type;
        v->obj->class = same( type, L"System.IO.FileInfo" ) ? &file_class : &directory_class;
        return v;
    }
    if (same( type, L"System.Guid" )) return argc ? convert_to( args[0], type ) : new_guid( &GUID_NULL );
    if (same( type, L"System.Uri" ) && argc)
    {
        URL_COMPONENTSW uc = { sizeof(uc) };
        uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = 1;
        v = new_object( type );
        v->obj->text = a;
        if (!InternetCrackUrlW( a, 0, 0, &uc ))
        {
            object_set( v, L"IsAbsoluteUri", new_bool( FALSE ) );
            object_set( v, L"OriginalString", new_string( a ) );
            return v;
        }
        object_set( v, L"AbsolutePath", new_string_len( uc.lpszUrlPath, uc.dwUrlPathLength ) );
        object_set( v, L"AbsoluteUri", new_string( a ) );
        object_set( v, L"LocalPath", new_string_len( uc.lpszUrlPath, uc.dwUrlPathLength ) );
        object_set( v, L"Host", new_string_len( uc.lpszHostName, uc.dwHostNameLength ) );
        object_set( v, L"Port", new_int( uc.nPort ) );
        object_set( v, L"Query", new_string_len( uc.lpszExtraInfo, uc.dwExtraInfoLength ) );
        object_set( v, L"Scheme", new_string_len( uc.lpszScheme, uc.dwSchemeLength ) );
        object_set( v, L"OriginalString", new_string( a ) );
        object_set( v, L"IsAbsoluteUri", new_bool( TRUE ) );
        {
            struct value *segments = new_array();
            const WCHAR *p = uc.lpszUrlPath, *end = p + uc.dwUrlPathLength, *q;
            for (; p < end; p = q)
            {
                q = p;
                while (q < end && *q != '/') q++;
                if (q < end) q++;
                array_add( segments, new_string_len( p, q - p ) );
            }
            object_set( v, L"Segments", segments );
        }
        return v;
    }
    if (same( type, L"System.Diagnostics.ProcessStartInfo" ) || same( type, L"System.Diagnostics.Process" ))
    {
        struct value *info = new_object( L"System.Diagnostics.ProcessStartInfo" );
        static const WCHAR *const texts[] = { L"Verb", L"WorkingDirectory", L"UserName" };
        static const WCHAR *const flags[] = { L"CreateNoWindow", L"RedirectStandardError", L"RedirectStandardInput",
                                              L"RedirectStandardOutput", L"UseShellExecute", L"ErrorDialog" };
        object_set( info, L"FileName", argc ? new_string( a ) : new_string( L"" ) );
        object_set( info, L"Arguments", argc > 1 ? new_string( to_string( args[1] ) ) : new_string( L"" ) );
        for (i = 0; i < ARRAY_SIZE(texts); i++) object_set( info, texts[i], new_string( L"" ) );
        for (i = 0; i < ARRAY_SIZE(flags); i++) object_set( info, flags[i], new_bool( i == 4 ) );
        object_set( info, L"WindowStyle", new_enum( find_enumeration( L"System.Diagnostics.ProcessWindowStyle" ), 0 ) );
        if (same( type, L"System.Diagnostics.ProcessStartInfo" )) return info;
        v = new_object( type );
        object_set( v, L"StartInfo", info );
        return v;
    }
    if (same( type, L"System.CodeDom.Compiler.CompilerParameters" ) && argc <= 4)
    {
        /* ( [assemblyNames [, outputName [, includeDebugInformation]]] ); Add-Type reads its CompilerOptions */
        struct value *assemblies = new_list( L"System.Collections.Specialized.StringCollection" );
        v = new_object( type );
        if (argc) output_add( assemblies, args[0] );
        object_set( v, L"CompilerOptions", null );
        object_set( v, L"GenerateExecutable", new_bool( FALSE ) );
        object_set( v, L"GenerateInMemory", new_bool( FALSE ) );
        object_set( v, L"IncludeDebugInformation", new_bool( argc > 2 && to_bool( args[2] ) ) );
        object_set( v, L"MainClass", null );
        object_set( v, L"OutputAssembly", argc > 1 ? new_string( to_string( args[1] ) ) : null );
        object_set( v, L"ReferencedAssemblies", assemblies );
        object_set( v, L"TreatWarningsAsErrors", new_bool( FALSE ) );
        object_set( v, L"WarningLevel", new_int( -1 ) );
        return v;
    }
    if (same( type, L"System.Timers.Timer" )) return new_timer( args, argc );
    if (same( type, L"System.IO.FileSystemWatcher" )) return new_watcher( args, argc );
    if (same( type, L"System.Diagnostics.Stopwatch" ))
    {
        v = new_object( type );
        v->obj->class = &stopwatch_class;
        v->obj->data = xalloc_data( 2 * sizeof(LONGLONG) );
        return v;
    }
    if (same( type, web_client_class ))
    {
        struct value *headers = new_hash( FALSE );
        v = new_object( type );
        object_set( v, L"Headers", headers );
        object_set( v, L"Encoding", new_encoding( GetACP(), FALSE ) );
        object_set( v, L"Proxy", null );
        object_set( v, L"Credentials", null );
        object_set( v, L"UseDefaultCredentials", new_bool( FALSE ) );
        object_set( v, L"BaseAddress", new_string( L"" ) );
        v->obj->class = &web_client_members;
        return v;
    }
    if (same( type, L"System.Threading.Mutex" ))
    {
        v = new_object( type );
        v->obj->data = CreateMutexW( NULL, argc && to_bool( args[0] ), argc > 1 ? to_string( args[1] ) : NULL );
        return v;
    }
    if (same( type, L"System.Security.Principal.WindowsPrincipal" ) && argc)
    {
        v = new_object( type );
        object_set( v, L"Identity", args[0] );
        return v;
    }
    if (same( type, L"System.Security.Principal.SecurityIdentifier" ) && argc)
    {
        v = new_object( type );
        object_set( v, L"Value", new_string( a ) );
        v->obj->text = a;
        return v;
    }
    if (same( type, L"System.Globalization.CultureInfo" ) && argc) return culture( a );
    if (derives_from( type, L"System.Exception" ))
        return new_exception( type, argc ? a : format( L"Exception of type '%s' was thrown.", type ), argc > 1 &&
                              args[1]->type == V_OBJECT ? args[1] : NULL );
    if (same( type, L"System.Management.Automation.ErrorRecord" ) && argc > 3)
        return new_error( args[0]->type == V_OBJECT ? args[0] : new_exception( L"System.Exception", a, NULL ),
                          to_string( args[2] ), to_string( args[1] ), args[3] );
    if (!argc && derives_from( type, L"System.ValueType" ))
        return same( type, L"System.DateTime" ) ? new_date( 0, D_UNSPECIFIED ) : convert_to( new_int( 0 ), type );
    if (argc == 1) return try_convert( args[0], type );
    return NULL;
}
