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

/* formatting: what a pipeline's output looks like as text. Objects show as a table or a list: as their class's view
 * says, or else as a table up to four properties. */

/* "Label=Property:width" with '>' in front of right-aligned columns; a width of 0 takes what is left */
static const struct view views[] =
{
    { L"System.IO.FileSystemInfo", L"PSParentPath", L"    Directory: ",
      L"Mode=Mode:7,>LastWriteTime=LastWriteTimeText:25,>Length=LengthText:14,Name=Name:0" },
    { L"Microsoft.Win32.RegistryKey", L"PSParentPath", L"    Hive: ", L"Name=PSChildName:30,Property=PropertyText:0" },
    { L"System.Diagnostics.Process", NULL, NULL,
      L">Handles=Handles:7,>NPM(K)=NPM:7,>PM(K)=PM:8,>WS(K)=WSK:10,>CPU(s)=CPUText:10,"
      L">Id=Id:6,>SI=SessionId:3,ProcessName=ProcessName:0" },
    { L"System.ServiceProcess.ServiceController", NULL, NULL, L"Status=Status:8,Name=Name:18,DisplayName=DisplayName:38" },
    { L"System.Management.Automation.CommandInfo", NULL, NULL,
      L"CommandType=CommandType:15,Name=Name:50,Version=Version:10,Source=Source:0" },
    { L"System.Collections.DictionaryEntry", NULL, NULL, L"Name=Name:30,Value=Value:0" },
    { L"System.Management.Automation.PSVariable", NULL, NULL, L"Name=Name:30,Value=Value:0" },
    { L"Microsoft.PowerShell.Commands.GroupInfo", NULL, NULL, L">Count=Count:5,Name=Name:25,Group=Group:0" },
    { L"Microsoft.PowerShell.Commands.MemberDefinition", L"TypeName", L"   TypeName: ",
      L"Name=Name:0,MemberType=MemberType:0,Definition=Definition:0" },
    { L"System.RuntimeType", NULL, NULL, L"IsPublic=IsPublic:8,IsSerial=IsSerial:8,Name=Name:40,BaseType=BaseType:0" },
    { L"System.Version", NULL, NULL, L"Major=Major:6,Minor=Minor:6,Build=Build:6,Revision=Revision:8" },
    { L"System.Management.Automation.PSDriveInfo", NULL, NULL, L"Name=Name:15,Provider=Provider:13,Root=Root:0" },
    { L"System.Management.Automation.Job", NULL, NULL, L"Id=Id:6,Name=Name:15,PSJobTypeName=PSJobTypeName:15,"
      L"State=State:13,HasMoreData=HasMoreData:15,Location=Location:20,Command=Command:0" },
};

/* the properties of a class that its default display shows */
static const struct { const WCHAR *class_name, *names; } default_properties[] =
{
    { L"System.Management.Automation.PathInfo", L"Path" },
    { L"System.Diagnostics.FileVersionInfo", L"ProductVersion|FileVersion|FileName" },
    { L"System.Guid", L"Guid" },
    { L"Microsoft.PowerShell.Commands.GenericMeasureInfo", L"Count|Average|Sum|Maximum|Minimum|Property" },
    { L"Microsoft.PowerShell.Commands.TextMeasureInfo", L"Lines|Words|Characters|Property" },
    { L"Win32_Process", L"ProcessId|Name|HandleCount|WorkingSetSize|VirtualSize" },
    { L"Win32_OperatingSystem", L"SystemDirectory|Organization|BuildNumber|RegisteredUser|SerialNumber|Version" },
    { L"Win32_ComputerSystem", L"Domain|Manufacturer|Model|Name|PrimaryOwnerName|TotalPhysicalMemory" },
};

WCHAR *format_cell( struct value *v )
{
    struct text t = { NULL };
    unsigned int i, count;

    switch (v->type)
    {
    case V_DATE: return format_date( v, L"G" );
    case V_ARRAY: case V_HASH:
        text_char( &t, '{' );
        count = v->type == V_HASH ? v->hash_count : v->count;
        for (i = 0; i < count; i++)
        {
            struct value *one = v->type == V_HASH ? v->entries[i].key : item( v, i );
            if (i == 4) { text_add( &t, L"..." ); break; }
            if (i) text_add( &t, L", " );
            text_add( &t, one->type == V_ARRAY ? format_cell( one ) : one->type == V_DATE ? format_date( one, L"G" ) :
                      to_string( one ) );
        }
        text_char( &t, '}' );
        return t.s;
    default: return to_string( v );
    }
}

/* a cell's value; as in PowerShell's formatting, a property whose getter fails shows nothing */
static struct value *cell_value( struct value *property, struct value *v )
{
    return property->type == V_STRING ? member_quietly( v, property->s ) : calculated_value( property, v );
}

static WCHAR *column_text( struct column *c, struct value *v )
{
    struct value *one = v->type == V_STRING ? null : cell_value( c->property, v );
    if (c->format)
    {
        if (wcschr( c->format, '{' ))
        {
            struct value *list = new_array();
            array_add( list, one );
            return format_string( c->format, list );
        }
        return format_value( one, c->format );
    }
    return format_cell( one );
}

static void add_column( struct formatter *f, struct column *c )
{
    struct column *columns = xalloc( (f->column_count + 1) * sizeof(*columns) );
    if (f->column_count) memcpy( columns, f->columns, f->column_count * sizeof(*columns) );
    columns[f->column_count++] = *c;
    f->columns = columns;
}

/* a column for each property name, pattern or calculated property */
void add_columns( struct formatter *f, struct value *properties, struct value *first )
{
    unsigned int i, j;
    for (i = 0; i < list_count( properties ); i++)
    {
        struct value *p = list_item( properties, i ), *names = NULL;
        struct column c = { NULL };

        if (p->type == V_STRING && has_wildcards( p->s )) names = property_names( first );
        for (j = 0; j < (names ? names->count : 1); j++)
        {
            struct value *sample;
            memset( &c, 0, sizeof(c) );
            c.property = names ? item( names, j ) : p;
            if (names && !wildcard_match( p->s, item( names, j )->s, FALSE )) continue;
            c.label = calculated_name( c.property );
            if (c.property->type == V_STRING)  /* shown as the object spells it */
            {
                struct value *all = property_names( first );
                unsigned int k;
                for (k = 0; k < all->count; k++) if (same( item( all, k )->s, c.label )) c.label = item( all, k )->s;
            }
            if (c.property->type == V_HASH)
            {
                struct value *v;
                if ((v = hash_get( c.property, L"Width" ))) c.width = to_int( v );
                if ((v = hash_get( c.property, L"Alignment" )) || (v = hash_get( c.property, L"Align" )))
                {
                    if (same( to_string( v ), L"Right" )) c.right = TRUE;
                    else c.left = TRUE;
                }
                if ((v = hash_get( c.property, L"FormatString" )) || (v = hash_get( c.property, L"Format" )))
                    c.format = to_string( v );
            }
            sample = cell_value( c.property, first );
            if (!c.left && ((sample->type == V_INT && !sample->enumeration) || sample->type == V_DOUBLE)) c.right = TRUE;
            add_column( f, &c );
        }
    }
}

const struct view *find_view( const WCHAR *class_name )
{
    unsigned int i;
    if (starts_with( class_name, L"System.Management.Automation." ) && wcsstr( class_name, L"Info" ) &&
        one_of( short_type( class_name ), L"CmdletInfo|FunctionInfo|AliasInfo|ApplicationInfo|ExternalScriptInfo" ))
        class_name = L"System.Management.Automation.CommandInfo";
    for (i = 0; i < ARRAY_SIZE(views); i++)
        if (derives_from( class_name, views[i].class_name )) return &views[i];
    return NULL;
}

void view_columns( struct formatter *f, const struct view *view )
{
    const WCHAR *p = view->columns;
    while (*p)
    {
        struct column c = { NULL };
        const WCHAR *equals;
        if (*p == '>') { c.right = TRUE; p++; }
        equals = wcschr( p, '=' );
        c.label = xstrndup( p, equals - p );
        p = wcschr( equals, ':' );
        c.property = new_string_len( equals + 1, p - equals - 1 );
        c.width = wcstol( p + 1, (WCHAR **)&p, 10 );
        add_column( f, &c );
        if (*p == ',') p++;
    }
}

/* the columns' widths: as needed when the first one has none, otherwise what is left is shared; columns that do not
 * fit get -1 */
static void set_widths( struct formatter *f )
{
    unsigned int i, j, open = 0;
    int total, rest;

    if (f->columns[0].width <= 0)
        for (i = 0; i < f->column_count; i++)
        {
            if (f->columns[i].width > 0) continue;
            f->columns[i].width = wcslen( f->columns[i].label );
            for (j = 0; j < f->rows->count; j++)
                if (item( f->rows, j )->type != V_STRING)
                {
                    int len = wcscspn( item( item( f->rows, j ), i + 1 )->s, L"\r\n" );
                    f->columns[i].width = max( f->columns[i].width, len );
                }
            if (!f->columns[i].width) f->columns[i].width = 1;
        }
    for (i = 0, total = f->column_count - 1; i < f->column_count; i++)
    {
        if (f->columns[i].width <= 0) open++;
        else total += f->columns[i].width;
    }
    if (open)
    {
        rest = max( f->width - total, (int)open * 4 );
        for (i = 0; i < f->column_count; i++)
        {
            if (f->columns[i].width > 0) continue;
            f->columns[i].width = rest / open;
            rest -= f->columns[i].width;
            total += f->columns[i].width;
            open--;
        }
    }
    for (i = f->column_count; i-- && total > f->width; )
    {
        int width = f->columns[i].width - (total - f->width);
        if (width >= 4) { f->columns[i].width = width; break; }
        total -= f->columns[i].width + 1;
        f->columns[i].width = -1;
    }
}

/* one row; with wrap the parts that do not fit follow on more lines */
static void write_row( struct formatter *f, WCHAR **cells, BOOL wrap )
{
    BOOL more;
    do
    {
        struct text t = { NULL };
        unsigned int i;
        more = FALSE;
        for (i = 0; i < f->column_count; i++)
        {
            struct column *c = &f->columns[i];
            int len = wcscspn( cells[i], L"\r\n" ), width = c->width;
            WCHAR *s = cells[i];
            if (width <= 0) continue;
            if (i) text_char( &t, ' ' );
            if (wrap)
            {
                int part = min( len, width );
                if (c->right) text_pad( &t, width - part );
                text_add_len( &t, s, part );
                if (!c->right) text_pad( &t, width - part );
                s += part;
                if (part == len) { if (*s == '\r') s++; if (*s == '\n') s++; }
                cells[i] = s;
                if (*s) more = TRUE;
                continue;
            }
            if (len <= width)
            {
                if (c->right) text_pad( &t, width - len );
                text_add_len( &t, s, len );
                if (!c->right) text_pad( &t, width - len );
            }
            else if (width <= 3) text_add_len( &t, c->right ? s + len - width : s, width );
            else if (c->right) { text_add( &t, L"..." ); text_add_len( &t, s + len - width + 3, width - 3 ); }
            else { text_add_len( &t, s, width - 3 ); text_add( &t, L"..." ); }
        }
        f->line( f, text_get( &t ) );
    } while (more);
}

static void write_header( struct formatter *f )
{
    WCHAR **cells = xalloc( f->column_count * sizeof(*cells) );
    unsigned int i;

    if (f->hide_header) return;
    for (i = 0; i < f->column_count; i++) cells[i] = xstrdup( f->columns[i].label );
    write_row( f, cells, FALSE );
    for (i = 0; i < f->column_count; i++)
    {
        WCHAR *p;
        cells[i] = xstrdup( f->columns[i].label );
        for (p = cells[i]; *p; p++) *p = '-';
    }
    write_row( f, cells, FALSE );
}

/* adds a row to a table; its cells show the object as it is now */
void add_row( struct formatter *f, struct value *v )
{
    struct value *row = new_array();
    WCHAR *group = f->group_property ? to_string( member_of( v, f->group_property ) ) : xstrdup( L"" );
    unsigned int i;

    array_add( row, new_string( wcsstr( group, L"::" ) ? wcsstr( group, L"::" ) + 2 : group ) );
    for (i = 0; i < f->column_count; i++) array_add( row, new_string( column_text( &f->columns[i], v ) ) );
    array_add( f->rows, row );
}

/* writes the rows that wait */
static void flush_table( struct formatter *f )
{
    WCHAR **cells;
    unsigned int i, j;

    if (f->shape != SHAPE_TABLE || !f->rows->count) return;
    cells = xalloc( f->column_count * sizeof(*cells) );
    if (!f->header_done)
    {
        set_widths( f );
        f->line( f, L"" );
        if (!f->group_property) write_header( f );
        f->header_done = TRUE;
    }
    for (i = 0; i < f->rows->count; i++)
    {
        struct value *row = item( f->rows, i );
        if (row->type == V_STRING) { f->line( f, row->s ); continue; }
        if (f->group_property)
        {
            WCHAR *group = item( row, 0 )->s;
            if (!f->group || wcscmp( group, f->group ))
            {
                if (f->group) f->line( f, L"" );
                f->line( f, L"" );
                f->line( f, format( L"%s%s", f->group_label, group ) );
                f->line( f, L"" );
                if (starts_with( f->group_label, L"    " )) f->line( f, L"" );
                write_header( f );
                f->group = group;
            }
        }
        for (j = 0; j < f->column_count; j++) cells[j] = item( row, j + 1 )->s;
        write_row( f, cells, f->wrap );
    }
    f->rows = new_array();
}

void end_shape( struct formatter *f )
{
    if (f->shape == SHAPE_NONE) return;
    if (f->shape == SHAPE_TABLE) flush_table( f );
    f->line( f, L"" );
    f->line( f, L"" );
    f->shape = SHAPE_NONE;
    f->class_name = NULL;
    f->columns = NULL;
    f->column_count = 0;
    f->header_done = FALSE;
    f->group_property = NULL;
    f->group = NULL;
}

void start_shape( struct formatter *f, enum shape shape, const WCHAR *class_name )
{
    end_shape( f );
    f->shape = shape;
    f->class_name = class_name;
    f->rows = new_array();
    if (shape != SHAPE_TABLE) f->line( f, L"" );
    if (shape == SHAPE_LIST) f->line( f, L"" );
}

void write_list( struct formatter *f, struct value *v, struct value *properties )
{
    struct formatter columns = { NULL };
    unsigned int i, width = 0;

    add_columns( &columns, properties, v );
    for (i = 0; i < columns.column_count; i++) width = max( width, (int)wcslen( columns.columns[i].label ) );
    for (i = 0; i < columns.column_count; i++)
    {
        WCHAR *s = column_text( &columns.columns[i], v );
        unsigned int room = f->width > width + 8 ? f->width - width - 3 : 5;
        BOOL first = TRUE;
        do
        {
            unsigned int len = wcscspn( s, L"\r\n" ), part = min( len, room );
            f->line( f, format( first ? L"%-*s : %.*s" : L"%-*s   %.*s", width, first ? columns.columns[i].label : L"",
                                part, s ) );
            s += part;
            if (part == len) { if (*s == '\r') s++; if (*s == '\n') s++; }
            first = FALSE;
        } while (*s);
    }
    f->line( f, L"" );
}

static struct value *split_names( const WCHAR *names )
{
    struct value *list = new_array();
    while (*names)
    {
        const WCHAR *end = wcschr( names, '|' );
        size_t len = end ? end - names : wcslen( names );
        array_add( list, new_string_len( names, len ) );
        names += len + (end != NULL);
    }
    return list;
}

struct value *displayed_properties( struct value *v )
{
    unsigned int i;
    if (v->type == V_OBJECT)
        for (i = 0; i < ARRAY_SIZE(default_properties); i++)
            if (same( v->class_name, default_properties[i].class_name )) return split_names( default_properties[i].names );
    return property_names( v );
}

const WCHAR format_class[] = L"Microsoft.PowerShell.Commands.Internal.Format.FormatEntryData";

struct value *hash_entry( struct value *hash, unsigned int i )
{
    struct value *e = new_object( L"System.Collections.DictionaryEntry" );
    object_set( e, L"Name", hash->entries[i].key );
    object_set( e, L"Key", hash->entries[i].key );
    object_set( e, L"Value", hash->entries[i].value );
    return e;
}

static void format_text( struct formatter *f, const WCHAR *s )
{
    if (f->shape == SHAPE_TABLE && !f->header_done) array_add( f->rows, new_string( s ) );
    else f->line( f, s );
}

void format_object( struct formatter *f, struct value *v )
{
    const struct view *view;
    const WCHAR *class_name = type_name( v );
    unsigned int i;

    switch (v->type)
    {
    case V_NULL: return;
    case V_ARRAY:
        for (i = 0; i < v->count; i++) format_object( f, item( v, i ) );
        return;
    case V_DATE:
        if (f->shape != SHAPE_CUSTOM || !same( f->class_name, class_name )) start_shape( f, SHAPE_CUSTOM, class_name );
        f->line( f, format_date( v, L"F" ) );
        return;
    case V_HASH:
        for (i = 0; i < v->hash_count; i++) format_object( f, hash_entry( v, i ) );
        return;
    case V_OBJECT: case V_SPAN: case V_TYPE: break;
    default: format_text( f, to_string( v ) ); return;
    }
    if (v->type == V_OBJECT && same( class_name, format_class ))
    {
        struct value *lines = object_get( v, L"Lines" );
        end_shape( f );
        for (i = 0; i < lines->count; i++) f->line( f, item( lines, i )->s );
        return;
    }
    if (same( class_name, L"System.Management.Automation.ErrorRecord" ))
    {
        WCHAR *s = error_text( v ), *end;
        for (; *s; s = end + 2)
        {
            if (!(end = wcsstr( s, L"\r\n" ))) break;
            format_text( f, xstrndup( s, end - s ) );
        }
        return;
    }
    if (one_of( class_name, L"System.Management.Automation.WarningRecord|System.Uri|System.IntPtr|System.UIntPtr" ) ||
        derives_from( class_name, L"System.Exception" ))
    {
        format_text( f, derives_from( class_name, L"System.Exception" ) ? to_string( object_get( v, L"Message" ) ) :
                     to_string( v ) );
        return;
    }
    if (same( class_name, L"Microsoft.PowerShell.Commands.MatchInfo" ))
    {
        if (f->shape != SHAPE_CUSTOM || !same( f->class_name, class_name )) start_shape( f, SHAPE_CUSTOM, class_name );
        f->line( f, to_string( v ) );
        return;
    }
    if ((view = find_view( class_name )))
    {
        if (f->shape != SHAPE_TABLE || !same( f->class_name, view->class_name ))
        {
            start_shape( f, SHAPE_TABLE, view->class_name );
            view_columns( f, view );
            f->group_property = view->group_property;
            f->group_label = view->group_label;
        }
        add_row( f, v );
        return;
    }
    if (f->shape == SHAPE_NONE || !same( f->class_name, class_name ))
    {
        struct value *names = displayed_properties( v );
        if (!names->count)
        {
            if (v->type != V_OBJECT || !same( class_name, custom_object )) format_text( f, to_string( v ) );
            return;
        }
        if (names->count > 4 || f->shape != SHAPE_NONE) start_shape( f, SHAPE_LIST, class_name );
        else
        {
            start_shape( f, SHAPE_TABLE, class_name );
            add_columns( f, names, v );
        }
    }
    if (f->shape == SHAPE_TABLE) add_row( f, v );
    else write_list( f, v, displayed_properties( v ) );
}

void text_line( struct formatter *f, const WCHAR *s )
{
    text_add( &f->text, s );
    text_add( &f->text, L"\r\n" );
}

WCHAR *objects_to_text( struct value *objects, int width )
{
    struct formatter f = { text_line };
    unsigned int i;
    f.width = width;
    for (i = 0; i < objects->count; i++) format_object( &f, item( objects, i ) );
    end_shape( &f );
    return text_get( &f.text );
}

/* the console */

static void console_line( struct formatter *f, const WCHAR *s ) { host_line( s ); }

static struct formatter console = { console_line };

static void host_sink_write( struct sink *sink, struct value *v )
{
    console.width = output_width();
    format_object( &console, v );
}

struct sink host_sink = { host_sink_write };

void host_flush_tables(void) { flush_table( &console ); }
void host_end(void) { end_shape( &console ); }
