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

/* classes and enums of scripts, as Windows PowerShell 5.1 has them. They are defined when the text that holds them has
 * been parsed, before it runs. A class has typed properties with default values, methods and constructors (chosen by
 * the number of arguments), static members, hidden members and one base class: another class of a script, or
 * System.Exception and the exceptions derived from it; interfaces may follow. A method's statements send nothing to
 * the pipeline: its value is what "return" gives, converted to its type. Errors in a method end it. Every method can be
 * overridden; ([Base]$this).Method() calls the base class's one. A default value written for a parameter of a method
 * or constructor has no effect: the parameter still needs its argument, and a call without it finds no overload. */

static struct script_type *script_types;        /* the defined ones, newest first */

static struct value *instance_get( struct value *obj, const WCHAR *name ) { return NULL; }

const struct class script_instance_class = { L"", instance_get };

/* interfaces a class may name after its base class; they add nothing */
static BOOL is_interface( const WCHAR *name )
{
    const WCHAR *dot = wcsrchr( name, '.' ), *bracket = wcschr( name, '[' ), *tick = wcschr( name, '`' );
    WCHAR *base = xstrndup( name, bracket ? bracket - name : tick ? tick - name : wcslen( name ) );
    dot = wcsrchr( base, '.' );
    return one_of( dot ? dot + 1 : base, L"IComparable|IDisposable|IEquatable|IFormattable|ICloneable|IComparer|"
                   L"IEqualityComparer|IEnumerable|IEnumerator|ICollection|IList|IDictionary|IConvertible" );
}

struct script_type *find_script_type( const WCHAR *name )
{
    struct script_type *t;
    for (t = script_types; t; t = t->next) if (same( t->name, name )) return t;
    return NULL;
}

const struct enumeration *find_script_enum( const WCHAR *name )
{
    struct script_type *t = find_script_type( name );
    return t && t->is_enum ? t->enumeration : NULL;
}

BOOL is_script_instance( struct value *v )
{
    return v->type == V_OBJECT && v->obj->class == &script_instance_class;
}

static void DECLSPEC_NORETURN definition_error( struct node *node, const WCHAR *id, const WCHAR *message )
{
    struct value *record;
    ctx.node = node;
    ctx.call = NULL;
    record = new_error( new_exception( L"System.Management.Automation.ParseException", message, NULL ), L"ParserError",
                        id, null );
    raise_error( record, TRUE );
}

/* a struct of a C# text (Add-Type): a value type, which a member of its type holds a copy of */
static BOOL is_struct_type( const WCHAR *type )
{
    const WCHAR *base = native_base_type( type );
    return base && same( base, L"System.ValueType" );
}

/* the value a property without a default value has: that of its type */
static struct value *default_value( const WCHAR *type_text )
{
    const WCHAR *type;
    const struct enumeration *e;

    if (!type_text || !(type = find_type( type_text ))) return null;
    if ((e = find_enumeration( type ))) return new_enum( e, 0 );
    if (is_struct_type( type )) return native_new( find_native_type( type ), 0 );
    if (same( type, L"System.DateTime" )) return new_date( 0, D_UNSPECIFIED );
    if (same( type, L"System.TimeSpan" )) return new_span( 0 );
    if (same( type, L"System.Guid" )) return new_net_object( type, NULL, 0 );
    if (same( type, L"System.Char" )) return new_char( 0 );
    if (derives_from( type, L"System.ValueType" ) && !same( type, L"System.Void" ) &&
        !same( type, L"System.ValueType" ) && !same( type, L"System.Enum" ))
        return convert_to( new_int( 0 ), type );
    return null;
}

/* converts what is assigned to a member of a type (a property, a parameter, a method's value); NULL if it cannot be
 * converted. A member of a struct type gets a copy. */
static struct value *typed_value( const WCHAR *type_text, struct value *v )
{
    const WCHAR *type;

    if (v == &empty_value) v = null;
    if (!type_text) return v;
    type = resolve_type( type_text );
    if (!(v = convert_quietly( v, type ))) return NULL;
    return is_struct_type( type ) ? native_copy( v ) : v;
}

static void define_enum( struct script_type *t )
{
    struct text members = { NULL };
    LONGLONG value = -1;
    unsigned int i, j;

    for (i = 0; i < t->count; i++)
    {
        struct class_member *m = &t->members[i];
        for (j = 0; j < i; j++)
            if (same( t->members[j].name, m->name ))
                definition_error( m->node, L"MemberAlreadyDefined", format( L"The member '%s' is already defined.",
                                                                            m->name ) );
        if (m->initial)
        {
            struct value *v;
            ctx.node = m->node;
            v = convert_quietly( eval( m->initial ), L"System.Int32" );
            if (!v)
                definition_error( m->node, L"EnumeratorValueOutOfBounds", L"Enumerator value is too large for a "
                                  L"System.Int32 or is not a number." );
            value = v->i;
        }
        else value++;
        if (value > INT_MAX)
            definition_error( m->node, L"EnumeratorValueOutOfBounds", L"Enumerator value is too large for a "
                              L"System.Int32 or is not a number." );
        text_add( &members, format( i ? L",%s=%I64d" : L"%s=%I64d", m->name, value ) );
    }
    t->enumeration = xalloc( sizeof(*t->enumeration) );
    t->enumeration->name = t->name;
    t->enumeration->members = text_get( &members );
    t->enumeration->flags = t->flags;
}

static const struct class_member *find_member( const struct script_type *t, const WCHAR *name, BOOL method,
                                               BOOL is_static, int argc )
{
    unsigned int i;
    for (; t; t = t->base_class)
        for (i = 0; i < t->count; i++)
        {
            const struct class_member *m = &t->members[i];
            if (m->is_method != method || m->constructor || m->is_static != is_static || !same( m->name, name )) continue;
            if (argc >= 0 && (m->params ? m->params->count : 0) != argc) continue;
            return m;
        }
    return NULL;
}

/* runs a method or constructor; its value is what "return" gives */
static struct value *run_method( const struct script_type *t, const struct class_member *m, struct value *this,
                                 struct value **args, unsigned int argc )
{
    struct context saved = ctx;
    struct value *result = &empty_value;
    struct scope *scope;
    unsigned int i, count = m->params ? m->params->count : 0;
    enum flow flow;

    ctx.scope = &global_scope;
    scope = new_scope();
    if (this) set_scope_variable( scope, L"this", this );
    for (i = 0; i < count; i++)
    {
        struct parameter *p = m->params->kids[i]->param;
        struct value *v = i < argc ? args[i] : null;
        if (p->type)
        {
            struct value *converted = typed_value( p->type, v );
            if (!converted)
            {
                ctx = saved;
                raise_statement_error( new_error( new_exception( L"System.Management.Automation.MethodException",
                    format( L"Cannot convert argument \"%s\", with value: \"%s\", for \"%s\" to type \"%s\": \"Cannot "
                            L"convert value \"%s\" to type \"%s\".\"", p->name, to_string( v ), m->name,
                            resolve_type( p->type ), to_string( v ), resolve_type( p->type ) ), NULL ),
                    L"NotSpecified", L"MethodArgumentConversionInvalidCastArgument", null ) );
            }
            v = converted;
        }
        set_scope_variable( scope, p->name, v );
    }
    set_scope_variable( scope, L"args", new_array() );
    ctx.scope = scope;
    ctx.call = NULL;
    ctx.error_action = NULL;
    ctx.method_result = &result;
    ctx.streams[2] = &null_sink;
    ctx.try_depth++;
    if (++ctx.depth > 1000)
    {
        ctx = saved;
        throw_error( runtime_exception, L"InvalidOperation", L"CallDepthOverflow", null,
                     L"The script failed due to call depth overflow." );
    }
    flow = exec_list( m->body, &null_sink );
    ctx = saved;
    if (flow == FLOW_ERROR) raise_error( unwinding.error, unwinding.terminating );
    if (flow == FLOW_EXIT || flow == FLOW_STOP) raise_flow( flow );
    if (m->constructor || !m->type || same( m->type, L"void" ) || same( m->type, L"System.Void" )) return &empty_value;
    if (result == &empty_value) result = null;
    {
        struct value *converted = typed_value( m->type, result );
        if (!converted) throw_convert( result, resolve_type( m->type ), NULL );
        return converted;
    }
}

static void DECLSPEC_NORETURN no_overload( const WCHAR *name, unsigned int argc )
{
    throw_error( L"System.Management.Automation.MethodException", L"NotSpecified", L"MethodCountCouldNotFindBest", null,
                 L"Cannot find an overload for \"%s\" and the argument count: \"%u\".", name, argc );
}

/* the instance properties' defaults of a class (not its base classes) */
static void init_properties( const struct script_type *t, struct value *obj )
{
    unsigned int i;
    for (i = 0; i < t->count; i++)
    {
        const struct class_member *m = &t->members[i];
        struct value *v;
        if (m->is_method || m->is_static || !m->initial) continue;
        {
            struct context saved = ctx;
            ctx.scope = &global_scope;
            ctx.scope = new_scope();
            set_scope_variable( ctx.scope, L"this", obj );
            ctx.node = m->node;
            v = eval( m->initial );
            ctx = saved;
        }
        if (!(v = typed_value( m->type, v ))) throw_convert( eval( m->initial ), resolve_type( m->type ), NULL );
        object_set( obj, m->name, v );
    }
}

static void construct( const struct script_type *t, struct value *obj, struct value **args, unsigned int argc )
{
    const struct class_member *ctor = NULL;
    BOOL any = FALSE;
    unsigned int i;

    for (i = 0; i < t->count; i++)
    {
        const struct class_member *m = &t->members[i];
        if (!m->constructor || m->is_static) continue;
        any = TRUE;
        if ((m->params ? m->params->count : 0) == argc) { ctor = m; break; }
    }
    if (!ctor && (any || argc)) no_overload( L"new", argc );
    if (t->base_class)
    {
        struct value **base = NULL;
        unsigned int count = 0;
        if (ctor && ctor->base_args)
        {
            struct context saved = ctx;
            struct scope *scope;
            unsigned int params = ctor->params ? ctor->params->count : 0;
            ctx.scope = &global_scope;
            scope = new_scope();
            set_scope_variable( scope, L"this", obj );
            for (i = 0; i < params; i++)
                set_scope_variable( scope, ctor->params->kids[i]->param->name,
                                    typed_value( ctor->params->kids[i]->param->type, args[i] ) );
            ctx.scope = scope;
            count = ctor->base_args->count - 2;
            base = xalloc( (count + 1) * sizeof(*base) );
            for (i = 0; i < count; i++) base[i] = eval( ctor->base_args->kids[i + 2] );
            ctx = saved;
        }
        construct( t->base_class, obj, base, count );
    }
    else if (derives_from( t->base, L"System.Exception" ) && ctor && ctor->base_args && ctor->base_args->count > 2)
    {
        struct context saved = ctx;
        struct scope *scope;
        unsigned int params = ctor->params ? ctor->params->count : 0;
        ctx.scope = &global_scope;
        scope = new_scope();
        for (i = 0; i < params; i++)
            set_scope_variable( scope, ctor->params->kids[i]->param->name,
                                typed_value( ctor->params->kids[i]->param->type, args[i] ) );
        ctx.scope = scope;
        object_set( obj, L"Message", new_string( to_string( eval( ctor->base_args->kids[2] ) ) ) );
        if (ctor->base_args->count > 3)
        {
            struct value *inner = eval( ctor->base_args->kids[3] );
            object_set( obj, L"InnerException", inner->type == V_OBJECT ? inner : null );
        }
        ctx = saved;
    }
    init_properties( t, obj );
    if (ctor) run_method( t, ctor, obj, args, argc );
}

/* a new instance; NULL if no constructor takes that many arguments, unless raise */
struct value *script_construct( struct script_type *t, struct value **args, unsigned int argc, BOOL raise )
{
    struct value *obj;
    const struct script_type *c;
    unsigned int i;

    if (t->is_enum) return argc ? NULL : new_enum( t->enumeration, 0 );
    if (!raise)
    {
        BOOL any = FALSE, found = FALSE;
        for (i = 0; i < t->count; i++)
        {
            const struct class_member *m = &t->members[i];
            if (!m->constructor || m->is_static) continue;
            any = TRUE;
            if ((m->params ? m->params->count : 0) == argc) found = TRUE;
        }
        if (any ? !found : argc != 0) return NULL;
    }
    obj = new_object( t->name );
    obj->obj->class = &script_instance_class;
    obj->obj->data = t;
    for (c = t; c; c = c->base_class)  /* its own properties first, then those of its base classes */
        for (i = 0; i < c->count; i++)
        {
            const struct class_member *m = &c->members[i];
            if (m->is_method || m->is_static || find_property( obj, m->name )) continue;
            object_set( obj, m->name, default_value( m->type ) );
            find_property( obj, m->name )->hidden = m->hidden;
        }
    for (c = t; c->base_class; c = c->base_class) ;
    if (derives_from( c->base, L"System.Exception" ))
    {
        object_set( obj, L"Message", new_string( format( L"Exception of type '%s' was thrown.", t->name ) ) );
        object_set( obj, L"Data", new_hash( FALSE ) );
        object_set( obj, L"InnerException", null );
        object_set( obj, L"HResult", new_int( (int)0x80131500 ) );
        object_set( obj, L"Source", null );
        object_set( obj, L"StackTrace", null );
    }
    construct( t, obj, args, argc );
    return obj;
}

/* calls a method of an instance; t: the class whose method it is (a base class's for ([Base]$this).Method()), NULL:
 * the instance's own. NULL if there is no method of that name. */
struct value *script_method( struct value *obj, const struct script_type *t, const WCHAR *name, struct value **args,
                             unsigned int argc )
{
    const struct class_member *m;

    if (!t) t = obj->obj->data;
    if (!(m = find_member( t, name, TRUE, FALSE, argc )))
    {
        if (find_member( t, name, TRUE, FALSE, -1 )) no_overload( name, argc );
        return NULL;
    }
    return run_method( t, m, obj, args, argc );
}

struct value *script_static_call( struct script_type *t, const WCHAR *name, struct value **args, unsigned int argc )
{
    const struct class_member *m;

    if (t->is_enum) return NULL;
    if (!(m = find_member( t, name, TRUE, TRUE, argc )))
    {
        if (find_member( t, name, TRUE, TRUE, -1 )) no_overload( name, argc );
        return NULL;
    }
    return run_method( t, m, NULL, args, argc );
}

/* what reading a property gives: a copy of a struct held by a property of a struct type (a .NET property of a value
 * type gives a copy), what it holds otherwise */
static struct value *property_value( const struct class_member *m, struct value *v )
{
    const WCHAR *type = m && m->type ? find_type( m->type ) : NULL;
    return type && is_struct_type( type ) ? native_copy( v ) : v;
}

struct value *script_static_member( struct script_type *t, const WCHAR *name )
{
    const struct class_member *m = find_member( t, name, FALSE, TRUE, -1 );
    return m ? property_value( m, m->value ) : NULL;
}

struct value *script_get_property( struct value *obj, struct property *prop )
{
    return property_value( find_member( obj->obj->data, prop->name, FALSE, FALSE, -1 ), prop->value );
}

BOOL script_set_static( struct script_type *t, const WCHAR *name, struct value *value )
{
    struct class_member *m = (struct class_member *)find_member( t, name, FALSE, TRUE, -1 );
    struct value *v;

    if (!m) return FALSE;
    if (!(v = typed_value( m->type, value )))
        throw_error( L"System.Management.Automation.SetValueInvocationException", L"NotSpecified",
                     L"ExceptionWhenSetting", null, L"Exception setting \"%s\": \"Cannot convert value \"%s\" to type "
                     L"\"%s\".\"", name, to_string( value ), resolve_type( m->type ) );
    m->value = v;
    return TRUE;
}

/* assigns a property of an instance, converted to its type */
BOOL script_set_property( struct value *obj, struct property *prop, struct value *value )
{
    const struct script_type *t = obj->obj->data;
    const struct class_member *m = find_member( t, prop->name, FALSE, FALSE, -1 );
    struct value *v;

    if (!m)
    {
        prop->value = value;
        return TRUE;
    }
    if (!(v = typed_value( m->type, value )))
    {
        const WCHAR *type = resolve_type( m->type );
        throw_error( L"System.Management.Automation.SetValueInvocationException", L"NotSpecified",
                     L"ExceptionWhenSetting", null, value->type == V_STRING && derives_from( type, L"System.ValueType" ) ?
                     L"Exception setting \"%s\": \"Cannot convert value \"%s\" to type \"%s\". Error: \"Input string "
                     L"was not in a correct format.\"\"" : L"Exception setting \"%s\": \"Cannot convert the \"%s\" "
                     L"value of type \"%s\" to type \"%s\".\"", m->name, to_string( value ),
                     value->type == V_STRING && derives_from( type, L"System.ValueType" ) ? type : type_name( value ),
                     type );
    }
    prop->value = v;
    return TRUE;
}

/* [Class]@{...} and [Class]$custom (through the constructor without arguments, then the properties), and
 * [Class]$value (through a constructor whose one parameter takes the value as it is); NULL: no conversion */
struct value *script_convert( struct value *v, struct script_type *t )
{
    unsigned int i;

    if (is_script_instance( v ))
    {
        const struct script_type *c;
        for (c = v->obj->data; c; c = c->base_class) if (c == t) return v;
        return NULL;
    }
    if (v->type == V_HASH || (v->type == V_OBJECT && same( v->class_name, custom_object )))
    {
        struct value *obj = script_construct( t, NULL, 0, FALSE ), *names;
        if (!obj) return NULL;
        names = v->type == V_HASH ? NULL : property_names( v );
        for (i = 0; i < (names ? names->count : v->hash_count); i++)
        {
            WCHAR *name = names ? item( names, i )->s : to_string( v->entries[i].key );
            struct value *value = names ? member_of( v, name ) : v->entries[i].value;
            struct property *prop = find_property( obj, name );
            if (!prop)
            {
                struct text list = { NULL };
                unsigned int j;
                for (j = 0; j < obj->obj->count; j++)
                {
                    const struct class_member *m = find_member( t, obj->obj->props[j].name, FALSE, FALSE, -1 );
                    text_add( &list, format( j ? L" , [%s <%s>]" : L"[%s <%s>]", obj->obj->props[j].name,
                                             m && m->type ? resolve_type( m->type ) : L"System.Object" ) );
                }
                throw_convert( v, t->name, format( L"Cannot create object of type \"%s\". The %s property was not found "
                                                   L"for the %s object. The available property is: %s", t->name, name,
                                                   t->name, text_get( &list ) ) );
            }
            script_set_property( obj, prop, value );
        }
        return obj;
    }
    for (i = 0; i < t->count; i++)
    {
        const struct class_member *m = &t->members[i];
        struct parameter *p;
        if (!m->constructor || m->is_static || !m->params || m->params->count != 1) continue;
        p = m->params->kids[0]->param;
        if (p->type && !is_type( v, resolve_type( p->type ) )) continue;
        return script_construct( t, &v, 1, TRUE );
    }
    return NULL;
}

WCHAR *script_to_string( struct value *v )
{
    const struct script_type *t = v->obj->data;
    const struct class_member *m = find_member( t, L"ToString", TRUE, FALSE, 0 );
    if (!m) return xstrdup( v->class_name );
    return to_string( run_method( t, m, v, NULL, 0 ) );
}

/* comparisons through the class's Equals() and CompareTo(); FALSE if it has no such method */
BOOL script_compare( struct value *a, struct value *b, BOOL equality, int *order )
{
    const struct script_type *t = a->obj->data;
    const struct class_member *m = find_member( t, equality ? L"Equals" : L"CompareTo", TRUE, FALSE, 1 );
    struct value *r;

    if (!m) return FALSE;
    r = run_method( t, m, a, &b, 1 );
    if (equality) *order = !to_bool( r );
    else
    {
        LONGLONG n = to_int( r );
        *order = n < 0 ? -1 : n > 0;
    }
    return TRUE;
}

static void resolve_bases( struct script_type *t )
{
    unsigned int i;

    t->base = L"System.Object";
    for (i = 0; t->bases && i < t->bases->count; i++)
    {
        WCHAR *name = item( t->bases, i )->s;
        struct script_type *base = find_script_type( name );
        const WCHAR *full;

        if (base && !base->is_enum)
        {
            const struct script_type *c;
            if (i) definition_error( t->node, L"InterfaceNameExpected", L"Interface name expected." );
            for (c = base; c; c = c->base_class)
                if (c == t)
                    definition_error( t->node, L"CyclicInheritance", format( L"Class '%s' cannot inherit from itself.",
                                                                             t->name ) );
            t->base_class = base;
            t->base = base->name;
            continue;
        }
        if (is_interface( name )) continue;
        if (!(full = find_type( name )))
            definition_error( t->node, L"TypeNotFound", format( L"Unable to find type [%s].", name ) );
        if (i || (!same( full, L"System.Object" ) && !derives_from( full, L"System.Exception" )))
            definition_error( t->node, L"TypeNotSupportedAsBase",
                              format( L"The type '%s' cannot be the base class of a script class here.", full ) );
        t->base = full;
    }
}

/* defines what a text's definitions describe: first all names, then the enums' values, the classes' base classes and
 * their static members */
void define_types( struct script_type *list )
{
    struct script_type *t, **p, **batch;
    unsigned int count = 0, i, j;

    for (t = list; t; t = t->next) count++;
    batch = xalloc( count * sizeof(*batch) );
    for (t = list, i = 0; t; t = t->next) batch[i++] = t;
    for (i = 0; i < count; i++)
        for (j = i + 1; j < count; j++)
            if (same( batch[i]->name, batch[j]->name ))
                definition_error( batch[j]->node, L"MemberAlreadyDefined",
                                  format( L"Type '%s' has already been defined.", batch[j]->name ) );
    for (i = 0; i < count; i++)  /* a new definition replaces an old one */
        for (p = &script_types; *p; p = &(*p)->next)
            if (same( (*p)->name, batch[i]->name )) { *p = (*p)->next; break; }
    for (i = count; i--; )
    {
        batch[i]->next = script_types;
        script_types = batch[i];
    }
    for (i = 0; i < count; i++) if (batch[i]->is_enum) define_enum( batch[i] );
    for (i = 0; i < count; i++) if (!batch[i]->is_enum) resolve_bases( batch[i] );
    for (i = 0; i < count; i++)
        for (j = 0; !batch[i]->is_enum && j < batch[i]->count; j++)
        {
            struct class_member *m = &batch[i]->members[j];
            struct value *v;
            if (m->is_method || !m->is_static) continue;
            ctx.node = m->node;
            v = m->initial ? eval( m->initial ) : default_value( m->type );
            if (!(m->value = typed_value( m->type, v ))) throw_convert( v, resolve_type( m->type ), NULL );
        }
    for (i = 0; i < count; i++)
        for (j = 0; !batch[i]->is_enum && j < batch[i]->count; j++)
            if (batch[i]->members[j].constructor && batch[i]->members[j].is_static)
                run_method( batch[i], &batch[i]->members[j], NULL, NULL, 0 );
}
