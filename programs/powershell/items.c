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

/* provider paths: files, registry keys, environment variables, variables, functions and aliases */

static const WCHAR *const provider_names[] = { L"FileSystem", L"Registry", L"Environment", L"Variable", L"Function",
                                               L"Alias" };

static const struct { const WCHAR *name, *drive; HKEY key; } hives[] =
{
    { L"HKEY_LOCAL_MACHINE", L"HKLM", HKEY_LOCAL_MACHINE }, { L"HKEY_CURRENT_USER", L"HKCU", HKEY_CURRENT_USER },
    { L"HKEY_CLASSES_ROOT", NULL, HKEY_CLASSES_ROOT }, { L"HKEY_CURRENT_CONFIG", NULL, HKEY_CURRENT_CONFIG },
    { L"HKEY_USERS", NULL, HKEY_USERS }, { L"HKEY_PERFORMANCE_DATA", NULL, HKEY_PERFORMANCE_DATA },
};

static struct value *user_drives;       /* New-PSDrive: name -> root with its provider */
static WCHAR *other_location;           /* Set-Location to another provider, NULL: the current directory */

void set_registry_path( struct path *p, const WCHAR *s )
{
    unsigned int i;
    size_t len;
    WCHAR *name, *q;

    p->provider = P_REGISTRY;
    while (*s == '\\' || *s == '/') s++;
    name = xstrdup( s );
    for (q = name; *q; q++) if (*q == '/') *q = '\\';
    while (q > name && q[-1] == '\\') *--q = 0;
    len = wcscspn( name, L"\\" );
    if (len && name[len - 1] == ':') { name[len - 1] = 0; name = format( L"%s%s", name, name + len ); len--; }
    for (i = 0; i < ARRAY_SIZE(hives); i++)
    {
        if (wcslen( hives[i].name ) == len && starts_with( name, hives[i].name )) ;
        else if (!hives[i].drive || wcslen( hives[i].drive ) != len || !starts_with( name, hives[i].drive )) continue;
        p->root = hives[i].key;
        p->subkey = xstrdup( name[len] ? name + len + 1 : L"" );
        p->name = format( *p->subkey ? L"%s\\%s" : L"%s", hives[i].name, p->subkey );
        return;
    }
    p->name = name;
    p->subkey = L"";
}

WCHAR *full_path( const WCHAR *s )
{
    DWORD size = GetFullPathNameW( s, 0, NULL, NULL );
    WCHAR *ret = alloc_text( size );
    GetFullPathNameW( s, size, ret, NULL );
    return ret;
}

/* what a path of any provider names; throws when its drive does not exist */
static struct path parse_path( const WCHAR *s )
{
    struct path p = { P_FILES };
    const WCHAR *colon, *sep = wcsstr( s, L"::" );
    WCHAR *drive;
    size_t len;

    if (sep)
    {
        const WCHAR *name = wcsrchr( xstrndup( s, sep - s ), '\\' );
        WCHAR *provider = name ? xstrdup( name + 1 ) : xstrndup( s, sep - s );
        if (same( provider, L"Registry" )) { set_registry_path( &p, sep + 2 ); return p; }
        if (same( provider, L"FileSystem" )) s = sep + 2;
        else return parse_path( format( L"%s:%s", same( provider, L"Environment" ) ? L"Env" : provider, sep + 2 ) );
    }
    colon = wcschr( s, ':' );
    if (!sep && other_location && !colon && s[0] != '\\' && !(s[0] == '/' && s[1] == '/'))
    {
        const WCHAR *base = other_location;
        while (s[0] == '.' && (s[1] == '\\' || s[1] == '/' || !s[1])) s += s[1] ? 2 : 1;
        while (s[0] == '.' && s[1] == '.')
        {
            const WCHAR *slash = wcsrchr( base, '\\' );
            if (slash) base = xstrndup( base, slash - base );
            s += s[2] ? 3 : 2;
        }
        return parse_path( *s ? format( L"%s\\%s", base, s ) : base );
    }
    if (colon && colon - s > 1)
    {
        static const struct { const WCHAR *drive; enum provider provider; } drives[] =
            { { L"Env", P_ENV }, { L"Variable", P_VARIABLE }, { L"Function", P_FUNCTION }, { L"Alias", P_ALIAS } };
        unsigned int i;
        struct value *root;

        drive = xstrndup( s, colon - s );
        s = colon + 1;
        while (*s == '\\' || *s == '/') s++;
        p.drive = drive;
        for (i = 0; i < ARRAY_SIZE(hives); i++)
            if (hives[i].drive && same( drive, hives[i].drive ))
            {
                set_registry_path( &p, format( L"%s\\%s", hives[i].name, s ) );
                return p;
            }
        for (i = 0; i < ARRAY_SIZE(drives); i++)
            if (same( drive, drives[i].drive ))
            {
                p.provider = drives[i].provider;
                p.name = xstrdup( s );
                return p;
            }
        if (user_drives && (root = hash_get( user_drives, drive )))
        {
            p = parse_path( *s ? format( L"%s\\%s", to_string( root ), s ) : to_string( root ) );
            p.drive = drive;
            return p;
        }
        throw_error( L"System.Management.Automation.DriveNotFoundException", L"ObjectNotFound", L"DriveNotFound",
                     new_string( drive ),
                     L"Cannot find drive. A drive with the name '%s' does not exist.", drive );
    }
    if (s[0] == '~' && (!s[1] || s[1] == '\\' || s[1] == '/'))
        s = format( L"%s%s", to_string( get_variable( L"HOME" ) ), s + 1 );
    p.name = full_path( *s ? s : L"." );
    len = wcslen( p.name );
    if (len > 3 && p.name[len - 1] == '\\') p.name[len - 1] = 0;
    return p;
}

WCHAR *join_path( const WCHAR *a, const WCHAR *b )
{
    size_t len = wcslen( a );
    while (*b == '\\' || *b == '/') b++;
    if (!len) return format( L"\\%s", b );
    return format( a[len - 1] == '\\' || a[len - 1] == '/' ? L"%s%s" : L"%s\\%s", a, b );
}

struct value *location(void)
{
    struct value *v = new_object( L"System.Management.Automation.PathInfo" );
    WCHAR *path = other_location ? other_location : current_directory();
    const WCHAR *colon = wcschr( path, ':' );
    v->obj->text = path;
    object_set( v, L"Drive", new_string_len( path, colon ? colon - path : 0 ) );
    object_set( v, L"Provider", new_string( other_location ? provider_names[parse_path( path ).provider] :
                                            L"FileSystem" ) );
    object_set( v, L"ProviderPath", new_string( path ) );
    object_set( v, L"Path", new_string( path ) );
    return v;
}

/* items of the file system */

const WCHAR *path_name( const WCHAR *path )
{
    const WCHAR *p = path + wcslen( path ), *end = p;
    while (p > path && (p[-1] == '\\' || p[-1] == '/')) p--;
    end = p;
    while (p > path && p[-1] != '\\' && p[-1] != '/' && p[-1] != ':') p--;
    if (p == end) return path;
    return *end ? xstrndup( p, end - p ) : p;
}

/* the directory a path is in; "" if none */
WCHAR *path_parent( const WCHAR *path )
{
    const WCHAR *p = path + wcslen( path );
    while (p > path && (p[-1] == '\\' || p[-1] == '/')) p--;
    while (p > path && p[-1] != '\\' && p[-1] != '/') p--;
    if (p == path) return xstrdup( L"" );
    while (p > path + 1 && (p[-1] == '\\' || p[-1] == '/') && p[-2] != ':') p--;
    if (p == path + wcslen( path )) return xstrdup( L"" );
    return xstrndup( path, p - path );
}

const WCHAR *path_extension( const WCHAR *name )
{
    const WCHAR *dot = wcsrchr( name, '.' );
    return dot && !wcspbrk( dot, L"\\/:" ) && dot[1] ? dot : L"";
}

/* a FileInfo or DirectoryInfo; text is what its ToString() returns */
struct value *new_file( const WCHAR *path, const WCHAR *text, const WIN32_FIND_DATAW *find )
{
    struct file_data *data = xalloc( sizeof(*data) );
    struct value *v;
    BOOL directory;

    data->path = xstrdup( path );
    if (find)
    {
        data->exists = TRUE;
        data->attr.dwFileAttributes = find->dwFileAttributes;
        data->attr.ftCreationTime = find->ftCreationTime;
        data->attr.ftLastAccessTime = find->ftLastAccessTime;
        data->attr.ftLastWriteTime = find->ftLastWriteTime;
        data->attr.nFileSizeLow = find->nFileSizeLow;
        data->attr.nFileSizeHigh = find->nFileSizeHigh;
    }
    else data->exists = GetFileAttributesExW( path, GetFileExInfoStandard, &data->attr );
    directory = data->exists && data->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    v = new_object( directory ? L"System.IO.DirectoryInfo" : L"System.IO.FileInfo" );
    v->obj->class = directory ? &directory_class : &file_class;
    v->obj->data = data;
    v->obj->text = xstrdup( text );
    return v;
}

struct value *file_version_info( const WCHAR *path )
{
    static const WCHAR *const names[] = { L"CompanyName", L"FileDescription", L"FileVersion", L"InternalName",
                                          L"LegalCopyright",
                                          L"OriginalFilename", L"ProductName", L"ProductVersion", L"Comments" };
    struct value *v = new_object( L"System.Diagnostics.FileVersionInfo" );
    DWORD dummy, size = GetFileVersionInfoSizeW( path, &dummy );
    BYTE *data = xalloc_data( size + 1 );
    VS_FIXEDFILEINFO *info = NULL;
    struct { WORD language, codepage; } *translation;
    unsigned int i;
    UINT len;
    WCHAR *s;

    object_set( v, L"FileName", new_string( path ) );
    if (!size || !GetFileVersionInfoW( path, 0, size, data )) size = 0;
    for (i = 0; i < ARRAY_SIZE(names); i++)
    {
        struct value *text = null;
        if (size && VerQueryValueW( data, L"\\VarFileInfo\\Translation", (void **)&translation, &len ) &&
            len >= sizeof(*translation) &&
            VerQueryValueW( data, format( L"\\StringFileInfo\\%04x%04x\\%s", translation->language, translation->codepage,
                                          names[i] ),
                            (void **)&s, &len ) && len) text = new_string( s );
        object_set( v, names[i], text );
    }
    if (size) VerQueryValueW( data, L"\\", (void **)&info, &len );
    object_set( v, L"FileMajorPart", new_int( info ? HIWORD( info->dwFileVersionMS ) : 0 ) );
    object_set( v, L"FileMinorPart", new_int( info ? LOWORD( info->dwFileVersionMS ) : 0 ) );
    object_set( v, L"FileBuildPart", new_int( info ? HIWORD( info->dwFileVersionLS ) : 0 ) );
    object_set( v, L"FilePrivatePart", new_int( info ? LOWORD( info->dwFileVersionLS ) : 0 ) );
    object_set( v, L"ProductMajorPart", new_int( info ? HIWORD( info->dwProductVersionMS ) : 0 ) );
    object_set( v, L"ProductMinorPart", new_int( info ? LOWORD( info->dwProductVersionMS ) : 0 ) );
    object_set( v, L"ProductBuildPart", new_int( info ? HIWORD( info->dwProductVersionLS ) : 0 ) );
    object_set( v, L"ProductPrivatePart", new_int( info ? LOWORD( info->dwProductVersionLS ) : 0 ) );
    return v;
}

/* the properties PowerShell adds to a provider's items */
static struct value *provider_property( enum provider provider, const WCHAR *path, BOOL container, const WCHAR *name )
{
    const WCHAR *prefix = provider == P_REGISTRY ? L"Microsoft.PowerShell.Core\\Registry::" :
        L"Microsoft.PowerShell.Core\\FileSystem::";
    if (same( name, L"PSPath" )) return new_string( format( L"%s%s", prefix, path ) );
    if (same( name, L"PSParentPath" ))
        return new_string( *path_parent( path ) ? format( L"%s%s", prefix, path_parent( path ) ) : L"" );
    if (same( name, L"PSChildName" )) return new_string( path_name( path ) );
    if (same( name, L"PSIsContainer" )) return new_bool( container );
    if (same( name, L"PSProvider" ))
        return new_string( format( L"Microsoft.PowerShell.Core\\%s", provider_names[provider] ) );
    if (same( name, L"PSDrive" ))
    {
        if (provider == P_REGISTRY)
            return new_string( starts_with( path, L"HKEY_LOCAL" ) ? L"HKLM" : starts_with( path, L"HKEY_CURRENT_USER" ) ?
                               L"HKCU" : NULL );
        return path[1] == ':' ? new_string_len( path, 1 ) : null;
    }
    return NULL;
}

struct value *file_get( struct value *obj, const WCHAR *name )
{
    struct file_data *data = obj->obj->data;
    BOOL directory = obj->obj->class == &directory_class;
    DWORD attr = data->exists ? data->attr.dwFileAttributes : 0;
    const WCHAR *file = path_name( data->path );
    BOOL utc = FALSE;
    size_t len = wcslen( name );

    if (same( name, L"Name" )) return new_string( file );
    if (same( name, L"FullName" )) return new_string( data->path );
    if (same( name, L"Extension" )) return new_string( path_extension( file ) );
    if (same( name, L"BaseName" ))
        return new_string_len( file, directory ? wcslen( file ) : wcslen( file ) - wcslen( path_extension( file ) ) );
    if (same( name, L"Exists" )) return new_bool( data->exists );
    if (same( name, L"Attributes" ))
        return new_enum( find_enumeration( L"System.IO.FileAttributes" ), data->exists ? attr : -1 );
    if (!directory)
    {
        LONGLONG size = data->attr.nFileSizeLow + ((LONGLONG)data->attr.nFileSizeHigh << 32);
        if (same( name, L"Length" )) return new_number( size, I_INT64 );
        if (same( name, L"LengthText" )) return new_number( size, I_INT64 );
        if (same( name, L"DirectoryName" )) return new_string( path_parent( data->path ) );
        if (same( name, L"Directory" )) return new_file( path_parent( data->path ), path_parent( data->path ), NULL );
        if (same( name, L"IsReadOnly" )) return new_bool( attr & FILE_ATTRIBUTE_READONLY );
        if (same( name, L"VersionInfo" )) return file_version_info( data->path );
    }
    else
    {
        if (same( name, L"Parent" ))
            return *path_parent( data->path ) ? new_file( path_parent( data->path ),
                                                          path_name( path_parent( data->path ) ), NULL ) : null;
        if (same( name, L"Root" )) return new_file( xstrndup( data->path, 3 ), xstrndup( data->path, 3 ), NULL );
        if (same( name, L"LengthText" )) return new_string( L"" );
    }
    if (same( name, L"Mode" ))
        return new_string( format( L"%c%c%c%c%c%c", attr & FILE_ATTRIBUTE_DIRECTORY ? 'd' : '-',
                                   attr & FILE_ATTRIBUTE_ARCHIVE ? 'a' : '-',
                                   attr & FILE_ATTRIBUTE_READONLY ? 'r' : '-', attr & FILE_ATTRIBUTE_HIDDEN ? 'h' : '-',
                                   attr & FILE_ATTRIBUTE_SYSTEM ? 's' : '-', attr & FILE_ATTRIBUTE_REPARSE_POINT ? 'l' :
                                       '-' ) );
    if (same( name, L"LinkType" )) return attr & FILE_ATTRIBUTE_REPARSE_POINT ? new_string( L"SymbolicLink" ) : null;
    if (same( name, L"Target" )) return null;
    if (same( name, L"LastWriteTimeText" ))
    {
        struct value *date = file_date( &data->attr.ftLastWriteTime, FALSE );
        return new_string( format( L"%10s  %8s", format_date( date, L"d" ), format_date( date, L"t" ) ) );
    }
    if (len > 3 && same( name + len - 3, L"Utc" )) { utc = TRUE; name = xstrndup( name, len - 3 ); }
    if (same( name, L"LastWriteTime" )) return file_date( &data->attr.ftLastWriteTime, utc );
    if (same( name, L"CreationTime" )) return file_date( &data->attr.ftCreationTime, utc );
    if (same( name, L"LastAccessTime" )) return file_date( &data->attr.ftLastAccessTime, utc );
    return provider_property( P_FILES, data->path, directory, name );
}

#define FILE_TIMES L"CreationTime|CreationTimeUtc|LastAccessTime|LastAccessTimeUtc|LastWriteTime|LastWriteTimeUtc|" \
                   L"Attributes"
#define PS_NAMES L"PSPath|PSParentPath|PSChildName|PSDrive|PSProvider|PSIsContainer|"

const struct class file_class =
{
    PS_NAMES L"Mode|VersionInfo|BaseName|Target|LinkType|Name|Length|DirectoryName|Directory|IsReadOnly|Exists|"
    L"FullName|Extension|" FILE_TIMES, file_get
};
const struct class directory_class =
{
    PS_NAMES L"Mode|BaseName|Target|LinkType|Name|FullName|Parent|Exists|Root|Extension|" FILE_TIMES, file_get
};

/* registry keys; the key is opened for each access */

LSTATUS open_key( const struct path *p, REGSAM access, HKEY *key )
{
    if (!p->root) return ERROR_FILE_NOT_FOUND;
    return RegOpenKeyExW( p->root, p->subkey, 0, access, key );
}

static struct value *reg_value( DWORD type, const BYTE *data, DWORD size, BOOL expand )
{
    switch (type)
    {
    case REG_DWORD: return new_number( size >= 4 ? *(const int *)data : 0, I_INT32 );
    case REG_QWORD: return new_number( size >= 8 ? *(const LONGLONG *)data : 0, I_INT64 );
    case REG_SZ: case REG_EXPAND_SZ:
    {
        const WCHAR *s = (const WCHAR *)data;
        size_t len = 0;
        struct value *v;
        while (len < size / sizeof(WCHAR) && s[len]) len++;
        v = new_string_len( s, len );
        if (type == REG_EXPAND_SZ && expand)
        {
            DWORD needed = ExpandEnvironmentStringsW( v->s, NULL, 0 );
            WCHAR *expanded = alloc_text( needed );
            ExpandEnvironmentStringsW( v->s, expanded, needed );
            return string_value( expanded );
        }
        return v;
    }
    case REG_MULTI_SZ:
    {
        struct value *v = new_array();
        const WCHAR *s = (const WCHAR *)data, *end = s + size / sizeof(WCHAR);
        v->class_name = L"System.String";
        while (s < end && *s)
        {
            size_t len = 0;
            while (s + len < end && s[len]) len++;
            array_add( v, new_string_len( s, len ) );
            s += len + 1;
        }
        return v;
    }
    default: return new_bytes( data, size );
    }
}

/* a value of a key, NULL if it does not exist; name "(default)" or "" is the key's own */
struct value *query_value( HKEY key, const WCHAR *name, BOOL expand, DWORD *type )
{
    DWORD size = 0, dummy;
    BYTE *data;

    if (!type) type = &dummy;
    if (same( name, L"(default)" )) name = L"";
    if (RegQueryValueExW( key, name, NULL, type, NULL, &size )) return NULL;
    data = xalloc_data( size + 4 );
    if (RegQueryValueExW( key, name, NULL, type, data, &size )) return NULL;
    return reg_value( *type, data, size, expand );
}

struct value *value_names( HKEY key )
{
    struct value *list = new_array();
    DWORD i, len;
    WCHAR name[16384];

    for (i = 0; len = ARRAY_SIZE(name), !RegEnumValueW( key, i, name, &len, NULL, NULL, NULL, NULL ); i++)
        array_add( list, new_string( len ? name : L"(default)" ) );
    return list;
}

struct value *subkey_names( HKEY key )
{
    struct value *list = new_array();
    DWORD i, len;
    WCHAR name[256];

    for (i = 0; len = ARRAY_SIZE(name), !RegEnumKeyExW( key, i, name, &len, NULL, NULL, NULL, NULL ); i++)
        array_add( list, new_string( name ) );
    return list;
}

static struct value *reg_key_get( struct value *obj, const WCHAR *name )
{
    struct reg_data *data = obj->obj->data;
    struct value *v = NULL;
    HKEY key;

    if (same( name, L"Name" )) return new_string( data->path.name );
    if (one_of( name, L"Property|PropertyText|SubKeyCount|ValueCount" ))
    {
        if (open_key( &data->path, KEY_READ | data->view, &key ))
            return same( name, L"Property" ) ? new_array() : new_int( 0 );
        if (same( name, L"SubKeyCount" )) v = new_int( subkey_names( key )->count );
        else if (same( name, L"ValueCount" )) v = new_int( value_names( key )->count );
        else
        {
            v = value_names( key );
            v->class_name = L"System.String";
            if (same( name, L"PropertyText" ))
            {
                struct text t = { NULL };
                unsigned int i, width = 0;
                for (i = 0; i < v->count; i++) width = max( width, item( v, i )->len );
                for (i = 0; i < v->count; i++)
                    text_add( &t, format( i ? L"\r\n%-*s : %s" : L"%-*s : %s", width, item( v, i )->s,
                                          format_cell( query_value( key, item( v, i )->s, TRUE, NULL ) ) ) );
                v = string_value( text_get( &t ) );
            }
        }
        RegCloseKey( key );
        return v;
    }
    return provider_property( P_REGISTRY, data->path.name, TRUE, name );
}

static const struct class reg_key_class = { L"Property|" PS_NAMES L"SubKeyCount|ValueCount|Name", reg_key_get };

struct value *new_reg_key_view( const struct path *path, REGSAM view )
{
    struct value *v = new_object( L"Microsoft.Win32.RegistryKey" );
    struct reg_data *data = xalloc( sizeof(*data) );
    data->path = *path;
    data->view = view;
    v->obj->class = &reg_key_class;
    v->obj->data = data;
    v->obj->text = path->name;
    return v;
}

struct value *new_reg_key( const struct path *path ) { return new_reg_key_view( path, 0 ); }

DWORD reg_type( const WCHAR *kind )
{
    LONGLONG i;
    if (!enum_parse( find_enumeration( L"Microsoft.Win32.RegistryValueKind" ), kind, &i ))
        throw_convert( new_string( kind ), L"Microsoft.Win32.RegistryValueKind", NULL );
    return i;
}

/* sets a value; type 0: the one that goes with the value */
LSTATUS set_reg_value( HKEY key, const WCHAR *name, struct value *v, DWORD type )
{
    if (same( name, L"(default)" )) name = L"";
    if (!type)
        type = v->type == V_INT ? v->kind == I_INT64 ? REG_QWORD : REG_DWORD : v->type == V_ARRAY ? v->bytes ?
            REG_BINARY : REG_MULTI_SZ : REG_SZ;
    switch (type)
    {
    case REG_DWORD:
    {
        DWORD n = to_int( v );
        return RegSetValueExW( key, name, 0, type, (BYTE *)&n, sizeof(n) );
    }
    case REG_QWORD:
    {
        LONGLONG n = to_int( v );
        return RegSetValueExW( key, name, 0, type, (BYTE *)&n, sizeof(n) );
    }
    case REG_BINARY:
    {
        struct value *b = new_bytes( NULL, 0 );
        if (v->type != V_NULL) b = convert_to( convert_to( v, L"System.Object[]" ), L"System.Byte[]" );
        return RegSetValueExW( key, name, 0, type, b->bytes, b->count );
    }
    case REG_MULTI_SZ:
    {
        struct text t = { NULL };
        unsigned int i;
        for (i = 0; i < list_count( v ); i++)
            text_add_len( &t, to_string( list_item( v, i ) ), wcslen( to_string( list_item( v, i ) ) ) + 1 );
        text_char( &t, 0 );
        return RegSetValueExW( key, name, 0, type, (BYTE *)t.s, t.len * sizeof(WCHAR) );
    }
    default:
    {
        WCHAR *s = to_string( v );
        return RegSetValueExW( key, name, 0, type, (BYTE *)s, (wcslen( s ) + 1) * sizeof(WCHAR) );
    }
    }
}

/* processes */

HANDLE open_process( struct value *obj, DWORD access )
{
    struct process_data *data = obj->obj->data;
    HANDLE ret;
    if (data->handle && DuplicateHandle( GetCurrentProcess(), data->handle, GetCurrentProcess(), &ret, 0, FALSE,
                                         DUPLICATE_SAME_ACCESS ))
        return ret;
    return OpenProcess( access, FALSE, obj->obj->num );
}

static WCHAR *process_path( struct value *obj )
{
    HANDLE process = open_process( obj, PROCESS_QUERY_LIMITED_INFORMATION );
    WCHAR path[MAX_PATH * 2];
    DWORD size = ARRAY_SIZE(path);
    BOOL ok;

    if (!process) return NULL;
    ok = QueryFullProcessImageNameW( process, 0, path, &size );
    CloseHandle( process );
    return ok ? xstrdup( path ) : NULL;
}

struct window_search
{
    DWORD pid;
    HWND found;
};

static BOOL CALLBACK find_main_window( HWND hwnd, LPARAM param )
{
    struct window_search *search = (struct window_search *)param;
    DWORD pid = 0;

    GetWindowThreadProcessId( hwnd, &pid );
    if (pid != search->pid || GetWindow( hwnd, GW_OWNER ) || !IsWindowVisible( hwnd )) return TRUE;
    search->found = hwnd;
    return FALSE;
}

/* Process.MainWindowHandle (property: the one being read, for its error): .NET's rule, the first visible top-level
 * window without an owner that EnumWindows() gives for the process. A window that is found is kept until Refresh().
 * While there is none, the process's information is read if it hasn't been, which fails for a process that has
 * ended. */
static HWND main_window( struct value *obj, const WCHAR *property )
{
    struct process_data *data = obj->obj->data;
    struct window_search search = { obj->obj->num, NULL };
    HANDLE process;
    BOOL running;

    if (data->main_window) return data->main_window;
    EnumWindows( find_main_window, (LPARAM)&search );
    if ((data->main_window = search.found) || data->info) return search.found;
    process = open_process( obj, SYNCHRONIZE );
    running = process && WaitForSingleObject( process, 0 ) == WAIT_TIMEOUT;
    if (process) CloseHandle( process );
    if (!running)
        throw_property( FALSE, property, L"System.InvalidOperationException",
                        L"Process has exited, so the requested information is not available." );
    data->info = TRUE;
    return NULL;
}

/* Process.Refresh(): what is kept of the process is read again */
void process_refresh( struct value *obj )
{
    struct process_data *data = obj->obj->data;

    if (!data) return;
    data->info = FALSE;
    data->main_window = NULL;
    data->main_title = NULL;
}

struct value *process_get( struct value *obj, const WCHAR *name )
{
    struct process_data *data = obj->obj->data;
    struct value *ret = null;
    HANDLE process;

    if (one_of( name, L"Id" )) return new_int( obj->obj->num );
    if (one_of( name, L"Name|ProcessName" )) return new_string( data->name );
    if (one_of( name, L"Path|FileName" )) return new_string( process_path( obj ) );
    if (one_of( name, L"MainModule" ))
    {
        WCHAR *path = process_path( obj );
        if (!path) return null;
        ret = new_object( L"System.Diagnostics.ProcessModule" );
        object_set( ret, L"ModuleName", new_string( path_name( path ) ) );
        object_set( ret, L"FileName", new_string( path ) );
        object_set( ret, L"FileVersionInfo", file_version_info( path ) );
        return ret;
    }
    if (one_of( name, L"Company|FileVersion|ProductVersion|Description|Product" ))
    {
        WCHAR *path = process_path( obj );
        return path ? member_of( file_version_info( path ), same( name, L"Company" ) ? L"CompanyName" :
                                 same( name, L"Description" ) ?
                                 L"FileDescription" : same( name, L"Product" ) ? L"ProductName" : name ) : null;
    }
    if (one_of( name, L"Threads" )) return new_int( data->threads );
    if (one_of( name, L"Responding" )) return new_bool( TRUE );
    if (one_of( name, L"MainWindowHandle" )) return new_pointer( (INT_PTR)main_window( obj, name ), FALSE );
    if (one_of( name, L"MainWindowTitle" ))  /* kept once it is read, "" too, until Refresh() */
    {
        HWND hwnd;
        if (!data->main_title && !(hwnd = main_window( obj, name ))) data->main_title = xstrdup( L"" );
        else if (!data->main_title)
        {
            int len = GetWindowTextLengthW( hwnd );
            WCHAR *title = xalloc( (len + 1) * sizeof(WCHAR) );
            title[GetWindowTextW( hwnd, title, len + 1 )] = 0;
            data->main_title = title;
        }
        return new_string( data->main_title );
    }
    if (one_of( name, L"Handle" ))  /* the handle stays with the object, which keeps the exit code readable */
    {
        if (!data->handle) data->handle = OpenProcess( PROCESS_ALL_ACCESS, FALSE, obj->obj->num );
        if (!data->handle)
            throw_method( L"System.ComponentModel.Win32Exception", L"%s", system_message( GetLastError() ) );
        return new_pointer( (INT_PTR)data->handle, FALSE );
    }
    if (one_of( name, L"SessionId|SI" ))
    {
        DWORD id = 0;
        ProcessIdToSessionId( obj->obj->num, &id );
        return new_int( id );
    }
    if (!one_of( name, L"HasExited|ExitCode|StartTime|ExitTime|CPU|CPUText|TotalProcessorTime|Handles|HandleCount|"
                       L"WorkingSet|WorkingSet64|WS|WSK|NPM|PM|PagedMemorySize|PagedMemorySize64|VirtualMemorySize64|"
                       L"PrivateMemorySize64|VM" ))
        return NULL;
    process = open_process( obj, PROCESS_QUERY_INFORMATION | SYNCHRONIZE );
    if (!process) process = open_process( obj, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE );
    if (one_of( name, L"HasExited" )) ret = new_bool( !process || !WaitForSingleObject( process, 0 ) );
    else if (process && one_of( name, L"ExitCode" ))
    {
        DWORD code;
        if (GetExitCodeProcess( process, &code ) && !WaitForSingleObject( process, 0 )) ret = new_int( (int)code );
    }
    else if (process && one_of( name, L"StartTime|ExitTime|CPU|CPUText|TotalProcessorTime" ))
    {
        FILETIME create, end, kernel, user;
        if (GetProcessTimes( process, &create, &end, &kernel, &user ))
        {
            LONGLONG cpu = kernel.dwLowDateTime + ((LONGLONG)kernel.dwHighDateTime << 32) + user.dwLowDateTime +
                           ((LONGLONG)user.dwHighDateTime << 32);
            if (same( name, L"StartTime" )) ret = file_date( &create, FALSE );
            else if (same( name, L"ExitTime" )) ret = file_date( &end, FALSE );
            else if (same( name, L"TotalProcessorTime" )) ret = new_span( cpu );
            else if (same( name, L"CPU" )) ret = new_double( (double)cpu / TICKS_PER_SECOND );
            else ret = string_value( format_number( new_double( (double)cpu / TICKS_PER_SECOND ), L"N2" ) );
        }
        else if (same( name, L"CPUText" )) ret = new_string( L"" );
    }
    else if (one_of( name, L"Handles|HandleCount" ))
    {
        ULONG count = 0;
        if (process) NtQueryInformationProcess( process, ProcessHandleCount, &count, sizeof(count), NULL );
        ret = new_int( count );
    }
    else if (!same( name, L"ExitCode" ))
    {
        VM_COUNTERS_EX counters = { 0 };
        LONGLONG n;
        if (process) NtQueryInformationProcess( process, ProcessVmCounters, &counters, sizeof(counters), NULL );
        n = one_of( name, L"WorkingSet|WorkingSet64|WS|WSK" ) ? counters.WorkingSetSize :
            one_of( name, L"VirtualMemorySize64|VM" ) ? counters.VirtualSize :
            same( name, L"NPM" ) ? counters.QuotaNonPagedPoolUsage : counters.PagefileUsage;
        ret = one_of( name, L"WSK|NPM|PM" ) ? new_int( n / 1024 ) : new_number( n, I_INT64 );
    }
    if (process) CloseHandle( process );
    return ret;
}

static const struct class process_class =
{
    L"Name|Id|Handles|CPU|SI|Path|Company|FileVersion|ProductVersion|Description|Product|ProcessName|MainModule|"
    L"WorkingSet64|SessionId|StartTime|HasExited|ExitCode|TotalProcessorTime|Threads|MainWindowTitle|"
    L"MainWindowHandle|Responding",
    process_get
};

struct value *new_process( DWORD pid, const WCHAR *exe, HANDLE handle, DWORD threads )
{
    struct value *v = new_object( L"System.Diagnostics.Process" );
    struct process_data *data = xalloc( sizeof(*data) );
    WCHAR *dot;

    data->name = xstrdup( exe );
    if ((dot = wcsrchr( data->name, '.' )) && same( dot, L".exe" )) *dot = 0;
    data->handle = handle;
    data->threads = threads;
    data->info = !handle;  /* those of the system's list; one this shell started has only its id and handle */
    data->main_window = NULL;
    data->main_title = NULL;
    v->obj->data = data;
    v->obj->num = pid;
    v->obj->class = &process_class;
    v->obj->text = format( L"System.Diagnostics.Process (%s)", data->name );
    return v;
}

/* the command line in the process's parameters; null if they cannot be read (for a 32-bit shell, a 64-bit process) */
static struct value *process_command_line( DWORD pid )
{
    HANDLE process = OpenProcess( PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid );
    RTL_USER_PROCESS_PARAMETERS params, *address;
    PROCESS_BASIC_INFORMATION info;
    struct value *ret = null;
    BOOL self_wow64 = FALSE, wow64 = FALSE;
    SIZE_T size;
    PEB peb;

    if (!process) return null;
    IsWow64Process( GetCurrentProcess(), &self_wow64 );
    IsWow64Process( process, &wow64 );
    if ((!self_wow64 || wow64) && !NtQueryInformationProcess( process, ProcessBasicInformation, &info, sizeof(info),
                                                              NULL ) &&
        ReadProcessMemory( process, info.PebBaseAddress, &peb, sizeof(peb), &size ) && (address = peb.ProcessParameters) &&
        ReadProcessMemory( process, address, &params, sizeof(params), &size ))
    {
        WCHAR *text = alloc_text( params.CommandLine.Length / sizeof(WCHAR) );
        const void *buffer = params.CommandLine.Buffer;
        if (!(params.Flags & PROCESS_PARAMS_FLAG_NORMALIZED)) buffer = (char *)address + (ULONG_PTR)buffer;
        if (ReadProcessMemory( process, buffer, text, params.CommandLine.Length, &size )) ret = string_value( text );
    }
    CloseHandle( process );
    return ret;
}

/* Win32_Process */
static struct value *cim_process( const PROCESSENTRY32W *entry )
{
    struct value *obj = new_object( L"Win32_Process" );
    struct value *process = new_process( entry->th32ProcessID, entry->szExeFile, NULL, 0 );
    WCHAR *path = process_path( process );
    struct value *start = process_get( process, L"StartTime" );

    object_set( obj, L"ProcessId", new_number( entry->th32ProcessID, I_UINT32 ) );
    object_set( obj, L"Name", new_string( entry->szExeFile ) );
    object_set( obj, L"HandleCount", process_get( process, L"Handles" ) );
    object_set( obj, L"WorkingSetSize", process_get( process, L"WorkingSet64" ) );
    object_set( obj, L"VirtualSize", process_get( process, L"VM" ) );
    object_set( obj, L"Caption", new_string( entry->szExeFile ) );
    object_set( obj, L"Description", new_string( entry->szExeFile ) );
    object_set( obj, L"Handle", new_string( format( L"%lu", entry->th32ProcessID ) ) );
    object_set( obj, L"ParentProcessId", new_number( entry->th32ParentProcessID, I_UINT32 ) );
    object_set( obj, L"ExecutablePath", new_string( path ) );
    object_set( obj, L"Path", new_string( path ) );
    object_set( obj, L"ThreadCount", new_int( entry->cntThreads ) );
    object_set( obj, L"CommandLine", process_command_line( entry->th32ProcessID ) );
    object_set( obj, L"SessionId", process_get( process, L"SessionId" ) );
    object_set( obj, L"CreationDate", start );
    object_set( obj, L"ProcessName", new_string( entry->szExeFile ) );
    obj->obj->text = format( L"Win32_Process: %s (Handle = \"%lu\")", entry->szExeFile, entry->th32ProcessID );
    return obj;
}

/* the running processes, as Win32_Process (cim) or System.Diagnostics.Process objects */
struct value *list_processes( BOOL cim )
{
    PROCESSENTRY32W entry = { .dwSize = sizeof(entry) };
    struct value *out = new_array();
    HANDLE snapshot;

    if ((snapshot = CreateToolhelp32Snapshot( TH32CS_SNAPPROCESS, 0 )) == INVALID_HANDLE_VALUE) return out;
    if (Process32FirstW( snapshot, &entry ))
    {
        do array_add( out, cim ? cim_process( &entry ) :
                      new_process( entry.th32ProcessID, entry.szExeFile, NULL, entry.cntThreads ) );
        while (Process32NextW( snapshot, &entry ));
    }
    CloseHandle( snapshot );
    return out;
}

/* services */

static struct value *new_service( const WCHAR *name, const WCHAR *display, const SERVICE_STATUS *status )
{
    struct value *v = new_object( L"System.ServiceProcess.ServiceController" );
    object_set( v, L"Name", new_string( name ) );
    object_set( v, L"Status", new_enum( find_enumeration( L"System.ServiceProcess.ServiceControllerStatus" ),
                                        status->dwCurrentState ) );
    object_set( v, L"DisplayName", new_string( display ) );
    object_set( v, L"ServiceName", new_string( name ) );
    object_set( v, L"CanStop", new_bool( status->dwControlsAccepted & SERVICE_ACCEPT_STOP ) );
    object_set( v, L"MachineName", new_string( L"." ) );
    v->obj->text = xstrdup( name );
    return v;
}

static int __cdecl compare_names( const void *a, const void *b )
{
    const struct value *x = *(const struct value **)a, *y = *(const struct value **)b;
    return wcsicmp( x->obj->props[0].value->s, y->obj->props[0].value->s );
}

struct value *list_services(void)
{
    SC_HANDLE manager = OpenSCManagerW( NULL, NULL, SC_MANAGER_ENUMERATE_SERVICE );
    struct value *out = new_array();
    ENUM_SERVICE_STATUSW *list;
    DWORD needed = 0, count = 0, resume = 0, i;

    if (!manager) return out;
    EnumServicesStatusW( manager, SERVICE_WIN32, SERVICE_STATE_ALL, NULL, 0, &needed, &count, &resume );
    list = xalloc_data( needed + 1 );
    resume = 0;
    if (EnumServicesStatusW( manager, SERVICE_WIN32, SERVICE_STATE_ALL, list, needed, &needed, &count, &resume ))
        for (i = 0; i < count; i++)
            array_add( out, new_service( list[i].lpServiceName, list[i].lpDisplayName, &list[i].ServiceStatus ) );
    CloseServiceHandle( manager );
    if (out->count) qsort( out->items, out->count, sizeof(*out->items), compare_names );
    return out;
}

/* text files */

char *read_file( const WCHAR *path, DWORD *size )
{
    HANDLE file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, 0, NULL );
    LARGE_INTEGER length;
    DWORD read = 0, total = 0;
    char *data;

    if (file == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx( file, &length )) length.QuadPart = 0;
    data = xalloc_data( length.LowPart + 2 );
    while (total < length.LowPart && ReadFile( file, data + total, length.LowPart - total, &read, NULL ) && read)
        total += read;
    CloseHandle( file );
    *size = total;
    return data;
}

/* decodes text by its byte order mark, or else with the code page; 1200 is UTF-16 */
WCHAR *decode_text( const char *data, DWORD size, UINT cp )
{
    const BYTE *b = (const BYTE *)data;
    unsigned int i;

    if (size >= 3 && b[0] == 0xef && b[1] == 0xbb && b[2] == 0xbf) return bytes_to_text( data + 3, size - 3, CP_UTF8 );
    if (size >= 2 && b[0] == 0xff && b[1] == 0xfe) { data += 2; size -= 2; cp = 1200; }
    else if (size >= 2 && b[0] == 0xfe && b[1] == 0xff) { data += 2; size -= 2; cp = 1201; }
    if (cp == 1200 || cp == 1201)
    {
        WCHAR *ret = alloc_text( size / 2 );
        memcpy( ret, data, size / 2 * sizeof(WCHAR) );
        if (cp == 1201) for (i = 0; i < size / 2; i++) ret[i] = RtlUshortByteSwap( ret[i] );
        return ret;
    }
    return bytes_to_text( data, size, cp );
}

struct value *encode_text( const WCHAR *s, size_t len, UINT cp )
{
    struct value *v;
    unsigned int i;
    int size;

    if (cp == 1200 || cp == 1201)
    {
        v = new_bytes( s, len * sizeof(WCHAR) );
        if (cp == 1201) for (i = 0; i < len; i++) ((USHORT *)v->bytes)[i] = RtlUshortByteSwap( s[i] );
        return v;
    }
    size = len ? WideCharToMultiByte( cp, 0, s, len, NULL, 0, NULL, NULL ) : 0;
    v = new_bytes( NULL, 0 );
    v->bytes = xalloc_data( size + 1 );
    v->count = v->size = size;
    if (size) WideCharToMultiByte( cp, 0, s, len, (char *)v->bytes, size, NULL, NULL );
    return v;
}

BOOL write_file( const WCHAR *path, const void *data, DWORD size, BOOL append )
{
    HANDLE file = CreateFileW( path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL, append ?
                               OPEN_ALWAYS : CREATE_ALWAYS, 0, NULL );
    DWORD written, error;
    BOOL ok;

    if (file == INVALID_HANDLE_VALUE) return FALSE;
    ok = WriteFile( file, data, size, &written, NULL );
    error = GetLastError();
    CloseHandle( file );
    SetLastError( error );
    return ok;
}

/* the encodings of -Encoding; a byte order mark starts the Unicode ones */
struct encoding parse_encoding( struct value *v, UINT default_cp )
{
    static const struct { const WCHAR *name; struct encoding encoding; } names[] =
    {
        { L"Unicode", { 1200, TRUE } }, { L"String", { 1200, TRUE } }, { L"Unknown", { 1200, TRUE } },
        { L"BigEndianUnicode", { 1201, TRUE } },
        { L"UTF8", { CP_UTF8, TRUE } }, { L"UTF7", { CP_UTF7, FALSE } }, { L"ASCII", { 20127, FALSE } },
        { L"Default", { CP_ACP, FALSE } },
        { L"OEM", { CP_OEMCP, FALSE } }, { L"Byte", { 0xffff, FALSE } },
    };
    struct encoding ret = { default_cp, default_cp == 1200 };
    unsigned int i;
    WCHAR *s;

    if (!v) return ret;
    if (v->type == V_OBJECT && v->obj->num) { ret.cp = v->obj->num; ret.bom = v->obj->data != NULL; return ret; }
    s = to_string( v );
    for (i = 0; i < ARRAY_SIZE(names); i++) if (same( s, names[i].name )) return names[i].encoding;
    throw_error( binding_exception, L"InvalidArgument", L"CannotConvertArgumentNoMessage", null,
                 L"Cannot bind parameter 'Encoding' to the value \"%s\".", s );
}

BOOL write_text( const WCHAR *path, const WCHAR *text, size_t len, struct encoding encoding, BOOL append )
{
    static const BYTE utf8[] = { 0xef, 0xbb, 0xbf }, utf16[] = { 0xff, 0xfe }, utf16be[] = { 0xfe, 0xff };
    struct value *body = encode_text( text, len, encoding.cp ), *all;
    WIN32_FILE_ATTRIBUTE_DATA attr;
    const BYTE *bom = NULL;
    DWORD size = 0;

    if (append && GetFileAttributesExW( path, GetFileExInfoStandard, &attr ) && attr.nFileSizeLow) encoding.bom = FALSE;
    if (encoding.bom)
    {
        if (encoding.cp == CP_UTF8) { bom = utf8; size = 3; }
        else if (encoding.cp == 1200) { bom = utf16; size = 2; }
        else if (encoding.cp == 1201) { bom = utf16be; size = 2; }
    }
    if (size)
    {
        all = new_bytes( NULL, 0 );
        all->bytes = xalloc_data( size + body->count );
        memcpy( all->bytes, bom, size );
        memcpy( all->bytes + size, body->bytes, body->count );
        all->count = size + body->count;
        body = all;
    }
    return write_file( path, body->bytes, body->count, append );
}

static WCHAR *read_text( const WCHAR *path, UINT cp )
{
    DWORD size;
    char *data = read_file( path, &size );
    return data ? decode_text( data, size, cp ) : NULL;
}

struct value *read_lines( const WCHAR *path )
{
    struct array_sink sink = { { array_sink_write }, new_array() };
    WCHAR *text = read_text( parse_path( path ).name, CP_ACP );
    if (!text)
        throw_error( L"System.IO.FileNotFoundException", L"NotSpecified", L"FileNotFound", null,
                     L"Could not find file '%s'.", path );
    emit_lines( &sink.sink, text );
    return sink.array;
}

void write_redirected( const WCHAR *path, struct value *objects, BOOL append )
{
    struct path p = parse_path( path );
    WCHAR *text = objects_to_text( objects, output_width() ), *message;
    struct encoding unicode = { 1200, TRUE };
    const WCHAR *exception;

    if (p.provider == P_FILES && write_text( p.name, text, wcslen( text ), unicode, append )) return;
    exception = file_exception( GetLastError(), p.name, &message );
    throw_error( exception, L"OpenError", L"FileOpenFailure", null, L"%s", message );
}

/* scripts: UTF-8 if they are, otherwise ANSI */
WCHAR *read_script( const WCHAR *path )
{
    DWORD size;
    char *data = read_file( path, &size );
    if (!data) return NULL;
    if (!size || MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, data, size, NULL, 0 ))
        return decode_text( data, size, CP_UTF8 );
    return decode_text( data, size, CP_ACP );
}

/* cmdlets for items */

const WCHAR item_not_found[] = L"System.Management.Automation.ItemNotFoundException";

static WCHAR *variable_text( const WCHAR *name, enum provider provider )
{
    struct function *f;
    const WCHAR *target;
    if (provider == P_ENV) return get_env( name );
    if (provider == P_FUNCTION) return (f = find_function( name )) ? to_string( f->block ) : NULL;
    if (provider == P_ALIAS) return (target = resolve_alias( name )) != name ? xstrdup( target ) : NULL;
    if (!find_variable( ctx.scope, intern( name ), TRUE ) && !one_of( name, L"true|false|null|PID|PWD|Error" )) return NULL;
    return to_string( get_variable( name ) );
}

static BOOL path_exists( const struct path *p )
{
    HKEY key;
    if (p->provider == P_FILES) return GetFileAttributesW( p->name ) != INVALID_FILE_ATTRIBUTES;
    if (p->provider == P_REGISTRY)
    {
        if (!p->root) return !*p->name;
        if (!*p->subkey) return TRUE;
        if (open_key( p, KEY_READ, &key )) return FALSE;
        RegCloseKey( key );
        return TRUE;
    }
    return !*p->name || variable_text( p->name, p->provider );
}

/* how parse_path() reads a path again */
static WCHAR *qualified( const struct path *p )
{
    static const WCHAR *const prefixes[] = { L"", L"Registry::", L"Env:", L"Variable:", L"Function:", L"Alias:" };
    return format( L"%s%s", prefixes[p->provider], p->name );
}

static int __cdecl compare_files( const void *a, const void *b )
{
    const struct file_data *x = (*(struct value **)a)->obj->data, *y = (*(struct value **)b)->obj->data;
    int dx = !(x->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY),
        dy = !(y->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    return dx != dy ? dx - dy : CompareStringW( LOCALE_INVARIANT, NORM_IGNORECASE, path_name( x->path ), -1,
                                                path_name( y->path ), -1 ) - CSTR_EQUAL;
}

/* FileInfo and DirectoryInfo objects of a directory, directories first; want: 1 files, 2 directories, 3 both */
struct value *list_directory( const WCHAR *path, const WCHAR *pattern, BOOL recurse, int want )
{
    struct value *out = new_array(), *all = new_array();
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW( join_path( path, L"*" ), &data );
    unsigned int i;

    if (find == INVALID_HANDLE_VALUE) return out;
    do
    {
        if (!wcscmp( data.cFileName, L"." ) || !wcscmp( data.cFileName, L".." )) continue;
        array_add( all, new_file( join_path( path, data.cFileName ), data.cFileName, &data ) );
    } while (FindNextFileW( find, &data ));
    FindClose( find );
    if (all->count) qsort( all->items, all->count, sizeof(*all->items), compare_files );
    if (same( pattern, L"*.*" )) pattern = L"*";
    for (i = 0; i < all->count; i++)
    {
        struct value *v = item( all, i );
        BOOL directory = v->obj->class == &directory_class;
        if (want & (directory ? 2 : 1) && wildcard_match( pattern, v->obj->text, FALSE )) array_add( out, v );
    }
    for (i = 0; recurse && i < all->count; i++)
    {
        struct file_data *file = item( all, i )->obj->data;
        if (file->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY &&
            !(file->attr.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            output_add( out, list_directory( file->path, pattern, TRUE, want ) );
    }
    return out;
}

/* adds the existing paths that match, from the directory or key base on; pattern has '\' between its parts */
static void expand_pattern( struct value *out, const struct path *base, const WCHAR *pattern )
{
    const WCHAR *end = wcschr( pattern, '\\' );
    WCHAR *part = xstrndup( pattern, end ? end - pattern : wcslen( pattern ) );
    struct value *names = new_array();
    unsigned int i;

    while (end && *end == '\\') end++;
    if (base->provider == P_FILES)
    {
        if (has_wildcards( part ))
        {
            struct value *files = list_directory( base->name, part, FALSE, end && *end ? 2 : 3 );
            for (i = 0; i < files->count; i++) array_add( names, new_string( item( files, i )->obj->text ) );
        }
        else array_add( names, new_string( part ) );
    }
    else if (base->provider == P_REGISTRY)
    {
        HKEY key;
        if (!has_wildcards( part )) array_add( names, new_string( part ) );
        else if (!open_key( base, KEY_READ, &key ))
        {
            struct value *all = subkey_names( key );
            RegCloseKey( key );
            for (i = 0; i < all->count; i++)
                if (wildcard_match( part, item( all, i )->s, FALSE )) array_add( names, item( all, i ) );
        }
    }
    for (i = 0; i < names->count; i++)
    {
        struct path p = *base;
        p.name = join_path( base->name, item( names, i )->s );
        if (p.provider == P_REGISTRY) set_registry_path( &p, p.name );
        if (end && *end) expand_pattern( out, &p, end );
        else if (path_exists( &p )) array_add( out, new_string( qualified( &p ) ) );
    }
}

static struct value *expand_wildcards( const WCHAR *s )
{
    struct value *out = new_array();
    struct path p = { P_FILES };
    const WCHAR *first = wcspbrk( s, L"*?[" ), *start = first;
    WCHAR *pattern, *q;

    while (start > s && start[-1] != '\\' && start[-1] != '/' && start[-1] != ':') start--;
    pattern = xstrdup( start );
    for (q = pattern; *q; q++) if (*q == '/') *q = '\\';
    p = parse_path( start > s ? xstrndup( s, start - s ) : other_location ? other_location : L"." );
    if (p.provider == P_FILES || p.provider == P_REGISTRY) expand_pattern( out, &p, pattern );
    else
    {
        struct value *hash = p.provider == P_ENV ? all_environment() : new_hash( FALSE );
        unsigned int i;
        for (i = 0; i < hash->hash_count; i++)
            if (wildcard_match( pattern, to_string( hash->entries[i].key ), FALSE ))
                array_add( out, new_string( format( L"Env:%s", to_string( hash->entries[i].key ) ) ) );
    }
    return out;
}

/* the paths a text names, wildcards expanded unless it is literal, whether they exist or not */
struct value *resolve_paths( const WCHAR *s, BOOL literal )
{
    struct value *out;
    struct path p;

    if (!literal && has_wildcards( s )) return expand_wildcards( s );
    out = new_array();
    p = parse_path( s );
    array_add( out, new_string( qualified( &p ) ) );
    return out;
}

static void path_not_found( const struct path *p )
{
    WCHAR *name = p->provider == P_FILES || p->provider == P_REGISTRY ? p->name : qualified( p );
    if (p->provider == P_REGISTRY && p->drive) name = format( L"%s:\\%s", p->drive, p->subkey );
    write_error( item_not_found, L"ObjectNotFound", L"PathNotFound", new_string( name ),
                 L"Cannot find path '%s' because it does not exist.", name );
}

/* the paths a cmdlet works on, from -Path, -LiteralPath or the pipeline, with wildcards expanded. A missing one is an
 * error; with may_miss it stays in the list. */
struct value *target_paths( struct call *c, BOOL may_miss )
{
    struct value *path = arg( c, L"Path" ), *literal = arg( c, L"LiteralPath" ), *out = new_array(), *list = path ? path :
        literal;
    unsigned int i;

    if (!list) list = c->input;
    if ((path || literal) && (list->type == V_NULL || (list->type == V_STRING && !list->len)))
        throw_error( binding_exception, L"InvalidData", list->type == V_NULL ?
                     L"ParameterArgumentValidationErrorNullNotAllowed" :
                     L"ParameterArgumentValidationErrorEmptyStringNotAllowed", null,
                     L"Cannot bind argument to parameter '%s' because it is %s.", path ? L"Path" : L"LiteralPath",
                     list->type == V_NULL ? L"null" : L"an empty string" );
    for (i = 0; i < list_count( list ); i++)
    {
        struct value *v = list_item( list, i ), *full = v->type == V_OBJECT ? get_member( v, L"PSPath" ) : NULL;
        struct path p;
        WCHAR *s;

        if (!full && v->type == V_OBJECT && !(full = get_member( v, L"FullName" ))) full = get_member( v, L"Path" );
        s = to_string( full ? full : v );
        if (!full && !literal && has_wildcards( s )) { output_add( out, expand_wildcards( s ) ); continue; }
        p = parse_path( s );
        if (may_miss || path_exists( &p )) array_add( out, new_string( qualified( &p ) ) );
        else path_not_found( &p );
    }
    return out;
}

struct value *new_entry( const WCHAR *name, struct value *value )
{
    struct value *e = new_object( L"System.Collections.DictionaryEntry" );
    object_set( e, L"Name", new_string( name ) );
    object_set( e, L"Key", new_string( name ) );
    object_set( e, L"Value", value );
    return e;
}

static struct value *path_item( const struct path *p )
{
    if (p->provider == P_FILES) return new_file( p->name, p->name, NULL );
    if (p->provider == P_REGISTRY) return new_reg_key( p );
    return new_entry( p->name, p->provider == P_VARIABLE ? get_variable( p->name ) :
                      new_string( variable_text( p->name, p->provider ) ) );
}

void cmd_get_item( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        emit( c, path_item( &p ) );
    }
}

BOOL matches_any( struct value *patterns, const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < list_count( patterns ); i++)
        if (wildcard_match( to_string( list_item( patterns, i ) ), name, FALSE )) return TRUE;
    return FALSE;
}

static void child_items( struct call *c, struct value *items, BOOL names_only, int depth, const WCHAR *prefix )
{
    struct value *include = arg( c, L"Include" ), *exclude = arg( c, L"Exclude" );
    BOOL force = flag_arg( c, L"Force" ), hidden = flag_arg( c, L"Hidden" );
    WCHAR *filter = string_arg( c, L"Filter" ), *attributes = string_arg( c, L"Attributes" );
    unsigned int i;

    if (filter && same( filter, L"*.*" )) filter = NULL;
    for (i = 0; i < items->count; i++)
    {
        struct value *v = item( items, i );
        struct file_data *data = v->obj->data;
        const WCHAR *name = path_name( data->path );
        DWORD attr = data->attr.dwFileAttributes;
        BOOL directory = attr & FILE_ATTRIBUTE_DIRECTORY;

        if (attr & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM) && !force && !hidden && !flag_arg( c, L"System" ))
            continue;
        if (hidden && !(attr & FILE_ATTRIBUTE_HIDDEN)) continue;
        if (flag_arg( c, L"ReadOnly" ) && !(attr & FILE_ATTRIBUTE_READONLY)) continue;
        if (flag_arg( c, L"System" ) && !(attr & FILE_ATTRIBUTE_SYSTEM)) continue;
        if ((flag_arg( c, L"Directory" ) && !directory) || (flag_arg( c, L"File" ) && directory)) continue;
        if (attributes && !(attr & convert_to( new_string( attributes ), L"System.IO.FileAttributes" )->i)) continue;
        if (filter && !wildcard_match( filter, name, FALSE )) continue;
        if (include && !matches_any( include, name )) continue;
        if (exclude && matches_any( exclude, name )) continue;
        emit( c, names_only ? new_string( format( L"%s%s", prefix, name ) ) : v );
    }
    if (!depth) return;
    for (i = 0; i < items->count; i++)
    {
        struct file_data *data = item( items, i )->obj->data;
        DWORD attr = data->attr.dwFileAttributes;
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || attr & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (attr & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM) && !force) continue;
        child_items( c, list_directory( data->path, L"*", FALSE, 3 ), names_only, depth - 1,
                     format( L"%s%s\\", prefix, path_name( data->path ) ) );
    }
}

static void child_keys( struct call *c, const struct path *p, BOOL names_only, int depth )
{
    struct value *names, *include = arg( c, L"Include" ), *exclude = arg( c, L"Exclude" );
    unsigned int i;
    HKEY key;

    if (!p->root)  /* Registry:: */
    {
        for (i = 0; i < ARRAY_SIZE(hives); i++)
        {
            struct path hive = { P_REGISTRY };
            set_registry_path( &hive, hives[i].name );
            emit( c, new_reg_key( &hive ) );
        }
        return;
    }
    if (open_key( p, KEY_READ, &key ))
    {
        write_error( L"System.Security.SecurityException", L"PermissionDenied", L"System.Security.SecurityException",
                     new_string( p->name ), L"Requested registry access is not allowed." );
        return;
    }
    names = subkey_names( key );
    RegCloseKey( key );
    for (i = 0; i < names->count; i++)
    {
        struct path sub = { P_REGISTRY };
        const WCHAR *name = item( names, i )->s;
        set_registry_path( &sub, join_path( p->name, name ) );
        if ((!include || matches_any( include, name )) && !(exclude && matches_any( exclude, name )))
            emit( c, names_only ? new_string( name ) : new_reg_key( &sub ) );
        if (depth) child_keys( c, &sub, names_only, depth - 1 );
    }
}

void cmd_get_child_item( struct call *c )
{
    BOOL recurse = flag_arg( c, L"Recurse" ) || arg( c, L"Depth" ), names_only = flag_arg( c, L"Name" ), wild = FALSE;
    int depth = arg( c, L"Depth" ) ? to_int( arg( c, L"Depth" ) ) : recurse ? -1 : 0;
    struct value *paths;
    unsigned int i, j;

    if (!arg( c, L"Path" ) && !arg( c, L"LiteralPath" ) && !c->input->count) c->args[0] = new_string( L"." );
    if (arg( c, L"Path" ))
        for (i = 0; i < list_count( arg( c, L"Path" ) ); i++)
            if (has_wildcards( to_string( list_item( arg( c, L"Path" ), i ) ) )) wild = TRUE;
    paths = target_paths( c, FALSE );
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        if (p.provider == P_FILES)
        {
            struct value *one = new_file( p.name, path_name( p.name ), NULL ), *list = new_array();
            if (one->obj->class == &directory_class && !wild) list = list_directory( p.name, L"*", FALSE, 3 );
            else array_add( list, one );
            child_items( c, list, names_only, depth, L"" );
        }
        else if (p.provider == P_REGISTRY)
        {
            if (wild) emit( c, new_reg_key( &p ) );
            else child_keys( c, &p, names_only, depth );
        }
        else if (*p.name) emit( c, path_item( &p ) );
        else if (p.provider == P_ENV)
        {
            struct value *all = all_environment();
            for (j = 0; j < all->hash_count; j++)
                emit( c, new_entry( to_string( all->entries[j].key ), all->entries[j].value ) );
        }
        else if (p.provider == P_VARIABLE)
        {
            struct scope *scope;
            struct variable *v;
            for (scope = ctx.scope; scope; scope = scope->parent)
                for (v = scope->variables; v; v = v->next) emit( c, new_entry( v->key, v->value ) );
        }
        else if (p.provider == P_FUNCTION)
        {
            struct scope *scope;
            struct function *f;
            for (scope = ctx.scope; scope; scope = scope->parent)
                for (f = scope->functions; f; f = f->next) emit( c, new_entry( f->name, f->block ) );
        }
        else for (j = 0; j < alias_count; j++) emit( c, new_entry( aliases[j].alias, new_string( aliases[j].cmdlet ) ) );
    }
}

void cmd_test_path( struct call *c )
{
    struct value *path = arg( c, L"Path" ), *list = path ? path : arg( c, L"LiteralPath" ), *type = arg( c, L"PathType" );
    unsigned int i;

    if (!list) list = c->input;
    if (list->type == V_NULL || (list->type == V_ARRAY && !list->count && list != c->input))
        throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationErrorNullNotAllowed", null,
                     L"Cannot bind argument to parameter 'Path' because it is null." );
    for (i = 0; i < list_count( list ); i++)
    {
        struct value *v = list_item( list, i ), *full = v->type == V_OBJECT ? get_member( v, L"PSPath" ) : NULL,
            *found = new_array();
        WCHAR *s = to_string( full ? full : v );
        const WCHAR *colon = wcschr( s, ':' );
        BOOL ok = FALSE;
        unsigned int j;

        if (flag_arg( c, L"IsValid" )) { emit( c, new_bool( *s && !wcspbrk( s, L"<>|\"" ) ) ); continue; }
        if (!*s)
        {
            write_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationErrorEmptyStringNotAllowed",
                         null, L"Cannot bind argument to parameter 'Path' because it is an empty string." );
            continue;
        }
        if (colon && colon - s > 1 && colon[1] != ':')
        {
            WCHAR *drive = xstrndup( s, colon - s );
            BOOL known = one_of( drive, L"HKLM|HKCU|Env|Variable|Function|Alias" );
            if (!known && !(user_drives && hash_get( user_drives, drive )))
            {
                emit( c, new_bool( FALSE ) );
                continue;
            }
        }
        if (path && !full && has_wildcards( s )) found = expand_wildcards( s );
        else
        {
            struct path p = parse_path( s );
            if (path_exists( &p )) array_add( found, new_string( qualified( &p ) ) );
        }
        for (j = 0; j < found->count && !ok; j++)
        {
            struct path p = parse_path( item( found, j )->s );
            BOOL container = p.provider == P_REGISTRY ||
                (p.provider == P_FILES && GetFileAttributesW( p.name ) & FILE_ATTRIBUTE_DIRECTORY);
            ok = !type || one_of( to_string( type ), container ? L"Any|Container" : L"Any|Leaf" );
        }
        emit( c, new_bool( ok ) );
    }
}

static void file_error( struct call *c, DWORD error, const WCHAR *path, const WCHAR *id )
{
    WCHAR *message;
    const WCHAR *exception = file_exception( error, path, &message );
    write_error( exception, error == ERROR_ACCESS_DENIED ? L"PermissionDenied" : L"WriteError", id, new_string( path ),
                 L"%s", message );
}

/* creates a registry key with its parents */
static LSTATUS create_key( const struct path *p, REGSAM access, HKEY *key )
{
    return p->root ? RegCreateKeyExW( p->root, p->subkey, 0, NULL, 0, access, NULL, key, NULL ) : ERROR_INVALID_PARAMETER;
}

void cmd_new_item( struct call *c )
{
    struct value *paths = arg( c, L"Path" ), *value = arg( c, L"Value" );
    WCHAR *name = string_arg( c, L"Name" ), *type = string_arg( c, L"ItemType" );
    BOOL force = flag_arg( c, L"Force" );
    unsigned int i;

    if (!paths) paths = c->input->count ? c->input : new_string( name ? other_location ? other_location : L"." : L"" );
    if (!value && c->input->count && paths != c->input) value = unwrap( c->input );
    if (!list_count( paths ) || !*to_string( list_item( paths, 0 ) ))
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Path." );
    for (i = 0; i < list_count( paths ); i++)
    {
        WCHAR *s = to_string( list_item( paths, i ) );
        struct path p = parse_path( name ? join_path( s, name ) : s );

        if (p.provider == P_REGISTRY)
        {
            struct path parent = { P_REGISTRY };
            HKEY key;
            LSTATUS status;
            set_registry_path( &parent, path_parent( p.name ) );
            if (path_exists( &p ) && !force)
            {
                write_error( L"System.IO.IOException", L"ResourceExists", L"System.IO.IOException", new_string( p.name ),
                             L"A key in this path already exists." );
                continue;
            }
            if (!force && !path_exists( &parent ))
            {
                write_error( item_not_found, L"ObjectNotFound", L"System.ArgumentException", new_string( p.name ),
                             L"The registry key at the specified path does not exist." );
                continue;
            }
            if (path_exists( &p ) && *p.subkey) RegDeleteTreeW( p.root, p.subkey );
            if ((status = create_key( &p, KEY_ALL_ACCESS, &key )))
            {
                write_error( L"System.UnauthorizedAccessException", L"PermissionDenied",
                             L"System.UnauthorizedAccessException", new_string( p.name ), L"%s", system_message( status ) );
                continue;
            }
            if (value) set_reg_value( key, L"", value, type ? reg_type( type ) : 0 );
            RegCloseKey( key );
            emit( c, new_reg_key( &p ) );
        }
        else if (p.provider != P_FILES)
        {
            set_variable( format( p.provider == P_ENV ? L"env:%s" : p.provider == P_FUNCTION ? L"function:%s" : L"%s",
                                  p.name ), value ? value : new_string( L"" ) );
            emit( c, path_item( &p ) );
        }
        else if (type && starts_with( L"Directory", type ))
        {
            int error = SHCreateDirectoryExW( NULL, p.name, NULL );
            if (error && !(force && error == ERROR_ALREADY_EXISTS))
            {
                if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
                    write_error( L"System.IO.IOException", L"ResourceExists", L"DirectoryExist", new_string( p.name ),
                                 L"An item with the specified name %s already exists.", p.name );
                else file_error( c, error, p.name, L"CreateDirectoryIOError" );
                continue;
            }
            emit( c, new_file( p.name, p.name, NULL ) );
        }
        else if (type && one_of( type, L"SymbolicLink|HardLink|Junction" ))
        {
            WCHAR *target = full_path( value ? to_string( value ) : string_arg( c, L"Target" ) ?
                                       string_arg( c, L"Target" ) : L"" );
            BOOL directory = GetFileAttributesW( target ) != INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW( target ) & FILE_ATTRIBUTE_DIRECTORY;
            if (same( type, L"HardLink" ) ? !CreateHardLinkW( p.name, target, NULL ) : !CreateSymbolicLinkW( p.name,
                    target, directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0 ))
                file_error( c, GetLastError(), p.name, L"NewItemIOError" );
            else emit( c, new_file( p.name, p.name, NULL ) );
        }
        else
        {
            WCHAR *text = value ? to_string( value ) : xstrdup( L"" );
            struct encoding utf8 = { CP_UTF8, FALSE };
            if (!force && path_exists( &p ))
            {
                write_error( L"System.IO.IOException", L"WriteError", L"NewItemIOError", new_string( p.name ),
                             L"The file '%s' already exists.", p.name );
                continue;
            }
            if (force) SHCreateDirectoryExW( NULL, path_parent( p.name ), NULL );
            if (!write_text( p.name, text, wcslen( text ), utf8, FALSE ))
                file_error( c, GetLastError(), p.name, L"NewItemIOError" );
            else emit( c, new_file( p.name, p.name, NULL ) );
        }
    }
}

/* deletes a directory with its contents */
static DWORD remove_tree( const WCHAR *path, BOOL force )
{
    struct value *items = list_directory( path, L"*", FALSE, 3 );
    DWORD error = 0, one;
    unsigned int i;

    for (i = 0; i < items->count; i++)
    {
        struct file_data *data = item( items, i )->obj->data;
        DWORD attr = data->attr.dwFileAttributes;
        if (force && attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW( data->path, attr & ~FILE_ATTRIBUTE_READONLY );
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) one = DeleteFileW( data->path ) ? 0 : GetLastError();
        else if (attr & FILE_ATTRIBUTE_REPARSE_POINT) one = RemoveDirectoryW( data->path ) ? 0 : GetLastError();
        else one = remove_tree( data->path, force );
        if (one) error = one;
    }
    if (!error && !RemoveDirectoryW( path )) error = GetLastError();
    return error;
}

void delete_tree( const WCHAR *path, BOOL force )
{
    DWORD error = remove_tree( path, force );
    if (error) throw_file_error( error, path );
}

void cmd_remove_item( struct call *c )
{
    struct value *paths = target_paths( c, FALSE ), *include = arg( c, L"Include" ), *exclude = arg( c, L"Exclude" );
    WCHAR *filter = string_arg( c, L"Filter" );
    BOOL recurse = flag_arg( c, L"Recurse" ), force = flag_arg( c, L"Force" );
    unsigned int i;

    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        const WCHAR *name = path_name( p.name );
        DWORD attr, error = 0;

        if ((include && !matches_any( include, name )) || (exclude && matches_any( exclude, name )) ||
            (filter && !wildcard_match( filter, name, FALSE )))
            continue;
        if (flag_arg( c, L"WhatIf" ))
        {
            host_line( format( L"What if: Performing the operation \"Remove Item\" on target \"%s\".", p.name ) );
            continue;
        }
        if (p.provider == P_REGISTRY)
        {
            struct value *sub = new_array();
            HKEY key;
            if (!open_key( &p, KEY_READ, &key )) { sub = subkey_names( key ); RegCloseKey( key ); }
            if (!*p.subkey || (sub->count && !recurse))
                write_error( L"System.InvalidOperationException", L"InvalidOperation", L"RecurseNotSpecified",
                             new_string( p.name ),
                             L"The item at %s has children and the Recurse parameter was not specified.", p.name );
            else if ((error = RegDeleteTreeW( p.root, p.subkey )))
                write_error( L"System.Security.SecurityException", L"PermissionDenied",
                             L"System.Security.SecurityException", new_string( p.name ), L"%s", system_message( error ) );
            continue;
        }
        if (p.provider != P_FILES)
        {
            struct scope *scope;
            struct function **f;
            struct variable **v;
            if (p.provider == P_ENV) SetEnvironmentVariableW( p.name, NULL );
            for (scope = ctx.scope; scope && p.provider == P_FUNCTION; scope = scope->parent)
                for (f = &scope->functions; *f; f = &(*f)->next) if (same( (*f)->name, p.name )) { *f = (*f)->next; break; }
            if (p.provider == P_VARIABLE)
                for (v = &ctx.scope->variables; *v; v = &(*v)->next)
                    if (same( (*v)->key, p.name )) { *v = (*v)->next; break; }
            continue;
        }
        attr = GetFileAttributesW( p.name );
        if (attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM) && !force)
        {
            write_error( L"System.IO.IOException", L"PermissionDenied", L"RemoveFileSystemItemUnAuthorizedAccess",
                         new_file( p.name, p.name, NULL ),
                         L"Cannot remove item %s: You do not have sufficient access rights to perform this operation.",
                         p.name );
            continue;
        }
        if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW( p.name, attr & ~FILE_ATTRIBUTE_READONLY );
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) { if (!DeleteFileW( p.name )) error = GetLastError(); }
        else if (recurse && !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) error = remove_tree( p.name, force );
        else if (!RemoveDirectoryW( p.name )) error = GetLastError();
        if (error == ERROR_DIR_NOT_EMPTY && !recurse)
            write_error( L"System.InvalidOperationException", L"InvalidOperation", L"RecurseNotSpecified",
                         new_string( p.name ),
                         L"The item at %s has children and the Recurse parameter was not specified.", p.name );
        else if (error)
        {
            WCHAR *message;
            const WCHAR *exception = file_exception( error, p.name, &message );
            write_error( exception, L"WriteError", L"RemoveFileSystemItemIOError", new_file( p.name, p.name, NULL ),
                         L"Cannot remove item %s: %s", p.name, message );
        }
    }
}

static DWORD copy_one( const WCHAR *from, const WCHAR *to, BOOL force )
{
    DWORD attr = GetFileAttributesW( to );
    if (force && attr != INVALID_FILE_ATTRIBUTES && attr & FILE_ATTRIBUTE_READONLY)
        SetFileAttributesW( to, attr & ~FILE_ATTRIBUTE_READONLY );
    return CopyFileW( from, to, FALSE ) ? 0 : GetLastError();
}

static void copy_tree( struct call *c, const WCHAR *from, const WCHAR *to, BOOL force )
{
    struct value *items = list_directory( from, L"*", FALSE, 3 );
    DWORD error;
    unsigned int i;

    if (!CreateDirectoryW( to, NULL ) && GetLastError() != ERROR_ALREADY_EXISTS)
    {
        file_error( c, GetLastError(), to, L"CopyDirectoryInfoItemIOError" );
        return;
    }
    for (i = 0; i < items->count; i++)
    {
        struct file_data *data = item( items, i )->obj->data;
        WCHAR *target = join_path( to, path_name( data->path ) );
        if (arg( c, L"Exclude" ) && matches_any( arg( c, L"Exclude" ), path_name( data->path ) )) continue;
        if (data->attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) copy_tree( c, data->path, target, force );
        else if ((error = copy_one( data->path, target, force )))
            file_error( c, error, target, L"CopyFileInfoItemIOError" );
    }
}

BOOL is_directory( const WCHAR *path )
{
    DWORD attr = GetFileAttributesW( path );
    return attr != INVALID_FILE_ATTRIBUTES && attr & FILE_ATTRIBUTE_DIRECTORY;
}

void cmd_copy_item( struct call *c )
{
    struct value *paths = target_paths( c, FALSE ), *exclude = arg( c, L"Exclude" ), *include = arg( c, L"Include" );
    struct path to = parse_path( arg( c, L"Destination" ) ? string_arg( c, L"Destination" ) : other_location ?
                                 other_location : L"." );
    WCHAR *filter = string_arg( c, L"Filter" );
    BOOL force = flag_arg( c, L"Force" ), into = is_directory( to.name );
    unsigned int i;
    DWORD error;

    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        const WCHAR *name = path_name( p.name );
        WCHAR *target = into ? join_path( to.name, name ) : to.name;

        if ((include && !matches_any( include, name )) || (exclude && matches_any( exclude, name )) ||
            (filter && !wildcard_match( filter, name, FALSE )))
            continue;
        if (flag_arg( c, L"WhatIf" ))
        {
            host_line( format( L"What if: Performing the operation \"Copy Item\" on target \"Item: %s Destination: %s\".",
                               p.name, target ) );
            continue;
        }
        if (p.provider == P_REGISTRY && to.provider == P_REGISTRY)
        {
            struct path dest = to;
            HKEY from, key;
            if (path_exists( &to )) set_registry_path( &dest, join_path( to.name, name ) );
            if (open_key( &p, KEY_READ, &from )) continue;
            if (!create_key( &dest, KEY_ALL_ACCESS, &key ))
            {
                if (flag_arg( c, L"Recurse" )) RegCopyTreeW( from, NULL, key );
                else
                {
                    struct value *names = value_names( from );
                    unsigned int j;
                    DWORD type;
                    for (j = 0; j < names->count; j++)
                    {
                        struct value *v = query_value( from, item( names, j )->s, FALSE, &type );
                        set_reg_value( key, item( names, j )->s, v, type );
                    }
                }
                RegCloseKey( key );
            }
            RegCloseKey( from );
            continue;
        }
        if (p.provider != P_FILES || to.provider != P_FILES)
        {
            write_error( L"System.Management.Automation.PSArgumentException", L"InvalidArgument", L"Argument",
                         new_string( to.name ), L"Source and destination path did not resolve to the same provider." );
            continue;
        }
        if (same( p.name, target ))
        {
            write_error( L"System.IO.IOException", L"WriteError", L"CopyError", new_string( p.name ),
                         L"Cannot overwrite the item %s with itself.", p.name );
            continue;
        }
        if (is_directory( p.name ))
        {
            if (flag_arg( c, L"Recurse" )) copy_tree( c, p.name, target, force );
            else if (!CreateDirectoryW( target, NULL ) && GetLastError() != ERROR_ALREADY_EXISTS)
                file_error( c, GetLastError(), target, L"CopyDirectoryInfoItemIOError" );
        }
        else if ((error = copy_one( p.name, target, force )))
        {
            file_error( c, error, target, L"CopyFileInfoItemUnauthorizedAccessError" );
            continue;
        }
        if (flag_arg( c, L"PassThru" )) emit( c, new_file( target, target, NULL ) );
    }
}

void cmd_move_item( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    BOOL rename = same( c->cmdlet->name, L"Rename-Item" ), force = flag_arg( c, L"Force" ), into;
    struct value *dest = arg( c, rename ? L"NewName" : L"Destination" );
    struct path to = { P_FILES };
    unsigned int i;

    if (!rename) to = parse_path( dest ? to_string( dest ) : other_location ? other_location : L"." );
    into = !rename && is_directory( to.name );
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        WCHAR *target;
        DWORD flags;
        BOOL ok;

        if (rename)
        {
            struct value *name = dest && dest->type == V_BLOCK ? item_block_value( dest, path_item( &p ) ) : dest;
            target = join_path( path_parent( p.name ), name ? path_name( to_string( name ) ) : L"" );
        }
        else target = into ? join_path( to.name, path_name( p.name ) ) : to.name;
        if (flag_arg( c, L"WhatIf" ))
        {
            host_line( format( L"What if: Performing the operation \"%s\" on target \"Item: %s Destination: %s\".",
                               rename ? L"Rename File" : L"Move File", p.name, target ) );
            continue;
        }
        if (p.provider == P_REGISTRY)
        {
            struct path out = { P_REGISTRY };
            HKEY from, key;
            set_registry_path( &out, rename ? target : path_exists( &to ) ? join_path( to.name, path_name( p.name ) ) :
                               to.name );
            if (!open_key( &p, KEY_READ, &from ))
            {
                ok = !create_key( &out, KEY_ALL_ACCESS, &key );
                if (ok) { RegCopyTreeW( from, NULL, key ); RegCloseKey( key ); }
                RegCloseKey( from );
                if (ok) RegDeleteTreeW( p.root, p.subkey );
            }
            continue;
        }
        flags = MOVEFILE_COPY_ALLOWED;
        if (force && !is_directory( target )) flags |= MOVEFILE_REPLACE_EXISTING;
        ok = MoveFileExW( p.name, target, flags );
        if (!ok && is_directory( p.name ) && GetLastError() == ERROR_NOT_SAME_DEVICE)
        {
            copy_tree( c, p.name, target, force );
            ok = !remove_tree( p.name, force );
        }
        if (!ok)
        {
            DWORD error = GetLastError();
            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
                write_error( L"System.IO.IOException", L"WriteError", rename ? L"RenameItemIOError" :
                             L"MoveFileInfoItemIOError", path_item( &p ),
                             L"Cannot create a file when that file already exists.\r\n" );
            else file_error( c, error, p.name, L"MoveFileInfoItemIOError" );
            continue;
        }
        if (flag_arg( c, L"PassThru" )) emit( c, new_file( target, target, NULL ) );
    }
}

void cmd_invoke_item( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;
    for (i = 0; i < paths->count; i++)
    {
        SHELLEXECUTEINFOW info = { .cbSize = sizeof(info), .fMask = SEE_MASK_FLAG_NO_UI, .lpFile = item( paths, i )->s,
                                   .nShow = SW_SHOWNORMAL };
        if (!ShellExecuteExW( &info )) file_error( c, GetLastError(), info.lpFile, L"InvokeItemError" );
    }
}

/* contents */

void cmd_get_content( struct call *c )
{
    struct value *paths = target_paths( c, FALSE ), *total = arg( c, L"TotalCount" ), *tail = arg( c, L"Tail" );
    struct encoding encoding = parse_encoding( arg( c, L"Encoding" ), CP_ACP );
    unsigned int i, j;

    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        struct array_sink lines = { { array_sink_write }, new_array() };
        DWORD size, start = 0, end;
        char *data;
        WCHAR *text;

        if (p.provider != P_FILES) { emit( c, member_of( path_item( &p ), L"Value" ) ); continue; }
        if (is_directory( p.name ))
        {
            write_error( L"System.UnauthorizedAccessException", L"PermissionDenied",
                         L"GetContentReaderUnauthorizedAccessError", new_string( p.name ),
                         L"Access to the path '%s' is denied.", p.name );
            continue;
        }
        if (!(data = read_file( p.name, &size )))
        {
            file_error( c, GetLastError(), p.name, L"GetContentReaderIOError" );
            continue;
        }
        if (encoding.cp == 0xffff)
        {
            struct value *bytes = new_bytes( data, size );
            if (arg( c, L"ReadCount" ) && !to_int( arg( c, L"ReadCount" ) )) emit( c, bytes );
            else emit_all( c->out, bytes );
            continue;
        }
        text = decode_text( data, size, encoding.cp );
        if (flag_arg( c, L"Raw" )) { if (size) emit( c, new_string( text ) ); continue; }
        emit_lines( &lines.sink, text );
        end = lines.array->count;
        if (total && to_int( total ) < end) end = to_int( total );
        if (tail && to_int( tail ) < end) start = end - to_int( tail );
        if (arg( c, L"ReadCount" ) && !to_int( arg( c, L"ReadCount" ) )) { emit( c, lines.array ); continue; }
        for (j = start; j < end; j++)
        {
            struct value *line = item( lines.array, j );
            emit( c, line );
        }
    }
}

void cmd_set_content( struct call *c )
{
    BOOL append = same( c->cmdlet->name, L"Add-Content" ), no_newline = flag_arg( c, L"NoNewline" );
    struct encoding encoding = parse_encoding( arg( c, L"Encoding" ), CP_ACP );
    struct value *value = arg( c, L"Value" ), *input = c->input, *paths, *bytes = NULL;
    struct text t = { NULL };
    unsigned int i;

    if (!value) value = input;
    c->input = new_array();
    if (!arg( c, L"Path" ) && !arg( c, L"LiteralPath" ))
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: Path." );
    paths = target_paths( c, TRUE );
    if (encoding.cp == 0xffff) bytes = convert_to( value, L"System.Byte[]" );
    else for (i = 0; i < list_count( value ); i++)
    {
        text_add( &t, to_string( list_item( value, i ) ) );
        if (!no_newline) text_add( &t, L"\r\n" );
    }
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        struct encoding one = encoding;
        BOOL ok;

        if (p.provider != P_FILES)
        {
            if (p.provider == P_ENV) SetEnvironmentVariableW( p.name, join_values( value, L"\r\n" ) );
            else if (p.provider == P_VARIABLE) set_variable( p.name, value );
            else if (p.provider == P_FUNCTION)
                set_function( p.name, convert_to( value, L"System.Management.Automation.ScriptBlock" ) );
            continue;
        }
        if (append && !arg( c, L"Encoding" ))  /* goes on in the encoding the file has */
        {
            DWORD size;
            char *data = read_file( p.name, &size );
            if (data && size >= 2 && (BYTE)data[0] == 0xff && (BYTE)data[1] == 0xfe) one.cp = 1200;
            else if (data && size >= 3 && (BYTE)data[0] == 0xef && (BYTE)data[1] == 0xbb) one.cp = CP_UTF8;
        }
        if (flag_arg( c, L"Force" ) && path_exists( &p ))
            SetFileAttributesW( p.name, GetFileAttributesW( p.name ) & ~FILE_ATTRIBUTE_READONLY );
        ok = bytes ? write_file( p.name, bytes->bytes, bytes->count, append ) : write_text( p.name, text_get( &t ), t.len,
                one, append );
        if (!ok)
            file_error( c, GetLastError(), p.name, GetLastError() == ERROR_PATH_NOT_FOUND ?
                        L"GetContentWriterDirectoryNotFoundError" : L"GetContentWriterIOError" );
        else if (flag_arg( c, L"PassThru" )) emit_all( c->out, value );
    }
}

void cmd_clear_content( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        if (p.provider == P_FILES && !write_file( p.name, "", 0, FALSE ))
            file_error( c, GetLastError(), p.name, L"ClearContentIOError" );
    }
}

void cmd_out_file( struct call *c )
{
    struct value *path = arg( c, L"FilePath" ), *input = arg( c, L"InputObject" );
    struct encoding encoding = parse_encoding( arg( c, L"Encoding" ), 1200 );
    int width = arg( c, L"Width" ) ? to_int( arg( c, L"Width" ) ) - 1 : output_width();
    struct path p;
    WCHAR *text, *message;
    const WCHAR *exception;

    if (!path && !(path = arg( c, L"LiteralPath" )))
        throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                     L"Cannot process command because of one or more missing mandatory parameters: FilePath." );
    p = parse_path( to_string( path ) );
    if (flag_arg( c, L"NoClobber" ) && path_exists( &p ))
        throw_error( L"System.IO.IOException", L"ResourceExists", L"NoClobber", new_string( p.name ),
                     L"The file '%s' already exists.", p.name );
    if (input && input->type != V_ARRAY) { struct value *list = new_array(); array_add( list, input ); input = list; }
    text = flag_arg( c, L"NoNewline" ) ? join_values( input ? input : c->input, L"" ) : objects_to_text( input ? input :
            c->input, width );
    if (p.provider == P_FILES && write_text( p.name, text, wcslen( text ), encoding, flag_arg( c, L"Append" ) )) return;
    exception = file_exception( GetLastError(), p.name, &message );
    throw_error( exception, L"OpenError", L"FileOpenFailure", null, L"%s", message );
}

void cmd_tee_object( struct call *c )
{
    struct value *path = arg( c, L"FilePath" ), *variable = arg( c, L"Variable" );
    unsigned int i;
    if (variable) set_variable( to_string( variable ), unwrap( c->input ) );
    else if (path) write_redirected( to_string( path ), c->input, flag_arg( c, L"Append" ) );
    for (i = 0; i < c->input->count; i++) emit( c, item( c->input, i ) );
}

/* properties */

static void add_provider_properties( struct value *obj, const struct path *p )
{
    static const WCHAR *const names[] = { L"PSPath", L"PSParentPath", L"PSChildName", L"PSDrive", L"PSProvider" };
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(names); i++)
    {
        struct value *v = provider_property( p->provider, p->name, TRUE, names[i] );
        if (i != 3 || v->type != V_NULL) object_set( obj, names[i], v );
    }
}

static void property_missing( const WCHAR *name, const struct path *p )
{
    write_error( L"System.Management.Automation.PSArgumentException", L"InvalidArgument",
                 L"System.Management.Automation.PSArgumentException",
                 new_string( name ), L"Property %s does not exist at path %s.", name, p->name );
}

void cmd_get_item_property( struct call *c )
{
    BOOL value_only = same( c->cmdlet->name, L"Get-ItemPropertyValue" );
    struct value *names = arg( c, L"Name" ), *paths;
    unsigned int i, j, k;

    if (value_only && !names) { names = arg( c, L"Path" ); c->args[0] = new_string( L"." ); }
    paths = target_paths( c, FALSE );
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        struct value *obj = new_object( custom_object ), *all = new_array();
        HKEY key = NULL;

        if (p.provider == P_REGISTRY)
        {
            if (open_key( &p, KEY_READ, &key )) { path_not_found( &p ); continue; }
            all = value_names( key );
        }
        else if (p.provider == P_FILES)
        {
            struct value *file = path_item( &p );
            if (!names) { emit( c, file ); continue; }
            all = property_names( file );
        }
        if (!names)
            for (j = 0; j < all->count; j++)
                object_set( obj, item( all, j )->s, query_value( key, item( all, j )->s, TRUE, NULL ) );
        else for (k = 0; k < list_count( names ); k++)
        {
            WCHAR *want = to_string( list_item( names, k ) );
            BOOL found = FALSE;
            for (j = 0; j < all->count; j++)
            {
                WCHAR *name = item( all, j )->s;
                struct value *v;
                if (!wildcard_match( want, name, FALSE )) continue;
                found = TRUE;
                v = key ? query_value( key, name, TRUE, NULL ) : member_of( path_item( &p ), name );
                if (!v) v = null;
                if (value_only) emit( c, v ); else object_set( obj, name, v );
            }
            if (!found && !has_wildcards( want )) property_missing( want, &p );
        }
        if (key) RegCloseKey( key );
        if (value_only || (names && !obj->obj->count)) continue;
        add_provider_properties( obj, &p );
        emit( c, obj );
    }
}

void cmd_set_item_property( struct call *c )
{
    BOOL create = same( c->cmdlet->name, L"New-ItemProperty" );
    struct value *names = arg( c, L"Name" ), *value = arg( c, L"Value" ), *input = arg( c, L"InputObject" ),
        *type = arg( c, create ? L"PropertyType" : L"Type" );
    struct value *paths = target_paths( c, FALSE );
    unsigned int i, j;

    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        struct value *obj = new_object( custom_object ), *list = new_hash( TRUE );
        LSTATUS status = 0;
        HKEY key;

        if (input && input->type == V_OBJECT)
            for (j = 0; j < input->obj->count; j++)
            {
                if (!starts_with( input->obj->props[j].name, L"PS" ))
                    hash_set( list, new_string( input->obj->props[j].name ), input->obj->props[j].value );
            }
        for (j = 0; names && j < list_count( names ); j++)
            hash_set( list, list_item( names, j ), value ? value : create ? new_string( L"" ) : null );
        if (p.provider == P_FILES)
        {
            struct value *file = path_item( &p );
            for (j = 0; j < list->hash_count; j++)
                set_member( file, to_string( list->entries[j].key ), list->entries[j].value );
            continue;
        }
        if (p.provider != P_REGISTRY) continue;
        if ((status = open_key( &p, KEY_READ | KEY_WRITE, &key )))
        {
            write_error( L"System.Security.SecurityException", L"PermissionDenied", L"System.Security.SecurityException",
                         new_string( p.name ), L"Requested registry access is not allowed." );
            continue;
        }
        for (j = 0; j < list->hash_count; j++)
        {
            WCHAR *name = to_string( list->entries[j].key );
            DWORD kind = type ? reg_type( to_string( type ) ) : 0, old;
            struct value *now = query_value( key, name, FALSE, &old );
            if (create && now && !flag_arg( c, L"Force" ))
            {
                write_error( L"System.IO.IOException", L"WriteError", L"System.IO.IOException", new_string( p.name ),
                             L"The property already exists." );
                continue;
            }
            if (!create && !kind && now) kind = old;  /* an existing value keeps its type */
            if ((status = set_reg_value( key, name, list->entries[j].value, kind )))
                write_error( L"System.IO.IOException", L"WriteError", L"System.IO.IOException", new_string( p.name ),
                             L"%s", system_message( status ) );
            now = query_value( key, name, TRUE, NULL );
            object_set( obj, name, now ? now : null );
        }
        RegCloseKey( key );
        if (!obj->obj->count || (!create && !flag_arg( c, L"PassThru" ))) continue;
        add_provider_properties( obj, &p );
        emit( c, obj );
    }
}

void cmd_remove_item_property( struct call *c )
{
    BOOL rename = same( c->cmdlet->name, L"Rename-ItemProperty" );
    struct value *names = arg( c, L"Name" ), *paths = target_paths( c, FALSE );
    unsigned int i, j, k;

    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        struct value *all;
        HKEY key;

        if (p.provider != P_REGISTRY || open_key( &p, KEY_READ | KEY_WRITE, &key )) continue;
        all = value_names( key );
        for (j = 0; j < list_count( names ); j++)
        {
            WCHAR *want = to_string( list_item( names, j ) );
            BOOL found = FALSE;
            for (k = 0; k < all->count; k++)
            {
                WCHAR *name = item( all, k )->s;
                DWORD type;
                if (!wildcard_match( want, name, FALSE )) continue;
                found = TRUE;
                if (rename) set_reg_value( key, string_arg( c, L"NewName" ), query_value( key, name, FALSE, &type ), type );
                RegDeleteValueW( key, same( name, L"(default)" ) ? L"" : name );
            }
            if (!found && !has_wildcards( want )) property_missing( want, &p );
        }
        RegCloseKey( key );
    }
}

void cmd_set_item( struct call *c )
{
    struct value *paths = target_paths( c, TRUE ), *value = arg( c, L"Value" );
    unsigned int i;
    HKEY key;

    if (!value) value = unwrap( c->input );
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        if (p.provider == P_REGISTRY)
        {
            if (!create_key( &p, KEY_WRITE, &key )) { set_reg_value( key, L"", value, 0 ); RegCloseKey( key ); }
        }
        else if (p.provider == P_FILES)
            write_error( L"System.Management.Automation.PSNotSupportedException", L"NotImplemented", L"NotSupported",
                         null, L"Provider operation stopped because the provider does not support this operation." );
        else
            set_variable( format( p.provider == P_ENV ? L"env:%s" : p.provider == P_FUNCTION ? L"function:%s" : L"%s",
                                  p.name ), value );
    }
}

/* paths */

void cmd_join_path( struct call *c )
{
    struct value *paths = arg( c, L"Path" ), *child = arg( c, L"ChildPath" );
    unsigned int i, j;
    if (!paths) paths = c->input;
    if (paths->type == V_NULL || (paths->type == V_STRING && !paths->len))
        throw_error( binding_exception, L"InvalidData", L"ParameterArgumentValidationErrorNullNotAllowed", null,
                     L"Cannot bind argument to parameter 'Path' because it is %s.", paths->type == V_NULL ? L"null" :
                     L"an empty string" );
    for (i = 0; i < list_count( paths ); i++)
        for (j = 0; j < (child ? max( list_count( child ), 1 ) : 1); j++)
        {
            WCHAR *path = join_path( to_string( list_item( paths, i ) ), child && list_count( child ) ?
                                     to_string( list_item( child, j ) ) : L"" ), *q;
            for (q = path; *q; q++) if (*q == '/') *q = '\\';
            if (!flag_arg( c, L"Resolve" )) emit( c, new_string( path ) );
            else if (has_wildcards( path )) emit_all( c->out, expand_wildcards( path ) );
            else
            {
                struct path p = parse_path( path );
                if (path_exists( &p )) emit( c, new_string( p.name ) ); else path_not_found( &p );
            }
        }
}

void cmd_split_path( struct call *c )
{
    struct value *paths = arg( c, L"Path" ) ? arg( c, L"Path" ) : arg( c, L"LiteralPath" );
    unsigned int i;
    if (!paths) paths = c->input;
    for (i = 0; i < list_count( paths ); i++)
    {
        WCHAR *s = to_string( list_item( paths, i ) );
        const WCHAR *colon = wcschr( s, ':' );
        if (wcsstr( s, L"::" )) colon = wcschr( wcsstr( s, L"::" ) + 2, ':' );
        if (flag_arg( c, L"Leaf" )) emit( c, new_string( path_name( s ) ) );
        else if (flag_arg( c, L"IsAbsolute" )) emit( c, new_bool( colon != NULL || (s[0] == '\\' && s[1] == '\\') ) );
        else if (flag_arg( c, L"Qualifier" ))
        {
            if (colon) emit( c, new_string_len( s, colon - s + 1 ) );
            else
                write_error( L"System.FormatException", L"InvalidArgument", L"ParsePathFormatError", new_string( s ),
                             L"Cannot parse path because path '%s' does not have a qualifier specified.", s );
        }
        else if (flag_arg( c, L"NoQualifier" )) emit( c, new_string( colon ? colon + 1 : s ) );
        else emit( c, new_string( path_parent( s ) ) );
    }
}

void cmd_resolve_path( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;
    for (i = 0; i < paths->count; i++)
    {
        struct path p = parse_path( item( paths, i )->s );
        if (same( c->cmdlet->name, L"Convert-Path" )) emit( c, new_string( p.name ) );
        else if (flag_arg( c, L"Relative" ))
        {
            WCHAR *here = current_directory();
            size_t len = wcslen( here );
            emit( c, new_string( !wcsnicmp( p.name, here, len ) && p.name[len] == '\\' ? format( L".%s", p.name + len ) :
                                 p.name ) );
        }
        else
        {
            struct value *v = new_object( L"System.Management.Automation.PathInfo" );
            v->obj->text = p.name;
            object_set( v, L"Drive", new_string_len( p.name, wcscspn( p.name, L":" ) ) );
            object_set( v, L"Provider", new_string( provider_names[p.provider] ) );
            object_set( v, L"ProviderPath", new_string( p.name ) );
            object_set( v, L"Path", new_string( p.name ) );
            emit( c, v );
        }
    }
}

static struct value *location_stack;

static void change_location( struct call *c, const WCHAR *s )
{
    struct path p = parse_path( s );
    if (has_wildcards( s ))
    {
        struct value *found = expand_wildcards( s );
        if (found->count == 1) p = parse_path( item( found, 0 )->s );
    }
    if (!path_exists( &p )) { path_not_found( &p ); return; }
    if (p.provider != P_FILES)
    {
        other_location = p.provider == P_REGISTRY ? format( p.drive && *p.subkey ? L"%s:\\%s" : p.drive ? L"%s:\\" :
                                                            L"Registry::%s", p.drive ? p.drive : p.name, p.subkey ) :
                                                            qualified( &p );
        return;
    }
    if (!SetCurrentDirectoryW( p.name )) { path_not_found( &p ); return; }
    other_location = NULL;
}

void cmd_location( struct call *c )
{
    const WCHAR *name = c->cmdlet->name;
    struct value *path = arg( c, L"Path" ) ? arg( c, L"Path" ) : arg( c, L"LiteralPath" );

    if (!path && c->input->count)
    {
        path = item( c->input, 0 );
        if (path->type == V_OBJECT && get_member( path, L"PSPath" )) path = get_member( path, L"PSPath" );
    }
    if (same( name, L"Get-Location" )) { emit( c, location() ); return; }
    if (!location_stack) location_stack = new_list( NULL );
    if (same( name, L"Push-Location" )) array_add( location_stack, location() );
    if (same( name, L"Pop-Location" ))
    {
        if (location_stack->count) change_location( c, to_string( item( location_stack, --location_stack->count ) ) );
        return;
    }
    if (path) change_location( c, to_string( path ) );
    if (flag_arg( c, L"PassThru" )) emit( c, location() );
}

void cmd_drives( struct call *c )
{
    struct value *name = arg( c, L"Name" );
    unsigned int i;

    if (same( c->cmdlet->name, L"New-PSDrive" ))
    {
        struct value *provider = arg( c, L"PSProvider" ), *root = arg( c, L"Root" ),
            *v = new_object( L"System.Management.Automation.PSDriveInfo" );
        WCHAR *path;
        if (!name || !provider || !root)
            throw_error( binding_exception, L"InvalidArgument", L"MissingMandatoryParameter", null,
                         L"Cannot process command because of one or more missing mandatory parameters: Name PSProvider "
                         L"Root." );
        path = wcsstr( to_string( root ), L"::" ) ? to_string( root ) :
            format( same( to_string( provider ), L"Registry" ) ? L"Registry::%s" : L"%s", to_string( root ) );
        if (!user_drives) user_drives = new_hash( FALSE );
        hash_set( user_drives, new_string( to_string( name ) ), new_string( path ) );
        object_set( v, L"Name", new_string( to_string( name ) ) );
        object_set( v, L"Provider", new_string( to_string( provider ) ) );
        object_set( v, L"Root", new_string( to_string( root ) ) );
        v->obj->text = to_string( name );
        emit( c, v );
        return;
    }
    if (same( c->cmdlet->name, L"Remove-PSDrive" ))
    {
        for (i = 0; user_drives && i < list_count( name ); i++) hash_remove( user_drives, list_item( name, i ) );
        return;
    }
    {
        struct value *all = new_hash( TRUE );
        DWORD drives = GetLogicalDrives();
        static const WCHAR *const fixed[][3] = { { L"Alias", L"Alias", L"" }, { L"Env", L"Environment", L"" },
                                                 { L"Function", L"Function", L"" },
            { L"HKCU", L"Registry", L"HKEY_CURRENT_USER" }, { L"HKLM", L"Registry", L"HKEY_LOCAL_MACHINE" },
            { L"Variable", L"Variable", L"" } };
        BOOL found = FALSE;
        for (i = 0; i < 26; i++)
            if (drives & (1 << i))
                hash_set( all, new_string( format( L"%c", 'A' + i ) ), new_string( format( L"%c:\\", 'A' + i ) ) );
        for (i = 0; i < ARRAY_SIZE(fixed); i++) hash_set( all, new_string( fixed[i][0] ), new_string( fixed[i][2] ) );
        for (i = 0; user_drives && i < user_drives->hash_count; i++)
            hash_set( all, user_drives->entries[i].key, user_drives->entries[i].value );
        for (i = 0; i < all->hash_count; i++)
        {
            struct value *v = new_object( L"System.Management.Automation.PSDriveInfo" ),
                *provider = new_string( L"FileSystem" );
            WCHAR *drive = to_string( all->entries[i].key );
            unsigned int j;
            ULARGE_INTEGER available, size;
            for (j = 0; j < ARRAY_SIZE(fixed); j++) if (same( fixed[j][0], drive )) provider = new_string( fixed[j][1] );
            if (starts_with( to_string( all->entries[i].value ), L"Registry::" )) provider = new_string( L"Registry" );
            if (name && !matches_any( name, drive )) continue;
            if (arg( c, L"PSProvider" ) && !matches_any( arg( c, L"PSProvider" ), provider->s )) continue;
            found = TRUE;
            v->obj->text = drive;
            if (!drive[1] && GetDiskFreeSpaceExW( to_string( all->entries[i].value ), &available, &size, NULL ))
            {
                object_set( v, L"Used", new_number( size.QuadPart - available.QuadPart, I_INT64 ) );
                object_set( v, L"Free", new_number( available.QuadPart, I_INT64 ) );
            }
            object_set( v, L"Name", new_string( drive ) );
            object_set( v, L"Provider", provider );
            object_set( v, L"Root", all->entries[i].value );
            emit( c, v );
        }
        if (!found && name && !has_wildcards( to_string( name ) ))
            write_error( L"System.Management.Automation.DriveNotFoundException", L"ObjectNotFound",
                         L"GetLocationNoMatchingDrive", name,
                         L"Cannot find drive. A drive with the name '%s' does not exist.", to_string( name ) );
    }
}

void cmd_unblock_file( struct call *c )
{
    struct value *paths = target_paths( c, FALSE );
    unsigned int i;
    for (i = 0; i < paths->count; i++) DeleteFileW( format( L"%s:Zone.Identifier", item( paths, i )->s ) );
}

void cmd_get_file_hash( struct call *c )
{
    static const struct { const WCHAR *name; ALG_ID id; } algorithms[] =
        { { L"SHA256", CALG_SHA_256 }, { L"SHA1", CALG_SHA1 }, { L"MD5", CALG_MD5 }, { L"SHA384", CALG_SHA_384 },
          { L"SHA512", CALG_SHA_512 } };
    WCHAR *name = string_arg( c, L"Algorithm" );
    struct value *paths = target_paths( c, FALSE );
    unsigned int i, j, algorithm = 0;
    HCRYPTPROV provider;

    for (i = 0; name && i < ARRAY_SIZE(algorithms); i++) if (same( name, algorithms[i].name )) algorithm = i;
    if (!CryptAcquireContextW( &provider, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT )) return;
    for (i = 0; i < paths->count; i++)
    {
        HANDLE file = CreateFileW( item( paths, i )->s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                   OPEN_EXISTING, 0, NULL );
        struct value *v = new_object( L"Microsoft.Powershell.Utility.FileHash" );
        BYTE buffer[32768];
        DWORD read, size = 64;
        struct text t = { NULL };
        HCRYPTHASH hash;

        if (file == INVALID_HANDLE_VALUE)
        {
            write_error( L"Microsoft.PowerShell.Commands.WriteErrorException", L"ReadError", L"FileReadError",
                         item( paths, i ), L"The file '%s' cannot be read: %s", item( paths, i )->s,
                             system_message( GetLastError() ) );
            continue;
        }
        if (CryptCreateHash( provider, algorithms[algorithm].id, 0, 0, &hash ))
        {
            while (ReadFile( file, buffer, sizeof(buffer), &read, NULL ) && read) CryptHashData( hash, buffer, read, 0 );
            if (CryptGetHashParam( hash, HP_HASHVAL, buffer, &size, 0 ))
                for (j = 0; j < size; j++) text_add( &t, format( L"%02X", buffer[j] ) );
            CryptDestroyHash( hash );
        }
        CloseHandle( file );
        object_set( v, L"Algorithm", new_string( algorithms[algorithm].name ) );
        object_set( v, L"Hash", new_string( text_get( &t ) ) );
        object_set( v, L"Path", item( paths, i ) );
        emit( c, v );
    }
    CryptReleaseContext( provider, 0 );
}
