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

/* memory: blocks are never freed by hand; collect_garbage() frees what is unreachable from the stack, the registers and the
 * module's writable sections. It reads them conservatively: any word that points into a block keeps the block. */

struct block
{
    size_t size;        /* of the data that follows; the top bit marks a block without pointers */
    size_t marked;
};

#define NO_POINTERS ((size_t)1 << (sizeof(size_t) * 8 - 1))
#define COLLECT_BYTES (64 << 20)

static struct block **blocks;
static size_t block_count, block_alloc;
size_t bytes_allocated, bytes_live;

static void out_of_memory(void)
{
    fputs( "powershell: out of memory\n", stderr );
    exit( 1 );
}

static void *alloc_block( size_t size, size_t flags )
{
    struct block *block = calloc( 1, sizeof(*block) + size );

    if (!block) out_of_memory();
    if (block_count == block_alloc)
    {
        block_alloc = block_alloc ? block_alloc * 2 : 4096;
        if (!(blocks = realloc( blocks, block_alloc * sizeof(*blocks) ))) out_of_memory();
    }
    block->size = size | flags;
    blocks[block_count++] = block;
    bytes_allocated += sizeof(*block) + size;
    return block + 1;
}

void *xalloc( size_t size ) { return alloc_block( size, 0 ); }
void *xalloc_data( size_t size ) { return alloc_block( size, NO_POINTERS ); }
WCHAR *alloc_text( size_t len ) { return xalloc_data( (len + 1) * sizeof(WCHAR) ); }

static int __cdecl compare_blocks( const void *a, const void *b )
{
    const struct block *x = *(const struct block **)a, *y = *(const struct block **)b;
    return x < y ? -1 : x > y;
}

static struct block **mark_stack;
static size_t mark_count, mark_alloc;

static void mark_range( const void *start, const void *end )
{
    const void *const *p;

    for (p = (const void *const *)(((ULONG_PTR)start + sizeof(void *) - 1) & ~(sizeof(void *) - 1));
         (const void *)(p + 1) <= end; p++)
    {
        size_t lo = 0, hi = block_count;
        struct block *block;

        if (*p < (const void *)blocks[0]) continue;
        while (hi - lo > 1)
        {
            size_t mid = (lo + hi) / 2;
            if ((const void *)blocks[mid] <= *p) lo = mid; else hi = mid;
        }
        block = blocks[lo];
        if (block->marked || (const char *)*p > (const char *)(block + 1) + (block->size & ~NO_POINTERS)) continue;
        block->marked = 1;
        if (block->size & NO_POINTERS) continue;
        if (mark_count == mark_alloc)
        {
            mark_alloc = mark_alloc ? mark_alloc * 2 : 4096;
            if (!(mark_stack = realloc( mark_stack, mark_alloc * sizeof(*mark_stack) ))) out_of_memory();
        }
        mark_stack[mark_count++] = block;
    }
}

static void __attribute__((noinline)) collect(void)
{
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)GetModuleHandleW( NULL );
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)dos + dos->e_lfanew);
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION( nt );
    size_t i, kept = 0;
    jmp_buf registers;

    if (!block_count) return;
    setjmp( registers );
    qsort( blocks, block_count, sizeof(*blocks), compare_blocks );
    mark_range( &registers, NtCurrentTeb()->Tib.StackBase );
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE)
            mark_range( (const char *)dos + sec[i].VirtualAddress,
                        (const char *)dos + sec[i].VirtualAddress + sec[i].Misc.VirtualSize );
    while (mark_count)
    {
        struct block *block = mark_stack[--mark_count];
        mark_range( block + 1, (char *)(block + 1) + block->size );
    }
    bytes_live = 0;
    for (i = 0; i < block_count; i++)
    {
        if (!blocks[i]->marked) { free( blocks[i] ); continue; }
        blocks[i]->marked = 0;
        bytes_live += sizeof(*blocks[i]) + (blocks[i]->size & ~NO_POINTERS);
        blocks[kept++] = blocks[i];
    }
    TRACE( "kept %Iu of %Iu blocks, %Iu bytes\n", kept, block_count, bytes_live );
    block_count = kept;
    bytes_allocated = 0;
}

/* called between statements; collects when much was allocated since the last time */
void collect_garbage(void)
{
    if (bytes_allocated > COLLECT_BYTES && bytes_allocated > bytes_live) collect();
}

WCHAR *xstrndup( const WCHAR *s, size_t len )
{
    WCHAR *ret = alloc_text( len );
    memcpy( ret, s, len * sizeof(WCHAR) );
    return ret;
}

WCHAR *xstrdup( const WCHAR *s ) { return xstrndup( s, wcslen( s ) ); }

WCHAR *vformat( const WCHAR *fmt, va_list args )
{
    size_t size = 256;
    for (;;)
    {
        WCHAR *ret = alloc_text( size );
        va_list copy;
        int len;
        va_copy( copy, args );
        len = _vsnwprintf( ret, size, fmt, copy );
        va_end( copy );
        if (len >= 0 && len < size) return ret;
        size *= 2;
    }
}

WCHAR *format( const WCHAR *fmt, ... )
{
    WCHAR *ret;
    va_list args;
    va_start( args, fmt );
    ret = vformat( fmt, args );
    va_end( args );
    return ret;
}

void text_add_len( struct text *t, const WCHAR *s, size_t len )
{
    if (t->len + len + 1 > t->size)
    {
        size_t size = max( t->size * 2, t->len + len + 64 );
        WCHAR *bigger = alloc_text( size );
        if (t->len) memcpy( bigger, t->s, t->len * sizeof(WCHAR) );
        t->s = bigger;
        t->size = size;
    }
    memcpy( t->s + t->len, s, len * sizeof(WCHAR) );
    t->len += len;
    t->s[t->len] = 0;
}

void text_add( struct text *t, const WCHAR *s ) { text_add_len( t, s, wcslen( s ) ); }
void text_char( struct text *t, WCHAR c ) { text_add_len( t, &c, 1 ); }
void text_pad( struct text *t, int count ) { while (count-- > 0) text_char( t, ' ' ); }
WCHAR *text_get( struct text *t ) { if (!t->s) text_add( t, L"" ); return t->s; }

WCHAR lower( WCHAR c )
{
    if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    return RtlDowncaseUnicodeChar( c );
}

WCHAR upper( WCHAR c )
{
    if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c;
    return RtlUpcaseUnicodeChar( c );
}

BOOL is_name_char( WCHAR c ) { return iswalnum( c ) || c == '_'; }

int compare_text( const WCHAR *a, const WCHAR *b, BOOL icase )
{
    return CompareStringOrdinal( a, -1, b, -1, icase ) - CSTR_EQUAL;
}

/* the order of -lt, -gt and Sort-Object */
int collate_text( const WCHAR *a, const WCHAR *b, BOOL icase )
{
    int ret = CompareStringW( LOCALE_INVARIANT, icase ? NORM_IGNORECASE : 0, a, -1, b, -1 );
    return ret ? ret - CSTR_EQUAL : compare_text( a, b, icase );
}

BOOL same( const WCHAR *a, const WCHAR *b ) { return !wcsicmp( a, b ); }

/* whether name is one of the names of a list separated by '|' */
BOOL one_of( const WCHAR *name, const WCHAR *list )
{
    size_t len = wcslen( name );
    while (*list)
    {
        const WCHAR *end = wcschr( list, '|' );
        size_t item = end ? end - list : wcslen( list );
        if (item == len && !wcsnicmp( list, name, len )) return TRUE;
        list += item + (end != NULL);
    }
    return FALSE;
}

BOOL starts_with( const WCHAR *s, const WCHAR *prefix ) { return !wcsnicmp( s, prefix, wcslen( prefix ) ); }

/* the text between two pointers, without the white space around it */
WCHAR *trimmed( const WCHAR *start, const WCHAR *end )
{
    while (start < end && iswspace( *start )) start++;
    while (end > start && iswspace( end[-1] )) end--;
    return xstrndup( start, end - start );
}

/* values */

struct node;
struct value;

struct value null_value = { V_NULL }, empty_value = { V_NULL };
static struct value true_value = { V_BOOL }, false_value = { V_BOOL };

struct value *new_value( enum value_type type )
{
    struct value *v = xalloc( sizeof(*v) );
    v->type = type;
    return v;
}

struct value *new_bool( BOOL b )
{
    true_value.i = 1;
    return b ? &true_value : &false_value;
}

struct value *new_number( LONGLONG i, enum int_kind kind )
{
    struct value *v = new_value( V_INT );
    v->i = i;
    v->kind = kind;
    return v;
}

struct value *new_int( LONGLONG i )
{
    return new_number( i, i >= INT_MIN && i <= INT_MAX ? I_INT32 : I_INT64 );
}

struct value *new_double( double d )
{
    struct value *v = new_value( V_DOUBLE );
    v->d = d;
    return v;
}

struct value *new_char( WCHAR c ) { struct value *v = new_value( V_CHAR ); v->i = c; return v; }

/* takes over the string */
struct value *string_value( WCHAR *s )
{
    struct value *v = new_value( V_STRING );
    v->s = s;
    v->len = wcslen( s );
    return v;
}

struct value *new_string_len( const WCHAR *s, size_t len )
{
    struct value *v = new_value( V_STRING );
    v->s = xstrndup( s, len );
    v->len = len;
    return v;
}

struct value *new_string( const WCHAR *s ) { return s ? new_string_len( s, wcslen( s ) ) : null; }

struct value *new_enum( const struct enumeration *e, LONGLONG i )
{
    struct value *v = new_number( i, I_INT32 );
    v->enumeration = e;
    return v;
}

struct value *new_array(void) { return new_value( V_ARRAY ); }

struct value *new_date( LONGLONG ticks, enum date_kind kind )
{
    struct value *v = new_value( V_DATE );
    v->i = ticks;
    v->kind = kind;
    return v;
}

struct value *new_span( LONGLONG ticks ) { struct value *v = new_value( V_SPAN ); v->i = ticks; return v; }

struct value *new_type( const WCHAR *name )
{
    struct value *v = new_value( V_TYPE );
    v->s = xstrdup( name );
    return v;
}

struct value *new_bytes( const void *data, size_t count )
{
    struct value *v = new_array();
    v->class_name = L"System.Byte";
    v->bytes = xalloc_data( count + 1 );
    if (count) memcpy( v->bytes, data, count );
    v->count = v->size = count;
    return v;
}

struct value *item( struct value *array, unsigned int i )
{
    return array->bytes ? new_number( array->bytes[i], I_BYTE ) : array->items[i];
}

void array_add( struct value *array, struct value *v )
{
    if (array->bytes)  /* a list that started as bytes holds values from now on */
    {
        struct value **items = xalloc( (array->count + 1) * sizeof(*items) );
        unsigned int i;
        for (i = 0; i < array->count; i++) items[i] = item( array, i );
        array->size = array->count + 1;
        array->items = items;
        array->bytes = NULL;
    }
    if (array->count == array->size)
    {
        unsigned int size = array->size ? array->size * 2 : 4;
        struct value **items = xalloc( size * sizeof(*items) );
        if (array->count) memcpy( items, array->items, array->count * sizeof(*items) );
        array->items = items;
        array->size = size;
    }
    array->items[array->count++] = v;
}

/* the number of items a value has in a context that takes a list: a scalar is its only item, $null has none */
unsigned int list_count( struct value *v )
{
    return !v || v->type == V_NULL ? 0 : v->type == V_ARRAY ? v->count : 1;
}

struct value *list_item( struct value *v, unsigned int i ) { return v->type == V_ARRAY ? item( v, i ) : v; }

/* adds a value to a list, enumerating an array */
void output_add( struct value *out, struct value *v )
{
    unsigned int i;

    if (v->type == V_ARRAY) for (i = 0; i < v->count; i++) array_add( out, item( v, i ) );
    else if (v != &empty_value) array_add( out, v );
}

/* a pipeline's output as a single value: nothing is $null, one item is that item */
struct value *unwrap( struct value *out )
{
    if (out->type != V_ARRAY) return out;
    if (!out->count) return &empty_value;
    if (out->count == 1) return item( out, 0 );
    return out;
}

/* objects */

struct value *new_object( const WCHAR *class_name )
{
    struct value *v = new_value( V_OBJECT );
    v->class_name = class_name;
    v->obj = xalloc( sizeof(*v->obj) );
    return v;
}

const WCHAR custom_object[] = L"System.Management.Automation.PSCustomObject";

/* a System.IntPtr or System.UIntPtr: an object that holds a number of the size of a pointer. It is no number to
 * the operators (it is true whatever it holds, and has no order), but converts to and from the integer types. */
struct value *new_pointer( LONGLONG i, BOOL is_unsigned )
{
    struct value *v = new_object( is_unsigned ? L"System.UIntPtr" : L"System.IntPtr" );
    v->obj->num = is_unsigned ? (LONGLONG)(UINT_PTR)i : (LONGLONG)(INT_PTR)i;
    v->obj->text = format( is_unsigned ? L"%I64u" : L"%I64d", v->obj->num );
    return v;
}

BOOL is_pointer( struct value *v )
{
    return v->type == V_OBJECT && one_of( v->class_name, L"System.IntPtr|System.UIntPtr" );
}

struct property *find_property( struct value *obj, const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < obj->obj->count; i++)
        if (!wcsicmp( obj->obj->props[i].name, name )) return &obj->obj->props[i];
    return NULL;
}

void object_set( struct value *obj, const WCHAR *name, struct value *v )
{
    struct object *o = obj->obj;
    struct property *prop = find_property( obj, name );

    if (!prop)
    {
        if (o->count == o->size)
        {
            unsigned int size = o->size ? o->size * 2 : 4;
            struct property *props = xalloc( size * sizeof(*props) );
            if (o->count) memcpy( props, o->props, o->count * sizeof(*props) );
            o->props = props;
            o->size = size;
        }
        prop = &o->props[o->count++];
        prop->name = name;
    }
    prop->value = v;
}

struct value *object_get( struct value *obj, const WCHAR *name )
{
    struct property *prop = find_property( obj, name );
    if (prop && prop->kind == P_NOTE) return prop->value;
    return obj->obj->class ? obj->obj->class->get( obj, name ) : NULL;
}

/* unwinding: protect() calls a function and returns how it ended; raise_flow() ends the function that the innermost
 * protect() called, and everything it called. Statements return their flow, and expressions raise it. */

struct scope;
struct call;
struct sink;

struct frame
{
    jmp_buf buf;
    struct context context;
    struct frame *prev;
};

struct context ctx;
static struct frame *frames;

struct unwinding unwinding;

int exit_code;

enum flow protect( void (*func)( void * ), void *arg )
{
    struct frame frame;
    enum flow ret = FLOW_NONE;

    frame.context = ctx;
    frame.prev = frames;
    frames = &frame;
    if (!setjmp( frame.buf )) func( arg );
    else
    {
        ctx = frames->context;
        ret = unwinding.flow;
    }
    frames = frames->prev;
    return ret;
}

void DECLSPEC_NORETURN raise_flow( enum flow flow )
{
    unwinding.flow = flow;
    longjmp( frames->buf, 1 );
}

BOOL last_failed;        /* $? is false */

/* hash tables */

unsigned int hash_key( struct value *key )
{
    unsigned int h = 5381;
    WCHAR *s = key->type == V_STRING ? key->s : to_string( key );
    while (*s) h = h * 33 ^ upper( *s++ );
    return h;
}

BOOL same_key( struct value *a, struct value *b )
{
    if (a->type == V_STRING || b->type == V_STRING || a->type == V_CHAR || b->type == V_CHAR)
        return a->type == b->type && !compare_text( to_string( a ), to_string( b ), TRUE );
    if (a->type == V_DOUBLE && b->type == V_DOUBLE) return a->d == b->d;
    if (a->type != b->type) return FALSE;
    if (a->type == V_INT || a->type == V_BOOL || a->type == V_DATE || a->type == V_SPAN) return a->i == b->i;
    if (a->type == V_TYPE) return same( a->s, b->s );
    if (is_pointer( a )) return same( a->class_name, b->class_name ) && a->obj->num == b->obj->num;
    return a == b || (a->type == V_OBJECT && a->obj == b->obj);
}

struct value *new_hash( BOOL ordered )
{
    struct value *v = new_value( V_HASH );
    v->ordered = ordered;
    return v;
}

/* the bucket that holds the key's entry number, or the empty one where it belongs */
static int *hash_bucket( struct value *hash, struct value *key )
{
    unsigned int size = hash->hash_size * 2, h = hash_key( key ) % size;
    while (hash->buckets[h] && !same_key( hash->entries[hash->buckets[h] - 1].key, key )) h = (h + 1) % size;
    return &hash->buckets[h];
}

void rebuild_buckets( struct value *hash )
{
    unsigned int i;
    hash->buckets = xalloc_data( hash->hash_size * 2 * sizeof(*hash->buckets) );
    for (i = 0; i < hash->hash_count; i++) *hash_bucket( hash, hash->entries[i].key ) = i + 1;
}

struct entry *hash_find( struct value *hash, struct value *key )
{
    int *bucket;
    if (!hash->hash_count) return NULL;
    bucket = hash_bucket( hash, key );
    return *bucket ? &hash->entries[*bucket - 1] : NULL;
}

struct value *hash_get( struct value *hash, const WCHAR *name )
{
    struct entry *entry = hash_find( hash, new_string( name ) );
    return entry ? entry->value : NULL;
}

void hash_set( struct value *hash, struct value *key, struct value *value )
{
    struct entry *entry = hash_find( hash, key );

    if (entry) { entry->value = value; return; }
    if (hash->hash_count == hash->hash_size)
    {
        unsigned int size = hash->hash_size ? hash->hash_size * 2 : 8;
        struct entry *entries = xalloc( size * sizeof(*entries) );
        if (hash->hash_count) memcpy( entries, hash->entries, hash->hash_count * sizeof(*entries) );
        hash->entries = entries;
        hash->hash_size = size;
        rebuild_buckets( hash );
    }
    entry = &hash->entries[hash->hash_count++];
    entry->key = key;
    entry->value = value;
    *hash_bucket( hash, key ) = hash->hash_count;
}

void hash_remove( struct value *hash, struct value *key )
{
    struct entry *entry = hash_find( hash, key ), *last = hash->entries + hash->hash_count;
    if (!entry) return;
    memmove( entry, entry + 1, (char *)last - (char *)(entry + 1) );
    hash->hash_count--;
    rebuild_buckets( hash );
}

/* .NET types: name, PowerShell's short name, base type (NULL: System.Object) */

static const struct { const WCHAR *name, *alias, *base; } types[] =
{
    { L"System.Object", L"object" }, { L"System.String", L"string" },
    { L"System.Boolean", L"bool", L"System.ValueType" }, { L"System.Char", L"char", L"System.ValueType" },
    { L"System.Byte", L"byte", L"System.ValueType" }, { L"System.SByte", L"sbyte", L"System.ValueType" },
    { L"System.Int16", L"int16", L"System.ValueType" }, { L"System.UInt16", L"uint16", L"System.ValueType" },
    { L"System.Int32", L"int", L"System.ValueType" }, { L"System.UInt32", L"uint32", L"System.ValueType" },
    { L"System.Int64", L"long", L"System.ValueType" }, { L"System.UInt64", L"uint64", L"System.ValueType" },
    { L"System.Double", L"double", L"System.ValueType" }, { L"System.Single", L"float", L"System.ValueType" },
    { L"System.Decimal", L"decimal", L"System.ValueType" }, { L"System.DateTime", L"datetime", L"System.ValueType" },
    { L"System.TimeSpan", L"timespan", L"System.ValueType" }, { L"System.Guid", L"guid", L"System.ValueType" },
    { L"System.Void", L"void", L"System.ValueType" }, { L"System.Enum", L"enum", L"System.ValueType" },
    { L"System.ValueType", L"valuetype" }, { L"System.Array", L"array" }, { L"System.Version", L"version" },
    { L"System.Uri", L"uri" }, { L"System.Type", L"type" }, { L"System.Math", L"math" },
    { L"System.Convert", L"convert" }, { L"System.BitConverter", L"bitconverter" },
    { L"System.Environment", L"environment" }, { L"System.Console", L"console" }, { L"System.GC", L"gc" },
    { L"System.Random", L"random" }, { L"System.Activator", L"activator" },
    { L"System.IntPtr", L"intptr", L"System.ValueType" }, { L"System.UIntPtr", L"uintptr", L"System.ValueType" },
    { L"System.Collections.Hashtable", L"hashtable" }, { L"System.Collections.ArrayList", L"collections.arraylist" },
    { L"System.Collections.IDictionary", NULL }, { L"System.Collections.IEnumerable", NULL },
    { L"System.Collections.ICollection", NULL }, { L"System.Collections.IList", NULL },
    { L"System.Collections.Specialized.OrderedDictionary", L"ordered" },
    { L"System.Collections.Generic.List`1", L"collections.generic.list" },
    { L"System.Collections.Generic.Dictionary`2", L"collections.generic.dictionary" },
    { L"System.Collections.Generic.HashSet`1", L"collections.generic.hashset" },
    { L"System.Collections.Queue", NULL }, { L"System.Collections.Stack", NULL },
    { L"System.Management.Automation.PSCustomObject", L"pscustomobject" },
    { L"System.Management.Automation.PSObject", L"psobject" },
    { L"System.Management.Automation.ScriptBlock", L"scriptblock" },
    { L"System.Management.Automation.SwitchParameter", L"switch", L"System.ValueType" },
    { L"System.Management.Automation.PSReference", L"ref" },
    { L"System.Management.Automation.ErrorRecord", NULL },
    { L"System.Management.Automation.PSCredential", L"pscredential" },
    { L"System.Management.Automation.ActionPreference", NULL, L"System.Enum" },
    { L"System.Text.RegularExpressions.Regex", L"regex" },
    { L"System.Text.RegularExpressions.Match", NULL }, { L"System.Text.RegularExpressions.MatchCollection", NULL },
    { L"System.Text.Encoding", L"text.encoding" }, { L"System.Text.UTF8Encoding", NULL, L"System.Text.Encoding" },
    { L"System.Text.UnicodeEncoding", NULL, L"System.Text.Encoding" },
    { L"System.Text.ASCIIEncoding", NULL, L"System.Text.Encoding" }, { L"System.Text.StringBuilder", NULL },
    { L"System.IO.Path", NULL }, { L"System.IO.File", NULL }, { L"System.IO.Directory", NULL },
    { L"System.IO.FileSystemInfo", NULL }, { L"System.IO.FileInfo", NULL, L"System.IO.FileSystemInfo" },
    { L"System.IO.DirectoryInfo", NULL, L"System.IO.FileSystemInfo" }, { L"System.IO.DriveInfo", NULL },
    { L"System.IO.Compression.ZipFile", NULL }, { L"System.IO.Compression.ZipFileExtensions", NULL },
    { L"System.IO.Compression.ZipArchive", NULL }, { L"System.IO.Compression.ZipArchiveEntry", NULL },
    { L"System.Diagnostics.Process", NULL }, { L"System.Diagnostics.ProcessStartInfo", NULL },
    { L"System.Diagnostics.Stopwatch", NULL }, { L"System.Diagnostics.FileVersionInfo", NULL },
    { L"System.CodeDom.Compiler.CompilerParameters", NULL },
    { L"System.Collections.Specialized.StringCollection", NULL },
    { L"System.Diagnostics.DataReceivedEventArgs", NULL },
    { L"System.Timers.Timer", NULL }, { L"System.IO.FileSystemWatcher", NULL },
    { L"System.IO.FileSystemEventArgs", NULL }, { L"System.IO.RenamedEventArgs", NULL, L"System.IO.FileSystemEventArgs" },
    { L"System.IO.WaitForChangedResult", NULL }, { L"System.Management.Automation.Job", NULL },
    { L"System.Management.Automation.PSRemotingJob", NULL, L"System.Management.Automation.Job" },
    { L"System.Management.Automation.PSRemotingChildJob", NULL, L"System.Management.Automation.Job" },
    { L"System.Management.Automation.PSEventJob", NULL, L"System.Management.Automation.Job" },
    { L"System.Management.Automation.PSEventArgs", NULL },
    { L"System.Management.Automation.PSEventSubscriber", NULL },
    { L"System.Globalization.CultureInfo", L"cultureinfo" }, { L"System.Threading.Thread", NULL },
    { L"System.Threading.Mutex", NULL }, { L"System.Reflection.Assembly", NULL },
    { L"System.Net.WebClient", NULL }, { L"System.Net.DownloadProgressChangedEventArgs", NULL },
    { L"System.ComponentModel.AsyncCompletedEventArgs", NULL },
    { L"System.Net.DownloadStringCompletedEventArgs", NULL, L"System.ComponentModel.AsyncCompletedEventArgs" },
    { L"System.Net.DownloadDataCompletedEventArgs", NULL, L"System.ComponentModel.AsyncCompletedEventArgs" },
    { L"System.Net.ServicePointManager", NULL }, { L"System.Net.Dns", NULL },
    { L"System.ServiceProcess.ServiceController", NULL },
    { L"System.Runtime.InteropServices.Marshal", NULL }, { L"System.Security.Principal.WindowsIdentity", NULL },
    { L"System.Security.Principal.WindowsPrincipal", NULL }, { L"System.Security.Principal.SecurityIdentifier", NULL },
    { L"Microsoft.Win32.Registry", NULL }, { L"Microsoft.Win32.RegistryKey", NULL },
    { L"System.__ComObject", NULL },

    { L"System.Exception", NULL }, { L"System.SystemException", NULL, L"System.Exception" },
    { L"System.ApplicationException", NULL, L"System.Exception" },
    { L"System.ArgumentException", NULL, L"System.SystemException" },
    { L"System.ArgumentNullException", NULL, L"System.ArgumentException" },
    { L"System.ArgumentOutOfRangeException", NULL, L"System.ArgumentException" },
    { L"System.ArithmeticException", NULL, L"System.SystemException" },
    { L"System.DivideByZeroException", NULL, L"System.ArithmeticException" },
    { L"System.OverflowException", NULL, L"System.ArithmeticException" },
    { L"System.FormatException", NULL, L"System.SystemException" },
    { L"System.IndexOutOfRangeException", NULL, L"System.SystemException" },
    { L"System.InvalidCastException", NULL, L"System.SystemException" },
    { L"System.InvalidOperationException", NULL, L"System.SystemException" },
    { L"System.NotImplementedException", NULL, L"System.SystemException" },
    { L"System.NotSupportedException", NULL, L"System.SystemException" },
    { L"System.NullReferenceException", NULL, L"System.SystemException" },
    { L"System.TimeoutException", NULL, L"System.SystemException" },
    { L"System.UnauthorizedAccessException", NULL, L"System.SystemException" },
    { L"System.Security.SecurityException", NULL, L"System.SystemException" },
    { L"System.Collections.Generic.KeyNotFoundException", NULL, L"System.SystemException" },
    { L"System.ComponentModel.Win32Exception", NULL, L"System.Runtime.InteropServices.ExternalException" },
    { L"System.Runtime.InteropServices.ExternalException", NULL, L"System.SystemException" },
    { L"System.Runtime.InteropServices.COMException", NULL, L"System.Runtime.InteropServices.ExternalException" },
    { L"System.IO.IOException", NULL, L"System.SystemException" },
    { L"System.IO.FileNotFoundException", NULL, L"System.IO.IOException" },
    { L"System.IO.DirectoryNotFoundException", NULL, L"System.IO.IOException" },
    { L"System.IO.DriveNotFoundException", NULL, L"System.IO.IOException" },
    { L"System.IO.PathTooLongException", NULL, L"System.IO.IOException" },
    { L"System.Net.WebException", NULL, L"System.InvalidOperationException" },
    { L"System.Management.Automation.RuntimeException", NULL, L"System.SystemException" },
    { L"System.Management.Automation.ActionPreferenceStopException", NULL,
      L"System.Management.Automation.RuntimeException" },
    { L"System.Management.Automation.CommandNotFoundException", NULL, L"System.Management.Automation.RuntimeException" },
    { L"System.Management.Automation.DriveNotFoundException", NULL, L"System.Management.Automation.SessionStateException" },
    { L"System.Management.Automation.ItemNotFoundException", NULL, L"System.Management.Automation.SessionStateException" },
    { L"System.Management.Automation.MethodException", NULL, L"System.Management.Automation.ExtendedTypeSystemException" },
    { L"System.Management.Automation.MethodInvocationException", NULL, L"System.Management.Automation.MethodException" },
    { L"System.Management.Automation.ExtendedTypeSystemException", NULL, L"System.Management.Automation.RuntimeException" },
    { L"System.Management.Automation.ParameterBindingException", NULL, L"System.Management.Automation.RuntimeException" },
    { L"System.Management.Automation.ParseException", NULL, L"System.Management.Automation.RuntimeException" },
    { L"System.Management.Automation.PSArgumentException", NULL, L"System.ArgumentException" },
    { L"System.Management.Automation.PSInvalidCastException", NULL, L"System.InvalidCastException" },
    { L"System.Management.Automation.PSNotSupportedException", NULL, L"System.NotSupportedException" },
    { L"System.Management.Automation.SessionStateException", NULL, L"System.Management.Automation.RuntimeException" },
    { L"Microsoft.PowerShell.Commands.ProcessCommandException", NULL, L"System.SystemException" },
    { L"Microsoft.PowerShell.Commands.ServiceCommandException", NULL, L"System.SystemException" },
    { L"Microsoft.PowerShell.Commands.WriteErrorException", NULL, L"System.SystemException" },
};

/* other short names */
static const struct { const WCHAR *alias, *name; } type_aliases[] =
{
    { L"int32", L"System.Int32" }, { L"int64", L"System.Int64" }, { L"single", L"System.Single" },
    { L"boolean", L"System.Boolean" }, { L"uint", L"System.UInt32" }, { L"ulong", L"System.UInt64" },
    { L"short", L"System.Int16" }, { L"ushort", L"System.UInt16" }, { L"bigint", L"System.Int64" },
    { L"System.Numerics.BigInteger", L"System.Int64" },
    { L"System.Management.Automation.PSObject", L"System.Management.Automation.PSObject" },
    { L"wmi", L"System.Management.ManagementObject" }, { L"adsi", L"System.DirectoryServices.DirectoryEntry" },
};

static const struct enumeration enumerations[] =
{
    { L"System.Management.Automation.ActionPreference", L"SilentlyContinue=0,Stop,Continue,Inquire,Ignore,Suspend" },
    { L"System.DayOfWeek", L"Sunday=0,Monday,Tuesday,Wednesday,Thursday,Friday,Saturday" },
    { L"System.IO.FileAttributes", L"ReadOnly=1,Hidden=2,System=4,Directory=16,Archive=32,Device=64,Normal=128,"
      L"Temporary=256,SparseFile=512,ReparsePoint=1024,Compressed=2048,Offline=4096,NotContentIndexed=8192,"
      L"Encrypted=16384", TRUE },
    { L"Microsoft.Win32.RegistryValueKind", L"None=-1,Unknown=0,String=1,ExpandString=2,Binary=3,DWord=4,MultiString=7,"
      L"QWord=11" },
    { L"Microsoft.Win32.RegistryHive", L"ClassesRoot=-2147483648,CurrentUser=-2147483647,LocalMachine=-2147483646,"
      L"Users=-2147483645,CurrentConfig=-2147483643" },
    { L"Microsoft.Win32.RegistryView", L"Default=0,Registry64=256,Registry32=512" },
    { L"System.StringComparison", L"CurrentCulture=0,CurrentCultureIgnoreCase,InvariantCulture,"
      L"InvariantCultureIgnoreCase,Ordinal,OrdinalIgnoreCase" },
    { L"System.StringSplitOptions", L"None=0,RemoveEmptyEntries=1" },
    { L"System.ConsoleColor", L"Black=0,DarkBlue,DarkGreen,DarkCyan,DarkRed,DarkMagenta,DarkYellow,Gray,DarkGray,Blue,"
      L"Green,Cyan,Red,Magenta,Yellow,White" },
    { L"System.ServiceProcess.ServiceControllerStatus", L"Stopped=1,StartPending,StopPending,Running,ContinuePending,"
      L"PausePending,Paused" },
    { L"System.ServiceProcess.ServiceStartMode", L"Boot=0,System,Automatic,Manual,Disabled" },
    { L"System.Net.SecurityProtocolType", L"SystemDefault=0,Ssl3=48,Tls=192,Tls11=768,Tls12=3072,Tls13=12288", TRUE },
    { L"System.Diagnostics.ProcessWindowStyle", L"Normal=0,Hidden,Minimized,Maximized" },
    { L"System.PlatformID", L"Win32S=0,Win32Windows,Win32NT,WinCE,Unix,Xbox,MacOSX" },
    { L"System.DateTimeKind", L"Unspecified=0,Utc,Local" },
    { L"System.EnvironmentVariableTarget", L"Process=0,User,Machine" },
    { L"System.MidpointRounding", L"ToEven=0,AwayFromZero" },
    { L"System.IO.SearchOption", L"TopDirectoryOnly=0,AllDirectories" },
    { L"System.IO.FileMode", L"CreateNew=1,Create,Open,OpenOrCreate,Truncate,Append" },
    { L"System.IO.FileAccess", L"Read=1,Write,ReadWrite", TRUE },
    { L"System.IO.DriveType", L"Unknown=0,NoRootDirectory,Removable,Fixed,Network,CDRom,Ram" },
    { L"System.IO.Compression.CompressionLevel", L"Optimal=0,Fastest,NoCompression" },
    { L"System.IO.Compression.ZipArchiveMode", L"Read=0,Create,Update" },
    { L"System.IO.NotifyFilters", L"FileName=1,DirectoryName=2,Attributes=4,Size=8,LastWrite=16,LastAccess=32,"
      L"CreationTime=64,Security=256", TRUE },
    { L"System.IO.WatcherChangeTypes", L"Created=1,Deleted=2,Changed=4,Renamed=8,All=15", TRUE },
    { L"System.Management.Automation.JobState", L"NotStarted=0,Running,Completed,Failed,Stopped,Blocked,Suspended,"
      L"Disconnected,Suspending,Stopping,AtBreakpoint" },
    { L"System.Text.RegularExpressions.RegexOptions", L"None=0,IgnoreCase=1,Multiline=2,ExplicitCapture=4,Compiled=8,"
      L"Singleline=16,IgnorePatternWhitespace=32,RightToLeft=64,ECMAScript=256,CultureInvariant=512", TRUE },
    { L"System.Security.Principal.WindowsBuiltInRole", L"Administrator=544,User,Guest,PowerUser" },
    { L"System.Base64FormattingOptions", L"None=0,InsertLineBreaks=1" },
    { L"System.Environment+SpecialFolder", L"Desktop=0,Programs=2,Personal=5,MyDocuments=5,Favorites=6,Startup=7,"
      L"Recent=8,SendTo=9,StartMenu=11,MyMusic=13,MyVideos=14,DesktopDirectory=16,MyComputer=17,NetworkShortcuts=19,"
      L"Fonts=20,Templates=21,CommonStartMenu=22,CommonPrograms=23,CommonStartup=24,CommonDesktopDirectory=25,"
      L"ApplicationData=26,PrinterShortcuts=27,LocalApplicationData=28,InternetCache=32,Cookies=33,History=34,"
      L"CommonApplicationData=35,Windows=36,System=37,ProgramFiles=38,MyPictures=39,UserProfile=40,SystemX86=41,"
      L"ProgramFilesX86=42,CommonProgramFiles=43,CommonProgramFilesX86=44,CommonTemplates=45,CommonDocuments=46,"
      L"CommonAdminTools=47,AdminTools=48,CommonMusic=53,CommonPictures=54,CommonVideos=55,Resources=56,CDBurning=59" },
};

const struct enumeration *find_enumeration( const WCHAR *name )
{
    const struct enumeration *e;
    unsigned int i;
    if ((e = find_script_enum( name ))) return e;
    if ((e = find_native_enum( name ))) return e;
    for (i = 0; i < ARRAY_SIZE(enumerations); i++)
        if (same( name, enumerations[i].name ) ||
            (starts_with( enumerations[i].name, L"System." ) && same( name, enumerations[i].name + 7 )))
            return &enumerations[i];
    if (same( name, L"System.Environment.SpecialFolder" )) return find_enumeration( L"System.Environment+SpecialFolder" );
    return NULL;
}

/* goes through an enumeration's members; *pos starts as e->members */
BOOL next_member( const WCHAR **pos, WCHAR *name, LONGLONG *value )
{
    const WCHAR *p = *pos;
    unsigned int len = 0;

    if (!*p) return FALSE;
    while (*p && *p != ',' && *p != '=') { if (len < 63) name[len] = *p; len++; p++; }
    name[min( len, 63 )] = 0;
    if (*p == '=') *value = _wcstoi64( p + 1, (WCHAR **)&p, 10 );
    else (*value)++;
    *pos = *p == ',' ? p + 1 : p;
    return TRUE;
}

WCHAR *enum_to_string( const struct enumeration *e, LONGLONG i )
{
    const WCHAR *pos = e->members;
    struct text text = { NULL };
    LONGLONG value = 0, rest = i;
    WCHAR name[64];

    while (next_member( &pos, name, &value )) if (value == i) return xstrdup( name );
    if (e->flags)
    {
        for (pos = e->members; next_member( &pos, name, &value ); )
        {
            if (!value || (value & i) != value) continue;
            if (text.len) text_add( &text, L", " );
            text_add( &text, name );
            rest &= ~value;
        }
        if (text.len && !rest) return text.s;
    }
    return format( L"%I64d", i );
}

/* a name, names separated by commas, or a number; also an unambiguous start of a name */
BOOL enum_parse( const struct enumeration *e, const WCHAR *s, LONGLONG *ret )
{
    WCHAR *end, name[64];

    *ret = wcstoll( s, &end, 10 );
    if (end != s && !*end) return TRUE;
    *ret = 0;
    for (;;)
    {
        const WCHAR *comma = wcschr( s, ',' ), *pos = e->members;
        WCHAR *part = trimmed( s, comma ? comma : s + wcslen( s ) );
        LONGLONG value = 0, found = 0;
        unsigned int count = 0;

        if (!*part) return FALSE;
        while (next_member( &pos, name, &value ))
        {
            if (same( name, part )) { found = value; count = 1; break; }
            if (starts_with( name, part )) { found = value; count++; }
        }
        if (count != 1) return FALSE;
        *ret |= found;
        if (!comma) return TRUE;
        s = comma + 1;
    }
}

/* whether a name is that of a type; a generic one may come without its "`1" */
static BOOL names_type( const WCHAR *name, const WCHAR *type )
{
    size_t len = wcscspn( type, L"`" );
    return !wcsnicmp( name, type, len ) && (!name[len] || (type[len] && name[len] == '`'));
}

/* the full name of a type given by any of its names, or NULL; "type[]" keeps its brackets */
const WCHAR *find_type( const WCHAR *name )
{
    const WCHAR *bracket = wcschr( name, '[' ), *full;
    const struct enumeration *e;
    struct script_type *t;
    unsigned int i;

    if (wcschr( name, ',' ) && (!bracket || wcschr( name, ',' ) < bracket))  /* an assembly's name follows */
    {
        const WCHAR *comma = wcschr( name, ',' );
        return find_type( trimmed( name, comma ) );
    }
    if (bracket && bracket > name)
    {
        WCHAR *base = xstrndup( name, bracket - name );
        if (!(full = find_type( base ))) return NULL;
        if (bracket[1] == ']') return format( L"%s%s", full, bracket );
        return full;
    }
    if ((t = find_script_type( name ))) return t->name;
    if ((full = native_type_name( name ))) return full;
    for (i = 0; i < ARRAY_SIZE(types); i++)
    {
        if (names_type( name, types[i].name ) || (types[i].alias && same( name, types[i].alias ))) return types[i].name;
        if (starts_with( types[i].name, L"System." ) && names_type( name, types[i].name + 7 )) return types[i].name;
    }
    for (i = 0; i < ARRAY_SIZE(type_aliases); i++) if (same( name, type_aliases[i].alias )) return type_aliases[i].name;
    if ((e = find_enumeration( name ))) return e->name;
    return NULL;
}

/* PowerShell's short name of a type, or the last part of its name */
const WCHAR *type_alias( const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(types); i++)
        if (same( name, types[i].name ) && types[i].alias && !wcschr( types[i].alias, '.' )) return types[i].alias;
    return short_type( name );
}

const WCHAR *base_type( const WCHAR *name )
{
    struct script_type *t;
    unsigned int i;
    size_t len = wcslen( name );

    if (same( name, L"System.Object" )) return NULL;
    if ((t = find_script_type( name ))) return t->is_enum ? L"System.Enum" : t->base;
    if (native_base_type( name )) return native_base_type( name );
    if (len > 2 && !wcscmp( name + len - 2, L"[]" )) return L"System.Array";
    for (i = 0; i < ARRAY_SIZE(types); i++)
        if (same( name, types[i].name )) return types[i].base ? types[i].base : L"System.Object";
    if (find_enumeration( name )) return L"System.Enum";
    return L"System.Object";
}

BOOL derives_from( const WCHAR *name, const WCHAR *base )
{
    for (; name; name = base_type( name )) if (same( name, base )) return TRUE;
    return FALSE;
}

const WCHAR *const int_types[8] =
{
    L"System.Int32", L"System.Int64", L"System.Byte", L"System.SByte", L"System.Int16", L"System.UInt16",
    L"System.UInt32", L"System.UInt64",
};

const WCHAR *const float_types[3] = { L"System.Double", L"System.Single", L"System.Decimal" };

const WCHAR *type_name( struct value *v )
{
    switch (v->type)
    {
    case V_NULL: return L"null";
    case V_BOOL: return L"System.Boolean";
    case V_CHAR: return L"System.Char";
    case V_INT: return v->enumeration ? v->enumeration->name : int_types[v->kind];
    case V_DOUBLE: return float_types[v->kind];
    case V_STRING: return L"System.String";
    case V_DATE: return L"System.DateTime";
    case V_SPAN: return L"System.TimeSpan";
    case V_ARRAY:
        if (v->list) return v->class_name ? v->class_name : L"System.Collections.ArrayList";
        return v->class_name ? format( L"%s[]", v->class_name ) : L"System.Object[]";
    case V_HASH:
        if (v->class_name) return v->class_name;
        return v->ordered ? L"System.Collections.Specialized.OrderedDictionary" : L"System.Collections.Hashtable";
    case V_OBJECT: return v->class_name;
    case V_BLOCK: return L"System.Management.Automation.ScriptBlock";
    case V_TYPE: return L"System.RuntimeType";
    case V_COM: return L"System.__ComObject";
    }
    return L"System.Object";
}

/* the last part of a type's name */
const WCHAR *short_type( const WCHAR *name )
{
    const WCHAR *dot = wcsrchr( name, '.' );
    return dot ? dot + 1 : name;
}

BOOL is_type( struct value *v, const WCHAR *type )
{
    const WCHAR *name = type_name( v );

    if (v->type == V_NULL) return FALSE;
    if (same( type, L"System.Object" )) return TRUE;
    if (same( type, L"System.Management.Automation.PSObject" ) ||
        same( type, L"System.Management.Automation.PSCustomObject" ))
        return v->type == V_OBJECT && (same( name, custom_object ) || starts_with( name, L"Selected." ));
    if (same( type, L"System.Type" )) return v->type == V_TYPE;
    if (starts_with( type, L"System.Collections.I" ) && wcsstr( L"IEnumerable ICollection IList IDictionary", type + 19 ))
        return v->type == V_HASH ? !same( type + 19, L"IList" ) : v->type == V_ARRAY && !same( type + 19, L"IDictionary" );
    if (v->type == V_ARRAY && !v->list && same( type, L"System.Array" )) return TRUE;
    return derives_from( name, type );
}

/* numbers */

/* the value's decimal digits: 0.d1d2d3... * 10^point */
struct decimal
{
    BOOL negative;
    char digits[40];
    int count, point;
};

static void trim_decimal( struct decimal *n )
{
    while (n->count && n->digits[n->count - 1] == '0') n->count--;
    if (!n->count) n->point = 0;
    n->digits[n->count] = 0;
}

/* keeps count digits, rounding the rest half away from zero */
static void round_decimal( struct decimal *n, int count )
{
    BOOL round_up;

    if (count >= n->count) return;
    if (count < 0) { n->count = 0; trim_decimal( n ); return; }
    round_up = n->digits[count] >= '5';
    n->count = count;
    if (round_up)
    {
        while (n->count && n->digits[n->count - 1] == '9') n->count--;
        if (n->count) n->digits[n->count - 1]++;
        else
        {
            n->digits[n->count++] = '1';
            n->point++;
        }
    }
    trim_decimal( n );
}

static void get_decimal( struct value *v, struct decimal *n )
{
    char buffer[64];

    memset( n, 0, sizeof(*n) );
    if (v->type == V_DOUBLE)
    {
        int digits = v->kind == F_DECIMAL ? 17 : v->kind == F_SINGLE ? 7 : 15;
        double d = fabs( v->d );
        n->negative = v->d < 0;
        if (!d) return;
        if (v->kind == F_DECIMAL)  /* the shortest text that reads back as the same number */
            for (digits = 15; digits < 17; digits++)
            {
                sprintf( buffer, "%.*e", digits - 1, d );
                if (strtod( buffer, NULL ) == d) break;
            }
        sprintf( buffer, "%.*e", digits - 1, d );
        n->digits[0] = buffer[0];
        memcpy( n->digits + 1, buffer + 2, digits - 1 );
        n->count = digits;
        n->point = atoi( strchr( buffer, 'e' ) + 1 ) + 1;
    }
    else
    {
        ULONGLONG u = v->i;
        if (v->type != V_INT || v->kind != I_UINT64)
        {
            n->negative = v->i < 0;
            if (n->negative) u = -u;
        }
        if (!u) return;
        sprintf( n->digits, "%I64u", u );
        n->point = n->count = strlen( n->digits );
    }
    trim_decimal( n );
}

/* the digits with decimals places after the point; group separates thousands */
static void add_fixed( struct text *t, const struct decimal *n, int decimals, BOOL group )
{
    int i;

    if (n->point <= 0) text_char( t, '0' );
    for (i = 0; i < n->point; i++)
    {
        if (group && i && !((n->point - i) % 3)) text_char( t, ',' );
        text_char( t, i < n->count ? n->digits[i] : '0' );
    }
    if (decimals > 0) text_char( t, '.' );
    for (i = 0; i < decimals; i++)
    {
        int at = n->point + i;
        text_char( t, at >= 0 && at < n->count ? n->digits[at] : '0' );
    }
}

static void add_scientific( struct text *t, const struct decimal *n, int decimals, WCHAR letter, int exp_digits )
{
    int i, exp = n->count ? n->point - 1 : 0;
    text_char( t, n->count ? n->digits[0] : '0' );
    if (decimals) text_char( t, '.' );
    for (i = 1; i <= decimals; i++) text_char( t, i < n->count ? n->digits[i] : '0' );
    text_add( t, format( L"%c%c%0*d", letter, exp < 0 ? '-' : '+', exp_digits, abs( exp ) ) );
}

WCHAR *double_to_string( struct value *v )
{
    struct text t = { NULL };
    struct decimal n;

    if (isnan( v->d )) return xstrdup( L"NaN" );
    if (isinf( v->d )) return xstrdup( v->d < 0 ? L"-Infinity" : L"Infinity" );
    get_decimal( v, &n );
    if (n.negative) text_char( &t, '-' );
    if (n.count && v->kind != F_DECIMAL && (n.point > (v->kind == F_SINGLE ? 7 : 15) || n.point < -3))
        add_scientific( &t, &n, n.count - 1, 'E', 2 );
    else add_fixed( &t, &n, max( n.count - n.point, 0 ), FALSE );
    return t.s;
}

/* a custom format such as "#,##0.00" */
static WCHAR *format_custom_number( struct value *v, const WCHAR *fmt )
{
    struct text t = { NULL };
    const WCHAR *p, *sections[3] = { fmt }, *end;
    unsigned int count = 1;
    int int_digits = 0, int_zeros = 0, decimals = 0, zero_decimals = 0, pos, scale = 0, exp_digits = 0;
    BOOL group = FALSE, point = FALSE, seen = FALSE, scientific = FALSE, negative;
    struct decimal n;
    WCHAR quote = 0;

    for (p = fmt; *p && count < 3; p++)
    {
        if (quote) { if (*p == quote) quote = 0; }
        else if (*p == '\'' || *p == '"') quote = *p;
        else if (*p == '\\' && p[1]) p++;
        else if (*p == ';') sections[count++] = p + 1;
    }
    get_decimal( v, &n );
    negative = n.negative;
    if (!n.count && count > 2) fmt = sections[2];
    else if (negative && count > 1 && *sections[1] && *sections[1] != ';') { fmt = sections[1]; negative = FALSE; }

    quote = 0;
    for (p = fmt; *p && (quote || *p != ';'); p++)
    {
        if (quote) { if (*p == quote) quote = 0; continue; }
        if (*p == '\'' || *p == '"') quote = *p;
        else if (*p == '\\' && p[1]) p++;
        else if (*p == '.') point = TRUE;
        else if (*p == '%') scale += 2;
        else if (*p == '0' || *p == '#')
        {
            if (point) { decimals++; if (*p == '0') zero_decimals = decimals; }
            else { int_digits++; if (*p == '0' || int_zeros) int_zeros++; }
        }
        else if (*p == ',' && int_digits && !point)
        {
            if (p[1] == '0' || p[1] == '#') group = TRUE;
            else scale -= 3;
        }
        else if ((*p == 'E' || *p == 'e') && (p[1] == '0' || ((p[1] == '+' || p[1] == '-') && p[2] == '0')))
        {
            scientific = TRUE;
            for (p++; p[1] == '0'; p++) exp_digits++;
            if (*p == '0') exp_digits++;
        }
    }
    end = p;
    if (n.count) n.point += scale;
    if (scientific) round_decimal( &n, int_digits + decimals );
    else round_decimal( &n, n.point + decimals );
    if (!n.count && count > 2 && fmt == sections[0]) fmt = sections[2];
    if (negative && n.count) text_char( &t, '-' );

    /* integer digits are placed from the first placeholder on; further ones come in front */
    pos = max( n.point, 0 );
    if (scientific) pos = int_digits;
    point = FALSE;
    quote = 0;
    {
        int place = int_digits, at = 0;
        for (p = fmt; p < end; p++)
        {
            if (quote) { if (*p == quote) quote = 0; else text_char( &t, *p ); continue; }
            if (*p == '\'' || *p == '"') quote = *p;
            else if (*p == '\\' && p[1]) text_char( &t, *++p );
            else if (*p == '.')
            {
                point = TRUE;
                at = 0;
                if (zero_decimals || n.count > pos) text_char( &t, '.' );
            }
            else if ((*p == '0' || *p == '#') && !point)
            {
                int left = place--, first = seen ? left : max( pos, left ), k;
                seen = TRUE;
                for (k = first; k >= left; k--)  /* digit number k from the point */
                {
                    if (k > pos && k > int_zeros) continue;
                    if (k > pos) text_char( &t, '0' );
                    else text_char( &t, pos - k < n.count ? n.digits[pos - k] : '0' );
                    if (group && k > 1 && !((k - 1) % 3)) text_char( &t, ',' );
                }
            }
            else if (*p == '0' || *p == '#')
            {
                int digit = pos + at, lead = scientific ? 0 : min( n.point, 0 );
                at++;
                if (digit + lead < n.count || at <= zero_decimals)
                    text_char( &t, digit + lead >= 0 && digit + lead < n.count ? n.digits[digit + lead] : '0' );
            }
            else if (*p == ',' && !point && int_digits) continue;
            else if (scientific && (*p == 'E' || *p == 'e'))
            {
                int exp = n.count ? n.point - int_digits : 0;
                text_char( &t, *p );
                if (p[1] == '+' || p[1] == '-')
                {
                    if (exp < 0 || p[1] == '+') text_char( &t, exp < 0 ? '-' : '+' );
                    p++;
                }
                else if (exp < 0) text_char( &t, '-' );
                while (p[1] == '0') p++;
                text_add( &t, format( L"%0*d", exp_digits, abs( exp ) ) );
            }
            else text_char( &t, *p );
        }
    }
    return text_get( &t );
}

WCHAR *format_number( struct value *v, const WCHAR *fmt )
{
    WCHAR letter = fmt[0], type = upper( letter ), *end;
    BOOL is_int = v->type != V_DOUBLE;
    struct text t = { NULL };
    struct decimal n;
    int precision = -1, i;

    if (!*fmt) return to_string( v );
    if (iswalpha( letter ))
    {
        precision = wcstol( fmt + 1, &end, 10 );
        if (end == fmt + 1) precision = -1;
        if (*end) type = 0;
    }
    else type = 0;
    if (type == 'G' && precision <= 0) return to_string( v );
    if (type == 'R') return to_string( v );
    if (!is_int && (isnan( v->d ) || isinf( v->d ))) return to_string( v );
    get_decimal( v, &n );

    switch (type)
    {
    case 'D':
        if (!is_int) break;
        if (n.negative) text_char( &t, '-' );
        for (i = max( n.point, 1 ); i < precision; i++) text_char( &t, '0' );
        add_fixed( &t, &n, 0, FALSE );
        return t.s;
    case 'X':
    {
        static const int widths[] = { 8, 16, 2, 2, 4, 4, 8, 16 };
        WCHAR *hex;
        if (!is_int) break;
        hex = format( letter == 'X' ? L"%0*I64X" : L"%0*I64x", max( precision, 1 ), v->i );
        if (v->i < 0 && v->type == V_INT && wcslen( hex ) > widths[v->kind]) hex += wcslen( hex ) - widths[v->kind];
        return hex;
    }
    case 'F': case 'N': case 'P': case 'C':
        if (precision < 0) precision = 2;
        if (type == 'P' && n.count) n.point += 2;
        round_decimal( &n, n.point + precision );
        if (n.negative && n.count) text_char( &t, type == 'C' ? '(' : '-' );
        if (type == 'C') text_char( &t, '$' );
        add_fixed( &t, &n, precision, type != 'F' );
        if (type == 'P') text_add( &t, L" %" );
        if (type == 'C' && n.negative && n.count) text_char( &t, ')' );
        return t.s;
    case 'E':
        if (precision < 0) precision = 6;
        round_decimal( &n, precision + 1 );
        if (n.negative) text_char( &t, '-' );
        add_scientific( &t, &n, precision, letter, 3 );
        return t.s;
    case 'G':
        round_decimal( &n, precision );
        if (n.negative) text_char( &t, '-' );
        if (n.count && (n.point > precision || n.point < -3))
            add_scientific( &t, &n, n.count - 1, letter == 'G' ? 'E' : 'e', 2 );
        else add_fixed( &t, &n, max( n.count - n.point, 0 ), FALSE );
        return t.s;
    case 0:
        return format_custom_number( v, fmt );
    }
    throw_error( L"System.FormatException", L"InvalidOperation", L"FormatError", null,
                 L"Error formatting a string: Format specifier was invalid.." );
}

/* a number as a script or a string writes it: 12, 0x1F, 1.5, 2e3, with the suffixes l, d, kb, mb, gb, tb and pb;
 * *end is set behind it */
struct value *parse_number( const WCHAR *s, const WCHAR **end )
{
    static const struct { const WCHAR *name; int shift; } units[] =
        { { L"kb", 10 }, { L"mb", 20 }, { L"gb", 30 }, { L"tb", 40 }, { L"pb", 50 } };
    const WCHAR *p = s, *start;
    struct value *v;
    unsigned int i;
    BOOL negative = FALSE, real = FALSE, as_long = FALSE, as_decimal = FALSE;
    LONGLONG n = 0;
    double d = 0;

    *end = s;
    if (*p == '+' || *p == '-') negative = *p++ == '-';
    start = p;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && iswxdigit( p[2] ))
    {
        ULONGLONG u = 0;
        unsigned int digits = 0;
        for (p += 2; iswxdigit( *p ); p++)
        {
            u = u * 16 + (*p <= '9' ? *p - '0' : lower( *p ) - 'a' + 10);
            if (u || digits) digits++;
        }
        if (digits > 16) return NULL;
        n = digits <= 8 ? (int)u : (LONGLONG)u;  /* 0xFFFFFFFF is -1 */
        d = n;
    }
    else
    {
        ULONGLONG u = 0;
        while (iswdigit( *p ) && *p < 128)
        {
            if (u > ((ULONGLONG)LLONG_MAX - (*p - '0')) / 10) real = TRUE;
            u = u * 10 + *p++ - '0';
        }
        if (*p == '.' && iswdigit( p[1] )) { real = TRUE; for (p++; iswdigit( *p ); p++) ; }
        else if (*p == '.' && p > start && p[1] != '.' && !is_name_char( p[1] )) { real = TRUE; p++; }
        if (p == start) return NULL;
        if ((*p == 'e' || *p == 'E') && (iswdigit( p[1] ) || ((p[1] == '+' || p[1] == '-') && iswdigit( p[2] ))))
        {
            real = TRUE;
            for (p += 2; iswdigit( *p ); p++) ;
        }
        n = u;
        d = wcstod( start, NULL );
    }
    if (*p == 'l' || *p == 'L') { as_long = TRUE; p++; }
    else if (*p == 'd' || *p == 'D') { as_decimal = TRUE; p++; }
    for (i = 0; i < ARRAY_SIZE(units); i++)
    {
        if (!starts_with( p, units[i].name )) continue;
        p += 2;
        d *= (double)((LONGLONG)1 << units[i].shift);
        if (!real && n > (LLONG_MAX >> units[i].shift)) real = TRUE;
        n <<= units[i].shift;
        break;
    }
    *end = p;
    if (as_decimal || (real && !as_long))
    {
        v = new_double( negative ? -d : d );
        if (as_decimal) v->kind = F_DECIMAL;
        return v;
    }
    if (real) n = d;
    if (negative) n = -n;
    return as_long ? new_number( n, I_INT64 ) : new_int( n );
}

/* the number a string holds, NULL if it is not one */
static struct value *string_to_number( const WCHAR *s )
{
    const WCHAR *end;
    struct value *v;

    while (iswspace( *s )) s++;
    if (!*s) return new_int( 0 );
    if (!(v = parse_number( s, &end ))) return NULL;
    while (iswspace( *end )) end++;
    return *end ? NULL : v;
}

/* dates: ticks of 100 ns since the year 1 */

const WCHAR *const month_names[] = { L"January", L"February", L"March", L"April", L"May", L"June", L"July",
                                            L"August", L"September", L"October", L"November", L"December" };
static const WCHAR *const day_names[] = { L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday",
                                          L"Saturday" };

/* days since 1 January of the year 1 */
LONGLONG days_before( int year, int month )
{
    static const int days[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    LONGLONG y = year - 1;
    BOOL leap = !(year % 4) && (year % 100 || !(year % 400));
    return y * 365 + y / 4 - y / 100 + y / 400 + days[month - 1] + (leap && month > 2);
}

int days_in_month( int year, int month )
{
    return month == 12 ? 31 : days_before( year, month + 1 ) - days_before( year, month );
}

LONGLONG make_ticks( int year, int month, int day, int hour, int minute, int second )
{
    return (days_before( year, month ) + day - 1) * TICKS_PER_DAY +
           (hour * 3600 + minute * 60 + second) * TICKS_PER_SECOND;
}

void get_date( LONGLONG ticks, struct date *d )
{
    LONGLONG days = ticks / TICKS_PER_DAY, rest = ticks % TICKS_PER_DAY;

    d->year = days * 400 / 146097 + 1;
    while (days < days_before( d->year, 1 )) d->year--;
    while (days >= days_before( d->year + 1, 1 )) d->year++;
    for (d->month = 1; d->month < 12 && days >= days_before( d->year, d->month + 1 ); d->month++) ;
    d->day = days - days_before( d->year, d->month ) + 1;
    d->weekday = (days + 1) % 7;
    d->hour = rest / (3600 * TICKS_PER_SECOND);
    d->minute = rest / (60 * TICKS_PER_SECOND) % 60;
    d->second = rest / TICKS_PER_SECOND % 60;
    d->fraction = rest % TICKS_PER_SECOND;
}

LONGLONG utc_to_local( LONGLONG ticks )
{
    FILETIME ft;
    SYSTEMTIME utc, local;
    LONGLONG t = ticks - FILETIME_EPOCH, u, l;

    ft.dwLowDateTime = t;
    ft.dwHighDateTime = t >> 32;
    if (t < 0 || !FileTimeToSystemTime( &ft, &utc ) || !SystemTimeToTzSpecificLocalTime( NULL, &utc, &local )) return ticks;
    u = make_ticks( utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond );
    l = make_ticks( local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond );
    return ticks + l - u;
}

LONGLONG local_to_utc( LONGLONG ticks )
{
    LONGLONG guess = ticks - (utc_to_local( ticks ) - ticks);
    return ticks - (utc_to_local( guess ) - guess);
}

LONGLONG utc_now(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime( &ft );
    return FILETIME_EPOCH + ft.dwLowDateTime + ((LONGLONG)ft.dwHighDateTime << 32);
}

struct value *file_date( const FILETIME *ft, BOOL utc )
{
    LONGLONG ticks = FILETIME_EPOCH + ft->dwLowDateTime + ((LONGLONG)ft->dwHighDateTime << 32);
    return utc ? new_date( ticks, D_UTC ) : new_date( utc_to_local( ticks ), D_LOCAL );
}

void date_to_filetime( struct value *v, FILETIME *ft )
{
    LONGLONG ticks = (v->kind == D_UTC ? v->i : local_to_utc( v->i )) - FILETIME_EPOCH;
    ft->dwLowDateTime = ticks;
    ft->dwHighDateTime = ticks >> 32;
}

WCHAR *format_date( struct value *v, const WCHAR *fmt )
{
    static const struct { WCHAR letter; const WCHAR *fmt; } standard[] =
    {
        { 'd', L"M/d/yyyy" }, { 'D', L"dddd, MMMM d, yyyy" }, { 't', L"h:mm tt" }, { 'T', L"h:mm:ss tt" },
        { 'f', L"dddd, MMMM d, yyyy h:mm tt" }, { 'F', L"dddd, MMMM d, yyyy h:mm:ss tt" }, { 'g', L"M/d/yyyy h:mm tt" },
        { 'G', L"M/d/yyyy h:mm:ss tt" }, { 'm', L"MMMM d" }, { 'M', L"MMMM d" }, { 'y', L"MMMM yyyy" },
        { 'Y', L"MMMM yyyy" }, { 's', L"yyyy-MM-ddTHH:mm:ss" }, { 'u', L"yyyy-MM-dd HH:mm:ssZ" },
        { 'o', L"yyyy-MM-ddTHH:mm:ss.fffffffK" }, { 'O', L"yyyy-MM-ddTHH:mm:ss.fffffffK" },
        { 'r', L"ddd, dd MMM yyyy HH:mm:ss 'GMT'" }, { 'R', L"ddd, dd MMM yyyy HH:mm:ss 'GMT'" },
    };
    struct text t = { NULL };
    struct date d;
    unsigned int i;
    int n, offset = 0;

    if (!*fmt) fmt = L"G";
    if (!fmt[1])
        for (i = 0; i < ARRAY_SIZE(standard); i++) if (fmt[0] == standard[i].letter) { fmt = standard[i].fmt; break; }
    get_date( v->i, &d );
    if (v->kind != D_UTC) offset = (v->i - local_to_utc( v->i )) / (60 * TICKS_PER_SECOND);

    while (*fmt)
    {
        WCHAR c = *fmt;
        if (c == '\'' || c == '"')
        {
            for (fmt++; *fmt && *fmt != c; fmt++) text_char( &t, *fmt );
            if (*fmt) fmt++;
            continue;
        }
        if (c == '\\' && fmt[1]) { text_char( &t, fmt[1] ); fmt += 2; continue; }
        if (c == '%') { fmt++; continue; }
        for (n = 1; fmt[n] == c; n++) ;
        fmt += n;
        switch (c)
        {
        case 'y': text_add( &t, n <= 2 ? format( L"%0*d", n, d.year % 100 ) : format( L"%0*d", n, d.year ) ); break;
        case 'M':
            if (n <= 2) text_add( &t, format( L"%0*d", n, d.month ) );
            else text_add_len( &t, month_names[d.month - 1], n == 3 ? 3 : wcslen( month_names[d.month - 1] ) );
            break;
        case 'd':
            if (n <= 2) text_add( &t, format( L"%0*d", n, d.day ) );
            else text_add_len( &t, day_names[d.weekday], n == 3 ? 3 : wcslen( day_names[d.weekday] ) );
            break;
        case 'H': text_add( &t, format( L"%0*d", min( n, 2 ), d.hour ) ); break;
        case 'h': text_add( &t, format( L"%0*d", min( n, 2 ), d.hour % 12 ? d.hour % 12 : 12 ) ); break;
        case 'm': text_add( &t, format( L"%0*d", min( n, 2 ), d.minute ) ); break;
        case 's': text_add( &t, format( L"%0*d", min( n, 2 ), d.second ) ); break;
        case 'f': text_add_len( &t, format( L"%07d", d.fraction ), min( n, 7 ) ); break;
        case 'F':
        {
            WCHAR *fraction = xstrndup( format( L"%07d", d.fraction ), min( n, 7 ) );
            size_t len = wcslen( fraction );
            while (len && fraction[len - 1] == '0') len--;
            text_add_len( &t, fraction, len );
            break;
        }
        case 't': text_add_len( &t, d.hour < 12 ? L"AM" : L"PM", min( n, 2 ) ); break;
        case 'z':
            if (n < 3) text_add( &t, format( L"%c%0*d", offset < 0 ? '-' : '+', n, abs( offset ) / 60 ) );
            else text_add( &t, format( L"%c%02d:%02d", offset < 0 ? '-' : '+', abs( offset ) / 60, abs( offset ) % 60 ) );
            break;
        case 'K':
            if (v->kind == D_UTC) text_char( &t, 'Z' );
            else if (v->kind == D_LOCAL)
                text_add( &t, format( L"%c%02d:%02d", offset < 0 ? '-' : '+', abs( offset ) / 60, abs( offset ) % 60 ) );
            break;
        case 'g': text_add( &t, L"A.D." ); break;
        default: while (n--) text_char( &t, c ); break;
        }
    }
    return text_get( &t );
}

BOOL parse_int( const WCHAR **p, int min_digits, int max_digits, int *ret )
{
    int digits = 0;
    *ret = 0;
    while (digits < max_digits && iswdigit( **p )) { *ret = *ret * 10 + *(*p)++ - '0'; digits++; }
    return digits >= min_digits;
}

/* a time "hh:mm[:ss[.fff]] [AM|PM]" at *p, as ticks */
static BOOL parse_time( const WCHAR **p, LONGLONG *ticks )
{
    int hour, minute, second = 0;
    LONGLONG fraction = 0, unit = TICKS_PER_SECOND / 10;

    if (!parse_int( p, 1, 2, &hour )) return FALSE;
    if (**p == ':')
    {
        (*p)++;
        if (!parse_int( p, 2, 2, &minute )) return FALSE;
        if (**p == ':')
        {
            (*p)++;
            if (!parse_int( p, 2, 2, &second )) return FALSE;
            if (**p == '.' && iswdigit( (*p)[1] ))
                for ((*p)++; iswdigit( **p ); (*p)++) { fraction += (**p - '0') * unit; unit /= 10; }
        }
    }
    else minute = 0;
    while (**p == ' ') (*p)++;
    if (starts_with( *p, L"AM" ) || starts_with( *p, L"PM" ))
    {
        if (hour > 12) return FALSE;
        hour = hour % 12 + (upper( **p ) == 'P' ? 12 : 0);
        *p += 2;
    }
    if (hour > 23 || minute > 59 || second > 59) return FALSE;
    *ticks = (hour * 3600 + minute * 60 + second) * TICKS_PER_SECOND + fraction;
    return TRUE;
}

struct value *string_to_date( const WCHAR *s )
{
    const WCHAR *p = s;
    int year, month, day;
    LONGLONG ticks, time = 0;
    enum date_kind kind = D_UNSPECIFIED;
    BOOL ok = FALSE;
    DATE date;
    BSTR bstr;
    HRESULT hr;

    while (iswspace( *p )) p++;
    if (parse_int( &p, 4, 4, &year ) && (*p == '-' || *p == '/'))
    {
        p++;
        ok = parse_int( &p, 1, 2, &month ) && (*p == '-' || *p == '/') && (p++, parse_int( &p, 1, 2, &day ));
    }
    else
    {
        p = s;
        while (iswspace( *p )) p++;
        if (parse_int( &p, 1, 2, &month ) && (*p == '/' || *p == '-'))
        {
            p++;
            if (parse_int( &p, 1, 2, &day ))
            {
                if (*p == '/' || *p == '-')
                {
                    p++;
                    ok = parse_int( &p, 2, 4, &year );
                    if (year < 100) year += year < 30 ? 2000 : 1900;
                }
                else
                {
                    struct date now;
                    get_date( utc_to_local( utc_now() ), &now );
                    year = now.year;
                    ok = TRUE;
                }
            }
        }
    }
    if (ok && year >= 1 && month >= 1 && month <= 12 && day >= 1 && day <= days_in_month( year, month ))
    {
        ticks = make_ticks( year, month, day, 0, 0, 0 );
        if (*p == 'T' || *p == ' ') p++;
        while (*p == ' ') p++;
        if (!*p || parse_time( &p, &time ))
        {
            ticks += time;
            if (*p == 'Z') { p++; ticks = utc_to_local( ticks ); kind = D_LOCAL; }
            else if ((*p == '+' || *p == '-') && iswdigit( p[1] ))
            {
                int hours, minutes = 0, sign = *p++ == '-' ? -1 : 1;
                parse_int( &p, 1, 2, &hours );
                if (*p == ':') p++;
                parse_int( &p, 0, 2, &minutes );
                ticks = utc_to_local( ticks - sign * (hours * 60 + minutes) * 60 * TICKS_PER_SECOND );
                kind = D_LOCAL;
            }
            while (iswspace( *p )) p++;
            if (!*p) return new_date( ticks, kind );
        }
    }
    p = s;
    while (iswspace( *p )) p++;
    if (wcschr( p, ':' ) && parse_time( &p, &time ) && !*p)
    {
        ticks = utc_to_local( utc_now() );
        return new_date( ticks - ticks % TICKS_PER_DAY + time, D_UNSPECIFIED );
    }
    if (!*s) return NULL;
    bstr = SysAllocString( s );
    hr = VarDateFromStr( bstr, MAKELCID( MAKELANGID( LANG_ENGLISH, SUBLANG_ENGLISH_US ), SORT_DEFAULT ), 0, &date );
    SysFreeString( bstr );
    if (FAILED(hr)) return NULL;
    return new_date( make_ticks( 1899, 12, 30, 0, 0, 0 ) + llround( date * 86400 ) * TICKS_PER_SECOND, D_UNSPECIFIED );
}

WCHAR *span_to_string( LONGLONG ticks )
{
    ULONGLONG u = ticks < 0 ? -ticks : ticks;
    struct text t = { NULL };
    if (ticks < 0) text_char( &t, '-' );
    if (u >= TICKS_PER_DAY) text_add( &t, format( L"%I64u.", u / TICKS_PER_DAY ) );
    text_add( &t, format( L"%02d:%02d:%02d", (int)(u / (3600 * TICKS_PER_SECOND) % 24),
                          (int)(u / (60 * TICKS_PER_SECOND) % 60), (int)(u / TICKS_PER_SECOND % 60) ) );
    if (u % TICKS_PER_SECOND) text_add( &t, format( L".%07d", (int)(u % TICKS_PER_SECOND) ) );
    return t.s;
}

/* [days.]hours:minutes[:seconds[.fraction]], or days */
struct value *string_to_span( const WCHAR *s )
{
    const WCHAR *p = s;
    LONGLONG days = 0, time = 0;
    BOOL negative = FALSE;
    WCHAR *end;

    if (*p == '-') { negative = TRUE; p++; }
    if (!iswdigit( *p )) return NULL;
    days = wcstol( p, &end, 10 );
    if (*end == '.') p = end + 1;
    else if (*end == ':') days = 0;
    else if (!*end) p = end;
    else return NULL;
    if (*p && (!parse_time( &p, &time ) || *p)) return NULL;
    time += days * TICKS_PER_DAY;
    return new_span( negative ? -time : time );
}

/* conversions */

BOOL to_bool( struct value *v )
{
    switch (v->type)
    {
    case V_NULL: return FALSE;
    case V_BOOL: case V_CHAR: case V_INT: return v->i != 0;
    case V_DOUBLE: return v->d != 0;
    case V_STRING: return v->len != 0;
    case V_ARRAY:
        if (v->count == 1) return to_bool( item( v, 0 ) );
        return v->count || v->list;
    default: return TRUE;
    }
}

WCHAR *to_string( struct value *v )
{
    unsigned int i;

    switch (v->type)
    {
    case V_NULL: return xstrdup( L"" );
    case V_BOOL: return xstrdup( v->i ? L"True" : L"False" );
    case V_CHAR: { WCHAR c = v->i; return xstrndup( &c, 1 ); }
    case V_INT:
        if (v->enumeration) return enum_to_string( v->enumeration, v->i );
        return format( v->kind == I_UINT64 ? L"%I64u" : L"%I64d", v->i );
    case V_DOUBLE: return double_to_string( v );
    case V_STRING: return v->s;
    case V_DATE: return format_date( v, L"MM/dd/yyyy HH:mm:ss" );
    case V_SPAN: return span_to_string( v->i );
    case V_ARRAY:
    {
        struct text t = { NULL };
        WCHAR *separator = output_separator();
        for (i = 0; i < v->count; i++)
        {
            struct value *one = item( v, i );
            if (i) text_add( &t, separator );
            text_add( &t, one->type == V_ARRAY ? type_name( one ) : to_string( one ) );
        }
        return text_get( &t );
    }
    case V_OBJECT:
        if (v->obj->text) return v->obj->text;
        if (is_script_instance( v )) return script_to_string( v );
        if (same( v->class_name, custom_object ) || starts_with( v->class_name, L"Selected." ))
        {
            struct text t = { NULL };
            text_add( &t, L"@{" );
            for (i = 0; i < v->obj->count; i++)
            {
                struct property *prop = &v->obj->props[i];
                if (prop->kind == P_METHOD) continue;
                if (t.len > 2) text_add( &t, L"; " );
                text_add( &t, prop->name );
                text_char( &t, '=' );
                text_add( &t, to_string( member_of( v, prop->name ) ) );
            }
            text_char( &t, '}' );
            return t.s;
        }
        if (derives_from( v->class_name, L"System.Exception" ) && object_get( v, L"Message" ))
        {
            struct value *inner = object_get( v, L"InnerException" );
            if (inner && inner->type == V_OBJECT)
                return format( L"%s: %s ---> %s\r\n   --- End of inner exception stack trace ---", v->class_name,
                               to_string( object_get( v, L"Message" ) ), to_string( inner ) );
            return format( L"%s: %s", v->class_name, to_string( object_get( v, L"Message" ) ) );
        }
        if (same( v->class_name, L"System.Management.Automation.ErrorRecord" ))
            return to_string( member_of( object_get( v, L"Exception" ), L"Message" ) );
        return xstrdup( v->class_name );
    case V_HASH: return xstrdup( type_name( v ) );
    case V_BLOCK: return block_text( v );
    case V_TYPE: return v->s;
    case V_COM: return xstrdup( L"System.__ComObject" );
    }
    return xstrdup( L"" );
}

/* the value as a V_INT or V_DOUBLE, NULL if it is not a number */
struct value *as_number( struct value *v )
{
    switch (v->type)
    {
    case V_NULL: return new_int( 0 );
    case V_BOOL: case V_CHAR: return new_int( v->i );
    case V_INT: case V_DOUBLE: return v;
    case V_STRING: return string_to_number( v->s );
    case V_ARRAY: return v->count == 1 ? as_number( item( v, 0 ) ) : NULL;
    case V_OBJECT:
        if (is_pointer( v )) return new_number( v->obj->num, same( v->class_name, L"System.UIntPtr" ) ? I_UINT64 : I_INT64 );
        return NULL;
    default: return NULL;
    }
}

struct value *to_number( struct value *v )
{
    struct value *n = as_number( v );
    if (!n) throw_convert( v, L"System.Int32", v->type == V_STRING ? L"Input string was not in a correct format." : NULL );
    return n;
}

double to_double( struct value *v )
{
    struct value *n = to_number( v );
    if (n->type == V_DOUBLE) return n->d;
    return n->kind == I_UINT64 ? (double)(ULONGLONG)n->i : (double)n->i;
}

/* integers round half to even */
LONGLONG round_even( double d )
{
    double r = floor( d + 0.5 );
    if (r - d == 0.5 && fmod( r, 2 )) r--;
    return r;
}

LONGLONG to_int( struct value *v )
{
    struct value *n = to_number( v );
    return n->type == V_DOUBLE ? round_even( n->d ) : n->i;
}

struct value *convert_int( struct value *v, enum int_kind kind )
{
    static const struct { LONGLONG min, max; } ranges[] =
    {
        { INT_MIN, INT_MAX }, { LLONG_MIN, LLONG_MAX }, { 0, 255 }, { -128, 127 }, { -32768, 32767 }, { 0, 65535 },
        { 0, 0xffffffff }, { 0, LLONG_MAX },
    };
    static const WCHAR *const names[] = { L"an Int32", L"an Int64", L"an unsigned byte", L"a signed byte", L"an Int16",
                                          L"a UInt16", L"a UInt32", L"a UInt64" };
    struct value *n = as_number( v );

    if (!n)
        throw_convert( v, int_types[kind], v->type == V_STRING ? L"Input string was not in a correct format." : NULL );
    if (n->type == V_DOUBLE && (n->d > 9.3e18 || n->d < -9.3e18 || isnan( n->d )))
        throw_convert( v, int_types[kind], format( L"Value was either too large or too small for %s.", names[kind] ) );
    if (n->type == V_INT && n->kind == kind && !n->enumeration) return n;
    {
        LONGLONG i = n->type == V_DOUBLE ? round_even( n->d ) : n->i;
        if (i < ranges[kind].min || i > ranges[kind].max)
            throw_convert( v, int_types[kind], format( L"Value was either too large or too small for %s.", names[kind] ) );
        return new_number( i, kind );
    }
}
