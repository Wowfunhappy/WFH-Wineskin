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

/* WINESKIN: a small interpreter for the part of the PowerShell language that installers and programs run
 * through powershell.exe (electron-builder's NSIS scripts, for one: "Get-CimInstance -ClassName Win32_Process |
 * ? {$_.Path -and $_.Path.StartsWith('<dir>', 'CurrentCultureIgnoreCase')} | % { Stop-Process -Id $_.ProcessId
 * -Force }").
 *
 * Language: statements separated by ';' or new lines; pipelines of commands joined by '|'; script blocks with $_;
 * variables ($x = ...), $true, $false, $null; single- and double-quoted strings (with $var expansion); numbers;
 * (...), $(...) and @(...); the operators -eq -ne -gt -ge -lt -le -like -notlike -match -notmatch -contains
 * -notcontains -in -notin (case-insensitive, and their -c... forms), -and -or -not ! + -; member access with
 * member enumeration on arrays, .Count and .Length, indexing, string methods (StartsWith, EndsWith, Contains,
 * IndexOf, ToLower, ToUpper, Trim, TrimStart, TrimEnd, Replace, Substring, Equals, Split); if/elseif/else, exit.
 *
 * Commands: Get-CimInstance and Get-WmiObject (Win32_Process, with a simple -Filter), Get-Process, Where-Object
 * (?, where), ForEach-Object (%, foreach), Stop-Process (kill), Select-Object (select) -First/-Last, Measure-Object,
 * Write-Output (echo, write), Write-Host, Out-Null, Start-Sleep (sleep).
 *
 * Command line: -Command (-c) <text...>, -Command - (the script from standard input), -File <path>,
 * -EncodedCommand <base64 UTF-16>; the other options (-NoProfile, -NonInteractive, -ExecutionPolicy ...) are
 * accepted and ignored. The exit code is the script's "exit n", 1 when its last statement failed, 0 otherwise. */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(powershell);

/* values */

enum value_type { V_NULL, V_BOOL, V_INT, V_STRING, V_ARRAY, V_OBJECT, V_BLOCK };

struct node;
struct value;

struct property
{
    const WCHAR *name;
    struct value *value;
};

struct value
{
    enum value_type type;
    LONGLONG i;                 /* V_BOOL, V_INT */
    WCHAR *s;                   /* V_STRING */
    struct value **items;       /* V_ARRAY */
    unsigned int count;         /* V_ARRAY; V_OBJECT: properties */
    struct property *props;     /* V_OBJECT */
    const WCHAR *class_name;    /* V_OBJECT */
    struct node *block;         /* V_BLOCK */
};

/* Values live until the process ends: a script runs once and is short. */
static void *xalloc( size_t size )
{
    void *ret = calloc( 1, size );
    if (!ret) { fputs( "powershell: out of memory\n", stderr ); exit( 1 ); }
    return ret;
}

static WCHAR *xstrdup( const WCHAR *s )
{
    WCHAR *ret = xalloc( (wcslen( s ) + 1) * sizeof(WCHAR) );
    wcscpy( ret, s );
    return ret;
}

static WCHAR *xstrndup( const WCHAR *s, size_t len )
{
    WCHAR *ret = xalloc( (len + 1) * sizeof(WCHAR) );
    memcpy( ret, s, len * sizeof(WCHAR) );
    return ret;
}

static struct value null_value = { V_NULL };

static struct value *new_value( enum value_type type )
{
    struct value *v = xalloc( sizeof(*v) );
    v->type = type;
    return v;
}

static struct value *new_bool( BOOL b ) { struct value *v = new_value( V_BOOL ); v->i = !!b; return v; }
static struct value *new_int( LONGLONG i ) { struct value *v = new_value( V_INT ); v->i = i; return v; }
static struct value *new_string( const WCHAR *s ) { struct value *v = new_value( V_STRING ); v->s = xstrdup( s ); return v; }

static struct value *new_array(void) { return new_value( V_ARRAY ); }

static void array_add( struct value *array, struct value *v )
{
    if (!(array->count & (array->count - 1)) || !array->count)
    {
        unsigned int size = array->count ? array->count * 2 : 4;
        struct value **items = xalloc( size * sizeof(*items) );
        if (array->count) memcpy( items, array->items, array->count * sizeof(*items) );
        array->items = items;
    }
    array->items[array->count++] = v;
}

/* adds a value to a pipeline's output, enumerating an array */
static void output_add( struct value *out, struct value *v )
{
    unsigned int i;

    if (v->type == V_ARRAY) for (i = 0; i < v->count; i++) array_add( out, v->items[i] );
    else array_add( out, v );
}

static void object_set( struct value *obj, const WCHAR *name, struct value *v )
{
    struct property *props = xalloc( (obj->count + 1) * sizeof(*props) );
    if (obj->count) memcpy( props, obj->props, obj->count * sizeof(*props) );
    props[obj->count].name = name;
    props[obj->count].value = v;
    obj->props = props;
    obj->count++;
}

static struct value *object_get( struct value *obj, const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < obj->count; i++)
        if (!wcsicmp( obj->props[i].name, name )) return obj->props[i].value;
    return NULL;
}

/* a pipeline's output as a single value: nothing is $null, one item is that item */
static struct value *unwrap( struct value *out )
{
    if (out->type != V_ARRAY) return out;
    if (!out->count) return &null_value;
    if (out->count == 1) return out->items[0];
    return out;
}

static WCHAR *to_string( struct value *v );

static BOOL to_bool( struct value *v )
{
    switch (v->type)
    {
    case V_NULL: return FALSE;
    case V_BOOL: case V_INT: return v->i != 0;
    case V_STRING: return v->s[0] != 0;
    case V_ARRAY: return v->count > 1 || (v->count == 1 && to_bool( v->items[0] ));
    default: return TRUE;
    }
}

static BOOL parse_number( const WCHAR *s, LONGLONG *ret )
{
    WCHAR *end;
    while (iswspace( *s )) s++;
    if (!*s) { *ret = 0; return TRUE; }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) *ret = wcstoll( s + 2, &end, 16 );
    else *ret = wcstoll( s, &end, 10 );
    while (iswspace( *end )) end++;
    return !*end;
}

static LONGLONG to_int( struct value *v )
{
    LONGLONG ret = 0;
    switch (v->type)
    {
    case V_BOOL: case V_INT: return v->i;
    case V_STRING: parse_number( v->s, &ret ); return ret;
    case V_ARRAY: return v->count == 1 ? to_int( v->items[0] ) : 0;
    default: return 0;
    }
}

static WCHAR *to_string( struct value *v )
{
    WCHAR buffer[32];
    unsigned int i;

    switch (v->type)
    {
    case V_NULL: return xstrdup( L"" );
    case V_BOOL: return xstrdup( v->i ? L"True" : L"False" );
    case V_INT: swprintf( buffer, ARRAY_SIZE(buffer), L"%I64d", v->i ); return xstrdup( buffer );
    case V_STRING: return v->s;
    case V_ARRAY:
    {
        size_t len = 1;
        WCHAR *ret, **parts = xalloc( (v->count + 1) * sizeof(*parts) );
        for (i = 0; i < v->count; i++) len += wcslen( parts[i] = to_string( v->items[i] ) ) + 1;
        ret = xalloc( len * sizeof(WCHAR) );
        for (i = 0; i < v->count; i++)
        {
            if (i) wcscat( ret, L" " );
            wcscat( ret, parts[i] );
        }
        return ret;
    }
    case V_OBJECT:
        if (v->class_name) return xstrdup( v->class_name );
        return xstrdup( L"System.Object" );
    case V_BLOCK: return xstrdup( L"{...}" );
    }
    return xstrdup( L"" );
}

/* errors */

static BOOL last_failed;
static BOOL quiet_errors;   /* -ErrorAction SilentlyContinue, 2>$null */

static void error( const WCHAR *fmt, ... )
{
    va_list args;
    if (!quiet_errors)
    {
        va_start( args, fmt );
        vfwprintf( stderr, fmt, args );
        fputwc( '\n', stderr );
        va_end( args );
    }
    last_failed = TRUE;
}

/* wildcards (-like): * ? [abc], case-insensitive unless case_sensitive */
static BOOL wildcard_match( const WCHAR *pat, const WCHAR *s, BOOL case_sensitive )
{
    for (;;)
    {
        WCHAR p = *pat, c = *s;
        if (!p) return !c;
        if (p == '*')
        {
            while (*pat == '*') pat++;
            if (!*pat) return TRUE;
            for (; *s; s++) if (wildcard_match( pat, s, case_sensitive )) return TRUE;
            return FALSE;
        }
        if (!c) return FALSE;
        if (!case_sensitive) { p = towlower( p ); c = towlower( c ); }
        if (p == '[')
        {
            const WCHAR *end = wcschr( pat + 1, ']' );
            BOOL found = FALSE;
            const WCHAR *q;
            if (!end) return FALSE;
            for (q = pat + 1; q < end; q++)
            {
                WCHAR lo = case_sensitive ? q[0] : towlower( q[0] ), hi = lo;
                if (q + 2 < end && q[1] == '-') { hi = case_sensitive ? q[2] : towlower( q[2] ); q += 2; }
                if (c >= lo && c <= hi) found = TRUE;
            }
            if (!found) return FALSE;
            pat = end + 1;
            s++;
            continue;
        }
        if (p != '?' && p != c) return FALSE;
        pat++;
        s++;
    }
}

/* regular expressions (-match): a backtracking matcher for . [..] [^..] \d \w \s \. * + ? {n,m} ^ $ ( | )
 * would be the full language; this handles atoms . [..] [^..] \d \D \w \W \s \S \<char>, the quantifiers * + ?,
 * the anchors ^ $, and alternation with | at the top level -- the forms installers' scripts use. */
struct re_atom { const WCHAR *start; int len; };

static int re_atom_len( const WCHAR *re )
{
    if (re[0] == '\\' && re[1]) return 2;
    if (re[0] == '[')
    {
        const WCHAR *p = re + 1;
        if (*p == '^') p++;
        if (*p == ']') p++;
        while (*p && *p != ']') { if (*p == '\\' && p[1]) p++; p++; }
        return *p ? p - re + 1 : 1;
    }
    return 1;
}

static BOOL re_class_char( WCHAR cls, WCHAR c )
{
    switch (cls)
    {
    case 'd': return iswdigit( c );
    case 'D': return !iswdigit( c );
    case 'w': return iswalnum( c ) || c == '_';
    case 'W': return !(iswalnum( c ) || c == '_');
    case 's': return iswspace( c );
    case 'S': return !iswspace( c );
    case 't': return c == '\t';
    case 'n': return c == '\n';
    case 'r': return c == '\r';
    default: return towlower( c ) == towlower( cls );
    }
}

static BOOL re_atom_match( const WCHAR *re, int len, WCHAR c, BOOL icase )
{
    if (!c) return FALSE;
    if (len == 1 && re[0] == '.') return c != '\n';
    if (re[0] == '\\') return re_class_char( re[1], c );
    if (re[0] == '[')
    {
        const WCHAR *p = re + 1, *end = re + len - 1;
        BOOL neg = FALSE, found = FALSE;
        if (*p == '^') { neg = TRUE; p++; }
        while (p < end)
        {
            WCHAR lo, hi;
            if (*p == '\\' && p + 1 < end)
            {
                if (re_class_char( p[1], c )) found = TRUE;
                p += 2;
                continue;
            }
            lo = hi = *p;
            if (p + 2 < end && p[1] == '-') { hi = p[2]; p += 2; }
            if (icase ? (towlower( c ) >= towlower( lo ) && towlower( c ) <= towlower( hi )) : (c >= lo && c <= hi))
                found = TRUE;
            p++;
        }
        return found != neg;
    }
    return icase ? towlower( re[0] ) == towlower( c ) : re[0] == c;
}

static BOOL re_match_here( const WCHAR *re, const WCHAR *re_end, const WCHAR *s, BOOL icase )
{
    int len;
    WCHAR q;

    if (re == re_end) return TRUE;
    if (*re == '$' && re + 1 == re_end) return !*s;
    len = re_atom_len( re );
    q = re + len < re_end ? re[len] : 0;
    if (q == '*' || q == '+' || q == '?')
    {
        const WCHAR *t = s;
        int min = q == '+' ? 1 : 0, max = q == '?' ? 1 : INT_MAX, n = 0;
        while (n < max && *t && re_atom_match( re, len, *t, icase )) { t++; n++; }
        for (; n >= min; n--, t--)
        {
            if (re_match_here( re + len + 1, re_end, s + n, icase )) return TRUE;
            if (!n) break;
        }
        return FALSE;
    }
    if (*s && re_atom_match( re, len, *s, icase )) return re_match_here( re + len, re_end, s + 1, icase );
    return FALSE;
}

static BOOL regex_match( const WCHAR *re, const WCHAR *s, BOOL icase )
{
    const WCHAR *alt;
    const WCHAR *end;

    /* top-level alternatives */
    for (;;)
    {
        for (alt = re; *alt && *alt != '|'; alt++) if (*alt == '\\' && alt[1]) alt++;
        end = alt;
        {
            const WCHAR *r = re, *t = s;
            if (r < end && *r == '^')
            {
                if (re_match_here( r + 1, end, t, icase )) return TRUE;
            }
            else
            {
                do { if (re_match_here( r, end, t, icase )) return TRUE; } while (*t++);
            }
        }
        if (!*alt) return FALSE;
        re = alt + 1;
    }
}

/* syntax tree */

enum node_type
{
    N_STATEMENTS,   /* kids: statements */
    N_PIPELINE,     /* kids: commands or one expression */
    N_COMMAND,      /* name; kids: arguments (N_PARAM or expressions) */
    N_PARAM,        /* name: "-Name"; kid 0: value or none */
    N_IF,           /* kids: cond, block, [cond, block]..., [else block] (odd count: else) */
    N_EXIT,         /* kid 0: optional expression */
    N_ASSIGN,       /* name: variable; kid 0: pipeline */
    N_BINARY,       /* name: operator; kids: left, right */
    N_NOT,          /* kid 0 */
    N_NEG,          /* kid 0 */
    N_LITERAL,      /* value */
    N_EXPANDABLE,   /* name: double-quoted text */
    N_VARIABLE,     /* name */
    N_MEMBER,       /* name; kid 0: object */
    N_CALL,         /* name: method; kid 0: object; kids 1...: arguments */
    N_INDEX,        /* kids: object, index */
    N_SUBEXPR,      /* kid 0: statements, result is their output ($(...), @(...), (...)) */
    N_BLOCK,        /* kid 0: statements */
    N_ARRAY,        /* kids: a, b, c (comma list) */
};

struct node
{
    enum node_type type;
    WCHAR *name;
    struct value *value;
    struct node **kids;
    unsigned int count;
    BOOL force_array;   /* N_SUBEXPR from @(...) */
    struct node *out_file;      /* N_COMMAND: "> file" target */
    BOOL append;                /* N_COMMAND: ">>" */
    BOOL discard_output;        /* N_COMMAND: "> $null" */
    BOOL discard_errors;        /* N_COMMAND: "2> $null" */
};

static struct node *new_node( enum node_type type )
{
    struct node *n = xalloc( sizeof(*n) );
    n->type = type;
    return n;
}

static void add_kid( struct node *n, struct node *kid )
{
    struct node **kids = xalloc( (n->count + 1) * sizeof(*kids) );
    if (n->count) memcpy( kids, n->kids, n->count * sizeof(*kids) );
    kids[n->count++] = kid;
    n->kids = kids;
}

/* parser */

struct parser
{
    const WCHAR *p;
    BOOL failed;
    BOOL no_comma;  /* in method arguments, where ',' separates arguments */
};

static void skip_space( struct parser *ps, BOOL newlines )
{
    for (;;)
    {
        while (*ps->p == ' ' || *ps->p == '\t' || (newlines && (*ps->p == '\r' || *ps->p == '\n'))) ps->p++;
        if (*ps->p == '`' && (ps->p[1] == '\n' || ps->p[1] == '\r'))  /* line continuation */
        {
            ps->p++;
            while (*ps->p == '\r' || *ps->p == '\n') ps->p++;
            continue;
        }
        if (*ps->p == '#')
        {
            while (*ps->p && *ps->p != '\n') ps->p++;
            continue;
        }
        if (ps->p[0] == '<' && ps->p[1] == '#')
        {
            const WCHAR *end = wcsstr( ps->p, L"#>" );
            ps->p = end ? end + 2 : ps->p + wcslen( ps->p );
            continue;
        }
        break;
    }
}

static void syntax_error( struct parser *ps, const WCHAR *what )
{
    if (!ps->failed) error( L"ParserError: %s near '%.20s'", what, ps->p );
    ps->failed = TRUE;
}

static BOOL is_word_char( WCHAR c )
{
    return iswalnum( c ) || c == '_' || c == '-' || c == '.' || c == '\\' || c == ':' || c == '/' || c == '*' ||
           c == '?' || c == '%';
}

static struct node *parse_statements( struct parser *ps, WCHAR end );
static struct node *parse_pipeline( struct parser *ps );
static struct node *parse_expression( struct parser *ps );

/* a string in quotes; returns its node */
static struct node *parse_string( struct parser *ps )
{
    WCHAR quote = *ps->p++, *buf = xalloc( (wcslen( ps->p ) + 1) * sizeof(WCHAR) );
    unsigned int len = 0;
    struct node *n;

    while (*ps->p)
    {
        if (*ps->p == quote)
        {
            if (ps->p[1] == quote) { buf[len++] = quote; ps->p += 2; continue; }
            break;
        }
        if (quote == '"' && *ps->p == '`' && ps->p[1])
        {
            WCHAR c = ps->p[1];
            ps->p += 2;
            switch (c)
            {
            case 'n': buf[len++] = '\n'; break;
            case 'r': buf[len++] = '\r'; break;
            case 't': buf[len++] = '\t'; break;
            case '0': buf[len++] = 0; break;
            case '$': buf[len++] = '`'; buf[len++] = '$'; break;  /* kept escaped for expansion */
            default: buf[len++] = c; break;
            }
            continue;
        }
        buf[len++] = *ps->p++;
    }
    if (*ps->p != quote) syntax_error( ps, L"The string is missing the terminator" );
    else ps->p++;
    buf[len] = 0;
    if (quote == '"' && wcschr( buf, '$' ))
    {
        n = new_node( N_EXPANDABLE );
        n->name = buf;
        return n;
    }
    if (quote == '"')
    {
        WCHAR *q;
        for (q = buf; (q = wcsstr( q, L"`$" )); ) memmove( q, q + 1, (wcslen( q + 1 ) + 1) * sizeof(WCHAR) );
    }
    n = new_node( N_LITERAL );
    n->value = new_string( buf );
    return n;
}

static WCHAR *parse_variable_name( struct parser *ps )
{
    const WCHAR *start;
    if (*ps->p == '{')
    {
        const WCHAR *end = wcschr( ps->p, '}' );
        WCHAR *ret;
        if (!end) { syntax_error( ps, L"Missing '}'" ); return xstrdup( L"" ); }
        ret = xstrndup( ps->p + 1, end - ps->p - 1 );
        ps->p = end + 1;
        return ret;
    }
    start = ps->p;
    if (*ps->p == '_' || *ps->p == '?' || *ps->p == '^' || *ps->p == '$') { ps->p++; if (*start != '_' || !(iswalnum( *ps->p ) || *ps->p == '_')) return xstrndup( start, 1 ); }
    while (iswalnum( *ps->p ) || *ps->p == '_' || (*ps->p == ':' && iswalpha( ps->p[1] ))) ps->p++;
    return xstrndup( start, ps->p - start );
}

static struct node *parse_postfix( struct parser *ps, struct node *n )
{
    for (;;)
    {
        if (*ps->p == '.' && (iswalpha( ps->p[1] ) || ps->p[1] == '_'))
        {
            const WCHAR *start = ++ps->p;
            WCHAR *name;
            while (iswalnum( *ps->p ) || *ps->p == '_') ps->p++;
            name = xstrndup( start, ps->p - start );
            if (*ps->p == '(')
            {
                struct node *call = new_node( N_CALL );
                call->name = name;
                add_kid( call, n );
                ps->p++;
                skip_space( ps, TRUE );
                while (*ps->p && *ps->p != ')' && !ps->failed)
                {
                    BOOL no_comma = ps->no_comma;
                    ps->no_comma = TRUE;
                    add_kid( call, parse_expression( ps ) );
                    ps->no_comma = no_comma;
                    skip_space( ps, TRUE );
                    if (*ps->p == ',') { ps->p++; skip_space( ps, TRUE ); }
                    else if (*ps->p != ')') syntax_error( ps, L"Missing ')' in method call" );
                }
                if (*ps->p == ')') ps->p++;
                n = call;
            }
            else
            {
                struct node *member = new_node( N_MEMBER );
                member->name = name;
                add_kid( member, n );
                n = member;
            }
            continue;
        }
        if (*ps->p == '[')
        {
            struct node *index = new_node( N_INDEX );
            ps->p++;
            add_kid( index, n );
            skip_space( ps, TRUE );
            add_kid( index, parse_expression( ps ) );
            skip_space( ps, TRUE );
            if (*ps->p == ']') ps->p++;
            else syntax_error( ps, L"Missing ']'" );
            n = index;
            continue;
        }
        return n;
    }
}

static struct node *parse_primary( struct parser *ps )
{
    struct node *n;
    WCHAR c = *ps->p;

    if (c == '\'' || c == '"') return parse_postfix( ps, parse_string( ps ) );
    if (c == '$' && ps->p[1] == '(')
    {
        ps->p += 2;
        n = new_node( N_SUBEXPR );
        add_kid( n, parse_statements( ps, ')' ) );
        if (*ps->p == ')') ps->p++; else syntax_error( ps, L"Missing ')'" );
        return parse_postfix( ps, n );
    }
    if (c == '@' && ps->p[1] == '(')
    {
        ps->p += 2;
        n = new_node( N_SUBEXPR );
        n->force_array = TRUE;
        add_kid( n, parse_statements( ps, ')' ) );
        if (*ps->p == ')') ps->p++; else syntax_error( ps, L"Missing ')'" );
        return parse_postfix( ps, n );
    }
    if (c == '$')
    {
        ps->p++;
        n = new_node( N_VARIABLE );
        n->name = parse_variable_name( ps );
        return parse_postfix( ps, n );
    }
    if (c == '(')
    {
        ps->p++;
        n = new_node( N_SUBEXPR );
        add_kid( n, parse_statements( ps, ')' ) );
        if (*ps->p == ')') ps->p++; else syntax_error( ps, L"Missing ')'" );
        return parse_postfix( ps, n );
    }
    if (c == '{')
    {
        ps->p++;
        n = new_node( N_BLOCK );
        add_kid( n, parse_statements( ps, '}' ) );
        if (*ps->p == '}') ps->p++; else syntax_error( ps, L"Missing '}'" );
        return n;
    }
    if (iswdigit( c ) || (c == '.' && iswdigit( ps->p[1] )))
    {
        WCHAR *end;
        LONGLONG v;
        if (c == '0' && (ps->p[1] == 'x' || ps->p[1] == 'X')) v = wcstoll( ps->p + 2, &end, 16 );
        else v = wcstoll( ps->p, &end, 10 );
        /* size suffixes */
        if (!wcsnicmp( end, L"kb", 2 )) { v <<= 10; end += 2; }
        else if (!wcsnicmp( end, L"mb", 2 )) { v <<= 20; end += 2; }
        else if (!wcsnicmp( end, L"gb", 2 )) { v <<= 30; end += 2; }
        ps->p = end;
        n = new_node( N_LITERAL );
        n->value = new_int( v );
        return parse_postfix( ps, n );
    }
    if (c == '[')  /* a type literal such as [int] or [string]: a cast, applied to what follows */
    {
        const WCHAR *end = wcschr( ps->p, ']' );
        if (end)
        {
            WCHAR *type = xstrndup( ps->p + 1, end - ps->p - 1 );
            struct node *operand;
            ps->p = end + 1;
            if (*ps->p == ':' && ps->p[1] == ':') { syntax_error( ps, L"Static members are not supported" ); return new_node( N_LITERAL ); }
            operand = parse_primary( ps );
            n = new_node( N_CALL );
            n->name = xstrdup( L"__cast" );
            add_kid( n, operand );
            {
                struct node *t = new_node( N_LITERAL );
                t->value = new_string( type );
                add_kid( n, t );
            }
            return n;
        }
    }
    /* a bare word in an expression is a string (as a command argument would be) */
    {
        const WCHAR *start = ps->p;
        while (*ps->p && is_word_char( *ps->p )) ps->p++;
        if (ps->p == start) { syntax_error( ps, L"Unexpected token" ); ps->p++; n = new_node( N_LITERAL ); n->value = &null_value; return n; }
        n = new_node( N_LITERAL );
        n->value = new_string( xstrndup( start, ps->p - start ) );
        return n;
    }
}

static struct node *parse_unary( struct parser *ps )
{
    struct node *n;
    if (*ps->p == '!' || (!wcsnicmp( ps->p, L"-not", 4 ) && !iswalnum( ps->p[4] )))
    {
        ps->p += *ps->p == '!' ? 1 : 4;
        skip_space( ps, FALSE );
        n = new_node( N_NOT );
        add_kid( n, parse_unary( ps ) );
        return n;
    }
    if (*ps->p == '-' && (iswdigit( ps->p[1] ) || ps->p[1] == '$' || ps->p[1] == '('))
    {
        ps->p++;
        n = new_node( N_NEG );
        add_kid( n, parse_unary( ps ) );
        return n;
    }
    return parse_primary( ps );
}

/* a range a..b */
static struct node *parse_range( struct parser *ps )
{
    struct node *n = parse_unary( ps ), *b;
    if (ps->p[0] != '.' || ps->p[1] != '.') return n;
    ps->p += 2;
    b = new_node( N_BINARY );
    b->name = xstrdup( L".." );
    add_kid( b, n );
    add_kid( b, parse_unary( ps ) );
    return b;
}

/* a comma list of ranges */
static struct node *parse_array( struct parser *ps )
{
    struct node *first = parse_range( ps ), *array;
    skip_space( ps, FALSE );
    if (*ps->p != ',' || ps->no_comma) return first;
    array = new_node( N_ARRAY );
    add_kid( array, first );
    while (*ps->p == ',' && !ps->failed)
    {
        ps->p++;
        skip_space( ps, TRUE );
        add_kid( array, parse_range( ps ) );
        skip_space( ps, FALSE );
    }
    return array;
}

static const WCHAR *comparison_ops[] =
{
    L"eq", L"ne", L"gt", L"ge", L"lt", L"le", L"like", L"notlike", L"match", L"notmatch", L"contains",
    L"notcontains", L"in", L"notin",
};

static BOOL is_comparison_op( const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(comparison_ops); i++) if (!wcsicmp( name, comparison_ops[i] )) return TRUE;
    return FALSE;
}

/* the operator at the parser's position (without its "-"), or NULL */
static WCHAR *peek_operator( struct parser *ps, const WCHAR *const *ops, unsigned int count, BOOL allow_case )
{
    unsigned int i, skip;
    const WCHAR *q;

    if (*ps->p != '-') return NULL;
    q = ps->p + 1;
    skip = 0;
    if (allow_case && (q[0] == 'i' || q[0] == 'c' || q[0] == 'I' || q[0] == 'C')) skip = 1;
    for (i = 0; i < count; i++)
    {
        size_t len = wcslen( ops[i] );
        if (!wcsnicmp( q + skip, ops[i], len ) && !iswalnum( q[skip + len] ))
            return xstrndup( q, skip + len );
        if (skip && !wcsnicmp( q, ops[i], len ) && !iswalnum( q[len] ))
            return xstrndup( q, len );
    }
    return NULL;
}

static struct node *parse_multiplicative( struct parser *ps )
{
    struct node *n = parse_array( ps );
    for (;;)
    {
        skip_space( ps, FALSE );
        if ((*ps->p == '*' || *ps->p == '/' || *ps->p == '%') && !ps->failed)
        {
            struct node *b = new_node( N_BINARY );
            b->name = xstrndup( ps->p, 1 );
            ps->p++;
            skip_space( ps, TRUE );
            add_kid( b, n );
            add_kid( b, parse_array( ps ) );
            n = b;
            continue;
        }
        return n;
    }
}

static struct node *parse_additive( struct parser *ps )
{
    struct node *n = parse_multiplicative( ps );
    for (;;)
    {
        skip_space( ps, FALSE );
        if ((*ps->p == '+' || (*ps->p == '-' && (ps->p[1] == ' ' || ps->p[1] == '\t'))) && !ps->failed)
        {
            struct node *b = new_node( N_BINARY );
            b->name = xstrndup( ps->p, 1 );
            ps->p++;
            skip_space( ps, TRUE );
            add_kid( b, n );
            add_kid( b, parse_multiplicative( ps ) );
            n = b;
            continue;
        }
        return n;
    }
}

static struct node *parse_comparison( struct parser *ps )
{
    struct node *n = parse_additive( ps );
    WCHAR *op;
    for (;;)
    {
        skip_space( ps, FALSE );
        if (!(op = peek_operator( ps, comparison_ops, ARRAY_SIZE(comparison_ops), TRUE ))) return n;
        {
            struct node *b = new_node( N_BINARY );
            b->name = op;
            ps->p += 1 + wcslen( op );
            skip_space( ps, TRUE );
            add_kid( b, n );
            add_kid( b, parse_additive( ps ) );
            n = b;
        }
    }
}

static struct node *parse_expression( struct parser *ps )
{
    static const WCHAR *logic_ops[] = { L"and", L"or", L"xor" };
    struct node *n = parse_comparison( ps );
    WCHAR *op;
    for (;;)
    {
        skip_space( ps, FALSE );
        if (!(op = peek_operator( ps, logic_ops, ARRAY_SIZE(logic_ops), FALSE ))) return n;
        {
            struct node *b = new_node( N_BINARY );
            b->name = op;
            ps->p += 1 + wcslen( op );
            skip_space( ps, TRUE );
            add_kid( b, n );
            add_kid( b, parse_comparison( ps ) );
            n = b;
        }
    }
}

static BOOL at_command_end( struct parser *ps )
{
    WCHAR c = *ps->p;
    return !c || c == '|' || c == ';' || c == '\n' || c == '\r' || c == ')' || c == '}';
}

/* whether the pipeline element at the parser's position is a command (a name) rather than an expression */
static BOOL starts_command( struct parser *ps )
{
    WCHAR c = *ps->p;
    if (c == '&' || c == '.') return c == '&' || (c == '.' && (ps->p[1] == ' ' || ps->p[1] == '\t'));
    if (c == '?' || c == '%') return ps->p[1] == ' ' || ps->p[1] == '\t' || ps->p[1] == '{';
    return iswalpha( c ) || c == '_';
}

static struct node *parse_command( struct parser *ps )
{
    struct node *cmd = new_node( N_COMMAND );
    const WCHAR *start;

    if (*ps->p == '&' || *ps->p == '.') { ps->p++; skip_space( ps, FALSE ); }
    if (*ps->p == '\'' || *ps->p == '"')
    {
        struct node *s = parse_string( ps );
        cmd->name = s->value ? s->value->s : s->name;
    }
    else
    {
        start = ps->p;
        while (*ps->p && is_word_char( *ps->p )) ps->p++;
        cmd->name = xstrndup( start, ps->p - start );
    }
    for (;;)
    {
        WCHAR stream = '1';

        skip_space( ps, FALSE );
        if (at_command_end( ps ) || ps->failed) break;
        if ((iswdigit( ps->p[0] ) || ps->p[0] == '*') && ps->p[1] == '>') stream = *ps->p++;
        if (*ps->p == '>')
        {
            BOOL append = ps->p[1] == '>';
            struct node *target;

            ps->p += append ? 2 : 1;
            if (*ps->p == '&' && iswdigit( ps->p[1] ))  /* 2>&1: errors stay on the error stream */
            {
                ps->p += 2;
                continue;
            }
            skip_space( ps, FALSE );
            target = parse_unary( ps );
            if (target->type == N_VARIABLE && !wcsicmp( target->name, L"null" ))
            {
                if (stream == '1' || stream == '*') cmd->discard_output = TRUE;
                if (stream == '2' || stream == '*') cmd->discard_errors = TRUE;
            }
            else if (stream == '1' || stream == '*')
            {
                cmd->out_file = target;
                cmd->append = append;
            }
            else FIXME( "redirection of stream %c to a file\n", stream );
            continue;
        }
        if (*ps->p == '-' && (iswalpha( ps->p[1] ) || ps->p[1] == '-'))
        {
            struct node *param = new_node( N_PARAM );
            start = ps->p;
            ps->p++;
            while (iswalnum( *ps->p ) || *ps->p == '_' || *ps->p == '-') ps->p++;
            param->name = xstrndup( start + 1, ps->p - start - 1 );
            if (*ps->p == ':')  /* -Force:$false */
            {
                ps->p++;
                add_kid( param, parse_array( ps ) );
            }
            add_kid( cmd, param );
            continue;
        }
        add_kid( cmd, parse_array( ps ) );
    }
    return cmd;
}

static struct node *parse_pipeline( struct parser *ps )
{
    struct node *pipe = new_node( N_PIPELINE );
    for (;;)
    {
        skip_space( ps, FALSE );
        if (starts_command( ps )) add_kid( pipe, parse_command( ps ) );
        else add_kid( pipe, parse_expression( ps ) );
        skip_space( ps, FALSE );
        if (*ps->p == '|' && ps->p[1] != '|' && !ps->failed)
        {
            ps->p++;
            skip_space( ps, TRUE );
            continue;
        }
        return pipe;
    }
}

static BOOL take_keyword( struct parser *ps, const WCHAR *word )
{
    size_t len = wcslen( word );
    if (wcsnicmp( ps->p, word, len ) || iswalnum( ps->p[len] ) || ps->p[len] == '-' || ps->p[len] == '_') return FALSE;
    ps->p += len;
    skip_space( ps, FALSE );
    return TRUE;
}

static struct node *parse_block( struct parser *ps )
{
    struct node *n;
    skip_space( ps, TRUE );
    if (*ps->p != '{') { syntax_error( ps, L"Missing '{'" ); return new_node( N_STATEMENTS ); }
    ps->p++;
    n = parse_statements( ps, '}' );
    if (*ps->p == '}') ps->p++; else syntax_error( ps, L"Missing '}'" );
    return n;
}

static struct node *parse_condition( struct parser *ps )
{
    struct node *n;
    skip_space( ps, FALSE );
    if (*ps->p != '(') { syntax_error( ps, L"Missing '(' after if" ); return new_node( N_PIPELINE ); }
    ps->p++;
    skip_space( ps, TRUE );
    n = parse_pipeline( ps );
    skip_space( ps, TRUE );
    if (*ps->p == ')') ps->p++; else syntax_error( ps, L"Missing ')' after if condition" );
    return n;
}

static struct node *parse_statement( struct parser *ps )
{
    struct node *n;

    if (take_keyword( ps, L"if" ))
    {
        n = new_node( N_IF );
        add_kid( n, parse_condition( ps ) );
        add_kid( n, parse_block( ps ) );
        for (;;)
        {
            const WCHAR *save = ps->p;
            skip_space( ps, TRUE );
            if (take_keyword( ps, L"elseif" ))
            {
                add_kid( n, parse_condition( ps ) );
                add_kid( n, parse_block( ps ) );
                continue;
            }
            if (take_keyword( ps, L"else" ))
            {
                add_kid( n, parse_block( ps ) );
                break;
            }
            ps->p = save;
            break;
        }
        return n;
    }
    if (take_keyword( ps, L"exit" ) || take_keyword( ps, L"return" ))
    {
        n = new_node( N_EXIT );
        if (!at_command_end( ps )) add_kid( n, parse_expression( ps ) );
        return n;
    }
    if (*ps->p == '$')
    {
        /* an assignment? */
        const WCHAR *save = ps->p;
        WCHAR *name;
        ps->p++;
        name = parse_variable_name( ps );
        skip_space( ps, FALSE );
        if (*ps->p == '=' && ps->p[1] != '=')
        {
            ps->p++;
            skip_space( ps, TRUE );
            n = new_node( N_ASSIGN );
            n->name = name;
            add_kid( n, parse_pipeline( ps ) );
            return n;
        }
        ps->p = save;
    }
    return parse_pipeline( ps );
}

static struct node *parse_statements( struct parser *ps, WCHAR end )
{
    struct node *list = new_node( N_STATEMENTS );
    BOOL no_comma = ps->no_comma;

    ps->no_comma = FALSE;
    for (;;)
    {
        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
        if (!*ps->p || *ps->p == end || ps->failed) break;
        if ((*ps->p == ')' || *ps->p == '}') && *ps->p != end) { syntax_error( ps, L"Unexpected token" ); break; }
        add_kid( list, parse_statement( ps ) );
    }
    ps->no_comma = no_comma;
    return list;
}

/* evaluation */

struct variable
{
    WCHAR *name;
    struct value *value;
    struct variable *next;
};

static struct variable *variables;
static BOOL exiting;
static int exit_code;

static struct value *get_variable( const WCHAR *name )
{
    struct variable *v;
    if (!wcsicmp( name, L"true" )) return new_bool( TRUE );
    if (!wcsicmp( name, L"false" )) return new_bool( FALSE );
    if (!wcsicmp( name, L"null" )) return &null_value;
    if (!wcsicmp( name, L"?" )) return new_bool( !last_failed );
    if (!wcsicmp( name, L"PID" )) return new_int( GetCurrentProcessId() );
    if (!wcsnicmp( name, L"env:", 4 ))
    {
        WCHAR buffer[4096];
        DWORD len = GetEnvironmentVariableW( name + 4, buffer, ARRAY_SIZE(buffer) );
        if (!len || len >= ARRAY_SIZE(buffer)) return &null_value;
        return new_string( buffer );
    }
    for (v = variables; v; v = v->next) if (!wcsicmp( v->name, name )) return v->value;
    return &null_value;
}

static void set_variable( const WCHAR *name, struct value *value )
{
    struct variable *v;
    if (!wcsnicmp( name, L"env:", 4 ))
    {
        SetEnvironmentVariableW( name + 4, value->type == V_NULL ? NULL : to_string( value ) );
        return;
    }
    for (v = variables; v; v = v->next)
        if (!wcsicmp( v->name, name )) { v->value = value; return; }
    v = xalloc( sizeof(*v) );
    v->name = xstrdup( name );
    v->value = value;
    v->next = variables;
    variables = v;
}

static struct value *eval( struct node *n );
static struct value *run_statements( struct node *list );
static struct value *run_pipeline( struct node *pipe, struct value *input );

/* runs a script block with $_ set to item; returns its output */
static struct value *run_block( struct value *block, struct value *item )
{
    struct value *saved = get_variable( L"_" ), *ret;
    set_variable( L"_", item );
    set_variable( L"PSItem", item );
    ret = run_statements( block->block->kids[0] );
    set_variable( L"_", saved );
    set_variable( L"PSItem", saved );
    return ret;
}

static WCHAR *expand_string( const WCHAR *s )
{
    size_t size = wcslen( s ) + 64, len = 0;
    WCHAR *ret = xalloc( size * sizeof(WCHAR) );
    struct parser ps;

    while (*s)
    {
        const WCHAR *piece = NULL;
        WCHAR *part = NULL;
        size_t piece_len;

        if (s[0] == '`' && s[1] == '$') { piece = L"$"; piece_len = 1; s += 2; }
        else if (s[0] == '$' && (iswalpha( s[1] ) || s[1] == '_' || s[1] == '{' || s[1] == '('))
        {
            ps.p = s + 1;
            ps.failed = FALSE;
            ps.no_comma = FALSE;
            if (s[1] == '(')
            {
                struct node *n;
                ps.p = s;
                n = parse_primary( &ps );
                part = to_string( unwrap( eval( n ) ) );
            }
            else part = to_string( get_variable( parse_variable_name( &ps ) ) );
            s = ps.p;
            piece = part;
            piece_len = wcslen( part );
        }
        else { piece = s; piece_len = 1; s++; }
        if (len + piece_len + 1 > size)
        {
            WCHAR *bigger;
            size = (len + piece_len + 1) * 2;
            bigger = xalloc( size * sizeof(WCHAR) );
            memcpy( bigger, ret, len * sizeof(WCHAR) );
            ret = bigger;
        }
        memcpy( ret + len, piece, piece_len * sizeof(WCHAR) );
        len += piece_len;
    }
    ret[len] = 0;
    return ret;
}

/* comparison of two scalars; the left operand's type decides */
static int compare_values( struct value *a, struct value *b, BOOL case_sensitive )
{
    if (a->type == V_INT || a->type == V_BOOL)
    {
        LONGLONG x = a->i, y = to_int( b );
        if (a->type == V_BOOL) y = to_bool( b );
        return x < y ? -1 : x > y;
    }
    if (a->type == V_NULL) return b->type == V_NULL ? 0 : -1;
    {
        WCHAR *x = to_string( a ), *y = to_string( b );
        return case_sensitive ? wcscmp( x, y ) : wcsicmp( x, y );
    }
}

static BOOL scalar_compare( const WCHAR *op, struct value *a, struct value *b, BOOL cs )
{
    if (!wcsicmp( op, L"eq" )) return a->type == V_NULL || b->type == V_NULL ? a->type == b->type : !compare_values( a, b, cs );
    if (!wcsicmp( op, L"ne" )) return a->type == V_NULL || b->type == V_NULL ? a->type != b->type : !!compare_values( a, b, cs );
    if (!wcsicmp( op, L"gt" )) return compare_values( a, b, cs ) > 0;
    if (!wcsicmp( op, L"ge" )) return compare_values( a, b, cs ) >= 0;
    if (!wcsicmp( op, L"lt" )) return compare_values( a, b, cs ) < 0;
    if (!wcsicmp( op, L"le" )) return compare_values( a, b, cs ) <= 0;
    if (!wcsicmp( op, L"like" )) return wildcard_match( to_string( b ), to_string( a ), cs );
    if (!wcsicmp( op, L"notlike" )) return !wildcard_match( to_string( b ), to_string( a ), cs );
    if (!wcsicmp( op, L"match" )) return regex_match( to_string( b ), to_string( a ), !cs );
    if (!wcsicmp( op, L"notmatch" )) return !regex_match( to_string( b ), to_string( a ), !cs );
    return FALSE;
}

static struct value *eval_binary( struct node *n )
{
    const WCHAR *op = n->name;
    BOOL cs = FALSE;
    struct value *a, *b;
    unsigned int i;

    if (!wcsicmp( op, L"and" ))
    {
        if (!to_bool( eval( n->kids[0] ) )) return new_bool( FALSE );
        return new_bool( to_bool( eval( n->kids[1] ) ) );
    }
    if (!wcsicmp( op, L"or" ))
    {
        if (to_bool( eval( n->kids[0] ) )) return new_bool( TRUE );
        return new_bool( to_bool( eval( n->kids[1] ) ) );
    }
    a = eval( n->kids[0] );
    b = eval( n->kids[1] );
    if (!wcsicmp( op, L"xor" )) return new_bool( to_bool( a ) != to_bool( b ) );
    if (!wcscmp( op, L"+" ))
    {
        if (a->type == V_ARRAY)
        {
            struct value *r = new_array();
            output_add( r, a );
            output_add( r, b );
            return r;
        }
        if (a->type == V_INT || a->type == V_BOOL) return new_int( a->i + to_int( b ) );
        {
            WCHAR *x = to_string( a ), *y = to_string( b ), *r = xalloc( (wcslen( x ) + wcslen( y ) + 1) * sizeof(WCHAR) );
            wcscpy( r, x );
            wcscat( r, y );
            return new_string( r );
        }
    }
    if (!wcscmp( op, L"-" )) return new_int( to_int( a ) - to_int( b ) );
    if (!wcscmp( op, L".." ))
    {
        LONGLONG from = to_int( a ), to = to_int( b ), step = from <= to ? 1 : -1;
        struct value *r = new_array();
        for (;; from += step)
        {
            array_add( r, new_int( from ) );
            if (from == to) break;
        }
        return r;
    }
    if (!wcscmp( op, L"*" )) return new_int( to_int( a ) * to_int( b ) );
    if (!wcscmp( op, L"/" ) || !wcscmp( op, L"%" ))
    {
        LONGLONG y = to_int( b );
        if (!y) { error( L"Attempted to divide by zero." ); return &null_value; }
        return new_int( op[0] == '/' ? to_int( a ) / y : to_int( a ) % y );
    }

    if ((op[0] == 'c' || op[0] == 'C') && is_comparison_op( op + 1 )) { cs = TRUE; op++; }
    else if ((op[0] == 'i' || op[0] == 'I') && is_comparison_op( op + 1 )) op++;

    if (!wcsicmp( op, L"contains" ) || !wcsicmp( op, L"notcontains" ))
    {
        BOOL found = FALSE;
        if (a->type == V_ARRAY) { for (i = 0; i < a->count && !found; i++) found = scalar_compare( L"eq", a->items[i], b, cs ); }
        else found = scalar_compare( L"eq", a, b, cs );
        return new_bool( !wcsicmp( op, L"contains" ) ? found : !found );
    }
    if (!wcsicmp( op, L"in" ) || !wcsicmp( op, L"notin" ))
    {
        BOOL found = FALSE;
        if (b->type == V_ARRAY) { for (i = 0; i < b->count && !found; i++) found = scalar_compare( L"eq", b->items[i], a, cs ); }
        else found = scalar_compare( L"eq", b, a, cs );
        return new_bool( !wcsicmp( op, L"in" ) ? found : !found );
    }
    if (a->type == V_ARRAY)  /* a comparison with a collection filters it */
    {
        struct value *r = new_array();
        for (i = 0; i < a->count; i++)
            if (scalar_compare( op, a->items[i], b, cs )) array_add( r, a->items[i] );
        return r;
    }
    return new_bool( scalar_compare( op, a, b, cs ) );
}

static struct value *member_of( struct value *obj, const WCHAR *name )
{
    struct value *v;
    unsigned int i;

    if (obj->type == V_ARRAY)
    {
        struct value *r;
        if (!wcsicmp( name, L"Count" ) || !wcsicmp( name, L"Length" )) return new_int( obj->count );
        r = new_array();  /* member enumeration */
        for (i = 0; i < obj->count; i++)
        {
            v = member_of( obj->items[i], name );
            if (v->type != V_NULL) output_add( r, v );
        }
        return r;
    }
    if (obj->type == V_STRING && !wcsicmp( name, L"Length" )) return new_int( wcslen( obj->s ) );
    if (obj->type == V_OBJECT && (v = object_get( obj, name ))) return v;
    if (!wcsicmp( name, L"Count" )) return new_int( obj->type == V_NULL ? 0 : 1 );
    return &null_value;
}

static int string_comparison_icase( struct node *n, unsigned int arg )
{
    WCHAR *mode;
    if (n->count <= arg) return FALSE;
    mode = to_string( eval( n->kids[arg] ) );
    return wcsstr( mode, L"IgnoreCase" ) || !wcsicmp( mode, L"1" ) || !wcsicmp( mode, L"3" ) || !wcsicmp( mode, L"5" );
}

static struct value *call_method( struct node *n )
{
    struct value *obj = eval( n->kids[0] );
    const WCHAR *name = n->name;
    WCHAR *s, *a;
    unsigned int i;

    if (!wcsicmp( name, L"__cast" ))
    {
        WCHAR *type = n->kids[1]->value->s;
        if (!wcsicmp( type, L"int" ) || !wcsicmp( type, L"long" ) || !wcsicmp( type, L"int32" ) || !wcsicmp( type, L"int64" ))
            return new_int( to_int( unwrap( obj ) ) );
        if (!wcsicmp( type, L"string" )) return new_string( to_string( unwrap( obj ) ) );
        if (!wcsicmp( type, L"bool" )) return new_bool( to_bool( obj ) );
        if (!wcsicmp( type, L"array" ) || !wcsicmp( type, L"object[]" ))
        {
            struct value *r = new_array();
            if (obj->type != V_NULL) output_add( r, obj );
            return r;
        }
        return obj;
    }
    if (obj->type == V_ARRAY && n->count == 1 && wcsicmp( name, L"ToString" ))
    {
        struct value *r = new_array();  /* method enumeration */
        for (i = 0; i < obj->count; i++)
        {
            struct node fake = *n;
            struct node lit = { N_LITERAL };
            struct node *kids[1];
            lit.value = obj->items[i];
            kids[0] = &lit;
            fake.kids = kids;
            output_add( r, call_method( &fake ) );
        }
        return r;
    }
    if (obj->type == V_NULL)
    {
        error( L"You cannot call a method on a null-valued expression." );
        return &null_value;
    }
    s = to_string( obj );
    a = n->count > 1 ? to_string( eval( n->kids[1] ) ) : NULL;

    if (!wcsicmp( name, L"ToString" )) return new_string( s );
    if (!wcsicmp( name, L"ToLower" ) || !wcsicmp( name, L"ToLowerInvariant" ))
    {
        WCHAR *r = xstrdup( s ), *q;
        for (q = r; *q; q++) *q = towlower( *q );
        return new_string( r );
    }
    if (!wcsicmp( name, L"ToUpper" ) || !wcsicmp( name, L"ToUpperInvariant" ))
    {
        WCHAR *r = xstrdup( s ), *q;
        for (q = r; *q; q++) *q = towupper( *q );
        return new_string( r );
    }
    if (!wcsicmp( name, L"StartsWith" ) && a)
        return new_bool( (string_comparison_icase( n, 2 ) ? wcsnicmp( s, a, wcslen( a ) ) : wcsncmp( s, a, wcslen( a ) )) == 0 );
    if (!wcsicmp( name, L"EndsWith" ) && a)
    {
        size_t ls = wcslen( s ), la = wcslen( a );
        if (la > ls) return new_bool( FALSE );
        return new_bool( (string_comparison_icase( n, 2 ) ? wcsicmp( s + ls - la, a ) : wcscmp( s + ls - la, a )) == 0 );
    }
    if (!wcsicmp( name, L"Contains" ) && a)
    {
        if (!string_comparison_icase( n, 2 )) return new_bool( wcsstr( s, a ) != NULL );
        {
            size_t la = wcslen( a );
            const WCHAR *q;
            for (q = s; *q; q++) if (!wcsnicmp( q, a, la )) return new_bool( TRUE );
            return new_bool( !la );
        }
    }
    if (!wcsicmp( name, L"Equals" ) && a)
        return new_bool( (string_comparison_icase( n, 2 ) ? wcsicmp( s, a ) : wcscmp( s, a )) == 0 );
    if (!wcsicmp( name, L"IndexOf" ) && a)
    {
        const WCHAR *q = wcsstr( s, a );
        return new_int( q ? q - s : -1 );
    }
    if (!wcsicmp( name, L"Trim" ) || !wcsicmp( name, L"TrimStart" ) || !wcsicmp( name, L"TrimEnd" ))
    {
        const WCHAR *chars = a ? a : L" \t\r\n";
        WCHAR *r = xstrdup( s ), *start = r, *end = r + wcslen( r );
        if (wcsicmp( name, L"TrimEnd" )) while (*start && wcschr( chars, *start )) start++;
        if (wcsicmp( name, L"TrimStart" )) while (end > start && wcschr( chars, end[-1] )) end--;
        *end = 0;
        return new_string( start );
    }
    if (!wcsicmp( name, L"Replace" ) && a && n->count > 2)
    {
        WCHAR *b = to_string( eval( n->kids[2] ) ), *r;
        size_t la = wcslen( a ), lb = wcslen( b ), len = 0, size = wcslen( s ) + 1;
        const WCHAR *q = s, *hit;
        if (!la) return new_string( s );
        for (hit = s; (hit = wcsstr( hit, a )); hit += la) size += lb;
        r = xalloc( size * sizeof(WCHAR) );
        while ((hit = wcsstr( q, a )))
        {
            memcpy( r + len, q, (hit - q) * sizeof(WCHAR) );
            len += hit - q;
            memcpy( r + len, b, lb * sizeof(WCHAR) );
            len += lb;
            q = hit + la;
        }
        wcscpy( r + len, q );
        return new_string( r );
    }
    if (!wcsicmp( name, L"Substring" ) && n->count > 1)
    {
        LONGLONG start = to_int( eval( n->kids[1] ) ), ls = wcslen( s ), len;
        if (start < 0 || start > ls) { error( L"Substring: startIndex out of range" ); return &null_value; }
        len = n->count > 2 ? to_int( eval( n->kids[2] ) ) : ls - start;
        if (len < 0 || start + len > ls) { error( L"Substring: length out of range" ); return &null_value; }
        return new_string( xstrndup( s + start, len ) );
    }
    if (!wcsicmp( name, L"Split" ) && a)
    {
        struct value *r = new_array();
        const WCHAR *q = s, *start = s;
        for (; *q; q++)
            if (wcschr( a, *q )) { array_add( r, new_string( xstrndup( start, q - start ) ) ); start = q + 1; }
        array_add( r, new_string( start ) );
        return r;
    }
    error( L"Method invocation failed because [%s] does not contain a method named '%s'.",
           obj->type == V_STRING ? L"System.String" : to_string( obj ), name );
    return &null_value;
}

static struct value *eval( struct node *n )
{
    struct value *v;
    unsigned int i;

    switch (n->type)
    {
    case N_LITERAL: return n->value;
    case N_EXPANDABLE: return new_string( expand_string( n->name ) );
    case N_VARIABLE: return get_variable( n->name );
    case N_NOT: return new_bool( !to_bool( eval( n->kids[0] ) ) );
    case N_NEG: return new_int( -to_int( eval( n->kids[0] ) ) );
    case N_BINARY: return eval_binary( n );
    case N_MEMBER: return member_of( eval( n->kids[0] ), n->name );
    case N_CALL: return call_method( n );
    case N_INDEX:
    {
        struct value *obj = eval( n->kids[0] );
        LONGLONG idx = to_int( eval( n->kids[1] ) );
        if (obj->type == V_ARRAY)
        {
            if (idx < 0) idx += obj->count;
            return idx >= 0 && idx < obj->count ? obj->items[idx] : &null_value;
        }
        if (obj->type == V_STRING)
        {
            size_t len = wcslen( obj->s );
            WCHAR c[2] = { 0 };
            if (idx < 0) idx += len;
            if (idx < 0 || idx >= (LONGLONG)len) return &null_value;
            c[0] = obj->s[idx];
            return new_string( c );
        }
        return idx == 0 || idx == -1 ? obj : &null_value;
    }
    case N_SUBEXPR:
        v = run_statements( n->kids[0] );
        return n->force_array ? v : unwrap( v );
    case N_BLOCK:
        v = new_value( V_BLOCK );
        v->block = n;
        return v;
    case N_ARRAY:
        v = new_array();
        for (i = 0; i < n->count; i++) array_add( v, eval( n->kids[i] ) );
        return v;
    case N_PIPELINE:
        return unwrap( run_pipeline( n, NULL ) );
    default:
        return run_statements( n );
    }
}

/* commands */

struct args
{
    struct node *cmd;
    struct value **positional;
    unsigned int count;
};

/* the value of parameter "name" (or one of its aliases, or a unique prefix of them), NULL if absent; a switch
 * without a value is $true */
static struct value *get_param( struct node *cmd, const WCHAR *const *names )
{
    unsigned int i, j;
    for (i = 0; i < cmd->count; i++)
    {
        struct node *p = cmd->kids[i];
        if (p->type != N_PARAM) continue;
        for (j = 0; names[j]; j++)
        {
            if (!wcsicmp( p->name, names[j] ) || (wcslen( p->name ) >= 2 && !wcsnicmp( names[j], p->name, wcslen( p->name ) )))
            {
                if (p->count) return eval( p->kids[0] );
                if (i + 1 < cmd->count && cmd->kids[i + 1]->type != N_PARAM && !p->value)
                    return eval( cmd->kids[i + 1] );
                return new_bool( TRUE );
            }
        }
    }
    return NULL;
}

/* switches whose next token is not their value */
static const WCHAR *switch_params[] = { L"Force", L"PassThru", L"WhatIf", L"Confirm", L"NoNewline", L"Wait", L"List", NULL };

/* the arguments that are not parameter values */
static void get_positional( struct node *cmd, struct args *args )
{
    unsigned int i, j;
    args->cmd = cmd;
    args->positional = xalloc( (cmd->count + 1) * sizeof(*args->positional) );
    args->count = 0;
    for (i = 0; i < cmd->count; i++)
    {
        struct node *p = cmd->kids[i];
        if (p->type == N_PARAM)
        {
            BOOL is_switch = FALSE;
            for (j = 0; switch_params[j]; j++) if (!wcsicmp( p->name, switch_params[j] )) is_switch = TRUE;
            if (!p->count && !is_switch && i + 1 < cmd->count && cmd->kids[i + 1]->type != N_PARAM) i++;
            continue;
        }
        args->positional[args->count++] = eval( p );
    }
}

static void mark_switches( struct node *cmd )
{
    unsigned int i, j;
    for (i = 0; i < cmd->count; i++)
    {
        struct node *p = cmd->kids[i];
        if (p->type != N_PARAM) continue;
        for (j = 0; switch_params[j]; j++)
            if (!wcsicmp( p->name, switch_params[j] )) p->value = new_bool( TRUE );
    }
}

static struct value *new_object( const WCHAR *class_name )
{
    struct value *v = new_value( V_OBJECT );
    v->class_name = class_name;
    return v;
}

/* the running processes, as Win32_Process (cim) or System.Diagnostics.Process objects */
static struct value *list_processes( BOOL cim )
{
    PROCESSENTRY32W entry = { .dwSize = sizeof(entry) };
    struct value *out = new_array();
    HANDLE snapshot, process;
    WCHAR path[MAX_PATH], name[MAX_PATH], *dot;
    DWORD size;

    if ((snapshot = CreateToolhelp32Snapshot( TH32CS_SNAPPROCESS, 0 )) == INVALID_HANDLE_VALUE) return out;
    if (Process32FirstW( snapshot, &entry ))
    {
        do
        {
            struct value *obj = new_object( cim ? L"Win32_Process" : L"System.Diagnostics.Process" );
            struct value *path_value = &null_value;

            if ((process = OpenProcess( PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID )))
            {
                size = ARRAY_SIZE(path);
                if (QueryFullProcessImageNameW( process, 0, path, &size )) path_value = new_string( path );
                CloseHandle( process );
            }
            if (cim)
            {
                object_set( obj, L"Name", new_string( entry.szExeFile ) );
                object_set( obj, L"Caption", new_string( entry.szExeFile ) );
                object_set( obj, L"ProcessId", new_int( entry.th32ProcessID ) );
                object_set( obj, L"Handle", new_string( to_string( new_int( entry.th32ProcessID ) ) ) );
                object_set( obj, L"ParentProcessId", new_int( entry.th32ParentProcessID ) );
                object_set( obj, L"ExecutablePath", path_value );
                object_set( obj, L"Path", path_value );
                object_set( obj, L"ThreadCount", new_int( entry.cntThreads ) );
            }
            else
            {
                wcscpy( name, entry.szExeFile );
                if ((dot = wcsrchr( name, '.' )) && !wcsicmp( dot, L".exe" )) *dot = 0;
                object_set( obj, L"Name", new_string( name ) );
                object_set( obj, L"ProcessName", new_string( name ) );
                object_set( obj, L"Id", new_int( entry.th32ProcessID ) );
                object_set( obj, L"Path", path_value );
                object_set( obj, L"Threads", new_int( entry.cntThreads ) );
            }
            array_add( out, obj );
        } while (Process32NextW( snapshot, &entry ));
    }
    CloseHandle( snapshot );
    return out;
}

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
        while ((iswalnum( *p ) || *p == '_') && len < ARRAY_SIZE(prop) - 1) prop[len++] = *p++;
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

static struct value *cmd_get_cim_instance( struct node *cmd )
{
    static const WCHAR *class_names[] = { L"ClassName", L"Class", NULL };
    static const WCHAR *filter_names[] = { L"Filter", NULL };
    struct value *class = get_param( cmd, class_names ), *filter = get_param( cmd, filter_names ), *all, *out;
    struct args args;
    unsigned int i;

    get_positional( cmd, &args );
    if (!class && args.count) class = args.positional[0];
    if (!class || wcsicmp( to_string( class ), L"Win32_Process" ))
    {
        error( L"%s : the class %s is not available here.", cmd->name, class ? to_string( class ) : L"(none)" );
        return new_array();
    }
    all = list_processes( TRUE );
    if (!filter) return all;
    out = new_array();
    for (i = 0; i < all->count; i++)
        if (wql_match( all->items[i], to_string( filter ) )) array_add( out, all->items[i] );
    return out;
}

static struct value *cmd_get_process( struct node *cmd )
{
    static const WCHAR *name_names[] = { L"Name", L"ProcessName", NULL };
    static const WCHAR *id_names[] = { L"Id", NULL };
    struct value *name = get_param( cmd, name_names ), *id = get_param( cmd, id_names ), *all, *out;
    struct args args;
    unsigned int i, j;

    get_positional( cmd, &args );
    if (!name && !id && args.count) name = args.positional[0];
    all = list_processes( FALSE );
    if (!name && !id) return all;
    out = new_array();
    for (i = 0; i < all->count; i++)
    {
        struct value *proc = all->items[i];
        struct value *list = name ? name : id;
        unsigned int n = list->type == V_ARRAY ? list->count : 1;
        for (j = 0; j < n; j++)
        {
            struct value *want = list->type == V_ARRAY ? list->items[j] : list;
            if (name ? wildcard_match( to_string( want ), to_string( object_get( proc, L"Name" ) ), FALSE )
                     : to_int( want ) == to_int( object_get( proc, L"Id" ) ))
            {
                array_add( out, proc );
                break;
            }
        }
    }
    if (!out->count) error( L"Get-Process : Cannot find a process with the name \"%s\".", to_string( name ? name : id ) );
    return out;
}

static void stop_pid( DWORD pid )
{
    HANDLE process;
    if (!(process = OpenProcess( PROCESS_TERMINATE, FALSE, pid )))
    {
        error( L"Stop-Process : Cannot find a process with the process identifier %lu.", pid );
        return;
    }
    TRACE( "stopping %04lx\n", pid );
    if (!TerminateProcess( process, 1 )) error( L"Stop-Process : Cannot stop process %lu.", pid );
    CloseHandle( process );
}

static struct value *cmd_stop_process( struct node *cmd, struct value *input )
{
    static const WCHAR *id_names[] = { L"Id", NULL };
    static const WCHAR *name_names[] = { L"Name", L"ProcessName", NULL };
    static const WCHAR *input_names[] = { L"InputObject", NULL };
    struct value *id = get_param( cmd, id_names ), *name = get_param( cmd, name_names );
    struct value *objects = get_param( cmd, input_names );
    unsigned int i, j;
    struct args args;

    mark_switches( cmd );
    get_positional( cmd, &args );
    if (!id && !name && !objects && args.count) id = args.positional[0];
    if (!objects && !id && !name) objects = input;
    if (id)
    {
        unsigned int n = id->type == V_ARRAY ? id->count : 1;
        for (i = 0; i < n; i++) stop_pid( to_int( id->type == V_ARRAY ? id->items[i] : id ) );
    }
    if (name)
    {
        struct value *all = list_processes( FALSE );
        unsigned int n = name->type == V_ARRAY ? name->count : 1, found = 0;
        for (j = 0; j < n; j++)
            for (i = 0; i < all->count; i++)
                if (wildcard_match( to_string( name->type == V_ARRAY ? name->items[j] : name ),
                                    to_string( object_get( all->items[i], L"Name" ) ), FALSE ))
                {
                    stop_pid( to_int( object_get( all->items[i], L"Id" ) ) );
                    found++;
                }
        if (!found) error( L"Stop-Process : Cannot find a process with the name \"%s\".", to_string( name ) );
    }
    if (objects)
    {
        unsigned int n = objects->type == V_ARRAY ? objects->count : 1;
        for (i = 0; i < n; i++)
        {
            struct value *obj = objects->type == V_ARRAY ? objects->items[i] : objects, *pid;
            if (obj->type != V_OBJECT) { stop_pid( to_int( obj ) ); continue; }
            if (!(pid = object_get( obj, L"Id" )) && !(pid = object_get( obj, L"ProcessId" ))) continue;
            stop_pid( to_int( pid ) );
        }
    }
    return new_array();
}

/* appends an argument to a command line, quoted as CommandLineToArgvW reads it */
static void append_arg( WCHAR **cmdline, const WCHAR *arg )
{
    size_t len = wcslen( *cmdline ), size = len + wcslen( arg ) * 2 + 4;
    WCHAR *ret = xalloc( size * sizeof(WCHAR) ), *q;
    const WCHAR *p;
    BOOL quote = !*arg || wcspbrk( arg, L" \t\"" );

    wcscpy( ret, *cmdline );
    q = ret + len;
    if (len) *q++ = ' ';
    if (!quote)
    {
        wcscpy( q, arg );
        *cmdline = ret;
        return;
    }
    *q++ = '"';
    for (p = arg; *p; p++)
    {
        unsigned int slashes = 0;
        while (p[slashes] == '\\') slashes++;
        if (slashes && (p[slashes] == '"' || !p[slashes]))
        {
            unsigned int i;
            for (i = 0; i < slashes * 2; i++) *q++ = '\\';
            p += slashes - 1;
            continue;
        }
        if (*p == '"') *q++ = '\\';
        *q++ = *p;
    }
    *q++ = '"';
    *q = 0;
    *cmdline = ret;
}

static void append_value_args( WCHAR **cmdline, struct value *v )
{
    unsigned int i;
    if (v->type == V_ARRAY) for (i = 0; i < v->count; i++) append_value_args( cmdline, v->items[i] );
    else if (v->type != V_NULL) append_arg( cmdline, to_string( v ) );
}

/* the program a command name runs: a path, or a name found in the search path with .exe, .com, .bat or .cmd */
static BOOL find_program( const WCHAR *name, WCHAR *path, BOOL *batch )
{
    static const WCHAR *exts[] = { L".exe", L".com", L".bat", L".cmd" };
    const WCHAR *dot = wcsrchr( name, '.' );
    unsigned int i;

    if (dot && !wcschr( dot, '\\' ) && SearchPathW( NULL, name, NULL, MAX_PATH, path, NULL ))
    {
        *batch = !wcsicmp( dot, L".bat" ) || !wcsicmp( dot, L".cmd" );
        return TRUE;
    }
    for (i = 0; i < ARRAY_SIZE(exts); i++)
    {
        if (!SearchPathW( NULL, name, exts[i], MAX_PATH, path, NULL )) continue;
        *batch = i >= 2;
        return TRUE;
    }
    return FALSE;
}

/* an external program: runs it with the command's arguments, its output lines are the command's output, and
 * $LASTEXITCODE is its exit code */
static struct value *run_native( struct node *cmd )
{
    STARTUPINFOW si = { .cb = sizeof(si) };
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    PROCESS_INFORMATION pi;
    WCHAR path[MAX_PATH], *cmdline = xstrdup( L"" );
    struct value *out = new_array();
    HANDLE read_pipe, write_pipe;
    char *data = NULL, buffer[4096];
    size_t size = 0;
    DWORD count, code = 1;
    unsigned int i;
    BOOL batch;

    if (!find_program( cmd->name, path, &batch ))
    {
        error( L"%s : The term '%s' is not recognized as the name of a cmdlet, function, script file, or operable "
               L"program.", cmd->name, cmd->name );
        FIXME( "unsupported command %s\n", debugstr_w(cmd->name) );
        return out;
    }
    if (batch)
    {
        append_arg( &cmdline, L"cmd.exe" );
        append_arg( &cmdline, L"/c" );
    }
    append_arg( &cmdline, path );
    for (i = 0; i < cmd->count; i++)
    {
        struct node *k = cmd->kids[i];
        if (k->type == N_PARAM)
        {
            WCHAR *arg = xalloc( (wcslen( k->name ) + 2) * sizeof(WCHAR) );
            arg[0] = '-';
            wcscpy( arg + 1, k->name );
            if (k->count)
            {
                WCHAR *v = to_string( unwrap( eval( k->kids[0] ) ) ), *both;
                both = xalloc( (wcslen( arg ) + wcslen( v ) + 2) * sizeof(WCHAR) );
                swprintf( both, wcslen( arg ) + wcslen( v ) + 2, L"%s:%s", arg, v );
                arg = both;
            }
            append_arg( &cmdline, arg );
        }
        else append_value_args( &cmdline, eval( k ) );
    }
    TRACE( "running %s\n", debugstr_w(cmdline) );

    if (!CreatePipe( &read_pipe, &write_pipe, &sa, 0 )) return out;
    SetHandleInformation( read_pipe, HANDLE_FLAG_INHERIT, 0 );
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle( STD_INPUT_HANDLE );
    si.hStdOutput = write_pipe;
    si.hStdError = GetStdHandle( STD_ERROR_HANDLE );
    if (!CreateProcessW( batch ? NULL : path, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi ))
    {
        error( L"Program '%s' failed to run: error %lu.", cmd->name, GetLastError() );
        CloseHandle( read_pipe );
        CloseHandle( write_pipe );
        return out;
    }
    CloseHandle( write_pipe );
    while (ReadFile( read_pipe, buffer, sizeof(buffer), &count, NULL ) && count)
    {
        char *bigger = xalloc( size + count + 1 );
        if (size) memcpy( bigger, data, size );
        memcpy( bigger + size, buffer, count );
        data = bigger;
        size += count;
    }
    CloseHandle( read_pipe );
    WaitForSingleObject( pi.hProcess, INFINITE );
    GetExitCodeProcess( pi.hProcess, &code );
    CloseHandle( pi.hProcess );
    CloseHandle( pi.hThread );
    set_variable( L"LASTEXITCODE", new_int( (int)code ) );
    if (code) last_failed = TRUE;

    if (size)
    {
        int wlen = MultiByteToWideChar( CP_OEMCP, 0, data, size, NULL, 0 );
        WCHAR *text = xalloc( (wlen + 1) * sizeof(WCHAR) ), *line, *next;
        MultiByteToWideChar( CP_OEMCP, 0, data, size, text, wlen );
        for (line = text; *line; line = next)
        {
            WCHAR *end = wcschr( line, '\n' );
            next = end ? end + 1 : line + wcslen( line );
            if (end) *end = 0;
            if (end && end > line && end[-1] == '\r') end[-1] = 0;
            array_add( out, new_string( line ) );
        }
    }
    return out;
}

static struct value *cmd_start_process( struct node *cmd )
{
    static const WCHAR *file_names[] = { L"FilePath", L"PSPath", NULL };
    static const WCHAR *arg_names[] = { L"ArgumentList", L"Args", NULL };
    static const WCHAR *dir_names[] = { L"WorkingDirectory", NULL };
    static const WCHAR *verb_names[] = { L"Verb", NULL };
    static const WCHAR *wait_names[] = { L"Wait", NULL }, *pass_names[] = { L"PassThru", NULL };
    static const WCHAR *style_names[] = { L"WindowStyle", NULL };
    SHELLEXECUTEINFOW info = { .cbSize = sizeof(info) };
    struct value *file, *arguments, *dir, *verb, *style, *out = new_array();
    WCHAR *params = xstrdup( L"" );
    struct args args;

    mark_switches( cmd );
    get_positional( cmd, &args );
    file = get_param( cmd, file_names );
    arguments = get_param( cmd, arg_names );
    dir = get_param( cmd, dir_names );
    verb = get_param( cmd, verb_names );
    style = get_param( cmd, style_names );
    if (!file && args.count) file = args.positional[0];
    if (!arguments && args.count > 1) arguments = args.positional[1];
    if (!file)
    {
        error( L"Start-Process : Cannot validate argument on parameter 'FilePath'." );
        return out;
    }
    /* an argument list that is one string is the command line itself */
    if (arguments && arguments->type != V_ARRAY) params = to_string( arguments );
    else if (arguments) append_value_args( &params, arguments );

    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NO_CONSOLE;
    info.lpFile = to_string( unwrap( file ) );
    info.lpParameters = *params ? params : NULL;
    info.lpDirectory = dir ? to_string( unwrap( dir ) ) : NULL;
    info.lpVerb = verb && wcsicmp( to_string( verb ), L"RunAs" ) ? to_string( verb ) : NULL;
    info.nShow = SW_SHOWNORMAL;
    if (style)
    {
        WCHAR *st = to_string( style );
        if (!wcsicmp( st, L"Hidden" )) info.nShow = SW_HIDE;
        else if (!wcsicmp( st, L"Minimized" )) info.nShow = SW_SHOWMINNOACTIVE;
        else if (!wcsicmp( st, L"Maximized" )) info.nShow = SW_SHOWMAXIMIZED;
    }
    TRACE( "%s %s\n", debugstr_w(info.lpFile), debugstr_w(info.lpParameters) );
    if (!ShellExecuteExW( &info ))
    {
        error( L"Start-Process : This command cannot be run due to the error: %lu.", GetLastError() );
        return out;
    }
    if (info.hProcess)
    {
        struct value *obj = new_object( L"System.Diagnostics.Process" );
        DWORD code = 0;
        if (get_param( cmd, wait_names )) WaitForSingleObject( info.hProcess, INFINITE );
        object_set( obj, L"Id", new_int( GetProcessId( info.hProcess ) ) );
        if (GetExitCodeProcess( info.hProcess, &code ) && code != STILL_ACTIVE)
        {
            object_set( obj, L"HasExited", new_bool( TRUE ) );
            object_set( obj, L"ExitCode", new_int( (int)code ) );
        }
        else object_set( obj, L"HasExited", new_bool( FALSE ) );
        CloseHandle( info.hProcess );
        if (get_param( cmd, pass_names )) array_add( out, obj );
    }
    return out;
}

static BOOL find_program( const WCHAR *name, WCHAR *path, BOOL *batch );

/* the cmdlets, and the aliases of them */
static const WCHAR *cmdlets[] =
{
    L"ForEach-Object", L"Get-CimInstance", L"Get-Command", L"Get-ExecutionPolicy", L"Get-Process", L"Get-WmiObject",
    L"Measure-Object", L"Out-Null", L"Select-Object", L"Set-ExecutionPolicy", L"Start-Process", L"Start-Sleep",
    L"Stop-Process", L"Where-Object", L"Write-Host", L"Write-Output",
};

static const struct { const WCHAR *alias, *cmdlet; } aliases[] =
{
    { L"%", L"ForEach-Object" }, { L"?", L"Where-Object" }, { L"echo", L"Write-Output" },
    { L"foreach", L"ForEach-Object" }, { L"gcim", L"Get-CimInstance" }, { L"gcm", L"Get-Command" },
    { L"gps", L"Get-Process" }, { L"gwmi", L"Get-WmiObject" }, { L"kill", L"Stop-Process" },
    { L"measure", L"Measure-Object" }, { L"ps", L"Get-Process" }, { L"saps", L"Start-Process" },
    { L"select", L"Select-Object" }, { L"sleep", L"Start-Sleep" }, { L"spps", L"Stop-Process" },
    { L"start", L"Start-Process" }, { L"where", L"Where-Object" }, { L"write", L"Write-Output" },
};

static const WCHAR *cmdlet_name( const WCHAR *name )
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(aliases); i++) if (!wcsicmp( name, aliases[i].alias )) return aliases[i].cmdlet;
    return name;
}

static struct value *command_info( const WCHAR *name, const WCHAR *type, const WCHAR *definition, const WCHAR *path )
{
    struct value *obj = new_object( type[0] == 'A' && type[1] == 'p' ? L"System.Management.Automation.ApplicationInfo"
                                                                     : L"System.Management.Automation.CmdletInfo" );
    object_set( obj, L"Name", new_string( name ) );
    object_set( obj, L"CommandType", new_string( type ) );
    object_set( obj, L"Definition", new_string( definition ) );
    object_set( obj, L"Source", new_string( path ? path : L"Microsoft.PowerShell.Core" ) );
    if (path) object_set( obj, L"Path", new_string( path ) );
    return obj;
}

static struct value *cmd_get_command( struct node *cmd )
{
    static const WCHAR *name_names[] = { L"Name", NULL };
    struct value *names = get_param( cmd, name_names ), *out = new_array();
    unsigned int i, j, n;
    struct args args;

    get_positional( cmd, &args );
    if (!names && args.count) names = args.positional[0];
    if (!names)
    {
        for (i = 0; i < ARRAY_SIZE(cmdlets); i++) array_add( out, command_info( cmdlets[i], L"Cmdlet", cmdlets[i], NULL ) );
        return out;
    }
    n = names->type == V_ARRAY ? names->count : 1;
    for (j = 0; j < n; j++)
    {
        WCHAR *name = to_string( names->type == V_ARRAY ? names->items[j] : names ), path[MAX_PATH];
        unsigned int found = out->count;
        BOOL batch;

        for (i = 0; i < ARRAY_SIZE(aliases); i++)
            if (wildcard_match( name, aliases[i].alias, FALSE ))
                array_add( out, command_info( aliases[i].alias, L"Alias", aliases[i].cmdlet, NULL ) );
        for (i = 0; i < ARRAY_SIZE(cmdlets); i++)
            if (wildcard_match( name, cmdlets[i], FALSE ))
                array_add( out, command_info( cmdlets[i], L"Cmdlet", cmdlets[i], NULL ) );
        if (out->count == found && !wcspbrk( name, L"*?[" ) && find_program( name, path, &batch ))
        {
            const WCHAR *base = wcsrchr( path, '\\' );
            array_add( out, command_info( base ? base + 1 : path, L"Application", path, path ) );
        }
        if (out->count == found && !wcspbrk( name, L"*?[" ))
            error( L"Get-Command : The term '%s' is not recognized as the name of a cmdlet, function, script file, "
                   L"or operable program.", name );
    }
    return out;
}

/* Execution policies, kept where Windows keeps them; this powershell.exe runs every script whatever the policy,
 * so the effective policy when no scope sets one is Unrestricted. */
static const WCHAR policy_key[] = L"Software\\Microsoft\\PowerShell\\1\\ShellIds\\Microsoft.PowerShell";
static WCHAR *process_policy;   /* -ExecutionPolicy, Set-ExecutionPolicy -Scope Process */

static BOOL scope_key( const WCHAR *scope, HKEY *root, const WCHAR **subkey )
{
    if (!wcsicmp( scope, L"LocalMachine" )) { *root = HKEY_LOCAL_MACHINE; *subkey = policy_key; return TRUE; }
    if (!wcsicmp( scope, L"CurrentUser" )) { *root = HKEY_CURRENT_USER; *subkey = policy_key; return TRUE; }
    if (!wcsicmp( scope, L"MachinePolicy" ))
    {
        *root = HKEY_LOCAL_MACHINE;
        *subkey = L"Software\\Policies\\Microsoft\\Windows\\PowerShell";
        return TRUE;
    }
    if (!wcsicmp( scope, L"UserPolicy" ))
    {
        *root = HKEY_CURRENT_USER;
        *subkey = L"Software\\Policies\\Microsoft\\Windows\\PowerShell";
        return TRUE;
    }
    return FALSE;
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

static struct value *cmd_get_execution_policy( struct node *cmd )
{
    static const WCHAR *scopes[] = { L"MachinePolicy", L"UserPolicy", L"Process", L"CurrentUser", L"LocalMachine" };
    static const WCHAR *scope_names[] = { L"Scope", NULL }, *list_names[] = { L"List", NULL };
    struct value *scope = get_param( cmd, scope_names ), *out = new_array();
    const WCHAR *policy;
    unsigned int i;

    if (get_param( cmd, list_names ))
    {
        for (i = 0; i < ARRAY_SIZE(scopes); i++)
        {
            struct value *obj = new_object( L"System.Management.Automation.PSCustomObject" );
            object_set( obj, L"Scope", new_string( scopes[i] ) );
            object_set( obj, L"ExecutionPolicy", new_string( scope_policy( scopes[i] ) ) );
            array_add( out, obj );
        }
        return out;
    }
    if (scope)
    {
        if (!(policy = scope_policy( to_string( scope ) )))
        {
            error( L"Get-ExecutionPolicy : Cannot bind parameter 'Scope' to the value \"%s\".", to_string( scope ) );
            return out;
        }
        array_add( out, new_string( policy ) );
        return out;
    }
    for (i = 0; i < ARRAY_SIZE(scopes); i++)
    {
        policy = scope_policy( scopes[i] );
        if (wcsicmp( policy, L"Undefined" ))
        {
            array_add( out, new_string( policy ) );
            return out;
        }
    }
    array_add( out, new_string( L"Unrestricted" ) );
    return out;
}

static struct value *cmd_set_execution_policy( struct node *cmd )
{
    static const WCHAR *policy_names[] = { L"ExecutionPolicy", NULL }, *scope_names[] = { L"Scope", NULL };
    static const WCHAR *valid[] = { L"AllSigned", L"Bypass", L"Default", L"RemoteSigned", L"Restricted",
                                    L"Undefined", L"Unrestricted" };
    struct value *policy = get_param( cmd, policy_names ), *scope;
    const WCHAR *name = NULL, *subkey;
    WCHAR *scope_name;
    struct args args;
    unsigned int i;
    HKEY root;

    mark_switches( cmd );
    get_positional( cmd, &args );
    if (!policy && args.count) policy = args.positional[0];
    scope = get_param( cmd, scope_names );
    scope_name = scope ? to_string( scope ) : xstrdup( L"LocalMachine" );
    if (policy) for (i = 0; i < ARRAY_SIZE(valid); i++) if (!wcsicmp( to_string( policy ), valid[i] )) name = valid[i];
    if (!name)
    {
        error( L"Set-ExecutionPolicy : Cannot bind parameter 'ExecutionPolicy'." );
        return new_array();
    }
    if (!wcsicmp( name, L"Default" )) name = L"Undefined";
    if (!wcsicmp( scope_name, L"Process" ))
    {
        process_policy = wcsicmp( name, L"Undefined" ) ? xstrdup( name ) : NULL;
        return new_array();
    }
    if (!scope_key( scope_name, &root, &subkey ) || !wcsicmp( scope_name, L"MachinePolicy" ) ||
        !wcsicmp( scope_name, L"UserPolicy" ))
    {
        error( L"Set-ExecutionPolicy : Cannot set the execution policy of scope %s.", scope_name );
        return new_array();
    }
    if (!wcsicmp( name, L"Undefined" )) RegDeleteKeyValueW( root, subkey, L"ExecutionPolicy" );
    else if (RegSetKeyValueW( root, subkey, L"ExecutionPolicy", REG_SZ, name, (wcslen( name ) + 1) * sizeof(WCHAR) ))
        error( L"Set-ExecutionPolicy : Access to the registry key was denied." );
    return new_array();
}

/* "Where-Object Name -eq x" (the comparison form) */
static BOOL where_compare( struct node *cmd, struct value *item )
{
    unsigned int i;
    struct value *prop = NULL, *value = &null_value;
    const WCHAR *op = NULL;

    for (i = 0; i < cmd->count; i++)
    {
        struct node *k = cmd->kids[i];
        if (k->type == N_PARAM)
        {
            if (!wcsicmp( k->name, L"Property" ) && i + 1 < cmd->count) { prop = eval( cmd->kids[++i] ); continue; }
            if (!wcsicmp( k->name, L"Value" ) && i + 1 < cmd->count) { value = eval( cmd->kids[++i] ); continue; }
            op = k->name;
            if (k->count) value = eval( k->kids[0] );
            else if (i + 1 < cmd->count && cmd->kids[i + 1]->type != N_PARAM) value = eval( cmd->kids[++i] );
            continue;
        }
        if (!prop) prop = eval( k );
        else value = eval( k );
    }
    if (!prop) return FALSE;
    {
        struct value *v = member_of( item, to_string( prop ) );
        BOOL cs = FALSE;
        if (!op) return to_bool( v );
        if ((op[0] == 'c' || op[0] == 'C') && wcsicmp( op, L"contains" )) { cs = TRUE; op++; }
        if (!wcsicmp( op, L"contains" ) && v->type == V_ARRAY)
        {
            for (i = 0; i < v->count; i++) if (scalar_compare( L"eq", v->items[i], value, cs )) return TRUE;
            return FALSE;
        }
        if (!wcsicmp( op, L"contains" )) return scalar_compare( L"eq", v, value, cs );
        return scalar_compare( op, v, value, cs );
    }
}

static struct value *run_cmdlet( struct node *cmd, struct value *input )
{
    const WCHAR *name = cmd->name;
    struct value *out = new_array();
    unsigned int i;
    struct args args;

    TRACE( "%s, %u input items\n", debugstr_w(name), input ? input->count : 0 );
    name = cmdlet_name( name );
    if (!wcsicmp( name, L"Get-Command" )) return cmd_get_command( cmd );
    if (!wcsicmp( name, L"Get-ExecutionPolicy" )) return cmd_get_execution_policy( cmd );
    if (!wcsicmp( name, L"Set-ExecutionPolicy" )) return cmd_set_execution_policy( cmd );
    if (!wcsicmp( name, L"Get-CimInstance" ) || !wcsicmp( name, L"Get-WmiObject" ))
        return cmd_get_cim_instance( cmd );
    if (!wcsicmp( name, L"Get-Process" ))
        return cmd_get_process( cmd );
    if (!wcsicmp( name, L"Stop-Process" ))
        return cmd_stop_process( cmd, input );
    if (!wcsicmp( name, L"Where-Object" ))
    {
        struct value *block = NULL;
        get_positional( cmd, &args );
        for (i = 0; i < args.count; i++) if (args.positional[i]->type == V_BLOCK) block = args.positional[i];
        { static const WCHAR *fs[] = { L"FilterScript", NULL }; struct value *f = get_param( cmd, fs ); if (f && f->type == V_BLOCK) block = f; }
        for (i = 0; input && i < input->count && !exiting; i++)
        {
            BOOL keep = block ? to_bool( unwrap( run_block( block, input->items[i] ) ) ) : where_compare( cmd, input->items[i] );
            if (keep) array_add( out, input->items[i] );
        }
        return out;
    }
    if (!wcsicmp( name, L"ForEach-Object" ))
    {
        struct value *block = NULL;
        static const WCHAR *ps_names[] = { L"Process", NULL };
        get_positional( cmd, &args );
        for (i = 0; i < args.count; i++) if (args.positional[i]->type == V_BLOCK) block = args.positional[i];
        { struct value *p = get_param( cmd, ps_names ); if (p && p->type == V_BLOCK) block = p; }
        if (!block)
        {
            /* "ForEach-Object Name": the member of each item */
            if (args.count) for (i = 0; input && i < input->count; i++)
                output_add( out, member_of( input->items[i], to_string( args.positional[0] ) ) );
            return out;
        }
        for (i = 0; input && i < input->count && !exiting; i++) output_add( out, run_block( block, input->items[i] ) );
        return out;
    }
    if (!wcsicmp( name, L"Select-Object" ))
    {
        static const WCHAR *first_names[] = { L"First", NULL }, *last_names[] = { L"Last", NULL };
        static const WCHAR *expand_names[] = { L"ExpandProperty", NULL };
        struct value *first = get_param( cmd, first_names ), *last = get_param( cmd, last_names );
        struct value *expand = get_param( cmd, expand_names );
        unsigned int start = 0, end = input ? input->count : 0;
        if (first && to_int( first ) < end) end = to_int( first );
        if (last && to_int( last ) < end - start) start = end - to_int( last );
        for (i = start; i < end; i++)
            output_add( out, expand ? member_of( input->items[i], to_string( expand ) ) : input->items[i] );
        return out;
    }
    if (!wcsicmp( name, L"Measure-Object" ))
    {
        struct value *obj = new_object( L"Microsoft.PowerShell.Commands.GenericMeasureInfo" );
        object_set( obj, L"Count", new_int( input ? input->count : 0 ) );
        array_add( out, obj );
        return out;
    }
    if (!wcsicmp( name, L"Write-Output" ))
    {
        get_positional( cmd, &args );
        for (i = 0; i < args.count; i++) output_add( out, args.positional[i] );
        return out;
    }
    if (!wcsicmp( name, L"Write-Host" ))
    {
        static const WCHAR *nn[] = { L"NoNewline", NULL };
        mark_switches( cmd );
        get_positional( cmd, &args );
        for (i = 0; i < args.count; i++) wprintf( i ? L" %s" : L"%s", to_string( args.positional[i] ) );
        if (!get_param( cmd, nn )) wprintf( L"\n" );
        return out;
    }
    if (!wcsicmp( name, L"Out-Null" )) return out;
    if (!wcsicmp( name, L"Start-Sleep" ))
    {
        static const WCHAR *s_names[] = { L"Seconds", NULL }, *ms_names[] = { L"Milliseconds", NULL };
        struct value *s = get_param( cmd, s_names ), *ms = get_param( cmd, ms_names );
        get_positional( cmd, &args );
        if (!s && !ms && args.count) s = args.positional[0];
        Sleep( ms ? to_int( ms ) : s ? to_int( s ) * 1000 : 0 );
        return out;
    }
    if (!wcsicmp( name, L"Start-Process" ))
        return cmd_start_process( cmd );
    return run_native( cmd );
}

static void write_to_file( struct node *target, struct value *out, BOOL append )
{
    WCHAR *path = to_string( unwrap( eval( target ) ) );
    HANDLE file = CreateFileW( path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL,
                               append ? OPEN_ALWAYS : CREATE_ALWAYS, 0, NULL );
    unsigned int i;
    DWORD written;

    if (file == INVALID_HANDLE_VALUE)
    {
        error( L"Could not open file '%s'.", path );
        return;
    }
    for (i = 0; i < out->count; i++)
    {
        WCHAR *line = to_string( out->items[i] );
        int len = WideCharToMultiByte( CP_UTF8, 0, line, -1, NULL, 0, NULL, NULL );
        char *utf8 = xalloc( len + 2 );
        WideCharToMultiByte( CP_UTF8, 0, line, -1, utf8, len, NULL, NULL );
        strcat( utf8, "\r\n" );
        WriteFile( file, utf8, strlen( utf8 ), &written, NULL );
    }
    CloseHandle( file );
}

/* runs a command with its common parameters (-ErrorAction) and redirections */
static struct value *run_command( struct node *cmd, struct value *input )
{
    static const WCHAR *ea_names[] = { L"ErrorAction", L"ea", NULL };
    struct value *action = get_param( cmd, ea_names ), *out;
    BOOL quiet = quiet_errors;

    if (cmd->discard_errors) quiet_errors = TRUE;
    if (action)
    {
        WCHAR *mode = to_string( action );
        if (!wcsicmp( mode, L"SilentlyContinue" ) || !wcsicmp( mode, L"Ignore" ) || !wcsicmp( mode, L"0" ) ||
            !wcsicmp( mode, L"4" ))
            quiet_errors = TRUE;
    }
    out = run_cmdlet( cmd, input );
    quiet_errors = quiet;
    if (cmd->out_file)
    {
        write_to_file( cmd->out_file, out, cmd->append );
        return new_array();
    }
    return cmd->discard_output ? new_array() : out;
}

static struct value *run_pipeline( struct node *pipe, struct value *input )
{
    struct value *data = input;
    unsigned int i;

    for (i = 0; i < pipe->count && !exiting; i++)
    {
        struct node *element = pipe->kids[i];
        struct value *out = new_array();
        if (element->type == N_COMMAND) out = run_command( element, data );
        else output_add( out, eval( element ) );
        data = out;
    }
    return data ? data : new_array();
}

static struct value *run_statement( struct node *n )
{
    unsigned int i;

    switch (n->type)
    {
    case N_IF:
        for (i = 0; i + 1 < n->count; i += 2)
            if (to_bool( unwrap( run_pipeline( n->kids[i], NULL ) ) )) return run_statements( n->kids[i + 1] );
        if (n->count & 1) return run_statements( n->kids[n->count - 1] );
        return new_array();
    case N_EXIT:
        exit_code = n->count ? (int)to_int( eval( n->kids[0] ) ) : 0;
        exiting = TRUE;
        return new_array();
    case N_ASSIGN:
        set_variable( n->name, unwrap( run_pipeline( n->kids[0], NULL ) ) );
        return new_array();
    case N_PIPELINE:
        last_failed = FALSE;
        return run_pipeline( n, NULL );
    default:
    {
        struct value *out = new_array();
        output_add( out, eval( n ) );
        return out;
    }
    }
}

static struct value *run_statements( struct node *list )
{
    struct value *out = new_array();
    unsigned int i;
    for (i = 0; i < list->count && !exiting; i++) output_add( out, run_statement( list->kids[i] ) );
    return out;
}

/* writes what a statement at the top level outputs */
static void print_value( struct value *v )
{
    unsigned int i;
    if (v->type == V_ARRAY) { for (i = 0; i < v->count; i++) print_value( v->items[i] ); return; }
    if (v->type == V_NULL) return;
    if (v->type == V_OBJECT)
    {
        for (i = 0; i < v->count; i++) wprintf( L"%-16s : %s\n", v->props[i].name, to_string( v->props[i].value ) );
        wprintf( L"\n" );
        return;
    }
    wprintf( L"%s\n", to_string( v ) );
}

/* returns FALSE without running anything when the script is incomplete (a block or string open at its end) and
 * incomplete_ok is set */
static BOOL run_script_text( const WCHAR *script, BOOL incomplete_ok )
{
    struct parser ps = { script, FALSE };
    BOOL quiet = quiet_errors;
    struct node *tree;
    unsigned int i;

    TRACE( "script %s\n", debugstr_w(script) );
    if (incomplete_ok) quiet_errors = TRUE;
    tree = parse_statements( &ps, 0 );
    quiet_errors = quiet;
    if (ps.failed && incomplete_ok)
    {
        if (!*ps.p) return FALSE;
        ps.p = script;
        ps.failed = FALSE;
        tree = parse_statements( &ps, 0 );
    }
    if (ps.failed) return TRUE;
    for (i = 0; i < tree->count && !exiting; i++) print_value( run_statement( tree->kids[i] ) );
    fflush( stdout );
    return TRUE;
}

static int run_script( const WCHAR *script )
{
    last_failed = FALSE;
    run_script_text( script, FALSE );
    if (exiting) return exit_code;
    return last_failed ? 1 : 0;
}

/* runs standard input a statement at a time as its lines arrive, as for a program that writes commands to it and
 * reads their output */
static int run_stdin(void)
{
    HANDLE input = GetStdHandle( STD_INPUT_HANDLE );
    char *line = NULL;
    size_t len = 0, size = 0;
    WCHAR *pending = xstrdup( L"" );
    DWORD read;
    char c;

    for (;;)
    {
        BOOL eof = !ReadFile( input, &c, 1, &read, NULL ) || !read;
        if (!eof && c != '\n')
        {
            if (len + 2 > size)
            {
                char *bigger = xalloc( size = size ? size * 2 : 256 );
                if (len) memcpy( bigger, line, len );
                line = bigger;
            }
            line[len++] = c;
            continue;
        }
        if (len || !eof)
        {
            int wlen = MultiByteToWideChar( CP_UTF8, 0, line, len, NULL, 0 );
            WCHAR *text = xalloc( (wcslen( pending ) + wlen + 2) * sizeof(WCHAR) );
            wcscpy( text, pending );
            MultiByteToWideChar( CP_UTF8, 0, line, len, text + wcslen( text ), wlen );
            wcscat( text, L"\n" );
            pending = text;
            len = 0;
        }
        if (*pending && run_script_text( pending, !eof )) pending = xstrdup( L"" );
        if (exiting) return exit_code;
        if (eof) return last_failed ? 1 : 0;
    }
}

/* command line */

static WCHAR *join_args( int argc, WCHAR **argv, int first )
{
    size_t len = 1;
    int i;
    WCHAR *ret;
    for (i = first; i < argc; i++) len += wcslen( argv[i] ) + 1;
    ret = xalloc( len * sizeof(WCHAR) );
    for (i = first; i < argc; i++)
    {
        if (i > first) wcscat( ret, L" " );
        wcscat( ret, argv[i] );
    }
    return ret;
}

static WCHAR *read_text_file( HANDLE file )
{
    char *data = NULL;
    DWORD size = 0, read;
    char buffer[4096];
    WCHAR *ret;
    int len;

    while (ReadFile( file, buffer, sizeof(buffer), &read, NULL ) && read)
    {
        char *bigger = xalloc( size + read + 2 );
        if (size) memcpy( bigger, data, size );
        memcpy( bigger + size, buffer, read );
        data = bigger;
        size += read;
    }
    if (!size) return xstrdup( L"" );
    if (size >= 2 && (BYTE)data[0] == 0xff && (BYTE)data[1] == 0xfe)  /* UTF-16 */
    {
        ret = xalloc( size );
        memcpy( ret, data + 2, size - 2 );
        return ret;
    }
    if (size >= 3 && (BYTE)data[0] == 0xef && (BYTE)data[1] == 0xbb && (BYTE)data[2] == 0xbf) { data += 3; size -= 3; }
    len = MultiByteToWideChar( CP_UTF8, 0, data, size, NULL, 0 );
    ret = xalloc( (len + 1) * sizeof(WCHAR) );
    MultiByteToWideChar( CP_UTF8, 0, data, size, ret, len );
    return ret;
}

static WCHAR *decode_base64_utf16( const WCHAR *s )
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = wcslen( s ), n = 0;
    BYTE *out = xalloc( len + 4 );
    unsigned int acc = 0, bits = 0;

    for (; *s; s++)
    {
        const char *p;
        if (*s == '=' || *s > 127 || !(p = strchr( table, (char)*s ))) continue;
        acc = (acc << 6) | (p - table);
        bits += 6;
        if (bits >= 8) { bits -= 8; out[n++] = (acc >> bits) & 0xff; }
    }
    out[n] = out[n + 1] = 0;
    return (WCHAR *)out;
}

int __cdecl wmain( int argc, WCHAR *argv[] )
{
    int i;

    for (i = 1; i < argc; i++)
    {
        const WCHAR *opt = argv[i];

        if (opt[0] != '-' && opt[0] != '/') return run_script( join_args( argc, argv, i ) );
        opt++;
        if (!wcsicmp( opt, L"Command" ) || !wcsicmp( opt, L"c" ))
        {
            if (i + 1 < argc && !wcscmp( argv[i + 1], L"-" ))
                return run_stdin();
            return run_script( join_args( argc, argv, i + 1 ) );
        }
        if (!wcsicmp( opt, L"EncodedCommand" ) || !wcsicmp( opt, L"e" ) || !wcsicmp( opt, L"ec" ))
        {
            if (i + 1 >= argc) return 1;
            return run_script( decode_base64_utf16( argv[i + 1] ) );
        }
        if (!wcsicmp( opt, L"File" ) || !wcsicmp( opt, L"f" ))
        {
            HANDLE file;
            int j;
            if (i + 1 >= argc) return 1;
            file = CreateFileW( argv[i + 1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
            if (file == INVALID_HANDLE_VALUE)
            {
                error( L"The argument '%s' to the -File parameter does not exist.", argv[i + 1] );
                return 1;
            }
            {
                WCHAR *script = read_text_file( file );
                struct value *args = new_array();
                CloseHandle( file );
                for (j = i + 2; j < argc; j++) array_add( args, new_string( argv[j] ) );
                set_variable( L"args", args );
                return run_script( script );
            }
        }
        if ((!wcsicmp( opt, L"ExecutionPolicy" ) || !wcsicmp( opt, L"ep" ) || !wcsicmp( opt, L"ex" )) && i + 1 < argc)
        {
            process_policy = argv[++i];
            continue;
        }
        /* options with a value */
        if (!wcsicmp( opt, L"WindowStyle" ) ||
            !wcsicmp( opt, L"w" ) || !wcsicmp( opt, L"InputFormat" ) || !wcsicmp( opt, L"OutputFormat" ) ||
            !wcsicmp( opt, L"Version" ) || !wcsicmp( opt, L"ConfigurationName" ) || !wcsicmp( opt, L"WorkingDirectory" ))
        {
            i++;
            continue;
        }
        /* -NoProfile, -NonInteractive, -NoLogo, -Sta, -Mta, -NoExit... */
    }
    /* an interactive shell: read commands from standard input */
    return run_stdin();
}
