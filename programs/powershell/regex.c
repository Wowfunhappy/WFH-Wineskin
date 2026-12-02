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

/* wildcards (-like): * ? [abc], a backquote before a literal character */
BOOL wildcard_match( const WCHAR *pat, const WCHAR *s, BOOL case_sensitive )
{
    for (;;)
    {
        WCHAR p = *pat, c = *s;
        if (!p) return !c;
        if (p == '*')
        {
            while (*pat == '*') pat++;
            if (!*pat) return TRUE;
            for (; ; s++)
            {
                if (wildcard_match( pat, s, case_sensitive )) return TRUE;
                if (!*s) return FALSE;
            }
        }
        if (!c) return FALSE;
        if (!case_sensitive) c = lower( c );
        if (p == '[' && wcschr( pat + 1, ']' ))
        {
            const WCHAR *end = wcschr( pat + 1, ']' ), *q;
            BOOL found = FALSE;
            for (q = pat + 1; q < end; q++)
            {
                WCHAR lo = case_sensitive ? q[0] : lower( q[0] ), hi = lo;
                if (q + 2 < end && q[1] == '-') { hi = case_sensitive ? q[2] : lower( q[2] ); q += 2; }
                if (c >= lo && c <= hi) found = TRUE;
            }
            if (!found) return FALSE;
            pat = end + 1;
            s++;
            continue;
        }
        if (p == '`' && pat[1]) p = *++pat;
        else if (p == '?') p = c;
        if (p != c && (case_sensitive || lower( p ) != c)) return FALSE;
        pat++;
        s++;
    }
}

BOOL has_wildcards( const WCHAR *s ) { return wcspbrk( s, L"*?[" ) != NULL; }

/* regular expressions: compiled to instructions that a backtracking matcher runs */

enum re_op
{
    RE_CHAR, RE_ANY, RE_SET, RE_SPLIT, RE_JUMP, RE_SAVE, RE_LINE_START, RE_LINE_END, RE_START, RE_END, RE_VERY_END,
    RE_WORD, RE_NOT_WORD, RE_LAST, RE_BACKREF, RE_LOOK, RE_LOOP, RE_LOOP_END, RE_MATCH
};

enum { LOOK_AHEAD, LOOK_NOT_AHEAD, LOOK_BEHIND, LOOK_NOT_BEHIND, LOOK_ATOMIC };

struct re_set
{
    BOOL negative;
    unsigned int count;
    struct { WCHAR lo, hi, class; } ranges[1];  /* class: the letter of \d, \w... or 0 */
};

struct re_inst
{
    enum re_op op;
    int x, y;           /* RE_SPLIT: relative targets, the preferred one first; RE_JUMP: x; RE_SAVE: register */
    BOOL icase;
    struct re_set *set;
};

struct re_parser
{
    const WCHAR *p;
    struct regex *re;
    int options, unnamed, named, loops;
};

static void DECLSPEC_NORETURN re_error( struct re_parser *ps, const WCHAR *what )
{
    throw_error( runtime_exception, L"OperationStopped", L"System.ArgumentException", null, L"parsing \"%s\" - %s",
                 ps->re->pattern, what );
}

static struct re_inst *re_emit( struct regex *re, enum re_op op )
{
    struct re_inst *inst;
    if (re->count == re->size)
    {
        struct re_inst *code = xalloc( (re->size = max( re->size * 2, 32 )) * sizeof(*code) );
        if (re->count) memcpy( code, re->code, re->count * sizeof(*code) );
        re->code = code;
    }
    inst = &re->code[re->count++];
    memset( inst, 0, sizeof(*inst) );
    inst->op = op;
    return inst;
}

/* copies len instructions from start to the end */
static void re_copy( struct regex *re, const struct re_inst *code, int len )
{
    int i;
    for (i = 0; i < len; i++) *re_emit( re, RE_CHAR ) = code[i];
}

static BOOL re_class( WCHAR class, WCHAR c )
{
    switch (class)
    {
    case 'd': return iswdigit( c );
    case 'D': return !iswdigit( c );
    case 'w': return is_name_char( c );
    case 'W': return !is_name_char( c );
    case 's': return iswspace( c );
    case 'S': return !iswspace( c );
    case 'L': return iswalpha( c );
    case 'U': return iswupper( c );
    case 'l': return iswlower( c );
    case 'P': return iswpunct( c );
    }
    return FALSE;
}

/* the character after a backslash at ps->p; *class is set for a character class */
static WCHAR re_escape( struct re_parser *ps, WCHAR *class )
{
    WCHAR c = *ps->p;
    int i, value = 0, digits = 0;

    *class = 0;
    if (!c) re_error( ps, L"Illegal \\ at end of pattern." );
    ps->p++;
    switch (c)
    {
    case 'd': case 'D': case 'w': case 'W': case 's': case 'S': *class = c; return 0;
    case 't': return '\t';
    case 'n': return '\n';
    case 'r': return '\r';
    case 'f': return '\f';
    case 'v': return '\v';
    case 'a': return '\a';
    case 'e': return 27;
    case 'x': digits = 2; break;
    case 'u': digits = 4; break;
    case 'c': if (*ps->p) return *ps->p++ & 31; break;
    case 'p': case 'P':
    {
        static const struct { const WCHAR *name; WCHAR class; } categories[] =
            { { L"L", 'L' }, { L"Lu", 'U' }, { L"Ll", 'l' }, { L"N", 'd' }, { L"Nd", 'd' }, { L"P", 'P' } };
        const WCHAR *end = wcschr( ps->p, '}' );
        if (c == 'p' && *ps->p == '{' && end)
        {
            WCHAR *name = xstrndup( ps->p + 1, end - ps->p - 1 );
            ps->p = end + 1;
            for (i = 0; i < ARRAY_SIZE(categories); i++)
                if (!wcscmp( name, categories[i].name )) { *class = categories[i].class; return 0; }
        }
        re_error( ps, L"Unknown property." );
    }
    default:
        if (iswalnum( c ) && !iswdigit( c )) re_error( ps, format( L"Unrecognized escape sequence \\%c.", c ) );
        return c;
    }
    for (i = 0; i < digits; i++)
    {
        if (!iswxdigit( *ps->p )) re_error( ps, L"Insufficient hexadecimal digits." );
        value = value * 16 + (*ps->p <= '9' ? *ps->p - '0' : lower( *ps->p ) - 'a' + 10);
        ps->p++;
    }
    return value;
}

static void re_parse_set( struct re_parser *ps )
{
    unsigned int size = wcslen( ps->p ) + 1, n = 0;
    struct re_set *set = xalloc_data( offsetof( struct re_set, ranges[size] ) );
    struct re_inst *inst;
    BOOL first = TRUE;

    if (*ps->p == '^') { set->negative = TRUE; ps->p++; }
    for (; *ps->p != ']' || first; first = FALSE, n++)
    {
        WCHAR class = 0, c = *ps->p;
        if (!c) re_error( ps, L"Unterminated [] set." );
        ps->p++;
        if (c == '\\') c = *ps->p == 'b' ? (ps->p++, '\b') : re_escape( ps, &class );
        set->ranges[n].class = class;
        set->ranges[n].lo = set->ranges[n].hi = c;
        if (class || *ps->p != '-' || ps->p[1] == ']' || !ps->p[1]) continue;
        ps->p++;
        c = *ps->p++;
        if (c == '\\') c = re_escape( ps, &class );
        if (c < set->ranges[n].lo) re_error( ps, L"[x-y] range in reverse order." );
        set->ranges[n].hi = c;
    }
    ps->p++;
    set->count = n;
    inst = re_emit( ps->re, RE_SET );
    inst->set = set;
    inst->icase = ps->options & RE_ICASE;
}

static void re_parse_alternatives( struct re_parser *ps );

static int re_group_number( struct re_parser *ps, const WCHAR *name )
{
    int i;
    if (iswdigit( *name )) return _wtoi( name );
    for (i = 0; i < ps->re->groups; i++) if (ps->re->names[i] && !wcscmp( ps->re->names[i], name )) return i;
    return -1;
}

static void re_parse_group( struct re_parser *ps )
{
    int options = ps->options, look = -1, group = -1, start;
    struct regex *re = ps->re;

    if (*ps->p == '?')
    {
        WCHAR c = *++ps->p;
        ps->p++;
        if (c == '=') look = LOOK_AHEAD;
        else if (c == '!') look = LOOK_NOT_AHEAD;
        else if (c == '>') look = LOOK_ATOMIC;
        else if (c == '<' && *ps->p == '=') { look = LOOK_BEHIND; ps->p++; }
        else if (c == '<' && *ps->p == '!') { look = LOOK_NOT_BEHIND; ps->p++; }
        else if (c == '<' || c == '\'')
        {
            const WCHAR *end = wcschr( ps->p, c == '<' ? '>' : '\'' );
            WCHAR *name;
            if (!end) re_error( ps, L"Invalid group name." );
            name = xstrndup( ps->p, end - ps->p );
            ps->p = end + 1;
            if ((group = re_group_number( ps, name )) < 0)
            {
                group = re->unnamed + 1 + ps->named++;
                re->names[group] = name;
            }
        }
        else if (c == '#')
        {
            while (*ps->p && *ps->p != ')') ps->p++;
            if (*ps->p) ps->p++;
            return;
        }
        else if (c != ':')
        {
            BOOL off = FALSE;
            for (ps->p--; *ps->p && *ps->p != ')' && *ps->p != ':'; ps->p++)
            {
                int option = *ps->p == 'i' ? RE_ICASE : *ps->p == 'm' ? RE_MULTILINE : *ps->p == 's' ? RE_SINGLELINE :
                             *ps->p == 'n' ? RE_EXPLICIT : *ps->p == 'x' ? RE_SPACE : 0;
                if (*ps->p == '-') { off = TRUE; continue; }
                if (!option) re_error( ps, L"Unrecognized grouping construct." );
                if (off) ps->options &= ~option; else ps->options |= option;
            }
            if (*ps->p && *ps->p++ == ')') return;  /* (?i) lasts to the end of the group around it */
        }
    }
    else if (!(ps->options & RE_EXPLICIT)) group = ++ps->unnamed;

    start = re->count;
    if (look >= 0) re_emit( re, RE_LOOK );
    if (group >= 0) re_emit( re, RE_SAVE )->x = group * 2;
    re_parse_alternatives( ps );
    if (*ps->p != ')') re_error( ps, L"Not enough )'s." );
    ps->p++;
    if (group >= 0) re_emit( re, RE_SAVE )->x = group * 2 + 1;
    if (look >= 0)
    {
        re_emit( re, RE_MATCH );
        re->code[start].x = re->count - start;
        re->code[start].y = look;
    }
    ps->options = options;
}

static BOOL re_parse_quantifier( struct re_parser *ps, int *from, int *to )
{
    const WCHAR *p = ps->p;

    switch (*p)
    {
    case '*': *from = 0; *to = -1; break;
    case '+': *from = 1; *to = -1; break;
    case '?': *from = 0; *to = 1; break;
    case '{':
        if (!iswdigit( p[1] )) return FALSE;
        *from = *to = wcstol( p + 1, (WCHAR **)&p, 10 );
        if (*p == ',')
        {
            p++;
            *to = iswdigit( *p ) ? wcstol( p, (WCHAR **)&p, 10 ) : -1;
        }
        if (*p != '}') return FALSE;
        break;
    default: return FALSE;
    }
    ps->p = p + 1;
    return TRUE;
}

static void re_split( struct regex *re, int x, int y, BOOL lazy )
{
    struct re_inst *inst = re_emit( re, RE_SPLIT );
    inst->x = lazy ? y : x;
    inst->y = lazy ? x : y;
}

/* repeats the instructions from start to the end */
static void re_repeat( struct re_parser *ps, int start, int from, int to, BOOL lazy )
{
    struct regex *re = ps->re;
    int len = re->count - start, i, loop;
    struct re_inst *code = xalloc( len * sizeof(*code) + 1 );

    if (len > 10000 || (len * (LONGLONG)max( from, to )) > 1000000) re_error( ps, L"The pattern is too large." );
    memcpy( code, re->code + start, len * sizeof(*code) );
    re->count = start;
    for (i = 0; i < from; i++) re_copy( re, code, len );
    if (to < 0)
    {
        loop = ps->loops++;
        re_split( re, 1, len + 4, lazy );
        re_emit( re, RE_LOOP )->x = loop;
        re_copy( re, code, len );
        re_emit( re, RE_LOOP_END )->x = loop;       /* leaves the loop when the round matched nothing */
        re_emit( re, RE_JUMP )->x = -(len + 3);
    }
    else for (i = from; i < to; i++)
    {
        re_split( re, 1, (to - i) * (len + 1), lazy );
        re_copy( re, code, len );
    }
}

static void re_parse_sequence( struct re_parser *ps )
{
    struct regex *re = ps->re;

    while (*ps->p && *ps->p != '|' && *ps->p != ')')
    {
        int start = re->count, from, to;
        WCHAR c = *ps->p++, class;

        if (ps->options & RE_SPACE)
        {
            if (iswspace( c )) continue;
            if (c == '#') { while (*ps->p && *ps->p != '\n') ps->p++; continue; }
        }
        switch (c)
        {
        case '(': re_parse_group( ps ); break;
        case '[': re_parse_set( ps ); break;
        case '.': re_emit( re, RE_ANY )->x = ps->options & RE_SINGLELINE; break;
        case '^': re_emit( re, ps->options & RE_MULTILINE ? RE_LINE_START : RE_START ); break;
        case '$': re_emit( re, ps->options & RE_MULTILINE ? RE_LINE_END : RE_END ); break;
        case '*': case '+': case '?': re_error( ps, format( L"Quantifier {x,y} following nothing." ) );
        case '\\':
            c = *ps->p;
            if (c == 'b' || c == 'B' || c == 'A' || c == 'z' || c == 'Z' || c == 'G')
            {
                ps->p++;
                re_emit( re, c == 'b' ? RE_WORD : c == 'B' ? RE_NOT_WORD : c == 'A' ? RE_START : c == 'z' ? RE_VERY_END :
                         c == 'G' ? RE_LAST : RE_END );
                break;
            }
            if ((c >= '1' && c <= '9') || c == 'k')
            {
                struct re_inst *inst;
                int group;
                if (c == 'k')
                {
                    const WCHAR *end = wcschr( ps->p, '>' );
                    if (ps->p[1] != '<' || !end) re_error( ps, L"Malformed \\k<...> named back reference." );
                    group = re_group_number( ps, xstrndup( ps->p + 2, end - ps->p - 2 ) );
                    ps->p = end + 1;
                }
                else group = wcstol( ps->p, (WCHAR **)&ps->p, 10 );
                if (group < 0 || group >= re->groups) re_error( ps, L"Reference to undefined group number." );
                inst = re_emit( re, RE_BACKREF );
                inst->x = group;
                inst->icase = ps->options & RE_ICASE;
                break;
            }
            c = re_escape( ps, &class );
            if (class)
            {
                struct re_set *set = xalloc_data( sizeof(*set) );
                set->count = 1;
                set->ranges[0].class = class;
                re_emit( re, RE_SET )->set = set;
                break;
            }
            /* fall through */
        default:
        {
            struct re_inst *inst = re_emit( re, RE_CHAR );
            inst->icase = ps->options & RE_ICASE;
            inst->x = inst->icase ? lower( c ) : c;
        }
        }
        if (re->count == start) continue;
        while (re_parse_quantifier( ps, &from, &to ))
        {
            BOOL lazy = *ps->p == '?';
            if (lazy) ps->p++;
            if (to >= 0 && to < from) re_error( ps, L"Illegal {x,y} with x > y." );
            re_repeat( ps, start, from, to, lazy );
        }
    }
}

static void re_parse_alternatives( struct re_parser *ps )
{
    struct regex *re = ps->re;
    int start = re->count, options = ps->options;

    for (;;)
    {
        re_parse_sequence( ps );
        if (*ps->p != '|') break;
        ps->p++;
        {
            /* this alternative gets a split in front and a jump to the end behind it; the rest is another one */
            int len = re->count - start;
            struct re_inst *code = xalloc( len * sizeof(*code) + 1 );
            memcpy( code, re->code + start, len * sizeof(*code) );
            re->count = start;
            re_split( re, 1, len + 2, FALSE );
            re_copy( re, code, len );
            re_emit( re, RE_JUMP );
            start = re->count;
            re_parse_alternatives( ps );
            re->code[start - 1].x = re->count - start + 1;
            break;
        }
    }
    if (*ps->p == ')' || !*ps->p) ps->options = options;
}

struct regex *regex_compile( const WCHAR *pattern, int options )
{
    static struct regex *cache[32];
    static unsigned int next;
    struct re_parser ps = { pattern };
    struct regex *re;
    unsigned int i, named = 0;
    const WCHAR *p;

    for (i = 0; i < ARRAY_SIZE(cache); i++)
        if (cache[i] && cache[i]->options == options && !wcscmp( cache[i]->pattern, pattern )) return cache[i];
    re = xalloc( sizeof(*re) );
    re->pattern = xstrdup( pattern );
    re->options = options;
    for (p = pattern; *p; p++)  /* unnamed groups come before the named ones */
    {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '[')
        {
            p++;
            if (*p == '^') p++;
            if (*p == ']') p++;
            while (*p && *p != ']') { if (*p == '\\' && p[1]) p++; p++; }
            if (!*p) break;
        }
        else if (*p == '(' && p[1] != '?') { if (!(options & RE_EXPLICIT)) re->unnamed++; }
        else if (*p == '(' && (p[2] == '<' || p[2] == '\'') && p[3] != '=' && p[3] != '!') named++;
    }
    re->groups = re->unnamed + named + 1;
    re->names = xalloc( re->groups * sizeof(*re->names) );
    ps.re = re;
    ps.options = options;
    re_emit( re, RE_SAVE )->x = 0;
    re_parse_alternatives( &ps );
    if (*ps.p) re_error( &ps, L"Too many )'s." );
    re_emit( re, RE_SAVE )->x = 1;
    re_emit( re, RE_MATCH );
    re->registers = re->groups * 2 + ps.loops;
    cache[next++ % ARRAY_SIZE(cache)] = re;
    return re;
}

static BOOL re_set_match( const struct re_set *set, WCHAR c, BOOL icase )
{
    unsigned int i;
    for (i = 0; i < set->count; i++)
    {
        WCHAR lo = set->ranges[i].lo, hi = set->ranges[i].hi;
        if (set->ranges[i].class ? re_class( set->ranges[i].class, c ) : c >= lo && c <= hi) return !set->negative;
        if (icase && !set->ranges[i].class &&
            ((lower( c ) >= lo && lower( c ) <= hi) || (upper( c ) >= lo && upper( c ) <= hi))) return !set->negative;
    }
    return set->negative;
}

struct re_state { int pc, pos, reg, value; };   /* reg >= 0: a register to restore */

struct re_matcher
{
    const struct regex *re;
    const WCHAR *text;
    int len, last;
    int *regs;
    struct re_state *stack;
    size_t count, size;
};

static void re_push( struct re_matcher *m, int pc, int pos, int reg, int value )
{
    if (m->count == m->size)
    {
        size_t size = max( m->size * 2, 256 );
        struct re_state *stack = xalloc_data( size * sizeof(*stack) );
        if (m->count) memcpy( stack, m->stack, m->count * sizeof(*stack) );
        m->stack = stack;
        m->size = size;
    }
    m->stack[m->count].pc = pc;
    m->stack[m->count].pos = pos;
    m->stack[m->count].reg = reg;
    m->stack[m->count++].value = value;
}

static void re_set_reg( struct re_matcher *m, int reg, int value )
{
    re_push( m, 0, 0, reg, m->regs[reg] );
    m->regs[reg] = value;
}

/* runs the code from pc at pos; returns the position behind the match or -1. Registers set on the way stay set, and
 * the stack keeps what restores them. */
static int re_run( struct re_matcher *m, int pc, int pos, int want_end )
{
    const struct re_inst *code = m->re->code;
    size_t base = m->count;
    int groups = m->re->groups * 2;

    for (;;)
    {
        const struct re_inst *i = &code[pc];
        BOOL ok = FALSE;
        WCHAR c = pos < m->len ? m->text[pos] : 0;

        switch (i->op)
        {
        case RE_CHAR: ok = pos < m->len && (i->icase ? lower( c ) : c) == i->x; if (ok) pos++; break;
        case RE_ANY: ok = pos < m->len && (i->x || c != '\n'); if (ok) pos++; break;
        case RE_SET: ok = pos < m->len && re_set_match( i->set, c, i->icase ); if (ok) pos++; break;
        case RE_SPLIT: re_push( m, pc + i->y, pos, -1, 0 ); pc += i->x; continue;
        case RE_JUMP: pc += i->x; continue;
        case RE_SAVE: re_set_reg( m, i->x, pos ); ok = TRUE; break;
        case RE_START: ok = !pos; break;
        case RE_LINE_START: ok = !pos || m->text[pos - 1] == '\n'; break;
        case RE_LINE_END: ok = pos == m->len || c == '\n'; break;
        case RE_END: ok = pos == m->len || (pos == m->len - 1 && c == '\n'); break;
        case RE_VERY_END: ok = pos == m->len; break;
        case RE_LAST: ok = pos == m->last; break;
        case RE_WORD: case RE_NOT_WORD:
        {
            BOOL before = pos && is_name_char( m->text[pos - 1] ), after = pos < m->len && is_name_char( c );
            ok = (before != after) == (i->op == RE_WORD);
            break;
        }
        case RE_BACKREF:
        {
            int start = m->regs[i->x * 2], end = m->regs[i->x * 2 + 1], k;
            if (start < 0 || end < 0 || pos + end - start > m->len) break;
            for (k = 0; k < end - start; k++)
                if (i->icase ? lower( m->text[start + k] ) != lower( m->text[pos + k] ) :
                    m->text[start + k] != m->text[pos + k])
                    break;
            ok = k == end - start;
            if (ok) pos += end - start;
            break;
        }
        case RE_LOOK:
        {
            int found = -1, from;
            size_t mark = m->count, k;
            if (i->y == LOOK_BEHIND || i->y == LOOK_NOT_BEHIND)
            {
                for (from = pos; from >= 0 && found < 0; from--) found = re_run( m, pc + 1, from, pos );
            }
            else found = re_run( m, pc + 1, pos, -1 );
            /* drops the alternatives inside, keeps the registers to restore */
            for (k = mark; k < m->count; k++) if (m->stack[k].reg >= 0) m->stack[mark++] = m->stack[k];
            m->count = mark;
            ok = (found >= 0) == (i->y == LOOK_AHEAD || i->y == LOOK_BEHIND || i->y == LOOK_ATOMIC);
            if (!ok) break;
            if (i->y == LOOK_ATOMIC) pos = found;
            pc += i->x;
            continue;
        }
        case RE_LOOP: re_set_reg( m, groups + i->x, pos ); ok = TRUE; break;
        case RE_LOOP_END: if (m->regs[groups + i->x] == pos) pc++; ok = TRUE; break;
        case RE_MATCH:
            if (want_end < 0 || pos == want_end) return pos;
            break;
        }
        if (ok) { pc++; continue; }
        for (;;)  /* back to the last alternative */
        {
            if (m->count == base) return -1;
            m->count--;
            if (m->stack[m->count].reg < 0) break;
            m->regs[m->stack[m->count].reg] = m->stack[m->count].value;
        }
        pc = m->stack[m->count].pc;
        pos = m->stack[m->count].pos;
    }
}

/* finds the first match from start on; returns the start and end of each group (-1: not matched) or NULL */
int *regex_exec( const struct regex *re, const WCHAR *text, int len, int start )
{
    struct re_matcher m = { re, text, len, start };
    int i;

    m.regs = xalloc_data( re->registers * sizeof(*m.regs) );
    for (; start <= len; start++)
    {
        for (i = 0; i < re->registers; i++) m.regs[i] = -1;
        m.count = 0;
        if (re_run( &m, 0, start, -1 ) >= 0) return m.regs;
    }
    return NULL;
}

/* the text a replacement pattern ($1, ${name}, $&, $$) gives for a match */
void regex_expand( struct text *t, const struct regex *re, const WCHAR *text, int len, const int *regs, const WCHAR *with )
{
    const WCHAR *p;
    for (p = with; *p; p++)
    {
        int group = -1, i;
        const WCHAR *end = p + 1;
        if (*p != '$') { text_char( t, *p ); continue; }
        if (p[1] == '$') { text_char( t, '$' ); p++; continue; }
        if (p[1] == '&') { group = 0; end = p + 2; }
        else if (p[1] == '`') { text_add_len( t, text, regs[0] ); p++; continue; }
        else if (p[1] == '\'') { text_add_len( t, text + regs[1], len - regs[1] ); p++; continue; }
        else if (iswdigit( p[1] )) group = wcstol( p + 1, (WCHAR **)&end, 10 );
        else if (p[1] == '{' && wcschr( p, '}' ))
        {
            WCHAR *name;
            end = wcschr( p, '}' );
            name = xstrndup( p + 2, end - p - 2 );
            end++;
            if (iswdigit( *name )) group = _wtoi( name );
            else for (i = 1; i < re->groups; i++) if (re->names[i] && !wcscmp( re->names[i], name )) group = i;
        }
        if (group < 0 || group >= re->groups) { text_char( t, '$' ); continue; }
        if (regs[group * 2] >= 0) text_add_len( t, text + regs[group * 2], regs[group * 2 + 1] - regs[group * 2] );
        p = end - 1;
    }
}

/* the -f operator and [string]::Format() */

static WCHAR *format_span( LONGLONG ticks, const WCHAR *fmt )
{
    ULONGLONG u = ticks < 0 ? -ticks : ticks;
    struct text t = { NULL };
    int n;

    if (!*fmt || one_of( fmt, L"c|t|T" )) return span_to_string( ticks );
    if (one_of( fmt, L"g" ))
        return format( L"%s%I64u:%02d:%02d", u >= TICKS_PER_DAY ? format( L"%I64u:", u / TICKS_PER_DAY ) : L"",
                       u / (3600 * TICKS_PER_SECOND) % 24, (int)(u / (60 * TICKS_PER_SECOND) % 60),
                           (int)(u / TICKS_PER_SECOND % 60) );
    while (*fmt)
    {
        WCHAR c = *fmt;
        if (c == '\\' && fmt[1]) { text_char( &t, fmt[1] ); fmt += 2; continue; }
        if (c == '\'' || c == '"')
        {
            for (fmt++; *fmt && *fmt != c; fmt++) text_char( &t, *fmt );
            if (*fmt) fmt++;
            continue;
        }
        if (c == '%') { fmt++; continue; }
        for (n = 1; fmt[n] == c; n++) ;
        fmt += n;
        switch (c)
        {
        case 'd': text_add( &t, format( L"%0*I64u", n, u / TICKS_PER_DAY ) ); break;
        case 'h': text_add( &t, format( L"%0*d", n, (int)(u / (3600 * TICKS_PER_SECOND) % 24) ) ); break;
        case 'm': text_add( &t, format( L"%0*d", n, (int)(u / (60 * TICKS_PER_SECOND) % 60) ) ); break;
        case 's': text_add( &t, format( L"%0*d", n, (int)(u / TICKS_PER_SECOND % 60) ) ); break;
        case 'f': text_add_len( &t, format( L"%07d", (int)(u % TICKS_PER_SECOND) ), min( n, 7 ) ); break;
        default: throw_error( L"System.FormatException", L"InvalidOperation", L"FormatError", null,
                              L"Error formatting a string: Input string was not in a correct format.." );
        }
    }
    return text_get( &t );
}

/* a value as ToString( fmt ) gives it */
WCHAR *format_value( struct value *v, const WCHAR *fmt )
{
    switch (v->type)
    {
    case V_INT:
        if (v->enumeration)
        {
            if (one_of( fmt, L"D" )) return format( L"%I64d", v->i );
            if (one_of( fmt, L"X" )) return format( L"%08X", (int)v->i );
            return to_string( v );
        }
        /* fall through */
    case V_DOUBLE: return format_number( v, fmt );
    case V_DATE: return format_date( v, fmt );
    case V_SPAN: return format_span( v->i, fmt );
    case V_ARRAY: return xstrdup( type_name( v ) );
    case V_OBJECT:
        if (same( v->class_name, L"System.Guid" ) && *fmt)
        {
            WCHAR c = upper( *fmt ), *s = v->obj->text, *plain;
            struct text t = { NULL };
            if (c == 'B') return format( L"{%s}", s );
            if (c == 'P') return format( L"(%s)", s );
            if (c != 'N') return s;
            for (plain = s; *plain; plain++) if (*plain != '-') text_char( &t, *plain );
            return t.s;
        }
        /* fall through */
    default: return to_string( v );
    }
}

WCHAR *format_string( const WCHAR *fmt, struct value *args )
{
    struct text t = { NULL };
    const WCHAR *p = fmt;

    while (*p)
    {
        unsigned int index = 0;
        int align = 0, len;
        struct text spec = { NULL };
        struct value *v;
        WCHAR *s;

        if ((*p == '{' && p[1] == '{') || (*p == '}' && p[1] == '}')) { text_char( &t, *p ); p += 2; continue; }
        if (*p != '{' && *p != '}') { text_char( &t, *p++ ); continue; }
        if (*p == '}' || !iswdigit( p[1] )) goto bad;
        index = wcstoul( p + 1, (WCHAR **)&p, 10 );
        while (*p == ' ') p++;
        if (*p == ',')
        {
            p++;
            while (*p == ' ') p++;
            if (*p != '-' && !iswdigit( *p )) goto bad;
            align = wcstol( p, (WCHAR **)&p, 10 );
            while (*p == ' ') p++;
        }
        if (*p == ':')
            for (p++; *p && (*p != '}' || p[1] == '}'); p++)
            {
                if ((*p == '{' && p[1] == '{') || *p == '}') p++;
                text_char( &spec, *p );
            }
        if (*p++ != '}') goto bad;
        if (index >= args->count)
            throw_error( L"System.FormatException", L"InvalidOperation", L"FormatError", new_string( fmt ),
                         L"Error formatting a string: Index (zero based) must be greater than or equal to zero and "
                         L"less than the size of the argument list.." );
        v = item( args, index );
        s = format_value( v, text_get( &spec ) );
        len = wcslen( s );
        text_pad( &t, align - len );
        text_add( &t, s );
        text_pad( &t, -align - len );
    }
    return text_get( &t );

bad:
    throw_error( L"System.FormatException", L"InvalidOperation", L"FormatError", new_string( fmt ),
                 L"Error formatting a string: Input string was not in a correct format.." );
}
