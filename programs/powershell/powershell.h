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

#define COBJMACROS
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <winternl.h>
#include <winsvc.h>
#include <sddl.h>
#include <wincrypt.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shlobj.h>
#include <oleauto.h>
#include <wininet.h>
#include "wine/debug.h"

struct node;
struct parameter;
struct re_inst;
struct scope;
struct sink;
struct call;
struct cmdlet;
struct pipeline;
struct regex;
struct value;

/* growing text */
struct text
{
    WCHAR *s;
    size_t len, size;
};

enum value_type
{
    V_NULL, V_BOOL, V_CHAR, V_INT, V_DOUBLE, V_STRING, V_DATE, V_SPAN, V_ARRAY, V_HASH, V_OBJECT, V_BLOCK, V_TYPE, V_COM
};

enum int_kind { I_INT32, I_INT64, I_BYTE, I_SBYTE, I_INT16, I_UINT16, I_UINT32, I_UINT64 };

enum float_kind { F_DOUBLE, F_SINGLE, F_DECIMAL };

enum date_kind { D_UNSPECIFIED, D_UTC, D_LOCAL };

/* an enumeration: "Name=1,Other=2"; names without a value follow the one before them */
struct enumeration
{
    const WCHAR *name;
    const WCHAR *members;
    BOOL flags;
};

struct property
{
    const WCHAR *name;
    struct value *value;        /* P_GETTER, P_METHOD: the script block */
    enum { P_NOTE, P_GETTER, P_METHOD } kind;
    BOOL hidden;                /* a hidden member of a script class */
};

struct entry
{
    struct value *key;
    struct value *value;
};

/* what the members of a class without stored properties are */
struct class
{
    const WCHAR *names;         /* its properties, separated by '|' */
    struct value *(*get)( struct value *obj, const WCHAR *name );       /* NULL: no such property */
};

struct object
{
    struct property *props;
    unsigned int count, size;
    const struct class *class;
    WCHAR *text;                /* path, key name...: what ToString() returns, or NULL */
    void *data;                 /* of the class */
    LONGLONG num;               /* of the class */
};

struct value
{
    BYTE type;                          /* enum value_type */
    BYTE kind;                          /* enum int_kind, float_kind, date_kind */
    BYTE list;                          /* V_ARRAY: an ArrayList or List<>, which can grow */
    BYTE ordered;                       /* V_HASH */
    const WCHAR *class_name;            /* V_OBJECT: the .NET type; V_ARRAY, V_HASH: the type if it is not the usual one */
    const struct enumeration *enumeration;      /* V_INT */
    union
    {
        LONGLONG i;                     /* V_BOOL, V_CHAR, V_INT; V_DATE, V_SPAN: ticks of 100 ns */
        double d;                       /* V_DOUBLE */
        struct { WCHAR *s; size_t len; };       /* V_STRING; V_TYPE: the type's name */
        struct
        {
            struct value **items;       /* V_ARRAY */
            BYTE *bytes;                /* V_ARRAY: a byte[], instead of items */
            unsigned int count, size;
        };
        struct
        {
            struct entry *entries;      /* V_HASH, in insertion order */
            int *buckets;               /* V_HASH: 2 * hash_size entry numbers + 1, open addressing */
            unsigned int hash_count, hash_size;
        };
        struct object *obj;             /* V_OBJECT */
        struct { struct node *block; struct value *block_this; };       /* V_BLOCK; the object a method is called on */
        IDispatch *com;                 /* V_COM */
    };
};

enum flow { FLOW_NONE, FLOW_BREAK, FLOW_CONTINUE, FLOW_RETURN, FLOW_EXIT, FLOW_ERROR, FLOW_STOP };

/* the evaluation's state; protect() restores it */
struct context
{
    struct scope *scope;
    struct call *call;          /* the running command */
    struct node *node;          /* the running command or expression, for the position in an error */
    struct sink *streams[7];    /* where the records of the streams 2...6 go, NULL: the console */
    struct value *error_list;   /* -ErrorVariable */
    const WCHAR *error_action;  /* of the running command, NULL: $ErrorActionPreference decides */
    unsigned int try_depth;     /* the number of try blocks around the running statement */
    unsigned int depth;         /* of calls */
    struct value **method_result;       /* in a method of a script class: where "return" puts its value */
};

/* what is being unwound */
struct unwinding
{
    enum flow flow;
    const WCHAR *label;         /* FLOW_BREAK, FLOW_CONTINUE */
    struct value *error;        /* FLOW_ERROR: the error record */
    BOOL terminating;           /* FLOW_ERROR: ends the script, not just the statement */
    void *pipeline;             /* FLOW_STOP: the pipeline to stop */
    unsigned int stage;         /* FLOW_STOP: the stage that wants no more input */
};

struct date { int year, month, day, hour, minute, second, fraction, weekday; };

/* dates: ticks of 100 ns since the year 1 */

#define TICKS_PER_SECOND 10000000LL
#define TICKS_PER_DAY (86400 * TICKS_PER_SECOND)
#define FILETIME_EPOCH 504911232000000000LL     /* the year 1601 */
#define UNIX_EPOCH 621355968000000000LL

struct sink
{
    void (*write)( struct sink *sink, struct value *v );
};

struct array_sink
{
    struct sink sink;
    struct value *array;
};

enum re_option { RE_ICASE = 1, RE_MULTILINE = 2, RE_EXPLICIT = 4, RE_SINGLELINE = 16, RE_SPACE = 32 };

struct regex
{
    WCHAR *pattern;
    int options;
    struct re_inst *code;
    int count, size;
    int groups, registers;
    WCHAR **names;      /* by group number, NULL for unnamed ones */
    int unnamed;        /* number of unnamed groups */
};

struct source
{
    const WCHAR *text;
    const WCHAR *file;      /* NULL: not from a file */
};

enum node_type
{
    N_STATEMENTS,   /* kids: statements */
    N_PIPELINE,     /* kids: commands or one expression */
    N_COMMAND,      /* kids: the name or an expression, then arguments (N_PARAM, N_SPLAT or expressions) */
    N_PARAM,        /* name: "Name" of "-Name"; kid 0: value of "-Name:value" or none */
    N_SPLAT,        /* name: variable */
    N_IF,           /* kids: cond, block, [cond, block]..., [else block] (odd count: else) */
    N_WHILE,        /* kids: condition, body; name: label */
    N_DO,           /* kids: body, condition; flag: until; name: label */
    N_FOR,          /* kids: initializer, condition, iterator, body (NULL where absent); name: label */
    N_FOREACH,      /* kids: variable, collection, body; name: label */
    N_SWITCH,       /* kids: value, [clause condition, clause block]...; op: flags; name: label */
    N_BREAK, N_CONTINUE,        /* name: label; kid 0: an expression for the label */
    N_RETURN, N_EXIT, N_THROW,  /* kid 0: optional pipeline */
    N_TRY,          /* kids: body, [types (N_ARRAY of N_TYPE), block]..., finally block (NULL if absent) */
    N_TRAP,         /* kids: types, block */
    N_FUNCTION,     /* name; kid 0: N_BLOCK */
    N_ASSIGN,       /* name: operator ("=", "+=" ...); kids: target, value */
    N_BINARY,       /* op; kids: left, right */
    N_UNARY,        /* name: operator; kid 0 */
    N_INCREMENT,    /* name: "++" or "--"; kid 0: target; flag: postfix */
    N_CAST,         /* name: type; kid 0 */
    N_LITERAL,      /* value; name: the text of a bare word or number */
    N_EXPANDABLE,   /* kids: pieces of a double-quoted string or of a word */
    N_VARIABLE,     /* name */
    N_TYPE,         /* name */
    N_MEMBER,       /* name, or kid 1: an expression for it; kid 0: object; flag: static */
    N_CALL,         /* like N_MEMBER; kids 2...: arguments */
    N_INDEX,        /* kids: object, index */
    N_SUBEXPR,      /* kid 0: statements, result is their output ($(...) and @(...)) */
    N_PAREN,        /* kid 0: a pipeline or assignment in parentheses */
    N_BLOCK,        /* kids: parameters (N_PARAMS), begin, process, end (NULL where absent) */
    N_PARAMS,       /* kids: N_PARAMETER; flag: an advanced function, which takes no extra arguments */
    N_PARAMETER,    /* name; kid 0: default value or NULL */
    N_HASH,         /* kids: key, value, ...; flag: ordered */
    N_ARRAY,        /* kids: a, b, c (comma list) */
};

struct redirection
{
    WCHAR from;                 /* stream: '1'...'6' or '*' */
    BOOL append, merge;         /* ">>", "2>&1" */
    struct node *target;        /* NULL: merge */
    struct redirection *next;
};

/* a parameter of a function, a script block or a cmdlet */
struct parameter
{
    const WCHAR *name;
    const WCHAR *aliases;       /* separated by '|', or NULL */
    const WCHAR *type;          /* NULL: any */
    int position;               /* -1: only by name */
    BOOL is_switch, mandatory, by_value, by_name, rest, not_empty;
    struct value *valid;        /* ValidateSet: its values */
    struct node *initial;       /* the default value */
};

struct node
{
    enum node_type type;
    BOOL flag;
    int op;
    WCHAR *name;
    struct value *value;
    struct node **kids;
    unsigned int count;
    const struct source *source;
    const WCHAR *start, *end;
    struct redirection *redirections;   /* N_COMMAND */
    struct parameter *param;            /* N_PARAMETER */
};

enum op
{
    OP_AND, OP_OR, OP_XOR, OP_BAND, OP_BOR, OP_BXOR, OP_EQ, OP_NE, OP_GT, OP_GE, OP_LT, OP_LE, OP_LIKE, OP_NOTLIKE,
    OP_MATCH, OP_NOTMATCH, OP_CONTAINS, OP_NOTCONTAINS, OP_IN, OP_NOTIN, OP_REPLACE, OP_SPLIT, OP_JOIN, OP_IS, OP_ISNOT,
    OP_AS, OP_SHL, OP_SHR, OP_F, OP_NOT, OP_BNOT, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_RANGE
};

/* N_SWITCH: op */
enum { SWITCH_WILDCARD = 1, SWITCH_REGEX = 2, SWITCH_CASE = 4, SWITCH_FILE = 8 };

/* a member of a script class: a property, method or constructor */
struct class_member
{
    const WCHAR *name;
    const WCHAR *type;          /* as written; NULL: none */
    BOOL is_static, hidden, constructor, is_method;
    struct node *initial;       /* a property's default value, or NULL */
    struct node *params;        /* a method's N_PARAMS, or NULL */
    struct node *body;          /* a method's N_STATEMENTS */
    struct node *base_args;     /* a constructor's arguments for the base class (kids 2...), or NULL */
    struct value *value;        /* a static property's value */
    struct node *node;
};

/* a class or enum a script defines */
struct script_type
{
    const WCHAR *name;
    BOOL is_enum, flags;
    struct value *bases;        /* the names after ':', as written */
    struct class_member *members;       /* enums: members with their value in initial */
    unsigned int count;
    struct node *node;
    /* when it is defined */
    const WCHAR *base;          /* the full name of the base class */
    const struct script_type *base_class;       /* NULL if that is no script class */
    struct enumeration *enumeration;
    struct script_type *next;
};

struct parser
{
    const WCHAR *p;
    const struct source *source;
    BOOL incomplete;    /* the text ends inside a statement */
    BOOL no_comma;      /* in method arguments, where ',' separates arguments */
    struct script_type *types;          /* the classes and enums of the text, in order */
    struct value *modules;              /* the modules of its using module statements, as written */
};

struct variable
{
    const WCHAR *key;           /* from intern() */
    struct value *value;
    const WCHAR *type;          /* [type]$x: assigned values are converted */
    struct variable *next;
};

struct function
{
    const WCHAR *name;
    struct value *block;
    struct function *next;
};

struct scope
{
    struct variable *variables;
    struct function *functions;
    struct scope *parent;
    BOOL script;                /* of a script file, or the global one: $script: names it */
};

/* params: "Name|alias:position!" separated by spaces; '!' marks a switch, '*' a parameter that takes the arguments
 * that remain. item (if any) gets each item from the pipeline; run gets control at the end, with the items in c->input
 * when there is no item function. */
struct cmdlet
{
    const WCHAR *name;
    void (*run)( struct call *c );
    void (*item)( struct call *c, struct value *v );
    const WCHAR *params;
};

/* a running cmdlet */
struct call
{
    const struct cmdlet *cmdlet;
    const WCHAR *name;          /* as it was called */
    struct node *node;
    struct value **args;        /* by parameter number; NULL: not given */
    struct value *input;        /* what came from the pipeline */
    BOOL has_input;             /* it is fed by a pipeline */
    struct sink *out;
    void *pipeline;
    unsigned int stage;
    struct value *state[3];     /* of the cmdlet, between items */
    LONGLONG count;
};

struct parameters
{
    struct parameter **list;
    unsigned int count;
    unsigned int common;        /* the number of the first common parameter */
};

/* arguments as they are written, before they are bound to parameters */
struct element
{
    const WCHAR *param;         /* the name of "-name", or NULL: a value */
    struct value *value;        /* the value, or that of "-name:value", or NULL */
    const WCHAR *text;          /* how a program sees the value, if not as to_string() gives it */
    struct node *node;
};

struct elements
{
    struct element *list;
    unsigned int count, size;
};

struct alias
{
    const WCHAR *alias, *cmdlet;
};

struct invocation
{
    const WCHAR *name;          /* of a function, or NULL */
    struct node *block;
    struct scope *scope;
    struct parameters params;
    struct value **args;
    struct value *input;        /* what came from the pipeline when there is no process block */
    struct sink *out;
    BOOL piped;                 /* it has input */
    BOOL script;                /* a script file, which "exit" ends */
    BOOL exited;
};

enum shape { SHAPE_NONE, SHAPE_TABLE, SHAPE_LIST, SHAPE_CUSTOM };

struct column
{
    const WCHAR *label;
    struct value *property;     /* a name, a script block or a hash table with an expression */
    int width;                  /* 0: as needed */
    BOOL right, left;
    const WCHAR *format;
};

struct formatter
{
    void (*line)( struct formatter *f, const WCHAR *s );
    struct text text;                   /* Out-String and files */
    int width;
    enum shape shape;
    const WCHAR *class_name;            /* of the objects in the shape */
    struct column *columns;
    unsigned int column_count;
    struct value *rows;                 /* SHAPE_TABLE: arrays of a group's name and cells, strings between them */
    BOOL header_done, hide_header, wrap;
    const WCHAR *group_property, *group_label;
    WCHAR *group;
};

struct view
{
    const WCHAR *class_name, *group_property, *group_label, *columns;
};

enum provider { P_FILES, P_REGISTRY, P_ENV, P_VARIABLE, P_FUNCTION, P_ALIAS };

struct path
{
    enum provider provider;
    WCHAR *name;                /* full path; registry: "HKEY_...\key"; otherwise the item's name, "" for all */
    HKEY root;                  /* P_REGISTRY; NULL: the top, whose items are the hives */
    const WCHAR *subkey;
    const WCHAR *drive;         /* the drive it was given with, NULL: none */
};

struct file_data
{
    WCHAR *path;
    WIN32_FILE_ATTRIBUTE_DATA attr;
    BOOL exists;
};

struct reg_data { struct path path; REGSAM view; };

struct process_data
{
    WCHAR *name;
    HANDLE handle;              /* of one this shell started, NULL otherwise */
    DWORD threads;
    BOOL info;                  /* its information has been read (as .NET reads it), and Refresh() hasn't been called */
    HWND main_window;           /* MainWindowHandle once it is found, until Refresh() */
    WCHAR *main_title;          /* MainWindowTitle once it is read, until Refresh() */
};

struct encoding { UINT cp; BOOL bom; };

struct response
{
    DWORD status;
    struct value *headers;
    struct value *body;         /* byte[] */
    const WCHAR *error;         /* NULL: none */
};

enum stage_kind { STAGE_CMDLET, STAGE_BLOCK, STAGE_NATIVE, STAGE_EXPRESSION };

struct stage
{
    struct sink sink;                   /* what the stage before it writes to */
    enum stage_kind kind;
    struct node *node;
    struct pipeline *pipeline;
    struct elements elements;
    struct call call;
    struct cmdlet function;             /* STAGE_BLOCK: stands for the function in errors about its arguments */
    struct invocation inv;              /* STAGE_BLOCK */
    const WCHAR *program;               /* STAGE_NATIVE */
    struct sink *out;
    struct sink *streams[7];
    struct array_sink files[7];         /* what goes to the files of redirections */
    struct array_sink variable;         /* -OutVariable */
    struct sink *variable_out;
    const WCHAR *error_action;
    struct value *error_list;
    BOOL ended;
};

/* value.c: memory, text, values, types, numbers and dates */

/* empty_value is the value of a pipeline without output; it adds nothing to another */
extern struct value null_value, empty_value;
#define null (&null_value)
extern struct context ctx;
extern struct unwinding unwinding;
extern int exit_code;
extern BOOL last_failed;        /* $? is false */
extern size_t bytes_allocated, bytes_live;
extern const WCHAR custom_object[];
extern const WCHAR *const int_types[8], *const float_types[3], *const month_names[];

void collect_garbage(void);
void *xalloc( size_t size );
void *xalloc_data( size_t size );
WCHAR *alloc_text( size_t len );
WCHAR *xstrndup( const WCHAR *s, size_t len );
WCHAR *xstrdup( const WCHAR *s );
WCHAR *vformat( const WCHAR *fmt, va_list args );
WCHAR *format( const WCHAR *fmt, ... );
void text_add_len( struct text *t, const WCHAR *s, size_t len );
void text_add( struct text *t, const WCHAR *s );
void text_char( struct text *t, WCHAR c );
void text_pad( struct text *t, int count );
WCHAR *text_get( struct text *t );
WCHAR lower( WCHAR c );
WCHAR upper( WCHAR c );
BOOL is_name_char( WCHAR c );
int compare_text( const WCHAR *a, const WCHAR *b, BOOL icase );
int collate_text( const WCHAR *a, const WCHAR *b, BOOL icase );
BOOL same( const WCHAR *a, const WCHAR *b );
BOOL one_of( const WCHAR *name, const WCHAR *list );
BOOL starts_with( const WCHAR *s, const WCHAR *prefix );
WCHAR *trimmed( const WCHAR *start, const WCHAR *end );
struct value *new_value( enum value_type type );
struct value *new_bool( BOOL b );
struct value *new_number( LONGLONG i, enum int_kind kind );
struct value *new_int( LONGLONG i );
struct value *new_double( double d );
struct value *new_char( WCHAR c );
struct value *string_value( WCHAR *s );
struct value *new_string_len( const WCHAR *s, size_t len );
struct value *new_string( const WCHAR *s );
struct value *new_enum( const struct enumeration *e, LONGLONG i );
struct value *new_array(void);
struct value *new_date( LONGLONG ticks, enum date_kind kind );
struct value *new_span( LONGLONG ticks );
struct value *new_type( const WCHAR *name );
struct value *new_bytes( const void *data, size_t count );
struct value *item( struct value *array, unsigned int i );
void array_add( struct value *array, struct value *v );
unsigned int list_count( struct value *v );
struct value *list_item( struct value *v, unsigned int i );
void output_add( struct value *out, struct value *v );
struct value *unwrap( struct value *out );
struct value *new_object( const WCHAR *class_name );
struct value *new_pointer( LONGLONG i, BOOL is_unsigned );
BOOL is_pointer( struct value *v );
struct property *find_property( struct value *obj, const WCHAR *name );
void object_set( struct value *obj, const WCHAR *name, struct value *v );
struct value *object_get( struct value *obj, const WCHAR *name );
enum flow protect( void (*func)( void * ), void *arg );
void DECLSPEC_NORETURN raise_flow( enum flow flow );
unsigned int hash_key( struct value *key );
BOOL same_key( struct value *a, struct value *b );
struct value *new_hash( BOOL ordered );
void rebuild_buckets( struct value *hash );
struct entry *hash_find( struct value *hash, struct value *key );
struct value *hash_get( struct value *hash, const WCHAR *name );
void hash_set( struct value *hash, struct value *key, struct value *value );
void hash_remove( struct value *hash, struct value *key );
const struct enumeration *find_enumeration( const WCHAR *name );
BOOL next_member( const WCHAR **pos, WCHAR *name, LONGLONG *value );
WCHAR *enum_to_string( const struct enumeration *e, LONGLONG i );
BOOL enum_parse( const struct enumeration *e, const WCHAR *s, LONGLONG *ret );
const WCHAR *find_type( const WCHAR *name );
const WCHAR *type_alias( const WCHAR *name );
const WCHAR *base_type( const WCHAR *name );
BOOL derives_from( const WCHAR *name, const WCHAR *base );
const WCHAR *type_name( struct value *v );
const WCHAR *short_type( const WCHAR *name );
BOOL is_type( struct value *v, const WCHAR *type );
WCHAR *double_to_string( struct value *v );
WCHAR *format_number( struct value *v, const WCHAR *fmt );
struct value *parse_number( const WCHAR *s, const WCHAR **end );
LONGLONG days_before( int year, int month );
int days_in_month( int year, int month );
LONGLONG make_ticks( int year, int month, int day, int hour, int minute, int second );
void get_date( LONGLONG ticks, struct date *d );
LONGLONG utc_to_local( LONGLONG ticks );
LONGLONG local_to_utc( LONGLONG ticks );
LONGLONG utc_now(void);
struct value *file_date( const FILETIME *ft, BOOL utc );
void date_to_filetime( struct value *v, FILETIME *ft );
WCHAR *format_date( struct value *v, const WCHAR *fmt );
BOOL parse_int( const WCHAR **p, int min_digits, int max_digits, int *ret );
struct value *string_to_date( const WCHAR *s );
WCHAR *span_to_string( LONGLONG ticks );
struct value *string_to_span( const WCHAR *s );
BOOL to_bool( struct value *v );
WCHAR *to_string( struct value *v );
struct value *as_number( struct value *v );
struct value *to_number( struct value *v );
double to_double( struct value *v );
LONGLONG round_even( double d );
LONGLONG to_int( struct value *v );
struct value *convert_int( struct value *v, enum int_kind kind );

/* error.c: sinks, the console and errors */

extern struct sink null_sink;
void using_module( const WCHAR *name, const WCHAR *file );
extern UINT output_cp;
extern HANDLE transcript;
extern struct value *error_history;
extern const WCHAR runtime_exception[], binding_exception[];
extern const WCHAR *method_name;
extern unsigned int method_argc;

void array_sink_write( struct sink *sink, struct value *v );
struct value *enumerable( struct value *v );
void emit_all( struct sink *out, struct value *v );
void write_handle( HANDLE handle, const WCHAR *s );
void host_write( const WCHAR *s );
void host_write_error( const WCHAR *s );
void host_line( const WCHAR *s );
int output_width(void);
void set_position( struct value *info, struct node *node );
struct value *new_exception( const WCHAR *class_name, const WCHAR *message, struct value *inner );
struct value *new_error( struct value *exception, const WCHAR *category, const WCHAR *id, struct value *target );
WCHAR *error_text( struct value *record );
WCHAR *error_action(void);
void show_error( struct value *record );
void DECLSPEC_NORETURN raise_error( struct value *record, BOOL terminating );
void DECLSPEC_NORETURN raise_statement_error( struct value *record );
void report_error( struct value *record );
void DECLSPEC_NORETURN throw_error( const WCHAR *exception, const WCHAR *category, const WCHAR *id,
                                    struct value *target, const WCHAR *fmt, ... );
void write_error( const WCHAR *exception, const WCHAR *category, const WCHAR *id, struct value *target,
                  const WCHAR *fmt, ... );
void DECLSPEC_NORETURN throw_method( const WCHAR *exception, const WCHAR *fmt, ... );
void DECLSPEC_NORETURN throw_property( BOOL set, const WCHAR *property, const WCHAR *exception, const WCHAR *fmt, ... );
WCHAR *system_message( DWORD code );
const WCHAR *file_exception( DWORD code, const WCHAR *path, WCHAR **message );
void DECLSPEC_NORETURN throw_file_error( DWORD code, const WCHAR *path );
void DECLSPEC_NORETURN throw_convert( struct value *v, const WCHAR *type, const WCHAR *reason );

/* regex.c: wildcards, regular expressions and the -f operator */

BOOL wildcard_match( const WCHAR *pat, const WCHAR *s, BOOL case_sensitive );
BOOL has_wildcards( const WCHAR *s );
struct regex *regex_compile( const WCHAR *pattern, int options );
int *regex_exec( const struct regex *re, const WCHAR *text, int len, int start );
void regex_expand( struct text *t, const struct regex *re, const WCHAR *text, int len, const int *regs,
                   const WCHAR *with );
WCHAR *format_value( struct value *v, const WCHAR *fmt );
WCHAR *format_string( const WCHAR *fmt, struct value *args );

/* parser.c */

BOOL is_dash( WCHAR c );
void DECLSPEC_NORETURN syntax_error( struct parser *ps, const WCHAR *fmt, ... );
WCHAR *current_token( struct parser *ps );
struct node *literal( struct value *v );
struct node *parse_script_block( struct parser *ps, WCHAR end );

/* eval.c: variables, expressions and statements */

extern struct scope global_scope;

const WCHAR *intern( const WCHAR *name );
struct variable *find_variable( struct scope *scope, const WCHAR *key, BOOL parents );
WCHAR *get_env( const WCHAR *name );
WCHAR *current_directory(void);
struct function *find_function( const WCHAR *name );
void set_function( const WCHAR *name, struct value *block );
struct value *get_variable( const WCHAR *name );
void set_scope_variable( struct scope *scope, const WCHAR *name, struct value *value );
void set_variable( const WCHAR *name, struct value *value );
WCHAR *output_separator(void);
struct scope *new_scope(void);
WCHAR *block_text( struct value *v );
struct value *new_block( struct node *n );
struct value *new_version( const WCHAR *s );
struct value *new_guid( const GUID *guid );
struct value *new_list( const WCHAR *class_name );
struct value *hash_to_object( struct value *hash );
struct value *new_regex( const WCHAR *pattern, int options );
struct value *try_convert( struct value *v, const WCHAR *type );
struct value *convert_quietly( struct value *v, const WCHAR *type );
struct value *convert_to( struct value *v, const WCHAR *type );
const WCHAR *resolve_type( const WCHAR *name );
BOOL compare_scalars( struct value *a, struct value *b, BOOL case_sensitive, BOOL equality, int *order );
BOOL equal_values( struct value *a, struct value *b, BOOL case_sensitive );
BOOL contains_value( struct value *list, struct value *v, BOOL cs, BOOL v_left );
struct value *regex_split( struct regex *re, const WCHAR *s, int max );
WCHAR *regex_replace( const struct regex *re, const WCHAR *s, struct value *with, int max );
WCHAR *join_values( struct value *list, const WCHAR *separator );
struct value *number_result( LONGLONG i, enum int_kind a, enum int_kind b );
struct value *arithmetic( enum op op, struct value *a, struct value *b );
struct value *eval_binary( struct node *n );
struct value *property_names( struct value *v );
struct value *ps_object( struct value *v );
struct value *date_member( struct value *v, const WCHAR *name );
struct value *get_member( struct value *obj, const WCHAR *name );
struct value *member_of( struct value *obj, const WCHAR *name );
struct value *get_member_quietly( struct value *obj, const WCHAR *name );
struct value *member_quietly( struct value *obj, const WCHAR *name );
struct value *get_index( struct value *obj, struct value *index );
void set_member( struct value *obj, const WCHAR *name, struct value *value );
struct value *eval( struct node *n );
enum flow exec_list( struct node *list, struct sink *out );

/* pipeline.c: parameters, functions, programs and pipelines */

extern const struct alias aliases[];
extern const unsigned int alias_count;
extern struct value *user_aliases;

const WCHAR *cmdlet_display_name( const struct cmdlet *cmdlet );
const WCHAR *cmdlet_class( const struct cmdlet *cmdlet );
struct value *arg( struct call *c, const WCHAR *name );
BOOL flag_arg( struct call *c, const WCHAR *name );
WCHAR *string_arg( struct call *c, const WCHAR *name );
void emit( struct call *c, struct value *v );
struct element *add_element( struct elements *e, const WCHAR *param, struct value *value, struct node *node );
void start_invocation( struct invocation *inv, struct elements *e, BOOL new_one );
void run_part( struct invocation *inv, int part );
struct value *invoke_block( struct value *block, struct value **args, unsigned int argc, struct value *input );
void run_item_block( struct value *block, struct value *v, struct sink *out );
struct value *item_block_value( struct value *block, struct value *v );
struct value *calculated_value( struct value *prop, struct value *v );
const WCHAR *calculated_name( struct value *prop );
WCHAR *find_program( const WCHAR *name );
WCHAR *bytes_to_text( const char *data, size_t size, UINT cp );
void emit_lines( struct sink *out, WCHAR *text );
const WCHAR *resolve_alias( const WCHAR *name );
void set_script_path( struct scope *scope, const WCHAR *path );
void run_pipeline( struct node *n, struct sink *out );
void DECLSPEC_NORETURN stop_pipeline( struct call *c );

/* output.c: how objects look as text */

extern struct sink host_sink;
extern const WCHAR format_class[];

WCHAR *format_cell( struct value *v );
void add_columns( struct formatter *f, struct value *properties, struct value *first );
const struct view *find_view( const WCHAR *class_name );
void view_columns( struct formatter *f, const struct view *view );
void add_row( struct formatter *f, struct value *v );
void end_shape( struct formatter *f );
void start_shape( struct formatter *f, enum shape shape, const WCHAR *class_name );
void write_list( struct formatter *f, struct value *v, struct value *properties );
struct value *displayed_properties( struct value *v );
struct value *hash_entry( struct value *hash, unsigned int i );
void format_object( struct formatter *f, struct value *v );
void text_line( struct formatter *f, const WCHAR *s );
WCHAR *objects_to_text( struct value *objects, int width );
void host_flush_tables(void);
void host_end(void);

/* items.c: files, registry keys, processes and their cmdlets */

extern const struct class file_class, directory_class;
extern const WCHAR item_not_found[];

void set_registry_path( struct path *p, const WCHAR *s );
WCHAR *full_path( const WCHAR *s );
WCHAR *join_path( const WCHAR *a, const WCHAR *b );
struct value *location(void);
const WCHAR *path_name( const WCHAR *path );
WCHAR *path_parent( const WCHAR *path );
const WCHAR *path_extension( const WCHAR *name );
struct value *new_file( const WCHAR *path, const WCHAR *text, const WIN32_FIND_DATAW *find );
struct value *file_version_info( const WCHAR *path );
struct value *file_get( struct value *obj, const WCHAR *name );
LSTATUS open_key( const struct path *p, REGSAM access, HKEY *key );
struct value *query_value( HKEY key, const WCHAR *name, BOOL expand, DWORD *type );
struct value *value_names( HKEY key );
struct value *subkey_names( HKEY key );
struct value *new_reg_key_view( const struct path *path, REGSAM view );
struct value *new_reg_key( const struct path *path );
DWORD reg_type( const WCHAR *kind );
LSTATUS set_reg_value( HKEY key, const WCHAR *name, struct value *v, DWORD type );
HANDLE open_process( struct value *obj, DWORD access );
struct value *process_get( struct value *obj, const WCHAR *name );
void process_refresh( struct value *obj );
struct value *new_process( DWORD pid, const WCHAR *exe, HANDLE handle, DWORD threads );
struct value *list_processes( BOOL cim );
struct value *list_services(void);
char *read_file( const WCHAR *path, DWORD *size );
WCHAR *decode_text( const char *data, DWORD size, UINT cp );
struct value *encode_text( const WCHAR *s, size_t len, UINT cp );
BOOL write_file( const WCHAR *path, const void *data, DWORD size, BOOL append );
struct encoding parse_encoding( struct value *v, UINT default_cp );
BOOL write_text( const WCHAR *path, const WCHAR *text, size_t len, struct encoding encoding, BOOL append );
struct value *read_lines( const WCHAR *path );
void write_redirected( const WCHAR *path, struct value *objects, BOOL append );
WCHAR *read_script( const WCHAR *path );
struct value *list_directory( const WCHAR *path, const WCHAR *pattern, BOOL recurse, int want );
struct value *target_paths( struct call *c, BOOL may_miss );
struct value *resolve_paths( const WCHAR *s, BOOL literal );
struct value *new_entry( const WCHAR *name, struct value *value );
void cmd_get_item( struct call *c );
BOOL matches_any( struct value *patterns, const WCHAR *name );
void cmd_get_child_item( struct call *c );
void cmd_test_path( struct call *c );
void cmd_new_item( struct call *c );
void delete_tree( const WCHAR *path, BOOL force );
void cmd_remove_item( struct call *c );
BOOL is_directory( const WCHAR *path );
void cmd_copy_item( struct call *c );
void cmd_move_item( struct call *c );
void cmd_invoke_item( struct call *c );
void cmd_get_content( struct call *c );
void cmd_set_content( struct call *c );
void cmd_clear_content( struct call *c );
void cmd_out_file( struct call *c );
void cmd_tee_object( struct call *c );
void cmd_get_item_property( struct call *c );
void cmd_set_item_property( struct call *c );
void cmd_remove_item_property( struct call *c );
void cmd_set_item( struct call *c );
void cmd_join_path( struct call *c );
void cmd_split_path( struct call *c );
void cmd_resolve_path( struct call *c );
void cmd_location( struct call *c );
void cmd_drives( struct call *c );
void cmd_unblock_file( struct call *c );
void cmd_get_file_hash( struct call *c );

/* dotnet.c: methods and static members of .NET types, COM objects, downloads */

extern const WCHAR user_agent[];

int find_text( const WCHAR *a, const WCHAR *b, int start, BOOL icase );
WCHAR *replace_text( const WCHAR *s, const WCHAR *a, const WCHAR *b );
void remove_at( struct value *list, LONGLONG at );
struct value *new_match( const struct regex *re, const WCHAR *text, const int *regs );
struct value *regex_matches( const struct regex *re, const WCHAR *text );
struct value *variant_to_value( VARIANT *var );
struct value *com_get( struct value *obj, const WCHAR *name );
void com_set( struct value *obj, const WCHAR *name, struct value *value );
struct value *com_items( struct value *obj );
void init_com(void);
struct value *new_com_object( const WCHAR *progid );
struct response http_request( const WCHAR *url, const WCHAR *method, struct value *headers, const void *data,
                              DWORD size, const WCHAR *agent );
WCHAR *response_text( const struct response *r );
void poll_web_clients(void);
void poll_process_output(void);
struct value *input_reader(void);
LONGLONG performance_ticks(void);
BOOL set_class_member( struct value *obj, const WCHAR *name, struct value *value );
struct value *call_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc );
void set_parameterized( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc,
                        struct value *value );
struct value *new_encoding( UINT cp, BOOL bom );
WCHAR *special_folder( LONGLONG id );
struct value *static_member( const WCHAR *type, const WCHAR *name );
BOOL set_static( const WCHAR *type, const WCHAR *name, struct value *value );
struct value *all_environment(void);
struct value *from_base64( const WCHAR *s );
WCHAR *to_base64( const BYTE *b, size_t count, BOOL lines );
struct value *static_call( const WCHAR *type, const WCHAR *name, struct value **args, unsigned int argc );
struct value *new_net_object( const WCHAR *type, struct value **args, unsigned int argc );

/* archive.c: zip archives */

void cmd_compress_archive( struct call *c );
void cmd_expand_archive( struct call *c );
struct value *archive_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc );
struct value *archive_static_call( const WCHAR *type, const WCHAR *name, struct value **args, unsigned int argc );

/* data.c: CSV and Compare-Object */

void cmd_compare_object( struct call *c );
void cmd_convert_from_csv( struct call *c );
void cmd_convert_to_csv( struct call *c );
void item_convert_to_csv( struct call *c, struct value *v );
void cmd_export_csv( struct call *c );
void item_export_csv( struct call *c, struct value *v );
void cmd_import_csv( struct call *c );
WCHAR *clixml_write( struct value *v, int depth, BOOL document );
struct value *clixml_read( const WCHAR *text, BOOL document );
struct value *clixml_error( struct value *record );
void cmd_export_clixml( struct call *c );
void cmd_import_clixml( struct call *c );

/* classes.c: classes and enums of scripts */

extern const struct class script_instance_class;

void define_types( struct script_type *list );
struct script_type *find_script_type( const WCHAR *name );
const struct enumeration *find_script_enum( const WCHAR *name );
BOOL is_script_instance( struct value *v );
struct value *script_construct( struct script_type *t, struct value **args, unsigned int argc, BOOL raise );
struct value *script_method( struct value *obj, const struct script_type *t, const WCHAR *name, struct value **args,
                             unsigned int argc );
struct value *script_static_call( struct script_type *t, const WCHAR *name, struct value **args, unsigned int argc );
struct value *script_static_member( struct script_type *t, const WCHAR *name );
BOOL script_set_static( struct script_type *t, const WCHAR *name, struct value *value );
BOOL script_set_property( struct value *obj, struct property *prop, struct value *value );
struct value *script_get_property( struct value *obj, struct property *prop );
struct value *script_convert( struct value *v, struct script_type *t );
WCHAR *script_to_string( struct value *v );
BOOL script_compare( struct value *a, struct value *b, BOOL equality, int *order );

/* jobs.c: background jobs and events */

void cmd_start_job( struct call *c );
void cmd_get_job( struct call *c );
void cmd_wait_job( struct call *c );
void cmd_receive_job( struct call *c );
void cmd_stop_job( struct call *c );
void cmd_remove_job( struct call *c );
void cmd_register_object_event( struct call *c );
void cmd_register_engine_event( struct call *c );
void cmd_new_event( struct call *c );
void cmd_get_event( struct call *c );
void cmd_remove_event( struct call *c );
void cmd_wait_event( struct call *c );
void cmd_unregister_event( struct call *c );
void cmd_get_event_subscriber( struct call *c );
struct value *using_value( const WCHAR *name );
int run_job_server(void);
void process_events(void);
void engine_exiting(void);
struct value *new_timer( struct value **args, unsigned int argc );
struct value *timer_method( struct value *obj, const WCHAR *name );
struct value *new_watcher( struct value **args, unsigned int argc );
void queue_object_event( struct value *source, const WCHAR *event, struct value *args );

/* pinvoke.c: Add-Type's [DllImport] declarations */

struct native_type;
struct value *add_native_types( const WCHAR *members, const WCHAR *name, const WCHAR *namespace,
                                const WCHAR *definition, BOOL allow_unsafe );
struct native_type *find_native_type( const WCHAR *name );
const WCHAR *native_type_name( const WCHAR *name );
struct value *native_static_call( struct native_type *t, const WCHAR *name, struct value **args, unsigned int argc );
DWORD native_last_error(void);
const struct enumeration *find_native_enum( const WCHAR *name );
struct value *native_constant( struct native_type *t, const WCHAR *name );
BOOL native_set_field( struct value *obj, const WCHAR *name, struct value *value );
struct value *native_convert( const WCHAR *type, struct value *v );
struct value *native_copy( struct value *v );
struct value *native_copy_field( struct value *obj, struct value *v );
BOOL native_compare( struct value *a, struct value *b, int *order );
struct value *native_new( struct native_type *t, unsigned int argc );
BOOL native_set_static( struct native_type *t, const WCHAR *name, struct value *value );
const WCHAR *native_base_type( const WCHAR *name );
struct value *marshal_call( const WCHAR *name, struct value **args, unsigned int argc );
struct value *watcher_method( struct value *obj, const WCHAR *name, struct value **args, unsigned int argc );
void remote_failure( struct call *c, struct value *computers );
void cmd_new_pssession( struct call *c );
void cmd_enter_pssession( struct call *c );
void cmd_test_wsman( struct call *c );

/* cmdlets.c: the other cmdlets and the table of all */

extern const struct cmdlet cmdlets[];
extern const unsigned int cmdlet_count;
extern const WCHAR *process_policy;

void begin_foreach( struct call *c );
struct value *command_info( const WCHAR *name, const WCHAR *type, const WCHAR *definition );
const WCHAR *find_policy( const WCHAR *policy );

/* main.c */

struct node *parse_script( const WCHAR *text, const WCHAR *file, BOOL incomplete_ok );
struct value *script_block_of_file( const WCHAR *path );
