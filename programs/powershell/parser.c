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

/* syntax tree */

static struct node *new_node( enum node_type type )
{
    struct node *n = xalloc( sizeof(*n) );
    n->type = type;
    return n;
}

static void add_kid( struct node *n, struct node *kid )
{
    if (!(n->count & (n->count + 1)))  /* the list grows at 1, 3, 7... */
    {
        struct node **kids = xalloc( (n->count + 1) * 2 * sizeof(*kids) );
        if (n->count) memcpy( kids, n->kids, n->count * sizeof(*kids) );
        n->kids = kids;
    }
    n->kids[n->count++] = kid;
}

/* parser */

BOOL is_dash( WCHAR c ) { return c == '-' || (c >= 0x2013 && c <= 0x2015); }
static BOOL is_double_quote( WCHAR c ) { return c == '"' || (c >= 0x201c && c <= 0x201e); }
static BOOL is_single_quote( WCHAR c ) { return c == '\'' || (c >= 0x2018 && c <= 0x201b); }
static BOOL is_quote( WCHAR c ) { return is_double_quote( c ) || is_single_quote( c ); }
static BOOL is_blank( WCHAR c ) { return c == ' ' || c == '\t' || c == '\f' || c == '\v' || c == 0xa0; }
static BOOL is_newline( WCHAR c ) { return c == '\n' || c == '\r'; }

static void skip_space( struct parser *ps, BOOL newlines )
{
    for (;;)
    {
        while (is_blank( *ps->p ) || (newlines && is_newline( *ps->p ))) ps->p++;
        if (*ps->p == '`' && is_newline( ps->p[1] ))  /* line continuation */
        {
            ps->p += ps->p[1] == '\r' && ps->p[2] == '\n' ? 3 : 2;
            continue;
        }
        if (*ps->p == '#')
        {
            while (*ps->p && !is_newline( *ps->p )) ps->p++;
            continue;
        }
        if (ps->p[0] == '<' && ps->p[1] == '#')
        {
            const WCHAR *end = wcsstr( ps->p, L"#>" );
            if (!end) ps->incomplete = TRUE;
            ps->p = end ? end + 2 : ps->p + wcslen( ps->p );
            continue;
        }
        break;
    }
}

static void DECLSPEC_NORETURN parse_error( struct parser *ps, const WCHAR *id, const WCHAR *message )
{
    struct node *node = new_node( N_LITERAL );
    const WCHAR *end = ps->p;

    if (!*ps->p) ps->incomplete = TRUE;
    while (*end && !iswspace( *end ) && end < ps->p + 20) end++;
    node->source = ps->source;
    node->start = ps->p;
    node->end = end;
    ctx.node = node;
    ctx.call = NULL;
    unwinding.error = new_error( new_exception( L"System.Management.Automation.ParseException", message, NULL ),
                                 L"ParserError", id, null );
    unwinding.terminating = TRUE;
    raise_flow( FLOW_ERROR );
}

void DECLSPEC_NORETURN syntax_error( struct parser *ps, const WCHAR *fmt, ... )
{
    va_list args;
    WCHAR *message;

    va_start( args, fmt );
    message = vformat( fmt, args );
    va_end( args );
    parse_error( ps, L"ParseError", message );
}

static void DECLSPEC_NORETURN syntax_error_id( struct parser *ps, const WCHAR *id, const WCHAR *message )
{
    parse_error( ps, id, message );
}

static void expect( struct parser *ps, WCHAR c, const WCHAR *after )
{
    if (*ps->p != c) syntax_error( ps, L"Missing closing '%c' in %s.", c, after );
    ps->p++;
}

WCHAR *current_token( struct parser *ps )
{
    const WCHAR *end = ps->p;
    if (!*end) return xstrdup( L"end of input" );
    while (*end && !iswspace( *end ) && !wcschr( L"(){};,|", *end )) end++;
    return xstrndup( ps->p, max( end - ps->p, 1 ) );
}

static struct node *start_node( struct parser *ps, enum node_type type )
{
    struct node *n = new_node( type );
    n->source = ps->source;
    n->start = n->end = ps->p;
    return n;
}

static struct node *end_node( struct parser *ps, struct node *n )
{
    n->end = ps->p;
    while (n->end > n->start && iswspace( n->end[-1] )) n->end--;
    return n;
}

struct node *literal( struct value *v )
{
    struct node *n = new_node( N_LITERAL );
    n->value = v;
    return n;
}

static struct node *parse_statements( struct parser *ps, WCHAR end );
static struct node *parse_statement( struct parser *ps );
static struct node *parse_pipeline( struct parser *ps );
static struct node *parse_expression( struct parser *ps );
static struct node *parse_unary( struct parser *ps );
static struct node *parse_primary( struct parser *ps );
static struct node *parse_argument( struct parser *ps );

/* the name behind a '$' */
static WCHAR *parse_variable_name( struct parser *ps )
{
    const WCHAR *start;
    if (*ps->p == '{')
    {
        const WCHAR *end = wcschr( ps->p, '}' );
        WCHAR *ret;
        if (!end) { ps->p += wcslen( ps->p ); syntax_error( ps, L"Missing closing '}' in the variable reference." ); }
        ret = xstrndup( ps->p + 1, end - ps->p - 1 );
        ps->p = end + 1;
        return ret;
    }
    start = ps->p;
    if (*ps->p == '?' || *ps->p == '^' || *ps->p == '$') return xstrndup( ps->p++, 1 );
    while (is_name_char( *ps->p ) || *ps->p == '?') ps->p++;
    if (*ps->p == ':' && (is_name_char( ps->p[1] ) || ps->p[1] == '?'))
        for (ps->p++; is_name_char( *ps->p ) || *ps->p == '?'; ps->p++) ;
    return xstrndup( start, ps->p - start );
}

static BOOL starts_variable( const WCHAR *p )
{
    return p[0] == '$' && (is_name_char( p[1] ) || p[1] == '{' || p[1] == '?' || p[1] == '^' || p[1] == '$' ||
                           (p[1] == ':' && is_name_char( p[2] )));
}

static struct node *parse_variable( struct parser *ps )
{
    struct node *n = start_node( ps, N_VARIABLE );
    ps->p++;
    if (*ps->p == ':') ps->p++;
    n->name = parse_variable_name( ps );
    return end_node( ps, n );
}

static struct node *parse_subexpression( struct parser *ps, BOOL array )
{
    struct node *n = start_node( ps, N_SUBEXPR );
    ps->p += 2;
    n->flag = array;
    add_kid( n, parse_statements( ps, ')' ) );
    expect( ps, ')', L"subexpression" );
    return end_node( ps, n );
}

/* adds the character a backquote escapes */
static void parse_escape( struct parser *ps, struct text *t )
{
    WCHAR c = *++ps->p;
    if (!c) { text_char( t, '`' ); return; }
    ps->p++;
    switch (c)
    {
    case 'n': text_char( t, '\n' ); break;
    case 'r': text_char( t, '\r' ); break;
    case 't': text_char( t, '\t' ); break;
    case 'a': text_char( t, '\a' ); break;
    case 'b': text_char( t, '\b' ); break;
    case 'f': text_char( t, '\f' ); break;
    case 'v': text_char( t, '\v' ); break;
    case '0': text_char( t, 0 ); break;
    case '\r': if (*ps->p == '\n') ps->p++; text_char( t, '\n' ); break;
    default: text_char( t, c ); break;
    }
}

static void add_text_piece( struct node *n, struct text *t )
{
    if (!t->len) return;
    add_kid( n, literal( new_string_len( t->s, t->len ) ) );
    memset( t, 0, sizeof(*t) );
}

/* a string in quotes or a here-string */
static struct node *parse_string( struct parser *ps )
{
    struct node *n = start_node( ps, N_EXPANDABLE );
    BOOL here = *ps->p == '@', expand;
    struct text t = { NULL };

    if (here) ps->p++;
    expand = is_double_quote( *ps->p++ );
    if (here)
    {
        while (is_blank( *ps->p )) ps->p++;
        if (*ps->p == '\r') ps->p++;
        if (*ps->p != '\n')
            syntax_error( ps, L"No characters are allowed after a here-string header but before the end of the line." );
        ps->p++;
    }
    for (;;)
    {
        WCHAR c = *ps->p;
        if (!c)
        {
            ps->p = n->start;
            ps->incomplete = TRUE;
            syntax_error( ps, L"The string is missing the terminator: %s.", here ? expand ? L"\"@" : L"'@" : expand ?
                          L"\"" : L"'" );
        }
        if (here)
        {
            const WCHAR *q = ps->p + (c == '\r' && ps->p[1] == '\n');
            if (*q == '\n' && (expand ? is_double_quote( q[1] ) : is_single_quote( q[1] )) && q[2] == '@')
            {
                ps->p = q + 3;
                break;
            }
            if (ps->p[-1] == '\n' && !t.len && !n->count &&
                (expand ? is_double_quote( c ) : is_single_quote( c )) && ps->p[1] == '@')  /* an empty one */
            {
                ps->p += 2;
                break;
            }
        }
        else if (expand ? is_double_quote( c ) : is_single_quote( c ))
        {
            ps->p++;
            if (expand ? !is_double_quote( *ps->p ) : !is_single_quote( *ps->p )) break;
        }
        if (expand && c == '`') parse_escape( ps, &t );
        else if (expand && c == '$' && ps->p[1] == '(')
        {
            add_text_piece( n, &t );
            add_kid( n, parse_subexpression( ps, FALSE ) );
        }
        else if (expand && starts_variable( ps->p ))
        {
            add_text_piece( n, &t );
            add_kid( n, parse_variable( ps ) );
        }
        else { text_char( &t, *ps->p ); ps->p++; }
    }
    if (!n->count)
    {
        n->type = N_LITERAL;
        n->value = new_string_len( text_get( &t ), t.len );
    }
    else add_text_piece( n, &t );
    return end_node( ps, n );
}

static void parse_call_arguments( struct parser *ps, struct node *call )
{
    BOOL no_comma = ps->no_comma;

    ps->p++;
    ps->no_comma = TRUE;
    skip_space( ps, TRUE );
    while (*ps->p != ')')
    {
        if (!*ps->p) syntax_error( ps, L"Missing ')' in method call." );
        add_kid( call, parse_expression( ps ) );
        skip_space( ps, TRUE );
        if (*ps->p == ',') { ps->p++; skip_space( ps, TRUE ); }
        else if (*ps->p != ')') syntax_error( ps, L"Missing ')' in method call." );
    }
    ps->p++;
    ps->no_comma = no_comma;
}

static BOOL is_assignable( struct node *n )
{
    unsigned int i;
    if (n->type == N_ARRAY)
    {
        for (i = 0; i < n->count; i++) if (!is_assignable( n->kids[i] )) return FALSE;
        return TRUE;
    }
    if (n->type == N_CAST) return is_assignable( n->kids[0] );
    /* N_CALL: $x.Item( 'key' ) = value sets a parameterized property */
    return n->type == N_VARIABLE || n->type == N_MEMBER || n->type == N_INDEX || n->type == N_CALL;
}

static struct node *parse_postfix( struct parser *ps, struct node *n )
{
    for (;;)
    {
        BOOL is_static = ps->p[0] == ':' && ps->p[1] == ':';
        const WCHAR *q = ps->p + (is_static ? 2 : 1);

        if (*ps->p == '.' && is_newline( *q ))  /* the member's name may be on the next line */
        {
            const WCHAR *next = q;
            while (iswspace( *next )) next++;
            if (is_name_char( *next ) && !iswdigit( *next )) q = next;
        }
        if (is_static || (*ps->p == '.' && (is_name_char( *q ) || *q == '$' || is_quote( *q ) || *q == '(')))
        {
            struct node *member = start_node( ps, N_MEMBER ), *name = NULL;
            member->start = n->start;
            member->flag = is_static;
            ps->p = q;
            if (is_name_char( *ps->p ))
            {
                while (is_name_char( *ps->p )) ps->p++;
                member->name = xstrndup( q, ps->p - q );
            }
            else if (*q == '$') name = parse_variable( ps );
            else if (is_quote( *q )) name = parse_string( ps );
            else if (*q == '(') name = parse_primary( ps );
            else syntax_error( ps, L"Missing property name after reference operator." );
            add_kid( member, n );
            add_kid( member, name );
            if (*ps->p == '(')
            {
                member->type = N_CALL;
                parse_call_arguments( ps, member );
            }
            else if (*ps->p == '{' && member->name)  /* .Where{ ... } */
            {
                member->type = N_CALL;
                add_kid( member, parse_primary( ps ) );
            }
            n = end_node( ps, member );
            continue;
        }
        if (*ps->p == '[')
        {
            struct node *index = start_node( ps, N_INDEX );
            BOOL no_comma = ps->no_comma;
            index->start = n->start;
            ps->p++;
            ps->no_comma = FALSE;
            add_kid( index, n );
            skip_space( ps, TRUE );
            add_kid( index, parse_expression( ps ) );
            skip_space( ps, TRUE );
            expect( ps, ']', L"array index expression" );
            ps->no_comma = no_comma;
            n = end_node( ps, index );
            continue;
        }
        if (((ps->p[0] == '+' && ps->p[1] == '+') || (ps->p[0] == '-' && ps->p[1] == '-')) && is_assignable( n ))
        {
            struct node *inc = start_node( ps, N_INCREMENT );
            inc->start = n->start;
            inc->name = xstrndup( ps->p, 2 );
            inc->flag = TRUE;
            ps->p += 2;
            add_kid( inc, n );
            return end_node( ps, inc );
        }
        return n;
    }
}

/* the name between [ and ] */
static WCHAR *parse_type_name( struct parser *ps )
{
    const WCHAR *start = ++ps->p;
    int depth = 1;
    for (; *ps->p; ps->p++)
    {
        if (*ps->p == '[') depth++;
        else if (*ps->p == ']') { if (!--depth) break; }
        else if (!is_name_char( *ps->p ) && !wcschr( L".,+` :=*", *ps->p ))
            syntax_error( ps, L"Missing ] at end of type token." );
    }
    if (!*ps->p) syntax_error( ps, L"Missing ] at end of type token." );
    return trimmed( start, ps->p++ );
}

static struct node *parse_hash( struct parser *ps )
{
    struct node *n = start_node( ps, N_HASH );
    BOOL no_comma = ps->no_comma;

    ps->p += 2;
    ps->no_comma = FALSE;
    for (;;)
    {
        struct node *key;
        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
        if (*ps->p == '}') break;
        if (!*ps->p) syntax_error( ps, L"The hash literal was incomplete." );
        if (is_name_char( *ps->p ) && !iswdigit( *ps->p ))
        {
            const WCHAR *start = ps->p;
            while (is_name_char( *ps->p ) || *ps->p == '-' || *ps->p == '.') ps->p++;
            key = literal( new_string_len( start, ps->p - start ) );
        }
        else key = parse_unary( ps );
        add_kid( n, key );
        skip_space( ps, TRUE );
        if (*ps->p != '=') syntax_error( ps, L"Missing '=' operator after key in hash literal." );
        ps->p++;
        skip_space( ps, TRUE );
        add_kid( n, parse_statement( ps ) );
        skip_space( ps, FALSE );
        if (*ps->p && *ps->p != ';' && *ps->p != '}' && !is_newline( *ps->p ))
            syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
    }
    ps->p++;
    ps->no_comma = no_comma;
    return end_node( ps, n );
}

static struct node *parse_primary( struct parser *ps )
{
    struct node *n;
    WCHAR c = *ps->p;
    const WCHAR *end;

    if (is_quote( c ) || (c == '@' && is_quote( ps->p[1] ))) return parse_postfix( ps, parse_string( ps ) );
    if (c == '$' && ps->p[1] == '(') return parse_postfix( ps, parse_subexpression( ps, FALSE ) );
    if (c == '@' && ps->p[1] == '(') return parse_postfix( ps, parse_subexpression( ps, TRUE ) );
    if (c == '@' && ps->p[1] == '{') return parse_postfix( ps, parse_hash( ps ) );
    if (starts_variable( ps->p )) return parse_postfix( ps, parse_variable( ps ) );
    if (c == '(')
    {
        BOOL no_comma = ps->no_comma;
        n = start_node( ps, N_PAREN );
        ps->p++;
        ps->no_comma = FALSE;
        skip_space( ps, TRUE );
        add_kid( n, parse_statement( ps ) );
        skip_space( ps, TRUE );
        expect( ps, ')', L"expression" );
        ps->no_comma = no_comma;
        return parse_postfix( ps, end_node( ps, n ) );
    }
    if (c == '{')
    {
        BOOL no_comma = ps->no_comma;
        ps->p++;
        ps->no_comma = FALSE;
        n = parse_script_block( ps, '}' );
        expect( ps, '}', L"statement block" );
        ps->no_comma = no_comma;
        return parse_postfix( ps, n );
    }
    if (iswdigit( c ) || (c == '.' && iswdigit( ps->p[1] )))
    {
        struct value *v;
        n = start_node( ps, N_LITERAL );
        v = parse_number( ps->p, &end );
        if (!v) syntax_error( ps, L"The numeric constant %s is not valid.", current_token( ps ) );
        n->value = v;
        n->name = xstrndup( ps->p, end - ps->p );
        ps->p = end;
        return parse_postfix( ps, end_node( ps, n ) );
    }
    if (c == '[')
    {
        WCHAR next;
        BOOL space;
        n = start_node( ps, N_TYPE );
        n->name = parse_type_name( ps );
        end_node( ps, n );
        if (ps->p[0] == ':' && ps->p[1] == ':') return parse_postfix( ps, n );
        end = ps->p;
        while (is_blank( *end )) end++;
        space = end > ps->p;
        next = *end;
        /* followed by an operand it is a cast */
        if (is_quote( next ) || next == '$' || next == '@' || next == '(' || iswdigit( next ) || next == '!' ||
            (next == '[' && (!space || end[1] != ']')) || (next == '{' && !space) || (next == '+' && !space) ||
            (is_dash( next ) && (iswdigit( end[1] ) || ((end[1] == '$' || end[1] == '(') && !space) ||
                                 starts_with( end + 1, L"join " ) || starts_with( end + 1, L"not " ))))
        {
            n->type = N_CAST;
            ps->p = end;
            add_kid( n, parse_unary( ps ) );
            return end_node( ps, n );
        }
        return parse_postfix( ps, n );
    }
    syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
}

/* operators */

static const struct { const WCHAR *name; int level; BOOL has_case; } operators[] =
{
    { L"and", 1 }, { L"or", 1 }, { L"xor", 1 }, { L"band", 2 }, { L"bor", 2 }, { L"bxor", 2 },
    { L"eq", 3, TRUE }, { L"ne", 3, TRUE }, { L"gt", 3, TRUE }, { L"ge", 3, TRUE }, { L"lt", 3, TRUE },
    { L"le", 3, TRUE }, { L"like", 3, TRUE }, { L"notlike", 3, TRUE }, { L"match", 3, TRUE }, { L"notmatch", 3, TRUE },
    { L"contains", 3, TRUE }, { L"notcontains", 3, TRUE }, { L"in", 3, TRUE }, { L"notin", 3, TRUE },
    { L"replace", 3, TRUE }, { L"split", 3, TRUE }, { L"join", 3 }, { L"is", 3 }, { L"isnot", 3 }, { L"as", 3 },
    { L"shl", 3 }, { L"shr", 3 }, { L"f", 6 }, { L"not", 8 }, { L"bnot", 8 },
};

/* the operator with a dash at the parser's position, or -1; *len is its length */
static int peek_operator( struct parser *ps, int *len, BOOL *case_sensitive )
{
    const WCHAR *start = ps->p + 1, *end = start;
    unsigned int i, skip;

    if (!is_dash( *ps->p ) || !iswalpha( *start )) return -1;
    while (is_name_char( *end )) end++;
    *len = end - ps->p;
    for (skip = 0; skip < 2; skip++)
        for (i = 0; i < ARRAY_SIZE(operators); i++)
        {
            if (skip && (!operators[i].has_case || !wcschr( L"icIC", *start ))) continue;
            if (wcslen( operators[i].name ) != end - start - skip) continue;
            if (wcsnicmp( start + skip, operators[i].name, end - start - skip )) continue;
            *case_sensitive = skip && lower( *start ) == 'c';
            return i;
        }
    return -1;
}

static struct node *binary_node( struct parser *ps, enum op op, struct node *left )
{
    struct node *b = start_node( ps, N_BINARY );
    b->start = left->start;
    b->op = op;
    add_kid( b, left );
    return b;
}

static struct node *unary_node( struct parser *ps, const WCHAR *name, int len )
{
    struct node *n = start_node( ps, N_UNARY );
    n->name = xstrdup( name );
    ps->p += len;
    skip_space( ps, FALSE );
    add_kid( n, parse_unary( ps ) );
    return end_node( ps, n );
}

static struct node *parse_unary( struct parser *ps )
{
    BOOL case_sensitive;
    struct node *n;
    int op, len;

    if (*ps->p == '!') return unary_node( ps, L"not", 1 );
    if (*ps->p == ',' && !ps->no_comma)
    {
        n = start_node( ps, N_ARRAY );
        ps->p++;
        skip_space( ps, TRUE );
        add_kid( n, parse_unary( ps ) );
        return end_node( ps, n );
    }
    if ((ps->p[0] == '+' && ps->p[1] == '+') || (ps->p[0] == '-' && ps->p[1] == '-'))
    {
        n = start_node( ps, N_INCREMENT );
        n->name = xstrndup( ps->p, 2 );
        ps->p += 2;
        skip_space( ps, FALSE );
        add_kid( n, parse_unary( ps ) );
        if (!is_assignable( n->kids[0] ))
            syntax_error( ps, L"The '%s' operator works only on variables or on properties.", n->name );
        return end_node( ps, n );
    }
    if ((op = peek_operator( ps, &len, &case_sensitive )) >= 0)
    {
        if (op == OP_NOT) return unary_node( ps, L"not", len );
        if (op == OP_BNOT) return unary_node( ps, L"bnot", len );
        if (op == OP_JOIN) return unary_node( ps, L"join", len );
        if (op == OP_SPLIT) return unary_node( ps, L"split", len );
    }
    if (is_dash( *ps->p ) && !iswalpha( ps->p[1] ))
    {
        if (iswdigit( ps->p[1] ))
        {
            const WCHAR *start = ps->p++;
            n = parse_primary( ps );
            if (n->type == N_LITERAL)
            {
                struct value *v = n->value;
                n->start = start;
                n->name = format( L"-%s", n->name );
                n->value = v->type == V_DOUBLE ? new_double( -v->d ) : new_number( -v->i, v->kind );
                n->value->kind = v->kind;
                return n;
            }
            ps->p = start;
        }
        return unary_node( ps, L"-", 1 );
    }
    if (*ps->p == '+') return unary_node( ps, L"+", 1 );
    return parse_primary( ps );
}

static struct node *parse_comma_list( struct parser *ps )
{
    struct node *first = parse_unary( ps ), *array;
    const WCHAR *save = ps->p;

    skip_space( ps, FALSE );
    if (*ps->p != ',' || ps->no_comma) { ps->p = save; return first; }
    array = start_node( ps, N_ARRAY );
    array->start = first->start;
    add_kid( array, first );
    while (*ps->p == ',')
    {
        ps->p++;
        skip_space( ps, TRUE );
        add_kid( array, parse_unary( ps ) );
        save = ps->p;
        skip_space( ps, FALSE );
    }
    ps->p = save;
    return end_node( ps, array );
}

/* levels: 1 -and -or -xor, 2 -band -bor -bxor, 3 comparisons, 4 + -, 5 * / %, 6 -f, 7 .. */
static struct node *parse_binary( struct parser *ps, int level )
{
    struct node *n, *b;

    if (level > 7) return parse_comma_list( ps );
    n = parse_binary( ps, level + 1 );
    for (;;)
    {
        const WCHAR *save = ps->p;
        BOOL case_sensitive = FALSE;
        int op = -1, len = 1, found = 0;
        WCHAR c, next;

        skip_space( ps, FALSE );
        c = *ps->p;
        next = c ? ps->p[1] : 0;
        if (level == 7) { if (c == '.' && next == '.') { op = OP_RANGE; len = 2; } }
        else if (level == 5)
        {
            if (next != '=') op = c == '*' ? OP_MUL : c == '/' ? OP_DIV : c == '%' ? OP_MOD : -1;
        }
        else if (level == 4)
        {
            if (next != '=' && !(c == next))
                op = c == '+' ? OP_ADD : is_dash( c ) && !iswalpha( next ) && next != '_' ? OP_SUB : -1;
        }
        else
        {
            found = peek_operator( ps, &len, &case_sensitive );
            if (found >= 0 && operators[found].level == level) op = found;
        }
        if (op < 0) { ps->p = save; return n; }
        b = binary_node( ps, op, n );
        b->flag = case_sensitive;
        ps->p += len;
        skip_space( ps, TRUE );
        add_kid( b, parse_binary( ps, level + 1 ) );
        n = end_node( ps, b );
    }
}

static struct node *parse_expression( struct parser *ps ) { return parse_binary( ps, 1 ); }

static BOOL ends_word( WCHAR c )
{
    return !c || is_blank( c ) || is_newline( c ) || wcschr( L"|;&(){},<>", c );
}

static BOOL at_command_end( struct parser *ps )
{
    WCHAR c = *ps->p;
    return !c || c == '|' || c == ';' || c == ')' || c == '}' || is_newline( c );
}

/* a word of a command: text that may hold quotes, variables and $(...) */
static struct node *parse_word( struct parser *ps )
{
    struct node *n = start_node( ps, N_EXPANDABLE );
    struct text t = { NULL };
    const WCHAR *end;
    BOOL plain = TRUE;

    while (!ends_word( *ps->p ))
    {
        if (*ps->p == '`' && !is_newline( ps->p[1] )) { plain = FALSE; parse_escape( ps, &t ); continue; }
        if (*ps->p == '`') break;
        if (is_quote( *ps->p ))
        {
            struct node *s = parse_string( ps );
            unsigned int i;
            plain = FALSE;
            if (s->type == N_LITERAL) { text_add_len( &t, s->value->s, s->value->len ); continue; }
            add_text_piece( n, &t );
            for (i = 0; i < s->count; i++) add_kid( n, s->kids[i] );
            continue;
        }
        if (*ps->p == '$' && ps->p[1] == '(')
        {
            add_text_piece( n, &t );
            add_kid( n, parse_subexpression( ps, FALSE ) );
            continue;
        }
        if (starts_variable( ps->p ))
        {
            add_text_piece( n, &t );
            add_kid( n, parse_variable( ps ) );
            continue;
        }
        text_char( &t, *ps->p++ );
    }
    if (n->count) { add_text_piece( n, &t ); return end_node( ps, n ); }
    n->type = N_LITERAL;
    n->value = NULL;
    n->name = text_get( &t );
    if (plain && (iswdigit( n->name[0] ) || ((n->name[0] == '-' || n->name[0] == '+' || n->name[0] == '.') && n->name[1])))
    {
        n->value = parse_number( n->name, &end );
        if (n->value && *end) n->value = NULL;
    }
    if (!n->value) n->value = new_string_len( n->name, t.len );
    return end_node( ps, n );
}

static struct node *parse_one_argument( struct parser *ps )
{
    WCHAR c = *ps->p;
    const WCHAR *start = ps->p;

    if (is_quote( c ))
    {
        struct node *n = parse_string( ps );
        if (ends_word( *ps->p ) || *ps->p == '.' || *ps->p == '[') return parse_postfix( ps, n );
        ps->p = start;
        return parse_word( ps );
    }
    if (c == '(' || c == '{' || (c == '@' && (ps->p[1] == '(' || ps->p[1] == '{' || is_quote( ps->p[1] ))))
        return parse_primary( ps );
    if (starts_variable( ps->p ) || (c == '$' && ps->p[1] == '('))
    {
        struct node *n = c == '$' && ps->p[1] == '(' ? parse_subexpression( ps, FALSE ) : parse_variable( ps );
        if (ends_word( *ps->p ) || (*ps->p == '.' && (is_name_char( ps->p[1] ) || ps->p[1] == '$' || ps->p[1] == '(')) ||
            *ps->p == '[' || (*ps->p == ':' && ps->p[1] == ':') || (ps->p[0] == '+' && ps->p[1] == '+'))
            return parse_postfix( ps, n );
        ps->p = start;
    }
    return parse_word( ps );
}

/* a command's argument: a word or a value, or a comma list of them */
static struct node *parse_argument( struct parser *ps )
{
    struct node *first, *array;
    const WCHAR *save;

    if (*ps->p == ',') return parse_unary( ps );
    first = parse_one_argument( ps );
    save = ps->p;
    skip_space( ps, FALSE );
    if (*ps->p != ',') { ps->p = save; return first; }
    array = start_node( ps, N_ARRAY );
    array->start = first->start;
    add_kid( array, first );
    while (*ps->p == ',')
    {
        ps->p++;
        skip_space( ps, TRUE );
        if (at_command_end( ps )) syntax_error( ps, L"Missing argument in parameter list." );
        add_kid( array, parse_one_argument( ps ) );
        save = ps->p;
        skip_space( ps, FALSE );
    }
    ps->p = save;
    return end_node( ps, array );
}

/* a redirection at the parser's position; FALSE if there is none */
static BOOL parse_redirection( struct parser *ps, struct node *cmd )
{
    struct redirection *r, **last;
    WCHAR from = '1';
    const WCHAR *p = ps->p;

    if (((*p >= '1' && *p <= '6') || *p == '*') && p[1] == '>') from = *p++;
    if (*p == '<') syntax_error( ps, L"The '<' operator is reserved for future use." );
    if (*p != '>') return FALSE;
    r = xalloc( sizeof(*r) );
    r->from = from;
    if (p[1] == '>') { r->append = TRUE; p++; }
    p++;
    ps->p = p;
    if (p[0] == '&' && (p[1] == '1' || p[1] == '2'))
    {
        r->merge = TRUE;
        ps->p += 2;
    }
    else
    {
        skip_space( ps, FALSE );
        if (at_command_end( ps )) syntax_error( ps, L"Missing file specification after redirection operator." );
        r->target = parse_one_argument( ps );
    }
    for (last = &cmd->redirections; *last; last = &(*last)->next) ;
    *last = r;
    return TRUE;
}

/* whether the pipeline element at the parser's position is a command (a name) rather than an expression */
static BOOL starts_command( struct parser *ps )
{
    const WCHAR *end;
    WCHAR c = *ps->p;

    if (c == '&') return TRUE;
    if (c == '.')
    {
        if (is_blank( ps->p[1] ) || is_quote( ps->p[1] ) || ps->p[1] == '$' || ps->p[1] == '{' || ps->p[1] == '(')
            return TRUE;
        return !iswdigit( ps->p[1] );
    }
    if (iswdigit( c ))  /* a name such as 7z */
    {
        if (!parse_number( ps->p, &end )) return TRUE;
        return is_name_char( *end ) || (*end == '.' && iswalpha( end[1] ) && !wcsnicmp( end, L".exe", 4 ));
    }
    if (is_dash( c )) return FALSE;
    return !ends_word( c ) && !is_quote( c ) && !wcschr( L"$@[+!,#", c );
}

static struct node *parse_command( struct parser *ps )
{
    struct node *cmd = start_node( ps, N_COMMAND ), *arg;

    if ((*ps->p == '&' || (*ps->p == '.' && (is_blank( ps->p[1] ) || wcschr( L"\"'${(", ps->p[1] )))))
    {
        cmd->flag = *ps->p == '.';      /* runs in the caller's scope */
        ps->p++;
        skip_space( ps, FALSE );
        if (at_command_end( ps ))
            syntax_error( ps, L"Missing expression after '%c' in pipeline element.", cmd->flag ? '.' : '&' );
        add_kid( cmd, parse_one_argument( ps ) );
        cmd->op = 1;                    /* called with an operator: the name may be a value */
    }
    else add_kid( cmd, parse_word( ps ) );

    for (;;)
    {
        end_node( ps, cmd );
        skip_space( ps, FALSE );
        if (at_command_end( ps )) break;
        if (parse_redirection( ps, cmd )) continue;
        if (*ps->p == '&') syntax_error( ps, L"The ampersand (&) character is not allowed." );
        if (*ps->p == '@' && is_name_char( ps->p[1] ))
        {
            arg = start_node( ps, N_SPLAT );
            ps->p++;
            arg->name = parse_variable_name( ps );
            add_kid( cmd, end_node( ps, arg ) );
            continue;
        }
        if (!wcsncmp( ps->p, L"--%", 3 ) && ends_word( ps->p[3] ))  /* the rest of the line as it is */
        {
            const WCHAR *start;
            arg = start_node( ps, N_PARAM );
            for (ps->p += 3; is_blank( *ps->p ); ps->p++) ;
            for (start = ps->p; *ps->p && !is_newline( *ps->p ) && *ps->p != '|'; ps->p++) ;
            arg->flag = TRUE;
            arg->name = trimmed( start, ps->p );
            add_kid( cmd, arg );
            continue;
        }
        if (is_dash( *ps->p ) && (iswalpha( ps->p[1] ) || ps->p[1] == '_' || ps->p[1] == '?'))
        {
            const WCHAR *start = ps->p;
            arg = start_node( ps, N_PARAM );
            for (ps->p++; !ends_word( *ps->p ) && *ps->p != ':' && !is_quote( *ps->p ) && *ps->p != '$' &&
                 *ps->p != '`'; ps->p++) ;
            if (ends_word( *ps->p ) || *ps->p == ':')
            {
                arg->name = xstrndup( start + 1, ps->p - start - 1 );
                if (*ps->p == ':')  /* -Force:$false */
                {
                    ps->p++;
                    end_node( ps, arg );
                    skip_space( ps, FALSE );
                    if (!at_command_end( ps )) add_kid( arg, parse_argument( ps ) );
                }
                else end_node( ps, arg );
                add_kid( cmd, arg );
                continue;
            }
            ps->p = start;
        }
        add_kid( cmd, parse_argument( ps ) );
    }
    return cmd;
}

/* first: an expression that is parsed already, or NULL */
static struct node *parse_pipeline_from( struct parser *ps, struct node *first )
{
    struct node *pipe = start_node( ps, N_PIPELINE );

    if (first) pipe->start = first->start;
    for (;;)
    {
        skip_space( ps, FALSE );
        if (!first && at_command_end( ps ))
        {
            if (pipe->count) syntax_error( ps, L"An empty pipe element is not allowed." );
            syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
        }
        if (!first && starts_command( ps )) add_kid( pipe, parse_command( ps ) );
        else
        {
            struct node *e = first ? first : parse_expression( ps );
            if (pipe->count) syntax_error( ps, L"Expressions are only allowed as the first element of a pipeline." );
            skip_space( ps, FALSE );
            if (*ps->p == '>' || ((iswdigit( *ps->p ) || *ps->p == '*') && ps->p[1] == '>'))  /* a command that writes it */
            {
                struct node *cmd = start_node( ps, N_COMMAND );
                cmd->start = e->start;
                cmd->op = 2;
                add_kid( cmd, e );
                do skip_space( ps, FALSE ); while (parse_redirection( ps, cmd ));
                e = end_node( ps, cmd );
            }
            add_kid( pipe, e );
        }
        first = NULL;
        end_node( ps, pipe );
        skip_space( ps, FALSE );
        if (*ps->p != '|') return pipe;
        if (ps->p[1] == '|') syntax_error( ps, L"The token '||' is not a valid statement separator in this version." );
        ps->p++;
        skip_space( ps, TRUE );
    }
}

static struct node *parse_pipeline( struct parser *ps ) { return parse_pipeline_from( ps, NULL ); }

static BOOL peek_keyword( struct parser *ps, const WCHAR *word )
{
    size_t len = wcslen( word );
    return !wcsnicmp( ps->p, word, len ) && !is_name_char( ps->p[len] ) && ps->p[len] != '-' && ps->p[len] != '.' &&
           ps->p[len] != '\\' && ps->p[len] != ':';
}

static BOOL take_keyword( struct parser *ps, const WCHAR *word )
{
    if (!peek_keyword( ps, word )) return FALSE;
    ps->p += wcslen( word );
    skip_space( ps, FALSE );
    return TRUE;
}

static struct node *parse_block( struct parser *ps )
{
    struct node *n;
    skip_space( ps, TRUE );
    if (*ps->p != '{') syntax_error( ps, L"Missing statement block." );
    ps->p++;
    n = parse_statements( ps, '}' );
    expect( ps, '}', L"statement block" );
    return n;
}

static struct node *parse_condition( struct parser *ps, const WCHAR *keyword )
{
    struct node *n;
    skip_space( ps, TRUE );
    if (*ps->p != '(') syntax_error( ps, L"Missing '(' after '%s' in %s statement.", keyword, keyword );
    ps->p++;
    skip_space( ps, TRUE );
    n = parse_statement( ps );
    skip_space( ps, TRUE );
    if (*ps->p != ')') syntax_error( ps, L"Missing closing ')' after expression in '%s' statement.", keyword );
    ps->p++;
    return n;
}

/* an attribute of a parameter; ps->p is behind its '(' */
static void parse_attribute( struct parser *ps, const WCHAR *name, struct parameter *param, BOOL *advanced )
{
    BOOL no_comma = ps->no_comma;

    ps->no_comma = TRUE;
    if (one_of( name, L"Parameter|CmdletBinding" ) && advanced) *advanced = TRUE;
    for (;;)
    {
        skip_space( ps, TRUE );
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == ')') break;
        if (!*ps->p) syntax_error( ps, L"Missing closing ')' in attribute." );
        if (is_name_char( *ps->p ) && !iswdigit( *ps->p ))
        {
            const WCHAR *start = ps->p;
            struct node *value = NULL;
            WCHAR *key;
            BOOL on = TRUE;
            while (is_name_char( *ps->p )) ps->p++;
            key = xstrndup( start, ps->p - start );
            skip_space( ps, TRUE );
            if (*ps->p == '=')
            {
                ps->p++;
                skip_space( ps, TRUE );
                value = parse_expression( ps );
                if (value->type == N_VARIABLE) on = !same( value->name, L"false" );
                else if (value->type == N_LITERAL) on = to_bool( value->value );
            }
            if (!param || !one_of( name, L"Parameter" )) continue;
            if (same( key, L"Mandatory" )) param->mandatory = on;
            else if (same( key, L"ValueFromPipeline" )) param->by_value = on;
            else if (same( key, L"ValueFromPipelineByPropertyName" )) param->by_name = on;
            else if (same( key, L"ValueFromRemainingArguments" )) param->rest = on;
            else if (same( key, L"Position" ) && value && value->type == N_LITERAL)
                param->position = to_int( value->value );
        }
        else
        {
            struct node *value = parse_expression( ps );
            if (!param || value->type != N_LITERAL) continue;
            if (same( name, L"Alias" ))
                param->aliases = param->aliases ? format( L"%s|%s", param->aliases, to_string( value->value ) ) :
                    to_string( value->value );
            else if (same( name, L"ValidateSet" ))
            {
                if (!param->valid) param->valid = new_array();
                array_add( param->valid, value->value );
            }
        }
    }
    if (param && one_of( name, L"ValidateNotNullOrEmpty|ValidateNotNull" )) param->not_empty = TRUE;
    ps->p++;
    ps->no_comma = no_comma;
}

/* parameters up to the closing parenthesis */
static struct node *parse_parameters( struct parser *ps )
{
    struct node *params = start_node( ps, N_PARAMS );
    int positions = 0;
    unsigned int i;

    for (;;)
    {
        struct node *n;
        struct parameter *param = xalloc( sizeof(*param) );

        skip_space( ps, TRUE );
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == ')') break;
        if (!*ps->p) syntax_error( ps, L"Missing ')' in function parameter list." );
        n = start_node( ps, N_PARAMETER );
        n->param = param;
        param->position = -1;
        while (*ps->p == '[')
        {
            const WCHAR *start = ++ps->p;
            while (is_name_char( *ps->p ) || *ps->p == '.') ps->p++;
            if (*ps->p == '(')
            {
                WCHAR *name = xstrndup( start, ps->p - start );
                ps->p++;
                parse_attribute( ps, name, param, &params->flag );
                skip_space( ps, TRUE );
                expect( ps, ']', L"attribute" );
            }
            else
            {
                ps->p = start - 1;
                param->type = parse_type_name( ps );
                if (one_of( param->type,
                            L"switch|System.Management.Automation.SwitchParameter|Management.Automation.SwitchParameter" ))
                    param->is_switch = TRUE;
            }
            skip_space( ps, TRUE );
        }
        if (!starts_variable( ps->p )) syntax_error( ps, L"Missing variable name in parameter list." );
        ps->p++;
        param->name = n->name = parse_variable_name( ps );
        skip_space( ps, TRUE );
        if (*ps->p == '=')
        {
            BOOL no_comma = ps->no_comma;
            ps->p++;
            skip_space( ps, TRUE );
            ps->no_comma = TRUE;
            param->initial = parse_expression( ps );
            ps->no_comma = no_comma;
        }
        add_kid( params, end_node( ps, n ) );
        if (param->position >= 0) positions++;
    }
    /* without explicit positions the order of the parameters counts */
    if (!positions)
    {
        int next = 0;
        for (i = 0; i < params->count; i++)
            if (!params->kids[i]->param->is_switch) params->kids[i]->param->position = next++;
    }
    return params;
}

/* the inside of a script block, a function or a script: param(...), then begin, process and end blocks or statements */
struct node *parse_script_block( struct parser *ps, WCHAR end )
{
    struct node *n = start_node( ps, N_BLOCK ), *params = NULL, *parts[3] = { NULL };
    const WCHAR *save;
    BOOL advanced = FALSE, found = FALSE;
    int i;

    skip_space( ps, TRUE );
    save = ps->p;
    while (*ps->p == '[')  /* [CmdletBinding()] */
    {
        const WCHAR *start = ++ps->p;
        while (is_name_char( *ps->p ) || *ps->p == '.') ps->p++;
        if (*ps->p != '(') break;
        ps->p++;
        parse_attribute( ps, xstrndup( start, ps->p - start - 1 ), NULL, &advanced );
        skip_space( ps, TRUE );
        if (*ps->p != ']') break;
        ps->p++;
        skip_space( ps, TRUE );
    }
    if (peek_keyword( ps, L"param" ) && (take_keyword( ps, L"param" ), skip_space( ps, TRUE ), *ps->p == '('))
    {
        ps->p++;
        params = parse_parameters( ps );
        params->flag |= advanced;
        expect( ps, ')', L"function parameter list" );
        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
    }
    else ps->p = save;

    for (;;)
    {
        static const WCHAR *const names[] = { L"begin", L"process", L"end" };
        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
        save = ps->p;
        for (i = 0; i < 3; i++)
        {
            if (!take_keyword( ps, names[i] )) continue;
            skip_space( ps, TRUE );
            if (*ps->p == '{') break;
            ps->p = save;
        }
        if (i == 3) break;
        found = TRUE;
        parts[i] = parse_block( ps );
    }
    if (!found) parts[2] = parse_statements( ps, end );
    else if (*ps->p && *ps->p != end)
        syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
    add_kid( n, params );
    for (i = 0; i < 3; i++) add_kid( n, parts[i] );
    n->end = ps->p;
    return n;
}

static struct node *parse_function( struct parser *ps, struct node *n, BOOL filter )
{
    const WCHAR *start = ps->p;
    struct node *params = NULL, *body;

    while (!ends_word( *ps->p )) ps->p++;
    n->name = xstrndup( start, ps->p - start );
    if (!*n->name) syntax_error( ps, L"Missing name after function keyword." );
    skip_space( ps, TRUE );
    if (*ps->p == '(')
    {
        ps->p++;
        params = parse_parameters( ps );
        expect( ps, ')', L"function parameter list" );
        skip_space( ps, TRUE );
    }
    if (*ps->p != '{') syntax_error( ps, L"Missing function body in function declaration." );
    ps->p++;
    body = parse_script_block( ps, '}' );
    expect( ps, '}', L"statement block" );
    if (params) body->kids[0] = params;
    if (filter) { body->kids[2] = body->kids[3]; body->kids[3] = NULL; }
    add_kid( n, body );
    return end_node( ps, n );
}

static struct node *parse_switch( struct parser *ps, struct node *n )
{
    skip_space( ps, TRUE );
    while (is_dash( *ps->p ))
    {
        const WCHAR *start = ++ps->p;
        WCHAR *option;
        while (is_name_char( *ps->p )) ps->p++;
        option = xstrndup( start, ps->p - start );
        if (same( option, L"wildcard" )) n->op |= SWITCH_WILDCARD;
        else if (same( option, L"regex" )) n->op |= SWITCH_REGEX;
        else if (same( option, L"casesensitive" )) n->op |= SWITCH_CASE;
        else if (same( option, L"file" )) n->op |= SWITCH_FILE;
        else if (!same( option, L"exact" )) syntax_error( ps, L"The switch statement has an unknown flag '%s'.", option );
        skip_space( ps, TRUE );
    }
    if (n->op & SWITCH_FILE && *ps->p != '(') add_kid( n, parse_argument( ps ) );
    else add_kid( n, parse_condition( ps, L"switch" ) );
    skip_space( ps, TRUE );
    if (*ps->p != '{') syntax_error( ps, L"Missing '{' in switch statement." );
    ps->p++;
    for (;;)
    {
        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
        if (*ps->p == '}') break;
        if (!*ps->p) syntax_error( ps, L"Missing closing '}' in switch statement." );
        if (take_keyword( ps, L"default" )) add_kid( n, NULL );
        else add_kid( n, parse_argument( ps ) );
        add_kid( n, parse_block( ps ) );
    }
    ps->p++;
    return n;
}

/* [type], [type]... in front of a catch or trap block */
static struct node *parse_catch_types( struct parser *ps )
{
    struct node *types = new_node( N_ARRAY );
    skip_space( ps, TRUE );
    while (*ps->p == '[')
    {
        struct node *t = start_node( ps, N_TYPE );
        t->name = parse_type_name( ps );
        add_kid( types, t );
        skip_space( ps, TRUE );
        if (*ps->p == ',') { ps->p++; skip_space( ps, TRUE ); }
    }
    return types;
}

static struct class_member *add_member( struct script_type *t )
{
    if (!(t->count & (t->count + 1)))  /* the list grows at 1, 3, 7... */
    {
        struct class_member *members = xalloc( (t->count + 1) * 2 * sizeof(*members) );
        if (t->count) memcpy( members, t->members, t->count * sizeof(*members) );
        t->members = members;
    }
    return memset( &t->members[t->count++], 0, sizeof(*t->members) );
}

static void expect_member_end( struct parser *ps )
{
    skip_space( ps, FALSE );
    if (*ps->p && *ps->p != ';' && *ps->p != '}' && !is_newline( *ps->p ))
        syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
}

/* attributes such as [Flags()] in front of a statement; FALSE if there are none */
static BOOL parse_statement_attributes( struct parser *ps, BOOL *flags )
{
    BOOL any = FALSE;
    while (*ps->p == '[')
    {
        const WCHAR *start = ps->p + 1, *q = start;
        WCHAR *name;
        while (is_name_char( *q ) || *q == '.') q++;
        if (*q != '(' || q == start) return FALSE;
        name = xstrndup( start, q - start );
        ps->p = q + 1;
        parse_attribute( ps, name, NULL, NULL );
        skip_space( ps, TRUE );
        if (*ps->p != ']') return FALSE;
        ps->p++;
        if (one_of( name, L"Flags|FlagsAttribute|System.Flags|System.FlagsAttribute" )) *flags = TRUE;
        skip_space( ps, TRUE );
        any = TRUE;
    }
    return any;
}

/* class and enum definitions; they are defined when the whole text has been parsed */
static struct node *parse_type_definition( struct parser *ps, struct node *n, BOOL flags )
{
    struct script_type *t = xalloc( sizeof(*t) ), **last;
    BOOL is_enum = take_keyword( ps, L"enum" );
    const WCHAR *start;

    if (!is_enum) take_keyword( ps, L"class" );
    t->is_enum = is_enum;
    t->flags = flags;
    t->node = n;
    skip_space( ps, TRUE );
    for (start = ps->p; is_name_char( *ps->p ); ps->p++) ;
    if (ps->p == start) syntax_error( ps, L"Missing name after %s keyword.", is_enum ? L"enum" : L"class" );
    t->name = xstrndup( start, ps->p - start );
    skip_space( ps, TRUE );
    if (*ps->p == ':')
    {
        t->bases = new_array();
        do
        {
            ps->p++;
            skip_space( ps, TRUE );
            for (start = ps->p; is_name_char( *ps->p ) || *ps->p == '.' || *ps->p == '`'; ps->p++) ;
            if (*ps->p == '[')
            {
                int depth = 0;
                do { if (*ps->p == '[') depth++; else if (*ps->p == ']') depth--; ps->p++; } while (*ps->p && depth);
            }
            if (ps->p == start) syntax_error( ps, L"Missing a type name after ':'." );
            array_add( t->bases, new_string_len( start, ps->p - start ) );
            skip_space( ps, TRUE );
        } while (*ps->p == ',');
    }
    if (*ps->p != '{') syntax_error( ps, L"Missing '{' in %s definition.", is_enum ? L"enum" : L"class" );
    ps->p++;
    for (;;)
    {
        struct class_member *m;
        const WCHAR *member_start;
        BOOL is_static = FALSE, hidden = FALSE;
        WCHAR *type = NULL;

        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
        if (*ps->p == '}') break;
        if (!*ps->p) syntax_error( ps, L"Missing closing '}' in statement block or type definition." );
        member_start = ps->p;
        if (is_enum)
        {
            m = add_member( t );
            for (start = ps->p; is_name_char( *ps->p ); ps->p++) ;
            if (ps->p == start) syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
            m->name = xstrndup( start, ps->p - start );
            m->node = start_node( ps, N_LITERAL );
            m->node->start = start;
            skip_space( ps, FALSE );
            if (*ps->p == '=')
            {
                ps->p++;
                skip_space( ps, FALSE );
                m->initial = parse_expression( ps );
            }
            expect_member_end( ps );
            end_node( ps, m->node );
            continue;
        }
        for (;;)  /* attributes, modifiers and the type */
        {
            if (*ps->p == '[')
            {
                const WCHAR *q = ps->p + 1;
                while (is_name_char( *q ) || *q == '.') q++;
                if (*q == '(')
                {
                    WCHAR *name = xstrndup( ps->p + 1, q - ps->p - 1 );
                    ps->p = q + 1;
                    parse_attribute( ps, name, NULL, NULL );
                    skip_space( ps, TRUE );
                    expect( ps, ']', L"attribute" );
                }
                else
                {
                    if (type) syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
                    type = parse_type_name( ps );
                }
                skip_space( ps, TRUE );
                continue;
            }
            if (take_keyword( ps, L"static" )) { is_static = TRUE; skip_space( ps, TRUE ); continue; }
            if (take_keyword( ps, L"hidden" )) { hidden = TRUE; skip_space( ps, TRUE ); continue; }
            break;
        }
        m = add_member( t );
        m->is_static = is_static;
        m->hidden = hidden;
        m->type = type;
        m->node = start_node( ps, N_LITERAL );
        m->node->start = member_start;
        if (starts_variable( ps->p ))  /* a property */
        {
            ps->p++;
            m->name = parse_variable_name( ps );
            skip_space( ps, FALSE );
            if (*ps->p == '=')
            {
                ps->p++;
                skip_space( ps, TRUE );
                m->initial = parse_expression( ps );
            }
            expect_member_end( ps );
            end_node( ps, m->node );
            continue;
        }
        for (start = ps->p; is_name_char( *ps->p ); ps->p++) ;
        if (ps->p == start) syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
        m->name = xstrndup( start, ps->p - start );
        m->is_method = TRUE;
        m->constructor = same( m->name, t->name );
        skip_space( ps, TRUE );
        if (*ps->p != '(') syntax_error( ps, L"Missing '(' in method declaration." );
        ps->p++;
        m->params = parse_parameters( ps );
        expect( ps, ')', L"method parameter list" );
        skip_space( ps, TRUE );
        if (m->constructor && *ps->p == ':')
        {
            ps->p++;
            skip_space( ps, TRUE );
            if (!take_keyword( ps, L"base" )) syntax_error( ps, L"Missing base keyword." );
            skip_space( ps, TRUE );
            if (*ps->p != '(') syntax_error( ps, L"Missing '(' in base constructor call." );
            m->base_args = new_node( N_CALL );
            add_kid( m->base_args, NULL );
            add_kid( m->base_args, NULL );
            parse_call_arguments( ps, m->base_args );
        }
        end_node( ps, m->node );
        m->body = parse_block( ps );
    }
    ps->p++;
    for (last = &ps->types; *last; last = &(*last)->next) ;
    *last = t;
    n->type = N_STATEMENTS;
    return end_node( ps, n );
}

static struct node *parse_statement( struct parser *ps )
{
    struct node *n = start_node( ps, N_PIPELINE );
    WCHAR *label = NULL;

    if (*ps->p == ':' && is_name_char( ps->p[1] ))
    {
        const WCHAR *start = ++ps->p;
        while (is_name_char( *ps->p )) ps->p++;
        label = xstrndup( start, ps->p - start );
        skip_space( ps, TRUE );
    }
    n->name = label;

    if (*ps->p == '[')
    {
        const WCHAR *save = ps->p;
        BOOL flags = FALSE;
        if (parse_statement_attributes( ps, &flags ) && (peek_keyword( ps, L"enum" ) || peek_keyword( ps, L"class" )))
            return parse_type_definition( ps, n, flags );
        ps->p = save;
    }
    if (!iswalpha( *ps->p )) goto pipeline;
    if (take_keyword( ps, L"if" ))
    {
        n->type = N_IF;
        add_kid( n, parse_condition( ps, L"if" ) );
        add_kid( n, parse_block( ps ) );
        for (;;)
        {
            const WCHAR *save = ps->p;
            skip_space( ps, TRUE );
            if (take_keyword( ps, L"elseif" ))
            {
                add_kid( n, parse_condition( ps, L"elseif" ) );
                add_kid( n, parse_block( ps ) );
                continue;
            }
            if (take_keyword( ps, L"else" )) add_kid( n, parse_block( ps ) );
            else ps->p = save;
            break;
        }
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"while" ))
    {
        n->type = N_WHILE;
        add_kid( n, parse_condition( ps, L"while" ) );
        add_kid( n, parse_block( ps ) );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"do" ))
    {
        n->type = N_DO;
        add_kid( n, parse_block( ps ) );
        skip_space( ps, TRUE );
        if (take_keyword( ps, L"until" )) n->flag = TRUE;
        else if (!take_keyword( ps, L"while" )) syntax_error( ps, L"Missing while or until keyword in do loop." );
        add_kid( n, parse_condition( ps, n->flag ? L"until" : L"while" ) );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"for" ))
    {
        int i;
        n->type = N_FOR;
        skip_space( ps, TRUE );
        if (*ps->p != '(') syntax_error( ps, L"Missing opening '(' after keyword 'for'." );
        ps->p++;
        for (i = 0; i < 3; i++)
        {
            skip_space( ps, TRUE );
            if (*ps->p == ';' || *ps->p == ')') add_kid( n, NULL );
            else add_kid( n, parse_statement( ps ) );
            skip_space( ps, TRUE );
            if (i < 2 && *ps->p == ';') ps->p++;
        }
        skip_space( ps, TRUE );
        if (*ps->p != ')') syntax_error( ps, L"Missing closing ')' after expression in 'for' statement." );
        ps->p++;
        add_kid( n, parse_block( ps ) );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"foreach" ))
    {
        n->type = N_FOREACH;
        skip_space( ps, TRUE );
        if (*ps->p != '(') syntax_error( ps, L"Missing opening '(' after keyword 'foreach'." );
        ps->p++;
        skip_space( ps, TRUE );
        if (!starts_variable( ps->p )) syntax_error( ps, L"Missing variable name after foreach." );
        add_kid( n, parse_variable( ps ) );
        skip_space( ps, TRUE );
        if (!take_keyword( ps, L"in" )) syntax_error( ps, L"Missing 'in' after variable in foreach loop." );
        skip_space( ps, TRUE );
        add_kid( n, parse_pipeline( ps ) );
        skip_space( ps, TRUE );
        if (*ps->p != ')') syntax_error( ps, L"Missing closing ')' after expression in 'foreach' statement." );
        ps->p++;
        add_kid( n, parse_block( ps ) );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"switch" ))
    {
        n->type = N_SWITCH;
        return end_node( ps, parse_switch( ps, n ) );
    }
    if (peek_keyword( ps, L"break" ) || peek_keyword( ps, L"continue" ))
    {
        n->type = take_keyword( ps, L"break" ) ? N_BREAK : (take_keyword( ps, L"continue" ), N_CONTINUE);
        if (is_name_char( *ps->p ))
        {
            const WCHAR *start = ps->p;
            while (is_name_char( *ps->p )) ps->p++;
            n->name = xstrndup( start, ps->p - start );
        }
        else if (*ps->p == '$') add_kid( n, parse_variable( ps ) );
        return end_node( ps, n );
    }
    if (peek_keyword( ps, L"return" ) || peek_keyword( ps, L"exit" ) || peek_keyword( ps, L"throw" ))
    {
        n->type = take_keyword( ps, L"return" ) ? N_RETURN : take_keyword( ps, L"exit" ) ? N_EXIT :
                  (take_keyword( ps, L"throw" ), N_THROW);
        if (!at_command_end( ps )) add_kid( n, parse_statement( ps ) );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"try" ))
    {
        struct node *finally = NULL;
        BOOL any = FALSE;
        n->type = N_TRY;
        add_kid( n, parse_block( ps ) );
        for (;;)
        {
            const WCHAR *save = ps->p;
            skip_space( ps, TRUE );
            if (take_keyword( ps, L"catch" ))
            {
                add_kid( n, parse_catch_types( ps ) );
                add_kid( n, parse_block( ps ) );
                any = TRUE;
                continue;
            }
            if (take_keyword( ps, L"finally" )) { finally = parse_block( ps ); any = TRUE; }
            else ps->p = save;
            break;
        }
        if (!any) syntax_error( ps, L"The Try statement is missing its Catch or Finally block." );
        add_kid( n, finally );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"trap" ))
    {
        n->type = N_TRAP;
        add_kid( n, parse_catch_types( ps ) );
        add_kid( n, parse_block( ps ) );
        return end_node( ps, n );
    }
    if (take_keyword( ps, L"function" ) || take_keyword( ps, L"filter" ))
    {
        n->type = N_FUNCTION;
        return parse_function( ps, n, upper( n->start[1] ) == 'I' );
    }
    if (take_keyword( ps, L"using" ))  /* using namespace ..., using assembly ...: nothing to do here */
    {
        BOOL module = take_keyword( ps, L"module" );
        const WCHAR *start;

        while (is_blank( *ps->p )) ps->p++;
        start = ps->p;
        while (*ps->p && *ps->p != ';' && !is_newline( *ps->p )) ps->p++;
        n->type = N_STATEMENTS;
        if (module)  /* imported when the text has been parsed, before its classes are defined (main.c) */
        {
            WCHAR *name = trimmed( start, ps->p );
            size_t len = wcslen( name );

            if (len >= 2 && (name[0] == '\'' || name[0] == '"') && name[len - 1] == name[0])
                name = xstrndup( name + 1, len - 2 );
            if (!ps->modules) ps->modules = new_array();
            array_add( ps->modules, new_string( name ) );
        }
        return n;
    }
    if (peek_keyword( ps, L"class" ) || peek_keyword( ps, L"enum" ) || peek_keyword( ps, L"workflow" ) ||
        peek_keyword( ps, L"configuration" ))
    {
        const WCHAR *q = ps->p;
        while (is_name_char( *q )) q++;
        while (is_blank( *q )) q++;
        if (iswalpha( *q ) || *q == '_')
        {
            if (peek_keyword( ps, L"class" ) || peek_keyword( ps, L"enum" )) return parse_type_definition( ps, n, FALSE );
            /* workflows need Windows Workflow Foundation and DSC configurations their module, neither of which is
             * there; as a 32-bit Windows PowerShell does on a 64-bit Windows, the parser refuses them */
            FIXME( "%s definitions are not supported\n", debugstr_w(current_token( ps )) );
            if (peek_keyword( ps, L"workflow" ))
            {
                BOOL wow64 = FALSE;
                IsWow64Process( GetCurrentProcess(), &wow64 );
                syntax_error_id( ps, wow64 ? L"WorkflowNotSupportedInx86" : L"WorkflowNotSupported", wow64 ?
                                 L"Windows PowerShell Workflow is not supported in a Windows PowerShell x86-based "
                                 L"console. Open a Windows PowerShell x64-based console, and then try again." :
                                 L"Windows PowerShell Workflow is not supported in this Windows PowerShell console." );
            }
            syntax_error( ps, L"The '%s' keyword is not supported in this version of the language.", current_token( ps ) );
        }
    }

pipeline:
    /* a pipeline, or an assignment: an expression followed by an assignment operator */
    if (!at_command_end( ps ) && !starts_command( ps ))
    {
        struct node *target = parse_expression( ps );
        int len;
        skip_space( ps, FALSE );
        len = *ps->p == '=' ? 1 : *ps->p && wcschr( L"+-*/%", *ps->p ) && ps->p[1] == '=' ? 2 : 0;
        if (len)
        {
            if (!is_assignable( target ))
                syntax_error( ps, L"The assignment expression is not valid. The input to an assignment operator must "
                                  L"be an object that is able to accept assignments, such as a variable or a "
                                  L"property." );
            n->type = N_ASSIGN;
            n->name = xstrndup( ps->p, len );
            ps->p += len;
            skip_space( ps, TRUE );
            add_kid( n, target );
            add_kid( n, parse_statement( ps ) );
            return end_node( ps, n );
        }
        return parse_pipeline_from( ps, target );
    }
    return parse_pipeline( ps );
}

static struct node *parse_statements( struct parser *ps, WCHAR end )
{
    struct node *list = start_node( ps, N_STATEMENTS );
    BOOL no_comma = ps->no_comma;

    ps->no_comma = FALSE;
    for (;;)
    {
        skip_space( ps, TRUE );
        while (*ps->p == ';') { ps->p++; skip_space( ps, TRUE ); }
        if (!*ps->p || *ps->p == end) break;
        add_kid( list, parse_statement( ps ) );
        skip_space( ps, FALSE );
        if (*ps->p && *ps->p != ';' && *ps->p != end && !is_newline( *ps->p ) &&
            (list->kids[list->count - 1]->type == N_PIPELINE || list->kids[list->count - 1]->type == N_ASSIGN))
            syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
        if (*ps->p && *ps->p != end && (*ps->p == ')' || *ps->p == '}'))
            syntax_error( ps, L"Unexpected token '%s' in expression or statement.", current_token( ps ) );
    }
    ps->no_comma = no_comma;
    return end_node( ps, list );
}
