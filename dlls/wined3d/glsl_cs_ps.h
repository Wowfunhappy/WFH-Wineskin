/*
 * WINESKIN: compute shaders drawn as fragment shaders.
 *
 * macOS's OpenGL 4.1 has no compute shaders; their dispatches run as OpenCL
 * kernels (glsl_cl.h, cl_compute.c). A compute shader whose only effects are
 * stores into texture views, each store reaching the texel at its thread's ID
 * (plus an offset the dispatch fixes), runs as the fragment shader of a draw:
 * the views' levels are its render targets, and each fragment runs
 * the thread its position names. The GLSL generator writes such a shader with
 * the thread IDs taken from the fragment's position
 * (shader_glsl_get_register_name()) and the stores assigning fragment outputs
 * (shader_glsl_store_uav()); a thread that stores nothing leaves its texel as
 * it was (discard). glsl_shader.c includes this file.
 *
 * The fragment shader has the GPU's texture caches and native filtering at
 * every level, where a kernel reads images of one level each through
 * OpenCL's sampler and selects levels itself; and the draw is OpenGL work,
 * which neither waits for nor ends a batch of OpenCL dispatches that touch
 * none of its resources.
 *
 * The shaders (shader_cs_ps_analyse()): no thread group shared memory,
 * barriers, atomics, counters, subroutines, or unordered access views other
 * than stores into 2D, 2D array or 3D texture views, all of one kind; every
 * store's address is, component by component, the thread ID's
 * (vThreadID.xy(z)), unchanged, plus an immediate or a constant buffer value
 * (iadd), or the same of the ID as a float rounded back (utof, add, ftou or
 * ftoi): the address of each store the same. Registers are followed at the
 * shader's top level, where each instruction runs once and in order; a
 * register written inside a branch or loop holds an unknown value after it,
 * and the address of a store inside a loop must be in registers the shader
 * writes at its top level only.
 *
 * The dispatches (wined3d_glsl_dispatch_as_draw()): direct ones, whose
 * offsets are integers (read from the constant buffer as the dispatch binds
 * it) and whose views are bound, of one size, of textures OpenGL draws to in
 * the view's format, and not read by the shader. A view of a 3D texture or
 * a 2D array is drawn as layers: one instance of a triangle for each of the
 * dispatch's layers, which a geometry shader sends to its layer (gl_Layer).
 * When every thread stores to every view or to none (each view has a store at
 * the top level and no thread returns early, or all stores are in one run of
 * instructions without control flow), one draw writes all views; otherwise
 * each view has a draw of its own, by a fragment shader that keeps the stores
 * into the others out.
 *
 * Texture views and samplers take the pixel shader's texture units, and
 * constant buffers its uniform block bindings; the draw leaves those, the
 * framebuffer and the rest of its state to be set again by the next draw
 * (wined3d_context_gl_prepare_generated_draw()).
 *
 * WINESKIN_NO_CS_PS=1 runs every dispatch on OpenCL. WINESKIN_CS_PS_STATS=1
 * reports the GPU time of these draws by shader.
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

/* The views stored into are the draw's render targets, at the indices of the
 * views: views 0 to 7. */
#define CS_PS_MAX_TARGETS WINED3D_MAX_RENDER_TARGETS
/* The program of the draw that writes every view at once. */
#define CS_PS_ALL CS_PS_MAX_TARGETS
/* What ends a batch of OpenCL dispatches for a draw's resources, for
 * WINESKIN_CL_STATS (wined3d_cl_flush_batch_for_op()). */
#define CS_PS_CL_FLUSH 59

/* A value the analysis follows: an immediate's bits, a constant buffer's
 * component, or a component of the thread ID: as an integer, plus "term"
 * (CS_PS_ID); as a float, plus "term" (CS_PS_ID_FLOAT); or that rounded to
 * an integer (CS_PS_ID_ROUND). A term of kind CS_PS_NONE adds nothing. */
enum cs_ps_value_kind
{
    CS_PS_NONE,
    CS_PS_IMM,
    CS_PS_CB,
    CS_PS_ID,
    CS_PS_ID_FLOAT,
    CS_PS_ID_ROUND,
};

struct cs_ps_term
{
    uint8_t kind; /* CS_PS_NONE, CS_PS_IMM or CS_PS_CB */
    uint8_t cb, component;
    uint16_t reg;
    uint32_t bits;
};

struct cs_ps_value
{
    uint8_t kind;
    uint8_t id;                /* the thread ID's component */
    bool round_unsigned;       /* CS_PS_ID_ROUND: ftou, not ftoi */
    struct cs_ps_term term;    /* CS_PS_IMM, CS_PS_CB: the value itself */
};

struct wined3d_cs_ps_program
{
    GLuint id, vs, gs, fs;
    GLint offset_location, layers_location, levels_location;
    bool failed;
};

struct wined3d_cs_ps
{
    bool supported;
    enum wined3d_shader_resource_type type; /* of the views stored into */
    uint32_t targets;                       /* the unordered access views stored into */
    bool together;                          /* every thread stores into every view or none */
    bool unconditional;                     /* every thread stores into every view */
    bool reported;                          /* WINESKIN_CS_PS_STATS: a dispatch that ran on OpenCL */
    unsigned int coord_size;
    struct cs_ps_value address[3];
    struct wined3d_cs_ps_program programs[CS_PS_MAX_TARGETS + 1]; /* by view, and CS_PS_ALL */
};

/* WINESKIN_CS_PS_STATS; see the top. */
static int cs_ps_stats = -1;

static bool cs_ps_term_equal(const struct cs_ps_term *a, const struct cs_ps_term *b)
{
    if (a->kind != b->kind)
        return false;
    if (a->kind == CS_PS_IMM)
        return a->bits == b->bits;
    if (a->kind == CS_PS_CB)
        return a->cb == b->cb && a->reg == b->reg && a->component == b->component;
    return true;
}

static bool cs_ps_value_equal(const struct cs_ps_value *a, const struct cs_ps_value *b)
{
    return a->kind == b->kind && a->id == b->id && a->round_unsigned == b->round_unsigned
            && cs_ps_term_equal(&a->term, &b->term);
}

struct cs_ps_analysis
{
    const struct wined3d_shader_reg_maps *reg_maps;
    struct cs_ps_value *temps;       /* four a register */
    uint8_t *nested_writes;          /* the components each register is written inside a branch or loop */
    unsigned int temp_count;
    unsigned int depth, loop_depth;
};

/* Component "c" of source "src" as an instruction writing component c of its destination reads it. */
static struct cs_ps_value cs_ps_src(const struct cs_ps_analysis *a, const struct wined3d_shader_src_param *src,
        unsigned int c)
{
    unsigned int component = shader_glsl_swizzle_get_component(src->swizzle, c);
    const struct wined3d_shader_register *reg = &src->reg;
    struct cs_ps_value v;

    memset(&v, 0, sizeof(v));
    if (src->modifiers != WINED3DSPSM_NONE || reg->idx[0].rel_addr || reg->idx[1].rel_addr)
        return v;
    switch (reg->type)
    {
        case WINED3DSPR_THREADID:
            if (component < 3)
            {
                v.kind = CS_PS_ID;
                v.id = component;
            }
            break;

        case WINED3DSPR_TEMP:
            if (reg->idx[0].offset < a->temp_count)
                v = a->temps[reg->idx[0].offset * 4 + component];
            break;

        case WINED3DSPR_IMMCONST:
            v.kind = v.term.kind = CS_PS_IMM;
            v.term.bits = reg->u.immconst_data[reg->immconst_type == WINED3D_IMMCONST_SCALAR ? 0 : component];
            break;

        case WINED3DSPR_CONSTBUFFER:
            if (reg->idx[0].offset >= WINED3D_MAX_CBS || reg->idx[1].offset >= a->reg_maps->cb_sizes[reg->idx[0].offset])
                break;
            v.kind = v.term.kind = CS_PS_CB;
            v.term.cb = reg->idx[0].offset;
            v.term.reg = reg->idx[1].offset;
            v.term.component = component;
            break;

        default:
            break;
    }
    return v;
}

/* A thread ID's component with nothing added, and a term: their sum. */
static bool cs_ps_add(struct cs_ps_value *dst, struct cs_ps_value id, struct cs_ps_value term, uint8_t kind)
{
    if (id.kind != kind || id.term.kind != CS_PS_NONE || (term.kind != CS_PS_IMM && term.kind != CS_PS_CB))
        return false;
    *dst = id;
    dst->term = term.term;
    return true;
}

/* What component "c" of an instruction's only destination holds after it. */
static struct cs_ps_value cs_ps_result(const struct cs_ps_analysis *a, const struct wined3d_shader_instruction *ins,
        unsigned int c)
{
    struct cs_ps_value v, s0, s1;

    memset(&v, 0, sizeof(v));
    switch (ins->handler_idx)
    {
        case WINED3DSIH_MOV:
            return cs_ps_src(a, &ins->src[0], c);

        case WINED3DSIH_UTOF:
        case WINED3DSIH_ITOF:
            s0 = cs_ps_src(a, &ins->src[0], c);
            if (s0.kind == CS_PS_ID && s0.term.kind == CS_PS_NONE)
            {
                s0.kind = CS_PS_ID_FLOAT;
                return s0;
            }
            break;

        case WINED3DSIH_ADD:
        case WINED3DSIH_IADD:
        {
            uint8_t kind = ins->handler_idx == WINED3DSIH_ADD ? CS_PS_ID_FLOAT : CS_PS_ID;

            s0 = cs_ps_src(a, &ins->src[0], c);
            s1 = cs_ps_src(a, &ins->src[1], c);
            if (cs_ps_add(&v, s0, s1, kind) || cs_ps_add(&v, s1, s0, kind))
                return v;
            memset(&v, 0, sizeof(v));
            break;
        }

        case WINED3DSIH_FTOU:
        case WINED3DSIH_FTOI:
            s0 = cs_ps_src(a, &ins->src[0], c);
            if (s0.kind == CS_PS_ID_FLOAT)
            {
                s0.kind = CS_PS_ID_ROUND;
                s0.round_unsigned = ins->handler_idx == WINED3DSIH_FTOU;
                return s0;
            }
            break;

        default:
            break;
    }
    return v;
}

static void cs_ps_track_writes(struct cs_ps_analysis *a, const struct wined3d_shader_instruction *ins)
{
    struct cs_ps_value values[4];
    unsigned int i, c, r;

    for (i = 0; i < ins->dst_count; ++i)
    {
        const struct wined3d_shader_dst_param *dst = &ins->dst[i];

        if (dst->reg.type != WINED3DSPR_TEMP || (r = dst->reg.idx[0].offset) >= a->temp_count)
            continue;
        for (c = 0; c < 4; ++c)
        {
            memset(&values[c], 0, sizeof(values[c]));
            if ((dst->write_mask & (1u << c)) && !a->depth && ins->dst_count == 1
                    && !dst->modifiers && !dst->shift)
                values[c] = cs_ps_result(a, ins, c);
        }
        for (c = 0; c < 4; ++c)
        {
            if (dst->write_mask & (1u << c))
                a->temps[r * 4 + c] = values[c];
        }
    }
}

static void cs_ps_track_depth(struct cs_ps_analysis *a, const struct wined3d_shader_instruction *ins)
{
    switch (ins->handler_idx)
    {
        case WINED3DSIH_LOOP:
        case WINED3DSIH_REP:
            ++a->loop_depth;
            /* fall through */
        case WINED3DSIH_IF:
        case WINED3DSIH_SWITCH:
            ++a->depth;
            break;

        case WINED3DSIH_ENDLOOP:
        case WINED3DSIH_ENDREP:
            if (a->loop_depth)
                --a->loop_depth;
            /* fall through */
        case WINED3DSIH_ENDIF:
        case WINED3DSIH_ENDSWITCH:
            if (a->depth)
                --a->depth;
            break;

        default:
            break;
    }
}

static bool cs_ps_reg_is(const struct wined3d_shader_register *reg, enum wined3d_shader_register_type type)
{
    return reg->type == type || (reg->idx[0].rel_addr && reg->idx[0].rel_addr->reg.type == type)
            || (reg->idx[1].rel_addr && reg->idx[1].rel_addr->reg.type == type);
}

/* Whether the shader can be drawn (see the top), and where its stores go. */
static void shader_cs_ps_analyse(const struct wined3d_shader *shader, struct wined3d_cs_ps *cs_ps)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_frontend *fe = shader->frontend;
    void *fe_data = shader->frontend_data;
    struct wined3d_shader_version version;
    struct wined3d_shader_instruction ins;
    struct cs_ps_analysis a;
    const char *why = "an instruction the frontend can't read";
    uint32_t top_level_stores = 0;
    bool early_return = false, returned = false, first = true, one_block = true;
    unsigned int block = 0, store_block = ~0u;
    unsigned int pass, i, c, idx;
    const DWORD *ptr;

    memset(cs_ps, 0, sizeof(*cs_ps));
    memset(&ins, 0, sizeof(ins));
    memset(&a, 0, sizeof(a));
    if (reg_maps->shader_version.major < 5 || reg_maps->labels || reg_maps->tgsm_count
            || reg_maps->uav_read_mask || reg_maps->uav_counter_mask || reg_maps->uav_atomic_mask)
    {
        why = "shared memory, subroutines, or loads, atomics or counters of views";
        goto done;
    }
    a.reg_maps = reg_maps;
    a.temp_count = reg_maps->temporary_count;
    if (!(a.temps = calloc(max(a.temp_count, 1) * 4, sizeof(*a.temps)))
            || !(a.nested_writes = calloc(max(a.temp_count, 1), sizeof(*a.nested_writes))))
        goto done;

    /* The first pass checks the instructions and notes where registers are
     * written; the second follows the values. */
    for (pass = 0; pass < 2; ++pass)
    {
        a.depth = a.loop_depth = 0;
        fe->shader_read_header(fe_data, &ptr, &version);
        while (!fe->shader_is_end(fe_data, &ptr))
        {
            fe->shader_read_instruction(fe_data, &ptr, &ins);
            if (ins.handler_idx == WINED3DSIH_TABLE_SIZE)
                goto done;
            /* A declaration's operands are in ins.declaration; ins.dst may hold another instruction's. */
            if (ins.handler_idx >= WINED3DSIH_DCL && ins.handler_idx <= WINED3DSIH_DCL_VERTICES_OUT)
                continue;

            if (!pass)
            {
                switch (ins.handler_idx)
                {
                    case WINED3DSIH_CALL:
                    case WINED3DSIH_CALLNZ:
                    case WINED3DSIH_FCALL:
                    case WINED3DSIH_LABEL:
                    case WINED3DSIH_SYNC:
                        why = "subroutines or barriers";
                        goto done;

                    case WINED3DSIH_RET:
                        if (a.depth)
                            early_return = true;
                        else
                            returned = true;
                        break;

                    case WINED3DSIH_RETP:
                        early_return = true;
                        break;

                    default:
                        break;
                }
                /* The instructions between two of these run in every thread or in none. */
                switch (ins.handler_idx)
                {
                    case WINED3DSIH_IF:
                    case WINED3DSIH_ELSE:
                    case WINED3DSIH_ENDIF:
                    case WINED3DSIH_LOOP:
                    case WINED3DSIH_ENDLOOP:
                    case WINED3DSIH_REP:
                    case WINED3DSIH_ENDREP:
                    case WINED3DSIH_SWITCH:
                    case WINED3DSIH_CASE:
                    case WINED3DSIH_DEFAULT:
                    case WINED3DSIH_ENDSWITCH:
                    case WINED3DSIH_BREAK:
                    case WINED3DSIH_BREAKC:
                    case WINED3DSIH_BREAKP:
                    case WINED3DSIH_CONTINUE:
                    case WINED3DSIH_CONTINUEP:
                    case WINED3DSIH_RET:
                    case WINED3DSIH_RETP:
                        ++block;
                        break;

                    default:
                        break;
                }
                for (i = 0; i < ins.src_count; ++i)
                {
                    if (cs_ps_reg_is(&ins.src[i].reg, WINED3DSPR_UAV)
                            || cs_ps_reg_is(&ins.src[i].reg, WINED3DSPR_GROUPSHAREDMEM))
                    {
                        why = "reads of views or shared memory";
                        goto done;
                    }
                }
                for (i = 0; i < ins.dst_count; ++i)
                {
                    const struct wined3d_shader_dst_param *dst = &ins.dst[i];

                    if (cs_ps_reg_is(&dst->reg, WINED3DSPR_GROUPSHAREDMEM)
                            || (cs_ps_reg_is(&dst->reg, WINED3DSPR_UAV) && ins.handler_idx != WINED3DSIH_STORE_UAV_TYPED))
                    {
                        why = "writes to views other than typed stores, or to shared memory";
                        goto done;
                    }
                    if (dst->reg.type == WINED3DSPR_TEMP && a.depth && dst->reg.idx[0].offset < a.temp_count)
                        a.nested_writes[dst->reg.idx[0].offset] |= dst->write_mask;
                }
                if (ins.handler_idx == WINED3DSIH_STORE_UAV_TYPED)
                {
                    enum wined3d_shader_resource_type type;

                    why = "stores into views that aren't of one kind of 2D, 2D array or 3D texture";
                    if ((idx = ins.dst[0].reg.idx[0].offset) >= CS_PS_MAX_TARGETS || ins.dst[0].reg.idx[0].rel_addr)
                        goto done;
                    type = reg_maps->uav_resource_info[idx].type;
                    if (type != WINED3D_SHADER_RESOURCE_TEXTURE_2D && type != WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY
                            && type != WINED3D_SHADER_RESOURCE_TEXTURE_3D)
                        goto done;
                    if (cs_ps->targets && type != cs_ps->type)
                        goto done;
                    cs_ps->type = type;
                    cs_ps->targets |= 1u << idx;
                    if (!a.depth && !early_return && !returned)
                        top_level_stores |= 1u << idx;
                    if (store_block != ~0u && store_block != block)
                        one_block = false;
                    store_block = block;
                }
                cs_ps_track_depth(&a, &ins);
                continue;
            }

            if (ins.handler_idx == WINED3DSIH_STORE_UAV_TYPED)
            {
                const struct wined3d_shader_src_param *coord = &ins.src[0];
                struct cs_ps_value address[3];

                cs_ps->coord_size = resource_type_info[cs_ps->type].coord_size;
                for (c = 0; c < cs_ps->coord_size; ++c)
                {
                    why = "a store at an address other than the thread's";
                    address[c] = cs_ps_src(&a, coord, c);
                    if ((address[c].kind != CS_PS_ID && address[c].kind != CS_PS_ID_ROUND) || address[c].id != c)
                        goto done;
                    /* Inside a loop, the next iteration may see a write further on. */
                    if (a.loop_depth && coord->reg.type == WINED3DSPR_TEMP
                            && (a.nested_writes[coord->reg.idx[0].offset]
                            & (1u << shader_glsl_swizzle_get_component(coord->swizzle, c))))
                        goto done;
                    if (!first && !cs_ps_value_equal(&address[c], &cs_ps->address[c]))
                        goto done;
                }
                memcpy(cs_ps->address, address, sizeof(address));
                first = false;
            }
            cs_ps_track_writes(&a, &ins);
            cs_ps_track_depth(&a, &ins);
        }
    }

    cs_ps->unconditional = top_level_stores == cs_ps->targets && !early_return;
    cs_ps->together = cs_ps->unconditional || one_block;
    cs_ps->supported = !!cs_ps->targets;
    why = "no stores";

done:
    free(a.temps);
    free(a.nested_writes);
    if (!cs_ps->supported)
        cs_ps->targets = 0;
    if (cs_ps_stats > 0 && !cs_ps->supported)
        MESSAGE("CSPS shader %08x: not drawn: %s (%s).\n", wined3d_shader_byte_code_hash(shader), why,
                debug_d3dshaderinstructionhandler(ins.handler_idx));
    TRACE("Compute shader %p: %s.\n", shader, cs_ps->supported ? "drawn" : why);
}

/* The analysis of the shader, made the first time it is asked for. */
static struct wined3d_cs_ps *shader_cs_ps_get(struct wined3d_shader *shader)
{
    struct glsl_shader_private *shader_data;

    if (!(shader_data = shader->backend_data))
    {
        if (!(shader_data = calloc(1, sizeof(*shader_data))))
            return NULL;
        shader->backend_data = shader_data;
    }
    if (!shader_data->cs_ps)
    {
        if (!(shader_data->cs_ps = calloc(1, sizeof(*shader_data->cs_ps))))
            return NULL;
        shader_cs_ps_analyse(shader, shader_data->cs_ps);
    }
    return shader_data->cs_ps;
}

static const char *cs_ps_vec_type(enum wined3d_data_type data_type)
{
    if (data_type == WINED3D_DATA_UINT)
        return "uvec4";
    if (data_type == WINED3D_DATA_INT)
        return "ivec4";
    return "vec4";
}

/* A store into an unordered access view, of a shader drawn by a program for
 * the views "targets" (shader_glsl_store_uav()): the value goes to the view's
 * output; a scalar immediate goes to every component. A store into another
 * view is left out. */
static void shader_cs_ps_store(const struct wined3d_shader_instruction *ins, unsigned int uav_idx, const char *value)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;

    if (uav_idx < CS_PS_MAX_TARGETS && (priv->cs_ps_targets & (1u << uav_idx)))
        shader_addline(ins->ctx->buffer, "cs_ps_out%u = %s(%s);\ncs_ps_stored%u = true;\n", uav_idx,
                cs_ps_vec_type(ins->ctx->reg_maps->uav_resource_info[uav_idx].data_type), value, uav_idx);
}

static GLuint cs_ps_compile(const struct wined3d_gl_info *gl_info, GLenum type, const char *source)
{
    GLuint id = GL_EXTCALL(glCreateShader(type));

    shader_glsl_compile(gl_info, id, source);
    return id;
}

/* The program of pass "pass" (a view's index, or CS_PS_ALL): a vertex shader
 * that makes a triangle over the viewport, of an instance a layer; for a
 * layered view, a geometry shader that sends it to its layer; and the
 * fragment shader. Context activation is done by the caller. */
static bool cs_ps_build_program(const struct wined3d_context_gl *context_gl, struct shader_glsl_priv *priv,
        const struct wined3d_shader *shader, struct wined3d_cs_ps *cs_ps, unsigned int pass)
{
    const struct wined3d_shader_thread_group_size *group_size = &shader->u.cs.thread_group_size;
    struct wined3d_cs_ps_program *program = &cs_ps->programs[pass];
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    bool layered = cs_ps->type != WINED3D_SHADER_RESOURCE_TEXTURE_2D;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    unsigned int i, location, tex_base, tex_count, cb_base, cb_count;
    struct shader_glsl_ctx_priv priv_ctx;
    struct wined3d_string_buffer *name;
    uint32_t targets, map;
    GLint status;

    targets = pass == CS_PS_ALL ? cs_ps->targets : 1u << pass;
    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.string_buffers = &priv->string_buffers;
    priv_ctx.cs_ps = true;
    priv_ctx.cs_ps_targets = targets;

    string_buffer_clear(buffer);
    shader_glsl_add_version_declaration(buffer, gl_info);
    shader_glsl_enable_extensions(buffer, gl_info);
    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);
    map = targets;
    while (map)
    {
        i = wined3d_bit_scan(&map);
        shader_addline(buffer, "out %s cs_ps_out%u;\nbool cs_ps_stored%u = false;\n",
                cs_ps_vec_type(reg_maps->uav_resource_info[i].data_type), i, i);
    }
    shader_addline(buffer, "uniform ivec3 cs_ps_offset;\n");
    if (layered)
        shader_addline(buffer, "flat in int cs_ps_layer;\n");
    shader_addline(buffer, "const ivec3 cs_ps_group = ivec3(%u, %u, %u);\nivec3 cs_ps_id;\nint cs_ps_local_index;\n",
            group_size->x, group_size->y, group_size->z);
    shader_addline(buffer, "void cs_ps_main()\n{\n");
    if (FAILED(shader_generate_code(shader, buffer, reg_maps, &priv_ctx, NULL, NULL)))
        return false;
    shader_addline(buffer, "}\n\nvoid main()\n{\n");
    shader_addline(buffer, "    ivec3 local;\n\n");
    shader_addline(buffer, "    cs_ps_id = ivec3(ivec2(gl_FragCoord.xy), %s) - cs_ps_offset;\n", layered ? "cs_ps_layer" : "0");
    shader_addline(buffer, "    local = cs_ps_id %% cs_ps_group;\n");
    shader_addline(buffer, "    cs_ps_local_index = (local.z * %u + local.y) * %u + local.x;\n",
            group_size->y, group_size->x);
    shader_addline(buffer, "    cs_ps_main();\n");
    /* A pass for all views stores into every one of them or none. */
    map = targets;
    if (pass != CS_PS_ALL || !cs_ps->unconditional)
        shader_addline(buffer, "    if (!cs_ps_stored%u)\n        discard;\n", wined3d_bit_scan(&map));
    shader_addline(buffer, "}\n");
    program->fs = cs_ps_compile(gl_info, GL_FRAGMENT_SHADER, buffer->buffer);

    string_buffer_clear(buffer);
    shader_glsl_add_version_declaration(buffer, gl_info);
    if (layered)
        shader_addline(buffer, "uniform ivec2 cs_ps_layers;\nflat out int cs_ps_vs_layer;\n");
    shader_addline(buffer, "void main()\n{\n"
            "    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n");
    if (layered)
        shader_addline(buffer, "    cs_ps_vs_layer = cs_ps_layers.x + gl_InstanceID;\n");
    shader_addline(buffer, "}\n");
    program->vs = cs_ps_compile(gl_info, GL_VERTEX_SHADER, buffer->buffer);

    if (layered)
    {
        string_buffer_clear(buffer);
        shader_glsl_add_version_declaration(buffer, gl_info);
        shader_addline(buffer, "layout(triangles) in;\nlayout(triangle_strip, max_vertices = 3) out;\n"
                "uniform ivec2 cs_ps_layers;\nflat in int cs_ps_vs_layer[];\nflat out int cs_ps_layer;\n"
                "void main()\n{\n    int i;\n\n    for (i = 0; i < 3; ++i)\n    {\n"
                "        gl_Position = gl_in[i].gl_Position;\n"
                "        gl_Layer = cs_ps_layers.y + cs_ps_vs_layer[0];\n"
                "        cs_ps_layer = cs_ps_vs_layer[0];\n"
                "        EmitVertex();\n    }\n}\n");
        program->gs = cs_ps_compile(gl_info, GL_GEOMETRY_SHADER, buffer->buffer);
    }

    program->id = GL_EXTCALL(glCreateProgram());
    GL_EXTCALL(glAttachShader(program->id, program->vs));
    if (program->gs)
        GL_EXTCALL(glAttachShader(program->id, program->gs));
    GL_EXTCALL(glAttachShader(program->id, program->fs));
    name = string_buffer_get(&priv->string_buffers);
    map = targets;
    location = 0;
    while (map)
    {
        i = wined3d_bit_scan(&map);
        string_buffer_sprintf(name, "cs_ps_out%u", i);
        GL_EXTCALL(glBindFragDataLocation(program->id, location++, name->buffer));
    }
    GL_EXTCALL(glLinkProgram(program->id));
    shader_glsl_validate_link(gl_info, program->id);
    GL_EXTCALL(glGetProgramiv(program->id, GL_LINK_STATUS, &status));
    checkGLcall("link a compute shader's draw program");
    if (!status)
    {
        string_buffer_release(&priv->string_buffers, name);
        WARN("Compute shader %p: the program of its draws failed to link.\n", shader);
        return false;
    }

    GL_EXTCALL(glUseProgram(program->id));
    wined3d_gl_limits_get_texture_unit_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &tex_base, &tex_count);
    shader_glsl_load_samplers_range(gl_info, priv, program->id, "cs", tex_base, tex_count, NULL);
    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &cb_base, &cb_count);
    for (i = 0; i < min(cb_count, WINED3D_MAX_CBS); ++i)
    {
        GLuint block_idx;

        if (!reg_maps->cb_sizes[i])
            continue;
        string_buffer_sprintf(name, "block_cs_cb%u", i);
        if ((block_idx = GL_EXTCALL(glGetUniformBlockIndex(program->id, name->buffer))) != GL_INVALID_INDEX)
            GL_EXTCALL(glUniformBlockBinding(program->id, block_idx, cb_base + i));
    }
    shader_glsl_load_icb(gl_info, priv, program->id, reg_maps);
    program->offset_location = GL_EXTCALL(glGetUniformLocation(program->id, "cs_ps_offset"));
    program->layers_location = GL_EXTCALL(glGetUniformLocation(program->id, "cs_ps_layers"));
    program->levels_location = GL_EXTCALL(glGetUniformLocation(program->id, "cs_levels"));
    GL_EXTCALL(glUseProgram(ctx_data->glsl_program ? ctx_data->glsl_program->id : 0));
    checkGLcall("set up a compute shader's draw program");
    string_buffer_release(&priv->string_buffers, name);
    TRACE("Compute shader %p: draw program %u for views %#x.\n", shader, program->id, targets);
    if (cs_ps_stats > 0)
        MESSAGE("CSPS shader %08x: drawn, views %#x%s.\n", wined3d_shader_byte_code_hash(shader), targets,
                cs_ps->type == WINED3D_SHADER_RESOURCE_TEXTURE_2D ? "" : ", in layers");
    return true;
}

static void cs_ps_release_program(const struct wined3d_gl_info *gl_info, struct wined3d_cs_ps_program *program)
{
    if (program->id)
        GL_EXTCALL(glDeleteProgram(program->id));
    if (program->vs)
        shader_glsl_release_object(gl_info, program->vs);
    if (program->gs)
        shader_glsl_release_object(gl_info, program->gs);
    if (program->fs)
        shader_glsl_release_object(gl_info, program->fs);
    memset(program, 0, sizeof(*program));
}

/* The program of pass "pass", built the first time it is asked for; NULL when it can't be. */
static const struct wined3d_cs_ps_program *cs_ps_get_program(struct wined3d_context_gl *context_gl,
        struct wined3d_shader *shader, struct wined3d_cs_ps *cs_ps, unsigned int pass)
{
    struct wined3d_cs_ps_program *program = &cs_ps->programs[pass];

    if (program->failed)
        return NULL;
    if (!program->id && !cs_ps_build_program(context_gl, shader->device->shader_priv, shader, cs_ps, pass))
    {
        cs_ps_release_program(context_gl->gl_info, program);
        program->failed = true;
        return NULL;
    }
    return program;
}

static void shader_cs_ps_destroy(struct wined3d_device *device, struct glsl_shader_private *shader_data)
{
    struct wined3d_context *context = NULL;
    unsigned int i;

    if (!shader_data->cs_ps)
        return;
    for (i = 0; i < ARRAY_SIZE(shader_data->cs_ps->programs); ++i)
    {
        if (!shader_data->cs_ps->programs[i].id)
            continue;
        if (!context)
            context = context_acquire(device, NULL, 0);
        cs_ps_release_program(wined3d_context_gl(context)->gl_info, &shader_data->cs_ps->programs[i]);
    }
    if (context)
        context_release(context);
    free(shader_data->cs_ps);
    shader_data->cs_ps = NULL;
}

/* The offset a dispatch adds to a component of the thread ID to make an
 * address component, as an integer. */
static bool cs_ps_offset(const struct wined3d_state *state, const struct wined3d_shader_reg_maps *reg_maps,
        const struct cs_ps_value *v, int *offset)
{
    uint32_t bits, size;
    const BYTE *data;
    float f;

    if (v->term.kind == CS_PS_NONE)
    {
        *offset = 0;
        return true;
    }
    if (v->term.kind == CS_PS_IMM)
    {
        bits = v->term.bits;
    }
    else
    {
        if (!(data = wined3d_cl_cb_host_data(state, reg_maps, v->term.cb, &size))
                || v->term.reg * 16u + v->term.component * 4u + 4u > size)
            return false;
        memcpy(&bits, data + v->term.reg * 16u + v->term.component * 4u, sizeof(bits));
    }
    if (v->kind == CS_PS_ID)
    {
        *offset = (int32_t)bits;
        return true;
    }
    /* The ID as a float, plus the offset, rounded back: exact for an integer
     * offset; ftou takes every negative sum to 0. */
    memcpy(&f, &bits, sizeof(f));
    if (!(f >= -1048576.0f && f <= 1048576.0f) || f != floorf(f) || (v->round_unsigned && f < 0.0f))
        return false;
    *offset = (int)f;
    return true;
}

/* WINESKIN_CS_PS_STATS=1: the GPU time of the draws, by shader, from GL_TIME_ELAPSED queries read when
 * they are there, unless WINESKIN_GPU_TIMES has its own queries open around draws; reported every 1000
 * draws. */
#define CS_PS_TIMINGS 64

static struct
{
    GLuint query;
    uint32_t hash;
    bool pending;
} cs_ps_timings[CS_PS_TIMINGS];
static unsigned int cs_ps_timing_next, cs_ps_timed;
static struct
{
    uint32_t hash;
    unsigned int count;
    double us;
} cs_ps_totals[32];

static void cs_ps_collect_timings(const struct wined3d_gl_info *gl_info)
{
    GLuint64 elapsed;
    GLuint available;
    unsigned int i, j;

    for (i = 0; i < CS_PS_TIMINGS; ++i)
    {
        if (!cs_ps_timings[i].pending)
            continue;
        GL_EXTCALL(glGetQueryObjectuiv(cs_ps_timings[i].query, GL_QUERY_RESULT_AVAILABLE, &available));
        if (!available)
            continue;
        GL_EXTCALL(glGetQueryObjectui64v(cs_ps_timings[i].query, GL_QUERY_RESULT, &elapsed));
        cs_ps_timings[i].pending = false;
        for (j = 0; j < ARRAY_SIZE(cs_ps_totals); ++j)
        {
            if (cs_ps_totals[j].hash == cs_ps_timings[i].hash || !cs_ps_totals[j].count)
                break;
        }
        if (j == ARRAY_SIZE(cs_ps_totals))
            continue;
        cs_ps_totals[j].hash = cs_ps_timings[i].hash;
        ++cs_ps_totals[j].count;
        cs_ps_totals[j].us += elapsed / 1000.0;
        if (++cs_ps_timed == 1000)
        {
            for (j = 0; j < ARRAY_SIZE(cs_ps_totals) && cs_ps_totals[j].count; ++j)
                MESSAGE("CSPS shader %08x: %u x %.1f us\n", cs_ps_totals[j].hash, cs_ps_totals[j].count,
                        cs_ps_totals[j].us / cs_ps_totals[j].count);
            memset(cs_ps_totals, 0, sizeof(cs_ps_totals));
            cs_ps_timed = 0;
        }
    }
}

static int cs_ps_timing_begin(const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader)
{
    unsigned int i = cs_ps_timing_next;

    cs_ps_collect_timings(gl_info);
    if (cs_ps_timings[i].pending || wined3d_gl_gpu_times_active)
        return -1;
    if (!cs_ps_timings[i].query)
        GL_EXTCALL(glGenQueries(1, &cs_ps_timings[i].query));
    cs_ps_timings[i].hash = wined3d_shader_byte_code_hash(shader);
    GL_EXTCALL(glBeginQuery(GL_TIME_ELAPSED, cs_ps_timings[i].query));
    cs_ps_timing_next = (i + 1) % CS_PS_TIMINGS;
    return i;
}

static void cs_ps_timing_end(const struct wined3d_gl_info *gl_info, int i)
{
    if (i < 0)
        return;
    GL_EXTCALL(glEndQuery(GL_TIME_ELAPSED));
    cs_ps_timings[i].pending = true;
}

/* WINESKIN_CS_PS_STATS: why a dispatch of a shader that can be drawn runs on
 * OpenCL, the first time one does. */
static bool cs_ps_fallback(struct wined3d_cs_ps *cs_ps, const struct wined3d_shader *shader, const char *why)
{
    if (cs_ps_stats > 0 && !cs_ps->reported)
    {
        MESSAGE("CSPS shader %08x: a dispatch on OpenCL: %s.\n", wined3d_shader_byte_code_hash(shader), why);
        cs_ps->reported = true;
    }
    return false;
}

/* Runs a dispatch as draws, where it can be (see the top). Context activation
 * is done by the caller. */
bool wined3d_glsl_dispatch_as_draw(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        const struct wined3d_dispatch_parameters *parameters)
{
    static int disabled = -1;
    struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_COMPUTE];
    struct wined3d_rendertarget_info targets[CS_PS_MAX_TARGETS];
    struct wined3d_unordered_access_view *views[CS_PS_MAX_TARGETS];
    unsigned int view_idx[CS_PS_MAX_TARGETS];
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int tex_base, tex_count, cb_base, cb_count;
    const struct wined3d_shader_thread_group_size *group_size;
    const struct wined3d_cs_ps_program *programs[CS_PS_MAX_TARGETS + 1];
    unsigned int i, j, pass, target_count = 0, width = 0, height = 0, layers = 1, first_layer = 0;
    struct wined3d_shader_resource_view *view;
    const struct wined3d_shader_reg_maps *reg_maps;
    int offset[3] = {0}, x0, x1, y0, y1, z0, z1, timing;
    GLint levels[MAX_SHADER_RESOURCE_VIEWS];
    struct wined3d_device *device;
    struct shader_glsl_priv *priv;
    struct wined3d_cs_ps *cs_ps;
    UINT64 extent[3];
    uint32_t map;

    if (disabled < 0)
        disabled = !!getenv("WINESKIN_NO_CS_PS");
    if (cs_ps_stats < 0)
        cs_ps_stats = !!getenv("WINESKIN_CS_PS_STATS");
    if (disabled || !shader || parameters->indirect)
        return false;
    device = shader->device;
    priv = device->shader_priv;
    if (device->shader_backend != &glsl_shader_backend || priv->use_vkd3d
            || shader_glsl_use_layout_binding_qualifier(gl_info) || !gl_info->fbo_ops.glFramebufferTexture
            || !(cs_ps = shader_cs_ps_get(shader)) || !cs_ps->supported)
        return false;
    reg_maps = &shader->reg_maps;
    group_size = &shader->u.cs.thread_group_size;

    extent[0] = (UINT64)parameters->u.direct.group_count_x * group_size->x;
    extent[1] = (UINT64)parameters->u.direct.group_count_y * group_size->y;
    extent[2] = (UINT64)parameters->u.direct.group_count_z * group_size->z;
    if (!extent[0] || !extent[1] || !extent[2])
        return false;
    for (i = 0; i < 3; ++i)
    {
        if (extent[i] > (1u << 24))
            return cs_ps_fallback(cs_ps, shader, "too many threads");
    }
    if (cs_ps->type == WINED3D_SHADER_RESOURCE_TEXTURE_2D && extent[2] != 1)
        return cs_ps_fallback(cs_ps, shader, "threads of a 2D view's texels in several layers");

    /* The views: bound, of one size, drawn to in their format. */
    wined3d_gl_limits_get_texture_unit_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &tex_base, &tex_count);
    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &cb_base, &cb_count);
    if (reg_maps->sampler_map.count > tex_count)
    {
        if (cs_ps_stats > 0 && !cs_ps->reported)
        {
            unsigned int bound = 0;

            for (i = 0; i < reg_maps->sampler_map.count; ++i)
                bound += !!state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][reg_maps->sampler_map.entries[i].resource_idx];
            MESSAGE("CSPS shader %08x: %u samplers, %u of them of views bound.\n",
                    wined3d_shader_byte_code_hash(shader), (unsigned int)reg_maps->sampler_map.count, bound);
        }
        return cs_ps_fallback(cs_ps, shader, "more samplers than a fragment shader has");
    }
    /* The fragment shader would have to compute the filter (wined3d_sampler_emulates_minmax()). */
    if (wined3d_minmax_sampler_count && wined3d_shader_get_minmax_mask(shader, state))
        return cs_ps_fallback(cs_ps, shader, "a sampler with a minimum or maximum filter");
    for (i = 0; i < WINED3D_MAX_CBS; ++i)
    {
        if (reg_maps->cb_sizes[i] && i >= cb_count)
            return cs_ps_fallback(cs_ps, shader, "more constant buffers than a fragment shader has");
    }
    memset(targets, 0, sizeof(targets));
    map = cs_ps->targets;
    while (map)
    {
        struct wined3d_unordered_access_view *uav;
        struct wined3d_texture *texture;
        unsigned int level, w, h, d, first, count;
        bool integer;

        i = wined3d_bit_scan(&map);
        if (!(uav = state->unordered_access_view[WINED3D_PIPELINE_COMPUTE][i])
                || uav->resource->type == WINED3D_RTYPE_BUFFER)
            return cs_ps_fallback(cs_ps, shader, "a view stored into is unbound or a buffer");
        texture = texture_from_resource(uav->resource);
        level = uav->desc.u.texture.level_idx;
        integer = reg_maps->uav_resource_info[i].data_type == WINED3D_DATA_INT
                || reg_maps->uav_resource_info[i].data_type == WINED3D_DATA_UINT;
        if (texture->resource.multisample_type || wined3d_texture_gl(texture)->current_renderbuffer
                || !(uav->format->caps[uav->resource->gl_type] & WINED3D_FORMAT_CAP_RENDERTARGET)
                || integer != !!(uav->format->attrs & WINED3D_FORMAT_ATTR_INTEGER)
                || wined3d_gl_get_internal_format(uav->resource, wined3d_format_gl(uav->format), false)
                != wined3d_gl_get_internal_format(uav->resource, wined3d_format_gl(uav->resource->format), false))
            return cs_ps_fallback(cs_ps, shader, "a view stored into can't be drawn to in its format");
        w = wined3d_texture_get_level_width(texture, level);
        h = wined3d_texture_get_level_height(texture, level);
        first = uav->desc.u.texture.layer_idx;
        count = uav->desc.u.texture.layer_count;
        switch (cs_ps->type)
        {
            case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
                if (uav->resource->type != WINED3D_RTYPE_TEXTURE_2D)
                    return cs_ps_fallback(cs_ps, shader, "a view of another kind of texture");
                targets[target_count].sub_resource_idx = first * texture->level_count + level;
                targets[target_count].layer_count = 1;
                d = 1;
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
                if (uav->resource->type != WINED3D_RTYPE_TEXTURE_2D)
                    return cs_ps_fallback(cs_ps, shader, "a view of another kind of texture");
                targets[target_count].sub_resource_idx = level;
                targets[target_count].layer_count = texture->layer_count;
                d = count;
                break;

            default:
                if (uav->resource->type != WINED3D_RTYPE_TEXTURE_3D)
                    return cs_ps_fallback(cs_ps, shader, "a view of another kind of texture");
                targets[target_count].sub_resource_idx = level;
                targets[target_count].layer_count = wined3d_texture_get_level_depth(texture, level);
                d = count;
                break;
        }
        targets[target_count].resource = uav->resource;
        if (target_count && (w != width || h != height || d != layers || first != first_layer))
            return cs_ps_fallback(cs_ps, shader, "views of different sizes");
        width = w;
        height = h;
        layers = d;
        first_layer = first;
        view_idx[target_count] = i;
        views[target_count++] = uav;
    }
    if (cs_ps->type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
        first_layer = 0;

    /* The shader reads none of them. */
    for (i = 0; i < ARRAY_SIZE(reg_maps->resource_info); ++i)
    {
        if (!reg_maps->resource_info[i].type || !(view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i]))
            continue;
        for (j = 0; j < target_count; ++j)
        {
            if (view->resource == views[j]->resource)
                return cs_ps_fallback(cs_ps, shader, "a view it stores into is a texture it reads");
        }
    }

    for (i = 0; i < cs_ps->coord_size; ++i)
    {
        if (!cs_ps_offset(state, reg_maps, &cs_ps->address[i], &offset[i]))
            return cs_ps_fallback(cs_ps, shader, "an address offset that isn't an integer, or isn't in memory");
    }
    x0 = max(offset[0], 0);
    x1 = min((INT64)offset[0] + (INT64)extent[0], (INT64)width);
    y0 = max(offset[1], 0);
    y1 = min((INT64)offset[1] + (INT64)extent[1], (INT64)height);
    z0 = max(offset[2], 0);
    z1 = min((INT64)offset[2] + (INT64)extent[2], (INT64)layers);

    for (pass = 0; pass <= CS_PS_MAX_TARGETS; ++pass)
    {
        programs[pass] = NULL;
        if (cs_ps->together ? pass != CS_PS_ALL : pass == CS_PS_ALL || !(cs_ps->targets & (1u << pass)))
            continue;
        if (!(programs[pass] = cs_ps_get_program(context_gl, shader, cs_ps, pass)))
            return cs_ps_fallback(cs_ps, shader, "no program");
    }
    TRACE("Dispatching %ux%ux%u groups of compute shader %p as draws over [%d, %d) x [%d, %d) x [%d, %d).\n",
            parameters->u.direct.group_count_x, parameters->u.direct.group_count_y,
            parameters->u.direct.group_count_z, shader, x0, x1, y0, y1, z0, z1);
    if (x0 >= x1 || y0 >= y1 || z0 >= z1)
        return true;

    /* A batch of OpenCL dispatches that uses the resources runs first, and words newer than their images go
     * back to them. */
    if (wined3d_cl_pending(device))
    {
        bool conflict = false;

        for (i = 0; i < target_count && !conflict; ++i)
            conflict = wined3d_cl_batch_uses_resource(device, views[i]->resource);
        for (i = 0; i < WINED3D_MAX_CBS && !conflict; ++i)
        {
            if (reg_maps->cb_sizes[i] && state->cb[WINED3D_SHADER_TYPE_COMPUTE][i].buffer)
                conflict = wined3d_cl_batch_uses_resource(device,
                        &state->cb[WINED3D_SHADER_TYPE_COMPUTE][i].buffer->resource);
        }
        for (i = 0; i < ARRAY_SIZE(reg_maps->resource_info) && !conflict; ++i)
        {
            if (reg_maps->resource_info[i].type && (view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i]))
                conflict = wined3d_cl_batch_uses_resource(device, view->resource);
        }
        if (conflict)
        {
            bool words = false;

            for (i = 0; i < target_count && !words; ++i)
                words = wined3d_cl_words_dirty(device, views[i]->resource);
            for (i = 0; i < ARRAY_SIZE(reg_maps->resource_info) && !words; ++i)
            {
                if (reg_maps->resource_info[i].type
                        && (view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][i]))
                    words = wined3d_cl_words_dirty(device, view->resource);
            }
            wined3d_cl_flush_batch_for_op(device, CS_PS_CL_FLUSH, words);
        }
    }

    wined3d_context_gl_load_compute_resources(context_gl, state);
    for (i = 0; i < WINED3D_MAX_CBS; ++i)
    {
        const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][i];

        if (reg_maps->cb_sizes[i] && cb->buffer && !cb->buffer->buffer_object)
            return cs_ps_fallback(cs_ps, shader, "a constant buffer without a buffer object");
    }
    for (i = 0; i < target_count; ++i)
        wined3d_texture_load(texture_from_resource(views[i]->resource), &context_gl->c, FALSE);

    wined3d_context_gl_order_nvfp_draw(context_gl);
    wined3d_context_gl_prepare_generated_draw(context_gl);
    gl_info->gl_ops.gl.p_glViewport(x0, y0, x1 - x0, y1 - y0);

    for (i = 0; i < reg_maps->sampler_map.count; ++i)
    {
        const struct wined3d_shader_sampler_map_entry *entry = &reg_maps->sampler_map.entries[i];
        unsigned int unit = tex_base + entry->bind_idx;
        struct wined3d_sampler *sampler;

        levels[entry->bind_idx] = 0;
        if (!(view = state->shader_resource_view[WINED3D_SHADER_TYPE_COMPUTE][entry->resource_idx]))
        {
            wined3d_context_gl_active_texture(context_gl, gl_info, unit);
            wined3d_context_gl_bind_texture(context_gl, GL_NONE, 0);
            if (gl_info->supported[ARB_SAMPLER_OBJECTS])
                GL_EXTCALL(glBindSampler(unit, 0));
            continue;
        }
        if (entry->sampler_idx == WINED3D_SAMPLER_DEFAULT)
            sampler = device->default_sampler;
        else if (!(sampler = state->sampler[WINED3D_SHADER_TYPE_COMPUTE][entry->sampler_idx]))
            sampler = device->null_sampler;
        wined3d_shader_resource_view_gl_bind(wined3d_shader_resource_view_gl(view), unit,
                wined3d_sampler_gl(sampler), context_gl, wined3d_shader_resource_words4(reg_maps, entry->resource_idx));
        if (view->resource->type != WINED3D_RTYPE_BUFFER)
            levels[entry->bind_idx] = view->resource->multisample_type
                    ? wined3d_resource_get_sample_count(view->resource) : view->desc.u.texture.level_count;
    }
    for (i = 0; i < min(cb_count, WINED3D_MAX_CBS); ++i)
    {
        const struct wined3d_constant_buffer_state *cb = &state->cb[WINED3D_SHADER_TYPE_COMPUTE][i];
        struct wined3d_bo_gl *bo_gl;

        if (!reg_maps->cb_sizes[i])
            continue;
        if (!cb->buffer)
        {
            GL_EXTCALL(glBindBufferBase(GL_UNIFORM_BUFFER, cb_base + i, 0));
            continue;
        }
        bo_gl = wined3d_bo_gl(cb->buffer->buffer_object);
        wined3d_bo_gl_update_stale(context_gl, bo_gl);
        GL_EXTCALL(glBindBufferRange(GL_UNIFORM_BUFFER, cb_base + i, bo_gl->id, bo_gl->b.buffer_offset + cb->offset,
                min(cb->size, cb->buffer->resource.size - cb->offset)));
    }
    checkGLcall("bind a compute shader's resources for its draws");

    for (pass = 0; pass <= CS_PS_MAX_TARGETS; ++pass)
    {
        struct wined3d_rendertarget_info pass_targets[CS_PS_MAX_TARGETS];
        unsigned int count = 0;

        if (!programs[pass])
            continue;
        if (pass == CS_PS_ALL)
        {
            memcpy(pass_targets, targets, target_count * sizeof(*targets));
            count = target_count;
        }
        else
        {
            for (i = 0; i < target_count; ++i)
            {
                if (view_idx[i] == pass)
                    pass_targets[count++] = targets[i];
            }
        }
        wined3d_context_gl_apply_fbo_state_targets(context_gl, pass_targets, count);
        GL_EXTCALL(glUseProgram(programs[pass]->id));
        GL_EXTCALL(glUniform3i(programs[pass]->offset_location, offset[0], offset[1], offset[2]));
        if (programs[pass]->layers_location != -1)
            GL_EXTCALL(glUniform2i(programs[pass]->layers_location, z0, first_layer));
        if (programs[pass]->levels_location != -1)
            GL_EXTCALL(glUniform1iv(programs[pass]->levels_location, reg_maps->sampler_map.count, levels));
        timing = cs_ps_stats > 0 ? cs_ps_timing_begin(gl_info, shader) : -1;
        if (cs_ps->type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
            gl_info->gl_ops.gl.p_glDrawArrays(GL_TRIANGLES, 0, 3);
        else
            GL_EXTCALL(glDrawArraysInstanced(GL_TRIANGLES, 0, 3, z1 - z0));
        cs_ps_timing_end(gl_info, timing);
        checkGLcall("draw a compute shader");
    }
    GL_EXTCALL(glUseProgram(0));
    context_invalidate_state(&context_gl->c, STATE_GRAPHICS_CONSTANT_BUFFER(WINED3D_SHADER_TYPE_PIXEL));
    context_invalidate_state(&context_gl->c, STATE_FRAMEBUFFER);
    for (i = 0; i < target_count; ++i)
        wined3d_unordered_access_view_invalidate_location(views[i], ~WINED3D_LOCATION_TEXTURE_RGB);
    return true;
}
