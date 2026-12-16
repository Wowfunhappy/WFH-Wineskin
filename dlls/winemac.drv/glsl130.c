/*
 * WINESKIN: GLSL 1.30 on the legacy OpenGL context
 *
 * macOS's OpenGL 2.1 context compiles GLSL 1.20 only, with EXT_gpu_shader4: integer types and bit operations, flat
 * and noperspective varyings, fragment outputs declared "varying out" (bound with glBindFragDataLocationEXT),
 * gl_VertexID and gl_InstanceID, and the texture functions of each sampler kind (texture2DLod, texelFetch2D,
 * textureSize2D, texture2DOffset, texture2DGrad, shadow2DArray, ...). win32u presents legacy contexts as OpenGL 3.0
 * (opengl.c, current_legacy_context()), whose shading language is GLSL 1.30. glsl130_translate() makes a shader of
 * "#version 130" one of "#version 120" with EXT_gpu_shader4:
 *  - the source is preprocessed first (macros, conditions, __VERSION__ 130, a macro for each extension of the
 *    context), so that what macros stand for is translated where it is used; #extension, #pragma and #error lines
 *    stay where they are;
 *  - "in" and "out" at global scope become "attribute" and "varying" in a vertex shader, "varying" and
 *    "varying out" in a fragment shader; "smooth", the precision qualifiers and precision statements go; "uint" is
 *    "unsigned int";
 *  - a fragment output array ("varying out" takes no arrays) is a variable of the shader, and an output of its own for
 *    each element (GLSL130_OUTPUT_ELEMENT), which main() writes from the variable where it returns and where it ends;
 *    winemac's glBindFragDataLocation(), glGetFragDataLocation() and glLinkProgram() place the elements as GL places
 *    an array's (opengl.c, legacy_bind_frag_data_location());
 *  - the texture functions of 1.30 (texture(), textureProj(), textureLod(), textureOffset(), texelFetch(),
 *    textureGrad(), textureSize(), ...) call the function of the sampler's kind, found from the type of the argument
 *    (a uniform, a parameter, an element, a member of a structure of either kind); a shadow lookup gives its comparison
 *    as a float (x); a call for an argument of another type is to a function of the shader's own and stays;
 *  - trunc() is truncate(); roundEven(), the hyperbolic functions, isnan(), isinf(), modf() and mix() with a boolean
 *    selector are functions of the translated shader (wine_*); a constant whose value calls one of them, or uses such
 *    a constant, is a variable (GLSL 1.20 takes no call of a function of the shader in a constant expression, and takes
 *    any value for a variable, a global one too);
 *  - a switch statement is a chain of ifs: each case has the statements that run from its label to a break that
 *    leaves the switch, and a break inside an if or a block takes the statements after it into the branches that run
 *    on.
 * Lines and source strings keep their numbers in the compiler's messages (#line). Left as they are, so that the
 * shader fails to compile: gl_ClipDistance (the 2.1 compiler has only gl_ClipVertex), textureSize() of a shadow
 * sampler (the 2.1 compiler has none), an output array whose size is no number, a switch whose labels hold a "?:" or
 * that has statements before its first label, and a texture function whose argument is no variable (glsl130_translate()
 * says which in info->gaps).
 *
 * Copyright 2026 WFH Wineskin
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

#if 0
#pragma makedep unix
#endif

#ifndef GLSL130_STANDALONE
#include "config.h"
#include "macdrv.h"
#endif

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum token_type
{
    TOK_IDENT,
    TOK_NUMBER,
    TOK_PUNCT,
    TOK_OTHER,
    TOK_NEWLINE,
    TOK_DIRECTIVE,  /* a line passed on to the compiler: #extension, #pragma, #error */
    TOK_MARKER,     /* the end of a macro's expansion */
};

struct macro;

struct token
{
    const char *text;
    unsigned int len;
    unsigned char type;
    unsigned char space;     /* white space before it */
    unsigned char noexpand;  /* the name of a macro in its own expansion: never expanded */
    int line, string;
    struct macro *macro;     /* TOK_MARKER */
};

struct tokens
{
    struct token *t;
    size_t count, size;
};

struct macro
{
    struct macro *next;
    const char *name;
    unsigned int len;
    int nparams;            /* -1: an object-like macro */
    struct token *params;
    struct tokens body;
    int disabled;
};

struct chunk
{
    struct chunk *next;
    size_t used, size;
    char data[1];
};

struct type_entry
{
    struct type_entry *next;
    struct type_entry *scope_next;  /* the declaration before it in the same or an outer scope */
    const char *name;
    unsigned int len;
    const char *type;
    const char *owner;              /* the structure type of a member, NULL for a variable */
    int depth;                      /* the scope: 0 global (structure members too), 1 a function's, ... */
    int nonconst;                   /* a constant the translation declares without "const" (its value is no
                                       constant expression of GLSL 1.20) */
};

#define HASH_SIZE 256

struct state
{
    int fragment;
    int error;
    struct glsl130_info *info;
    struct chunk *chunks;
    struct macro *macros[HASH_SIZE];
    struct type_entry *types[HASH_SIZE];   /* the type of each declared name, the latest declaration in scope */
    struct type_entry *declared;           /* the declarations in scope, the latest first */
    struct type_entry *struct_names;
    const char *member_owner;              /* the structure whose members are being declared */
    int nonconst;                          /* the declarations being made are nonconst ones */
    unsigned int struct_count;
    unsigned int prelude;                  /* PRELUDE_* */
    int switch_count;
    int line_delta, line_string, string_override;  /* #line */
};

enum
{
    PRELUDE_ROUNDEVEN = 0x01,
    PRELUDE_SINH = 0x02,
    PRELUDE_COSH = 0x04,
    PRELUDE_TANH = 0x08,
    PRELUDE_ASINH = 0x10,
    PRELUDE_ACOSH = 0x20,
    PRELUDE_ATANH = 0x40,
    PRELUDE_ISNAN = 0x80,
    PRELUDE_ISINF = 0x100,
    PRELUDE_MODF = 0x200,
    PRELUDE_MIX = 0x400,
};

/* the line a "#line N" directive gives the next line */
#define LINE_DIRECTIVE_NEXT(n) ((n) + 1)

static void *arena_alloc(struct state *st, size_t size)
{
    struct chunk *c = st->chunks;

    size = (size + 15) & ~(size_t)15;
    if (!c || c->size - c->used < size)
    {
        size_t chunk_size = size > 65536 ? size : 65536;
        if (!(c = malloc(offsetof(struct chunk, data[chunk_size]))))
        {
            st->error = 1;
            return NULL;
        }
        c->size = chunk_size;
        c->used = 0;
        c->next = st->chunks;
        st->chunks = c;
    }
    c->used += size;
    return c->data + c->used - size;
}

static const char *arena_strdup(struct state *st, const char *s, size_t len)
{
    char *ret = arena_alloc(st, len + 1);
    if (!ret) return "";
    memcpy(ret, s, len);
    ret[len] = 0;
    return ret;
}

static void push_token(struct state *st, struct tokens *v, const struct token *t)
{
    if (v->count == v->size)
    {
        size_t size = v->size ? v->size * 2 : 256;
        struct token *new_t = realloc(v->t, size * sizeof(*new_t));
        if (!new_t)
        {
            st->error = 1;
            return;
        }
        v->t = new_t;
        v->size = size;
    }
    v->t[v->count++] = *t;
}

static void free_tokens(struct tokens *v)
{
    free(v->t);
    memset(v, 0, sizeof(*v));
}

static struct token make_token(unsigned char type, const char *text, int line, int string, int space)
{
    struct token t;

    memset(&t, 0, sizeof(t));
    t.type = type;
    t.text = text;
    t.len = strlen(text);
    t.line = line;
    t.string = string;
    t.space = space;
    return t;
}

static int tok_is(const struct token *t, const char *s)
{
    return t->type != TOK_NEWLINE && t->type != TOK_MARKER && t->len == strlen(s) && !memcmp(t->text, s, t->len);
}

static int tok_eq(const struct token *a, const struct token *b)
{
    return a->len == b->len && !memcmp(a->text, b->text, a->len);
}

static unsigned int hash_name(const char *s, unsigned int len)
{
    unsigned int h = 5381;
    while (len--) h = h * 33 + (unsigned char)*s++;
    return h % HASH_SIZE;
}

/***********************************************************************
 * Lexer
 */

static int is_ident_start(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_ident_char(char c)
{
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static void lex(struct state *st, const char *src, size_t len, const size_t *ends, int strings, struct tokens *out)
{
    static const char *const puncts3[] = {"<<=", ">>="};
    static const char *const puncts2[] = {"++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||", "^^", "+=", "-=",
                                          "*=", "/=", "%=", "&=", "|=", "^=", "##"};
    size_t i = 0, start;
    int line = 1, string = 0, space = 1;
    unsigned int k;

#define SYNC() while (string < strings - 1 && i >= ends[string]) { ++string; line = 1; }
    while (i < len)
    {
        struct token t;
        char c;

        SYNC();
        c = src[i];
        if (c == '\\' && i + 1 < len && (src[i + 1] == '\n' || (src[i + 1] == '\r' && i + 2 < len && src[i + 2] == '\n')))
        {
            i += src[i + 1] == '\n' ? 2 : 3;
            ++line;
            continue;
        }
        if (c == '\n')
        {
            t = make_token(TOK_NEWLINE, "\n", line, string, 0);
            push_token(st, out, &t);
            ++line;
            ++i;
            space = 1;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f')
        {
            space = 1;
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '/')
        {
            while (i < len && src[i] != '\n') ++i;
            space = 1;
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '*')
        {
            i += 2;
            while (i < len && !(src[i] == '*' && i + 1 < len && src[i + 1] == '/'))
            {
                SYNC();
                if (src[i] == '\n') ++line;
                ++i;
            }
            i = i < len ? i + 2 : len;
            space = 1;
            continue;
        }

        start = i;
        memset(&t, 0, sizeof(t));
        t.line = line;
        t.string = string;
        t.space = space;
        if (is_ident_start(c))
        {
            while (i < len && is_ident_char(src[i])) ++i;
            t.type = TOK_IDENT;
        }
        else if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < len && src[i + 1] >= '0' && src[i + 1] <= '9'))
        {
            while (i < len)
            {
                if ((src[i] == 'e' || src[i] == 'E') && i + 1 < len && (src[i + 1] == '+' || src[i + 1] == '-')) i += 2;
                else if (is_ident_char(src[i]) || src[i] == '.') ++i;
                else break;
            }
            t.type = TOK_NUMBER;
        }
        else
        {
            t.type = TOK_PUNCT;
            ++i;
            for (k = 0; k < sizeof(puncts3) / sizeof(puncts3[0]); ++k)
                if (len - start >= 3 && !memcmp(src + start, puncts3[k], 3)) i = start + 3;
            if (i == start + 1)
                for (k = 0; k < sizeof(puncts2) / sizeof(puncts2[0]); ++k)
                    if (len - start >= 2 && !memcmp(src + start, puncts2[k], 2)) i = start + 2;
            if (!strchr("+-*/%<>=!&|^~?:;,.()[]{}#", c)) t.type = TOK_OTHER;
        }
        t.text = arena_strdup(st, src + start, i - start);
        t.len = i - start;
        push_token(st, out, &t);
        space = 0;
    }
#undef SYNC
}

/***********************************************************************
 * Preprocessor
 */

static struct macro *find_macro(struct state *st, const struct token *t)
{
    struct macro *m;

    for (m = st->macros[hash_name(t->text, t->len)]; m; m = m->next)
        if (m->len == t->len && !memcmp(m->name, t->text, t->len)) return m;
    return NULL;
}

static void undefine(struct state *st, const struct token *name)
{
    struct macro **m;

    for (m = &st->macros[hash_name(name->text, name->len)]; *m; m = &(*m)->next)
    {
        if ((*m)->len == name->len && !memcmp((*m)->name, name->text, name->len))
        {
            struct macro *old = *m;
            *m = old->next;
            free_tokens(&old->body);
            free(old);
            return;
        }
    }
}

static void define_simple(struct state *st, const char *name, size_t len, const char *value)
{
    struct macro *m;
    struct token t;
    unsigned int h;

    if (!(m = calloc(1, sizeof(*m))))
    {
        st->error = 1;
        return;
    }
    m->name = arena_strdup(st, name, len);
    m->len = len;
    m->nparams = -1;
    t = make_token(TOK_NUMBER, value, 0, 0, 1);
    push_token(st, &m->body, &t);
    h = hash_name(m->name, m->len);
    m->next = st->macros[h];
    st->macros[h] = m;
}

/* #define: tokens after the directive's name */
static void define_macro(struct state *st, const struct token *t, size_t n)
{
    struct macro *m;
    size_t i = 1;
    unsigned int h;

    if (!n || t[0].type != TOK_IDENT)
    {
        st->error = 1;
        return;
    }
    undefine(st, &t[0]);
    if (!(m = calloc(1, sizeof(*m))))
    {
        st->error = 1;
        return;
    }
    m->name = t[0].text;
    m->len = t[0].len;
    m->nparams = -1;
    if (n > 1 && tok_is(&t[1], "(") && !t[1].space)
    {
        m->nparams = 0;
        m->params = arena_alloc(st, n * sizeof(*m->params));
        for (i = 2; i < n && !tok_is(&t[i], ")"); ++i)
        {
            if (t[i].type == TOK_IDENT && m->params) m->params[m->nparams++] = t[i];
            else if (!tok_is(&t[i], ",")) st->error = 1;
        }
        if (i == n) st->error = 1;
        ++i;
    }
    for (; i < n; ++i) push_token(st, &m->body, &t[i]);
    if (m->body.count) m->body.t[0].space = 1;
    h = hash_name(m->name, m->len);
    m->next = st->macros[h];
    st->macros[h] = m;
}

static void expand(struct state *st, const struct token *in, size_t n, struct tokens *out);

/* the tokens of a run are expanded from a stack (the last token is the next one) */
static struct token pop(struct tokens *stack)
{
    return stack->t[--stack->count];
}

static void push_reversed(struct state *st, struct tokens *stack, const struct token *t, size_t n)
{
    while (n--) push_token(st, stack, &t[n]);
}

static void expand_stack(struct state *st, struct tokens *stack, struct tokens *out)
{
    char buffer[16];

    while (stack->count && !st->error)
    {
        struct token t = pop(stack);
        struct macro *m;

        if (t.type == TOK_MARKER)
        {
            t.macro->disabled = 0;
            continue;
        }
        if (t.type != TOK_IDENT || t.noexpand)
        {
            push_token(st, out, &t);
            continue;
        }
        if (tok_is(&t, "__LINE__") || tok_is(&t, "__FILE__") || tok_is(&t, "__VERSION__"))
        {
            if (tok_is(&t, "__VERSION__")) strcpy(buffer, "130");
            else snprintf(buffer, sizeof(buffer), "%d", tok_is(&t, "__LINE__") ? t.line : t.string);
            t.type = TOK_NUMBER;
            t.text = arena_strdup(st, buffer, strlen(buffer));
            t.len = strlen(buffer);
            push_token(st, out, &t);
            continue;
        }
        if (!(m = find_macro(st, &t)))
        {
            push_token(st, out, &t);
            continue;
        }
        if (m->disabled)
        {
            t.noexpand = 1;
            push_token(st, out, &t);
            continue;
        }

        if (m->nparams < 0)
        {
            struct token marker = t;
            size_t i;

            marker.type = TOK_MARKER;
            marker.macro = m;
            push_token(st, stack, &marker);
            for (i = m->body.count; i--;)
            {
                struct token b = m->body.t[i];
                b.line = t.line;
                b.string = t.string;
                if (!i) b.space = t.space;
                push_token(st, stack, &b);
            }
            m->disabled = 1;
        }
        else
        {
            struct tokens args[64], expanded[64], result = {0};
            struct token marker = t;
            size_t i, j, k, top = stack->count;
            int depth = 0, nargs = 0;

            /* the name is a call only when an opening parenthesis follows it */
            while (top && stack->t[top - 1].type == TOK_MARKER) --top;
            if (!top || !tok_is(&stack->t[top - 1], "("))
            {
                push_token(st, out, &t);
                continue;
            }
            while (stack->count > top) { struct token mk = pop(stack); mk.macro->disabled = 0; }
            pop(stack);
            memset(args, 0, sizeof(args));
            memset(expanded, 0, sizeof(expanded));
            for (;;)
            {
                struct token a;

                if (!stack->count)
                {
                    st->error = 1;
                    break;
                }
                a = pop(stack);
                if (a.type == TOK_MARKER)
                {
                    a.macro->disabled = 0;
                    continue;
                }
                if (tok_is(&a, "(")) ++depth;
                else if (tok_is(&a, ")") && !depth--) break;
                else if (tok_is(&a, ",") && !depth)
                {
                    if (++nargs >= 64) st->error = 1;
                    continue;
                }
                if (nargs < 64) push_token(st, &args[nargs], &a);
            }
            ++nargs;
            if (nargs == 1 && !args[0].count && !m->nparams) nargs = 0;
            if (nargs != m->nparams) st->error = 1;
            for (i = 0; i < (size_t)nargs && i < 64 && !st->error; ++i)
                expand(st, args[i].t, args[i].count, &expanded[i]);
            for (i = 0; i < m->body.count && !st->error; ++i)
            {
                const struct token *b = &m->body.t[i];
                for (j = 0; j < (size_t)m->nparams; ++j)
                    if (b->type == TOK_IDENT && tok_eq(b, &m->params[j])) break;
                if (j < (size_t)m->nparams)
                {
                    for (k = 0; k < expanded[j].count; ++k)
                    {
                        struct token a = expanded[j].t[k];
                        if (!k) a.space = b->space;
                        push_token(st, &result, &a);
                    }
                }
                else
                {
                    struct token c = *b;
                    c.line = t.line;
                    c.string = t.string;
                    push_token(st, &result, &c);
                }
            }
            for (i = 0; i < result.count; ++i)
            {
                result.t[i].line = t.line;
                result.t[i].string = t.string;
            }
            if (result.count) result.t[0].space = t.space;
            marker.type = TOK_MARKER;
            marker.macro = m;
            push_token(st, stack, &marker);
            push_reversed(st, stack, result.t, result.count);
            m->disabled = 1;
            for (i = 0; i < 64; ++i)
            {
                free_tokens(&args[i]);
                free_tokens(&expanded[i]);
            }
            free_tokens(&result);
        }
    }
}

static void expand(struct state *st, const struct token *in, size_t n, struct tokens *out)
{
    struct tokens stack = {0};

    push_reversed(st, &stack, in, n);
    expand_stack(st, &stack, out);
    free_tokens(&stack);
}

/* #if expressions */
struct expr
{
    const struct token *t;
    size_t n, i;
    int error;
};

static long long expr_ternary(struct expr *e);

static long long expr_primary(struct expr *e)
{
    const struct token *t;

    if (e->i >= e->n)
    {
        e->error = 1;
        return 0;
    }
    t = &e->t[e->i++];
    if (tok_is(t, "("))
    {
        long long v = expr_ternary(e);
        if (e->i < e->n && tok_is(&e->t[e->i], ")")) ++e->i;
        else e->error = 1;
        return v;
    }
    if (tok_is(t, "-")) return -expr_primary(e);
    if (tok_is(t, "+")) return expr_primary(e);
    if (tok_is(t, "~")) return ~expr_primary(e);
    if (tok_is(t, "!")) return !expr_primary(e);
    if (t->type == TOK_NUMBER)
    {
        char buffer[64];
        size_t len = t->len < sizeof(buffer) - 1 ? t->len : sizeof(buffer) - 1;
        memcpy(buffer, t->text, len);
        buffer[len] = 0;
        return strtoll(buffer, NULL, 0);
    }
    if (t->type == TOK_IDENT) return 0;
    e->error = 1;
    return 0;
}

static int expr_binary_op(const struct token *t, int level)
{
    static const char *const levels[][5] =
    {
        {"||"}, {"&&"}, {"|"}, {"^"}, {"&"}, {"==", "!="}, {"<", ">", "<=", ">="}, {"<<", ">>"}, {"+", "-"},
        {"*", "/", "%"},
    };
    unsigned int i;

    for (i = 0; i < 5 && levels[level][i]; ++i)
        if (tok_is(t, levels[level][i])) return 1;
    return 0;
}

static long long expr_level(struct expr *e, int level)
{
    long long a, b;

    if (level == 10) return expr_primary(e);
    a = expr_level(e, level + 1);
    while (e->i < e->n && expr_binary_op(&e->t[e->i], level))
    {
        const struct token *op = &e->t[e->i++];
        b = expr_level(e, level + 1);
        if (tok_is(op, "||")) a = a || b;
        else if (tok_is(op, "&&")) a = a && b;
        else if (tok_is(op, "|")) a |= b;
        else if (tok_is(op, "^")) a ^= b;
        else if (tok_is(op, "&")) a &= b;
        else if (tok_is(op, "==")) a = a == b;
        else if (tok_is(op, "!=")) a = a != b;
        else if (tok_is(op, "<")) a = a < b;
        else if (tok_is(op, ">")) a = a > b;
        else if (tok_is(op, "<=")) a = a <= b;
        else if (tok_is(op, ">=")) a = a >= b;
        else if (tok_is(op, "<<")) a <<= (b & 63);
        else if (tok_is(op, ">>")) a >>= (b & 63);
        else if (tok_is(op, "+")) a += b;
        else if (tok_is(op, "-")) a -= b;
        else if (tok_is(op, "*")) a *= b;
        else if (!b) e->error = 1;
        else if (tok_is(op, "/")) a /= b;
        else a %= b;
    }
    return a;
}

static long long expr_ternary(struct expr *e)
{
    long long c = expr_level(e, 0), a, b;

    if (e->i >= e->n || !tok_is(&e->t[e->i], "?")) return c;
    ++e->i;
    a = expr_ternary(e);
    if (e->i < e->n && tok_is(&e->t[e->i], ":")) ++e->i;
    else e->error = 1;
    b = expr_ternary(e);
    return c ? a : b;
}

static int eval_condition(struct state *st, const struct token *t, size_t n)
{
    struct tokens resolved = {0}, expanded = {0};
    struct expr e;
    long long value;
    size_t i;

    for (i = 0; i < n; ++i)
    {
        if (tok_is(&t[i], "defined"))
        {
            struct token v = t[i];
            int paren = i + 1 < n && tok_is(&t[i + 1], "(");
            size_t name = i + 1 + paren;

            if (name >= n || t[name].type != TOK_IDENT)
            {
                st->error = 1;
                break;
            }
            v.type = TOK_NUMBER;
            v.text = find_macro(st, &t[name]) || tok_is(&t[name], "__LINE__") || tok_is(&t[name], "__FILE__")
                     || tok_is(&t[name], "__VERSION__") ? "1" : "0";
            v.len = 1;
            push_token(st, &resolved, &v);
            i = name + paren;
            continue;
        }
        push_token(st, &resolved, &t[i]);
    }
    expand(st, resolved.t, resolved.count, &expanded);
    e.t = expanded.t;
    e.n = expanded.count;
    e.i = 0;
    e.error = 0;
    value = expr_ternary(&e);
    if (e.error || e.i != e.n) st->error = 1;
    free_tokens(&resolved);
    free_tokens(&expanded);
    return value != 0;
}

static struct token directive_token(struct state *st, const struct token *hash, const struct token *t, size_t n)
{
    struct token d = *hash;
    size_t i, len = 1;
    char *text;

    for (i = 0; i < n; ++i) len += t[i].len + 1;
    if (!(text = arena_alloc(st, len + 1))) return d;
    strcpy(text, "#");
    for (i = 0; i < n; ++i)
    {
        if (i && t[i].space) strcat(text, " ");
        strncat(text, t[i].text, t[i].len);
    }
    d.type = TOK_DIRECTIVE;
    d.text = text;
    d.len = strlen(text);
    return d;
}

struct cond
{
    unsigned char active, done, parent, seen_else;
};

static void map_line(struct state *st, struct token *t)
{
    if (st->line_string == t->string)
    {
        t->line += st->line_delta;
        if (st->string_override >= 0) t->string = st->string_override;
    }
}

static void preprocess(struct state *st, struct tokens *in, struct tokens *out)
{
    struct cond conds[64];
    int depth = 0, active = 1, first = 1;
    size_t i = 0, j, k;

    while (i < in->count && !st->error)
    {
        struct token *t = &in->t[i];

        if (t->type == TOK_NEWLINE)
        {
            ++i;
            continue;
        }
        if (tok_is(t, "#") && (!i || in->t[i - 1].type == TOK_NEWLINE))
        {
            const struct token *d, *hash = t;
            size_t n;

            for (j = i + 1; j < in->count && in->t[j].type != TOK_NEWLINE; ++j) map_line(st, &in->t[j]);
            map_line(st, t);
            d = &in->t[i + 1];
            n = j - i - 1;
            i = j;
            if (!n) continue;
            if (d->type != TOK_IDENT)
            {
                if (active) st->error = 1;
                continue;
            }
            if (tok_is(d, "if") || tok_is(d, "ifdef") || tok_is(d, "ifndef"))
            {
                int value = 0;
                if (depth == 64)
                {
                    st->error = 1;
                    break;
                }
                if (active)
                {
                    if (tok_is(d, "if")) value = eval_condition(st, d + 1, n - 1);
                    else if (n < 2 || d[1].type != TOK_IDENT) st->error = 1;
                    else value = !!find_macro(st, &d[1]) == tok_is(d, "ifdef");
                }
                conds[depth].parent = active;
                conds[depth].active = active && value;
                conds[depth].done = conds[depth].active;
                conds[depth].seen_else = 0;
                active = conds[depth++].active;
            }
            else if (tok_is(d, "elif"))
            {
                if (!depth || conds[depth - 1].seen_else)
                {
                    st->error = 1;
                    break;
                }
                active = conds[depth - 1].parent && !conds[depth - 1].done && eval_condition(st, d + 1, n - 1);
                conds[depth - 1].active = active;
                if (active) conds[depth - 1].done = 1;
            }
            else if (tok_is(d, "else"))
            {
                if (!depth || conds[depth - 1].seen_else)
                {
                    st->error = 1;
                    break;
                }
                conds[depth - 1].seen_else = 1;
                active = conds[depth - 1].parent && !conds[depth - 1].done;
                conds[depth - 1].active = active;
                conds[depth - 1].done = 1;
            }
            else if (tok_is(d, "endif"))
            {
                if (!depth)
                {
                    st->error = 1;
                    break;
                }
                active = conds[--depth].parent;
            }
            else if (!active) continue;
            else if (tok_is(d, "define")) define_macro(st, d + 1, n - 1);
            else if (tok_is(d, "undef"))
            {
                if (n < 2 || d[1].type != TOK_IDENT) st->error = 1;
                else undefine(st, &d[1]);
            }
            else if (tok_is(d, "version"))
            {
                if (!first) st->error = 1;
            }
            else if (tok_is(d, "extension") || tok_is(d, "pragma") || tok_is(d, "error"))
            {
                struct token line = directive_token(st, hash, d, n);
                push_token(st, out, &line);
            }
            else if (tok_is(d, "line"))
            {
                struct tokens expanded = {0};
                expand(st, d + 1, n - 1, &expanded);
                if (!expanded.count || expanded.t[0].type != TOK_NUMBER) st->error = 1;
                else
                {
                    int line = strtol(expanded.t[0].text, NULL, 0);
                    /* the next line of the source string is LINE_DIRECTIVE_NEXT(line) */
                    st->line_string = hash->string;
                    st->line_delta += LINE_DIRECTIVE_NEXT(line) - (hash->line + 1);
                    if (expanded.count > 1 && expanded.t[1].type == TOK_NUMBER)
                        st->string_override = strtol(expanded.t[1].text, NULL, 0);
                }
                free_tokens(&expanded);
            }
            else st->error = 1;
            first = 0;
            continue;
        }

        first = 0;
        /* a run of lines without directives */
        for (j = i; j < in->count; ++j)
        {
            if (in->t[j].type == TOK_NEWLINE && j + 1 < in->count && tok_is(&in->t[j + 1], "#")) break;
            if (in->t[j].string != st->line_string)
            {
                st->line_string = -1;
                st->line_delta = 0;
                st->string_override = -1;
            }
            map_line(st, &in->t[j]);
        }
        if (active)
        {
            struct tokens run = {0};
            for (k = i; k < j; ++k)
                if (in->t[k].type != TOK_NEWLINE) push_token(st, &run, &in->t[k]);
            expand(st, run.t, run.count, out);
            free_tokens(&run);
        }
        i = j;
    }
    if (depth) st->error = 1;
}

/***********************************************************************
 * Types of declared names
 */

static const char *const basic_types[] =
{
    "void", "bool", "int", "uint", "float", "vec2", "vec3", "vec4", "bvec2", "bvec3", "bvec4", "ivec2", "ivec3",
    "ivec4", "uvec2", "uvec3", "uvec4", "mat2", "mat3", "mat4", "mat2x2", "mat2x3", "mat2x4", "mat3x2", "mat3x3",
    "mat3x4", "mat4x2", "mat4x3", "mat4x4",
};

struct sampler_kind
{
    const char *type;
    const char *suffix;
    int shadow;
};

static const struct sampler_kind sampler_kinds[] =
{
    {"sampler1D", "1D"}, {"sampler2D", "2D"}, {"sampler3D", "3D"}, {"samplerCube", "Cube"},
    {"sampler1DArray", "1DArray"}, {"sampler2DArray", "2DArray"}, {"sampler2DRect", "2DRect"},
    {"samplerBuffer", "Buffer"},
    {"isampler1D", "1D"}, {"isampler2D", "2D"}, {"isampler3D", "3D"}, {"isamplerCube", "Cube"},
    {"isampler1DArray", "1DArray"}, {"isampler2DArray", "2DArray"}, {"isampler2DRect", "2DRect"},
    {"isamplerBuffer", "Buffer"},
    {"usampler1D", "1D"}, {"usampler2D", "2D"}, {"usampler3D", "3D"}, {"usamplerCube", "Cube"},
    {"usampler1DArray", "1DArray"}, {"usampler2DArray", "2DArray"}, {"usampler2DRect", "2DRect"},
    {"usamplerBuffer", "Buffer"},
    {"sampler1DShadow", "1D", 1}, {"sampler2DShadow", "2D", 1}, {"samplerCubeShadow", "Cube", 1},
    {"sampler1DArrayShadow", "1DArray", 1}, {"sampler2DArrayShadow", "2DArray", 1},
    {"sampler2DRectShadow", "2DRect", 1},
};

static const struct sampler_kind *find_sampler_kind(const char *type)
{
    unsigned int i;

    if (!type) return NULL;
    for (i = 0; i < sizeof(sampler_kinds) / sizeof(sampler_kinds[0]); ++i)
        if (!strcmp(sampler_kinds[i].type, type)) return &sampler_kinds[i];
    return NULL;
}

/* the type name a token is, or NULL */
static const char *type_of_token(struct state *st, const struct token *t)
{
    struct type_entry *e;
    unsigned int i;

    if (t->type != TOK_IDENT) return NULL;
    for (i = 0; i < sizeof(basic_types) / sizeof(basic_types[0]); ++i)
        if (tok_is(t, basic_types[i])) return basic_types[i];
    for (i = 0; i < sizeof(sampler_kinds) / sizeof(sampler_kinds[0]); ++i)
        if (tok_is(t, sampler_kinds[i].type)) return sampler_kinds[i].type;
    for (e = st->struct_names; e; e = e->next)
        if (e->len == t->len && !memcmp(e->name, t->text, t->len)) return e->type;
    return NULL;
}

/* a variable, or a member of the structure type owner (members are in no scope: they stay for the whole shader) */
static void declare(struct state *st, const struct token *name, const char *type, int depth, const char *owner)
{
    struct type_entry *e = arena_alloc(st, sizeof(*e));
    unsigned int h = hash_name(name->text, name->len);

    if (!e) return;
    e->name = name->text;
    e->len = name->len;
    e->type = type;
    e->owner = owner;
    e->depth = owner ? 0 : depth;
    e->nonconst = !owner && st->nonconst;
    e->next = st->types[h];
    st->types[h] = e;
    e->scope_next = NULL;
    if (owner) return;
    e->scope_next = st->declared;
    st->declared = e;
}

/* the end of a scope: its declarations go */
static void leave_scope(struct state *st, int depth)
{
    while (st->declared && st->declared->depth > depth)
    {
        struct type_entry *e = st->declared, **entry;

        for (entry = &st->types[hash_name(e->name, e->len)]; *entry; entry = &(*entry)->next)
        {
            if (*entry != e) continue;
            *entry = e->next;
            break;
        }
        st->declared = e->scope_next;
    }
}

/* the variable a name is in the current scope */
static struct type_entry *find_variable(struct state *st, const struct token *name)
{
    struct type_entry *e;

    for (e = st->types[hash_name(name->text, name->len)]; e; e = e->next)
        if (!e->owner && e->len == name->len && !memcmp(e->name, name->text, name->len)) return e;
    return NULL;
}

static const char *declared_type(struct state *st, const struct token *name)
{
    struct type_entry *e = find_variable(st, name);

    return e ? e->type : NULL;
}

/* the type a swizzle of a vector gives ("xy" of a vec4: vec2), or NULL */
static const char *swizzle_type(const char *type, const struct token *member)
{
    static const char *const vectors[][5] =
    {
        {"", "float", "vec2", "vec3", "vec4"},
        {"", "int", "ivec2", "ivec3", "ivec4"},
        {"", "uint", "uvec2", "uvec3", "uvec4"},
        {"", "bool", "bvec2", "bvec3", "bvec4"},
    };
    static const char *const sets[] = {"xyzw", "rgba", "stpq"};
    unsigned int i, j, k, size;

    if (!type || !member->len || member->len > 4) return NULL;
    for (i = 0; i < 4; ++i)
        for (size = 2; size <= 4; ++size)
            if (!strcmp(type, vectors[i][size])) goto found;
    return NULL;
found:
    for (k = 0; k < 3; ++k)
    {
        for (j = 0; j < member->len; ++j)
            if (!memchr(sets[k], member->text[j], size)) break;
        if (j == member->len) return vectors[i][member->len];
    }
    return NULL;
}

/* the type of a member of a structure, or of a swizzle of a vector */
static const char *member_type(struct state *st, const char *type, const struct token *member)
{
    struct type_entry *e;

    if (!type) return NULL;
    for (e = st->types[hash_name(member->text, member->len)]; e; e = e->next)
        if (e->owner && !strcmp(e->owner, type) && e->len == member->len && !memcmp(e->name, member->text, member->len))
            return e->type;
    return swizzle_type(type, member);
}

/***********************************************************************
 * Translation
 */

/* the index of the parenthesis closing the one at open, or n */
static size_t matching(const struct token *t, size_t n, size_t open)
{
    int depth = 0;
    size_t i;

    for (i = open; i < n; ++i)
    {
        if (tok_is(&t[i], "(") || tok_is(&t[i], "[") || tok_is(&t[i], "{")) ++depth;
        else if ((tok_is(&t[i], ")") || tok_is(&t[i], "]") || tok_is(&t[i], "}")) && !--depth) return i;
    }
    return n;
}

/* the bounds of the arguments of a call whose opening parenthesis is at open; returns their number */
static int call_args(const struct token *t, size_t n, size_t open, size_t *starts, size_t *ends, int max)
{
    size_t close = matching(t, n, open), i;
    int count = 0, depth = 0;

    if (close == n) return -1;
    if (close == open + 1) return 0;
    starts[0] = open + 1;
    for (i = open + 1; i < close; ++i)
    {
        if (tok_is(&t[i], "(") || tok_is(&t[i], "[") || tok_is(&t[i], "{")) ++depth;
        else if (tok_is(&t[i], ")") || tok_is(&t[i], "]") || tok_is(&t[i], "}")) --depth;
        else if (!depth && tok_is(&t[i], ","))
        {
            if (count < max) ends[count] = i;
            if (++count < max) starts[count] = i + 1;
        }
    }
    if (count < max) ends[count] = close;
    return count + 1;
}

/* the type of what an argument names: a variable, an element of it, a member or a swizzle of it, ...; NULL for any
 * other expression */
static const char *arg_type(struct state *st, const struct token *t, size_t start, size_t end)
{
    const char *type = NULL;
    int depth = 0, named = 0;
    size_t i;

    while (end - start >= 2 && tok_is(&t[start], "(") && matching(t, end, start) == end - 1)
    {
        ++start;
        --end;
    }
    for (i = start; i < end; ++i)
    {
        if (tok_is(&t[i], "[") || tok_is(&t[i], "(")) ++depth;
        else if (tok_is(&t[i], "]") || tok_is(&t[i], ")")) --depth;
        else if (depth) continue;
        else if (t[i].type == TOK_IDENT)
        {
            if (i + 1 < end && tok_is(&t[i + 1], "(")) return NULL;
            if (!named) type = declared_type(st, &t[i]);
            else if (tok_is(&t[i - 1], ".")) type = member_type(st, type, &t[i]);
            else return NULL;
            if (!type) return NULL;
            named = 1;
        }
        else if (!tok_is(&t[i], ".")) return NULL;
    }
    return type;
}

static int is_bool_type(const char *type)
{
    return type && (!strcmp(type, "bool") || !strcmp(type, "bvec2") || !strcmp(type, "bvec3") || !strcmp(type, "bvec4"));
}

/* whether an argument is a boolean (the selector of mix()) */
static int arg_is_bool(struct state *st, const struct token *t, size_t start, size_t end)
{
    static const char *const bool_funcs[] =
    {
        "lessThan", "lessThanEqual", "greaterThan", "greaterThanEqual", "equal", "notEqual", "not", "isnan", "isinf",
        "bvec2", "bvec3", "bvec4", "bool",
    };
    static const char *const bool_ops[] = {"<", ">", "<=", ">=", "==", "!=", "&&", "||", "^^", "!"};
    int depth = 0;
    unsigned int k;
    size_t i;

    for (i = start; i < end; ++i)
    {
        if (tok_is(&t[i], "(") || tok_is(&t[i], "[")) ++depth;
        else if (tok_is(&t[i], ")") || tok_is(&t[i], "]")) --depth;
        else if (!depth)
        {
            if (tok_is(&t[i], "true") || tok_is(&t[i], "false")) return 1;
            for (k = 0; k < sizeof(bool_ops) / sizeof(bool_ops[0]); ++k)
                if (tok_is(&t[i], bool_ops[k])) return 1;
            if (i + 1 < end && tok_is(&t[i + 1], "("))
                for (k = 0; k < sizeof(bool_funcs) / sizeof(bool_funcs[0]); ++k)
                    if (tok_is(&t[i], bool_funcs[k])) return 1;
        }
    }
    return is_bool_type(arg_type(st, t, start, end));
}

static const char *const texture_funcs[] =
{
    "texture", "textureProj", "textureLod", "textureOffset", "textureProjOffset", "textureLodOffset", "textureProjLod",
    "textureProjLodOffset", "textureGrad", "textureGradOffset", "textureProjGrad", "textureProjGradOffset",
    "texelFetch", "texelFetchOffset", "textureSize",
};

/* the name EXT_gpu_shader4 gives a texture function of 1.30 for a sampler kind */
static const char *texture_name(struct state *st, const struct token *func, const struct sampler_kind *kind, int *reduce)
{
    char buffer[64];
    const char *rest;

    *reduce = 0;
    if (tok_is(func, "textureSize"))
        snprintf(buffer, sizeof(buffer), "textureSize%s", kind->suffix);
    else if (tok_is(func, "texelFetch") || tok_is(func, "texelFetchOffset"))
        snprintf(buffer, sizeof(buffer), "texelFetch%s%s", kind->suffix, tok_is(func, "texelFetchOffset") ? "Offset" : "");
    else
    {
        /* texture, textureProj, textureLodOffset, ...: the part after "texture" follows the kind */
        rest = func->text + 7;
        snprintf(buffer, sizeof(buffer), "%s%s%.*s", kind->shadow ? "shadow" : "texture", kind->suffix,
                 (int)(func->len - 7), rest);
        *reduce = kind->shadow;
    }
    return arena_strdup(st, buffer, strlen(buffer));
}

static int is_texture_func(const struct token *t)
{
    unsigned int i;

    for (i = 0; i < sizeof(texture_funcs) / sizeof(texture_funcs[0]); ++i)
        if (tok_is(t, texture_funcs[i])) return 1;
    return 0;
}

static const struct
{
    const char *name;
    unsigned int prelude;
}
prelude_funcs[] =
{
    {"roundEven", PRELUDE_ROUNDEVEN}, {"sinh", PRELUDE_SINH}, {"cosh", PRELUDE_COSH}, {"tanh", PRELUDE_TANH},
    {"asinh", PRELUDE_ASINH}, {"acosh", PRELUDE_ACOSH}, {"atanh", PRELUDE_ATANH}, {"isnan", PRELUDE_ISNAN},
    {"isinf", PRELUDE_ISINF}, {"modf", PRELUDE_MODF},
};

static struct token synth(struct state *st, const struct token *at, unsigned char type, const char *text, int space)
{
    return make_token(type, arena_strdup(st, text, strlen(text)), at->line, at->string, space);
}

/* the function of the prelude (PRELUDE_*) a call at t[i] stands for, or 0 */
static unsigned int helper_call(struct state *st, const struct token *t, size_t n, size_t i)
{
    size_t starts[3], ends[3];
    unsigned int k;

    if (t[i].type != TOK_IDENT || i + 1 >= n || !tok_is(&t[i + 1], "(") || (i && tok_is(&t[i - 1], "."))) return 0;
    for (k = 0; k < sizeof(prelude_funcs) / sizeof(prelude_funcs[0]); ++k)
        if (tok_is(&t[i], prelude_funcs[k].name)) return prelude_funcs[k].prelude;
    if (tok_is(&t[i], "mix") && call_args(t, n, i + 1, starts, ends, 3) == 3 && arg_is_bool(st, t, starts[2], ends[2]))
        return PRELUDE_MIX;
    return 0;
}

/* whether the declaration of constants at t[i] ("const") has a value that calls a function of the prelude or uses a
 * constant that is declared without "const": no constant expression of GLSL 1.20 */
static int nonconst_initializer(struct state *st, const struct token *t, size_t n, size_t i)
{
    struct type_entry *e;
    int depth = 0, value = 0;

    for (++i; i < n; ++i)
    {
        if (tok_is(&t[i], "(") || tok_is(&t[i], "[") || tok_is(&t[i], "{")) ++depth;
        else if (tok_is(&t[i], ")") || tok_is(&t[i], "]") || tok_is(&t[i], "}")) --depth;
        else if (!depth && tok_is(&t[i], ";")) break;
        else if (!depth && tok_is(&t[i], "=")) value = 1;
        else if (!depth && tok_is(&t[i], ",")) value = 0;
        else if (value && t[i].type == TOK_IDENT && !(i && tok_is(&t[i - 1], "."))
                 && (helper_call(st, t, n, i) || ((e = find_variable(st, &t[i])) && e->nonconst)))
            return 1;
    }
    return 0;
}

static void push_type(struct state *st, struct tokens *out, const struct token *type)
{
    struct token u = *type;

    if (tok_is(type, "uint")) u.text = "unsigned int";
    u.len = strlen(u.text);
    u.space = 1;
    push_token(st, out, &u);
}

/* the number of elements the brackets at t[open] give an array, or 0 (no number: a size of a constant's value, or none) */
static unsigned int array_size(const struct token *t, size_t n, size_t open)
{
    size_t close = matching(t, n, open), i;
    struct expr e;
    long long size;

    if (close == n || close == open + 1) return 0;
    for (i = open + 1; i < close; ++i)
        if (t[i].type != TOK_NUMBER && t[i].type != TOK_PUNCT) return 0;
    e.t = t + open + 1;
    e.n = close - open - 1;
    e.i = 0;
    e.error = 0;
    size = expr_ternary(&e);
    if (e.error || e.i != e.n || size <= 0 || size > 64) return 0;
    return size;
}

/* "out" at t[i], the outputs of a fragment shader: "varying out" each. An output array is a variable of the shader,
 * whose elements main() writes to outputs of their own (GLSL130_OUTPUT_ELEMENT) when it ends (add_output_writes()):
 * the 2.1 compiler takes no array of outputs. Returns the index of the declaration's end, or 0 when it is left to the
 * caller (no array in it, or an array of no known size). */
static size_t fragment_outputs(struct state *st, const struct token *t, size_t n, size_t i, struct tokens *out)
{
    struct glsl130_info *info = st->info;
    size_t type_at, names, k, end;
    unsigned int type_size = 0, size, element, count = info->output_array_count;
    int type_array = 0, arrays = 0, pass;
    const char *type;
    char buffer[96];

    for (k = i + 1; k < n && (tok_is(&t[k], "invariant") || tok_is(&t[k], "highp") || tok_is(&t[k], "mediump")
                              || tok_is(&t[k], "lowp")); ++k) {}
    if (k >= n || !(type = type_of_token(st, &t[k]))) return 0;
    type_at = k++;
    if (k < n && tok_is(&t[k], "["))
    {
        type_array = 1;
        type_size = array_size(t, n, k);
        k = matching(t, n, k) + 1;
    }
    names = k;
    for (end = k; end < n && !tok_is(&t[end], ";"); ++end)
        if (tok_is(&t[end], "[")) arrays = 1;
    if (end == n || (!arrays && !type_array)) return 0;

    /* the declarators: checked, then declared */
    for (pass = 0; pass < 2; ++pass)
    {
        for (k = names; k < end;)
        {
            const struct token *name = &t[k];
            int array = type_array;
            struct token x;

            if (name->type != TOK_IDENT) return 0;
            size = type_size;
            if (++k < end && tok_is(&t[k], "["))
            {
                array = 1;
                size = array_size(t, end, k);
                k = matching(t, end, k) + 1;
            }
            if (k < end && !tok_is(&t[k], ",")) return 0;
            ++k;
            if (!pass)
            {
                if (array && (!size || count++ == GLSL130_MAX_OUTPUT_ARRAYS
                              || name->len >= sizeof(info->output_arrays[0].name)))
                {
                    info->gaps |= GLSL130_GAP_OUTPUT_ARRAY;
                    return 0;
                }
                continue;
            }

            declare(st, name, type, 0, NULL);
            if (!array)
            {
                x = synth(st, &t[i], TOK_IDENT, "varying out", t[i].space);
                push_token(st, out, &x);
                push_type(st, out, &t[type_at]);
                push_token(st, out, name);
                x = synth(st, name, TOK_PUNCT, ";", 0);
                push_token(st, out, &x);
                continue;
            }
            memcpy(info->output_arrays[info->output_array_count].name, name->text, name->len);
            info->output_arrays[info->output_array_count].name[name->len] = 0;
            info->output_arrays[info->output_array_count++].size = size;
            for (element = 0; element < size; ++element)
            {
                x = synth(st, &t[i], TOK_IDENT, "varying out", 1);
                push_token(st, out, &x);
                push_type(st, out, &t[type_at]);
                snprintf(buffer, sizeof(buffer), GLSL130_OUTPUT_ELEMENT, (int)name->len, name->text, element);
                x = synth(st, name, TOK_IDENT, buffer, 1);
                push_token(st, out, &x);
                x = synth(st, name, TOK_PUNCT, ";", 0);
                push_token(st, out, &x);
            }
            push_type(st, out, &t[type_at]);
            push_token(st, out, name);
            x = synth(st, name, TOK_PUNCT, "[", 0);
            push_token(st, out, &x);
            snprintf(buffer, sizeof(buffer), "%u", size);
            x = synth(st, name, TOK_NUMBER, buffer, 0);
            push_token(st, out, &x);
            x = synth(st, name, TOK_PUNCT, "]", 0);
            push_token(st, out, &x);
            x = synth(st, name, TOK_PUNCT, ";", 0);
            push_token(st, out, &x);
        }
    }
    return end;
}

static void translate_tokens(struct state *st, struct tokens *in, struct tokens *out)
{
    const struct token *t = in->t;
    size_t n = in->count, i, k, struct_closed_at = (size_t)-1;
    const char *list_type = NULL;    /* the type of a list of declarations */
    const char *struct_type = NULL;  /* the structure being declared */
    int list_depth = 0, brace = 0, paren = 0, struct_brace = -1, struct_next = 0;
    unsigned char reduce_at[256];    /* a shadow lookup's closing parenthesis, by depth: add ".x)" */
    unsigned char lod_at[256];       /* textureSize() of a rectangle's closing parenthesis, by depth: add ", 0" */
    unsigned int prelude;
    char buffer[32];

    memset(reduce_at, 0, sizeof(reduce_at));
    memset(lod_at, 0, sizeof(lod_at));
    for (i = 0; i < n && !st->error; ++i)
    {
        struct token cur = t[i];
        const char *type;
        int is_call = i + 1 < n && tok_is(&t[i + 1], "(");
        int after_dot = i && tok_is(&t[i - 1], ".");

        if (cur.type == TOK_DIRECTIVE)
        {
            push_token(st, out, &cur);
            continue;
        }
        if (cur.type == TOK_PUNCT)
        {
            if (tok_is(&cur, "{"))
            {
                if (struct_next && struct_brace < 0)
                {
                    struct_brace = brace;
                    st->member_owner = struct_type;
                }
                struct_next = 0;
                ++brace;
            }
            else if (tok_is(&cur, "}"))
            {
                --brace;
                if (brace == struct_brace)
                {
                    struct_brace = -1;
                    st->member_owner = NULL;
                    struct_closed_at = i;
                }
                else leave_scope(st, brace);
            }
            else if (tok_is(&cur, "(")) ++paren;
            else if (tok_is(&cur, ")"))
            {
                if (paren > 0 && paren < 256 && lod_at[paren])
                {
                    struct token x = synth(st, &cur, TOK_PUNCT, ",", 0);
                    push_token(st, out, &x);
                    x = synth(st, &cur, TOK_NUMBER, "0", 1);
                    push_token(st, out, &x);
                    lod_at[paren] = 0;
                }
                push_token(st, out, &cur);
                if (paren > 0 && paren < 256 && reduce_at[paren])
                {
                    struct token x = synth(st, &cur, TOK_PUNCT, ".", 0);
                    push_token(st, out, &x);
                    x = synth(st, &cur, TOK_IDENT, "x", 0);
                    push_token(st, out, &x);
                    x = synth(st, &cur, TOK_PUNCT, ")", 0);
                    push_token(st, out, &x);
                    reduce_at[paren] = 0;
                }
                --paren;
                if (list_type && paren < list_depth) list_type = NULL;
                continue;
            }
            else if (tok_is(&cur, ";"))
            {
                list_type = NULL;
                st->nonconst = 0;
                /* the parameters of a function's declaration */
                if (!brace && !paren) leave_scope(st, 0);
            }
            else if (tok_is(&cur, ",") && list_type && paren == list_depth && i + 1 < n && t[i + 1].type == TOK_IDENT
                     && !type_of_token(st, &t[i + 1]) && i + 2 < n
                     && (tok_is(&t[i + 2], "=") || tok_is(&t[i + 2], ",") || tok_is(&t[i + 2], ";") || tok_is(&t[i + 2], "[")))
                declare(st, &t[i + 1], list_type, brace + (paren > 0), struct_brace >= 0 ? st->member_owner : NULL);
            if (tok_is(&cur, "}"))
            {
                list_type = NULL;
                /* the variables a structure's declaration declares after it */
                if (struct_closed_at == i)
                {
                    list_type = struct_type;
                    list_depth = paren;
                }
            }
            push_token(st, out, &cur);
            continue;
        }
        if (cur.type != TOK_IDENT)
        {
            push_token(st, out, &cur);
            continue;
        }

        if (tok_is(&cur, "precision"))
        {
            while (i < n && !tok_is(&t[i], ";")) ++i;
            continue;
        }
        if (tok_is(&cur, "highp") || tok_is(&cur, "mediump") || tok_is(&cur, "lowp") || tok_is(&cur, "smooth"))
            continue;
        if (tok_is(&cur, "const") && !paren && nonconst_initializer(st, t, n, i))
        {
            st->nonconst = 1;
            continue;
        }
        if ((tok_is(&cur, "in") || tok_is(&cur, "out")) && !brace && !paren)
        {
            struct token q = cur;

            if (st->fragment && tok_is(&cur, "out") && (k = fragment_outputs(st, t, n, i, out)))
            {
                i = k;
                continue;
            }
            if (tok_is(&cur, "in")) q.text = st->fragment ? "varying" : "attribute";
            else q.text = st->fragment ? "varying out" : "varying";
            q.len = strlen(q.text);
            push_token(st, out, &q);
            continue;
        }
        if (tok_is(&cur, "gl_ClipDistance")) st->info->gaps |= GLSL130_GAP_CLIP_DISTANCE;
        if (tok_is(&cur, "struct"))
        {
            struct_next = 1;
            if (i + 1 < n && t[i + 1].type == TOK_IDENT)
            {
                struct type_entry *e = arena_alloc(st, sizeof(*e));
                struct_type = arena_strdup(st, t[i + 1].text, t[i + 1].len);
                if (e)
                {
                    memset(e, 0, sizeof(*e));
                    e->name = t[i + 1].text;
                    e->len = t[i + 1].len;
                    e->type = struct_type;
                    e->next = st->struct_names;
                    st->struct_names = e;
                }
            }
            else
            {
                /* a structure without a name: one for its members and variables */
                snprintf(buffer, sizeof(buffer), " struct%u", st->struct_count++);
                struct_type = arena_strdup(st, buffer, strlen(buffer));
            }
        }

        /* declarations: a type, then a name (arrays: the brackets may come between), or the name after a structure */
        if (!after_dot && !is_call && i && struct_closed_at == i - 1 && !type_of_token(st, &cur))
            declare(st, &cur, struct_type, brace + (paren > 0), NULL);
        if (!after_dot && (type = type_of_token(st, &cur)) && !is_call)
        {
            k = i + 1;
            while (k < n && tok_is(&t[k], "[")) k = matching(t, n, k) + 1;
            if (k < n && t[k].type == TOK_IDENT && !(k + 1 < n && tok_is(&t[k + 1], "(")))
            {
                /* parameters belong to the function's scope */
                declare(st, &t[k], type, brace + (paren > 0), struct_brace >= 0 ? st->member_owner : NULL);
                list_type = type;
                list_depth = paren;
            }
        }

        if (tok_is(&cur, "uint"))
        {
            struct token u = cur;
            u.text = "unsigned int";
            u.len = strlen(u.text);
            push_token(st, out, &u);
            continue;
        }

        /* a call, not a function of the shader's own of that name being declared */
        if (is_call && !after_dot && is_texture_func(&cur) && !(i && type_of_token(st, &t[i - 1])))
        {
            size_t starts[8], ends[8];
            const struct sampler_kind *kind = NULL;
            int count = call_args(t, n, i + 1, starts, ends, 8), reduce;

            type = count >= 1 ? arg_type(st, t, starts[0], ends[0]) : NULL;
            if ((kind = find_sampler_kind(type)) && !(tok_is(&cur, "textureSize") && kind->shadow))
            {
                struct token f = cur;
                /* the 2.1 compiler's textureSize2DRect() takes a level, as for the other kinds */
                if (tok_is(&cur, "textureSize") && !strcmp(kind->suffix, "2DRect") && count == 1 && paren + 1 < 256)
                    lod_at[paren + 1] = 1;
                f.text = texture_name(st, &cur, kind, &reduce);
                f.len = strlen(f.text);
                if (reduce && paren + 1 < 256)
                {
                    struct token p = synth(st, &cur, TOK_PUNCT, "(", cur.space);
                    push_token(st, out, &p);
                    f.space = 0;
                    reduce_at[paren + 1] = 1;
                }
                push_token(st, out, &f);
                continue;
            }
            /* a function of the shader's own for a type of its own is left to it */
            if (kind) st->info->gaps |= GLSL130_GAP_SHADOW_SIZE;
            else if (!type) st->info->gaps |= GLSL130_GAP_SAMPLER;
        }

        if (is_call && !after_dot)
        {
            if (tok_is(&cur, "trunc"))
            {
                struct token f = cur;
                f.text = "truncate";
                f.len = strlen(f.text);
                push_token(st, out, &f);
                continue;
            }
            if ((prelude = helper_call(st, t, n, i)))
            {
                struct token f = cur;
                st->prelude |= prelude;
                snprintf(buffer, sizeof(buffer), "wine_%.*s", (int)cur.len, cur.text);
                f.text = arena_strdup(st, buffer, strlen(buffer));
                f.len = strlen(buffer);
                push_token(st, out, &f);
                continue;
            }
        }
        push_token(st, out, &cur);
    }
}

/* the body of main() in v: the indexes of its braces; 0 when the shader has none */
static int find_main(const struct tokens *v, size_t *open, size_t *close)
{
    const struct token *t = v->t;
    size_t n = v->count, i, j;
    int depth = 0;

    for (i = 0; i < n; ++i)
    {
        if (tok_is(&t[i], "{")) ++depth;
        else if (tok_is(&t[i], "}")) --depth;
        else if (!depth && tok_is(&t[i], "main") && i + 1 < n && tok_is(&t[i + 1], "("))
        {
            j = matching(t, n, i + 1) + 1;
            if (j >= n || !tok_is(&t[j], "{")) continue;
            *open = j;
            *close = matching(t, n, j);
            return *close < n;
        }
    }
    return 0;
}

static void push_output_writes(struct state *st, struct tokens *out, const struct token *at)
{
    const struct glsl130_info *info = st->info;
    unsigned int a, element;
    char buffer[96];

    for (a = 0; a < info->output_array_count; ++a)
    {
        const char *name = info->output_arrays[a].name;

        for (element = 0; element < info->output_arrays[a].size; ++element)
        {
            struct token x;

            snprintf(buffer, sizeof(buffer), GLSL130_OUTPUT_ELEMENT, (int)strlen(name), name, element);
            x = synth(st, at, TOK_IDENT, buffer, 1);
            push_token(st, out, &x);
            x = synth(st, at, TOK_PUNCT, "=", 1);
            push_token(st, out, &x);
            x = synth(st, at, TOK_IDENT, name, 1);
            push_token(st, out, &x);
            x = synth(st, at, TOK_PUNCT, "[", 0);
            push_token(st, out, &x);
            snprintf(buffer, sizeof(buffer), "%u", element);
            x = synth(st, at, TOK_NUMBER, buffer, 0);
            push_token(st, out, &x);
            x = synth(st, at, TOK_PUNCT, "]", 0);
            push_token(st, out, &x);
            x = synth(st, at, TOK_PUNCT, ";", 0);
            push_token(st, out, &x);
        }
    }
}

/* main() writes the elements of the output arrays to their outputs where it returns and where it ends */
static void add_output_writes(struct state *st, struct tokens *v)
{
    struct tokens result = {0};
    size_t open, close, i;

    if (!st->info->output_array_count || !find_main(v, &open, &close)) return;
    for (i = 0; i < v->count; ++i)
    {
        const struct token *t = &v->t[i];

        if (i == close) push_output_writes(st, &result, t);
        if (i > open && i < close && tok_is(t, "return"))
        {
            struct token x = synth(st, t, TOK_PUNCT, "{", t->space);
            push_token(st, &result, &x);
            push_output_writes(st, &result, t);
            for (; i < close && !tok_is(&v->t[i], ";"); ++i) push_token(st, &result, &v->t[i]);
            if (i < close) push_token(st, &result, &v->t[i]);
            x = synth(st, t, TOK_PUNCT, "}", 1);
            push_token(st, &result, &x);
            continue;
        }
        push_token(st, &result, t);
    }
    if (st->error)
    {
        free_tokens(&result);
        return;
    }
    free_tokens(v);
    *v = result;
}

/***********************************************************************
 * switch statements
 */

/* the index after the statement starting at i */
static size_t statement_end(const struct token *t, size_t n, size_t i)
{
    size_t j;

    if (i >= n) return n;
    if (tok_is(&t[i], "{")) return matching(t, n, i) + 1;
    if (tok_is(&t[i], "if"))
    {
        j = statement_end(t, n, matching(t, n, i + 1) + 1);
        if (j < n && tok_is(&t[j], "else")) j = statement_end(t, n, j + 1);
        return j;
    }
    if (tok_is(&t[i], "for") || tok_is(&t[i], "while")) return statement_end(t, n, matching(t, n, i + 1) + 1);
    if (tok_is(&t[i], "do"))
    {
        j = statement_end(t, n, i + 1);
        if (j < n && tok_is(&t[j], "while")) j = matching(t, n, j + 1) + 1;
        return j < n && tok_is(&t[j], ";") ? j + 1 : j;
    }
    if (tok_is(&t[i], "switch"))
    {
        j = matching(t, n, i + 1) + 1;
        return j < n ? matching(t, n, j) + 1 : n;
    }
    for (j = i; j < n; ++j)
    {
        if (tok_is(&t[j], "(") || tok_is(&t[j], "[") || tok_is(&t[j], "{")) j = matching(t, n, j);
        else if (tok_is(&t[j], ";")) return j + 1;
    }
    return n;
}

/* whether a statement holds a break that leaves the enclosing switch */
static int has_switch_break(const struct token *t, size_t start, size_t end)
{
    size_t i = start, j;

    while (i < end)
    {
        j = statement_end(t, end, i);
        if (tok_is(&t[i], "break")) return 1;
        if (tok_is(&t[i], "{"))
        {
            if (has_switch_break(t, i + 1, j - 1)) return 1;
        }
        else if (tok_is(&t[i], "if"))
        {
            size_t body = matching(t, end, i + 1) + 1, body_end = statement_end(t, end, body);
            if (has_switch_break(t, body, body_end)) return 1;
            if (body_end < j && tok_is(&t[body_end], "else") && has_switch_break(t, body_end + 1, j)) return 1;
        }
        i = j;
    }
    return 0;
}

struct range
{
    size_t start, end;
};

struct ranges
{
    struct range *r;
    size_t count, size;
};

static void push_range_item(struct state *st, struct ranges *list, size_t start, size_t end)
{
    if (list->count == list->size)
    {
        size_t size = list->size ? list->size * 2 : 16;
        struct range *r = realloc(list->r, size * sizeof(*r));
        if (!r)
        {
            st->error = 1;
            return;
        }
        list->r = r;
        list->size = size;
    }
    list->r[list->count].start = start;
    list->r[list->count++].end = end;
}

static void push_range(struct state *st, struct tokens *out, const struct token *t, size_t start, size_t end)
{
    size_t i;
    for (i = start; i < end; ++i) push_token(st, out, &t[i]);
}

static void push_synth(struct state *st, struct tokens *out, const struct token *at, const char *text)
{
    struct token w = synth(st, at, is_ident_start(text[0]) ? TOK_IDENT : TOK_PUNCT, text, 1);
    push_token(st, out, &w);
}

/* the statements of a statement: those of a block, or the statement itself */
static void push_statements(struct state *st, struct ranges *list, const struct token *t, size_t start, size_t end)
{
    size_t j;

    if (!tok_is(&t[start], "{"))
    {
        push_range_item(st, list, start, end);
        return;
    }
    for (j = start + 1; j < end - 1; j = statement_end(t, end - 1, j))
        push_range_item(st, list, j, statement_end(t, end - 1, j));
}

#define SWITCH_MAX_TOKENS (1 << 20)

/* the statements of a case as they run from it: up to a break that leaves the switch. A statement with such a break
 * inside an if or a block takes the statements after it into each of its branches, which run on in it. */
static void emit_sequence(struct state *st, const struct token *t, const struct range *items, size_t count, struct tokens *out)
{
    size_t k;

    for (k = 0; k < count && !st->error; ++k)
    {
        size_t s = items[k].start, e = items[k].end;
        struct ranges inner = {0};

        if (out->count > SWITCH_MAX_TOKENS)
        {
            st->error = 1;
            return;
        }
        if (tok_is(&t[s], "break")) return;
        if (!has_switch_break(t, s, e))
        {
            push_range(st, out, t, s, e);
            if (tok_is(&t[s], "return") || tok_is(&t[s], "discard") || tok_is(&t[s], "continue")) return;
            continue;
        }
        if (tok_is(&t[s], "{"))
        {
            push_statements(st, &inner, t, s, e);
            for (++k; k < count; ++k) push_range_item(st, &inner, items[k].start, items[k].end);
            push_synth(st, out, &t[s], "{");
            emit_sequence(st, t, inner.r, inner.count, out);
            push_synth(st, out, &t[s], "}");
        }
        else if (tok_is(&t[s], "if"))
        {
            size_t close = matching(t, e, s + 1), body_end = statement_end(t, e, close + 1), rest;

            push_range(st, out, t, s, close + 1);
            push_synth(st, out, &t[s], "{");
            push_statements(st, &inner, t, close + 1, body_end);
            for (rest = k + 1; rest < count; ++rest) push_range_item(st, &inner, items[rest].start, items[rest].end);
            emit_sequence(st, t, inner.r, inner.count, out);
            push_synth(st, out, &t[s], "}");
            push_synth(st, out, &t[s], "else");
            push_synth(st, out, &t[s], "{");
            inner.count = 0;
            if (body_end < e && tok_is(&t[body_end], "else")) push_statements(st, &inner, t, body_end + 1, e);
            for (rest = k + 1; rest < count; ++rest) push_range_item(st, &inner, items[rest].start, items[rest].end);
            emit_sequence(st, t, inner.r, inner.count, out);
            push_synth(st, out, &t[s], "}");
        }
        else st->error = 1;
        free(inner.r);
        return;
    }
}

/* switch (selector) { body } at t[i] becomes a chain of ifs; returns 0 when it is left as it is */
static int rewrite_switch(struct state *st, struct tokens *v, size_t i)
{
    const struct token *t = v->t;
    size_t n = v->count, sel_open = i + 1, sel_close, open, close, j, k;
    struct ranges items = {0}, labels = {0};
    struct tokens out = {0};
    int side_effects = 0, first = 1, saved_error = st->error, pass;
    char name[32];

    if (sel_open >= n || !tok_is(&t[sel_open], "(")) return 0;
    sel_close = matching(t, n, sel_open);
    open = sel_close + 1;
    if (open >= n || !tok_is(&t[open], "{")) return 0;
    close = matching(t, n, open);
    if (close >= n) return 0;

    /* the body: labels (case ...: / default:) and statements, in order */
    for (j = open + 1; j < close && !st->error;)
    {
        if (tok_is(&t[j], "case") || tok_is(&t[j], "default"))
        {
            for (k = j; k < close && !tok_is(&t[k], ":"); ++k)
                if (tok_is(&t[k], "?")) goto fail;
            if (k == close) goto fail;
            push_range_item(st, &labels, j, k);
            push_range_item(st, &items, j, k + 1);
            j = k + 1;
            continue;
        }
        if (!items.count) goto fail;
        k = statement_end(t, close, j);
        push_range_item(st, &items, j, k);
        j = k;
    }
    if (st->error) goto fail;

    for (j = sel_open + 1; j < sel_close; ++j)
        if (tok_is(&t[j], "=") || tok_is(&t[j], "+=") || tok_is(&t[j], "-=") || tok_is(&t[j], "*=")
            || tok_is(&t[j], "/=") || tok_is(&t[j], "%=") || tok_is(&t[j], "<<=") || tok_is(&t[j], ">>=")
            || tok_is(&t[j], "&=") || tok_is(&t[j], "|=") || tok_is(&t[j], "^=") || tok_is(&t[j], "++")
            || tok_is(&t[j], "--"))
            side_effects = 1;

    snprintf(name, sizeof(name), "wine_switch%d", st->switch_count++);
    push_synth(st, &out, &t[i], "{");
    if (side_effects)
    {
        /* the selector once, in a variable of the labels' type */
        const char *type = "int", *declared;
        struct token d;

        for (k = 0; k < labels.count; ++k)
            for (j = labels.r[k].start; j < labels.r[k].end; ++j)
            {
                if (t[j].type == TOK_NUMBER && (t[j].text[t[j].len - 1] == 'u' || t[j].text[t[j].len - 1] == 'U'))
                    type = "unsigned int";
                else if (t[j].type == TOK_IDENT && (declared = declared_type(st, &t[j])) && !strcmp(declared, "uint"))
                    type = "unsigned int";
            }
        push_synth(st, &out, &t[i], type);
        d = synth(st, &t[i], TOK_IDENT, name, 1);
        push_token(st, &out, &d);
        push_synth(st, &out, &t[i], "=");
        push_range(st, &out, t, sel_open, sel_close + 1);
        push_synth(st, &out, &t[i], ";");
    }

    /* the cases' conditions in order, then the default */
    for (pass = 0; pass < 2; ++pass)
    {
        for (k = 0; k < items.count; ++k)
        {
            size_t g = k, entry;
            int is_default = 0, label_first = 1;

            if (!tok_is(&t[items.r[k].start], "case") && !tok_is(&t[items.r[k].start], "default")) continue;
            if (k && (tok_is(&t[items.r[k - 1].start], "case") || tok_is(&t[items.r[k - 1].start], "default"))) continue;
            for (entry = g; entry < items.count && (tok_is(&t[items.r[entry].start], "case")
                                                    || tok_is(&t[items.r[entry].start], "default")); ++entry)
                if (tok_is(&t[items.r[entry].start], "default")) is_default = 1;
            if (is_default != pass) continue;

            if (!first) push_synth(st, &out, &t[i], "else");
            if (!is_default)
            {
                push_synth(st, &out, &t[i], "if");
                push_synth(st, &out, &t[i], "(");
                for (j = g; j < entry; ++j)
                {
                    const struct range *l = &items.r[j];
                    struct token d;

                    if (!tok_is(&t[l->start], "case")) continue;
                    if (!label_first) push_synth(st, &out, &t[l->start], "||");
                    push_synth(st, &out, &t[l->start], "(");
                    if (side_effects)
                    {
                        d = synth(st, &t[l->start], TOK_IDENT, name, 0);
                        push_token(st, &out, &d);
                    }
                    else push_range(st, &out, t, sel_open, sel_close + 1);
                    push_synth(st, &out, &t[l->start], "==");
                    push_synth(st, &out, &t[l->start], "(");
                    push_range(st, &out, t, l->start + 1, l->end - 1);
                    push_synth(st, &out, &t[l->start], ")");
                    push_synth(st, &out, &t[l->start], ")");
                    label_first = 0;
                }
                if (label_first)
                {
                    push_synth(st, &out, &t[i], "false");
                }
                push_synth(st, &out, &t[i], ")");
            }
            push_synth(st, &out, &t[i], "{");
            {
                struct ranges seq = {0};
                for (j = entry; j < items.count; ++j)
                    if (!tok_is(&t[items.r[j].start], "case") && !tok_is(&t[items.r[j].start], "default"))
                        push_range_item(st, &seq, items.r[j].start, items.r[j].end);
                emit_sequence(st, t, seq.r, seq.count, &out);
                free(seq.r);
            }
            push_synth(st, &out, &t[i], "}");
            first = 0;
        }
    }
    push_synth(st, &out, &t[close], "}");
    if (st->error) goto fail;

    /* the chain in the switch's place */
    {
        struct tokens result = {0};
        push_range(st, &result, v->t, 0, i);
        push_range(st, &result, out.t, 0, out.count);
        push_range(st, &result, v->t, close + 1, n);
        if (st->error)
        {
            free_tokens(&result);
            goto fail;
        }
        free_tokens(v);
        *v = result;
    }
    free_tokens(&out);
    free(items.r);
    free(labels.r);
    return 1;

fail:
    free_tokens(&out);
    free(items.r);
    free(labels.r);
    st->error = saved_error;
    return 0;
}

static void rewrite_switches(struct state *st, struct tokens *v)
{
    size_t i = v->count;

    /* the last switch holds no other: inner switches are rewritten first */
    while (i-- && !st->error)
    {
        if (!tok_is(&v->t[i], "switch")) continue;
        if (!rewrite_switch(st, v, i)) st->info->gaps |= GLSL130_GAP_SWITCH;
    }
}

/***********************************************************************
 * Output
 */

struct buffer
{
    char *data;
    size_t len, size;
    int error;
};

static void append(struct buffer *b, const char *s, size_t len)
{
    if (b->len + len + 1 > b->size)
    {
        size_t size = b->size ? b->size * 2 : 4096;
        char *data;
        while (size < b->len + len + 1) size *= 2;
        if (!(data = realloc(b->data, size)))
        {
            b->error = 1;
            return;
        }
        b->data = data;
        b->size = size;
    }
    memcpy(b->data + b->len, s, len);
    b->len += len;
    b->data[b->len] = 0;
}

static void appendf(struct buffer *b, const char *format, ...)
{
    char text[256];
    va_list args;

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    append(b, text, strlen(text));
}

static const char *const vector_types[] = {"float", "vec2", "vec3", "vec4"};
static const char *const bool_types[] = {"bool", "bvec2", "bvec3", "bvec4"};

static void write_prelude(struct buffer *b, unsigned int prelude)
{
    static const char components[] = "xyzw";
    int n, c;

    for (n = 0; n < 4; ++n)
    {
        const char *T = vector_types[n], *B = bool_types[n];

        if (prelude & PRELUDE_ROUNDEVEN)
        {
            if (!n)
                appendf(b, "float wine_roundEven(float x) { float f = floor(x), d = x - f; "
                        "return d > 0.5 || (d == 0.5 && mod(f, 2.0) != 0.0) ? f + 1.0 : f; }\n");
            else
            {
                appendf(b, "%s wine_roundEven(%s x) { return %s(", T, T, T);
                for (c = 0; c <= n; ++c) appendf(b, "%swine_roundEven(x.%c)", c ? ", " : "", components[c]);
                append(b, "); }\n", 5);
            }
        }
        if (prelude & PRELUDE_SINH) appendf(b, "%s wine_sinh(%s x) { return (exp(x) - exp(-x)) * 0.5; }\n", T, T);
        if (prelude & PRELUDE_COSH) appendf(b, "%s wine_cosh(%s x) { return (exp(x) + exp(-x)) * 0.5; }\n", T, T);
        if (prelude & PRELUDE_TANH)
            appendf(b, "%s wine_tanh(%s x) { %s e = exp(-2.0 * abs(x)); return sign(x) * (1.0 - e) / (1.0 + e); }\n",
                    T, T, T);
        if (prelude & PRELUDE_ASINH)
            appendf(b, "%s wine_asinh(%s x) { return log(x + sqrt(x * x + 1.0)); }\n", T, T);
        if (prelude & PRELUDE_ACOSH) appendf(b, "%s wine_acosh(%s x) { return log(x + sqrt(x * x - 1.0)); }\n", T, T);
        if (prelude & PRELUDE_ATANH)
            appendf(b, "%s wine_atanh(%s x) { return 0.5 * log((1.0 + x) / (1.0 - x)); }\n", T, T);
        if (prelude & PRELUDE_ISNAN)
            appendf(b, "%s wine_isnan(%s x) { return %s; }\n", B, T, n ? "notEqual(x, x)" : "x != x");
        /* infinite: beyond the largest float */
        if ((prelude & PRELUDE_ISINF) && !n) appendf(b, "bool wine_isinf(float x) { return abs(x) > 3.40282347e38; }\n");
        else if (prelude & PRELUDE_ISINF)
            appendf(b, "%s wine_isinf(%s x) { return greaterThan(abs(x), %s(3.40282347e38)); }\n", B, T, T);
        if (prelude & PRELUDE_MODF)
            appendf(b, "%s wine_modf(%s x, out %s i) { i = truncate(x); return x - i; }\n", T, T, T);
        if (prelude & PRELUDE_MIX)
        {
            appendf(b, "%s wine_mix(%s x, %s y, %s a) { return ", T, T, T, B);
            if (!n) append(b, "a ? y : x; }\n", strlen("a ? y : x; }\n"));
            else
            {
                appendf(b, "%s(", T);
                for (c = 0; c <= n; ++c)
                    appendf(b, "%sa.%c ? y.%c : x.%c", c ? ", " : "", components[c], components[c], components[c]);
                append(b, "); }\n", 5);
            }
        }
    }
}

/* each token goes on the line it has in the source, as far as the output allows: a token of a later source line
 * starts a new line, after blank lines or a #line directive; one of the same or an earlier line (a switch's copies)
 * follows on the line being written */
static void write_output(struct state *st, struct tokens *v, struct buffer *b)
{
    static const char header[] = "#version 120\n#extension GL_EXT_gpu_shader4 : enable\n";
    int line = 3, string = 0, prev_line = 0, at_line_start = 1, prelude_done = 0;
    size_t i, k;

    append(b, header, strlen(header));
    for (i = 0; i < v->count; ++i)
    {
        const struct token *t = &v->t[i];

        if (t->type != TOK_DIRECTIVE && !prelude_done)
        {
            prelude_done = 1;
            if (st->prelude)
            {
                size_t before = b->len;
                if (!at_line_start) append(b, "\n", 1);
                write_prelude(b, st->prelude);
                for (k = before; k < b->len; ++k)
                    if (b->data[k] == '\n') ++line;
                at_line_start = 1;
            }
        }
        if (t->string != string || t->line > prev_line || t->type == TOK_DIRECTIVE)
        {
            if (!at_line_start)
            {
                append(b, "\n", 1);
                ++line;
                at_line_start = 1;
            }
            if (t->string == string && t->line >= line && t->line - line <= 16)
            {
                while (line < t->line)
                {
                    append(b, "\n", 1);
                    ++line;
                }
            }
            else if (t->string != string || t->line != line)
            {
                appendf(b, "#line %d %d\n", t->line - LINE_DIRECTIVE_NEXT(0), t->string);
                line = t->line;
                string = t->string;
            }
            prev_line = t->line;
        }
        if (t->type == TOK_DIRECTIVE)
        {
            append(b, t->text, t->len);
            append(b, "\n", 1);
            ++line;
            continue;
        }
        if (!at_line_start && (t->space || (b->len && is_ident_char(b->data[b->len - 1]) && is_ident_char(t->text[0]))))
            append(b, " ", 1);
        append(b, t->text, t->len);
        at_line_start = 0;
    }
    append(b, "\n", 1);
}

/***********************************************************************
 *              glsl130_is_shader
 *
 * Whether the source strings start with "#version 130" (after white space and comments), without lexing them.
 */
int glsl130_is_shader(const char *const *strings, const int *lengths, int count)
{
    static const char *const words[] = {"#", "version", "130"};
    unsigned int word = 0, matched = 0;
    int s, comment = 0;  /* 1: //, 2: */
    char prev = 0;

    for (s = 0; s < count; ++s)
    {
        size_t len, i;

        if (!strings[s]) continue;
        len = lengths && lengths[s] >= 0 ? (size_t)lengths[s] : strlen(strings[s]);
        for (i = 0; i < len; ++i)
        {
            char c = strings[s][i];

            if (comment == 1)
            {
                if (c == '\n') comment = 0;
            }
            else if (comment == 2)
            {
                if (prev == '*' && c == '/') comment = 0, c = 0;
            }
            else if (matched && word < 3 && c == words[word][matched])
            {
                if (!words[word][++matched])
                {
                    ++word;
                    matched = 0;
                    if (word == 3) return i + 1 == len || !is_ident_char(strings[s][i + 1]);
                }
            }
            else if (matched) return 0;
            else if (prev == '/' && c == '*') comment = 2, c = 0;
            else if (prev == '/' && c == '/') comment = 1;
            else if (c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') {}
            else if (word < 3 && c == words[word][0])
            {
                if (word && !(prev == ' ' || prev == '\t' || prev == '#')) return 0;
                if (!words[word][matched = 1])
                {
                    ++word;
                    matched = 0;
                }
            }
            else return 0;
            prev = c;
        }
    }
    return 0;
}

/***********************************************************************
 *              glsl130_translate
 *
 * The shader of the given source strings in GLSL 1.20 with EXT_gpu_shader4 if it is a shader of "#version 130",
 * NULL otherwise (or when its preprocessing fails: the compiler reports the shader as it is). fragment: a fragment
 * shader rather than a vertex shader. extensions: the context's extensions, each a macro of the preprocessor.
 * info: what is left as it is (GLSL130_GAP_*) and the output arrays. The result is freed with free().
 */
char *glsl130_translate(const char *const *strings, const int *lengths, int count, int fragment,
                        const char *extensions, struct glsl130_info *info)
{
    struct state st;
    struct tokens lexed = {0}, preprocessed = {0}, translated = {0};
    struct buffer b = {0};
    size_t total = 0, *ends, i;
    char *source;
    int s;

    memset(info, 0, sizeof(*info));
    if (count <= 0) return NULL;
    if (!(ends = malloc(count * sizeof(*ends)))) return NULL;
    for (s = 0; s < count; ++s)
    {
        total += strings[s] ? (lengths && lengths[s] >= 0 ? (size_t)lengths[s] : strlen(strings[s])) : 0;
        ends[s] = total;
    }
    if (!(source = malloc(total + 1)))
    {
        free(ends);
        return NULL;
    }
    for (s = 0, total = 0; s < count; ++s)
    {
        size_t len = ends[s] - total;
        if (len) memcpy(source + total, strings[s], len);
        total += len;
    }
    source[total] = 0;

    memset(&st, 0, sizeof(st));
    st.fragment = fragment;
    st.info = info;
    st.line_string = -1;
    st.string_override = -1;
    lex(&st, source, total, ends, count, &lexed);

    /* only a shader that starts with #version 130 */
    for (i = 0; i < lexed.count && lexed.t[i].type == TOK_NEWLINE; ++i) {}
    if (st.error || i + 2 >= lexed.count || !tok_is(&lexed.t[i], "#") || !tok_is(&lexed.t[i + 1], "version")
        || !tok_is(&lexed.t[i + 2], "130") || (i + 3 < lexed.count && lexed.t[i + 3].type != TOK_NEWLINE))
        goto done;

    if (extensions)
    {
        const char *p = extensions, *e;
        while (*p)
        {
            while (*p == ' ') ++p;
            for (e = p; *e && *e != ' '; ++e) {}
            if (e > p && !memcmp(p, "GL_", 3)) define_simple(&st, p, e - p, "1");
            p = e;
        }
    }
    preprocess(&st, &lexed, &preprocessed);
    if (st.error) goto done;
    translate_tokens(&st, &preprocessed, &translated);
    if (st.error) goto done;
    add_output_writes(&st, &translated);
    if (st.error) goto done;
    rewrite_switches(&st, &translated);
    if (st.error) goto done;
    write_output(&st, &translated, &b);
    if (b.error)
    {
        free(b.data);
        b.data = NULL;
    }

done:
    free_tokens(&lexed);
    free_tokens(&preprocessed);
    free_tokens(&translated);
    for (i = 0; i < HASH_SIZE; ++i)
    {
        while (st.macros[i])
        {
            struct macro *m = st.macros[i];
            st.macros[i] = m->next;
            free_tokens(&m->body);
            free(m);
        }
    }
    while (st.chunks)
    {
        struct chunk *c = st.chunks;
        st.chunks = c->next;
        free(c);
    }
    free(source);
    free(ends);
    return st.error ? (free(b.data), NULL) : b.data;
}
