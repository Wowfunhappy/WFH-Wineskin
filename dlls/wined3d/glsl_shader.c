/*
 * GLSL pixel and vertex shader implementation
 *
 * Copyright 2006 Jason Green
 * Copyright 2006-2007 Henri Verbeet
 * Copyright 2007-2009, 2013 Stefan Dösinger for CodeWeavers
 * Copyright 2009-2011 Henri Verbeet for CodeWeavers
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

/*
 * D3D shader asm has swizzles on source parameters, and write masks for
 * destination parameters. GLSL uses swizzles for both. The result of this is
 * that for example "mov dst.xw, src.zyxw" becomes "dst.xw = src.zw" in GLSL.
 * Ie, to generate a proper GLSL source swizzle, we need to take the D3D write
 * mask for the destination parameter into account.
 */

#include <limits.h>
#include <stdio.h>

#include "wined3d_private.h"
#include "wined3d_gl.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d_shader);
WINE_DECLARE_DEBUG_CHANNEL(d3d);
WINE_DECLARE_DEBUG_CHANNEL(winediag);
WINE_DECLARE_DEBUG_CHANNEL(d3d_nvfp); /* WINESKIN: nv_fastpath.c */

#define WINED3D_GLSL_SAMPLE_PROJECTED   0x01
#define WINED3D_GLSL_SAMPLE_LOD         0x02
#define WINED3D_GLSL_SAMPLE_GRAD        0x04
#define WINED3D_GLSL_SAMPLE_LOAD        0x08
#define WINED3D_GLSL_SAMPLE_OFFSET      0x10

static const struct
{
    unsigned int coord_size;
    unsigned int resinfo_size;
    const char *type_part;
}
resource_type_info[] =
{
    {0, 0, ""},        /* WINED3D_SHADER_RESOURCE_NONE */
    {1, 1, "Buffer"},  /* WINED3D_SHADER_RESOURCE_BUFFER */
    {1, 1, "1D"},      /* WINED3D_SHADER_RESOURCE_TEXTURE_1D */
    {2, 2, "2D"},      /* WINED3D_SHADER_RESOURCE_TEXTURE_2D */
    {2, 2, ""},        /* WINED3D_SHADER_RESOURCE_TEXTURE_2DMS */
    {3, 3, "3D"},      /* WINED3D_SHADER_RESOURCE_TEXTURE_3D */
    {3, 2, "Cube"},    /* WINED3D_SHADER_RESOURCE_TEXTURE_CUBE */
    {2, 2, ""},        /* WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY */
    {3, 3, "2DArray"}, /* WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY */
    {3, 3, ""},        /* WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY */
    {4, 3, ""},        /* WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY */
};

static const struct
{
    enum wined3d_data_type data_type;
    const char *glsl_scalar_type;
    const char *glsl_vector_type;
}
component_type_info[] =
{
    {WINED3D_DATA_FLOAT, "float", "vec"},  /* WINED3D_TYPE_UNKNOWN */
    {WINED3D_DATA_UINT,  "uint",  "uvec"}, /* WINED3D_TYPE_UINT */
    {WINED3D_DATA_INT,   "int",   "ivec"}, /* WINED3D_TYPE_INT */
    {WINED3D_DATA_FLOAT, "float", "vec"},  /* WINED3D_TYPE_FLOAT */
};

struct glsl_dst_param
{
    char reg_name[150];
    char mask_str[6];
};

struct glsl_src_param
{
    char param_str[200];
};

struct glsl_sample_function
{
    struct wined3d_string_buffer *name;
    unsigned int coord_mask;
    unsigned int deriv_mask;
    enum wined3d_data_type data_type;
    BOOL output_single_component;
    unsigned int offset_size;
};

enum heap_node_op
{
    HEAP_NODE_TRAVERSE_LEFT,
    HEAP_NODE_TRAVERSE_RIGHT,
    HEAP_NODE_POP,
};

struct constant_entry
{
    unsigned int idx;
    unsigned int version;
};

struct constant_heap
{
    struct constant_entry *entries;
    BOOL *contained;
    unsigned int *positions;
    unsigned int size;
};

/* GLSL shader private data */
/* WINESKIN: OpenGL objects made ahead, see shader_glsl_create_object() */
enum glsl_object_pool
{
    GLSL_POOL_VERTEX,
    GLSL_POOL_FRAGMENT,
    GLSL_POOL_GEOMETRY,
    GLSL_POOL_PROGRAM,
    GLSL_POOL_COUNT,
};
#define GLSL_POOL_SIZE 16

struct shader_glsl_priv
{
    bool use_vkd3d;
    /* WINESKIN: see shader_glsl_create_object() */
    GLuint object_pool[GLSL_POOL_COUNT][GLSL_POOL_SIZE];
    unsigned int object_pool_count[GLSL_POOL_COUNT];

    struct wined3d_string_buffer shader_buffer;
    struct wined3d_string_buffer_list string_buffers;
    struct wine_rb_tree program_lookup;
    struct constant_heap vconst_heap;
    struct constant_heap pconst_heap;
    unsigned char *stack;
    UINT next_constant_version;

    const struct wined3d_vertex_pipe_ops *vertex_pipe;
    const struct wined3d_fragment_pipe_ops *fragment_pipe;
    struct wine_rb_tree ffp_vertex_shaders;
    struct wine_rb_tree ffp_fragment_shaders;
    BOOL legacy_lighting;
    GLuint empty_ps_id; /* WINESKIN: see shader_glsl_get_empty_fragment_shader() */
    GLuint empty_depth_bias_ps_id; /* WINESKIN: see shader_glsl_get_empty_fragment_shader() */
    /* WINESKIN: see struct glsl_shared_shader */
    struct wine_rb_tree shared_by_hash;
    struct wine_rb_tree shared_by_id;
    /* WINESKIN: the translation the fragment shader just generated carries
     * (struct glsl_nvfp_program), taken by find_glsl_fragment_shader(), and
     * whether to generate without one (a carrier that did not compile). */
    struct glsl_nvfp_program *nvfp_pending;
    bool nvfp_suppress;
    /* WINESKIN: see wined3d_glsl_make_shader_room(): whether objects are released, whether all are before each new
     * program (for tests), the objects that hold their code, least recently attached first (struct
     * glsl_shared_shader), and how many those are and how many hold a placeholder's. "wanted" is set by the thread
     * that watches the address space, and "room" counts the objects still to give up for it. While a generator runs
     * again for an object (shader_glsl_regenerate()), "restore_id" is that object, "restore_hash" the hash of its
     * source, "generated" whether the generator reached its compile, and "restored" whether it compiled the source;
     * "restores" counts the objects that got their source back (shader_glsl_restore_object()). */
    struct
    {
        bool enabled, always;
        struct list idle;
        LONG idle_count, wanted;
        unsigned int room;
        HANDLE thread, stop;
        unsigned int released, restores;
        GLuint restore_id;
        UINT64 restore_hash;
        bool generated, restored;
    } release;
};

struct glsl_vs_program
{
    struct list shader_entry;
    GLuint id;
    GLenum vertex_color_clamp;
    GLint uniform_f_locations[WINED3D_MAX_VS_CONSTS_F];
    GLint uniform_i_locations[WINED3D_MAX_CONSTS_I];
    GLint uniform_b_locations[WINED3D_MAX_CONSTS_B];
    GLint pos_fixup_location;
    GLint base_vertex_id_location;

    GLint modelview_matrix_location[MAX_VERTEX_BLENDS];
    GLint projection_matrix_location;
    GLint normal_matrix_location;
    GLint texture_matrix_location[WINED3D_MAX_FFP_TEXTURES];
    GLint material_ambient_location;
    GLint material_diffuse_location;
    GLint material_specular_location;
    GLint material_emissive_location;
    GLint material_shininess_location;
    GLint light_ambient_location;
    struct
    {
        GLint diffuse;
        GLint specular;
        GLint ambient;
        GLint position;
        GLint direction;
        GLint range;
        GLint falloff;
        GLint c_att;
        GLint l_att;
        GLint q_att;
        GLint cos_htheta;
        GLint cos_hphi;
    } light_location[WINED3D_MAX_ACTIVE_LIGHTS];
    GLint pointsize_location;
    GLint pointsize_min_location;
    GLint pointsize_max_location;
    GLint pointsize_c_att_location;
    GLint pointsize_l_att_location;
    GLint pointsize_q_att_location;
    GLint clip_planes_location;
    /* WINESKIN: texture_pool_gl.c: the locations of vs_pool<n> and the values they hold. */
    GLint pool_location[WINED3D_MAX_POOL_SAMPLERS];
    float pool_value[WINED3D_MAX_POOL_SAMPLERS][4];
};

struct glsl_hs_program
{
    struct list shader_entry;
    GLuint id;
};

struct glsl_ds_program
{
    struct list shader_entry;
    GLuint id;

    GLint pos_fixup_location;
};

struct glsl_gs_program
{
    struct list shader_entry;
    GLuint id;

    GLint pos_fixup_location;
    GLint layer_pass_location; /* WINESKIN: see gs_compile_args.layer_pass. */
    GLint tir_viewport_location; /* WINESKIN: see shader_glsl_generate_tir_geometry_shader(). */
    /* WINESKIN: see shader_glsl_generate_depth_bias_function(). */
    GLint depth_bias_location, depth_bias_vp_location;
};

struct glsl_ps_program
{
    struct list shader_entry;
    GLuint id;
    /* WINESKIN: the uniforms of the sampler map entries read as constants (wined3d_glsl_upload_ps_constants()),
     * by entry; const_mask has a bit for each. */
    GLint const_location[WINED3D_MAX_SAMPLER_ALIASES];
    uint32_t const_mask;
    /* WINESKIN: the uniforms of the entries read from the merged buffer texture (shader_glsl_merged_view()). */
    GLint merged_location[WINED3D_MAX_SAMPLER_ALIASES];
    uint32_t merged_mask;
    /* WINESKIN: the uniform of the shader's own depth test and the value it holds (wined3d_glsl_upload_early_z()). */
    GLint early_z_location;
    float early_z_value[4];
    GLint uniform_f_locations[WINED3D_MAX_PS_CONSTS_F];
    GLint uniform_i_locations[WINED3D_MAX_CONSTS_I];
    GLint uniform_b_locations[WINED3D_MAX_CONSTS_B];
    GLint bumpenv_mat_location[WINED3D_MAX_FFP_TEXTURES];
    GLint bumpenv_lum_scale_location[WINED3D_MAX_FFP_TEXTURES];
    GLint bumpenv_lum_offset_location[WINED3D_MAX_FFP_TEXTURES];
    GLint tss_constant_location[WINED3D_MAX_FFP_TEXTURES];
    GLint tex_factor_location;
    GLint specular_enable_location;
    GLint fog_color_location;
    GLint fog_density_location;
    GLint fog_end_location;
    GLint fog_scale_location;
    GLint alpha_test_ref_location;
    GLint color_key_location;
    /* WINESKIN: see shader_glsl_declare_uav_store(). */
    GLint uav_store_layer_location;
    /* WINESKIN: texture_pool_gl.c: the locations of ps_pool<n> and the values they hold. */
    GLint pool_location[WINED3D_MAX_POOL_SAMPLERS];
    float pool_value[WINED3D_MAX_POOL_SAMPLERS][4];
};

struct glsl_cs_program
{
    struct list shader_entry;
    GLuint id;
};

/* Struct to maintain data about a linked GLSL program */
struct glsl_shader_prog_link
{
    struct wine_rb_entry program_lookup_entry;
    struct glsl_vs_program vs;
    struct glsl_hs_program hs;
    struct glsl_ds_program ds;
    struct glsl_gs_program gs;
    struct glsl_ps_program ps;
    struct glsl_cs_program cs;
    GLuint id;
    DWORD constant_update_mask;
    unsigned int constant_version;
    unsigned int draw_serial, draws; /* WINESKIN: see shader_glsl_count_program_draw() */
    DWORD shader_controlled_clip_distances : 1;
    DWORD clip_distance_mask : 8; /* WINED3D_MAX_CLIP_DISTANCES, 8 */
    DWORD padding : 23;
    /* WINESKIN: the program didn't link: draws with it are skipped (wined3d_context_gl.glsl_program_failed). */
    bool link_failed;
    /* WINESKIN: see shader_glsl_load_level_counts(). */
    GLint levels_location[WINED3D_SHADER_TYPE_COUNT];
    bool uses_levels;
    /* WINESKIN: the locations of the <prefix>_minmax<n>_p uniforms, by shader type and sampler map entry;
     * allocated for a program that has some (shader_glsl_load_minmax()). */
    GLint (*minmax_locations)[32];
    /* WINESKIN: the program that streams out without transform feedback; see so_emu_gl.c. */
    GLuint so_emu_id;
    GLint so_emu_scale_location;
    unsigned int so_emu_components;
    unsigned int so_emu_state; /* 0 not built yet, 1 built, 2 not possible */
    /* WINESKIN: constant buffers as uniform arrays, of the program and of
     * its stream output program; see cb_uniforms_gl.c. */
    struct wined3d_cb_uniforms cb_uniforms, so_emu_cb_uniforms;
    /* WINESKIN: the NVIDIA fast path (nv_fastpath.c) of each graphics stage,
     * by shader type: the program's own copy of the stage's translated
     * carrier and the id it registered the translation under (see
     * shader_glsl_nvfp_carrier_copy()); the texture views the translation
     * reaches through linear shadows and those it writes (struct
     * wined3d_nvfp_uses); whether the assembler hook has used the translation
     * (1), refused it the last time (-1), or neither yet (0); and the stage's
     * nvfp_base[] uniform holding each unordered access view's GPU address
     * and its nvfp_ctr[] one holding each view's counter's (names with the
     * stage's prefix, shader_glsl_nvfp_prefix()), the number of vectors
     * uploaded to each (one for each view, or counter, up to the stage's
     * highest), and whether all of them hold zero
     * (wined3d_glsl_upload_nvfp_bases()). */
    struct glsl_nvfp_stage
    {
        GLuint shader_id;
        unsigned int id;
        uint64_t texture_mask, texture_write_mask;
        int state;
        GLint base_location, ctr_location;
        unsigned int base_count, ctr_count;
        bool base_zero;
    } nvfp[WINED3D_SHADER_TYPE_GRAPHICS_COUNT];
    /* WINESKIN: the location of the pixel shader's nvfp_query (wined3d_context_gl_prepare_nvfp_query()). */
    GLint nvfp_query_location;
};

struct glsl_program_key
{
    GLuint vs_id;
    GLuint hs_id;
    GLuint ds_id;
    GLuint gs_id;
    GLuint ps_id;
    GLuint cs_id;
};

/* WINESKIN: see shader_glsl_switch() */
enum shader_glsl_flow_kind
{
    SHADER_GLSL_FLOW_LOOP,
    SHADER_GLSL_FLOW_SWITCH,            /* a GLSL switch statement */
    SHADER_GLSL_FLOW_WRITTEN_SWITCH,    /* a switch written as if blocks in a do-while loop */
};

struct shader_glsl_ctx_priv
{
    const struct wined3d_gl_info *gl_info;
    const struct vs_compile_args    *cur_vs_args;
    const struct ds_compile_args    *cur_ds_args;
    const struct gs_compile_args    *cur_gs_args; /* WINESKIN */
    uint32_t hs_minmax_mask; /* WINESKIN: a hull shader's ps_compile_args.minmax_mask */
    bool gs_culls; /* WINESKIN: the shader has shader_glsl_generate_cull_functions()'s functions */
    const struct ps_compile_args    *cur_ps_args;
    struct wined3d_string_buffer_list *string_buffers;
    /* WINESKIN: an OpenCL kernel is being generated (glsl_cl.h); set when
     * the shader has no OpenCL translation. */
    const struct wined3d_cl_kernel_key *cl_key;
    bool cl_indirect; /* WINESKIN: the kernel's body is a loop over thread groups (wined3d_cl_kernel_key.indirect) */
    bool cl_failed;
    /* WINESKIN: the texture views and samplers the kernel reads at levels
     * beyond the first (glsl_cl.h shader_cl_append_level_read()). */
    uint32_t cl_level_srvs[MAX_SHADER_RESOURCE_VIEWS / 32];
    bool cl_barrier; /* WINESKIN: the OpenCL kernel synchronises the threads of a group */
    uint32_t cl_lod_samplers;
    /* WINESKIN: the bits of wined3d_cl_kernel_key.srv_one_level and lod_zero_samplers the kernel's
     * source depends on (glsl_cl.h shader_cl_first_level()). */
    uint32_t cl_one_level_deps[MAX_SHADER_RESOURCE_VIEWS / 32];
    uint32_t cl_lod_zero_deps;
    /* WINESKIN: a compute shader is being generated as a fragment shader (glsl_cs_ps.h), with outputs
     * for its stores into the unordered access views "cs_ps_targets". */
    bool cs_ps;
    uint32_t cs_ps_targets;
    /* WINESKIN: the loops and switches the instruction being written is in, innermost last; see
     * shader_glsl_switch(). */
    struct
    {
        enum shader_glsl_flow_kind kind;
        bool open_case;     /* a written switch's case or default block is open */
        bool continued;     /* a continue in the switch leaves the written switch "cont_id" */
        bool has_default;
        unsigned int id, cont_id;
        /* of a written switch: where its "wswN_none" flag is declared, in "buffer", and the test that
         * flag holds, which the case labels add to */
        struct wined3d_string_buffer *buffer, *none;
        unsigned int none_pos;
    } flow[32];
    unsigned int flow_depth;
    unsigned int switch_count;
    /* WINESKIN: the index of the output a hull shader instruction writes at a computed index, stored by
     * hs_out_set() after the instruction (see shader_glsl_generate_hull_shader()). */
    char hs_dyn_index[128];
    bool hs_dyn_pending;
    /* WINESKIN: the NVIDIA pixel-shader buffer UAV fast path (nv_fastpath.c).
     * A store or atomic routes its target address and data through a fragment
     * output at one of the stage's free locations; the assembler hook turns
     * that output into a real STORE/ATOM. nvfp_loc holds those free locations
     * and nvfp_next the next unused one. */
    bool nvfp;
    unsigned int nvfp_loc[8];
    unsigned int nvfp_loc_count;
    unsigned int nvfp_next;
    unsigned int nvfp_salt; /* varies the generated text to miss the driver's cache */
    /* WINESKIN: the output at a free location that carries the addition to
     * the active occlusion query's counter (ps_compile_args.nvfp_query), and
     * its marker. */
    bool nvfp_query;
    unsigned int nvfp_query_loc, nvfp_query_marker;
    /* WINESKIN: the comparison that the instruction just written stored in one component of a temporary
     * register, which a branch on that component right after takes as its condition instead of the stored
     * bits (shader_glsl_generate_condition()): NVIDIA's GLSL compiler makes faster loops of the comparison
     * than of a test of the bits (~/WineskinTests/nexshader/psbench.c, 4-12 %), and the form doesn't meet its
     * bug with conditions held in integer variables (shader_track_temp_types()). "set" marks the
     * instruction being written as the one that stored it. */
    struct
    {
        bool valid, set;
        unsigned int reg, component;
        char expr[400];
    } last_cmp;
    /* WINESKIN: the operand being written is the constant of a sum (shader_glsl_add_sum_param()) and which */
    const struct wined3d_shader_sum_constant *sum_constant;
    /* WINESKIN: the instruction being written computes a value from immediates alone (shader_glsl_computes_constant()) */
    bool constant_ins;
};

struct glsl_context_data
{
    struct glsl_shader_prog_link *glsl_program;
    GLenum vertex_color_clamp;
    BOOL rasterization_disabled;
    /* WINESKIN: whether the last draw wrote sRGB; see shader_glsl_apply_draw_state(). */
    BOOL srgb_write;
    /* WINESKIN: by shader type, the sampler map entries the selected program's shader computes a minimum or
     * maximum filter for (shader_glsl_update_minmax()). */
    uint32_t minmax_mask[WINED3D_SHADER_TYPE_GRAPHICS_COUNT];
    bool minmax;
};

struct glsl_ps_compiled_shader
{
    struct ps_compile_args          args;
    GLuint                          id;
    struct glsl_nvfp_program       *nvfp; /* WINESKIN */
};

struct glsl_vs_compiled_shader
{
    struct vs_compile_args          args;
    GLuint                          id;
    struct glsl_nvfp_program       *nvfp; /* WINESKIN */
};

struct glsl_hs_compiled_shader
{
    GLuint id;
    struct glsl_nvfp_program *nvfp; /* WINESKIN */
    uint64_t nvfp_shadow_mask; /* WINESKIN: the variant's, see wined3d_context_gl.hs_nvfp_shadow_mask */
    uint32_t minmax_mask; /* WINESKIN: the variant's, as ps_compile_args.minmax_mask */
};

struct glsl_ds_compiled_shader
{
    struct ds_compile_args args;
    GLuint id;
    struct glsl_nvfp_program *nvfp; /* WINESKIN */
};

struct glsl_gs_compiled_shader
{
    struct gs_compile_args args;
    GLuint id;
    struct glsl_nvfp_program *nvfp; /* WINESKIN */
};

struct glsl_cs_compiled_shader
{
    GLuint id;
};

struct glsl_shader_private
{
    union
    {
        struct glsl_vs_compiled_shader *vs;
        struct glsl_hs_compiled_shader *hs;
        struct glsl_ds_compiled_shader *ds;
        struct glsl_gs_compiled_shader *gs;
        struct glsl_ps_compiled_shader *ps;
        struct glsl_cs_compiled_shader *cs;
    } gl_shaders;
    unsigned int num_gl_shaders, shader_array_size;
    /* WINESKIN: a compute shader's OpenCL kernels (glsl_cl.h), and once one has been generated, the
     * bits of wined3d_cl_kernel_key.srv_one_level and lod_zero_samplers their sources depend on. */
    struct wined3d_cl_kernel *cl_kernels;
    unsigned int cl_kernel_count;
    uint32_t cl_one_level_mask[MAX_SHADER_RESOURCE_VIEWS / 32];
    uint32_t cl_lod_zero_mask;
    bool cl_key_masked;
    struct wined3d_cs_ps *cs_ps; /* WINESKIN: see glsl_cs_ps.h */
};

struct glsl_ffp_vertex_shader
{
    struct wined3d_ffp_vs_desc desc;
    GLuint id;
    struct list linked_programs;
};

struct glsl_ffp_fragment_shader
{
    struct ffp_frag_desc entry;
    GLuint id;
    struct list linked_programs;
};

struct glsl_ffp_destroy_ctx
{
    struct shader_glsl_priv *priv;
    const struct wined3d_context_gl *context_gl;
};

static void shader_glsl_generate_shader_epilogue(const struct wined3d_shader_context *ctx);
/* WINESKIN: see glsl_cs_ps.h. */
static void shader_cs_ps_store(const struct wined3d_shader_instruction *ins, unsigned int uav_idx, const char *value);
static void shader_cs_ps_destroy(struct wined3d_device *device, struct glsl_shader_private *shader_data);

static const char *debug_gl_shader_type(GLenum type)
{
    switch (type)
    {
#define WINED3D_TO_STR(u) case u: return #u
        WINED3D_TO_STR(GL_VERTEX_SHADER);
        WINED3D_TO_STR(GL_TESS_CONTROL_SHADER);
        WINED3D_TO_STR(GL_TESS_EVALUATION_SHADER);
        WINED3D_TO_STR(GL_GEOMETRY_SHADER);
        WINED3D_TO_STR(GL_FRAGMENT_SHADER);
        WINED3D_TO_STR(GL_COMPUTE_SHADER);
#undef WINED3D_TO_STR
        default:
            return wine_dbg_sprintf("UNKNOWN(%#x)", type);
    }
}

static const char *shader_glsl_get_prefix(enum wined3d_shader_type type)
{
    switch (type)
    {
        case WINED3D_SHADER_TYPE_VERTEX:
            return "vs";

        case WINED3D_SHADER_TYPE_HULL:
            return "hs";

        case WINED3D_SHADER_TYPE_DOMAIN:
            return "ds";

        case WINED3D_SHADER_TYPE_GEOMETRY:
            return "gs";

        case WINED3D_SHADER_TYPE_PIXEL:
            return "ps";

        case WINED3D_SHADER_TYPE_COMPUTE:
            return "cs";

        default:
            FIXME("Unhandled shader type %#x.\n", type);
            return "unknown";
    }
}

/* WINESKIN: the sampler map entries of the "type" shader being generated that read texture copies
 * (texture_pool_gl.c). */
static uint32_t shader_glsl_pool_mask(const struct shader_glsl_ctx_priv *priv, enum wined3d_shader_type type)
{
    if (type == WINED3D_SHADER_TYPE_PIXEL && priv->cur_ps_args)
        return priv->cur_ps_args->pool_mask;
    if (type == WINED3D_SHADER_TYPE_VERTEX && priv->cur_vs_args)
        return priv->cur_vs_args->pool_mask;
    return 0;
}

/* WINESKIN: whether sampler map entry "entry" of the shader being generated is sampled with a minimum or
 * maximum filter the shader computes (wined3d_shader_get_minmax_mask()) through a sampler of its own. */
static bool shader_glsl_entry_minmax(const struct shader_glsl_ctx_priv *priv,
        const struct wined3d_shader_version *version, unsigned int entry)
{
    uint32_t mask = 0;

    if (entry >= 32)
        return false;
    switch (version->type)
    {
        case WINED3D_SHADER_TYPE_PIXEL:
            if (!priv->cur_ps_args)
                return false;
            mask = priv->cur_ps_args->minmax_mask;
            if (entry < WINED3D_MAX_SAMPLER_ALIASES
                    && (priv->cur_ps_args->sampler_alias[entry] == 1 + WINED3D_SAMPLER_ALIAS_CONSTANT
                    || priv->cur_ps_args->sampler_alias[entry] == 1 + WINED3D_SAMPLER_ALIAS_MERGED))
                return false;
            break;
        case WINED3D_SHADER_TYPE_VERTEX:
            if (priv->cur_vs_args)
                mask = priv->cur_vs_args->minmax_mask;
            break;
        case WINED3D_SHADER_TYPE_HULL:
            mask = priv->hs_minmax_mask;
            break;
        case WINED3D_SHADER_TYPE_DOMAIN:
            if (priv->cur_ds_args)
                mask = priv->cur_ds_args->minmax_mask;
            break;
        case WINED3D_SHADER_TYPE_GEOMETRY:
            if (priv->cur_gs_args)
                mask = priv->cur_gs_args->minmax_mask;
            break;
        default:
            break;
    }
    return !!(mask & (1u << entry));
}

/* WINESKIN: the functions of a sampler map entry sampled with a minimum or maximum filter where OpenGL has
 * none (wined3d_sampler_emulates_minmax()). Direct3D gives the minimum or maximum, by component, of the
 * texels the filter would weigh; texels of weight zero don't count.
 *
 * <prefix>_minmax<n>(coordinates, level of detail, texel offset) is the sample: the level of detail is the
 * one the instruction computes or gives, before the sampler's bias and limits. <prefix>_minmax<n>_g(coordinates,
 * dx, dy) is that level for sample_grad's derivatives, <prefix>_minmax<n>_q(level of detail) what the lod
 * instruction returns for a level computed without the sampler. The uniform <prefix>_minmax<n>_p holds the sampler:
 * [0] its bias, lowest and highest level of detail (the view's lowest counted in) and -1 for a minimum or 1 for
 * a maximum; [1] whether its magnification, minification and mip filters are linear, and its maximum
 * anisotropy.
 *
 * The bound sampler object fetches by point at the level asked for (sampler.c), so textureLod() at a texel's
 * centre is that texel, through the sampler's address modes and border colour. A linear filter weighs the
 * texels around the sample position, two an axis, of one level or two; positions and levels of detail have
 * eight fractional bits, as Direct3D's, so a position at a texel's centre weighs that texel alone on the axis.
 * An anisotropic filter of a 2D texture or 2D array samples its footprint (<prefix>_minmax<n>_d()); of other
 * textures, and for sample_l, it is computed as a linear one. Cube faces are filtered across their edges: a
 * texel centre past an edge is a direction into the neighbouring face. */
static void shader_glsl_generate_minmax_functions(struct wined3d_string_buffer *buffer, const char *prefix,
        unsigned int bind_idx, enum wined3d_shader_resource_type type, bool query_levels)
{
    static const struct
    {
        const char *coord_type, *spatial_type, *deriv_type, *size_swizzle, *spatial_swizzle, *fetch_head, *fetch_tail;
        unsigned int dims;
    }
    info[] =
    {
        [WINED3D_SHADER_RESOURCE_TEXTURE_1D]        = {"float", "float", "float", "", "", "", "", 1},
        [WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY]   = {"vec2", "float", "float", ".x", ".x", "vec2(", ", c.y)", 1},
        [WINED3D_SHADER_RESOURCE_TEXTURE_2D]        = {"vec2", "vec2", "vec2", "", "", "", "", 2},
        [WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY]   = {"vec3", "vec2", "vec2", ".xy", ".xy", "vec3(", ", c.z)", 2},
        [WINED3D_SHADER_RESOURCE_TEXTURE_3D]        = {"vec3", "vec3", "vec3", "", "", "", "", 3},
        [WINED3D_SHADER_RESOURCE_TEXTURE_CUBE]      = {"vec3", "vec2", "vec3", ".x", "", "", "", 0},
        [WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY] = {"vec4", "vec2", "vec3", ".x", "", "vec4(", ", c.w)", 0},
    };
    const char *ct, *st, *dt, *fh, *ft;
    char f[48], sampler[48], levels[80];
    unsigned int dims, i;

    if (type >= ARRAY_SIZE(info) || !info[type].coord_type)
        return;
    ct = info[type].coord_type;
    st = info[type].spatial_type;
    dt = info[type].deriv_type;
    fh = info[type].fetch_head;
    ft = info[type].fetch_tail;
    dims = info[type].dims;
    snprintf(f, sizeof(f), "%s_minmax%u", prefix, bind_idx);
    snprintf(sampler, sizeof(sampler), "%s_sampler%u", prefix, bind_idx);
    /* See shader_glsl_load_level_counts(). */
    if (query_levels)
        snprintf(levels, sizeof(levels), "textureQueryLevels(%s)", sampler);
    else
        snprintf(levels, sizeof(levels), "%s_levels[%u]", prefix, bind_idx);

    shader_addline(buffer, "uniform vec4 %s_p[2];\n", f);

    if (!dims)
    {
        /* The face of direction "d": its axis in "n", the axes of its coordinates in "u" and "v". */
        shader_addline(buffer, "void %s_face(vec3 d, out vec3 n, out vec3 u, out vec3 v)\n{\n", f);
        shader_addline(buffer, "    vec3 a = abs(d);\n");
        shader_addline(buffer, "    if (a.x >= a.y && a.x >= a.z) { n = vec3(d.x < 0.0 ? -1.0 : 1.0, 0.0, 0.0);"
                " u = vec3(0.0, 1.0, 0.0); v = vec3(0.0, 0.0, 1.0); }\n");
        shader_addline(buffer, "    else if (a.y >= a.z) { n = vec3(0.0, d.y < 0.0 ? -1.0 : 1.0, 0.0);"
                " u = vec3(1.0, 0.0, 0.0); v = vec3(0.0, 0.0, 1.0); }\n");
        shader_addline(buffer, "    else { n = vec3(0.0, 0.0, d.z < 0.0 ? -1.0 : 1.0);"
                " u = vec3(1.0, 0.0, 0.0); v = vec3(0.0, 1.0, 0.0); }\n}\n");

        shader_addline(buffer, "vec4 %s_l(%s c, int l, bool lin)\n{\n", f, ct);
        shader_addline(buffer, "    float sgn = %s_p[0].w;\n", f);
        shader_addline(buffer, "    if (!lin) return sgn * textureLod(%s, c, float(l));\n", sampler);
        shader_addline(buffer, "    float size = float(textureSize(%s, l).x);\n", sampler);
        shader_addline(buffer, "    vec3 n, u, v;\n    %s_face(c.xyz, n, u, v);\n", f);
        shader_addline(buffer, "    vec2 t = (vec2(dot(c.xyz, u), dot(c.xyz, v)) / dot(c.xyz, n) * 0.5 + 0.5) * size - 0.5;\n");
        shader_addline(buffer, "    t = floor(t * 256.0 + 0.5) / 256.0;\n");
        shader_addline(buffer, "    vec2 b = (floor(t) + 0.5) / size * 2.0 - 1.0, e = b + 2.0 / size;\n");
        shader_addline(buffer, "    bvec2 m = notEqual(t, floor(t));\n");
        shader_addline(buffer, "    vec4 r = sgn * textureLod(%s, %sn + b.x * u + b.y * v%s, float(l));\n", sampler, fh, ft);
        shader_addline(buffer, "    if (m.x) r = max(r, sgn * textureLod(%s, %sn + e.x * u + b.y * v%s, float(l)));\n",
                sampler, fh, ft);
        shader_addline(buffer, "    if (m.y) r = max(r, sgn * textureLod(%s, %sn + b.x * u + e.y * v%s, float(l)));\n",
                sampler, fh, ft);
        shader_addline(buffer, "    if (m.x && m.y) r = max(r, sgn * textureLod(%s, %sn + e.x * u + e.y * v%s, float(l)));\n",
                sampler, fh, ft);
        shader_addline(buffer, "    return r;\n}\n");

        shader_addline(buffer, "float %s_g(%s c, vec3 dx, vec3 dy)\n{\n", f, ct);
        shader_addline(buffer, "    float size = 0.5 * float(textureSize(%s, 0).x);\n", sampler);
        shader_addline(buffer, "    vec3 n, u, v;\n    %s_face(c.xyz, n, u, v);\n", f);
        shader_addline(buffer, "    vec3 cx = c.xyz + dx, cy = c.xyz + dy;\n");
        shader_addline(buffer, "    vec2 p = vec2(dot(c.xyz, u), dot(c.xyz, v)) / dot(c.xyz, n);\n");
        shader_addline(buffer, "    vec2 x = (vec2(dot(cx, u), dot(cx, v)) / dot(cx, n) - p) * size;\n");
        shader_addline(buffer, "    vec2 y = (vec2(dot(cy, u), dot(cy, v)) / dot(cy, n) - p) * size;\n");
        shader_addline(buffer, "    return 0.5 * log2(max(dot(x, x), dot(y, y)));\n}\n");
    }
    else
    {
        static const char *const steps[] = {"0.5", "1.5"};

        shader_addline(buffer, "vec4 %s_l(%s c, int l, bool lin, i%s off)\n{\n", f, ct, dims == 1 ? "nt" : st);
        shader_addline(buffer, "    float sgn = %s_p[0].w;\n", f);
        shader_addline(buffer, "    %s size = %s(textureSize(%s, l)%s);\n", st, st, sampler, info[type].size_swizzle);
        shader_addline(buffer, "    %s t = c%s * size + %s(off);\n", st, info[type].spatial_swizzle, st);
        shader_addline(buffer, "    if (!lin) return sgn * textureLod(%s, %st / size%s, float(l));\n", sampler, fh, ft);
        shader_addline(buffer, "    t = floor((t - 0.5) * 256.0 + 0.5) / 256.0;\n");
        shader_addline(buffer, "    %s b = floor(t);\n", st);
        if (dims == 1)
        {
            shader_addline(buffer, "    vec4 r = sgn * textureLod(%s, %s(b + 0.5) / size%s, float(l));\n", sampler, fh, ft);
            shader_addline(buffer, "    if (t != b) r = max(r, sgn * textureLod(%s, %s(b + 1.5) / size%s, float(l)));\n",
                    sampler, fh, ft);
        }
        else
        {
            shader_addline(buffer, "    bvec%u m = notEqual(t, b);\n", dims);
            shader_addline(buffer, "    vec4 r = sgn * textureLod(%s, %s(b + 0.5) / size%s, float(l));\n", sampler, fh, ft);
            for (i = 1; i < (1u << dims); ++i)
            {
                shader_addline(buffer, "    if (%s%s%s%s%s) r = max(r, sgn * textureLod(%s, %s(b + vec%u(%s, %s",
                        i & 1 ? "m.x" : "", (i & 1) && (i & 2) ? " && " : "", i & 2 ? "m.y" : "",
                        (i & 4) && (i & 3) ? " && " : "", i & 4 ? "m.z" : "", sampler, fh, dims,
                        steps[i & 1], steps[(i >> 1) & 1]);
                if (dims == 3)
                    shader_addline(buffer, ", %s", steps[(i >> 2) & 1]);
                shader_addline(buffer, ")) / size%s, float(l)));\n", ft);
            }
        }
        shader_addline(buffer, "    return r;\n}\n");

        shader_addline(buffer, "float %s_g(%s c, %s dx, %s dy)\n{\n", f, ct, dt, dt);
        shader_addline(buffer, "    %s size = %s(textureSize(%s, 0)%s);\n", st, st, sampler, info[type].size_swizzle);
        shader_addline(buffer, "    dx *= size;\n    dy *= size;\n");
        shader_addline(buffer, "    return 0.5 * log2(max(dot(dx, dx), dot(dy, dy)));\n}\n");
    }

    if (dims)
        shader_addline(buffer, "vec4 %s(%s c, float lod, i%s off)\n{\n", f, ct, dims == 1 ? "nt" : st);
    else
        shader_addline(buffer, "vec4 %s(%s c, float lod)\n{\n", f, ct);
    shader_addline(buffer, "    lod = clamp(lod + %s_p[0].x, %s_p[0].y, %s_p[0].z);\n", f, f, f);
    shader_addline(buffer, "    bool lin = (lod <= 0.0 ? %s_p[1].x : %s_p[1].y) != 0.0;\n", f, f);
    shader_addline(buffer, "    lod = floor(clamp(lod, 0.0, float(max(%s, 1) - 1)) * 256.0 + 0.5) / 256.0;\n", levels);
    shader_addline(buffer, "    bool mip = %s_p[1].z != 0.0;\n", f);
    shader_addline(buffer, "    int l = int(floor(mip ? lod : lod + 0.5));\n");
    shader_addline(buffer, "    vec4 r = %s_l(c, l, lin%s);\n", f, dims ? ", off" : "");
    shader_addline(buffer, "    if (mip && lod != float(l)) r = max(r, %s_l(c, l + 1, lin%s));\n", f, dims ? ", off" : "");
    shader_addline(buffer, "    return r * %s_p[0].w;\n}\n", f);

    /* An anisotropic filter of a 2D texture, for a sample with derivatives: the footprint is as long as the
     * longer derivative and as wide as the shorter one, in texels of the first level. It is sampled along
     * its length at as many positions as it is longer than wide (rounded up, less a hundredth, so that
     * derivatives of one length give one), up to the sampler's maximum anisotropy,
     * at the level of detail where a position's texels span its width; a footprint at most a texel long is
     * sampled at its centre. "lod" is the level of detail of a sampler that is not anisotropic. */
    if (dims == 2)
    {
        shader_addline(buffer, "vec4 %s_d(%s c, vec2 dx, vec2 dy, float lod, float bias, ivec2 off)\n{\n", f, ct);
        shader_addline(buffer, "    if (%s_p[1].w <= 1.0) return %s(c, lod + bias, off);\n", f, f);
        shader_addline(buffer, "    vec2 size = vec2(textureSize(%s, 0)%s);\n", sampler, info[type].size_swizzle);
        shader_addline(buffer, "    vec2 x = dx * size, y = dy * size;\n");
        shader_addline(buffer, "    float lx = dot(x, x), ly = dot(y, y);\n");
        shader_addline(buffer, "    vec2 major = lx >= ly ? dx : dy;\n");
        shader_addline(buffer, "    float lmax = sqrt(max(lx, ly)), lmin = sqrt(min(lx, ly));\n");
        shader_addline(buffer, "    if (lmax <= 1.0) return %s(c, log2(lmax) + bias, off);\n", f);
        shader_addline(buffer, "    float n = clamp(ceil(lmax / max(lmin, lmax / 16.0) - 0.01), 1.0, %s_p[1].w);\n", f);
        shader_addline(buffer, "    lod = log2(lmax / n) + bias;\n");
        shader_addline(buffer, "    vec4 r = vec4(0.0);\n");
        shader_addline(buffer, "    for (float i = 0.0; i < n; i += 1.0)\n    {\n");
        shader_addline(buffer, "        %s p = c;\n", ct);
        shader_addline(buffer, "        p.xy += major * ((i + 0.5) / n - 0.5);\n");
        shader_addline(buffer, "        vec4 t = %s_p[0].w * %s(p, lod, off);\n", f, f);
        shader_addline(buffer, "        r = i == 0.0 ? t : max(r, t);\n    }\n");
        shader_addline(buffer, "    return r * %s_p[0].w;\n}\n", f);
    }

    /* The lod instruction's levels of detail, clamped and not, for textureQueryLOD()'s unclamped one. */
    shader_addline(buffer, "vec2 %s_q(float lod)\n{\n", f);
    shader_addline(buffer, "    lod += %s_p[0].x;\n", f);
    shader_addline(buffer, "    return vec2(clamp(clamp(lod, %s_p[0].y, %s_p[0].z), 0.0, float(max(%s, 1) - 1)), lod);\n}\n",
            f, f, levels);
}

/* WINESKIN: the length of the uniform array constant buffer "idx" of the shader being generated is read from, 0
 * for a block (cb_uniforms_gl.c). */
static unsigned int shader_glsl_cb_uniform_length(const struct shader_glsl_ctx_priv *priv,
        const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx)
{
    enum wined3d_shader_type type = reg_maps->shader_version.type;

    if (idx >= WINED3D_MAX_CBS)
        return 0;
    if (wined3d_shader_cb_is_uniform(priv->gl_info, reg_maps, idx))
        return reg_maps->cb_sizes[idx];
    if (!(reg_maps->cb_dynamic_map & (1u << idx)))
        return 0;
    if (type == WINED3D_SHADER_TYPE_PIXEL && priv->cur_ps_args)
        return priv->cur_ps_args->cb_dynamic[idx];
    if (type == WINED3D_SHADER_TYPE_VERTEX && priv->cur_vs_args)
        return priv->cur_vs_args->cb_dynamic[idx];
    return 0;
}

/* WINESKIN: the prefix of a stage's NVIDIA fast-path uniform names
 * (nv_fastpath.c): nvfp_base[], nvfp_ctr[], nvfp_counter<i> and
 * nvfp_shadow<i> are the pixel stage's; another stage's names start with its
 * prefix, as vs_nvfp_base[]. The stages of a program declare arrays of
 * different sizes, which one name would make a link error. */
static const char *shader_glsl_nvfp_prefix(enum wined3d_shader_type type)
{
    switch (type)
    {
        case WINED3D_SHADER_TYPE_VERTEX:   return "vs_";
        case WINED3D_SHADER_TYPE_HULL:     return "hs_";
        case WINED3D_SHADER_TYPE_DOMAIN:   return "ds_";
        case WINED3D_SHADER_TYPE_GEOMETRY: return "gs_";
        default:                           return "";
    }
}

static unsigned int shader_glsl_get_version(const struct wined3d_gl_info *gl_info)
{
    if (gl_info->glsl_version >= MAKEDWORD_VERSION(4, 40))
        return 440;
    else if (gl_info->glsl_version >= MAKEDWORD_VERSION(1, 50))
        return 150;
    else if (gl_info->glsl_version >= MAKEDWORD_VERSION(1, 30))
        return 130;
    else
        return 120;
}

static void shader_glsl_add_version_declaration(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info)
{
    shader_addline(buffer, "#version %u\n", shader_glsl_get_version(gl_info));
}

static unsigned int shader_glsl_full_ffp_varyings(const struct wined3d_gl_info *gl_info)
{
    /* On core profile we have to also count diffuse and specular colours and
     * the fog coordinate. */
    return gl_info->limits.glsl_varyings >= (gl_info->supported[WINED3D_GL_LEGACY_CONTEXT]
            ? WINED3D_MAX_FFP_TEXTURES * 4 : (WINED3D_MAX_FFP_TEXTURES + 2) * 4 + 1);
}

static void shader_glsl_append_imm_vec(struct wined3d_string_buffer *buffer,
        const float *values, unsigned int size, const struct wined3d_gl_info *gl_info)
{
    const int *int_values = (const int *)values;
    unsigned int i;
    char str[17];

    if (!gl_info->supported[ARB_SHADER_BIT_ENCODING])
    {
        if (size > 1)
            shader_addline(buffer, "vec%u(", size);

        for (i = 0; i < size; ++i)
        {
            wined3d_ftoa(values[i], str);
            shader_addline(buffer, i ? ", %s" : "%s", str);
        }

        if (size > 1)
            shader_addline(buffer, ")");

        return;
    }

    shader_addline(buffer, "intBitsToFloat(");
    if (size > 1)
        shader_addline(buffer, "ivec%u(", size);

    for (i = 0; i < size; ++i)
    {
        wined3d_ftoa(values[i], str);
        shader_addline(buffer, i ? ", %#x /* %s */" : "%#x /* %s */", int_values[i], str);
    }

    if (size > 1)
        shader_addline(buffer, ")");
    shader_addline(buffer, ")");
}

static void shader_glsl_append_imm_ivec(struct wined3d_string_buffer *buffer,
        const int *values, unsigned int size)
{
    int i;

    if (!size || size > 4)
    {
        ERR("Invalid vector size %u.\n", size);
        return;
    }

    if (size > 1)
        shader_addline(buffer, "ivec%u(", size);

    for (i = 0; i < size; ++i)
        shader_addline(buffer, i ? ", %#x" : "%#x", values[i]);

    if (size > 1)
        shader_addline(buffer, ")");
}

/* Context activation is done by the caller. */
void print_glsl_info_log(const struct wined3d_gl_info *gl_info, GLuint id, BOOL program)
{
    int length = 0;
    char *log;

    if (!WARN_ON(d3d_shader) && !FIXME_ON(d3d_shader))
        return;

    if (program)
        GL_EXTCALL(glGetProgramiv(id, GL_INFO_LOG_LENGTH, &length));
    else
        GL_EXTCALL(glGetShaderiv(id, GL_INFO_LOG_LENGTH, &length));

    /* A size of 1 is just a null-terminated string, so the log should be bigger than
     * that if there are errors. */
    if (length > 1)
    {
        const char *ptr, *end, *line;

        log = malloc(length);
        if (program)
            GL_EXTCALL(glGetProgramInfoLog(id, length, NULL, log));
        else
            GL_EXTCALL(glGetShaderInfoLog(id, length, NULL, log));

        ptr = log;
        /* The info log is supposed to be zero-terminated. Note that at least
         * some versions of fglrx don't terminate the string properly. The
         * reported length does include the supposed terminator though, so we
         * don't care here. */
        end = &ptr[length - 1];
        if (gl_info->quirks & WINED3D_QUIRK_INFO_LOG_SPAM)
        {
            WARN("Info log received from GLSL shader #%u:\n", id);
            while ((line = wined3d_get_line(&ptr, end)))
            {
                WARN("    %.*s", (int)(ptr - line), line);
            }
        }
        else
        {
            FIXME("Info log received from GLSL shader #%u:\n", id);
            while ((line = wined3d_get_line(&ptr, end)))
            {
                FIXME("    %.*s", (int)(ptr - line), line);
            }
        }
        free(log);
    }
}

/* Context activation is done by the caller. */
/* WINESKIN: the functions that shader_glsl_declare_missing_builtins() declares stand between these
 * lines, and a shader that doesn't call them is compiled without them: macOS's GLSL compiler takes
 * 0.9 ms for the half-float functions and 1.0 ms for the mix() overloads, in every shader, where a
 * shader of Bit.Trip Rerunner's takes 11.6 ms on average (~/WineskinTests/perf/tools/glsltime). */
#define WINED3D_GLSL_HALF_BEGIN "/* wined3d packHalf2x16 { */\n"
#define WINED3D_GLSL_HALF_END "/* } wined3d packHalf2x16 */\n"
#define WINED3D_GLSL_MIX_BEGIN "/* wined3d mix { */\n"
#define WINED3D_GLSL_MIX_END "/* } wined3d mix */\n"

/* Splits "src" into the parts to compile: everything but the declarations no later line uses.
 * Returns the number of parts. */
static unsigned int shader_glsl_used_source(const char *src, const char *strings[3], GLint lengths[3])
{
    static const struct
    {
        const char *begin, *end, *use;
    }
    blocks[] =
    {
        {WINED3D_GLSL_HALF_BEGIN, WINED3D_GLSL_HALF_END, "packHalf2x16"},
        {WINED3D_GLSL_MIX_BEGIN, WINED3D_GLSL_MIX_END, "mix("},
    };
    const char *cursor = src, *begin, *end;
    unsigned int i, count = 0;

    for (i = 0; i < ARRAY_SIZE(blocks); ++i)
    {
        if (!(begin = strstr(cursor, blocks[i].begin)) || !(end = strstr(begin, blocks[i].end)))
            continue;
        end += strlen(blocks[i].end);
        if (strstr(end, blocks[i].use))
            continue;
        strings[count] = cursor;
        lengths[count++] = begin - cursor;
        cursor = end;
    }
    strings[count] = cursor;
    lengths[count++] = strlen(cursor);
    return count;
}

/* WINESKIN: for debugging, WINESKIN_D3D_GLSL_DUMP=<directory> writes the source of every shader that is
 * compiled to <directory>/glsl-<shader>.glsl, and a line for every program that is linked, with its
 * shaders, to <directory>/programs.txt. */
static const char *shader_glsl_dump_directory(void)
{
    static const char *directory;
    static bool read;

    if (!read)
    {
        directory = getenv("WINESKIN_D3D_GLSL_DUMP");
        read = true;
    }
    return directory;
}

/* WINESKIN: the hash of a shader's source as it is compiled (FNV-1a), which names its replacement
 * (shader_glsl_replacement()). */
static uint32_t shader_glsl_source_hash(const char **strings, const GLint *lengths, unsigned int count)
{
    uint32_t hash = 0x811c9dc5;
    unsigned int i;
    GLint j;

    for (i = 0; i < count; ++i)
    {
        for (j = 0; j < lengths[i]; ++j)
            hash = (hash ^ (unsigned char)strings[i][j]) * 0x01000193;
    }
    return hash;
}

static void shader_glsl_dump_source(GLuint shader, const char **strings, const GLint *lengths, unsigned int count)
{
    const char *directory = shader_glsl_dump_directory();
    char path[MAX_PATH + 32];
    unsigned int i;
    FILE *f;

    if (!directory || strlen(directory) >= MAX_PATH)
        return;
    sprintf(path, "%s\\glsl-%u.glsl", directory, shader);
    if (!(f = fopen(path, "wb")))
        return;
    for (i = 0; i < count; ++i)
        fwrite(strings[i], 1, lengths[i], f);
    fclose(f);
    sprintf(path, "%s\\hashes.txt", directory);
    if (!(f = fopen(path, "a")))
        return;
    fprintf(f, "glsl-%u.glsl %08x\n", shader, shader_glsl_source_hash(strings, lengths, count));
    fclose(f);
}

/* WINESKIN: for debugging, WINESKIN_D3D_GLSL_REPLACE=<directory> compiles <directory>\<hash>.glsl in place
 * of a shader whose source has that hash (eight hex digits; WINESKIN_D3D_GLSL_DUMP lists the hash of each
 * shader it writes in hashes.txt), so that a shader's intermediate values can be drawn. Shaders compiled
 * ahead of their use are found by the generated source: run with WINE_D3D_CONFIG=ShaderPrecompile=n. */
static char *shader_glsl_replacement(const char **strings, const GLint *lengths, unsigned int count)
{
    static const char *directory;
    static bool read;
    char path[MAX_PATH + 32], *text;
    long size;
    FILE *f;

    if (!read)
    {
        directory = getenv("WINESKIN_D3D_GLSL_REPLACE");
        read = true;
    }
    if (!directory || strlen(directory) >= MAX_PATH)
        return NULL;
    sprintf(path, "%s\\%08x.glsl", directory, shader_glsl_source_hash(strings, lengths, count));
    if (!(f = fopen(path, "rb")))
        return NULL;
    text = NULL;
    if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET) && (text = malloc(size + 1)))
    {
        if (fread(text, 1, size, f) == size)
        {
            text[size] = 0;
            ERR("Compiling %s in place of the generated source.\n", debugstr_a(path));
        }
        else
        {
            free(text);
            text = NULL;
        }
    }
    fclose(f);
    return text;
}

static void shader_glsl_dump_program(GLuint program, GLuint vs, GLuint hs, GLuint ds, GLuint gs, GLuint ps)
{
    const char *directory = shader_glsl_dump_directory();
    char path[MAX_PATH + 32];
    FILE *f;

    if (!directory || strlen(directory) >= MAX_PATH)
        return;
    sprintf(path, "%s\\programs.txt", directory);
    if (!(f = fopen(path, "a")))
        return;
    fprintf(f, "program %u: vs %u hs %u ds %u gs %u ps %u\n", program, vs, hs, ds, gs, ps);
    fclose(f);
}

static void shader_glsl_compile(const struct wined3d_gl_info *gl_info, GLuint shader, const char *src)
{
    const char *ptr, *end, *line;
    /* WINESKIN: see shader_glsl_used_source() */
    const char *strings[3];
    unsigned int count, i;
    GLint lengths[3];
    char *replacement;

    TRACE("Compiling shader object %u.\n", shader);

    count = shader_glsl_used_source(src, strings, lengths);  /* WINESKIN */
    shader_glsl_dump_source(shader, strings, lengths, count); /* WINESKIN */

    if (TRACE_ON(d3d_shader))
    {
        /* WINESKIN: the parts that are compiled */
        // ptr = src;
        // end = ptr + strlen(ptr);
        // while ((line = wined3d_get_line(&ptr, end)))
        // {
        //     TRACE_(d3d_shader)("    %.*s", (int)(ptr - line), line);
        // }
        for (i = 0; i < count; ++i)
        {
            ptr = strings[i];
            end = ptr + lengths[i];
            while ((line = wined3d_get_line(&ptr, end)))
            {
                TRACE_(d3d_shader)("    %.*s", (int)(ptr - line), line);
            }
        }
    }

    /* WINESKIN: see shader_glsl_used_source() */
    // GL_EXTCALL(glShaderSource(shader, 1, &src, NULL));
    if ((replacement = shader_glsl_replacement(strings, lengths, count))) /* WINESKIN */
    {
        GL_EXTCALL(glShaderSource(shader, 1, (const char **)&replacement, NULL));
        free(replacement);
    }
    else
        GL_EXTCALL(glShaderSource(shader, count, strings, lengths));
    checkGLcall("glShaderSource");
    GL_EXTCALL(glCompileShader(shader));
    checkGLcall("glCompileShader");
    print_glsl_info_log(gl_info, shader, FALSE);
}

/* WINESKIN: a shader object compiled ahead of time takes the place of the new
 * one (shader_precompile.h), so "shader" is assigned to. */
#include "shader_precompile.h"

/* WINESKIN: one shader object for every shader with the same GLSL source.
 *
 * A game can hold thousands of Direct3D shaders at once (Ori and the Blind
 * Forest draws once with each of ~4200 pairs before its title screen), and
 * macOS's OpenGL keeps each shader object's parsed source and each program's
 * code in the process: ~245 KB a pair (~/WineskinTests/perf/tools/progmem.c),
 * of the address space a 32-bit process shares with the game. About half of
 * those shaders generate GLSL that another already generated. Such shaders
 * get the same shader object, counted here by source hash, and so, as
 * programs are found by their shader objects, the same programs. A program
 * is deleted with the first Direct3D shader it was linked for; another
 * shader that shares the objects links it again at its next draw. Shader
 * objects made by shader_glsl_compile() are deleted with
 * shader_glsl_release_object(). */
struct glsl_shared_shader
{
    struct wine_rb_entry hash_entry, id_entry;
    UINT64 hash;
    GLuint id;
    GLint type;                 /* 0 until a second shader asked for the source or a variant took it */
    unsigned int refs;
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    struct list idle_entry;     /* in shader_glsl_priv.release.idle while it is a variant's and holds its code */
    bool variant;               /* the object of a variant of a Direct3D shader (find_glsl_vertex_shader(), ...) */
    bool released;              /* it holds a placeholder's code */
};

/* WINESKIN: compiles the placeholder of a stage into "id" (wined3d_glsl_make_shader_room()). */
static void shader_glsl_compile_placeholder(const struct wined3d_gl_info *gl_info, GLenum type, GLuint id)
{
    char source[160];
    const char *s = source;
    unsigned int version = shader_glsl_get_version(gl_info);

    switch (type)
    {
        case GL_VERTEX_SHADER:
            sprintf(source, "#version %u\nvoid main()\n{\n    gl_Position = vec4(0.0);\n}\n", version);
            break;
        case GL_GEOMETRY_SHADER:
            sprintf(source, "#version %u\nlayout(points) in;\nlayout(points, max_vertices = 1) out;\n"
                    "void main()\n{\n}\n", version);
            break;
        case GL_TESS_CONTROL_SHADER:
            sprintf(source, "#version %u\n#extension GL_ARB_tessellation_shader : enable\n"
                    "layout(vertices = 1) out;\nvoid main()\n{\n}\n", version);
            break;
        case GL_TESS_EVALUATION_SHADER:
            sprintf(source, "#version %u\n#extension GL_ARB_tessellation_shader : enable\n"
                    "layout(triangles) in;\nvoid main()\n{\n}\n", version);
            break;
        default:
            sprintf(source, "#version %u\nvoid main()\n{\n}\n", version);
            break;
    }
    GL_EXTCALL(glShaderSource(id, 1, &s, NULL));
    GL_EXTCALL(glCompileShader(id));
}

/* WINESKIN: the object was attached for a link, or a shader was compiled to it: it holds its code. */
static void shader_glsl_object_attached(struct shader_glsl_priv *priv, struct glsl_shared_shader *shared)
{
    if (!shared->variant)
        return;
    if (shared->released)
    {
        shared->released = false;
        --priv->release.released;
    }
    if (list_empty(&shared->idle_entry))
        InterlockedIncrement(&priv->release.idle_count);
    list_remove(&shared->idle_entry);
    list_add_tail(&priv->release.idle, &shared->idle_entry);
}

/* WINESKIN: "id" of GL type "type" is the object of a new variant of a Direct3D shader, generated without a
 * translation of the NVIDIA fast path: see wined3d_glsl_make_shader_room(). */
static void shader_glsl_track_variant(struct shader_glsl_priv *priv, GLuint id, GLenum type)
{
    struct glsl_shared_shader *shared;
    struct wine_rb_entry *entry;

    if (!priv->release.enabled || !id || !(entry = wine_rb_get(&priv->shared_by_id, &id)))
        return;
    shared = WINE_RB_ENTRY_VALUE(entry, struct glsl_shared_shader, id_entry);
    shared->type = type;
    shared->variant = true;
    if (!shared->released)
        shader_glsl_object_attached(priv, shared);
}

/* WINESKIN: shader objects are given up when a 32-bit process runs out of address space, and only then.
 *
 * The driver keeps a compiled shader object's code in the process, ~110 KB of
 * the Mac's half of a 32-bit process's address space for each of the
 * thousands of objects a game can have (Ori and the Blind Forest has ~3,300),
 * and wined3d keeps every object for the programs it may link later. As long
 * as there is space they all stay: an object that is compiled already saves
 * the render thread a compile when a program needs it.
 *
 * A thread of the device (shader_glsl_space_thread()) looks once a second at
 * the address space left to the Mac's side. Below SHADER_LOW_SPACE it asks for
 * room, which the command stream thread makes at its next presentations
 * (wined3d_glsl_make_shader_room()): SHADER_ROOM_OBJECTS objects, at most
 * SHADER_ROOM_BATCH a presentation, those least likely to be needed first:
 *
 * 1. Objects of variants of Direct3D shaders (shader_glsl_track_variant())
 *    that the program has had, least recently linked from first. A linked
 *    program has code of its own and doesn't change until it is linked again
 *    (~/WineskinTests/shrelease/probe/firstdraw.c: it draws what it was linked
 *    from, at its first draw too, after its objects were compiled again from
 *    other sources), so such an object is needed only for another program to
 *    be linked from it.
 * 2. Objects compiled ahead of time that the program has not asked for yet
 *    (shader_precompile.h precompile_evict()).
 *
 * The driver's heap keeps the space an object gives back for its own later
 * allocations, and the process's free address space does not grow with it
 * (Ori: 220 MB given back, at the least 941 MB free against 937). So room is
 * asked for again only when the free space has shrunk by SHADER_SPACE_STEP
 * since the last time, not for as long as it is low.
 *
 * An object of the first kind is compiled again from a placeholder of its
 * stage, and the driver frees its code (~/WineskinTests/oricrash-probe/shmem.c:
 * 343 MB for Ori's 3,199 objects). The object, and so its name, stays: programs
 * are found by their objects' names (struct glsl_program_key), which a deleted
 * object would give back to the driver to hand out again.
 *
 * Every attachment of such an object for a link (set_glsl_shader_program(),
 * wined3d_glsl_so_emu_program()) first gives it its source back
 * (shader_glsl_restore_object()): the variant's generator runs again with
 * the variant's arguments and compiles into the object if the source it
 * generates has the hash of the one compiled first, or else the source the
 * shader cache recorded for that hash (wined3d_shader_precompile_source()) is
 * compiled. A generator that generates the source of a released object for
 * another variant gets that object with its source back
 * (shader_glsl_compile_or_take()). Without a source of the object's hash,
 * the object keeps the placeholder's code and draws with programs linked
 * from it are skipped (glsl_shader_prog_link.link_failed). The shader
 * cache's worker links only objects of its own (shader_precompile.h). A
 * variant with a translation of the NVIDIA fast path (a 64-bit process's)
 * keeps its code.
 *
 * WINESKIN_NO_SHADER_RELEASE=1 keeps the objects of the first kind. For tests,
 * WINESKIN_SHADER_LOW_SPACE=<MB> sets the limit and
 * WINESKIN_SHADER_RELEASE_ALWAYS=1 releases every object before each new
 * program. A 64-bit process keeps everything. */
#define SHADER_ROOM_OBJECTS     256
#define SHADER_ROOM_BATCH       16
#define SHADER_SPACE_STEP       (4u * 1024 * 1024)

/* Releases up to "max" of the objects programs were linked from. Returns how many. */
static unsigned int shader_glsl_release_objects(const struct wined3d_gl_info *gl_info, struct shader_glsl_priv *priv,
        unsigned int max)
{
    unsigned int count = 0;
    struct list *head;

    while (count < max && (head = list_head(&priv->release.idle)))
    {
        struct glsl_shared_shader *shared = LIST_ENTRY(head, struct glsl_shared_shader, idle_entry);

        list_remove(&shared->idle_entry);
        list_init(&shared->idle_entry);
        InterlockedDecrement(&priv->release.idle_count);
        shader_glsl_compile_placeholder(gl_info, shared->type, shared->id);
        shared->released = true;
        ++count;
    }
    if (count)
    {
        priv->release.released += count;
        checkGLcall("release shader objects");
        TRACE_(d3d_perf)("Released %u shader objects; %u hold a placeholder.\n", count, priv->release.released);
    }
    return count;
}

/* At a presentation, with the device's context current. */
void wined3d_glsl_make_shader_room(struct wined3d_context_gl *context_gl)
{
#ifndef _WIN64
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_device *device = context_gl->c.device;
    struct shader_glsl_priv *priv;
    unsigned int count;

    if (device->shader_backend != &glsl_shader_backend || !(priv = device->shader_priv))
        return;
    if (ReadNoFence(&priv->release.wanted))
    {
        InterlockedExchange(&priv->release.wanted, 0);
        priv->release.room = SHADER_ROOM_OBJECTS;
    }
    if (!priv->release.room)
        return;
    count = shader_glsl_release_objects(gl_info, priv, min(priv->release.room, SHADER_ROOM_BATCH));
    priv->release.room -= count;
    if (count)
        return;
    if ((count = precompile_evict(gl_info, priv->release.room)))
        TRACE_(d3d_perf)("Little address space is left: gave up %u compiled shaders.\n", count);
    priv->release.room = 0;
#endif
}

#ifndef _WIN64
static DWORD WINAPI shader_glsl_space_thread(void *arg)
{
    struct shader_glsl_priv *priv = arg;
    SIZE_T space, last = ~(SIZE_T)0;

    SetThreadDescription(GetCurrentThread(), L"wined3d_shader_space");
    while (WaitForSingleObject(priv->release.stop, 1000) == WAIT_TIMEOUT)
    {
        if (!precompile_space_low(&space))
        {
            last = ~(SIZE_T)0;
        }
        else if (space < last - SHADER_SPACE_STEP)
        {
            TRACE_(d3d_perf)("%u MB of address space are left.\n", (unsigned int)(space >> 20));
            last = space;
            InterlockedExchange(&priv->release.wanted, 1);
        }
    }
    return 0;
}
#endif

static int glsl_shared_shader_compare_hash(const void *key, const struct wine_rb_entry *entry)
{
    const struct glsl_shared_shader *shared = WINE_RB_ENTRY_VALUE(entry, const struct glsl_shared_shader, hash_entry);
    const UINT64 *hash = key;

    return *hash < shared->hash ? -1 : *hash > shared->hash;
}

static int glsl_shared_shader_compare_id(const void *key, const struct wine_rb_entry *entry)
{
    const struct glsl_shared_shader *shared = WINE_RB_ENTRY_VALUE(entry, const struct glsl_shared_shader, id_entry);
    const GLuint *id = key;

    return *id < shared->id ? -1 : *id > shared->id;
}

static void glsl_shared_shader_free(struct wine_rb_entry *entry, void *context)
{
    free(WINE_RB_ENTRY_VALUE(entry, struct glsl_shared_shader, hash_entry));
}

/* The GLSL backend's data of the device whose context is current. */
static struct shader_glsl_priv *shader_glsl_current_priv(void)
{
    const struct wined3d_context_gl *context_gl = wined3d_context_gl_get_current();

    if (!context_gl || !context_gl->c.device || context_gl->c.device->shader_backend != &glsl_shader_backend)
        return NULL;
    return context_gl->c.device->shader_priv;
}

/* Deletes a shader object, or gives up one use of a shared one. */
static void shader_glsl_release_object(const struct wined3d_gl_info *gl_info, GLuint id)
{
    struct shader_glsl_priv *priv = shader_glsl_current_priv();
    struct wine_rb_entry *entry;

    if (priv && (entry = wine_rb_get(&priv->shared_by_id, &id)))
    {
        struct glsl_shared_shader *shared = WINE_RB_ENTRY_VALUE(entry, struct glsl_shared_shader, id_entry);

        if (--shared->refs)
            return;
        wine_rb_remove(&priv->shared_by_id, &shared->id_entry);
        wine_rb_remove(&priv->shared_by_hash, &shared->hash_entry);
        if (!list_empty(&shared->idle_entry)) /* WINESKIN */
            InterlockedDecrement(&priv->release.idle_count);
        list_remove(&shared->idle_entry); /* WINESKIN */
        if (shared->released) /* WINESKIN */
            --priv->release.released;
        free(shared);
    }
    GL_EXTCALL(glDeleteShader(id));
}

static GLuint shader_glsl_compile_or_take(const struct wined3d_gl_info *gl_info, GLuint shader, const char *src)
{
    struct shader_glsl_priv *priv = shader_glsl_current_priv();
    struct glsl_shared_shader *shared = NULL;
    struct wine_rb_entry *entry;
    BOOL share = !!priv;
    UINT64 hash = 0;
    GLuint ready;

    if (priv)
    {
        hash = hash_bytes(HASH_INIT, src, strlen(src));
        /* WINESKIN: the generator runs again for an object that holds a placeholder's code
         * (shader_glsl_regenerate()); it gets its source back if this is its source. */
        if (priv->release.restore_id && shader == priv->release.restore_id)
        {
            priv->release.generated = true;
            if (hash == priv->release.restore_hash)
            {
                shader_glsl_compile(gl_info, shader, src);
                priv->release.restored = true;
            }
            return shader;
        }
        if ((entry = wine_rb_get(&priv->shared_by_hash, &hash)))
        {
            GLint type = 0;

            shared = WINE_RB_ENTRY_VALUE(entry, struct glsl_shared_shader, hash_entry);
            if (!shared->type)
                GL_EXTCALL(glGetShaderiv(shared->id, GL_SHADER_TYPE, &shared->type));
            GL_EXTCALL(glGetShaderiv(shader, GL_SHADER_TYPE, &type));
            if (type && type == shared->type)
            {
                TRACE("Shader object %u has the source of %u.\n", shared->id, shader);
                GL_EXTCALL(glDeleteShader(shader));
                /* WINESKIN: see wined3d_glsl_make_shader_room() */
                if (shared->released)
                {
                    TRACE_(d3d_perf)("Shader object %u gets its source back.\n", shared->id);
                    shader_glsl_compile(gl_info, shared->id, src);
                }
                shader_glsl_object_attached(priv, shared);
                ++shared->refs;
                return shared->id;
            }
            share = FALSE;
        }
    }

    /* a dump (WINESKIN_D3D_GLSL_DUMP) gets every shader's source: each is compiled here */
    if (!shader_glsl_dump_directory() && (ready = wined3d_shader_precompile_take(gl_info, priv ? &priv->release.idle_count : NULL, shader, src)))
        shader = ready;
    else
        shader_glsl_compile(gl_info, shader, src);

    if (share && (shared = malloc(sizeof(*shared))))
    {
        shared->hash = hash;
        shared->id = shader;
        shared->type = 0;
        shared->refs = 1;
        list_init(&shared->idle_entry); /* WINESKIN */
        shared->variant = shared->released = false;
        if (wine_rb_put(&priv->shared_by_id, &shared->id, &shared->id_entry) == -1)
            free(shared);
        else
            wine_rb_put(&priv->shared_by_hash, &shared->hash, &shared->hash_entry);
    }
    return shader;
}

/* WINESKIN: compiles "src" into "shader" itself; the shader cache and objects with the same source, which
 * shader_glsl_compile() hands out in its place, don't stand in for it. */
static void shader_glsl_compile_into(const struct wined3d_gl_info *gl_info, GLuint shader, const char *src)
{
    shader_glsl_compile(gl_info, shader, src);
}

#define shader_glsl_compile(gl_info, shader, src) \
        ((void)((shader) = shader_glsl_compile_or_take(gl_info, shader, src)))

/* Context activation is done by the caller. */
static void shader_glsl_dump_program_source(const struct wined3d_gl_info *gl_info, GLuint program)
{
    GLint i, shader_count, source_size = -1;
    GLuint *shaders;
    char *source = NULL;

    GL_EXTCALL(glGetProgramiv(program, GL_ATTACHED_SHADERS, &shader_count));
    if (!(shaders = calloc(shader_count, sizeof(*shaders))))
    {
        ERR("Failed to allocate shader array memory.\n");
        return;
    }

    GL_EXTCALL(glGetAttachedShaders(program, shader_count, NULL, shaders));
    for (i = 0; i < shader_count; ++i)
    {
        const char *ptr, *end, *line;
        /* GLint tmp; */
        GLint tmp = 0; /* WINESKIN: the query leaves it unset for a shader it doesn't know */

        GL_EXTCALL(glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &tmp));
        if (tmp <= 0) continue; /* WINESKIN */

        if (source_size < tmp)
        {
            free(source);

            if (!(source = malloc(tmp)))
            {
                ERR("Failed to allocate %d bytes for shader source.\n", tmp);
                free(shaders);
                return;
            }
            source_size = tmp;
        }

        GL_EXTCALL(glGetShaderSource(shaders[i], source_size, NULL, source));
        ptr = source;
        end = &ptr[tmp - 1];

        FIXME("Shader %u:\n", shaders[i]);
        GL_EXTCALL(glGetShaderiv(shaders[i], GL_SHADER_TYPE, &tmp));
        FIXME("    GL_SHADER_TYPE: %s.\n", debug_gl_shader_type(tmp));
        GL_EXTCALL(glGetShaderiv(shaders[i], GL_COMPILE_STATUS, &tmp));
        FIXME("    GL_COMPILE_STATUS: %d.\n", tmp);
        FIXME("\n");
        while ((line = wined3d_get_line(&ptr, end)))
        {
            FIXME("    %.*s", (int)(ptr - line), line);
        }
        FIXME("\n");
    }

    free(source);
    free(shaders);
}

/* WINESKIN: the uniform of a constant that a sum adds (wined3d_shader_sum_constant()) is named after its bits, so that
 * shaders with the same source have the same constants and a program's source says what its uniforms hold. */
#define GLSL_SUM_CONSTANT_PREFIX "wined3d_sum_"

static void shader_glsl_sum_constant_name(const struct wined3d_shader_sum_constant *constant, char name[64])
{
    const uint32_t *v = constant->value;

    if (constant->scalar)
        sprintf(name, GLSL_SUM_CONSTANT_PREFIX "%08x", v[0]);
    else
        sprintf(name, GLSL_SUM_CONSTANT_PREFIX "%08x_%08x_%08x_%08x", v[0], v[1], v[2], v[3]);
}

/* WINESKIN: sets those uniforms of a program that was just linked. Context activation is done by the caller. */
static void shader_glsl_load_sum_constants(const struct wined3d_gl_info *gl_info, GLuint program)
{
    GLint count = 0, size, location, previous = -1;
    char name[64];
    GLenum type;
    GLint i;

    GL_EXTCALL(glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count));
    for (i = 0; i < count; ++i)
    {
        unsigned int v[4] = {0};

        name[0] = 0;
        GL_EXTCALL(glGetActiveUniform(program, i, sizeof(name), NULL, &size, &type, name));
        if (strncmp(name, GLSL_SUM_CONSTANT_PREFIX, strlen(GLSL_SUM_CONSTANT_PREFIX))
                || sscanf(name + strlen(GLSL_SUM_CONSTANT_PREFIX), "%8x_%8x_%8x_%8x", &v[0], &v[1], &v[2], &v[3]) < 1)
            continue;
        location = GL_EXTCALL(glGetUniformLocation(program, name));
        if (gl_info->gl_ops.ext.p_glProgramUniform4uiv)
        {
            GL_EXTCALL(glProgramUniform4uiv(program, location, 1, v));
            continue;
        }
        if (previous == -1)
        {
            gl_info->gl_ops.gl.p_glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
            GL_EXTCALL(glUseProgram(program));
        }
        GL_EXTCALL(glUniform4uiv(location, 1, v));
    }
    if (previous != -1)
        GL_EXTCALL(glUseProgram(previous));
    checkGLcall("load the constants of sums");
}

/* Context activation is done by the caller. */
void shader_glsl_validate_link(const struct wined3d_gl_info *gl_info, GLuint program)
{
    GLint tmp;

    shader_glsl_load_sum_constants(gl_info, program); /* WINESKIN */

    if (!TRACE_ON(d3d_shader) && !FIXME_ON(d3d_shader))
        return;

    GL_EXTCALL(glGetProgramiv(program, GL_LINK_STATUS, &tmp));
    if (!tmp)
    {
        FIXME("Program %u link status invalid.\n", program);
        shader_glsl_dump_program_source(gl_info, program);
    }

    print_glsl_info_log(gl_info, program, TRUE);
}

static struct vkd3d_shader_resource_binding *create_resource_bindings(const struct wined3d_gl_info *gl_info,
        enum wined3d_shader_type shader_type, unsigned int *count)
{
    struct vkd3d_shader_resource_binding *bindings;
    enum vkd3d_shader_visibility visibility;
    unsigned int base, i;

    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, shader_type, &base, count);
    if (!(bindings = calloc(*count, sizeof(*bindings))))
        return NULL;

    visibility = vkd3d_shader_visibility_from_wined3d(shader_type);
    for (i = 0; i < *count; ++i)
    {
        bindings[i].type = VKD3D_SHADER_DESCRIPTOR_TYPE_CBV;
        bindings[i].register_space = 0;
        bindings[i].register_index = i;
        bindings[i].shader_visibility = visibility;
        bindings[i].flags = VKD3D_SHADER_BINDING_FLAG_BUFFER;
        bindings[i].binding.set = 0;
        bindings[i].binding.binding = base + i;
        bindings[i].binding.count = 1;
    }

    return bindings;
}

static struct vkd3d_shader_combined_resource_sampler *create_combined_resource_sampler_bindings(
        const struct wined3d_context_gl *context_gl, const struct wined3d_shader *shader, unsigned int *count)
{
    struct vkd3d_shader_combined_resource_sampler *bindings;
    unsigned int bind_idx, shader_sampler_count, base, i;
    struct wined3d_shader_sampler_map_entry *entry;
    enum vkd3d_shader_visibility visibility;
    const unsigned int *tex_unit_map;

    tex_unit_map = wined3d_context_gl_get_tex_unit_mapping(context_gl,
            &shader->reg_maps.shader_version, &base, count);

    shader_sampler_count = shader->reg_maps.sampler_map.count;
    if (shader_sampler_count > *count)
    {
        FIXME("Shader %p needs %u samplers, but only %u are supported.\n",
                shader, shader_sampler_count, *count);
        return NULL;
    }
    *count = min(shader_sampler_count, *count);

    if (!(bindings = calloc(*count, sizeof(*bindings))))
        return NULL;

    visibility = vkd3d_shader_visibility_from_wined3d(shader->reg_maps.shader_version.type);
    for (i = 0; i < *count; ++i)
    {
        entry = &shader->reg_maps.sampler_map.entries[i];
        bind_idx = base + entry->bind_idx;
        if (tex_unit_map)
            bind_idx = tex_unit_map[bind_idx];

        bindings[i].resource_space = 0;
        bindings[i].resource_index = entry->resource_idx;
        bindings[i].sampler_space = 0;
        bindings[i].sampler_index = entry->sampler_idx;
        bindings[i].shader_visibility = visibility;
        bindings[i].flags = VKD3D_SHADER_BINDING_FLAG_IMAGE;
        bindings[i].binding.set = 0;
        bindings[i].binding.binding = bind_idx;
        bindings[i].binding.count = 1;
    }

    return bindings;
}

static GLuint shader_glsl_generate_vkd3d_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, GLenum gl_shader_type)
{
    const struct wined3d_shader_version *version = &shader->reg_maps.shader_version;
    struct vkd3d_shader_combined_resource_sampler *combined_samplers;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct vkd3d_shader_transform_feedback_info xfb_info;
    unsigned int binding_count, combined_sampler_count;
    struct vkd3d_shader_interface_info interface_info;
    const struct wined3d_stream_output_desc *so_desc;
    struct vkd3d_shader_resource_binding *bindings;
    struct vkd3d_shader_compile_info info;
    struct vkd3d_shader_code glsl;
    GLuint shader_id;
    char *messages;
    int ret;

    static const struct vkd3d_shader_compile_option compile_options[] =
    {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_6},
    };

    if (version->type == WINED3D_SHADER_TYPE_GEOMETRY && (so_desc = shader->u.gs.so_desc))
    {
        xfb_info.type = VKD3D_SHADER_STRUCTURE_TYPE_TRANSFORM_FEEDBACK_INFO;
        xfb_info.next = NULL;
        xfb_info.elements = (const struct vkd3d_shader_transform_feedback_element *)so_desc->elements;
        xfb_info.element_count = so_desc->element_count;
        xfb_info.buffer_strides = so_desc->buffer_strides;
        xfb_info.buffer_stride_count = so_desc->buffer_stride_count;

        interface_info.next = &xfb_info;
    }
    else
    {
        interface_info.next = NULL;
    }

    if (!(bindings = create_resource_bindings(gl_info, version->type, &binding_count)))
    {
        ERR("Failed to create resource bindings.\n");
        return 0;
    }

    if (!(combined_samplers = create_combined_resource_sampler_bindings(context_gl, shader, &combined_sampler_count)))
    {
        ERR("Failed to create combined sampler bindings.\n");
        free(bindings);
        return 0;
    }

    interface_info.type = VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO;
    interface_info.bindings = bindings;
    interface_info.binding_count = binding_count;
    interface_info.push_constant_buffers = NULL;
    interface_info.push_constant_buffer_count = 0;
    interface_info.combined_samplers = combined_samplers;
    interface_info.combined_sampler_count = combined_sampler_count;
    interface_info.uav_counters = NULL;
    interface_info.uav_counter_count = 0;

    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &interface_info;
    if (shader->source_type == VKD3D_SHADER_SOURCE_D3D_BYTECODE)
    {
        info.source.code = shader->function;
        info.source.size = shader->functionLength;
    }
    else
    {
        info.source.code = shader->byte_code;
        info.source.size = shader->byte_code_size;
    }
    info.source_type = shader->source_type;
    info.target_type = VKD3D_SHADER_TARGET_GLSL;
    info.options = compile_options;
    info.option_count = ARRAY_SIZE(compile_options);
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    info.source_name = NULL;

    ret = vkd3d_shader_compile(&info, &glsl, &messages);
    if (messages && *messages && FIXME_ON(d3d_shader))
    {
        const char *ptr, *end, *line;

        FIXME("Shader log:\n");
        ptr = messages;
        end = ptr + strlen(ptr);
        while ((line = wined3d_get_line(&ptr, end)))
        {
            FIXME("    %.*s", (int)(ptr - line), line);
        }
        FIXME("\n");
    }
    vkd3d_shader_free_messages(messages);
    free(combined_samplers);
    free(bindings);

    if (ret < 0)
    {
        ERR("Failed to compile shader, ret %d.\n", ret);
        return 0;
    }

    if (!(shader_id = GL_EXTCALL(glCreateShader(gl_shader_type))))
    {
        ERR("Failed to create shader.\n");
        vkd3d_shader_free_shader_code(&glsl);
        return 0;
    }

    TRACE("Compiling shader object %u.\n", shader_id);
    GL_EXTCALL(glShaderSource(shader_id, 1, (const GLchar **)&glsl.code, (const GLint *)&glsl.size));
    checkGLcall("glShaderSource");
    GL_EXTCALL(glCompileShader(shader_id));
    checkGLcall("glCompileShader");
    print_glsl_info_log(gl_info, shader_id, FALSE);

    vkd3d_shader_free_shader_code(&glsl);

    return shader_id;
}

static BOOL shader_glsl_use_layout_qualifier(const struct wined3d_gl_info *gl_info)
{
    /* Layout qualifiers were introduced in GLSL 1.40. The Nvidia Legacy GPU
     * driver (series 340.xx) doesn't parse layout qualifiers in older GLSL
     * versions. */
    return shader_glsl_get_version(gl_info) >= 140;
}

static BOOL shader_glsl_use_layout_binding_qualifier(const struct wined3d_gl_info *gl_info)
{
    return gl_info->supported[ARB_SHADING_LANGUAGE_420PACK] && shader_glsl_use_layout_qualifier(gl_info);
}

static void shader_glsl_init_uniform_block_bindings(const struct wined3d_gl_info *gl_info,
        struct shader_glsl_priv *priv, GLuint program_id,
        const struct wined3d_shader_reg_maps *reg_maps)
{
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    struct wined3d_string_buffer *name;
    unsigned int i, base, count;
    GLuint block_idx;

    if (shader_glsl_use_layout_binding_qualifier(gl_info))
        return;

    name = string_buffer_get(&priv->string_buffers);
    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits, reg_maps->shader_version.type, &base, &count);
    for (i = 0; i < count; ++i)
    {
        if (!reg_maps->cb_sizes[i])
            continue;
        if (wined3d_shader_cb_is_uniform(gl_info, reg_maps, i)) /* WINESKIN */
            continue;

        /* WINESKIN: a variant reads a dynamically indexed buffer from a uniform array where it fits
         * (wined3d_shader_cb_dynamic_lengths()), and has no block for it */
        string_buffer_sprintf(name, "block_%s_cb%u", prefix, i);
        block_idx = GL_EXTCALL(glGetUniformBlockIndex(program_id, name->buffer));
        if (block_idx != GL_INVALID_INDEX)
            GL_EXTCALL(glUniformBlockBinding(program_id, block_idx, base + i));
    }
    /* WINESKIN: see wined3d_nvfp_anchor_slot(). */
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS && reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL; ++i)
    {
        unsigned int slot;

        if (!(reg_maps->uav_mask & ((uint64_t)1 << i)) || (slot = wined3d_nvfp_anchor_slot(gl_info, reg_maps, i)) == ~0u)
            continue;
        string_buffer_sprintf(name, "block_nvfp_anchor%u", i);
        if ((block_idx = GL_EXTCALL(glGetUniformBlockIndex(program_id, name->buffer))) != GL_INVALID_INDEX)
            GL_EXTCALL(glUniformBlockBinding(program_id, block_idx, base + slot));
    }
    checkGLcall("glUniformBlockBinding");
    string_buffer_release(&priv->string_buffers, name);
}

/* WINESKIN: without ARB_shader_image_load_store (macOS), a graphics shader's
 * unordered access views are samplers on the stage's last texture units
 * (wined3d_gl_limits_get_uav_texture_unit): loads and size queries read the
 * view as it is before the draw, stores do nothing (but see
 * shader_glsl_declare_uav_store() for a pixel shader drawn without render
 * targets), and atomic operations and counters return what they read without
 * changing it. The functions
 * below carry the names the instruction handlers emit; "writeonly" views take
 * a unit only when the driver finds their sampler used. A view the stage has
 * no unit left for is a structure instead of a sampler, and reads as zero: a
 * sampler without a unit of its own would share unit 0 with a sampler of
 * another type, which makes every draw with the program invalid. */
static void shader_glsl_declare_image_emulation(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct wined3d_shader_reg_maps *reg_maps,
        unsigned int idx, const char *prefix)
{
    static const struct
    {
        enum wined3d_shader_resource_type type;
        const char *sampler, *coord, *size, *lod;
    }
    types[] =
    {
        {WINED3D_SHADER_RESOURCE_BUFFER,          "samplerBuffer",  "int",   "int",   ""},
        {WINED3D_SHADER_RESOURCE_TEXTURE_1D,      "sampler1D",      "int",   "int",   ", 0"},
        {WINED3D_SHADER_RESOURCE_TEXTURE_2D,      "sampler2D",      "ivec2", "ivec2", ", 0"},
        {WINED3D_SHADER_RESOURCE_TEXTURE_3D,      "sampler3D",      "ivec3", "ivec3", ", 0"},
        {WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY, "sampler1DArray", "ivec2", "ivec2", ", 0"},
        {WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY, "sampler2DArray", "ivec3", "ivec3", ", 0"},
    };
    static const char * const atomics[] =
    {
        "imageAtomicAnd", "imageAtomicOr", "imageAtomicXor", "imageAtomicAdd",
        "imageAtomicMin", "imageAtomicMax", "imageAtomicExchange",
    };
    const struct wined3d_shader_resource_info *info = &reg_maps->uav_resource_info[idx];
    const char *type_prefix, *vec, *scalar;
    char type_name[64], fetch[64], size[64];
    unsigned int i, j;
    bool null_image;

    switch (info->data_type)
    {
        case WINED3D_DATA_INT: type_prefix = "i"; vec = "ivec4"; scalar = "int"; break;
        case WINED3D_DATA_UINT: type_prefix = "u"; vec = "uvec4"; scalar = "uint"; break;
        default: type_prefix = ""; vec = "vec4"; scalar = NULL; break;
    }
    for (i = 0; i < ARRAY_SIZE(types); ++i)
    {
        if (types[i].type == info->type)
            break;
    }
    if (i == ARRAY_SIZE(types))
    {
        FIXME("Unhandled resource type %#x.\n", info->type);
        return;
    }

    null_image = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, idx) == ~0u;
    if (null_image)
    {
        sprintf(type_name, "wined3d_null_%s%s", type_prefix, types[i].sampler);
        sprintf(fetch, "%s(0)", vec);
        sprintf(size, "%s(0)", types[i].size);
    }
    else
    {
        sprintf(type_name, "%s%s", type_prefix, types[i].sampler);
        sprintf(fetch, "texelFetch(s, c%s)", types[i].lod);
        sprintf(size, "textureSize(s%s)", types[i].lod);
    }

    /* The functions of a sampler type are declared with the first view of that type: float, unorm and snorm views
     * share one. */
    for (j = 0; j < idx; ++j)
    {
        enum wined3d_data_type data_type = reg_maps->uav_resource_info[j].data_type;

        if (reg_maps->uav_resource_info[j].type == info->type
                && (data_type == info->data_type || (data_type != WINED3D_DATA_INT && data_type != WINED3D_DATA_UINT
                && info->data_type != WINED3D_DATA_INT && info->data_type != WINED3D_DATA_UINT))
                && (wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, j) == ~0u) == null_image)
            break;
    }
    if (j == idx)
    {
        if (null_image)
            shader_addline(buffer, "struct %s { int unused; };\n", type_name);
        shader_addline(buffer, "%s imageLoad(%s s, %s c) { return %s; }\n", vec, type_name, types[i].coord, fetch);
        shader_addline(buffer, "%s imageSize(%s s) { return %s; }\n", types[i].size, type_name, size);
        shader_addline(buffer, "void imageStore(%s s, %s c, %s v) {}\n", type_name, types[i].coord, vec);
        if (scalar)
        {
            for (j = 0; j < ARRAY_SIZE(atomics); ++j)
                shader_addline(buffer, "%s %s(%s s, %s c, %s v) { return %s.x; }\n",
                        scalar, atomics[j], type_name, types[i].coord, scalar, fetch);
            shader_addline(buffer, "%s imageAtomicCompSwap(%s s, %s c, %s v, %s w) { return %s.x; }\n",
                    scalar, type_name, types[i].coord, scalar, scalar, fetch);
        }
    }
    shader_addline(buffer, "%s%s %s_image%u;\n", null_image ? "" : "uniform ", type_name, prefix, idx);

    if (reg_maps->uav_counter_mask & ((uint64_t)1 << idx))
    {
        if (!(reg_maps->uav_counter_mask & (((uint64_t)1 << idx) - 1)))
        {
            shader_addline(buffer, "uint atomicCounterIncrement(uint c) { return c; }\n");
            shader_addline(buffer, "uint atomicCounterDecrement(uint c) { return c; }\n");
        }
        shader_addline(buffer, "const uint %s_counter%u = 0u;\n", prefix, idx);
    }
}

/* Context activation is done by the caller. */
static void shader_glsl_load_samplers_range(const struct wined3d_gl_info *gl_info,
        struct shader_glsl_priv *priv, GLuint program_id, const char *prefix,
        unsigned int base, unsigned int count, const unsigned int *tex_unit_map)
{
    struct wined3d_string_buffer *sampler_name = string_buffer_get(&priv->string_buffers);
    unsigned int i, mapped_unit;
    GLint name_loc;

    for (i = 0; i < count; ++i)
    {
        string_buffer_sprintf(sampler_name, "%s_sampler%u", prefix, i);
        name_loc = GL_EXTCALL(glGetUniformLocation(program_id, sampler_name->buffer));
        if (name_loc == -1)
            continue;

        mapped_unit = tex_unit_map ? tex_unit_map[base + i] : base + i;
        if (mapped_unit == WINED3D_UNMAPPED_STAGE || mapped_unit >= gl_info->limits.combined_samplers)
        {
            ERR("Trying to load sampler %s on unsupported unit %u.\n", sampler_name->buffer, mapped_unit);
            continue;
        }

        TRACE("Loading sampler %s on unit %u.\n", sampler_name->buffer, mapped_unit);
        GL_EXTCALL(glUniform1i(name_loc, mapped_unit));
    }
    checkGLcall("Load sampler bindings");
    string_buffer_release(&priv->string_buffers, sampler_name);
}

static unsigned int shader_glsl_map_tex_unit(const struct wined3d_context *context,
        const struct wined3d_shader_version *shader_version, unsigned int sampler_idx)
{
    const struct wined3d_context_gl *context_gl = wined3d_context_gl_const(context);
    const unsigned int *tex_unit_map;
    unsigned int base, count;

    tex_unit_map = wined3d_context_gl_get_tex_unit_mapping(context_gl, shader_version, &base, &count);
    if (sampler_idx >= count)
        return WINED3D_UNMAPPED_STAGE;
    if (!tex_unit_map)
        return base + sampler_idx;
    return tex_unit_map[base + sampler_idx];
}

static void shader_glsl_append_sampler_binding_qualifier(struct wined3d_string_buffer *buffer,
        const struct wined3d_context *context, const struct wined3d_shader_version *shader_version,
        unsigned int sampler_idx)
{
    unsigned int mapped_unit = shader_glsl_map_tex_unit(context, shader_version, sampler_idx);
    if (mapped_unit != WINED3D_UNMAPPED_STAGE)
        shader_addline(buffer, "layout(binding = %u)\n", mapped_unit);
    else
        ERR("Unmapped sampler %u.\n", sampler_idx);
}

/* Context activation is done by the caller. */
static void shader_glsl_load_samplers(const struct wined3d_context *context,
        struct shader_glsl_priv *priv, GLuint program_id, const struct wined3d_shader_reg_maps *reg_maps)
{
    const struct wined3d_context_gl *context_gl = wined3d_context_gl_const(context);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_shader_version *shader_version;
    const unsigned int *tex_unit_map;
    unsigned int base, count;
    const char *prefix;

    if (shader_glsl_use_layout_binding_qualifier(gl_info))
        return;

    shader_version = reg_maps ? &reg_maps->shader_version : NULL;
    prefix = shader_glsl_get_prefix(shader_version ? shader_version->type : WINED3D_SHADER_TYPE_PIXEL);
    tex_unit_map = wined3d_context_gl_get_tex_unit_mapping(context_gl, shader_version, &base, &count);
    shader_glsl_load_samplers_range(gl_info, priv, program_id, prefix, base, count, tex_unit_map);
}

/* WINESKIN: see wined3d_shader_get_sampler_aliases(). */
static void shader_glsl_find_ps_sampler_aliases(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, const struct wined3d_shader *shader, struct ps_compile_args *args)
{
    uint8_t alias[WINED3D_MAX_SAMPLER_ALIASES];
    unsigned int i;

    if (!wined3d_shader_get_sampler_aliases(shader, state,
            context_gl->gl_info->limits.samplers[WINED3D_SHADER_TYPE_PIXEL], alias))
        return;
    for (i = 0; i < shader->reg_maps.sampler_map.count; ++i)
    {
        args->sampler_alias[i] = alias[i] + 1;
        if (alias[i] == WINED3D_SAMPLER_ALIAS_MERGED)
            args->merged_kind[i] = wined3d_shader_merged_kind(shader, state, i);
    }
}

/* WINESKIN: the samplers of a pixel shader with aliased samplers take the
 * stage's texture units in order (wined3d_sampler_alias_unit); the program
 * is the one selected for "state". Context activation is done by the caller. */
static void shader_glsl_load_aliased_samplers(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, GLuint program_id, const struct wined3d_state *state,
        const struct wined3d_shader *shader)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint8_t alias[WINED3D_MAX_SAMPLER_ALIASES];
    struct wined3d_string_buffer *name;
    unsigned int base, count, i, unit;
    GLint location;

    if (!wined3d_shader_get_sampler_aliases(shader, state,
            gl_info->limits.samplers[WINED3D_SHADER_TYPE_PIXEL], alias))
        return;

    wined3d_gl_limits_get_texture_unit_range(&gl_info->limits, WINED3D_SHADER_TYPE_PIXEL, &base, &count);
    name = string_buffer_get(&priv->string_buffers);
    for (i = 0; i < shader->reg_maps.sampler_map.count; ++i)
    {
        if (alias[i] != i || (unit = wined3d_sampler_alias_unit(alias, i)) >= count)
            continue;
        string_buffer_sprintf(name, "ps_sampler%u", shader->reg_maps.sampler_map.entries[i].bind_idx);
        if ((location = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer))) == -1)
            continue;
        TRACE("Loading sampler %s on unit %u.\n", name->buffer, base + unit);
        GL_EXTCALL(glUniform1i(location, base + unit));
    }
    /* The merged buffer texture takes the unit after those of the entries that own one. */
    if ((unit = wined3d_sampler_alias_unit(alias, shader->reg_maps.sampler_map.count)) < count
            && (location = GL_EXTCALL(glGetUniformLocation(program_id, "ps_merged"))) != -1)
        GL_EXTCALL(glUniform1i(location, base + unit));
    checkGLcall("Load aliased sampler bindings");
    string_buffer_release(&priv->string_buffers, name);
}

/* WINESKIN: the uniforms of the program's sampler map entries read as constants
 * (wined3d_shader_get_sampler_aliases()); "state" selected the program. */
static void shader_glsl_init_ps_constant_locations(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct glsl_shader_prog_link *entry, const struct wined3d_state *state,
        const struct wined3d_shader *shader)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    uint8_t alias[WINED3D_MAX_SAMPLER_ALIASES];
    struct wined3d_string_buffer *name;
    unsigned int i;

    entry->ps.const_mask = 0;
    entry->ps.merged_mask = 0;
    if (!wined3d_shader_get_sampler_aliases(shader, state, gl_info->limits.samplers[WINED3D_SHADER_TYPE_PIXEL], alias))
        return;
    name = string_buffer_get(&priv->string_buffers);
    for (i = 0; i < shader->reg_maps.sampler_map.count; ++i)
    {
        if (alias[i] == WINED3D_SAMPLER_ALIAS_MERGED)
        {
            string_buffer_sprintf(name, "ps_mrgu%u", shader->reg_maps.sampler_map.entries[i].bind_idx);
            if ((entry->ps.merged_location[i] = GL_EXTCALL(glGetUniformLocation(entry->id, name->buffer))) != -1)
                entry->ps.merged_mask |= 1u << i;
            continue;
        }
        if (alias[i] != WINED3D_SAMPLER_ALIAS_CONSTANT)
            continue;
        string_buffer_sprintf(name, "ps_const%u", shader->reg_maps.sampler_map.entries[i].bind_idx);
        if ((entry->ps.const_location[i] = GL_EXTCALL(glGetUniformLocation(entry->id, name->buffer))) != -1)
            entry->ps.const_mask |= 1u << i;
    }
    string_buffer_release(&priv->string_buffers, name);
}

static void shader_glsl_load_icb(const struct wined3d_gl_info *gl_info, struct shader_glsl_priv *priv,
        GLuint program_id, const struct wined3d_shader_reg_maps *reg_maps)
{
    const struct wined3d_shader_immediate_constant_buffer *icb = reg_maps->icb;

    if (icb)
    {
        struct wined3d_string_buffer *icb_name = string_buffer_get(&priv->string_buffers);
        const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
        GLint icb_location;

        string_buffer_sprintf(icb_name, "%s_icb", prefix);
        icb_location = GL_EXTCALL(glGetUniformLocation(program_id, icb_name->buffer));
        GL_EXTCALL(glUniform4fv(icb_location, icb->vec4_count, (const GLfloat *)icb->data));
        checkGLcall("Load immediate constant buffer");

        string_buffer_release(&priv->string_buffers, icb_name);
    }
}

/* Context activation is done by the caller. */
static void shader_glsl_load_images(const struct wined3d_gl_info *gl_info, struct shader_glsl_priv *priv,
        GLuint program_id, const struct wined3d_shader_reg_maps *reg_maps)
{
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    struct wined3d_string_buffer *name;
    GLint location;
    unsigned int i;

    if (shader_glsl_use_layout_binding_qualifier(gl_info))
        return;

    name = string_buffer_get(&priv->string_buffers);
    for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
    {
        if (!reg_maps->uav_resource_info[i].type)
            continue;

        string_buffer_sprintf(name, "%s_image%u", prefix, i);
        location = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        if (location == -1)
            continue;

        /* WINESKIN: see shader_glsl_declare_image_emulation(). */
        if (!gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
        {
            unsigned int unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, i);

            if (unit != ~0u)
                GL_EXTCALL(glUniform1i(location, unit));
            /* WINESKIN: a translated shader's counter texture
             * (shader_glsl_nvfp_translate()). */
            string_buffer_sprintf(name, "%snvfp_counter%u", shader_glsl_nvfp_prefix(reg_maps->shader_version.type), i);
            if ((location = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer))) != -1
                    && (unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps,
                    MAX_UNORDERED_ACCESS_VIEWS + i)) != ~0u)
                GL_EXTCALL(glUniform1i(location, unit));
            string_buffer_sprintf(name, "%snvfp_shadow%u", shader_glsl_nvfp_prefix(reg_maps->shader_version.type), i);
            if ((location = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer))) != -1
                    && (unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps,
                    MAX_UNORDERED_ACCESS_VIEWS + i)) != ~0u)
                GL_EXTCALL(glUniform1i(location, unit));
            continue;
        }

        TRACE("Loading image %s on unit %u.\n", name->buffer, i);
        GL_EXTCALL(glUniform1i(location, i));
    }
    /* WINESKIN: an occlusion query's counter (wined3d_context_gl_prepare_nvfp_query()). */
    if (reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL && !gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
    {
        unsigned int unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, WINED3D_NVFP_QUERY_SLOT);

        if ((location = GL_EXTCALL(glGetUniformLocation(program_id, "nvfp_query_counter"))) != -1 && unit != ~0u)
            GL_EXTCALL(glUniform1i(location, unit));
        /* WINESKIN: the depth buffer the shader reads (shader_glsl_generate_early_z()). */
        unit = wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, WINED3D_EARLY_Z_SLOT);
        if ((location = GL_EXTCALL(glGetUniformLocation(program_id, "wined3d_early_z_depth"))) != -1 && unit != ~0u)
            GL_EXTCALL(glUniform1i(location, unit));
    }
    checkGLcall("Load image bindings");
    string_buffer_release(&priv->string_buffers, name);
}

/* Context activation is done by the caller. */
static void shader_glsl_load_program_resources(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, GLuint program_id, const struct wined3d_shader *shader)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;

    shader_glsl_init_uniform_block_bindings(context_gl->gl_info, priv, program_id, reg_maps);
    shader_glsl_load_icb(context_gl->gl_info, priv, program_id, reg_maps);
    /* Texture unit mapping is set up to be the same each time the shader
     * program is used so we can hardcode the sampler uniform values. */
    shader_glsl_load_samplers(&context_gl->c, priv, program_id, reg_maps);
}

static void append_transform_feedback_varying(const char **varyings, unsigned int *varying_count,
        char **strings, unsigned int *strings_length, struct wined3d_string_buffer *buffer)
{
    if (varyings && *strings)
    {
        char *ptr = *strings;

        varyings[*varying_count] = ptr;

        memcpy(ptr, buffer->buffer, buffer->content_size + 1);
        ptr += buffer->content_size + 1;

        *strings = ptr;
    }

    *strings_length += buffer->content_size + 1;
    ++(*varying_count);
}

static void append_transform_feedback_skip_components(const char **varyings,
        unsigned int *varying_count, char **strings, unsigned int *strings_length,
        struct wined3d_string_buffer *buffer, unsigned int component_count)
{
    unsigned int j;

    for (j = 0; j < component_count / 4; ++j)
    {
        string_buffer_sprintf(buffer, "gl_SkipComponents4");
        append_transform_feedback_varying(varyings, varying_count, strings, strings_length, buffer);
    }
    if (component_count % 4)
    {
        string_buffer_sprintf(buffer, "gl_SkipComponents%u", component_count % 4);
        append_transform_feedback_varying(varyings, varying_count, strings, strings_length, buffer);
    }
}

static BOOL shader_glsl_generate_transform_feedback_varyings(struct wined3d_string_buffer *buffer,
        const char **varyings, unsigned int *varying_count, char *strings, unsigned int *strings_length,
        GLenum buffer_mode, struct wined3d_shader *shader)
{
    const struct wined3d_stream_output_desc *so_desc = shader->u.gs.so_desc;
    unsigned int buffer_idx, count, length, highest_output_slot, stride;
    unsigned int i, register_idx, component_idx;
    BOOL have_varyings_to_record = FALSE;

    count = length = 0;
    highest_output_slot = 0;
    for (buffer_idx = 0; buffer_idx < WINED3D_MAX_STREAM_OUTPUT_BUFFERS; ++buffer_idx)
    {
        stride = 0;

        for (i = 0; i < so_desc->element_count; ++i)
        {
            const struct wined3d_stream_output_element *e = &so_desc->elements[i];

            highest_output_slot = max(highest_output_slot, e->output_slot);
            if (e->output_slot != buffer_idx)
                continue;

            stride += e->component_count;

            if (!e->semantic_name)
            {
                append_transform_feedback_skip_components(varyings, &count,
                        &strings, &length, buffer, e->component_count);
                continue;
            }

            if (!shader_get_stream_output_register_info(shader, e, &register_idx, &component_idx))
                continue;

            /* WINESKIN: see shader_glsl_generate_so_stream_outputs(). */
            if (e->stream_idx)
            {
                string_buffer_sprintf(buffer, "so_stream%u.reg%u_%u_%u", e->stream_idx,
                        register_idx, component_idx, component_idx + e->component_count - 1);
                append_transform_feedback_varying(varyings, &count, &strings, &length, buffer);
                have_varyings_to_record = TRUE;
                continue;
            }

            if (component_idx || e->component_count != 4)
            {
                if (so_desc->rasterizer_stream_idx != WINED3D_NO_RASTERIZER_STREAM)
                {
                    FIXME("Unsupported component range %u-%u.\n", component_idx, e->component_count);
                    append_transform_feedback_skip_components(varyings, &count,
                            &strings, &length, buffer, e->component_count);
                    continue;
                }

                string_buffer_sprintf(buffer, "shader_in_out.reg%u_%u_%u",
                        register_idx, component_idx, component_idx + e->component_count - 1);
                append_transform_feedback_varying(varyings, &count, &strings, &length, buffer);
            }
            else
            {
                string_buffer_sprintf(buffer, "shader_in_out.reg%u", register_idx);
                append_transform_feedback_varying(varyings, &count, &strings, &length, buffer);
            }

            have_varyings_to_record = TRUE;
        }

        if (buffer_idx < so_desc->buffer_stride_count
                && stride < so_desc->buffer_strides[buffer_idx] / 4)
        {
            unsigned int component_count = so_desc->buffer_strides[buffer_idx] / 4 - stride;
            append_transform_feedback_skip_components(varyings, &count,
                    &strings, &length, buffer, component_count);
        }

        if (highest_output_slot <= buffer_idx)
            break;

        if (buffer_mode == GL_INTERLEAVED_ATTRIBS)
        {
            string_buffer_sprintf(buffer, "gl_NextBuffer");
            append_transform_feedback_varying(varyings, &count, &strings, &length, buffer);
        }
    }

    if (varying_count)
        *varying_count = count;
    if (strings_length)
        *strings_length = length;

    return have_varyings_to_record;
}

static void shader_glsl_init_transform_feedback(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, GLuint program_id, struct wined3d_shader *shader)
{
    const struct wined3d_stream_output_desc *so_desc = shader->u.gs.so_desc;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer;
    unsigned int i, count, length;
    const char **varyings;
    char *strings;
    GLenum mode;

    if (!so_desc)
        return;

    if (gl_info->supported[ARB_TRANSFORM_FEEDBACK3])
    {
        mode = GL_INTERLEAVED_ATTRIBS;
    }
    else
    {
        unsigned int element_count[WINED3D_MAX_STREAM_OUTPUT_BUFFERS] = {0};

        for (i = 0; i < so_desc->element_count; ++i)
        {
            if (!so_desc->elements[i].semantic_name)
            {
                FIXME("ARB_transform_feedback3 is needed for stream output gaps.\n");
                return;
            }
            ++element_count[so_desc->elements[i].output_slot];
        }

        if (element_count[0] == so_desc->element_count)
        {
            mode = GL_INTERLEAVED_ATTRIBS;
        }
        else
        {
            mode = GL_SEPARATE_ATTRIBS;
            for (i = 0; i < ARRAY_SIZE(element_count); ++i)
            {
                if (element_count[i] != 1)
                    break;
            }
            for (; i < ARRAY_SIZE(element_count); ++i)
            {
                if (element_count[i])
                {
                    FIXME("Only single element per buffer is allowed in separate mode.\n");
                    return;
                }
            }
        }
    }

    buffer = string_buffer_get(&priv->string_buffers);

    if (!shader_glsl_generate_transform_feedback_varyings(buffer, NULL, &count, NULL, &length, mode, shader))
    {
        FIXME("No varyings to record, disabling transform feedback.\n");
        shader->u.gs.so_desc = NULL;
        string_buffer_release(&priv->string_buffers, buffer);
        return;
    }

    if (!(varyings = calloc(count, sizeof(*varyings))))
    {
        ERR("Out of memory.\n");
        string_buffer_release(&priv->string_buffers, buffer);
        return;
    }
    if (!(strings = calloc(length, sizeof(*strings))))
    {
        ERR("Out of memory.\n");
        free(varyings);
        string_buffer_release(&priv->string_buffers, buffer);
        return;
    }

    shader_glsl_generate_transform_feedback_varyings(buffer, varyings, NULL, strings, NULL, mode, shader);
    GL_EXTCALL(glTransformFeedbackVaryings(program_id, count, varyings, mode));
    checkGLcall("glTransformFeedbackVaryings");

    free(varyings);
    free(strings);
    string_buffer_release(&priv->string_buffers, buffer);
}

/* Context activation is done by the caller. */
static void walk_constant_heap(const struct wined3d_gl_info *gl_info, const struct wined3d_vec4 *constants,
        const GLint *constant_locations, const struct constant_heap *heap, unsigned char *stack, DWORD version)
{
    unsigned int start = ~0U, end = 0;
    int stack_idx = 0;
    unsigned int heap_idx = 1;
    unsigned int idx;

    if (heap->entries[heap_idx].version <= version) return;

    idx = heap->entries[heap_idx].idx;
    if (constant_locations[idx] != -1)
        start = end = idx;
    stack[stack_idx] = HEAP_NODE_TRAVERSE_LEFT;

    while (stack_idx >= 0)
    {
        /* Note that we fall through to the next case statement. */
        switch(stack[stack_idx])
        {
            case HEAP_NODE_TRAVERSE_LEFT:
            {
                unsigned int left_idx = heap_idx << 1;
                if (left_idx < heap->size && heap->entries[left_idx].version > version)
                {
                    heap_idx = left_idx;
                    idx = heap->entries[heap_idx].idx;
                    if (constant_locations[idx] != -1)
                    {
                        if (start > idx)
                            start = idx;
                        if (end < idx)
                            end = idx;
                    }

                    stack[stack_idx++] = HEAP_NODE_TRAVERSE_RIGHT;
                    stack[stack_idx] = HEAP_NODE_TRAVERSE_LEFT;
                    break;
                }
            }

            case HEAP_NODE_TRAVERSE_RIGHT:
            {
                unsigned int right_idx = (heap_idx << 1) + 1;
                if (right_idx < heap->size && heap->entries[right_idx].version > version)
                {
                    heap_idx = right_idx;
                    idx = heap->entries[heap_idx].idx;
                    if (constant_locations[idx] != -1)
                    {
                        if (start > idx)
                            start = idx;
                        if (end < idx)
                            end = idx;
                    }

                    stack[stack_idx++] = HEAP_NODE_POP;
                    stack[stack_idx] = HEAP_NODE_TRAVERSE_LEFT;
                    break;
                }
            }

            case HEAP_NODE_POP:
                heap_idx >>= 1;
                --stack_idx;
                break;
        }
    }
    if (start <= end)
        GL_EXTCALL(glUniform4fv(constant_locations[start], end - start + 1, &constants[start].x));
    checkGLcall("walk_constant_heap()");
}

/* Context activation is done by the caller. */
static void apply_clamped_constant(const struct wined3d_gl_info *gl_info,
        GLint location, const struct wined3d_vec4 *data)
{
    GLfloat clamped_constant[4];

    if (location == -1) return;

    clamped_constant[0] = data->x < -1.0f ? -1.0f : data->x > 1.0f ? 1.0f : data->x;
    clamped_constant[1] = data->y < -1.0f ? -1.0f : data->y > 1.0f ? 1.0f : data->y;
    clamped_constant[2] = data->z < -1.0f ? -1.0f : data->z > 1.0f ? 1.0f : data->z;
    clamped_constant[3] = data->w < -1.0f ? -1.0f : data->w > 1.0f ? 1.0f : data->w;

    GL_EXTCALL(glUniform4fv(location, 1, clamped_constant));
}

/* Context activation is done by the caller. */
static void walk_constant_heap_clamped(const struct wined3d_gl_info *gl_info,
        const struct wined3d_vec4 *constants, const GLint *constant_locations,
        const struct constant_heap *heap, unsigned char *stack, DWORD version)
{
    int stack_idx = 0;
    unsigned int heap_idx = 1;
    unsigned int idx;

    if (heap->entries[heap_idx].version <= version) return;

    idx = heap->entries[heap_idx].idx;
    apply_clamped_constant(gl_info, constant_locations[idx], &constants[idx]);
    stack[stack_idx] = HEAP_NODE_TRAVERSE_LEFT;

    while (stack_idx >= 0)
    {
        /* Note that we fall through to the next case statement. */
        switch(stack[stack_idx])
        {
            case HEAP_NODE_TRAVERSE_LEFT:
            {
                unsigned int left_idx = heap_idx << 1;
                if (left_idx < heap->size && heap->entries[left_idx].version > version)
                {
                    heap_idx = left_idx;
                    idx = heap->entries[heap_idx].idx;
                    apply_clamped_constant(gl_info, constant_locations[idx], &constants[idx]);

                    stack[stack_idx++] = HEAP_NODE_TRAVERSE_RIGHT;
                    stack[stack_idx] = HEAP_NODE_TRAVERSE_LEFT;
                    break;
                }
            }

            case HEAP_NODE_TRAVERSE_RIGHT:
            {
                unsigned int right_idx = (heap_idx << 1) + 1;
                if (right_idx < heap->size && heap->entries[right_idx].version > version)
                {
                    heap_idx = right_idx;
                    idx = heap->entries[heap_idx].idx;
                    apply_clamped_constant(gl_info, constant_locations[idx], &constants[idx]);

                    stack[stack_idx++] = HEAP_NODE_POP;
                    stack[stack_idx] = HEAP_NODE_TRAVERSE_LEFT;
                    break;
                }
            }

            case HEAP_NODE_POP:
                heap_idx >>= 1;
                --stack_idx;
                break;
        }
    }
    checkGLcall("walk_constant_heap_clamped()");
}

/* Context activation is done by the caller. */
static void shader_glsl_load_constants_f(const struct wined3d_shader *shader, struct wined3d_context_gl *context_gl,
        struct wined3d_buffer *constant_buffer, const GLint *constant_locations, const struct constant_heap *heap,
        unsigned char *stack, unsigned int version)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_shader_lconst *lconst;

    if (constant_buffer)
    {
        const struct wined3d_vec4 *constants = wined3d_buffer_load_sysmem(constant_buffer, &context_gl->c);

        /* 1.X pshaders have the constants clamped to [-1;1] implicitly. */
        if (shader->reg_maps.shader_version.major == 1
                && shader->reg_maps.shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
            walk_constant_heap_clamped(gl_info, constants, constant_locations, heap, stack, version);
        else
            walk_constant_heap(gl_info, constants, constant_locations, heap, stack, version);
    }

    if (!shader->load_local_constsF)
    {
        TRACE("No need to load local float constants for this shader.\n");
        return;
    }

    /* Immediate constants are clamped to [-1;1] at shader creation time if needed */
    LIST_FOR_EACH_ENTRY(lconst, &shader->constantsF, struct wined3d_shader_lconst, entry)
    {
        GL_EXTCALL(glUniform4fv(constant_locations[lconst->idx], 1, (const GLfloat *)lconst->value));
    }
    checkGLcall("glUniform4fv()");
}

/* Context activation is done by the caller. */
static void shader_glsl_load_constants_i(const struct wined3d_shader *shader, struct wined3d_context_gl *context_gl,
        struct wined3d_buffer *constant_buffer, const GLint locations[WINED3D_MAX_CONSTS_I], uint32_t constants_set)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int i;
    struct list* ptr;

    if (constant_buffer)
    {
        const struct wined3d_ivec4 *constants = wined3d_buffer_load_sysmem(constant_buffer, &context_gl->c);

        while (constants_set)
        {
            /* We found this uniform name in the program - go ahead and send the data */
            i = wined3d_bit_scan(&constants_set);
            GL_EXTCALL(glUniform4iv(locations[i], 1, &constants[i].x));
        }
    }

    /* Load immediate constants */
    ptr = list_head(&shader->constantsI);
    while (ptr)
    {
        const struct wined3d_shader_lconst *lconst = LIST_ENTRY(ptr, const struct wined3d_shader_lconst, entry);
        unsigned int idx = lconst->idx;
        const GLint *values = (const GLint *)lconst->value;

        /* We found this uniform name in the program - go ahead and send the data */
        GL_EXTCALL(glUniform4iv(locations[idx], 1, values));
        ptr = list_next(&shader->constantsI, ptr);
    }
    checkGLcall("glUniform4iv()");
}

/* Context activation is done by the caller. */
static void shader_glsl_load_constants_b(const struct wined3d_shader *shader, struct wined3d_context_gl *context_gl,
        struct wined3d_buffer *constant_buffer, const GLint locations[WINED3D_MAX_CONSTS_B], uint32_t constants_set)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    unsigned int i;
    struct list* ptr;

    if (constant_buffer)
    {
        const BOOL *constants = wined3d_buffer_load_sysmem(constant_buffer, &context_gl->c);

        while (constants_set)
        {
            i = wined3d_bit_scan(&constants_set);
            GL_EXTCALL(glUniform1iv(locations[i], 1, &constants[i]));
        }
    }

    /* Load immediate constants */
    ptr = list_head(&shader->constantsB);
    while (ptr)
    {
        const struct wined3d_shader_lconst *lconst = LIST_ENTRY(ptr, const struct wined3d_shader_lconst, entry);
        unsigned int idx = lconst->idx;
        const GLint *values = (const GLint *)lconst->value;

        GL_EXTCALL(glUniform1iv(locations[idx], 1, values));
        ptr = list_next(&shader->constantsB, ptr);
    }
    checkGLcall("glUniform1iv()");
}

static void reset_program_constant_version(struct wine_rb_entry *entry, void *context)
{
    WINE_RB_ENTRY_VALUE(entry, struct glsl_shader_prog_link, program_lookup_entry)->constant_version = 0;
}

static void get_projection_matrix(const struct wined3d_context *context,
        const struct wined3d_ffp_vs_constants *constants, const struct wined3d_state *state, struct wined3d_matrix *mat)
{
    const struct wined3d_d3d_info *d3d_info = context->d3d_info;
    bool clip_control, flip;
    float center_offset;

    /* There are a couple of additional things we have to take into account
     * here besides the projection transformation itself:
     *   - We need to flip along the y-axis in case of offscreen rendering.
     *   - OpenGL Z range is {-Wc,...,Wc} while D3D Z range is {0,...,Wc}.
     *   - <= D3D9 coordinates refer to pixel centers while GL coordinates
     *     refer to pixel corners. D3D10 fixed this particular oddity.
     *   - D3D has a top-left filling convention while GL does not specify
     *     a particular behavior, other than that that the GL implementation
     *     needs to be consistent.
     *
     * In order to handle the pixel center, we translate by 0.5 / VPw and
     * 0.5 / VPh. We test the filling convention during adapter init and
     * add a small offset to correct it if necessary. See
     * wined3d_caps_gl_ctx_test_filling_convention() for more details on how
     * we test GL and considerations regarding the added offset value.
     *
     * If we have GL_ARB_clip_control we take care of all this through
     * viewport properties and don't have to translate geometry. */

    /* Projection matrices are <= d3d9, which all have integer pixel centers. */
    if (!(d3d_info->wined3d_creation_flags & WINED3D_PIXEL_CENTER_INTEGER))
        ERR("Did not expect to enter this codepath without WINED3D_PIXEL_CENTER_INTEGER.\n");

    clip_control = d3d_info->clip_control;
    flip = !clip_control;
    if (!clip_control)
        center_offset = 1.0f + d3d_info->filling_convention_offset;
    else
        center_offset = 0.0f;

    if (context->stream_info.position_transformed)
    {
        /* Transform D3D RHW coordinates to OpenGL clip coordinates. */
        float x = state->viewports[0].x;
        float y = state->viewports[0].y;
        float w = state->viewports[0].width;
        float h = state->viewports[0].height;
        float x_scale = 2.0f / w;
        float x_offset = (center_offset - (2.0f * x) - w) / w;
        float y_scale = flip ? 2.0f / h : 2.0f / -h;
        float y_offset = flip
                ? (center_offset - (2.0f * y) - h) / h
                : (center_offset - (2.0f * y) - h) / -h;
        bool zenable = state->fb.depth_stencil ?
                (state->depth_stencil_state ? state->depth_stencil_state->desc.depth : true) : false;
        float z_scale = zenable ? clip_control ? 1.0f : 2.0f : 0.0f;
        float z_offset = zenable ? clip_control ? 0.0f : -1.0f : 0.0f;
        const struct wined3d_matrix projection =
        {
             x_scale,     0.0f,      0.0f, 0.0f,
                0.0f,  y_scale,      0.0f, 0.0f,
                0.0f,     0.0f,   z_scale, 0.0f,
            x_offset, y_offset,  z_offset, 1.0f,
        };

        *mat = projection;
    }
    else
    {
        float y_scale = flip ? -1.0f : 1.0f;
        float x_offset = center_offset / state->viewports[0].width;
        float y_offset = flip
                ? center_offset / state->viewports[0].height
                : -center_offset / state->viewports[0].height;
        float z_scale = clip_control ? 1.0f : 2.0f;
        float z_offset = clip_control ? 0.0f : -1.0f;
        const struct wined3d_matrix projection =
        {
                1.0f,     0.0f,     0.0f, 0.0f,
                0.0f,  y_scale,     0.0f, 0.0f,
                0.0f,     0.0f,  z_scale, 0.0f,
            x_offset, y_offset, z_offset, 1.0f,
        };

        multiply_matrix(mat, &projection, &constants->projection_matrix);
    }
}

static void shader_glsl_ffp_vertex_normalmatrix_uniform(const struct wined3d_context_gl *context_gl,
        const struct wined3d_ffp_vs_constants *constants, struct glsl_shader_prog_link *prog)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (prog->vs.normal_matrix_location == -1)
        return;

    GL_EXTCALL(glUniformMatrix4fv(prog->vs.normal_matrix_location,
            1, FALSE, &constants->modelview.not_blended.normal_matrix._11));
    checkGLcall("glUniformMatrix4fv");
}

static void shader_glsl_ffp_vertex_texmatrix_uniform(const struct wined3d_context_gl *context_gl,
        const struct wined3d_ffp_vs_constants *constants, unsigned int tex, struct glsl_shader_prog_link *prog)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    if (tex >= WINED3D_MAX_FFP_TEXTURES)
        return;
    if (prog->vs.texture_matrix_location[tex] == -1)
        return;

    GL_EXTCALL(glUniformMatrix4fv(prog->vs.texture_matrix_location[tex],
            1, FALSE, &constants->texture_matrices[tex]._11));
    checkGLcall("glUniformMatrix4fv");
}

static void shader_glsl_ffp_vertex_material_uniform(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct glsl_shader_prog_link *prog)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_ffp_vs_constants *constants;

    constants = wined3d_buffer_load_sysmem(
            context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], &context_gl->c);

    GL_EXTCALL(glUniform4fv(prog->vs.material_specular_location, 1, &constants->material.specular.r));
    GL_EXTCALL(glUniform1f(prog->vs.material_shininess_location, constants->material.power));
    GL_EXTCALL(glUniform4fv(prog->vs.material_ambient_location, 1, &constants->material.ambient.r));
    GL_EXTCALL(glUniform4fv(prog->vs.material_diffuse_location, 1, &constants->material.diffuse.r));
    GL_EXTCALL(glUniform4fv(prog->vs.material_emissive_location, 1, &constants->material.emissive.r));
    checkGLcall("setting FFP material uniforms");
}

static void shader_glsl_ffp_vertex_light_uniform(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, unsigned int light, enum wined3d_light_type type,
        const struct wined3d_light_constants *constants, struct glsl_shader_prog_link *prog)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    GL_EXTCALL(glUniform4fv(prog->vs.light_location[light].diffuse, 1, &constants->diffuse.r));
    GL_EXTCALL(glUniform4fv(prog->vs.light_location[light].specular, 1, &constants->specular.r));
    GL_EXTCALL(glUniform4fv(prog->vs.light_location[light].ambient, 1, &constants->ambient.r));

    switch (type)
    {
        case WINED3D_LIGHT_POINT:
            GL_EXTCALL(glUniform4fv(prog->vs.light_location[light].position, 1, &constants->position.x));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].range, constants->range));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].c_att, constants->const_att));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].l_att, constants->linear_att));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].q_att, constants->quad_att));
            break;

        case WINED3D_LIGHT_SPOT:
            GL_EXTCALL(glUniform4fv(prog->vs.light_location[light].position, 1, &constants->position.x));

            GL_EXTCALL(glUniform3fv(prog->vs.light_location[light].direction, 1, &constants->direction.x));

            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].range, constants->range));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].falloff, constants->falloff));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].c_att, constants->const_att));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].l_att, constants->linear_att));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].q_att, constants->quad_att));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].cos_htheta, constants->cos_half_theta));
            GL_EXTCALL(glUniform1f(prog->vs.light_location[light].cos_hphi, constants->cos_half_phi));
            break;

        case WINED3D_LIGHT_DIRECTIONAL:
            GL_EXTCALL(glUniform3fv(prog->vs.light_location[light].direction, 1, &constants->direction.x));
            break;

        case WINED3D_LIGHT_PARALLELPOINT:
            GL_EXTCALL(glUniform4fv(prog->vs.light_location[light].position, 1, &constants->position.x));
            break;

        default:
            FIXME("Unrecognized light type %#x.\n", type);
    }
    checkGLcall("setting FFP lights uniforms");
}

static void shader_glsl_pointsize_uniform(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct glsl_shader_prog_link *prog)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_ffp_vs_constants *constants;

    constants = wined3d_buffer_load_sysmem(
            context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], &context_gl->c);

    GL_EXTCALL(glUniform1f(prog->vs.pointsize_min_location, constants->point_clamp.min));
    checkGLcall("glUniform1f");
    GL_EXTCALL(glUniform1f(prog->vs.pointsize_max_location, constants->point_clamp.max));
    checkGLcall("glUniform1f");

    GL_EXTCALL(glUniform1f(prog->vs.pointsize_location, constants->point.size));
    checkGLcall("glUniform1f");
    GL_EXTCALL(glUniform1f(prog->vs.pointsize_c_att_location, constants->point.scale_const));
    checkGLcall("glUniform1f");
    GL_EXTCALL(glUniform1f(prog->vs.pointsize_l_att_location, constants->point.scale_linear));
    checkGLcall("glUniform1f");
    GL_EXTCALL(glUniform1f(prog->vs.pointsize_q_att_location, constants->point.scale_quad));
    checkGLcall("glUniform1f");
}

static void shader_glsl_load_fog_uniform(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct glsl_shader_prog_link *prog)
{
    const struct wined3d_ffp_ps_constants *constants = wined3d_buffer_load_sysmem(
            context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP], &context_gl->c);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    GL_EXTCALL(glUniform4fv(prog->ps.fog_color_location, 1, &constants->fog.colour.r));
    GL_EXTCALL(glUniform1f(prog->ps.fog_density_location, constants->fog.density));
    GL_EXTCALL(glUniform1f(prog->ps.fog_end_location, constants->fog.end));
    GL_EXTCALL(glUniform1f(prog->ps.fog_scale_location, constants->fog.scale));
    checkGLcall("fog emulation uniforms");
}

static void ffp_vertex_update_clip_plane_constants(const struct wined3d_gl_info *gl_info,
        const struct wined3d_ffp_vs_constants *constants)
{
    for (unsigned int i = 0; i < gl_info->limits.user_clip_distances; ++i)
    {
        GLdouble plane[4];

        gl_info->gl_ops.gl.p_glMatrixMode(GL_MODELVIEW);
        gl_info->gl_ops.gl.p_glPushMatrix();
        gl_info->gl_ops.gl.p_glLoadIdentity();

        plane[0] = constants->clip_planes[i].x;
        plane[1] = constants->clip_planes[i].y;
        plane[2] = constants->clip_planes[i].z;
        plane[3] = constants->clip_planes[i].w;

        gl_info->gl_ops.gl.p_glClipPlane(GL_CLIP_PLANE0 + i, plane);
        checkGLcall("glClipPlane");

        gl_info->gl_ops.gl.p_glPopMatrix();
    }
}

/* WINESKIN: the constants of shader_glsl_generate_depth_bias_function(). */
static void shader_glsl_load_depth_bias(const struct wined3d_gl_info *gl_info, const struct wined3d_state *state,
        const struct glsl_shader_prog_link *prog)
{
    const struct wined3d_rendertarget_view *dsv = state->fb.depth_stencil;
    const struct wined3d_rasterizer_state *r = state->rasterizer_state;
    float bias[2][4] = {{0.0f}}, viewports[WINED3D_MAX_VIEWPORTS][4];
    float min_z, max_z;
    unsigned int i;

    if (r)
    {
        bias[0][0] = r->desc.depth_bias;
        bias[0][1] = r->desc.scale_bias;
        bias[0][2] = r->desc.depth_bias_clamp;
        bias[1][1] = r->desc.depth_clip ? 1.0f : 0.0f;
    }
    if (dsv && (dsv->format->attrs & WINED3D_FORMAT_ATTR_FLOAT))
        bias[1][0] = 1.0f;
    else if (dsv && dsv->format->depth_size)
        bias[0][3] = (float)(1.0 / ((double)((uint64_t)1 << dsv->format->depth_size) - 1.0));
    GL_EXTCALL(glUniform4fv(prog->gs.depth_bias_location, 2, &bias[0][0]));

    for (i = 0; i < max(state->viewport_count, 1); ++i)
    {
        wined3d_viewport_get_z_range(&state->viewports[i], state->feature_level, &min_z, &max_z);
        viewports[i][0] = 0.5f * state->viewports[i].width;
        viewports[i][1] = 0.5f * state->viewports[i].height;
        viewports[i][2] = min_z;
        viewports[i][3] = max_z;
    }
    GL_EXTCALL(glUniform4fv(prog->gs.depth_bias_vp_location, i, &viewports[0][0]));
    checkGLcall("depth bias");
}

static void shader_glsl_load_constants(struct shader_glsl_priv *priv,
        struct wined3d_context *context, const struct wined3d_state *state)
{
    const struct wined3d_shader *vshader = state->shader[WINED3D_SHADER_TYPE_VERTEX];
    const struct wined3d_shader *pshader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct glsl_context_data *ctx_data = context->shader_backend_data;
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct glsl_shader_prog_link *prog = ctx_data->glsl_program;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    float position_fixup[4 * WINED3D_MAX_VIEWPORTS];
    struct wined3d_device *device = context->device;
    unsigned int constant_version;
    DWORD update_mask;
    int i;

    /* No GLSL program set - nothing to do. */
    if (!prog)
        return;

    constant_version = prog->constant_version;
    update_mask = context->constant_update_mask & prog->constant_update_mask;

    if (vshader && vshader->is_ffp_vs)
    {
        /* The shader's constant update mask is WINED3D_SHADER_CONST_VS_F.
         * This may be set from shader_glsl_update_graphics_program().
         * However, we also need to update constants when FFP flags change. */
        static const uint32_t vs_update_mask = WINED3D_SHADER_CONST_VS_F
                | WINED3D_SHADER_CONST_FFP_LIGHTS
                | WINED3D_SHADER_CONST_FFP_MATERIAL
                | WINED3D_SHADER_CONST_FFP_MODELVIEW
                | WINED3D_SHADER_CONST_FFP_PROJ
                | WINED3D_SHADER_CONST_FFP_TEXMATRIX
                | WINED3D_SHADER_CONST_FFP_VERTEXBLEND
                | WINED3D_SHADER_CONST_VS_POINTSIZE;

        if (context->constant_update_mask & vs_update_mask)
            shader_glsl_load_constants_f(vshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP],
                    prog->vs.uniform_f_locations, &priv->vconst_heap, priv->stack, constant_version);
    }
    else
    {
        if (update_mask & WINED3D_SHADER_CONST_VS_F)
            shader_glsl_load_constants_f(vshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_VS_F],
                    prog->vs.uniform_f_locations, &priv->vconst_heap, priv->stack, constant_version);

        if (update_mask & WINED3D_SHADER_CONST_VS_I)
            shader_glsl_load_constants_i(vshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_VS_I],
                    prog->vs.uniform_i_locations, vshader->reg_maps.integer_constants);

        if (update_mask & WINED3D_SHADER_CONST_VS_B)
            shader_glsl_load_constants_b(vshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_VS_B],
                    prog->vs.uniform_b_locations, vshader->reg_maps.boolean_constants);
    }

    if (update_mask & WINED3D_SHADER_CONST_VS_CLIP_PLANES)
    {
        const struct wined3d_ffp_vs_constants *constants;

        constants = wined3d_buffer_load_sysmem(context->device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], context);

        if (gl_info->supported[WINED3D_GLSL_130])
        {
            for (i = 0; i < gl_info->limits.user_clip_distances; ++i)
                GL_EXTCALL(glUniform4fv(prog->vs.clip_planes_location + i, 1, &constants->clip_planes[i].x));
        }
        else
        {
            ffp_vertex_update_clip_plane_constants(gl_info, constants);
        }
    }

    if (update_mask & WINED3D_SHADER_CONST_VS_POINTSIZE)
        shader_glsl_pointsize_uniform(context_gl, state, prog);

    if (update_mask & WINED3D_SHADER_CONST_POS_FIXUP)
    {
        /* WINESKIN: a geometry shader that writes no viewport index has a
         * single position fixup, of the first viewport, which a count above
         * one fails to load. */
        unsigned int fixup_count = state->shader[WINED3D_SHADER_TYPE_GEOMETRY]
                && state->shader[WINED3D_SHADER_TYPE_GEOMETRY]->reg_maps.viewport_array
                ? max(state->viewport_count, 1) : 1;
        shader_get_position_fixup(context, state, fixup_count, position_fixup);
        if (state->shader[WINED3D_SHADER_TYPE_GEOMETRY])
            GL_EXTCALL(glUniform4fv(prog->gs.pos_fixup_location, fixup_count, position_fixup));
        else if (state->shader[WINED3D_SHADER_TYPE_DOMAIN])
            GL_EXTCALL(glUniform4fv(prog->ds.pos_fixup_location, 1, position_fixup));
        else
            GL_EXTCALL(glUniform4fv(prog->vs.pos_fixup_location, 1, position_fixup));
        checkGLcall("glUniform4fv");
        /* WINESKIN: Direct3D's viewports, for target-independent rasterization
         * (shader_glsl_generate_tir_geometry_shader()). */
        if (prog->gs.id && prog->gs.tir_viewport_location != -1)
        {
            float viewports[WINED3D_MAX_VIEWPORTS][4];

            for (i = 0; i < max(state->viewport_count, 1); ++i)
            {
                viewports[i][0] = state->viewports[i].x;
                viewports[i][1] = state->viewports[i].y;
                viewports[i][2] = state->viewports[i].width;
                viewports[i][3] = state->viewports[i].height;
            }
            GL_EXTCALL(glUniform4fv(prog->gs.tir_viewport_location, i, &viewports[0][0]));
            checkGLcall("tir viewports");
        }
        /* WINESKIN: see shader_glsl_generate_depth_bias_function(). */
        if (prog->gs.id && prog->gs.depth_bias_location != -1)
            shader_glsl_load_depth_bias(gl_info, state, prog);
    }

    if (update_mask & WINED3D_SHADER_CONST_BASE_VERTEX_ID)
    {
        GL_EXTCALL(glUniform1i(prog->vs.base_vertex_id_location, state->base_vertex_index));
        checkGLcall("base vertex id");
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_MODELVIEW)
    {
        const struct wined3d_ffp_vs_constants *constants;

        constants = wined3d_buffer_load_sysmem(context->device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], context);

        GL_EXTCALL(glUniformMatrix4fv(prog->vs.modelview_matrix_location[0], 1,
                FALSE, &constants->modelview.modelview_matrices[0]._11));
        checkGLcall("glUniformMatrix4fv");

        shader_glsl_ffp_vertex_normalmatrix_uniform(context_gl, constants, prog);
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_VERTEXBLEND)
    {
        const struct wined3d_ffp_vs_constants *constants;

        constants = wined3d_buffer_load_sysmem(context->device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], context);

        for (i = 1; i < MAX_VERTEX_BLENDS; ++i)
        {
            if (prog->vs.modelview_matrix_location[i] == -1)
                break;

            GL_EXTCALL(glUniformMatrix4fv(prog->vs.modelview_matrix_location[i],
                    1, FALSE, &constants->modelview.modelview_matrices[i]._11));
            checkGLcall("glUniformMatrix4fv");
        }
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_PROJ)
    {
        const struct wined3d_ffp_vs_constants *constants;
        struct wined3d_matrix projection;

        constants = wined3d_buffer_load_sysmem(context->device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], context);

        get_projection_matrix(context, constants, state, &projection);
        GL_EXTCALL(glUniformMatrix4fv(prog->vs.projection_matrix_location, 1, FALSE, &projection._11));
        checkGLcall("glUniformMatrix4fv");
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_TEXMATRIX)
    {
        const struct wined3d_ffp_vs_constants *constants;

        constants = wined3d_buffer_load_sysmem(context->device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], context);

        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
            shader_glsl_ffp_vertex_texmatrix_uniform(context_gl, constants, i, prog);
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_MATERIAL)
        shader_glsl_ffp_vertex_material_uniform(context_gl, state, prog);

    if (update_mask & WINED3D_SHADER_CONST_FFP_LIGHTS)
    {
        const struct wined3d_ffp_vs_constants *constants;
        DWORD point_count = 0;
        DWORD spot_count = 0;
        DWORD directional_count = 0;
        DWORD parallel_point_count = 0;

        constants = wined3d_buffer_load_sysmem(context->device->push_constants[WINED3D_PUSH_CONSTANTS_VS_FFP], context);

        for (i = 0; i < WINED3D_MAX_ACTIVE_LIGHTS; ++i)
        {
            if (!state->light_state.lights[i])
                continue;

            switch (state->light_state.lights[i]->OriginalParms.type)
            {
                case WINED3D_LIGHT_POINT:
                    ++point_count;
                    break;
                case WINED3D_LIGHT_SPOT:
                    ++spot_count;
                    break;
                case WINED3D_LIGHT_DIRECTIONAL:
                    ++directional_count;
                    break;
                case WINED3D_LIGHT_PARALLELPOINT:
                    ++parallel_point_count;
                    break;
                default:
                    FIXME("Unhandled light type %#x.\n", state->light_state.lights[i]->OriginalParms.type);
                    break;
            }
        }

        GL_EXTCALL(glUniform3fv(prog->vs.light_ambient_location, 1, &constants->light.ambient.r));
        checkGLcall("glUniform3fv");

        for (i = 0; i < point_count; ++i)
            shader_glsl_ffp_vertex_light_uniform(context_gl, state, i,
                    WINED3D_LIGHT_POINT, &constants->light.lights[i], prog);
        for (; i < point_count + spot_count; ++i)
            shader_glsl_ffp_vertex_light_uniform(context_gl, state, i,
                    WINED3D_LIGHT_SPOT, &constants->light.lights[i], prog);
        for (; i < point_count + spot_count + directional_count; ++i)
            shader_glsl_ffp_vertex_light_uniform(context_gl, state, i,
                    WINED3D_LIGHT_DIRECTIONAL, &constants->light.lights[i], prog);
        for (; i < point_count + spot_count + directional_count + parallel_point_count; ++i)
            shader_glsl_ffp_vertex_light_uniform(context_gl, state, i,
                    WINED3D_LIGHT_PARALLELPOINT, &constants->light.lights[i], prog);
    }

    if (pshader && pshader->is_ffp_ps)
    {
        static const uint32_t ps_update_mask = WINED3D_SHADER_CONST_PS_F
                | WINED3D_SHADER_CONST_FFP_COLOR_KEY
                | WINED3D_SHADER_CONST_FFP_PS
                | WINED3D_SHADER_CONST_PS_BUMP_ENV;

        if (context->constant_update_mask & ps_update_mask)
            shader_glsl_load_constants_f(pshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP],
                    prog->ps.uniform_f_locations, &priv->pconst_heap, priv->stack, constant_version);
    }
    else
    {
        if (update_mask & WINED3D_SHADER_CONST_PS_F)
            shader_glsl_load_constants_f(pshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_PS_F],
                    prog->ps.uniform_f_locations, &priv->pconst_heap, priv->stack, constant_version);

        if (update_mask & WINED3D_SHADER_CONST_PS_I)
            shader_glsl_load_constants_i(pshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_PS_I],
                    prog->ps.uniform_i_locations, pshader->reg_maps.integer_constants);

        if (update_mask & WINED3D_SHADER_CONST_PS_B)
            shader_glsl_load_constants_b(pshader, context_gl, device->push_constants[WINED3D_PUSH_CONSTANTS_PS_B],
                    prog->ps.uniform_b_locations, pshader->reg_maps.boolean_constants);
    }

    if (update_mask & WINED3D_SHADER_CONST_PS_BUMP_ENV)
    {
        const struct wined3d_ffp_ps_constants *constants = wined3d_buffer_load_sysmem(
                context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP], &context_gl->c);

        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            if (prog->ps.bumpenv_mat_location[i] == -1)
                continue;

            GL_EXTCALL(glUniformMatrix2fv(prog->ps.bumpenv_mat_location[i], 1, GL_FALSE,
                    &constants->bumpenv.matrices[i]._00));

            if (prog->ps.bumpenv_lum_scale_location[i] != -1)
            {
                GL_EXTCALL(glUniform1fv(prog->ps.bumpenv_lum_scale_location[i], 1,
                        &constants->bumpenv.lscale[i]));
                GL_EXTCALL(glUniform1fv(prog->ps.bumpenv_lum_offset_location[i], 1,
                        &constants->bumpenv.loffset[i]));
            }
        }

        checkGLcall("bump env uniforms");
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_COLOR_KEY)
    {
        const struct wined3d_ffp_ps_constants *constants = wined3d_buffer_load_sysmem(
                context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP], &context_gl->c);

        GL_EXTCALL(glUniform4fv(prog->ps.color_key_location, 2, &constants->color_key[0].r));
    }

    if (update_mask & WINED3D_SHADER_CONST_FFP_PS)
    {
        const struct wined3d_ffp_ps_constants *constants;

        constants = wined3d_buffer_load_sysmem(
                context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP], &context_gl->c);

        if (prog->ps.tex_factor_location != -1)
            GL_EXTCALL(glUniform4fv(prog->ps.tex_factor_location, 1, &constants->texture_factor.r));

        GL_EXTCALL(glUniform4fv(prog->ps.specular_enable_location, 1, &constants->specular_enable.r));

        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            if (prog->ps.tss_constant_location[i] == -1)
                continue;

            GL_EXTCALL(glUniform4fv(prog->ps.tss_constant_location[i], 1, &constants->texture_constants[i].r));
        }

        checkGLcall("fixed function uniforms");
    }

    if (update_mask & WINED3D_SHADER_CONST_PS_FOG)
        shader_glsl_load_fog_uniform(context_gl, state, prog);

    if (update_mask & WINED3D_SHADER_CONST_PS_ALPHA_TEST)
    {
        const struct wined3d_ffp_ps_constants *constants = wined3d_buffer_load_sysmem(
                context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP], &context_gl->c);

        GL_EXTCALL(glUniform1f(prog->ps.alpha_test_ref_location, constants->alpha_test_ref));
        checkGLcall("alpha test emulation uniform");
    }

    if (priv->next_constant_version == UINT_MAX)
    {
        TRACE("Max constant version reached, resetting to 0.\n");
        wine_rb_for_each_entry(&priv->program_lookup, reset_program_constant_version, NULL);
        priv->next_constant_version = 1;
    }
    else
    {
        prog->constant_version = priv->next_constant_version++;
    }
}

static void update_heap_entry(struct constant_heap *heap, unsigned int idx, DWORD new_version)
{
    struct constant_entry *entries = heap->entries;
    unsigned int *positions = heap->positions;
    unsigned int heap_idx, parent_idx;

    if (!heap->contained[idx])
    {
        heap_idx = heap->size++;
        heap->contained[idx] = TRUE;
    }
    else
    {
        heap_idx = positions[idx];
    }

    while (heap_idx > 1)
    {
        parent_idx = heap_idx >> 1;

        if (new_version <= entries[parent_idx].version) break;

        entries[heap_idx] = entries[parent_idx];
        positions[entries[parent_idx].idx] = heap_idx;
        heap_idx = parent_idx;
    }

    entries[heap_idx].version = new_version;
    entries[heap_idx].idx = idx;
    positions[idx] = heap_idx;
}

static void shader_glsl_update_float_vertex_constants(struct wined3d_device *device, UINT start, UINT count)
{
    struct shader_glsl_priv *priv = device->shader_priv;
    struct constant_heap *heap = &priv->vconst_heap;
    UINT i;

    for (i = start; i < count + start; ++i)
    {
        update_heap_entry(heap, i, priv->next_constant_version);
    }
}

static void shader_glsl_update_float_pixel_constants(struct wined3d_device *device, UINT start, UINT count)
{
    struct shader_glsl_priv *priv = device->shader_priv;
    struct constant_heap *heap = &priv->pconst_heap;
    UINT i;

    for (i = start; i < count + start; ++i)
    {
        update_heap_entry(heap, i, priv->next_constant_version);
    }
}

static unsigned int vec4_varyings(DWORD shader_major, const struct wined3d_gl_info *gl_info)
{
    unsigned int ret = gl_info->limits.glsl_varyings / 4;
    /* 4.0 shaders do not write clip coords because d3d10 does not support user clipplanes */
    if(shader_major > 3) return ret;

    /* 3.0 shaders may need an extra varying for the clip coord on some cards(mostly dx10 ones) */
    if (gl_info->quirks & WINED3D_QUIRK_GLSL_CLIP_VARYING) ret -= 1;
    return ret;
}

static BOOL needs_legacy_glsl_syntax(const struct wined3d_gl_info *gl_info)
{
    return gl_info->glsl_version < MAKEDWORD_VERSION(1, 30);
}

static BOOL shader_glsl_use_explicit_attrib_location(const struct wined3d_gl_info *gl_info)
{
    return gl_info->supported[ARB_EXPLICIT_ATTRIB_LOCATION]
            && shader_glsl_use_layout_qualifier(gl_info) && !needs_legacy_glsl_syntax(gl_info);
}

static BOOL shader_glsl_use_interface_blocks(const struct wined3d_gl_info *gl_info)
{
    return shader_glsl_get_version(gl_info) >= 150;
}

static const char *get_attribute_keyword(const struct wined3d_gl_info *gl_info)
{
    return needs_legacy_glsl_syntax(gl_info) ? "attribute" : "in";
}

static void PRINTF_ATTR(4, 5) declare_in_varying(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, BOOL flat, const char *format, ...)
{
    va_list args;
    int ret;

    shader_addline(buffer, "%s%s ", flat ? "flat " : "",
            needs_legacy_glsl_syntax(gl_info) ? "varying" : "in");
    for (;;)
    {
        va_start(args, format);
        ret = shader_vaddline(buffer, format, args);
        va_end(args);
        if (!ret)
            return;
        if (!string_buffer_resize(buffer, ret))
            return;
    }
}

static void PRINTF_ATTR(4, 5) declare_out_varying(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, BOOL flat, const char *format, ...)
{
    va_list args;
    int ret;

    shader_addline(buffer, "%s%s ", flat ? "flat " : "",
            needs_legacy_glsl_syntax(gl_info) ? "varying" : "out");
    for (;;)
    {
        va_start(args, format);
        ret = shader_vaddline(buffer, format, args);
        va_end(args);
        if (!ret)
            return;
        if (!string_buffer_resize(buffer, ret))
            return;
    }
}

static const char *shader_glsl_shader_input_name(const struct wined3d_gl_info *gl_info)
{
    return shader_glsl_use_interface_blocks(gl_info) ? "shader_in.reg" : "ps_link";
}

static const char *shader_glsl_shader_output_name(const struct wined3d_gl_info *gl_info)
{
    return shader_glsl_use_interface_blocks(gl_info) ? "shader_out.reg" : "ps_link";
}

static const char *shader_glsl_interpolation_qualifiers(const struct wined3d_gl_info *gl_info,
        enum wined3d_shader_interpolation_mode mode, BOOL output) /* WINESKIN: gl_info, output */
{
    switch (mode)
    {
        case WINED3DSIM_CONSTANT:
            return "flat ";
        case WINED3DSIM_LINEAR_NOPERSPECTIVE:
            return "noperspective ";
        /* WINESKIN: the centroid and sample modes, with or without perspective ("sample" with
         * ARB_gpu_shader5); a "sample" input runs the fragment shader once a sample. In a block, macOS's
         * compiler takes them only as "[noperspective] centroid|sample in|out". */
        case WINED3DSIM_LINEAR_NOPERSPECTIVE_CENTROID:
            return output ? "noperspective centroid out " : "noperspective centroid in ";
        case WINED3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE:
            if (!gl_info->supported[ARB_GPU_SHADER5])
                return output ? "noperspective centroid out " : "noperspective centroid in ";
            return output ? "noperspective sample out " : "noperspective sample in ";
        case WINED3DSIM_LINEAR_CENTROID:
            return output ? "centroid out " : "centroid in ";
        case WINED3DSIM_LINEAR_SAMPLE:
            if (!gl_info->supported[ARB_GPU_SHADER5])
                return output ? "centroid out " : "centroid in ";
            return output ? "sample out " : "sample in ";
        default:
            FIXME("Unhandled interpolation mode %#x.\n", mode);
        case WINED3DSIM_NONE:
        case WINED3DSIM_LINEAR:
            return "";
    }
}

static enum wined3d_shader_interpolation_mode wined3d_extract_interpolation_mode(
        const uint32_t *packed_interpolation_mode, unsigned int register_idx)
{
    return wined3d_extract_bits(packed_interpolation_mode,
            register_idx * WINED3D_PACKED_INTERPOLATION_BIT_COUNT, WINED3D_PACKED_INTERPOLATION_BIT_COUNT);
}

static void shader_glsl_declare_shader_inputs(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, unsigned int element_count,
        const uint32_t *interpolation_mode, BOOL unroll)
{
    enum wined3d_shader_interpolation_mode mode;
    unsigned int i;

    if (shader_glsl_use_interface_blocks(gl_info))
    {
        if (unroll)
        {
            shader_addline(buffer, "in shader_in_out {\n");
            for (i = 0; i < element_count; ++i)
            {
                mode = wined3d_extract_interpolation_mode(interpolation_mode, i);
                shader_addline(buffer, "    %svec4 reg%u;\n",
                        shader_glsl_interpolation_qualifiers(gl_info, mode, FALSE), i);
            }
            shader_addline(buffer, "} shader_in;\n");
        }
        else
        {
            shader_addline(buffer, "in shader_in_out { vec4 reg[%u]; } shader_in;\n", element_count);
        }
    }
    else
    {
        declare_in_varying(gl_info, buffer, FALSE, "vec4 ps_link[%u];\n", element_count);
    }
}

static BOOL needs_interpolation_qualifiers_for_shader_outputs(const struct wined3d_gl_info *gl_info)
{
    /* In GLSL 4.40+ it is fine to specify interpolation qualifiers only in
     * fragment shaders. In older GLSL versions interpolation qualifiers must
     * match between shader stages. */
    return gl_info->glsl_version < MAKEDWORD_VERSION(4, 40);
}

static void shader_glsl_declare_shader_outputs(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, unsigned int element_count, BOOL rasterizer_setup,
        const uint32_t *interpolation_mode)
{
    enum wined3d_shader_interpolation_mode mode;
    unsigned int i;

    if (shader_glsl_use_interface_blocks(gl_info))
    {
        if (rasterizer_setup)
        {
            shader_addline(buffer, "out shader_in_out {\n");
            for (i = 0; i < element_count; ++i)
            {
                const char *interpolation_qualifiers = "";
                if (needs_interpolation_qualifiers_for_shader_outputs(gl_info))
                {
                    mode = wined3d_extract_interpolation_mode(interpolation_mode, i);
                    interpolation_qualifiers = shader_glsl_interpolation_qualifiers(gl_info, mode, TRUE);
                }
                shader_addline(buffer, "    %svec4 reg%u;\n", interpolation_qualifiers, i);
            }
            shader_addline(buffer, "} shader_out;\n");
        }
        else
        {
            shader_addline(buffer, "out shader_in_out { vec4 reg[%u]; } shader_out;\n", element_count);
        }
    }
    else
    {
        declare_out_varying(gl_info, buffer, FALSE, "vec4 ps_link[%u];\n", element_count);
    }
}

static BOOL use_legacy_fragment_output(const struct wined3d_gl_info *gl_info)
{
    /* Technically 1.30 does support user-defined fragment shader outputs but
     * we might not have glBindFragDataLocation() available (i.e. GL version
     * might be < 3.0). */
    return gl_info->glsl_version <= MAKEDWORD_VERSION(1, 30);
}

static const char *get_fragment_output(const struct wined3d_gl_info *gl_info)
{
    return use_legacy_fragment_output(gl_info) ? "gl_FragData" : "ps_out";
}

static const char *glsl_primitive_type_from_d3d(enum wined3d_primitive_type primitive_type)
{
    switch (primitive_type)
    {
        case WINED3D_PT_POINTLIST:
            return "points";

        case WINED3D_PT_LINELIST:
            return "lines";

        case WINED3D_PT_LINESTRIP:
            return "line_strip";

        case WINED3D_PT_TRIANGLELIST:
            return "triangles";

        case WINED3D_PT_TRIANGLESTRIP:
            return "triangle_strip";

        case WINED3D_PT_LINELIST_ADJ:
            return "lines_adjacency";

        case WINED3D_PT_TRIANGLELIST_ADJ:
            return "triangles_adjacency";

        default:
            FIXME("Unhandled primitive type %s.\n", debug_d3dprimitivetype(primitive_type));
            return "";
    }
}

static BOOL glsl_is_color_reg_read(const struct wined3d_shader *shader, unsigned int idx)
{
    const struct wined3d_shader_signature *input_signature = &shader->input_signature;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    DWORD input_reg_used = shader->u.ps.input_reg_used;
    unsigned int i;

    if (reg_maps->shader_version.major < 3)
        return input_reg_used & (1u << idx);

    for (i = 0; i < input_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *input = &input_signature->elements[i];

        if (!(reg_maps->input_registers & (1u << input->register_idx)))
            continue;

        if (shader_match_semantic(input->semantic_name, WINED3D_DECL_USAGE_COLOR)
                && input->semantic_idx == idx)
            return input_reg_used & (1u << input->register_idx);
    }
    return FALSE;
}

static void shader_glsl_declare_typed_vertex_attribute(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const char *vector_type, const char *scalar_type,
        unsigned int index)
{
    shader_addline(buffer, "%s %s4 vs_in_%s%u;\n",
            get_attribute_keyword(gl_info), vector_type, scalar_type, index);
    shader_addline(buffer, "vec4 vs_in%u = %sBitsToFloat(vs_in_%s%u);\n",
            index, scalar_type, scalar_type, index);
}

/* WINESKIN: the unpacking of an R11G11B10_FLOAT vertex element read as one unsigned integer
 * (wined3d_stream_info.r11g11b10_map): two 11-bit and one 10-bit unsigned float, each of a 5-bit
 * exponent with a bias of 15 and a 6 or 5-bit mantissa. */
static void shader_glsl_generate_r11g11b10_unpack(struct wined3d_string_buffer *buffer)
{
    shader_addline(buffer, "float wined3d_unpack_small_float(uint e, uint m, uint mantissa_bits)\n{\n");
    shader_addline(buffer, "    if (e == 0u)\n");
    shader_addline(buffer, "        return float(m) * exp2(-14.0 - float(mantissa_bits));\n");
    shader_addline(buffer, "    if (e == 31u)\n");
    shader_addline(buffer, "        return uintBitsToFloat(0x7f800000u | m);\n");
    shader_addline(buffer, "    return uintBitsToFloat(((e + 112u) << 23u) | (m << (23u - mantissa_bits)));\n");
    shader_addline(buffer, "}\n");
    shader_addline(buffer, "vec4 wined3d_unpack_r11g11b10(uint v)\n{\n");
    shader_addline(buffer, "    return vec4(wined3d_unpack_small_float((v >> 6u) & 0x1fu, v & 0x3fu, 6u),\n");
    shader_addline(buffer, "            wined3d_unpack_small_float((v >> 17u) & 0x1fu, (v >> 11u) & 0x3fu, 6u),\n");
    shader_addline(buffer, "            wined3d_unpack_small_float(v >> 27u, (v >> 22u) & 0x1fu, 5u), 1.0);\n");
    shader_addline(buffer, "}\n");
}

/* WINESKIN: the shader, for its attribute locations (wined3d_vs_attrib_location), and whether the
 * element is an unpacked R11G11B10_FLOAT one. */
static void shader_glsl_declare_generic_vertex_attribute(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader,
        const struct wined3d_shader_signature_element *e, bool r11g11b10)
{
    unsigned int index = e->register_idx;
    enum wined3d_component_type type;

    if (e->sysval_semantic == WINED3D_SV_VERTEX_ID)
    {
        shader_addline(buffer, "uniform int base_vertex_id;\n");
        shader_addline(buffer, "vec4 vs_in%u = vec4(intBitsToFloat(gl_VertexID - base_vertex_id), 0.0, 0.0, 0.0);\n", index);
        return;
    }
    if (e->sysval_semantic == WINED3D_SV_INSTANCE_ID)
    {
        shader_addline(buffer, "vec4 vs_in%u = vec4(intBitsToFloat(gl_InstanceID), 0.0, 0.0, 0.0);\n",
                index);
        return;
    }
    if (e->sysval_semantic && e->sysval_semantic != WINED3D_SV_POSITION)
        FIXME("Unhandled sysval semantic %#x.\n", e->sysval_semantic);

    /* WINESKIN: an input given no attribute (wined3d_vs_attrib_location) reads as zero. */
    if (wined3d_vs_attrib_location(shader, gl_info->limits.vertex_attribs, index) >= gl_info->limits.vertex_attribs)
    {
        shader_addline(buffer, "vec4 vs_in%u = vec4(0.0);\n", index);
        return;
    }

    if (shader_glsl_use_explicit_attrib_location(gl_info))
        /* WINESKIN: see wined3d_vs_attrib_location. */
        // shader_addline(buffer, "layout(location = %u) ", index);
        shader_addline(buffer, "layout(location = %u) ",
                wined3d_vs_attrib_location(shader, gl_info->limits.vertex_attribs, index));

    /* WINESKIN: see shader_glsl_generate_r11g11b10_unpack(). */
    if (r11g11b10)
    {
        shader_addline(buffer, "%s uvec4 vs_in_uint%u;\n", get_attribute_keyword(gl_info), index);
        shader_addline(buffer, "vec4 vs_in%u = wined3d_unpack_r11g11b10(vs_in_uint%u.x);\n", index, index);
        return;
    }

    type = e->component_type;
    if ((unsigned int)type >= ARRAY_SIZE(component_type_info))
    {
        FIXME("Unhandled type %#x.\n", type);
        type = WINED3D_TYPE_FLOAT;
    }
    if (type == WINED3D_TYPE_FLOAT || type == WINED3D_TYPE_UNKNOWN)
        shader_addline(buffer, "%s vec4 vs_in%u;\n", get_attribute_keyword(gl_info), index);
    else
        shader_glsl_declare_typed_vertex_attribute(buffer, gl_info,
                component_type_info[type].glsl_vector_type,
                component_type_info[type].glsl_scalar_type, index);
}

/* WINESKIN: whether the constants that sums add are written as uniforms (wined3d_shader_sum_constant()): not in OpenCL
 * kernels, which another compiler builds, nor where GLSL has no bit casts. */
static bool shader_glsl_hides_sum_constants(const struct wined3d_gl_info *gl_info, const struct shader_glsl_ctx_priv *priv)
{
    return !priv->cl_key && (gl_info->supported[ARB_SHADER_BIT_ENCODING] || gl_info->supported[ARB_GPU_SHADER5]);
}

/* WINESKIN: such a constant: its uniform, or its bits with wined3d_nan_guard (an unset uniform: 0) added when the shader has
 * more constants than uniforms for them. */
static void shader_glsl_append_sum_constant(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_reg_maps *reg_maps, const struct wined3d_shader_sum_constant *constant)
{
    const uint32_t *v = constant->value;
    unsigned int i;
    char name[64];

    for (i = 0; i < reg_maps->sum_constant_count; ++i)
    {
        if (memcmp(&reg_maps->sum_constants[i], constant, sizeof(*constant)))
            continue;
        shader_glsl_sum_constant_name(constant, name);
        string_buffer_sprintf(buffer, "uintBitsToFloat(%s%s)", name, constant->scalar ? ".x" : "");
        return;
    }
    if (constant->scalar)
        string_buffer_sprintf(buffer, "intBitsToFloat(%#x + wined3d_nan_guard)", v[0]);
    else
        string_buffer_sprintf(buffer, "intBitsToFloat(ivec4(%#x, %#x, %#x, %#x) + wined3d_nan_guard)",
                v[0], v[1], v[2], v[3]);
}

/** Generate the variable & register declarations for the GLSL output target */
/* WINESKIN: macOS's OpenGL 4.1 lacks several GLSL extensions that shader model
 * 4 and 5 instructions are translated to. Each missing built-in is declared in
 * the shader, ahead of a macro that gives the declaration the built-in's name:
 *
 * - GLSL 1.50 mix() takes a boolean selector for floating-point operands only;
 *   EXT_shader_integer_mix adds integer and boolean operands. Without it, "mix"
 *   names an overload set holding the built-in floating-point forms and
 *   component-wise selects for the integer and boolean forms.
 * - Without ARB_derivative_control, coarse and fine derivatives are the
 *   implementation's default derivatives.
 * - Without ARB_shading_language_packing, packHalf2x16() and unpackHalf2x16()
 *   convert with integer arithmetic. */
static void shader_glsl_declare_missing_builtins(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info)
{
    static const char *const float_types[] = {"float", "vec2", "vec3", "vec4"};
    static const char *const select_types[][2] =
    {
        {"int", "bool"}, {"ivec2", "bvec2"}, {"ivec3", "bvec3"}, {"ivec4", "bvec4"},
        {"uint", "bool"}, {"uvec2", "bvec2"}, {"uvec3", "bvec3"}, {"uvec4", "bvec4"},
        {"bool", "bool"}, {"bvec2", "bvec2"}, {"bvec3", "bvec3"}, {"bvec4", "bvec4"},
    };
    static const char *const bool_types[] = {"bool", "bvec2", "bvec3", "bvec4"};
    static const char components[] = "xyzw";
    unsigned int i, j;

    /* see shader_glsl_imm_has_nan_bits() */
    shader_addline(buffer, "uniform int wined3d_nan_guard;\n");

    if (!gl_info->supported[ARB_DERIVATIVE_CONTROL])
    {
        shader_addline(buffer, "#define dFdxCoarse dFdx\n");
        shader_addline(buffer, "#define dFdxFine dFdx\n");
        shader_addline(buffer, "#define dFdyCoarse dFdy\n");
        shader_addline(buffer, "#define dFdyFine dFdy\n");
    }

    if (!gl_info->supported[ARB_SHADING_LANGUAGE_PACKING] && gl_info->supported[ARB_SHADER_BIT_ENCODING])
    {
        shader_addline(buffer, WINED3D_GLSL_HALF_BEGIN);
        shader_addline(buffer,
                "uint wined3d_f32_to_f16(float f)\n"
                "{\n"
                "    uint x = floatBitsToUint(f), sign = (x >> 16) & 0x8000u, m = x & 0x7fffffu;\n"
                "    int e = int((x >> 23) & 0xffu) - 112;\n"
                "    uint h;\n"
                "    if (e == 143) return sign | 0x7c00u | (m != 0u ? 0x200u : 0u);\n"
                "    if (e >= 31) return sign | 0x7c00u;\n"
                "    if (e <= 0)\n"
                "    {\n"
                "        if (e < -10) return sign;\n"
                "        m |= 0x800000u;\n"
                "        h = m >> uint(14 - e);\n"
                "        if (((m >> uint(13 - e)) & 1u) != 0u) ++h;\n"
                "        return sign | h;\n"
                "    }\n"
                "    h = (uint(e) << 10) | (m >> 13);\n"
                "    if ((m & 0x1000u) != 0u && ((m & 0x2fffu) != 0u)) ++h;\n"
                "    return sign | h;\n"
                "}\n"
                "float wined3d_f16_to_f32(uint h)\n"
                "{\n"
                "    uint sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;\n"
                "    if (e == 0u) return uintBitsToFloat(sign) + (sign != 0u ? -1.0 : 1.0) * float(m) * exp2(-24.0);\n"
                "    if (e == 31u) return uintBitsToFloat(sign | 0x7f800000u | (m << 13));\n"
                "    return uintBitsToFloat(sign | ((e + 112u) << 23) | (m << 13));\n"
                "}\n"
                "uint wined3d_packHalf2x16(vec2 v) { return wined3d_f32_to_f16(v.x) | (wined3d_f32_to_f16(v.y) << 16); }\n"
                "vec2 wined3d_unpackHalf2x16(uint u) { return vec2(wined3d_f16_to_f32(u & 0xffffu), wined3d_f16_to_f32(u >> 16)); }\n"
                "#define packHalf2x16 wined3d_packHalf2x16\n"
                "#define unpackHalf2x16 wined3d_unpackHalf2x16\n");
        shader_addline(buffer, WINED3D_GLSL_HALF_END);
    }

    if (gl_info->supported[EXT_SHADER_INTEGER_MIX])
        return;

    shader_addline(buffer, WINED3D_GLSL_MIX_BEGIN);
    for (i = 0; i < ARRAY_SIZE(float_types); ++i)
    {
        const char *t = float_types[i];

        shader_addline(buffer, "%s wined3d_mix(%s x, %s y, %s a) { return mix(x, y, a); }\n", t, t, t, t);
        if (i)
            shader_addline(buffer, "%s wined3d_mix(%s x, %s y, float a) { return mix(x, y, a); }\n", t, t, t);
        shader_addline(buffer, "%s wined3d_mix(%s x, %s y, %s a) { return mix(x, y, a); }\n",
                t, t, t, bool_types[i]);
    }
    for (i = 0; i < ARRAY_SIZE(select_types); ++i)
    {
        const char *t = select_types[i][0], *b = select_types[i][1];
        unsigned int size = (i % 4) + 1;

        if (size == 1)
        {
            shader_addline(buffer, "%s wined3d_mix(%s x, %s y, %s a) { return a ? y : x; }\n", t, t, t, b);
            continue;
        }
        shader_addline(buffer, "%s wined3d_mix(%s x, %s y, %s a) { return %s(", t, t, t, b, t);
        for (j = 0; j < size; ++j)
            shader_addline(buffer, "%sa.%c ? y.%c : x.%c", j ? ", " : "",
                    components[j], components[j], components[j]);
        shader_addline(buffer, "); }\n");
    }
    shader_addline(buffer, "#define mix wined3d_mix\n");
    shader_addline(buffer, WINED3D_GLSL_MIX_END);
}

static void shader_generate_glsl_declarations(const struct wined3d_context_gl *context_gl,
        struct wined3d_string_buffer *buffer, const struct wined3d_shader *shader,
        const struct wined3d_shader_reg_maps *reg_maps, const struct shader_glsl_ctx_priv *ctx_priv)
{
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    const struct vs_compile_args *vs_args = ctx_priv->cur_vs_args;
    const struct ps_compile_args *ps_args = ctx_priv->cur_ps_args;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    bool merged = false; /* WINESKIN: see shader_glsl_merged_view() */
    const struct wined3d_shader_indexable_temp *idx_temp_reg;
    unsigned int uniform_block_base, uniform_block_count;
    enum wined3d_shader_resource_type resource_type;
    const struct wined3d_shader_lconst *lconst;
    const char *prefix;
    unsigned int i;
    uint32_t map;

    if (wined3d_settings.strict_shader_math)
        shader_addline(buffer, "#pragma optionNV(fastmath off)\n");

    /* WINESKIN: built-in functions macOS's GLSL lacks. */
    if (version->major >= 4)
        shader_glsl_declare_missing_builtins(buffer, gl_info);

    /* WINESKIN: see wined3d_shader_sum_constant() */
    if (shader_glsl_hides_sum_constants(gl_info, ctx_priv))
    {
        char name[64];

        if (version->major < 4 && reg_maps->sum_constants_left_out)
            shader_addline(buffer, "uniform int wined3d_nan_guard;\n");
        for (i = 0; i < reg_maps->sum_constant_count; ++i)
        {
            shader_glsl_sum_constant_name(&reg_maps->sum_constants[i], name);
            shader_addline(buffer, "uniform uvec4 %s;\n", name);
        }
    }

    /* WINESKIN: see shader_glsl_guard_inf(). */
    if (wined3d_settings.multiply_special == 2 && version->major < 4)
    {
        shader_addline(buffer, "float dot1(float v1, float v2) {return abs(v1) == 0.0 || abs(v2) == 0.0 ? 0.0 : v1 * v2;}\n");
        shader_addline(buffer, "float dot2(vec2 v1, vec2 v2) {return dot1(v1.x, v2.x) + dot1(v1.y, v2.y);}\n");
        shader_addline(buffer, "float dot3(vec3 v1, vec3 v2) {return dot2(v1.xy, v2.xy) + dot1(v1.z, v2.z);}\n");
        shader_addline(buffer, "float dot4(vec4 v1, vec4 v2) {return dot2(v1.xy, v2.xy) + dot2(v1.zw, v2.zw);}\n");

        shader_addline(buffer, "float mul1(float v1, float v2) {return abs(v1) == 0.0 || abs(v2) == 0.0 ? 0.0 : v1 * v2;}\n");
        shader_addline(buffer, "vec2 mul2(vec2 v1, vec2 v2) {return vec2(mul1(v1.x, v2.x), mul1(v1.y, v2.y));}\n");
        shader_addline(buffer, "vec3 mul3(vec3 v1, vec3 v2) {return vec3(mul2(v1.xy, v2.xy), mul1(v1.z, v2.z));}\n");
        shader_addline(buffer, "vec4 mul4(vec4 v1, vec4 v2) {return vec4(mul2(v1.xy, v2.xy), mul2(v1.zw, v2.zw));}\n");
    }

    prefix = shader_glsl_get_prefix(version->type);

    /* Prototype the subroutines */
    map = reg_maps->labels;
    while (map)
    {
        i = wined3d_bit_scan(&map);
        shader_addline(buffer, "void subroutine%u();\n", i);
    }

    if (version->type != WINED3D_SHADER_TYPE_PIXEL && version->type != WINED3D_SHADER_TYPE_COMPUTE)
    {
        if (version->type == WINED3D_SHADER_TYPE_HULL)
            shader_addline(buffer, "out gl_PerVertex { invariant vec4 gl_Position; } gl_out[];\n");
        else
            shader_addline(buffer, "invariant gl_Position;\n");
    }

    /* Declare the constants (aka uniforms) */
    if (shader->limits->constant_float > 0)
    {
        unsigned max_constantsF;

        /* Unless the shader uses indirect addressing, always declare the
         * maximum array size and ignore that we need some uniforms privately.
         * E.g. if GL supports 256 uniforms, and we need 2 for the pos fixup
         * and immediate values, still declare VC[256]. If the shader needs
         * more uniforms than we have it won't work in any case. If it uses
         * less, the compiler will figure out which uniforms are really used
         * and strip them out. This allows a shader to use c255 on a dx9 card,
         * as long as it doesn't also use all the other constants.
         *
         * If the shader uses indirect addressing the compiler must assume
         * that all declared uniforms are used. In this case, declare only the
         * amount that we're assured to have.
         *
         * Thus we run into problems in these two cases:
         * 1) The shader really uses more uniforms than supported.
         * 2) The shader uses indirect addressing, less constants than
         *    supported, but uses a constant index > #supported consts. */
        if (version->type == WINED3D_SHADER_TYPE_PIXEL)
        {
            /* No indirect addressing here. */
            max_constantsF = gl_info->limits.glsl_ps_float_constants;
        }
        else
        {
            if (reg_maps->usesrelconstF)
            {
                /* Subtract the other potential uniforms from the max
                 * available (bools, ints, and 1 row of projection matrix).
                 * Subtract another uniform for immediate values, which have
                 * to be loaded via uniform by the driver as well. The shader
                 * code only uses 0.5, 2.0, 1.0, 128 and -128 in vertex
                 * shader code, so one vec4 should be enough. (Unfortunately
                 * the Nvidia driver doesn't store 128 and -128 in one float).
                 *
                 * Writing gl_ClipVertex requires one uniform for each
                 * clipplane as well. */
                max_constantsF = gl_info->limits.glsl_vs_float_constants - 3;
                if (vs_args->clip_enabled)
                    max_constantsF -= gl_info->limits.user_clip_distances;
                max_constantsF -= wined3d_popcount(reg_maps->integer_constants);
                /* Strictly speaking a bool only uses one scalar, but the nvidia(Linux) compiler doesn't pack them properly,
                 * so each scalar requires a full vec4. We could work around this by packing the booleans ourselves, but
                 * for now take this into account when calculating the number of available constants
                 */
                max_constantsF -= wined3d_popcount(reg_maps->boolean_constants);
                /* Set by driver quirks in directx.c */
                max_constantsF -= gl_info->reserved_glsl_constants;

                if (max_constantsF < shader->limits->constant_float)
                {
                    static unsigned int once;

                    if (!once++)
                        ERR_(winediag)("The hardware does not support enough uniform components to run this shader,"
                                " it may not render correctly.\n");
                    else
                        WARN("The hardware does not support enough uniform components to run this shader.\n");
                }
            }
            else
            {
                max_constantsF = gl_info->limits.glsl_vs_float_constants;
            }
        }
        max_constantsF = min(shader->limits->constant_float, max_constantsF);
        shader_addline(buffer, "uniform vec4 %s_c[%u];\n", prefix, max_constantsF);
    }

    /* Always declare the full set of constants, the compiler can remove the
     * unused ones because d3d doesn't (yet) support indirect int and bool
     * constant addressing. This avoids problems if the app uses e.g. i0 and i9. */
    if (shader->limits->constant_int > 0 && reg_maps->integer_constants)
        shader_addline(buffer, "uniform ivec4 %s_i[%u];\n", prefix, shader->limits->constant_int);

    if (shader->limits->constant_bool > 0 && reg_maps->boolean_constants)
        shader_addline(buffer, "uniform bool %s_b[%u];\n", prefix, shader->limits->constant_bool);

    /* Declare immediate constant buffer */
    if (reg_maps->icb)
        shader_addline(buffer, "uniform vec4 %s_icb[%u];\n", prefix, reg_maps->icb->vec4_count);

    /* Declare constant buffers */
    /* WINESKIN: a compute shader drawn as a fragment shader takes the pixel shader's bindings
     * (glsl_cs_ps.h). */
    wined3d_gl_limits_get_uniform_block_range(&gl_info->limits,
            ctx_priv->cs_ps ? WINED3D_SHADER_TYPE_PIXEL : version->type, &uniform_block_base, &uniform_block_count);
    for (i = 0; i < min(uniform_block_count, WINED3D_MAX_CBS); ++i)
    {
        unsigned int length; /* WINESKIN */

        /* WINESKIN: see cb_uniforms_gl.c. */
        if ((length = shader_glsl_cb_uniform_length(ctx_priv, reg_maps, i)))
            shader_addline(buffer, "uniform uvec4 %s_cb%u[%u];\n", prefix, i, length);
        else
        if (reg_maps->cb_sizes[i])
        {
            shader_addline(buffer, "layout(std140");
            if (shader_glsl_use_layout_binding_qualifier(gl_info))
                shader_addline(buffer, ", binding = %u", uniform_block_base + i);
            shader_addline(buffer, ") uniform block_%s_cb%u { vec4 %s_cb%u[%u]; };\n",
                    prefix, i, prefix, i, reg_maps->cb_sizes[i]);
        }
    }

    /* Declare texture samplers */
    for (i = 0; i < reg_maps->sampler_map.count; ++i)
    {
        struct wined3d_shader_sampler_map_entry *entry;
        const char *sampler_type_prefix, *sampler_type;
        BOOL shadow_sampler;

        entry = &reg_maps->sampler_map.entries[i];

        if (entry->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
        {
            ERR("Invalid resource index %u.\n", entry->resource_idx);
            continue;
        }

        /* WINESKIN: a pair read as a constant (wined3d_shader_get_sampler_aliases()) has its value and size
         * in a uniform (shader_glsl_constant_view()). */
        if (version->type == WINED3D_SHADER_TYPE_PIXEL && i < WINED3D_MAX_SAMPLER_ALIASES
                && ps_args->sampler_alias[i] == 1 + WINED3D_SAMPLER_ALIAS_CONSTANT)
        {
            shader_addline(buffer, "uniform uvec4 %s_const%u[2];\n", prefix, entry->bind_idx);
            continue;
        }

        /* WINESKIN: a buffer view read from the merged buffer texture has where its words start there and
         * its size in a uniform (shader_glsl_merged_view()). */
        if (version->type == WINED3D_SHADER_TYPE_PIXEL && i < WINED3D_MAX_SAMPLER_ALIASES
                && ps_args->sampler_alias[i] == 1 + WINED3D_SAMPLER_ALIAS_MERGED)
        {
            shader_addline(buffer, "uniform uvec4 %s_mrgu%u;\n#define %s_mrg%u ivec4(%s_mrgu%u)\n",
                    prefix, entry->bind_idx, prefix, entry->bind_idx, prefix, entry->bind_idx);
            merged = true;
            continue;
        }

        /* WINESKIN: a sampler that shares another's texture unit is that
         * sampler (wined3d_shader_get_sampler_aliases). */
        if (version->type == WINED3D_SHADER_TYPE_PIXEL && i < WINED3D_MAX_SAMPLER_ALIASES
                && ps_args->sampler_alias[i] && ps_args->sampler_alias[i] - 1u != i)
        {
            shader_addline(buffer, "#define %s_sampler%u %s_sampler%u\n", prefix, entry->bind_idx, prefix,
                    reg_maps->sampler_map.entries[ps_args->sampler_alias[i] - 1u].bind_idx);
            continue;
        }

        switch (reg_maps->resource_info[entry->resource_idx].data_type)
        {
            case WINED3D_DATA_FLOAT:
            case WINED3D_DATA_UNORM:
            case WINED3D_DATA_SNORM:
                sampler_type_prefix = "";
                break;

            case WINED3D_DATA_INT:
                sampler_type_prefix = "i";
                break;

            case WINED3D_DATA_UINT:
                sampler_type_prefix = "u";
                break;

            default:
                sampler_type_prefix = "";
                ERR("Unhandled resource data type %#x.\n", reg_maps->resource_info[i].data_type);
                break;
        }

        shadow_sampler = shader_sampler_is_shadow(shader, ps_args, entry->resource_idx, entry->sampler_idx);
        resource_type = version->type == WINED3D_SHADER_TYPE_PIXEL
                ? pixelshader_get_resource_type(reg_maps, entry->resource_idx, ps_args->tex_types)
                : reg_maps->resource_info[entry->resource_idx].type;

        switch (resource_type)
        {
            case WINED3D_SHADER_RESOURCE_BUFFER:
                sampler_type = "samplerBuffer";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
                if (shadow_sampler)
                    sampler_type = "sampler1DShadow";
                else
                    sampler_type = "sampler1D";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
                if (shadow_sampler)
                    sampler_type = "sampler2DShadow";
                else
                    sampler_type = "sampler2D";
                /* WINESKIN: the sampler reads a texture's copy in an array (texture_pool_gl.c) */
                if (i < WINED3D_MAX_POOL_SAMPLERS && (shader_glsl_pool_mask(ctx_priv, version->type) & (1u << i)))
                {
                    sampler_type = "sampler2DArray";
                    shader_addline(buffer, "uniform vec4 %s_pool%u;\n", prefix, i);
                }
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
                if (shadow_sampler)
                    FIXME("Unsupported 3D shadow sampler.\n");
                sampler_type = "sampler3D";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_CUBE:
                if (shadow_sampler)
                    sampler_type = "samplerCubeShadow";
                else
                    sampler_type = "samplerCube";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
                if (shadow_sampler)
                    sampler_type = "sampler1DArrayShadow";
                else
                    sampler_type = "sampler1DArray";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
                if (shadow_sampler)
                    sampler_type = "sampler2DArrayShadow";
                else
                    sampler_type = "sampler2DArray";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY:
                if (shadow_sampler)
                    sampler_type = "samplerCubeArrayShadow";
                else
                    sampler_type = "samplerCubeArray";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2DMS:
                sampler_type = "sampler2DMS";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY:
                sampler_type = "sampler2DMSArray";
                break;

            default:
                sampler_type = "unsupported_sampler";
                FIXME("Unhandled resource type %#x.\n", resource_type);
                break;
        }

        if (shader_glsl_use_layout_binding_qualifier(gl_info))
            shader_glsl_append_sampler_binding_qualifier(buffer, &context_gl->c, version, entry->bind_idx);
        shader_addline(buffer, "uniform %s%s %s_sampler%u;\n",
                sampler_type_prefix, sampler_type, prefix, entry->bind_idx);
    }
    if (merged) /* WINESKIN: see shader_glsl_merged_view() */
        shader_addline(buffer, "uniform usamplerBuffer %s_merged;\n", prefix);

    /* WINESKIN: see shader_glsl_load_level_counts(). */
    if (version->major >= 4 && !gl_info->supported[ARB_TEXTURE_QUERY_LEVELS] && reg_maps->sampler_map.count)
        shader_addline(buffer, "uniform int %s_levels[%u];\n", prefix, (unsigned int)reg_maps->sampler_map.count);

    /* WINESKIN: see shader_glsl_generate_minmax_functions(). */
    for (i = 0; i < reg_maps->sampler_map.count && i < 32; ++i)
    {
        const struct wined3d_shader_sampler_map_entry *entry = &reg_maps->sampler_map.entries[i];

        if (shader_glsl_entry_minmax(ctx_priv, version, i))
            shader_glsl_generate_minmax_functions(buffer, prefix, entry->bind_idx,
                    reg_maps->resource_info[entry->resource_idx].type, gl_info->supported[ARB_TEXTURE_QUERY_LEVELS]);
    }

    /* WINESKIN: see shader_glsl_sample_pos(). */
    if (reg_maps->sample_pos)
    {
        static const int positions[][2] =
        {
            {0, 0},
            {4, 4}, {-4, -4},
            {-2, -6}, {6, -2}, {-6, 2}, {2, 6},
            {1, -3}, {-1, 3}, {5, 1}, {-3, -5}, {-5, 5}, {-7, -1}, {3, 7}, {7, -7},
            {1, 1}, {-1, -3}, {-3, 2}, {4, -1}, {-5, -2}, {2, 5}, {5, 3}, {3, -5},
            {-2, 6}, {0, -7}, {-4, -6}, {-6, 4}, {-8, 0}, {7, -4}, {6, 7}, {-7, -8},
        };

        shader_addline(buffer, "const vec2 %s_sample_positions[%u] = vec2[%u](", prefix,
                (unsigned int)ARRAY_SIZE(positions), (unsigned int)ARRAY_SIZE(positions));
        for (i = 0; i < ARRAY_SIZE(positions); ++i)
            shader_addline(buffer, "%svec2(%d.0, %d.0) / 16.0", i ? ", " : "", positions[i][0], positions[i][1]);
        shader_addline(buffer, ");\n");
        shader_addline(buffer, "int sample_pos_index(int count, int index)\n{\n"
                "    return index >= 0 && index < count && count <= 16 ? count + index - 1 : 0;\n}\n");
    }

    /* Declare images */
    /* WINESKIN: a compute shader drawn as a fragment shader declares no images: its stores go to fragment
     * outputs (glsl_cs_ps.h). */
    for (i = 0; i < ARRAY_SIZE(reg_maps->uav_resource_info) && !ctx_priv->cs_ps; ++i)
    {
        const char *image_type_prefix, *image_type, *read_format;

        if (!reg_maps->uav_resource_info[i].type)
            continue;

        switch (reg_maps->uav_resource_info[i].data_type)
        {
            case WINED3D_DATA_FLOAT:
            case WINED3D_DATA_UNORM:
            case WINED3D_DATA_SNORM:
                image_type_prefix = "";
                read_format = "r32f";
                break;

            case WINED3D_DATA_INT:
                image_type_prefix = "i";
                read_format = "r32i";
                break;

            case WINED3D_DATA_UINT:
                image_type_prefix = "u";
                read_format = "r32ui";
                break;

            default:
                image_type_prefix = "";
                read_format = "";
                ERR("Unhandled resource data type %#x.\n", reg_maps->uav_resource_info[i].data_type);
                break;
        }

        switch (reg_maps->uav_resource_info[i].type)
        {
            case WINED3D_SHADER_RESOURCE_BUFFER:
                image_type = "imageBuffer";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
                image_type = "image1D";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
                image_type = "image2D";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
                image_type = "image3D";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
                image_type = "image1DArray";
                break;

            case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
                image_type = "image2DArray";
                break;

            default:
                image_type = "unsupported_image";
                FIXME("Unhandled resource type %#x.\n", reg_maps->uav_resource_info[i].type);
                break;
        }

        /* WINESKIN: see shader_glsl_declare_image_emulation(). */
        if (!gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
        {
            shader_glsl_declare_image_emulation(buffer, gl_info, reg_maps, i, prefix);
            continue;
        }

        if (shader_glsl_use_layout_binding_qualifier(gl_info))
            shader_addline(buffer, "layout(binding = %u)\n", i);
        if (reg_maps->uav_read_mask & ((uint64_t)1 << i))
            shader_addline(buffer, "layout(%s) uniform %s%s %s_image%u;\n",
                    read_format, image_type_prefix, image_type, prefix, i);
        else
            shader_addline(buffer, "writeonly uniform %s%s %s_image%u;\n",
                    image_type_prefix, image_type, prefix, i);

        if (reg_maps->uav_counter_mask & ((uint64_t)1 << i))
            shader_addline(buffer, "layout(binding = %u) uniform atomic_uint %s_counter%u;\n",
                    i, prefix, i);
    }

    /* Declare address variables */
    map = reg_maps->address;
    while (map)
    {
        i = wined3d_bit_scan(&map);
        shader_addline(buffer, "ivec4 A%u;\n", i);
    }

    /* Declare output register temporaries */
    if (shader->limits->packed_output)
        shader_addline(buffer, "vec4 %s_out[%u];\n", prefix, shader->limits->packed_output);

    /* Declare temporary variables */
    if (reg_maps->temporary_count)
    {
        /* WINESKIN: typed temporaries, see shader_glsl_temp_data_type() */
        bool typed = reg_maps->temp_types && !ctx_priv->cl_key;

        for (i = 0; i < reg_maps->temporary_count; ++i)
            shader_addline(buffer, "%svec4 R%u;\n", !typed ? "" : reg_maps->temp_types[i] == WINED3D_DATA_INT ? "i"
                    : reg_maps->temp_types[i] == WINED3D_DATA_UINT ? "u" : "", i);
        if (typed)
            shader_addline(buffer, "ivec4 itmp0, itmp1;\nuvec4 utmp0, utmp1;\nvec4 tmp_fixup;\n");
    }
    else if (version->major < 4)
    {
        map = reg_maps->temporary;
        while (map)
        {
            i = wined3d_bit_scan(&map);
            shader_addline(buffer, "vec4 R%u;\n", i);
        }
    }

    /* Declare indexable temporary variables */
    LIST_FOR_EACH_ENTRY(idx_temp_reg, &reg_maps->indexable_temps, struct wined3d_shader_indexable_temp, entry)
    {
        if (idx_temp_reg->component_count != 4)
            FIXME("Ignoring component count %u.\n", idx_temp_reg->component_count);
        shader_addline(buffer, "vec4 X%u[%u];\n", idx_temp_reg->register_idx, idx_temp_reg->register_size);
    }

    /* Declare loop registers aLx */
    if (version->major < 4)
    {
        for (i = 0; i < reg_maps->loop_depth; ++i)
        {
            shader_addline(buffer, "int aL%u;\n", i);
            shader_addline(buffer, "int tmpInt%u;\n", i);
        }
    }

    /* Temporary variables for matrix operations */
    shader_addline(buffer, "vec4 tmp0;\n");
    shader_addline(buffer, "vec4 tmp1;\n");
    if (gl_info->supported[ARB_GPU_SHADER5])
        shader_addline(buffer, "precise vec4 tmp_precise[2];\n");
    else
        shader_addline(buffer, "/* precise */ vec4 tmp_precise[2];\n");

    if (!shader->load_local_constsF)
    {
        LIST_FOR_EACH_ENTRY(lconst, &shader->constantsF, struct wined3d_shader_lconst, entry)
        {
            shader_addline(buffer, "const vec4 %s_lc%u = ", prefix, lconst->idx);
            shader_glsl_append_imm_vec(buffer, (const float *)lconst->value, ARRAY_SIZE(lconst->value), gl_info);
            shader_addline(buffer, ";\n");
        }
    }
}

/* Prototypes */
static void shader_glsl_add_src_param_ext(const struct wined3d_shader_context *ctx,
        const struct wined3d_shader_src_param *wined3d_src, DWORD mask, struct glsl_src_param *glsl_src,
        enum wined3d_data_type data_type);

/** Used for opcode modifiers - They multiply the result by the specified amount */
static const char * const shift_glsl_tab[] = {
    "",           /*  0 (none) */
    "2.0 * ",     /*  1 (x2)   */
    "4.0 * ",     /*  2 (x4)   */
    "8.0 * ",     /*  3 (x8)   */
    "16.0 * ",    /*  4 (x16)  */
    "32.0 * ",    /*  5 (x32)  */
    "",           /*  6 (x64)  */
    "",           /*  7 (x128) */
    "",           /*  8 (d256) */
    "",           /*  9 (d128) */
    "",           /* 10 (d64)  */
    "",           /* 11 (d32)  */
    "0.0625 * ",  /* 12 (d16)  */
    "0.125 * ",   /* 13 (d8)   */
    "0.25 * ",    /* 14 (d4)   */
    "0.5 * "      /* 15 (d2)   */
};

/* Generate a GLSL parameter that does the input modifier computation and return the input register/mask to use */
static void shader_glsl_gen_modifier(enum wined3d_shader_src_modifier src_modifier,
        const char *in_reg, const char *in_regswizzle, char *out_str)
{
    switch (src_modifier)
    {
    case WINED3DSPSM_DZ: /* Need to handle this in the instructions itself (texld & texcrd). */
    case WINED3DSPSM_DW:
    case WINED3DSPSM_NONE:
        sprintf(out_str, "%s%s", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_NEG:
        sprintf(out_str, "-%s%s", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_NOT:
        sprintf(out_str, "!%s%s", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_BIAS:
        sprintf(out_str, "(%s%s - vec4(0.5)%s)", in_reg, in_regswizzle, in_regswizzle);
        break;
    case WINED3DSPSM_BIASNEG:
        sprintf(out_str, "-(%s%s - vec4(0.5)%s)", in_reg, in_regswizzle, in_regswizzle);
        break;
    case WINED3DSPSM_SIGN:
        sprintf(out_str, "(2.0 * (%s%s - 0.5))", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_SIGNNEG:
        sprintf(out_str, "-(2.0 * (%s%s - 0.5))", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_COMP:
        sprintf(out_str, "(1.0 - %s%s)", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_X2:
        sprintf(out_str, "(2.0 * %s%s)", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_X2NEG:
        sprintf(out_str, "-(2.0 * %s%s)", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_ABS:
        sprintf(out_str, "abs(%s%s)", in_reg, in_regswizzle);
        break;
    case WINED3DSPSM_ABSNEG:
        sprintf(out_str, "-abs(%s%s)", in_reg, in_regswizzle);
        break;
    default:
        FIXME("Unhandled modifier %u\n", src_modifier);
        sprintf(out_str, "%s%s", in_reg, in_regswizzle);
    }
}

static void shader_glsl_fixup_scalar_register_variable(struct wined3d_string_buffer *register_name,
        const char *glsl_variable, const struct wined3d_gl_info *gl_info)
{
    /* The ARB_shading_language_420pack extension allows swizzle operations on
     * scalars. */
    if (gl_info->supported[ARB_SHADING_LANGUAGE_420PACK])
        string_buffer_sprintf(register_name, "%s", glsl_variable);
    else
        string_buffer_sprintf(register_name, "ivec2(%s, 0)", glsl_variable);
}

/** Writes the GLSL variable name that corresponds to the register that the
 * DX opcode parameter is trying to access */
/* WINESKIN: 10.9's GLSL compiler folds a constant whose bits are a NaN into a float variable as a
 * canonical NaN, so integer and float immediates with such bits (-1 and every small negative
 * integer among them) reached registers changed. An immediate with such bits gets
 * wined3d_nan_guard (an unset uniform: 0) added, which the compiler can't fold. */
static bool shader_glsl_imm_has_nan_bits(const struct wined3d_shader_register *reg,
        const struct wined3d_shader_version *version, const struct shader_glsl_ctx_priv *priv)
{
    unsigned int i, count = reg->immconst_type == WINED3D_IMMCONST_SCALAR ? 1 : 4;

    /* OpenCL kernels (glsl_cl.h) have no such uniform. */
    if (version->major < 4 || priv->cl_key)
        return false;
    /* The compiler would fold the instruction to a constant of its own: see shader_glsl_computes_constant(). */
    if (priv->constant_ins)
        return true;
    for (i = 0; i < count; ++i)
    {
        if ((reg->u.immconst_data[i] & 0x7f800000) == 0x7f800000 && (reg->u.immconst_data[i] & 0x007fffff))
            return true;
    }
    return false;
}

/* WINESKIN: true for an instruction that computes an integer or a mask from immediates alone ("ineg r0.x, l(15)",
 * "ilt r0.x, l(1), l(2)"): the compiler folds it to one constant, and that constant's bits can be a NaN's where no
 * operand's are (-15, a comparison's 0xffffffff), which a float variable then gets as a canonical NaN
 * (shader_glsl_imm_has_nan_bits()). Bytecode a compiler optimised has no such instruction; bytecode translated from
 * another form has (vkd3d-shader's SPIR-V source writes "x - 15" as a negation and a sum). */
static bool shader_glsl_computes_constant(const struct wined3d_shader_instruction *ins)
{
    unsigned int i;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_INEG: case WINED3DSIH_NOT:
        case WINED3DSIH_IADD: case WINED3DSIH_IMUL: case WINED3DSIH_UMUL:
        case WINED3DSIH_AND: case WINED3DSIH_OR: case WINED3DSIH_XOR:
        case WINED3DSIH_ISHL: case WINED3DSIH_ISHR: case WINED3DSIH_USHR:
        case WINED3DSIH_IMAX: case WINED3DSIH_IMIN: case WINED3DSIH_UMAX: case WINED3DSIH_UMIN:
        case WINED3DSIH_IEQ: case WINED3DSIH_INE: case WINED3DSIH_IGE: case WINED3DSIH_ILT:
        case WINED3DSIH_UGE: case WINED3DSIH_ULT:
        case WINED3DSIH_EQ: case WINED3DSIH_NE: case WINED3DSIH_GE: case WINED3DSIH_LT:
        case WINED3DSIH_FTOI: case WINED3DSIH_FTOU:
            break;
        default:
            return false;
    }
    if (!ins->src_count)
        return false;
    for (i = 0; i < ins->src_count; ++i)
    {
        if (ins->src[i].reg.type != WINED3DSPR_IMMCONST)
            return false;
    }
    return true;
}

/* WINESKIN: 10.9's GLSL compiler passes float constants to the assembler as decimals of eight significant
 * digits, and some floats need nine: 0x42f9fffe (124.999985) becomes 124.99998, which is 0x42f9fffd. A float
 * immediate that eight digits don't give back gets wined3d_nan_guard added, as one with NaN bits does. A
 * constant written with up to eight digits never needs it. */
static bool shader_glsl_imm_float_changes(const struct wined3d_shader_register *reg,
        const struct wined3d_shader_version *version, const struct shader_glsl_ctx_priv *priv)
{
    unsigned int i, count = reg->immconst_type == WINED3D_IMMCONST_SCALAR ? 1 : 4;
    float value, read;
    char str[32];

    if (shader_glsl_imm_has_nan_bits(reg, version, priv))
        return true;
    if (version->major < 4 || priv->cl_key)
        return false;
    for (i = 0; i < count; ++i)
    {
        if ((reg->u.immconst_data[i] & 0x7f800000) == 0x7f800000 || !(reg->u.immconst_data[i] & 0x7f800000))
            continue;
        memcpy(&value, &reg->u.immconst_data[i], sizeof(value));
        snprintf(str, sizeof(str), "%.8g", value);
        read = strtof(str, NULL);
        if (memcmp(&read, &value, sizeof(read)))
            return true;
    }
    return false;
}

/* WINESKIN: the number of elements of the indexable temporary x<idx> when an OpenCL kernel keeps them in variables
 * of their own, X<idx>_<element>, and 0 when it keeps them in an array. OpenCL puts a private array in memory, where
 * each access costs about as much as 100 arithmetic instructions: a kernel that copies a vector to an array in a loop,
 * to pick a component by index, took 5.5 times as long with it (~/WineskinTests/twostep). An element read by a
 * computed index is selected from the variables (shader_cl_declare_split_array()). Arrays written by a computed index
 * and arrays that would take more than half of a thread's 63 registers stay in memory. */
static unsigned int shader_cl_split_array(const struct wined3d_shader_reg_maps *reg_maps, unsigned int idx)
{
    const struct wined3d_shader_indexable_temp *temp;

    LIST_FOR_EACH_ENTRY(temp, &reg_maps->indexable_temps, struct wined3d_shader_indexable_temp, entry)
    {
        if (temp->register_idx == idx)
            return temp->indexed_writes || temp->register_size > 32
                    || temp->register_size * wined3d_popcount(temp->written_mask) > 32 ? 0 : temp->register_size;
    }
    return 0;
}

static void shader_glsl_get_register_name(const struct wined3d_shader_register *reg,
        enum wined3d_data_type data_type, struct wined3d_string_buffer *register_name,
        BOOL *is_swizzled, const struct wined3d_shader_context *ctx)
{
    /* oPos, oFog and oPts in D3D */
    static const char * const hwrastout_reg_names[] = {"vs_out[10]", "vs_out[11].x", "vs_out[11].y"};

    const struct wined3d_shader *shader = ctx->shader;
    const struct wined3d_shader_reg_maps *reg_maps = ctx->reg_maps;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    const struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    const char *prefix = shader_glsl_get_prefix(version->type);
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct glsl_src_param rel_param0, rel_param1;
    unsigned int length; /* WINESKIN */

    if (reg->idx[0].offset != ~0u && reg->idx[0].rel_addr)
        shader_glsl_add_src_param_ext(ctx, reg->idx[0].rel_addr, WINED3DSP_WRITEMASK_0,
                &rel_param0, reg->idx[0].rel_addr->reg.data_type);
    if (reg->idx[1].offset != ~0u && reg->idx[1].rel_addr)
        shader_glsl_add_src_param_ext(ctx, reg->idx[1].rel_addr, WINED3DSP_WRITEMASK_0,
                &rel_param1, reg->idx[1].rel_addr->reg.data_type);
    if (is_swizzled)
        *is_swizzled = FALSE;

    switch (reg->type)
    {
        case WINED3DSPR_TEMP:
            string_buffer_sprintf(register_name, "R%u", reg->idx[0].offset);
            break;

        case WINED3DSPR_INPUT:
        case WINED3DSPR_INCONTROLPOINT:
            if (version->type == WINED3D_SHADER_TYPE_VERTEX)
            {
                if (reg->idx[0].rel_addr)
                    FIXME("VS3 input registers relative addressing.\n");
                if (is_swizzled && priv->cur_vs_args->swizzle_map & (1u << reg->idx[0].offset))
                    *is_swizzled = TRUE;
                if (reg->idx[0].rel_addr)
                {
                    string_buffer_sprintf(register_name, "%s_in[%s + %u]",
                            prefix, rel_param0.param_str, reg->idx[0].offset);
                }
                else
                {
                    string_buffer_sprintf(register_name, "%s_in%u", prefix, reg->idx[0].offset);
                }
                break;
            }

            /* WINESKIN: see shader_glsl_generate_domain_shader() */
            if (version->type == WINED3D_SHADER_TYPE_DOMAIN && (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS))
            {
                if (reg->idx[1].rel_addr)
                {
                    if (reg->idx[0].rel_addr)
                        string_buffer_sprintf(register_name, "hs_ds_in_reg(%s + %u, %s + %u)",
                                rel_param0.param_str, reg->idx[0].offset,
                                rel_param1.param_str, reg->idx[1].offset);
                    else
                        string_buffer_sprintf(register_name, "hs_ds_in_reg(%u, %s + %u)",
                                reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
                }
                else if (reg->idx[0].rel_addr)
                    string_buffer_sprintf(register_name, "hs_ds_reg%u[%s + %u]", reg->idx[1].offset,
                            rel_param0.param_str, reg->idx[0].offset);
                else
                    string_buffer_sprintf(register_name, "hs_ds_reg%u[%u]", reg->idx[1].offset,
                            reg->idx[0].offset);
                break;
            }
            /* WINESKIN: see shader_glsl_generate_hull_shader() */
            if (version->type == WINED3D_SHADER_TYPE_HULL && reg->idx[1].rel_addr
                    && (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS))
            {
                if (reg->idx[0].rel_addr)
                    string_buffer_sprintf(register_name, "hs_in_reg(%s + %u, %s + %u)",
                            rel_param0.param_str, reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
                else
                    string_buffer_sprintf(register_name, "hs_in_reg(%u, %s + %u)",
                            reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
                break;
            }
            if (version->type == WINED3D_SHADER_TYPE_HULL
                    || version->type == WINED3D_SHADER_TYPE_DOMAIN
                    || version->type == WINED3D_SHADER_TYPE_GEOMETRY)
            {
                if (reg->idx[0].rel_addr)
                {
                    if (reg->idx[1].rel_addr)
                        string_buffer_sprintf(register_name, "shader_in[%s + %u].reg[%s + %u]",
                                rel_param0.param_str, reg->idx[0].offset,
                                rel_param1.param_str, reg->idx[1].offset);
                    else
                        string_buffer_sprintf(register_name, "shader_in[%s + %u].reg[%u]",
                                rel_param0.param_str, reg->idx[0].offset,
                                reg->idx[1].offset);
                }
                else if (reg->idx[1].rel_addr)
                    string_buffer_sprintf(register_name, "shader_in[%u].reg[%s + %u]", reg->idx[0].offset,
                            rel_param1.param_str, reg->idx[1].offset);
                else
                    string_buffer_sprintf(register_name, "shader_in[%u].reg[%u]",
                            reg->idx[0].offset, reg->idx[1].offset);
                break;
            }

            /* pixel shaders >= 3.0 */
            if (version->major >= 3)
            {
                unsigned int idx = shader->u.ps.input_reg_map[reg->idx[0].offset];
                unsigned int in_count = vec4_varyings(version->major, gl_info);

                if (reg->idx[0].rel_addr)
                {
                    /* Removing a + 0 would be an obvious optimization, but
                     * OS X doesn't see the NOP operation there. */
                    if (idx)
                    {
                        if (needs_legacy_glsl_syntax(gl_info)
                                && shader->u.ps.declared_in_count > in_count)
                        {
                            string_buffer_sprintf(register_name,
                                    "((%s + %u) > %u ? (%s + %u) > %u ? gl_SecondaryColor : gl_Color : %s_in[%s + %u])",
                                    rel_param0.param_str, idx, in_count - 1, rel_param0.param_str, idx, in_count,
                                    prefix, rel_param0.param_str, idx);
                        }
                        else
                        {
                            string_buffer_sprintf(register_name, "%s_in[%s + %u]", prefix, rel_param0.param_str, idx);
                        }
                    }
                    else
                    {
                        if (needs_legacy_glsl_syntax(gl_info)
                                && shader->u.ps.declared_in_count > in_count)
                        {
                            string_buffer_sprintf(register_name,
                                    "((%s) > %u ? (%s) > %u ? gl_SecondaryColor : gl_Color : %s_in[%s])",
                                    rel_param0.param_str, in_count - 1, rel_param0.param_str, in_count,
                                    prefix, rel_param0.param_str);
                        }
                        else
                        {
                            string_buffer_sprintf(register_name, "%s_in[%s]", prefix, rel_param0.param_str);
                        }
                    }
                }
                else
                {
                    if (idx == in_count)
                        string_buffer_sprintf(register_name, "gl_Color");
                    else if (idx == in_count + 1)
                        string_buffer_sprintf(register_name, "gl_SecondaryColor");
                    else
                        string_buffer_sprintf(register_name, "%s_in[%u]", prefix, idx);
                }
            }
            else
            {
                if (!reg->idx[0].offset)
                    string_buffer_sprintf(register_name, "ffp_varying_diffuse");
                else
                    string_buffer_sprintf(register_name, "ffp_varying_specular");
                break;
            }
            break;

        case WINED3DSPR_CONST:
            {
                /* Relative addressing */
                if (reg->idx[0].rel_addr)
                {
                    if (wined3d_settings.check_float_constants)
                        string_buffer_sprintf(register_name,
                                "(%s + %u >= 0 && %s + %u < %u ? %s_c[%s + %u] : vec4(0.0))",
                                rel_param0.param_str, reg->idx[0].offset,
                                rel_param0.param_str, reg->idx[0].offset, shader->limits->constant_float,
                                prefix, rel_param0.param_str, reg->idx[0].offset);
                    else if (reg->idx[0].offset)
                        string_buffer_sprintf(register_name, "%s_c[%s + %u]",
                                prefix, rel_param0.param_str, reg->idx[0].offset);
                    else
                        string_buffer_sprintf(register_name, "%s_c[%s]", prefix, rel_param0.param_str);
                }
                else
                {
                    if (shader_constant_is_local(shader, reg->idx[0].offset) && priv->sum_constant) /* WINESKIN */
                        shader_glsl_append_sum_constant(register_name, ctx->reg_maps, priv->sum_constant);
                    else if (shader_constant_is_local(shader, reg->idx[0].offset))
                        string_buffer_sprintf(register_name, "%s_lc%u", prefix, reg->idx[0].offset);
                    else
                        string_buffer_sprintf(register_name, "%s_c[%u]", prefix, reg->idx[0].offset);
                }
            }
            break;

        case WINED3DSPR_CONSTINT:
            string_buffer_sprintf(register_name, "%s_i[%u]", prefix, reg->idx[0].offset);
            break;

        case WINED3DSPR_CONSTBOOL:
            string_buffer_sprintf(register_name, "%s_b[%u]", prefix, reg->idx[0].offset);
            break;

        case WINED3DSPR_TEXTURE: /* case WINED3DSPR_ADDR: */
            if (version->type == WINED3D_SHADER_TYPE_PIXEL)
                string_buffer_sprintf(register_name, "T%u", reg->idx[0].offset);
            else
                string_buffer_sprintf(register_name, "A%u", reg->idx[0].offset);
            break;

        case WINED3DSPR_LOOP:
            string_buffer_sprintf(register_name, "aL%u", ctx->state->current_loop_reg - 1);
            break;

        case WINED3DSPR_SAMPLER:
            string_buffer_sprintf(register_name, "%s_sampler%u", prefix, reg->idx[0].offset);
            break;

        case WINED3DSPR_COLOROUT:
            if (reg->idx[0].offset >= gl_info->limits.buffers)
                WARN("Write to render target %u, only %d supported.\n",
                        reg->idx[0].offset, gl_info->limits.buffers);

            string_buffer_sprintf(register_name, "%s[%u]", get_fragment_output(gl_info), reg->idx[0].offset);
            break;

        case WINED3DSPR_RASTOUT:
            string_buffer_sprintf(register_name, "%s", hwrastout_reg_names[reg->idx[0].offset]);
            break;

        case WINED3DSPR_DEPTHOUT:
        case WINED3DSPR_DEPTHOUTGE:
        case WINED3DSPR_DEPTHOUTLE:
            string_buffer_sprintf(register_name, "gl_FragDepth");
            break;

        case WINED3DSPR_ATTROUT:
            if (!reg->idx[0].offset)
                string_buffer_sprintf(register_name, "%s_out[8]", prefix);
            else
                string_buffer_sprintf(register_name, "%s_out[9]", prefix);
            break;

        case WINED3DSPR_TEXCRDOUT:
            /* WINESKIN: see shader_glsl_generate_hull_shader(); hull shaders write such outputs only. */
            if (version->type == WINED3D_SHADER_TYPE_HULL && reg->idx[0].rel_addr
                    && (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS))
            {
                struct shader_glsl_ctx_priv *hs_priv = (struct shader_glsl_ctx_priv *)priv;

                snprintf(hs_priv->hs_dyn_index, sizeof(hs_priv->hs_dyn_index), "%s + %u",
                        rel_param0.param_str, reg->idx[0].offset);
                hs_priv->hs_dyn_pending = true;
                string_buffer_sprintf(register_name, "hs_dyn");
                break;
            }
            /* Vertex shaders >= 3.0: WINED3DSPR_OUTPUT */
            if (reg->idx[0].rel_addr)
                string_buffer_sprintf(register_name, "%s_out[%s + %u]",
                        prefix, rel_param0.param_str, reg->idx[0].offset);
            else
                string_buffer_sprintf(register_name, "%s_out[%u]", prefix, reg->idx[0].offset);
            break;

        case WINED3DSPR_MISCTYPE:
            if (!reg->idx[0].offset)
            {
                /* vPos */
                string_buffer_sprintf(register_name, "vpos");
            }
            else if (reg->idx[0].offset == 1)
            {
                /* Note that gl_FrontFacing is a bool, while vFace is
                 * a float for which the sign determines front/back */
                string_buffer_sprintf(register_name, "(gl_FrontFacing ? 1.0 : -1.0)");
            }
            else
            {
                FIXME("Unhandled misctype register %u.\n", reg->idx[0].offset);
                string_buffer_sprintf(register_name, "unrecognized_register");
            }
            break;

        case WINED3DSPR_IMMCONST:
            switch (reg->immconst_type)
            {
                case WINED3D_IMMCONST_SCALAR:
                    switch (data_type)
                    {
                        case WINED3D_DATA_UNORM:
                        case WINED3D_DATA_SNORM:
                        case WINED3D_DATA_FLOAT:
                            /* WINESKIN: see shader_glsl_imm_float_changes() */
                            if (shader_glsl_imm_float_changes(reg, version, priv))
                            {
                                string_buffer_sprintf(register_name, "intBitsToFloat(%#x + wined3d_nan_guard)",
                                        reg->u.immconst_data[0]);
                                break;
                            }
                            if (priv->sum_constant) /* WINESKIN */
                            {
                                shader_glsl_append_sum_constant(register_name, ctx->reg_maps, priv->sum_constant);
                                break;
                            }
                            string_buffer_clear(register_name);
                            shader_glsl_append_imm_vec(register_name, (const float *)reg->u.immconst_data, 1, gl_info);
                            break;
                        case WINED3D_DATA_INT:
                            /* WINESKIN: see shader_glsl_imm_has_nan_bits() */
                            if (shader_glsl_imm_has_nan_bits(reg, version, priv))
                            {
                                string_buffer_sprintf(register_name, "(%#x + wined3d_nan_guard)", reg->u.immconst_data[0]);
                                break;
                            }
                            /* WINESKIN: in OpenCL C a literal that doesn't fit an int is unsigned, where GLSL has an
                             * int of those bits: "max(i, 0xffffff80)" is ambiguous and "i < 0xffffff80" unsigned. */
                            if (priv->cl_key && (int)reg->u.immconst_data[0] < 0)
                            {
                                string_buffer_sprintf(register_name, "((int)%#xu)", reg->u.immconst_data[0]);
                                break;
                            }
                            string_buffer_sprintf(register_name, "%#x", reg->u.immconst_data[0]);
                            break;
                        case WINED3D_DATA_RESOURCE:
                        case WINED3D_DATA_SAMPLER:
                        case WINED3D_DATA_UINT:
                            /* WINESKIN: see shader_glsl_imm_has_nan_bits() */
                            if (shader_glsl_imm_has_nan_bits(reg, version, priv))
                            {
                                string_buffer_sprintf(register_name, "(%#xu + uint(wined3d_nan_guard))",
                                        reg->u.immconst_data[0]);
                                break;
                            }
                            string_buffer_sprintf(register_name, "%#xu", reg->u.immconst_data[0]);
                            break;
                        default:
                            string_buffer_sprintf(register_name, "<unhandled data type %#x>", data_type);
                            break;
                    }
                    break;

                case WINED3D_IMMCONST_VEC4:
                    switch (data_type)
                    {
                        case WINED3D_DATA_UNORM:
                        case WINED3D_DATA_SNORM:
                        case WINED3D_DATA_FLOAT:
                            /* WINESKIN: see shader_glsl_imm_float_changes() */
                            if (shader_glsl_imm_float_changes(reg, version, priv))
                            {
                                string_buffer_sprintf(register_name,
                                        "intBitsToFloat(ivec4(%#x, %#x, %#x, %#x) + wined3d_nan_guard)",
                                        reg->u.immconst_data[0], reg->u.immconst_data[1],
                                        reg->u.immconst_data[2], reg->u.immconst_data[3]);
                                break;
                            }
                            if (priv->sum_constant) /* WINESKIN */
                            {
                                shader_glsl_append_sum_constant(register_name, ctx->reg_maps, priv->sum_constant);
                                break;
                            }
                            string_buffer_clear(register_name);
                            shader_glsl_append_imm_vec(register_name, (const float *)reg->u.immconst_data, 4, gl_info);
                            break;
                        case WINED3D_DATA_INT:
                            /* WINESKIN: see shader_glsl_imm_has_nan_bits() */
                            if (shader_glsl_imm_has_nan_bits(reg, version, priv))
                            {
                                string_buffer_sprintf(register_name, "(ivec4(%#x, %#x, %#x, %#x) + wined3d_nan_guard)",
                                        reg->u.immconst_data[0], reg->u.immconst_data[1],
                                        reg->u.immconst_data[2], reg->u.immconst_data[3]);
                                break;
                            }
                            string_buffer_sprintf(register_name, "ivec4(%#x, %#x, %#x, %#x)",
                                    reg->u.immconst_data[0], reg->u.immconst_data[1],
                                    reg->u.immconst_data[2], reg->u.immconst_data[3]);
                            break;
                        case WINED3D_DATA_RESOURCE:
                        case WINED3D_DATA_SAMPLER:
                        case WINED3D_DATA_UINT:
                            /* WINESKIN: see shader_glsl_imm_has_nan_bits() */
                            if (shader_glsl_imm_has_nan_bits(reg, version, priv))
                            {
                                string_buffer_sprintf(register_name,
                                        "(uvec4(%#xu, %#xu, %#xu, %#xu) + uint(wined3d_nan_guard))",
                                        reg->u.immconst_data[0], reg->u.immconst_data[1],
                                        reg->u.immconst_data[2], reg->u.immconst_data[3]);
                                break;
                            }
                            string_buffer_sprintf(register_name, "uvec4(%#xu, %#xu, %#xu, %#xu)",
                                    reg->u.immconst_data[0], reg->u.immconst_data[1],
                                    reg->u.immconst_data[2], reg->u.immconst_data[3]);
                            break;
                        default:
                            string_buffer_sprintf(register_name, "<unhandled data type %#x>", data_type);
                            break;
                    }
                    break;

                default:
                    FIXME("Unhandled immconst type %#x\n", reg->immconst_type);
                    string_buffer_sprintf(register_name, "<unhandled_immconst_type %#x>", reg->immconst_type);
            }
            break;

        case WINED3DSPR_CONSTBUFFER:
            /* WINESKIN: an unsigned uniform array keeps the bits; see cb_uniforms_gl.c. */
            if ((length = shader_glsl_cb_uniform_length(priv, reg_maps, reg->idx[0].offset)))
            {
                /* past the array is past the range bound, which reads zero */
                if (reg->idx[1].rel_addr)
                    string_buffer_sprintf(register_name,
                            "uintBitsToFloat(uint(%s + %u) < %uu ? %s_cb%u[%s + %u] : uvec4(0u))",
                            rel_param1.param_str, reg->idx[1].offset, length,
                            prefix, reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
                else
                string_buffer_sprintf(register_name, "uintBitsToFloat(%s_cb%u[%u])",
                        prefix, reg->idx[0].offset, reg->idx[1].offset);
                break;
            }
            if (reg->idx[1].rel_addr)
                string_buffer_sprintf(register_name, "%s_cb%u[%s + %u]",
                        prefix, reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
            else
                string_buffer_sprintf(register_name, "%s_cb%u[%u]", prefix, reg->idx[0].offset, reg->idx[1].offset);
            break;

        case WINED3DSPR_IMMCONSTBUFFER:
            if (reg->idx[0].rel_addr)
                string_buffer_sprintf(register_name, "%s_icb[%s + %u]",
                        prefix, rel_param0.param_str, reg->idx[0].offset);
            else
                string_buffer_sprintf(register_name, "%s_icb[%u]", prefix, reg->idx[0].offset);
            break;

        case WINED3DSPR_PRIMID:
            if (version->type == WINED3D_SHADER_TYPE_GEOMETRY)
                string_buffer_sprintf(register_name, "gl_PrimitiveIDIn");
            else
                string_buffer_sprintf(register_name, "gl_PrimitiveID");
            break;

        case WINED3DSPR_IDXTEMP:
            if (priv->cl_key && (length = shader_cl_split_array(reg_maps, reg->idx[0].offset))) /* WINESKIN */
            {
                if (reg->idx[1].rel_addr)
                    string_buffer_sprintf(register_name, "X%u_AT(%s + %u)",
                            reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
                else
                    string_buffer_sprintf(register_name, "X%u_%u",
                            reg->idx[0].offset, min(reg->idx[1].offset, length - 1));
                break;
            }
            if (reg->idx[1].rel_addr)
                string_buffer_sprintf(register_name, "X%u[%s + %u]",
                        reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
            else
                string_buffer_sprintf(register_name, "X%u[%u]", reg->idx[0].offset, reg->idx[1].offset);
            break;

        case WINED3DSPR_LOCALTHREADINDEX:
            /* WINESKIN: see glsl_cs_ps.h. */
            shader_glsl_fixup_scalar_register_variable(register_name,
                    priv->cs_ps ? "cs_ps_local_index" : "int(gl_LocalInvocationIndex)", gl_info);
            break;

        /* WINESKIN: vOutputControlPointID and vGSInstanceID are scalar registers (shader_is_scalar()),
         * read without a swizzle, so they are the variable itself, not the ivec2() that takes one without
         * ARB_shading_language_420pack (macOS); "R0.x = intBitsToFloat(ivec2(gl_InvocationID, 0))"
         * and "float(uint(ivec2(gl_InvocationID, 0)).x)" do not compile. */
        case WINED3DSPR_GSINSTID: /* WINESKIN */
        case WINED3DSPR_OUTPOINTID: /* WINESKIN */
            string_buffer_sprintf(register_name, "gl_InvocationID"); /* WINESKIN */
            break; /* WINESKIN */

        /* WINESKIN: the IDs of a compute shader drawn as a fragment shader, see glsl_cs_ps.h. */
        case WINED3DSPR_THREADID:
            string_buffer_sprintf(register_name, priv->cs_ps ? "cs_ps_id" : "ivec3(gl_GlobalInvocationID)");
            break;

        case WINED3DSPR_THREADGROUPID:
            string_buffer_sprintf(register_name, priv->cs_ps ? "(cs_ps_id / cs_ps_group)" : "ivec3(gl_WorkGroupID)");
            break;

        case WINED3DSPR_LOCALTHREADID:
            string_buffer_sprintf(register_name, priv->cs_ps ? "(cs_ps_id %% cs_ps_group)" : "ivec3(gl_LocalInvocationID)");
            break;

        case WINED3DSPR_FORKINSTID:
        case WINED3DSPR_JOININSTID:
            shader_glsl_fixup_scalar_register_variable(register_name,
                    "phase_instance_id", gl_info);
            break;

        case WINED3DSPR_TESSCOORD:
            string_buffer_sprintf(register_name, "gl_TessCoord");
            break;

        case WINED3DSPR_OUTCONTROLPOINT:
            /* WINESKIN: see shader_glsl_generate_hull_shader() */
            if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS)
            {
                if (reg->idx[1].rel_addr)
                {
                    if (reg->idx[0].rel_addr)
                        string_buffer_sprintf(register_name, "hs_ds_out_reg(%s + %u, %s + %u)",
                                rel_param0.param_str, reg->idx[0].offset,
                                rel_param1.param_str, reg->idx[1].offset);
                    else
                        string_buffer_sprintf(register_name, "hs_ds_out_reg(%u, %s + %u)",
                                reg->idx[0].offset, rel_param1.param_str, reg->idx[1].offset);
                }
                else if (reg->idx[0].rel_addr)
                    string_buffer_sprintf(register_name, "hs_ds_reg%u[%s + %u]", reg->idx[1].offset,
                            rel_param0.param_str, reg->idx[0].offset);
                else
                    string_buffer_sprintf(register_name, "hs_ds_reg%u[%u]", reg->idx[1].offset,
                            reg->idx[0].offset);
                break;
            }
            if (reg->idx[0].rel_addr)
            {
                if (reg->idx[1].rel_addr)
                    string_buffer_sprintf(register_name, "shader_out[%s + %u].reg[%s + %u]",
                            rel_param0.param_str, reg->idx[0].offset,
                            rel_param1.param_str, reg->idx[1].offset);
                else
                    string_buffer_sprintf(register_name, "shader_out[%s + %u].reg[%u]",
                            rel_param0.param_str, reg->idx[0].offset,
                            reg->idx[1].offset);
            }
            else if (reg->idx[1].rel_addr)
            {
                string_buffer_sprintf(register_name, "shader_out[%u].reg[%s + %u]",
                        reg->idx[0].offset, rel_param1.param_str,
                        reg->idx[1].offset);
            }
            else
            {
                string_buffer_sprintf(register_name, "shader_out[%u].reg[%u]",
                        reg->idx[0].offset, reg->idx[1].offset);
            }
            break;

        case WINED3DSPR_PATCHCONST:
            if (version->type == WINED3D_SHADER_TYPE_HULL)
                string_buffer_sprintf(register_name, "hs_out[%u]", reg->idx[0].offset);
            else
                string_buffer_sprintf(register_name, "vpc[%u]", reg->idx[0].offset);
            break;

        case WINED3DSPR_COVERAGE:
            /* WINESKIN: see shader_glsl_generate_tir_coverage(). A forced
             * sample count of 1 has the pixel centre as its one sample
             * (ps_compile_args.forced_sample_one). */
            if (priv->cur_ps_args && priv->cur_ps_args->forced_samples)
                string_buffer_sprintf(register_name, "int(wined3d_tir_mask)");
            else if (priv->cur_ps_args && priv->cur_ps_args->forced_sample_one)
                string_buffer_sprintf(register_name, "min(gl_SampleMaskIn[0], 1)");
            else
            string_buffer_sprintf(register_name, "gl_SampleMaskIn[0]");
            break;

        case WINED3DSPR_SAMPLEMASK:
            string_buffer_sprintf(register_name, "sample_mask");
            break;

        case WINED3DSPR_STENCILREF:
            string_buffer_sprintf(register_name, "stencil_ref");
            break;

        default:
            FIXME("Unhandled register type %#x.\n", reg->type);
            string_buffer_sprintf(register_name, "unrecognised_register");
            break;
    }
}

static void shader_glsl_write_mask_to_str(DWORD write_mask, char *str)
{
    *str++ = '.';
    if (write_mask & WINED3DSP_WRITEMASK_0) *str++ = 'x';
    if (write_mask & WINED3DSP_WRITEMASK_1) *str++ = 'y';
    if (write_mask & WINED3DSP_WRITEMASK_2) *str++ = 'z';
    if (write_mask & WINED3DSP_WRITEMASK_3) *str++ = 'w';
    *str = '\0';
}

/* Get the GLSL write mask for the destination register */
static DWORD shader_glsl_get_write_mask(const struct wined3d_shader_dst_param *param, char *write_mask)
{
    DWORD mask = param->write_mask;

    if (shader_is_scalar(&param->reg))
    {
        mask = WINED3DSP_WRITEMASK_0;
        *write_mask = '\0';
    }
    else
    {
        shader_glsl_write_mask_to_str(mask, write_mask);
    }

    return mask;
}

static unsigned int shader_glsl_get_write_mask_size(DWORD write_mask)
{
    unsigned int size = 0;

    if (write_mask & WINED3DSP_WRITEMASK_0) ++size;
    if (write_mask & WINED3DSP_WRITEMASK_1) ++size;
    if (write_mask & WINED3DSP_WRITEMASK_2) ++size;
    if (write_mask & WINED3DSP_WRITEMASK_3) ++size;

    return size;
}

static unsigned int shader_glsl_swizzle_get_component(DWORD swizzle,
        unsigned int component_idx)
{
    /* swizzle bits fields: wwzzyyxx */
    return (swizzle >> (2 * component_idx)) & 0x3;
}

static void shader_glsl_swizzle_to_str(DWORD swizzle, BOOL fixup, DWORD mask, char *str)
{
    /* For registers of type WINED3DDECLTYPE_D3DCOLOR, data is stored as "bgra",
     * but addressed as "rgba". To fix this we need to swap the register's x
     * and z components. */
    const char *swizzle_chars = fixup ? "zyxw" : "xyzw";
    unsigned int i;

    *str++ = '.';
    for (i = 0; i < 4; ++i)
    {
        if (mask & (WINED3DSP_WRITEMASK_0 << i))
            *str++ = swizzle_chars[shader_glsl_swizzle_get_component(swizzle, i)];
    }
    *str = '\0';
}

static void shader_glsl_get_swizzle(const struct wined3d_shader_src_param *param,
        BOOL fixup, DWORD mask, char *swizzle_str)
{
    if (shader_is_scalar(&param->reg))
        *swizzle_str = '\0';
    else
        shader_glsl_swizzle_to_str(param->swizzle, fixup, mask, swizzle_str);
}

static void shader_glsl_sprintf_cast(struct wined3d_string_buffer *dst_param, const char *src_param,
        enum wined3d_data_type dst_data_type, enum wined3d_data_type src_data_type, unsigned int size)
{
    if (dst_data_type == WINED3D_DATA_UNORM || dst_data_type == WINED3D_DATA_SNORM)
        dst_data_type = WINED3D_DATA_FLOAT;
    if (src_data_type == WINED3D_DATA_UNORM || src_data_type == WINED3D_DATA_SNORM)
        src_data_type = WINED3D_DATA_FLOAT;
    /* WINESKIN: a resource or sampler index is read as unsigned. */
    if (dst_data_type == WINED3D_DATA_RESOURCE || dst_data_type == WINED3D_DATA_SAMPLER)
        dst_data_type = WINED3D_DATA_UINT;

    if (dst_data_type == src_data_type)
    {
        string_buffer_sprintf(dst_param, "%s", src_param);
        return;
    }

    if (src_data_type == WINED3D_DATA_FLOAT)
    {
        switch (dst_data_type)
        {
            case WINED3D_DATA_INT:
                string_buffer_sprintf(dst_param, "floatBitsToInt(%s)", src_param);
                return;
            case WINED3D_DATA_RESOURCE:
            case WINED3D_DATA_SAMPLER:
            case WINED3D_DATA_UINT:
                string_buffer_sprintf(dst_param, "floatBitsToUint(%s)", src_param);
                return;
            default:
                break;
        }
    }

    if (src_data_type == WINED3D_DATA_UINT && dst_data_type == WINED3D_DATA_FLOAT)
    {
        string_buffer_sprintf(dst_param, "uintBitsToFloat(%s)", src_param);
        return;
    }

    /* WINESKIN: an unsigned temporary read as signed (shader_glsl_temp_data_type()); the conversion keeps the bits. */
    if (src_data_type == WINED3D_DATA_UINT && dst_data_type == WINED3D_DATA_INT)
    {
        if (size == 1)
            string_buffer_sprintf(dst_param, "int(%s)", src_param);
        else
            string_buffer_sprintf(dst_param, "ivec%u(%s)", size, src_param);
        return;
    }

    if (src_data_type == WINED3D_DATA_INT)
    {
        switch (dst_data_type)
        {
            case WINED3D_DATA_FLOAT:
                string_buffer_sprintf(dst_param, "intBitsToFloat(%s)", src_param);
                return;
            case WINED3D_DATA_UINT:
                if (size == 1)
                    string_buffer_sprintf(dst_param, "uint(%s)", src_param);
                else
                    string_buffer_sprintf(dst_param, "uvec%u(%s)", size, src_param);
                return;
            default:
                break;
        }
    }

    FIXME("Unhandled cast from %#x to %#x.\n", src_data_type, dst_data_type);
    string_buffer_sprintf(dst_param, "%s", src_param);
}

/* From a given parameter token, generate the corresponding GLSL string.
 * Also, return the actual register name and swizzle in case the
 * caller needs this information as well. */
/* WINESKIN: the type a temporary register is declared with (shader_track_temp_types(), shader.c): FLOAT (a
 * vec4, as every other register), INT (an ivec4) or UINT (a uvec4). Its value is converted to the type an
 * instruction reads (shader_glsl_sprintf_cast()) and from the type an instruction writes
 * (shader_glsl_append_dst_ext()). Not in the OpenCL kernels written through this backend. */
static enum wined3d_data_type shader_glsl_temp_data_type(const struct wined3d_shader_context *ctx,
        const struct wined3d_shader_register *reg)
{
    const struct wined3d_shader_reg_maps *reg_maps = ctx->reg_maps;
    const struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    unsigned int idx;

    if (reg->type != WINED3DSPR_TEMP || !reg_maps->temp_types || priv->cl_key || reg->idx[0].rel_addr)
        return WINED3D_DATA_FLOAT;
    idx = reg->idx[0].offset;
    return idx < reg_maps->temporary_count ? reg_maps->temp_types[idx] : WINED3D_DATA_FLOAT;
}

static void shader_glsl_add_src_param_ext(const struct wined3d_shader_context *ctx,
        const struct wined3d_shader_src_param *wined3d_src, DWORD mask, struct glsl_src_param *glsl_src,
        enum wined3d_data_type data_type)
{
    struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    struct wined3d_string_buffer *param_str = string_buffer_get(priv->string_buffers);
    struct wined3d_string_buffer *reg_name = string_buffer_get(priv->string_buffers);
    enum wined3d_data_type param_data_type;
    unsigned int size, count;
    bool broadcast = false;
    BOOL is_color = FALSE;
    char swizzle_str[6];

    glsl_src->param_str[0] = '\0';
    swizzle_str[0] = '\0';

    shader_glsl_get_register_name(&wined3d_src->reg, data_type, reg_name, &is_color, ctx);
    shader_glsl_get_swizzle(wined3d_src, is_color, mask, swizzle_str);

    switch (wined3d_src->reg.type)
    {
        case WINED3DSPR_IMMCONST:
            param_data_type = data_type;
            size = wined3d_src->reg.immconst_type == WINED3D_IMMCONST_SCALAR ? 1 : 4;
            break;
        case WINED3DSPR_FORKINSTID:
        case WINED3DSPR_JOININSTID:
        case WINED3DSPR_LOCALTHREADINDEX:
            param_data_type = WINED3D_DATA_INT;
            /* WINESKIN: without ARB_shading_language_420pack the name is an ivec2, which a cast to
             * unsigned keeps a vector for the swizzle (shader_glsl_fixup_scalar_register_variable()). */
            size = ((const struct shader_glsl_ctx_priv *)ctx->backend_data)->gl_info
                    ->supported[ARB_SHADING_LANGUAGE_420PACK] ? 1 : 2;
            break;
        /* WINESKIN: scalar registers (shader_is_scalar()): the variable itself, without a swizzle,
         * repeated below when the instruction reads more than one component of it. */
        case WINED3DSPR_GSINSTID:
        case WINED3DSPR_OUTPOINTID:
        case WINED3DSPR_PRIMID:
        case WINED3DSPR_COVERAGE: /* WINESKIN: vCoverage, an integer mask. */
            param_data_type = WINED3D_DATA_INT;
            size = 1;
            broadcast = true;
            break;
        case WINED3DSPR_LOCALTHREADID:
        case WINED3DSPR_THREADGROUPID:
        case WINED3DSPR_THREADID:
            param_data_type = WINED3D_DATA_INT;
            size = 3;
            break;
        default:
            param_data_type = shader_glsl_temp_data_type(ctx, &wined3d_src->reg); /* WINESKIN */
            size = 4;
            break;
    }

    /* WINESKIN: a typed temporary read as the other integer type converts the components read, not the whole
     * register: NVIDIA's GLSL compiler on 10.9 gets "ivec4(R0).y" of a uvec4 wrong where "int(R0.y)" is right
     * (vkd3d's logic-operations.shader_test, ~/WineskinTests/lisde-sky/logglsl.c). */
    if (!broadcast && swizzle_str[0] && wined3d_src->reg.type == WINED3DSPR_TEMP
            && ((param_data_type == WINED3D_DATA_UINT && data_type == WINED3D_DATA_INT)
            || (param_data_type == WINED3D_DATA_INT && (data_type == WINED3D_DATA_UINT
            || data_type == WINED3D_DATA_RESOURCE || data_type == WINED3D_DATA_SAMPLER))))
    {
        const char *type = param_data_type == WINED3D_DATA_UINT ? "int" : "uint";

        count = strlen(swizzle_str) - 1;
        if (count == 1)
            string_buffer_sprintf(param_str, "%s(%s%s)", type, reg_name->buffer, swizzle_str);
        else
            string_buffer_sprintf(param_str, "%cvec%u(%s%s)", type[0], count, reg_name->buffer, swizzle_str);
        shader_glsl_gen_modifier(wined3d_src->modifiers, param_str->buffer, "", glsl_src->param_str);
        string_buffer_release(priv->string_buffers, reg_name);
        string_buffer_release(priv->string_buffers, param_str);
        return;
    }

    shader_glsl_sprintf_cast(param_str, reg_name->buffer, data_type, param_data_type, size);
    if (broadcast && (count = shader_glsl_get_write_mask_size(mask)) > 1) /* WINESKIN */
    {
        string_buffer_sprintf(reg_name, "%s%u(%s)", data_type == WINED3D_DATA_UINT ? "uvec"
                : data_type == WINED3D_DATA_INT ? "ivec" : "vec", count, param_str->buffer);
        string_buffer_sprintf(param_str, "%s", reg_name->buffer);
    }
    shader_glsl_gen_modifier(wined3d_src->modifiers, param_str->buffer, swizzle_str, glsl_src->param_str);

    string_buffer_release(priv->string_buffers, reg_name);
    string_buffer_release(priv->string_buffers, param_str);
}

static void shader_glsl_add_src_param(const struct wined3d_shader_instruction *ins,
        const struct wined3d_shader_src_param *wined3d_src, DWORD mask, struct glsl_src_param *glsl_src)
{
    shader_glsl_add_src_param_ext(ins->ctx, wined3d_src, mask, glsl_src, wined3d_src->reg.data_type);
}

/* WINESKIN: source "src_idx" of a sum, whose constant the compiler isn't to see (wined3d_shader_sum_constant()). */
static void shader_glsl_add_sum_param(const struct wined3d_shader_instruction *ins, unsigned int src_idx, DWORD mask,
        struct glsl_src_param *glsl_src)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_shader_sum_constant constant;

    if (shader_glsl_hides_sum_constants(priv->gl_info, priv)
            && wined3d_shader_sum_constant(ins->ctx->shader, ins, src_idx, &constant))
        priv->sum_constant = &constant;
    shader_glsl_add_src_param(ins, &ins->src[src_idx], mask, glsl_src);
    priv->sum_constant = NULL;
}

/* From a given parameter token, generate the corresponding GLSL string.
 * Also, return the actual register name and swizzle in case the
 * caller needs this information as well. */
static DWORD shader_glsl_add_dst_param(const struct wined3d_shader_instruction *ins,
        const struct wined3d_shader_dst_param *wined3d_dst, struct glsl_dst_param *glsl_dst)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *reg_name;
    size_t len;

    glsl_dst->mask_str[0] = '\0';

    reg_name = string_buffer_get(priv->string_buffers);
    shader_glsl_get_register_name(&wined3d_dst->reg, wined3d_dst->reg.data_type, reg_name, NULL, ins->ctx);
    len = min(reg_name->content_size, ARRAY_SIZE(glsl_dst->reg_name) - 1);
    memcpy(glsl_dst->reg_name, reg_name->buffer, len);
    glsl_dst->reg_name[len] = '\0';
    string_buffer_release(priv->string_buffers, reg_name);

    return shader_glsl_get_write_mask(wined3d_dst, glsl_dst->mask_str);
}

/* Append the destination part of the instruction to the buffer, return the effective write mask */
static DWORD shader_glsl_append_dst_ext(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_instruction *ins, const struct wined3d_shader_dst_param *dst,
        unsigned int dst_idx, enum wined3d_data_type data_type)
{
    struct glsl_dst_param glsl_dst;
    enum wined3d_data_type reg_type;
    DWORD mask;

    if ((mask = shader_glsl_add_dst_param(ins, dst, &glsl_dst)))
    {
        if (ins->flags & WINED3DSI_PRECISE_XYZW)
        {
            sprintf(glsl_dst.reg_name, "tmp_precise[%u]", dst_idx);
            /* WINESKIN: a scalar register (depth, sample mask, stencil reference) has no write mask; its
             * value goes through the vec4 temporary's x */
            if (!glsl_dst.mask_str[0])
                strcpy(glsl_dst.mask_str, ".x");
        }

        /* WINESKIN: a typed temporary (shader_glsl_temp_data_type()) takes the bits of a result of another
         * kind, and an integer converted to its signedness. */
        reg_type = (ins->flags & WINED3DSI_PRECISE_XYZW) ? WINED3D_DATA_FLOAT
                : shader_glsl_temp_data_type(ins->ctx, &dst->reg);
        if (reg_type != WINED3D_DATA_FLOAT)
        {
            unsigned int size = shader_glsl_get_write_mask_size(mask);
            bool to_int = reg_type == WINED3D_DATA_INT;

            switch (data_type)
            {
                case WINED3D_DATA_FLOAT:
                case WINED3D_DATA_UNORM:
                case WINED3D_DATA_SNORM:
                    shader_addline(buffer, "%s%s = %s(", glsl_dst.reg_name, glsl_dst.mask_str,
                            to_int ? "floatBitsToInt" : "floatBitsToUint");
                    break;
                case WINED3D_DATA_INT:
                case WINED3D_DATA_RESOURCE:
                case WINED3D_DATA_SAMPLER:
                case WINED3D_DATA_UINT:
                    if ((data_type == WINED3D_DATA_INT) == to_int)
                        shader_addline(buffer, "%s%s = (", glsl_dst.reg_name, glsl_dst.mask_str);
                    else if (size == 1)
                        shader_addline(buffer, "%s%s = %s(", glsl_dst.reg_name, glsl_dst.mask_str, to_int ? "int" : "uint");
                    else
                        shader_addline(buffer, "%s%s = %svec%u(", glsl_dst.reg_name, glsl_dst.mask_str,
                                to_int ? "i" : "u", size);
                    break;
                default:
                    FIXME("Unhandled data type %#x.\n", data_type);
                    shader_addline(buffer, "%s%s = (", glsl_dst.reg_name, glsl_dst.mask_str);
                    break;
            }
            return mask;
        }

        switch (data_type)
        {
            case WINED3D_DATA_FLOAT:
            case WINED3D_DATA_UNORM:
            case WINED3D_DATA_SNORM:
                shader_addline(buffer, "%s%s = %s(",
                        glsl_dst.reg_name, glsl_dst.mask_str, shift_glsl_tab[dst->shift]);
                break;
            case WINED3D_DATA_INT:
                shader_addline(buffer, "%s%s = %sintBitsToFloat(",
                        glsl_dst.reg_name, glsl_dst.mask_str, shift_glsl_tab[dst->shift]);
                break;
            case WINED3D_DATA_RESOURCE:
            case WINED3D_DATA_SAMPLER:
            case WINED3D_DATA_UINT:
                shader_addline(buffer, "%s%s = %suintBitsToFloat(",
                        glsl_dst.reg_name, glsl_dst.mask_str, shift_glsl_tab[dst->shift]);
                break;
            default:
                FIXME("Unhandled data type %#x.\n", data_type);
                shader_addline(buffer, "%s%s = %s(",
                        glsl_dst.reg_name, glsl_dst.mask_str, shift_glsl_tab[dst->shift]);
                break;
        }
    }

    return mask;
}

/* Append the destination part of the instruction to the buffer, return the effective write mask */
static DWORD shader_glsl_append_dst(struct wined3d_string_buffer *buffer, const struct wined3d_shader_instruction *ins)
{
    return shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, ins->dst[0].reg.data_type);
}

static void shader_glsl_get_coord_size(enum wined3d_shader_resource_type resource_type,
        unsigned int *coord_size, unsigned int *deriv_size)
{
    const BOOL is_array = resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY
            || resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY;

    *coord_size = resource_type_info[resource_type].coord_size;
    *deriv_size = *coord_size;
    if (is_array)
        --(*deriv_size);
}

static void shader_glsl_add_offset_immdata_param(const struct wined3d_shader_context *ctx,
        const struct wined3d_shader_texel_offset *offset, enum wined3d_shader_resource_type resource_type,
        struct glsl_src_param *glsl_src)
{
    struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    struct wined3d_string_buffer *imm_str = string_buffer_get(priv->string_buffers);
    int offset_immdata[4] = {offset->u, offset->v, offset->w};
    unsigned int coord_size, deriv_size;

    shader_glsl_get_coord_size(resource_type, &coord_size, &deriv_size);

    glsl_src->param_str[0] = '\0';

    shader_glsl_append_imm_ivec(imm_str, offset_immdata, coord_size);
    sprintf(glsl_src->param_str, "%s", imm_str->buffer);

    string_buffer_release(priv->string_buffers, imm_str);
}

/* WINESKIN: NVIDIA's GLSL compiler on 10.9 ignores "precise" and fuses a multiply with the add that reads its
 * result into one fma, deciding per program (~/WineskinTests/precise/fma): two programs that compute a position with
 * the same precise instructions get positions an ulp apart, and a depth prepass and the pass drawn over it with an
 * EQUAL or GEQUAL test lose whole triangles (BIT.TRIP Rerunner). The product of a precise multiply or dot product is
 * multiplied by a 1.0 made from wined3d_nan_guard (an unset uniform: 0), which the compiler can't see through: what it
 * fuses with the add after it is that multiply, and the sum is the rounded product's, as on Direct3D. Fusing takes a
 * multiply and an add: no other result needs it. The driver compiles a program with such multiplies ~1.5 times as long
 * at its first draw (precise/fma/compiletime.c). OpenCL kernels (glsl_cl.h) have no such uniform. */
static bool shader_glsl_precise_product(const struct wined3d_shader_instruction *ins)
{
    if (ins->ctx->reg_maps->shader_version.major < 4
            || ((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cl_key)
        return false;
    switch (ins->handler_idx)
    {
        case WINED3DSIH_MUL:
        case WINED3DSIH_DP2:
        case WINED3DSIH_DP3:
        case WINED3DSIH_DP4:
            return true;
        default:
            return false;
    }
}

/** Process GLSL instruction modifiers */
static void shader_glsl_add_instruction_modifiers(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_dst_param *dst;
    struct glsl_dst_param dst_param;
    DWORD modifiers;
    unsigned int i;

    for (i = 0; i < ins->dst_count; ++i)
    {
        if ((dst = &ins->dst[i])->reg.type == WINED3DSPR_NULL)
            continue;
        /* WINESKIN: the memory that an atomic instruction or a store changes is a destination too, and not a register. */
        if (dst->reg.type == WINED3DSPR_UAV || dst->reg.type == WINED3DSPR_GROUPSHAREDMEM)
            continue;

        if (ins->flags & WINED3DSI_PRECISE_XYZW)
        {
            /* WINESKIN: a typed temporary (shader_glsl_temp_data_type()) takes the bits in its type. */
            enum wined3d_data_type type = shader_glsl_temp_data_type(ins->ctx, &dst->reg);
            const char *mask;

            shader_glsl_add_dst_param(ins, dst, &dst_param);
            mask = dst_param.mask_str[0] ? dst_param.mask_str : ".x"; /* WINESKIN: a scalar register, see shader_glsl_append_dst_ext() */
            if (type == WINED3D_DATA_FLOAT && shader_glsl_precise_product(ins))
                shader_addline(ins->ctx->buffer, "%s%s = (tmp_precise[%u]%s * intBitsToFloat(0x3f800000 | wined3d_nan_guard));\n",
                        dst_param.reg_name, dst_param.mask_str, i, mask);
            else
                shader_addline(ins->ctx->buffer, "%s%s = %s(tmp_precise[%u]%s);\n", dst_param.reg_name, dst_param.mask_str,
                        type == WINED3D_DATA_INT ? "floatBitsToInt" : type == WINED3D_DATA_UINT ? "floatBitsToUint" : "", i, mask);
        }

        if (!(modifiers = dst->modifiers))
            continue;

        shader_glsl_add_dst_param(ins, dst, &dst_param);

        if (modifiers & WINED3DSPDM_SATURATE)
        {
            /* _SAT means to clamp the value of the register to between 0 and 1 */
            shader_addline(ins->ctx->buffer, "%s%s = clamp(%s%s, 0.0, 1.0);\n", dst_param.reg_name,
                    dst_param.mask_str, dst_param.reg_name, dst_param.mask_str);
        }

        if (modifiers & WINED3DSPDM_MSAMPCENTROID)
        {
            FIXME("_centroid modifier not handled\n");
        }

        if (modifiers & WINED3DSPDM_PARTIALPRECISION)
        {
            /* MSDN says this modifier can be safely ignored, so that's what we'll do. */
        }
    }
}

static const char *shader_glsl_get_rel_op(enum wined3d_shader_rel_op op)
{
    switch (op)
    {
        case WINED3D_SHADER_REL_OP_GT: return ">";
        case WINED3D_SHADER_REL_OP_EQ: return "==";
        case WINED3D_SHADER_REL_OP_GE: return ">=";
        case WINED3D_SHADER_REL_OP_LT: return "<";
        case WINED3D_SHADER_REL_OP_NE: return "!=";
        case WINED3D_SHADER_REL_OP_LE: return "<=";
        default:
            FIXME("Unrecognized operator %#x.\n", op);
            return "(\?\?)";
    }
}

static BOOL shader_glsl_has_core_grad(const struct wined3d_gl_info *gl_info)
{
    return shader_glsl_get_version(gl_info) >= 130 || gl_info->supported[EXT_GPU_SHADER4];
}

static void shader_glsl_get_sample_function(const struct wined3d_shader_context *ctx,
        DWORD resource_idx, DWORD sampler_idx, uint32_t flags, struct glsl_sample_function *sample_function)
{
    enum wined3d_shader_resource_type resource_type;
    struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    BOOL shadow = shader_sampler_is_shadow(ctx->shader, priv->cur_ps_args, resource_idx, sampler_idx);
    BOOL projected = flags & WINED3D_GLSL_SAMPLE_PROJECTED;
    BOOL lod = flags & WINED3D_GLSL_SAMPLE_LOD;
    BOOL grad = flags & WINED3D_GLSL_SAMPLE_GRAD;
    BOOL offset = flags & WINED3D_GLSL_SAMPLE_OFFSET;
    const char *base = "texture", *type_part = "", *suffix = "";
    unsigned int coord_size, deriv_size;

    resource_type = ctx->reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL
            ? pixelshader_get_resource_type(ctx->reg_maps, resource_idx, priv->cur_ps_args->tex_types)
            : ctx->reg_maps->resource_info[resource_idx].type;

    sample_function->data_type = ctx->reg_maps->resource_info[resource_idx].data_type;

    if (resource_type >= ARRAY_SIZE(resource_type_info))
    {
        ERR("Unexpected resource type %#x.\n", resource_type);
        resource_type = WINED3D_SHADER_RESOURCE_TEXTURE_2D;
    }

    /* Note that there's no such thing as a projected cube texture. */
    if (resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_CUBE)
        projected = FALSE;

    if (needs_legacy_glsl_syntax(gl_info))
    {
        if (shadow)
            base = "shadow";

        type_part = resource_type_info[resource_type].type_part;
        if (!type_part[0] && resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY)
            FIXME("Unhandled resource type %#x.\n", resource_type);

        if (!lod && grad && !shader_glsl_has_core_grad(gl_info))
        {
            if (gl_info->supported[ARB_SHADER_TEXTURE_LOD])
                suffix = "ARB";
            else
                FIXME("Unsupported grad function.\n");
        }
    }

    if (flags & WINED3D_GLSL_SAMPLE_LOAD)
    {
        static const uint32_t texel_fetch_flags = WINED3D_GLSL_SAMPLE_LOAD | WINED3D_GLSL_SAMPLE_OFFSET;
        if (flags & ~texel_fetch_flags)
            ERR("Unexpected flags %#x for texelFetch.\n", flags & ~texel_fetch_flags);

        base = "texelFetch";
        type_part = "";
    }

    sample_function->name = string_buffer_get(priv->string_buffers);
    string_buffer_sprintf(sample_function->name, "%s%s%s%s%s%s", base, type_part, projected ? "Proj" : "",
            lod ? "Lod" : grad ? "Grad" : "", offset ? "Offset" : "", suffix);

    shader_glsl_get_coord_size(resource_type, &coord_size, &deriv_size);
    if (shadow)
        ++coord_size;
    sample_function->offset_size = offset ? deriv_size : 0;
    sample_function->coord_mask = wined3d_mask_from_size(coord_size);
    sample_function->deriv_mask = wined3d_mask_from_size(deriv_size);
    sample_function->output_single_component = shadow && !needs_legacy_glsl_syntax(gl_info);
}

static void shader_glsl_release_sample_function(const struct wined3d_shader_context *ctx,
        struct glsl_sample_function *sample_function)
{
    const struct shader_glsl_ctx_priv *priv = ctx->backend_data;

    string_buffer_release(priv->string_buffers, sample_function->name);
}

static void shader_glsl_append_fixup_arg(char *arguments, const char *reg_name,
        BOOL sign_fixup, enum fixup_channel_source channel_source)
{
    switch(channel_source)
    {
        case CHANNEL_SOURCE_ZERO:
            strcat(arguments, "0.0");
            break;

        case CHANNEL_SOURCE_ONE:
            strcat(arguments, "1.0");
            break;

        case CHANNEL_SOURCE_X:
            strcat(arguments, reg_name);
            strcat(arguments, ".x");
            break;

        case CHANNEL_SOURCE_Y:
            strcat(arguments, reg_name);
            strcat(arguments, ".y");
            break;

        case CHANNEL_SOURCE_Z:
            strcat(arguments, reg_name);
            strcat(arguments, ".z");
            break;

        case CHANNEL_SOURCE_W:
            strcat(arguments, reg_name);
            strcat(arguments, ".w");
            break;

        default:
            FIXME("Unhandled channel source %#x\n", channel_source);
            strcat(arguments, "undefined");
            break;
    }

    if (sign_fixup) strcat(arguments, " * 2.0 - 1.0");
}

static void shader_glsl_color_correction_ext(struct wined3d_string_buffer *buffer,
        const char *reg_name, DWORD mask, struct color_fixup_desc fixup)
{
    unsigned int mask_size, remaining;
    DWORD fixup_mask = 0;
    char arguments[256];
    char mask_str[6];

    if (fixup.x_sign_fixup || fixup.x_source != CHANNEL_SOURCE_X) fixup_mask |= WINED3DSP_WRITEMASK_0;
    if (fixup.y_sign_fixup || fixup.y_source != CHANNEL_SOURCE_Y) fixup_mask |= WINED3DSP_WRITEMASK_1;
    if (fixup.z_sign_fixup || fixup.z_source != CHANNEL_SOURCE_Z) fixup_mask |= WINED3DSP_WRITEMASK_2;
    if (fixup.w_sign_fixup || fixup.w_source != CHANNEL_SOURCE_W) fixup_mask |= WINED3DSP_WRITEMASK_3;
    if (!(mask &= fixup_mask))
        return;

    if (is_complex_fixup(fixup))
    {
        enum complex_fixup complex_fixup = get_complex_fixup(fixup);
        FIXME("Complex fixup (%#x) not supported\n",complex_fixup);
        return;
    }

    shader_glsl_write_mask_to_str(mask, mask_str);
    mask_size = shader_glsl_get_write_mask_size(mask);

    arguments[0] = '\0';
    remaining = mask_size;
    if (mask & WINED3DSP_WRITEMASK_0)
    {
        shader_glsl_append_fixup_arg(arguments, reg_name, fixup.x_sign_fixup, fixup.x_source);
        if (--remaining) strcat(arguments, ", ");
    }
    if (mask & WINED3DSP_WRITEMASK_1)
    {
        shader_glsl_append_fixup_arg(arguments, reg_name, fixup.y_sign_fixup, fixup.y_source);
        if (--remaining) strcat(arguments, ", ");
    }
    if (mask & WINED3DSP_WRITEMASK_2)
    {
        shader_glsl_append_fixup_arg(arguments, reg_name, fixup.z_sign_fixup, fixup.z_source);
        if (--remaining) strcat(arguments, ", ");
    }
    if (mask & WINED3DSP_WRITEMASK_3)
    {
        shader_glsl_append_fixup_arg(arguments, reg_name, fixup.w_sign_fixup, fixup.w_source);
        if (--remaining) strcat(arguments, ", ");
    }

    if (mask_size > 1)
        shader_addline(buffer, "%s%s = vec%u(%s);\n", reg_name, mask_str, mask_size, arguments);
    else
        shader_addline(buffer, "%s%s = %s;\n", reg_name, mask_str, arguments);
}

static void shader_glsl_color_correction(const struct wined3d_shader_instruction *ins, struct color_fixup_desc fixup)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *reg_name;
    enum wined3d_data_type type;

    reg_name = string_buffer_get(priv->string_buffers);
    shader_glsl_get_register_name(&ins->dst[0].reg, ins->dst[0].reg.data_type, reg_name, NULL, ins->ctx);
    /* WINESKIN: a typed temporary (shader_glsl_temp_data_type()) is corrected as float in tmp_fixup. */
    if ((type = shader_glsl_temp_data_type(ins->ctx, &ins->dst[0].reg)) != WINED3D_DATA_FLOAT)
    {
        shader_addline(ins->ctx->buffer, "tmp_fixup = %sBitsToFloat(%s);\n",
                type == WINED3D_DATA_INT ? "int" : "uint", reg_name->buffer);
        shader_glsl_color_correction_ext(ins->ctx->buffer, "tmp_fixup", ins->dst[0].write_mask, fixup);
        shader_addline(ins->ctx->buffer, "%s = floatBitsTo%s(tmp_fixup);\n", reg_name->buffer,
                type == WINED3D_DATA_INT ? "Int" : "Uint");
    }
    else
        shader_glsl_color_correction_ext(ins->ctx->buffer, reg_name->buffer, ins->dst[0].write_mask, fixup);
    string_buffer_release(priv->string_buffers, reg_name);
}

static void PRINTF_ATTR(9, 10) shader_glsl_gen_sample_code(const struct wined3d_shader_instruction *ins,
        unsigned int sampler_bind_idx, const struct glsl_sample_function *sample_function, DWORD swizzle,
        const char *dx, const char *dy, const char *bias, const struct wined3d_shader_texel_offset *offset,
        const char *coord_reg_fmt, ...)
{
    const struct wined3d_shader_version *version = &ins->ctx->reg_maps->shader_version;
    char dst_swizzle[6];
    struct color_fixup_desc fixup;
    bool bias_last; /* WINESKIN */
    va_list args;
    int ret;

    /* WINESKIN: a scalar destination (oDepth) has no write mask of its own: its component 0, as
     * shader_glsl_get_write_mask() takes it (PPSSPP's "sample oDepth, ..." gave "texture(...).", a syntax error) */
    shader_glsl_swizzle_to_str(swizzle, FALSE, shader_is_scalar(&ins->dst[0].reg)
            ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);

    /* If ARB_texture_swizzle is supported we don't need to do anything here.
     * We actually rely on it for vertex shaders and SM4+. */
    if (version->type == WINED3D_SHADER_TYPE_PIXEL && version->major < 4)
    {
        const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
        fixup = priv->cur_ps_args->color_fixup[sampler_bind_idx];
    }
    else
    {
        fixup = COLOR_FIXUP_IDENTITY;
    }

    shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &ins->dst[0], 0, sample_function->data_type);

    if (sample_function->output_single_component)
        shader_addline(ins->ctx->buffer, "vec4(");

    shader_addline(ins->ctx->buffer, "%s(%s_sampler%u, ",
            sample_function->name->buffer, shader_glsl_get_prefix(version->type), sampler_bind_idx);

    for (;;)
    {
        va_start(args, coord_reg_fmt);
        ret = shader_vaddline(ins->ctx->buffer, coord_reg_fmt, args);
        va_end(args);
        if (!ret)
            break;
        if (!string_buffer_resize(ins->ctx->buffer, ret))
            break;
    }

    /* WINESKIN: a bias comes after the offset (textureOffset(sampler, P, offset, bias)); a level of detail,
     * of textureLodOffset() and texelFetchOffset(), before it. */
    bias_last = bias && !(dx && dy) && sample_function->offset_size && !strstr(sample_function->name->buffer, "Lod")
            && !strstr(sample_function->name->buffer, "texelFetch");
    if (dx && dy)
        shader_addline(ins->ctx->buffer, ", %s, %s", dx, dy);
    else if (bias && !bias_last)
        shader_addline(ins->ctx->buffer, ", %s", bias);

    assert(!sample_function->offset_size || offset);
    if (sample_function->offset_size)
    {
        int offset_immdata[4] = {offset->u, offset->v, offset->w};
        shader_addline(ins->ctx->buffer, ", ");
        shader_glsl_append_imm_ivec(ins->ctx->buffer, offset_immdata, sample_function->offset_size);
    }
    if (bias_last)
        shader_addline(ins->ctx->buffer, ", %s", bias);

    shader_addline(ins->ctx->buffer, ")");

    if (sample_function->output_single_component)
        shader_addline(ins->ctx->buffer, ")");

    shader_addline(ins->ctx->buffer, "%s);\n", dst_swizzle);

    if (!is_identity_fixup(fixup))
        shader_glsl_color_correction(ins, fixup);
}

static void shader_glsl_fixup_position(struct wined3d_string_buffer *buffer, BOOL use_viewport_index, BOOL frag_z)
{
    /* WINESKIN: the clip-space depth for a pixel shader that reads its position (wined3d_shader_frag_z()). */
    if (frag_z)
        shader_addline(buffer, "wined3d_frag_z = gl_Position.z;\n");

    /* Write the final position.
     *
     * OpenGL coordinates specify the center of the pixel while D3D coords
     * specify the corner. The offsets are stored in z and w in
     * pos_fixup. pos_fixup.y contains 1.0 or -1.0 to turn the rendering
     * upside down for offscreen rendering. pos_fixup.x contains 1.0 to allow
     * a MAD. */
    if (use_viewport_index)
    {
        shader_addline(buffer, "gl_Position.y = gl_Position.y * pos_fixup[gl_ViewportIndex].y;\n");
        shader_addline(buffer, "gl_Position.xy += pos_fixup[gl_ViewportIndex].zw * gl_Position.ww;\n");
    }
    else
    {
        shader_addline(buffer, "gl_Position.y = gl_Position.y * pos_fixup.y;\n");
        shader_addline(buffer, "gl_Position.xy += pos_fixup.zw * gl_Position.ww;\n");
    }

    /* Z coord [0;1]->[-1;1] mapping, see comment in get_projection_matrix()
     * in utils.c
     *
     * Basically we want (in homogeneous coordinates) z = z * 2 - 1. However,
     * shaders are run before the homogeneous divide, so we have to take the w
     * into account: z = ((z / w) * 2 - 1) * w, which is the same as
     * z = z * 2 - w. */
    shader_addline(buffer, "gl_Position.z = gl_Position.z * 2.0 - gl_Position.w;\n");
}

/*****************************************************************************
 * Begin processing individual instruction opcodes
 ****************************************************************************/

/* WINESKIN: wine-staging's wined3d-zero-inf-shaders patch set (Paul Gofman;
 * Wine bugs 34266 and 45375). Direct3D 8 and 9 define rsq(0) and rcp(0) as
 * the largest float and log(0) as its negative; GLSL gives infinities, and
 * the shader's next multiplication by zero makes a NaN, which draws as black
 * or white blocks in bloom and specular passes. For shader model 1 to 3,
 * HKCU\Software\Wine\Direct3D\multiply_special (or WINE_D3D_CONFIG) selects:
 * 1, the default: rsq, rcp, log and pow results are clamped to +/-FLT_MAX;
 * 2: mul, mad and dp2/3/4 take 0 * x as 0 instead;
 * 0: neither. */
static bool shader_glsl_guard_inf(const struct wined3d_shader_instruction *ins)
{
    return wined3d_settings.multiply_special == 1 && ins->ctx->reg_maps->shader_version.major < 4;
}

static bool shader_glsl_zero_multiply(const struct wined3d_shader_instruction *ins)
{
    return wined3d_settings.multiply_special == 2 && ins->ctx->reg_maps->shader_version.major < 4;
}

/* WINESKIN: the clamped form of rcp, rsq and log of "src"; false for other
 * instructions. See shader_glsl_guard_inf(). */
static bool shader_glsl_scalar_op_guarded(const struct wined3d_shader_instruction *ins,
        unsigned int dst_size, const char *src)
{
    static const float max_float = FLT_MAX, min_float = -FLT_MAX;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;

    if (ins->handler_idx != WINED3DSIH_LOG && ins->handler_idx != WINED3DSIH_LOGP
            && ins->handler_idx != WINED3DSIH_RCP && ins->handler_idx != WINED3DSIH_RSQ)
        return false;
    if (dst_size > 1)
        shader_addline(buffer, "vec%u(", dst_size);
    switch (ins->handler_idx)
    {
        case WINED3DSIH_LOG:
        case WINED3DSIH_LOGP:
            shader_addline(buffer, "max(log2(abs(%s)), ", src);
            shader_glsl_append_imm_vec(buffer, &min_float, 1, priv->gl_info);
            break;

        case WINED3DSIH_RCP:
            shader_addline(buffer, "clamp(1.0 / %s, ", src);
            shader_glsl_append_imm_vec(buffer, &min_float, 1, priv->gl_info);
            shader_addline(buffer, ", ");
            shader_glsl_append_imm_vec(buffer, &max_float, 1, priv->gl_info);
            break;

        case WINED3DSIH_RSQ:
            shader_addline(buffer, "min(inversesqrt(abs(%s)), ", src);
            shader_glsl_append_imm_vec(buffer, &max_float, 1, priv->gl_info);
            break;

        default:
            return false;
    }
    shader_addline(buffer, dst_size > 1 ? ")));\n" : "));\n");
    return true;
}

static void shader_glsl_binop(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    DWORD write_mask;
    const char *op;

    /* Determine the GLSL operator to use based on the opcode */
    switch (ins->handler_idx)
    {
        case WINED3DSIH_ADD:  op = "+";  break;
        case WINED3DSIH_AND:  op = "&";  break;
        case WINED3DSIH_DIV:  op = "/";  break;
        case WINED3DSIH_IADD: op = "+";  break;
        case WINED3DSIH_ISHL: op = "<<"; break;
        case WINED3DSIH_ISHR: op = ">>"; break;
        case WINED3DSIH_MUL:  op = "*";  break;
        case WINED3DSIH_OR:   op = "|";  break;
        case WINED3DSIH_SUB:  op = "-";  break;
        case WINED3DSIH_USHR: op = ">>"; break;
        case WINED3DSIH_XOR:  op = "^";  break;
        default:
            op = "<unhandled operator>";
            FIXME("Opcode %s not yet handled in GLSL.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
            break;
    }

    write_mask = shader_glsl_append_dst(buffer, ins);
    shader_glsl_add_sum_param(ins, 0, write_mask, &src0_param); /* WINESKIN */
    shader_glsl_add_sum_param(ins, 1, write_mask, &src1_param); /* WINESKIN */
    /* WINESKIN: a divisor that is one component repeated is written as that
     * component. NVIDIA's GLSL compiler on OS X 10.9 gets
     *     R1.xyz = R1.yzw * R1.xxx; R1.w = <computed>; o.xyz = R1.xyz / R1.www;
     * right in its first component only, the others are 0
     * (~/WineskinTests/perf/tools/psalias); "/ R1.w" is right. */
    if (ins->handler_idx == WINED3DSIH_DIV && shader_glsl_get_write_mask_size(write_mask) > 1
            && ins->src[1].reg.type != WINED3DSPR_IMMCONST)
    {
        unsigned int first = ~0u, i;
        bool repeated = true;

        for (i = 0; i < 4; ++i)
        {
            if (!(write_mask & (1u << i)))
                continue;
            if (first == ~0u)
                first = i;
            else if (shader_glsl_swizzle_get_component(ins->src[1].swizzle, i)
                    != shader_glsl_swizzle_get_component(ins->src[1].swizzle, first))
                repeated = false;
        }
        if (repeated)
            shader_glsl_add_src_param(ins, &ins->src[1], 1u << first, &src1_param);
    }
    /* WINESKIN: see shader_glsl_guard_inf(). */
    if (ins->handler_idx == WINED3DSIH_MUL && shader_glsl_zero_multiply(ins))
    {
        shader_addline(buffer, "mul%d(%s, %s));\n", shader_glsl_get_write_mask_size(write_mask),
                src0_param.param_str, src1_param.param_str);
        return;
    }
    shader_addline(buffer, "%s %s %s);\n", src0_param.param_str, op, src1_param.param_str);
}

/* WINESKIN: see shader_glsl_ctx_priv.last_cmp. Only a component of a temporary register that the comparison's
 * own operands don't read (the branch evaluates them again, after the store), without relative addressing or
 * a modifier, and not in an OpenCL kernel. */
static void shader_glsl_note_comparison(const struct wined3d_shader_instruction *ins, const char *src0,
        const char *op, const char *src1)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_shader_dst_param *dst = &ins->dst[0];
    unsigned int i, component;
    int len;

    if (priv->cl_key || dst->reg.type != WINED3DSPR_TEMP || dst->reg.idx[0].rel_addr || dst->modifiers
            || dst->shift || ins->dst_count != 1)
        return;
    component = wined3d_log2i(dst->write_mask);
    for (i = 0; i < ins->src_count; ++i)
    {
        /* An operand's component that goes into the written component is the one it reads. */
        if (ins->src[i].reg.idx[0].rel_addr || ins->src[i].reg.idx[1].rel_addr
                || (ins->src[i].reg.type == WINED3DSPR_TEMP && ins->src[i].reg.idx[0].offset == dst->reg.idx[0].offset
                && ((ins->src[i].swizzle >> (2 * component)) & 3) == component))
            return;
    }
    len = snprintf(priv->last_cmp.expr, sizeof(priv->last_cmp.expr), "(%s) %s %s", src0, op, src1);
    if (len < 0 || len >= sizeof(priv->last_cmp.expr))
        return;
    priv->last_cmp.reg = dst->reg.idx[0].offset;
    priv->last_cmp.component = component;
    priv->last_cmp.valid = true;
    priv->last_cmp.set = true;
}

static void shader_glsl_relop(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    unsigned int mask_size;
    DWORD write_mask;
    const char *op;
    /* WINESKIN: NVIDIA's OpenCL compiler on OS X 10.9 gets an integer comparison wrong when its
     * operand is a single bit taken from a value just before (x = id & 1; x == 1, or
     * x = (id & 1) << 31; x < 0), in the scalar and the vector form: true in one work group, it
     * stays true in the work groups that follow (~/WineskinTests/d3d11tools/probe/csindirect.c
     * and clforms). It is right when something the compiler cannot see through comes between the
     * two, so a kernel's integer comparisons take their first operand xor a zero from
     * get_global_offset() (wzi, wzu; shader_glsl_generate_cl_kernel()). */
    const char *opaque = "";

    if (((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cl_key)
    {
        switch (ins->handler_idx)
        {
            case WINED3DSIH_IEQ: case WINED3DSIH_INE: case WINED3DSIH_IGE: case WINED3DSIH_ILT:
                opaque = " ^ wzi";
                break;
            case WINED3DSIH_UGE: case WINED3DSIH_ULT:
                opaque = " ^ wzu";
                break;
            default:
                break;
        }
    }

    write_mask = shader_glsl_append_dst(buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);

    if (mask_size > 1)
    {
        switch (ins->handler_idx)
        {
            case WINED3DSIH_EQ:  op = "equal"; break;
            case WINED3DSIH_IEQ: op = "equal"; break;
            case WINED3DSIH_GE:  op = "greaterThanEqual"; break;
            case WINED3DSIH_IGE: op = "greaterThanEqual"; break;
            case WINED3DSIH_UGE: op = "greaterThanEqual"; break;
            case WINED3DSIH_LT:  op = "lessThan"; break;
            case WINED3DSIH_ILT: op = "lessThan"; break;
            case WINED3DSIH_ULT: op = "lessThan"; break;
            case WINED3DSIH_NE:  op = "notEqual"; break;
            case WINED3DSIH_INE: op = "notEqual"; break;
            default:
                op = "<unhandled operator>";
                ERR("Unhandled opcode %#x.\n", ins->handler_idx);
                break;
        }

        /* shader_addline(buffer, "uvec%u(%s(%s, %s)) * 0xffffffffu);\n",
                mask_size, op, src0_param.param_str, src1_param.param_str); */
        shader_addline(buffer, "uvec%u(%s(%s%s, %s)) * 0xffffffffu);\n",
                mask_size, op, src0_param.param_str, opaque, src1_param.param_str); /* WINESKIN */
    }
    else
    {
        switch (ins->handler_idx)
        {
            case WINED3DSIH_EQ:  op = "=="; break;
            case WINED3DSIH_IEQ: op = "=="; break;
            case WINED3DSIH_GE:  op = ">="; break;
            case WINED3DSIH_IGE: op = ">="; break;
            case WINED3DSIH_UGE: op = ">="; break;
            case WINED3DSIH_LT:  op = "<"; break;
            case WINED3DSIH_ILT: op = "<"; break;
            case WINED3DSIH_ULT: op = "<"; break;
            case WINED3DSIH_NE:  op = "!="; break;
            case WINED3DSIH_INE: op = "!="; break;
            default:
                op = "<unhandled operator>";
                ERR("Unhandled opcode %#x.\n", ins->handler_idx);
                break;
        }

        /* shader_addline(buffer, "%s %s %s ? 0xffffffffu : 0u);\n",
                src0_param.param_str, op, src1_param.param_str); */
        shader_addline(buffer, "(%s%s) %s %s ? 0xffffffffu : 0u);\n",
                src0_param.param_str, opaque, op, src1_param.param_str); /* WINESKIN */
        shader_glsl_note_comparison(ins, src0_param.param_str, op, src1_param.param_str); /* WINESKIN */
    }
}

static void shader_glsl_unary_op(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src_param;
    DWORD write_mask;
    const char *op;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_INEG: op = "-"; break;
        case WINED3DSIH_NOT:  op = "~"; break;
        default:
            op = "<unhandled operator>";
            ERR("Unhandled opcode %s.\n",
                    debug_d3dshaderinstructionhandler(ins->handler_idx));
            break;
    }

    write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);
    shader_addline(ins->ctx->buffer, "%s%s);\n", op, src_param.param_str);
}

static void shader_glsl_mul_extended(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    DWORD write_mask;

    /* If we have ARB_gpu_shader5, we can use imulExtended() / umulExtended().
     * If not, we can emulate it. */
    if (ins->dst[0].reg.type != WINED3DSPR_NULL)
        FIXME("64-bit integer multiplies not implemented.\n");

    if (ins->dst[1].reg.type != WINED3DSPR_NULL)
    {
        write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[1], 1, ins->dst[1].reg.data_type);
        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
        shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);

        shader_addline(ins->ctx->buffer, "%s * %s);\n",
                src0_param.param_str, src1_param.param_str);
    }
}

static void shader_glsl_udiv(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param, src1_param;
    DWORD write_mask;

    if (ins->dst[0].reg.type != WINED3DSPR_NULL)
    {
        if (ins->dst[1].reg.type != WINED3DSPR_NULL)
        {
            char dst_mask[6];

            write_mask = shader_glsl_get_write_mask(&ins->dst[0], dst_mask);
            shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
            shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
            shader_addline(buffer, "tmp0%s = uintBitsToFloat(%s / %s);\n",
                    dst_mask, src0_param.param_str, src1_param.param_str);

            write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[1], 1, ins->dst[1].reg.data_type);
            shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
            shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
            shader_addline(buffer, "%s %% %s);\n", src0_param.param_str, src1_param.param_str);

            shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, WINED3D_DATA_FLOAT);
            shader_addline(buffer, "tmp0%s);\n", dst_mask);
        }
        else
        {
            write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, ins->dst[0].reg.data_type);
            shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
            shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
            shader_addline(buffer, "%s / %s);\n", src0_param.param_str, src1_param.param_str);
        }
    }
    else if (ins->dst[1].reg.type != WINED3DSPR_NULL)
    {
        write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[1], 1, ins->dst[1].reg.data_type);
        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
        shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
        shader_addline(buffer, "%s %% %s);\n", src0_param.param_str, src1_param.param_str);
    }
}

/* Process the WINED3DSIO_MOV opcode using GLSL (dst = src) */
static void shader_glsl_mov(const struct wined3d_shader_instruction *ins)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct glsl_src_param src0_param;
    DWORD write_mask;

    /* WINESKIN: a copy into a typed temporary (shader_glsl_temp_data_type()) copies the bits in its type. */
    if (ins->handler_idx == WINED3DSIH_MOV)
    {
        enum wined3d_data_type type = shader_glsl_temp_data_type(ins->ctx, &ins->dst[0].reg);

        if (type != WINED3D_DATA_FLOAT)
        {
            write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, type);
            shader_glsl_add_src_param_ext(ins->ctx, &ins->src[0], write_mask, &src0_param, type);
            shader_addline(buffer, "%s);\n", src0_param.param_str);
            return;
        }
    }

    write_mask = shader_glsl_append_dst(buffer, ins);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);

    /* In vs_1_1 WINED3DSIO_MOV can write to the address register. In later
     * shader versions WINED3DSIO_MOVA is used for this. */
    if (ins->ctx->reg_maps->shader_version.major == 1
            && ins->ctx->reg_maps->shader_version.type == WINED3D_SHADER_TYPE_VERTEX
            && ins->dst[0].reg.type == WINED3DSPR_ADDR)
    {
        /* This is a simple floor() */
        unsigned int mask_size = shader_glsl_get_write_mask_size(write_mask);
        if (mask_size > 1) {
            shader_addline(buffer, "ivec%d(floor(%s)));\n", mask_size, src0_param.param_str);
        } else {
            shader_addline(buffer, "int(floor(%s)));\n", src0_param.param_str);
        }
    }
    else if (ins->handler_idx == WINED3DSIH_MOVA)
    {
        unsigned int mask_size = shader_glsl_get_write_mask_size(write_mask);

        if (shader_glsl_get_version(gl_info) >= 130 || gl_info->supported[EXT_GPU_SHADER4])
        {
            if (mask_size > 1)
                shader_addline(buffer, "ivec%d(round(%s)));\n", mask_size, src0_param.param_str);
            else
                shader_addline(buffer, "int(round(%s)));\n", src0_param.param_str);
        }
        else
        {
            if (mask_size > 1)
                shader_addline(buffer, "ivec%d(floor(abs(%s) + vec%d(0.5)) * sign(%s)));\n",
                        mask_size, src0_param.param_str, mask_size, src0_param.param_str);
            else
                shader_addline(buffer, "int(floor(abs(%s) + 0.5) * sign(%s)));\n",
                        src0_param.param_str, src0_param.param_str);
        }
    }
    else
    {
        shader_addline(buffer, "%s);\n", src0_param.param_str);
    }
}

/* Process the dot product operators DP3 and DP4 in GLSL (dst = dot(src0, src1)) */
static void shader_glsl_dot(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    DWORD dst_write_mask, src_write_mask;
    unsigned int dst_size;

    dst_write_mask = shader_glsl_append_dst(buffer, ins);
    dst_size = shader_glsl_get_write_mask_size(dst_write_mask);

    /* dp4 works on vec4, dp3 on vec3, etc. */
    if (ins->handler_idx == WINED3DSIH_DP4)
        src_write_mask = WINED3DSP_WRITEMASK_ALL;
    else if (ins->handler_idx == WINED3DSIH_DP3)
        src_write_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    else
        src_write_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1;

    shader_glsl_add_src_param(ins, &ins->src[0], src_write_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], src_write_mask, &src1_param);

    /* WINESKIN: see shader_glsl_guard_inf(). */
    if (shader_glsl_zero_multiply(ins))
    {
        unsigned int src_size = shader_glsl_get_write_mask_size(src_write_mask);

        if (dst_size > 1)
            shader_addline(buffer, "vec%d(dot%d(%s, %s)));\n", dst_size, src_size,
                    src0_param.param_str, src1_param.param_str);
        else
            shader_addline(buffer, "dot%d(%s, %s));\n", src_size, src0_param.param_str, src1_param.param_str);
        return;
    }

    if (dst_size > 1) {
        shader_addline(buffer, "vec%d(dot(%s, %s)));\n", dst_size, src0_param.param_str, src1_param.param_str);
    } else {
        shader_addline(buffer, "dot(%s, %s));\n", src0_param.param_str, src1_param.param_str);
    }
}

/* Note that this instruction has some restrictions. The destination write mask
 * can't contain the w component, and the source swizzles have to be .xyzw */
static void shader_glsl_cross(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    char dst_mask[6];

    shader_glsl_get_write_mask(&ins->dst[0], dst_mask);
    shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], src_mask, &src1_param);
    shader_addline(ins->ctx->buffer, "cross(%s, %s)%s);\n", src0_param.param_str, src1_param.param_str, dst_mask);
}

/* WINESKIN: whether an application's geometry shader drops the primitives it
 * emits that are culled: without ARB_cull_distance (macOS) OpenGL doesn't.
 * Stream output gets the culled primitives too, so a shader with stream
 * output draws them. */
static bool shader_glsl_gs_has_cull(const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader)
{
    return !gl_info->supported[ARB_CULL_DISTANCE] && shader->reg_maps.cull_distance_mask && !shader->u.gs.so_desc;
}

/* WINESKIN: the most vertices a geometry shader emits that culls the
 * triangles of strips of "count" vertices in all
 * (shader_glsl_generate_cull_functions()): a strip that is left and started
 * again takes up to twice its vertices, within OpenGL's limits. */
static unsigned int shader_glsl_cull_max_vertices(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, unsigned int count)
{
    unsigned int i, limit, components = 4 + wined3d_popcount(shader->reg_maps.clip_distance_mask);

    for (i = 0; i < shader->output_signature.element_count; ++i)
    {
        if (!shader->output_signature.elements[i].stream_idx)
            components += wined3d_popcount(shader->output_signature.elements[i].mask & WINED3DSP_WRITEMASK_ALL);
    }
    limit = min(gl_info->limits.gs_output_vertices, gl_info->limits.gs_total_output_components / components);
    if (2 * count <= limit)
        return 2 * count;
    FIXME("Emitting %u of up to %u vertices for strips with culled triangles.\n", max(count, limit), 2 * count);
    return max(count, limit);
}

/* WINESKIN: the condition that the primitive whose vertices' output registers
 * are in the arrays v0, v1 and v2 is culled: one of its cull distances is
 * negative at every vertex. */
static void shader_glsl_append_culled(struct wined3d_string_buffer *buffer, const struct wined3d_shader *shader,
        unsigned int reg_count, const char *v0, const char *v1, const char *v2)
{
    const struct wined3d_shader_signature *signature = &shader->output_signature;
    unsigned int i, c;

    shader_addline(buffer, "(false");
    for (i = 0; i < signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &signature->elements[i];

        if (e->stream_idx || e->sysval_semantic != WINED3D_SV_CULL_DISTANCE || e->register_idx >= reg_count)
            continue;
        for (c = 0; c < 4; ++c)
        {
            if (e->mask & (WINED3DSP_WRITEMASK_0 << c))
                shader_addline(buffer, "\n        || (%s[%u].%c < 0.0 && %s[%u].%c < 0.0 && %s[%u].%c < 0.0)",
                        v0, e->register_idx, "xyzw"[c], v1, e->register_idx, "xyzw"[c],
                        v2, e->register_idx, "xyzw"[c]);
        }
    }
    shader_addline(buffer, ")");
}

static void shader_glsl_cut(const struct wined3d_shader_instruction *ins)
{
    unsigned int stream = ins->handler_idx == WINED3DSIH_CUT ? 0 : ins->src[0].reg.idx[0].offset;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data; /* WINESKIN */

    /* WINESKIN: see shader_glsl_emit(). */
    if (!stream && priv->cur_gs_args && priv->cur_gs_args->forced_samples > 1
            && !is_rasterization_disabled(ins->ctx->shader))
        shader_addline(ins->ctx->buffer, "tir_count = 0;\n");
    else if (!stream && priv->cur_gs_args && priv->cur_gs_args->depth_bias)
        shader_addline(ins->ctx->buffer, "db_count = 0;\n");
    else if (!stream && priv->gs_culls)
        shader_addline(ins->ctx->buffer, "cull_cut();\n");
    else if (!stream)
        shader_addline(ins->ctx->buffer, "EndPrimitive();\n");
    else /* WINESKIN */
        shader_addline(ins->ctx->buffer, "EndStreamPrimitive(%u);\n", stream);
}

/* Process the WINED3DSIO_POW instruction in GLSL (dst = |src0|^src1)
 * Src0 and src1 are scalars. Note that D3D uses the absolute of src0, while
 * GLSL uses the value as-is. */
static void shader_glsl_pow(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    DWORD dst_write_mask;
    unsigned int dst_size;

    dst_write_mask = shader_glsl_append_dst(buffer, ins);
    dst_size = shader_glsl_get_write_mask_size(dst_write_mask);

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0, &src1_param);

    /* WINESKIN: see shader_glsl_guard_inf(). */
    if (shader_glsl_guard_inf(ins))
    {
        const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
        static const float max_float = FLT_MAX;

        if (dst_size > 1)
            shader_addline(buffer, "vec%u(", dst_size);
        shader_addline(buffer, "%s == 0.0 ? 1.0 : min(pow(abs(%s), %s), ",
                src1_param.param_str, src0_param.param_str, src1_param.param_str);
        shader_glsl_append_imm_vec(buffer, &max_float, 1, priv->gl_info);
        shader_addline(buffer, dst_size > 1 ? ")));\n" : "));\n");
        return;
    }

    if (dst_size > 1)
    {
        shader_addline(buffer, "vec%u(%s == 0.0 ? 1.0 : pow(abs(%s), %s)));\n",
                dst_size, src1_param.param_str, src0_param.param_str, src1_param.param_str);
    }
    else
    {
        shader_addline(buffer, "%s == 0.0 ? 1.0 : pow(abs(%s), %s));\n",
                src1_param.param_str, src0_param.param_str, src1_param.param_str);
    }
}

/* Map the opcode 1-to-1 to the GL code (arg->dst = instruction(src0, src1, ...) */
static void shader_glsl_map2gl(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src_param;
    const char *instruction;
    DWORD write_mask;
    unsigned i;

    /* Determine the GLSL function to use based on the opcode */
    /* TODO: Possibly make this a table for faster lookups */
    switch (ins->handler_idx)
    {
        case WINED3DSIH_ABS: instruction = "abs"; break;
        case WINED3DSIH_BFREV: instruction = "bitfieldReverse"; break;
        case WINED3DSIH_COUNTBITS: instruction = "bitCount"; break;
        case WINED3DSIH_DSX: instruction = "dFdx"; break;
        case WINED3DSIH_DSX_COARSE: instruction = "dFdxCoarse"; break;
        case WINED3DSIH_DSX_FINE: instruction = "dFdxFine"; break;
        case WINED3DSIH_DSY: instruction = "dFdy"; break;
        case WINED3DSIH_DSY_COARSE: instruction = "dFdyCoarse"; break;
        case WINED3DSIH_DSY_FINE: instruction = "dFdyFine"; break;
        case WINED3DSIH_FIRSTBIT_HI: instruction = "findMSB"; break;
        case WINED3DSIH_FIRSTBIT_LO: instruction = "findLSB"; break;
        case WINED3DSIH_FIRSTBIT_SHI: instruction = "findMSB"; break;
        case WINED3DSIH_FRC: instruction = "fract"; break;
        case WINED3DSIH_IMAX: instruction = "max"; break;
        case WINED3DSIH_IMIN: instruction = "min"; break;
        case WINED3DSIH_MAX: instruction = "max"; break;
        case WINED3DSIH_MIN: instruction = "min"; break;
        case WINED3DSIH_ROUND_NE: instruction = "roundEven"; break;
        case WINED3DSIH_ROUND_NI: instruction = "floor"; break;
        case WINED3DSIH_ROUND_PI: instruction = "ceil"; break;
        case WINED3DSIH_ROUND_Z: instruction = "trunc"; break;
        case WINED3DSIH_SQRT: instruction = "sqrt"; break;
        case WINED3DSIH_UMAX: instruction = "max"; break;
        case WINED3DSIH_UMIN: instruction = "min"; break;
        default: instruction = "";
            ERR("Opcode %s not yet handled in GLSL.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
            break;
    }

    write_mask = shader_glsl_append_dst(buffer, ins);

    /* In D3D bits are numbered from the most significant bit. WINESKIN: and with no bit found the result
     * is ~0u, as from findLSB(); 31 - findMSB() is then 32, which the second term turns into -1. */
    if (ins->handler_idx == WINED3DSIH_FIRSTBIT_HI || ins->handler_idx == WINED3DSIH_FIRSTBIT_SHI)
    {
        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);
        shader_addline(buffer, "(31 - findMSB(%s)) | -((31 - findMSB(%s)) >> 5));\n",
                src_param.param_str, src_param.param_str);
        return;
    }
    shader_addline(buffer, "%s(", instruction);

    if (ins->src_count)
    {
        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);
        shader_addline(buffer, "%s", src_param.param_str);
        for (i = 1; i < ins->src_count; ++i)
        {
            shader_glsl_add_src_param(ins, &ins->src[i], write_mask, &src_param);
            shader_addline(buffer, ", %s", src_param.param_str);
        }
    }

    shader_addline(buffer, "));\n");
}

static void shader_glsl_float16(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_shader_dst_param dst;
    struct glsl_src_param src;
    DWORD write_mask;
    const char *fmt;
    unsigned int i;

    char mask_char[6];
    BOOL tmp_dst;

    fmt = ins->handler_idx == WINED3DSIH_F16TOF32
            ? "unpackHalf2x16(%s).x);\n" : "packHalf2x16(vec2(%s, 0.0)));\n";

    /* WINESKIN: each component converts on its own, so when the destination is also the source, the results
     * go through tmp0 and the components read later still see the source. */
    tmp_dst = ins->dst[0].reg.type == ins->src[0].reg.type
            && ins->dst[0].reg.idx[0].offset == ins->src[0].reg.idx[0].offset;

    dst = ins->dst[0];
    for (i = 0; i < 4; ++i)
    {
        dst.write_mask = ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << i);
        if (tmp_dst)
        {
            if (!(write_mask = shader_glsl_get_write_mask(&dst, mask_char)))
                continue;
            shader_addline(ins->ctx->buffer, "tmp0%s = %s(", mask_char,
                    ins->handler_idx == WINED3DSIH_F16TOF32 ? "" : "uintBitsToFloat");
        }
        else if (!(write_mask = shader_glsl_append_dst_ext(ins->ctx->buffer, ins,
                &dst, 0, dst.reg.data_type)))
            continue;

        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src);
        shader_addline(ins->ctx->buffer, fmt, src.param_str);
    }

    if (tmp_dst)
    {
        shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &ins->dst[0], 0, WINED3D_DATA_FLOAT);
        shader_glsl_get_write_mask(&ins->dst[0], mask_char);
        shader_addline(ins->ctx->buffer, "tmp0%s);\n", mask_char);
    }
}

static void shader_glsl_bitwise_op(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct wined3d_shader_dst_param dst;
    struct glsl_src_param src[4];
    const char *instruction;
    BOOL tmp_dst = FALSE;
    char mask_char[6];
    unsigned int i, j;
    DWORD write_mask;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_BFI:  instruction = "bitfieldInsert";  break;
        case WINED3DSIH_IBFE: instruction = "bitfieldExtract"; break;
        case WINED3DSIH_UBFE: instruction = "bitfieldExtract"; break;
        default:
            ERR("Unhandled opcode %#x.\n", ins->handler_idx);
            return;
    }

    for (i = 0; i < ins->src_count; ++i)
    {
        if (ins->dst[0].reg.idx[0].offset == ins->src[i].reg.idx[0].offset
                && ins->dst[0].reg.type == ins->src[i].reg.type)
            tmp_dst = TRUE;
    }

    dst = ins->dst[0];
    for (i = 0; i < 4; ++i)
    {
        dst.write_mask = ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << i);
        if (tmp_dst && (write_mask = shader_glsl_get_write_mask(&dst, mask_char)))
            shader_addline(buffer, "tmp0%s = %sBitsToFloat(", mask_char,
                    dst.reg.data_type == WINED3D_DATA_INT ? "int" : "uint");
        else if (!(write_mask = shader_glsl_append_dst_ext(buffer, ins, &dst, 0, dst.reg.data_type)))
            continue;

        for (j = 0; j < ins->src_count; ++j)
            shader_glsl_add_src_param(ins, &ins->src[j], write_mask, &src[j]);
        shader_addline(buffer, "%s(", instruction);
        for (j = 0; j < ins->src_count - 2; ++j)
            shader_addline(buffer, "%s, ", src[ins->src_count - j - 1].param_str);
        /* WINESKIN: D3D takes the bits that exist when offset + width passes bit 31; GLSL leaves that
         * undefined. */
        shader_addline(buffer, "%s & 0x1f, min(%s & 0x1f, 32 - (%s & 0x1f))));\n",
                src[1].param_str, src[0].param_str, src[1].param_str);
    }

    if (tmp_dst)
    {
        shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, WINED3D_DATA_FLOAT);
        shader_glsl_get_write_mask(&ins->dst[0], mask_char);
        shader_addline(buffer, "tmp0%s);\n", mask_char);
    }
}

static void shader_glsl_nop(const struct wined3d_shader_instruction *ins) {}

static void shader_glsl_nrm(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src_param;
    unsigned int mask_size;
    DWORD write_mask;
    char dst_mask[6];

    write_mask = shader_glsl_get_write_mask(ins->dst, dst_mask);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);

    if (mask_size > 3)
        shader_addline(buffer, "tmp0.x = dot(vec3(%s), vec3(%s));\n",
                src_param.param_str, src_param.param_str);
    else
        shader_addline(buffer, "tmp0.x = dot(%s, %s);\n",
                src_param.param_str, src_param.param_str);
    shader_glsl_append_dst(buffer, ins);

    shader_addline(buffer, "tmp0.x == 0.0 ? %s : (%s * inversesqrt(tmp0.x)));\n",
            src_param.param_str, src_param.param_str);
}

static void shader_glsl_scalar_op(const struct wined3d_shader_instruction *ins)
{
    DWORD shader_version = WINED3D_SHADER_VERSION(ins->ctx->reg_maps->shader_version.major,
            ins->ctx->reg_maps->shader_version.minor);
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    const char *prefix, *suffix;
    unsigned int dst_size;
    DWORD dst_write_mask;

    dst_write_mask = shader_glsl_append_dst(buffer, ins);
    dst_size = shader_glsl_get_write_mask_size(dst_write_mask);

    if (shader_version < WINED3D_SHADER_VERSION(4, 0))
        dst_write_mask = WINED3DSP_WRITEMASK_3;

    shader_glsl_add_src_param(ins, &ins->src[0], dst_write_mask, &src0_param);

    /* WINESKIN: see shader_glsl_guard_inf(). */
    if (shader_glsl_guard_inf(ins) && shader_glsl_scalar_op_guarded(ins, dst_size, src0_param.param_str))
        return;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_EXP:
        case WINED3DSIH_EXPP:
            prefix = "exp2(";
            suffix = ")";
            break;

        case WINED3DSIH_LOG:
        case WINED3DSIH_LOGP:
            prefix = "log2(abs(";
            suffix = "))";
            break;

        case WINED3DSIH_RCP:
            prefix = "1.0 / ";
            suffix = "";
            break;

        case WINED3DSIH_RSQ:
            prefix = "inversesqrt(abs(";
            suffix = "))";
            break;

        default:
            prefix = "";
            suffix = "";
            FIXME("Unhandled instruction %#x.\n", ins->handler_idx);
            break;
    }

    if (dst_size > 1 && shader_version < WINED3D_SHADER_VERSION(4, 0))
        shader_addline(buffer, "vec%u(%s%s%s));\n", dst_size, prefix, src0_param.param_str, suffix);
    else
        shader_addline(buffer, "%s%s%s);\n", prefix, src0_param.param_str, suffix);
}

/** Process the WINED3DSIO_EXPP instruction in GLSL:
 * For shader model 1.x, do the following (and honor the writemask, so use a temporary variable):
 *   dst.x = 2^(floor(src))
 *   dst.y = src - floor(src)
 *   dst.z = 2^src   (partial precision is allowed, but optional)
 *   dst.w = 1.0;
 * For 2.0 shaders, just do this (honoring writemask and swizzle):
 *   dst = 2^src;    (partial precision is allowed, but optional)
 */
static void shader_glsl_expp(const struct wined3d_shader_instruction *ins)
{
    if (ins->ctx->reg_maps->shader_version.major < 2)
    {
        struct glsl_src_param src_param;
        char dst_mask[6];

        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_3, &src_param);

        shader_addline(ins->ctx->buffer, "tmp0.x = exp2(floor(%s));\n", src_param.param_str);
        shader_addline(ins->ctx->buffer, "tmp0.y = %s - floor(%s);\n", src_param.param_str, src_param.param_str);
        shader_addline(ins->ctx->buffer, "tmp0.z = exp2(%s);\n", src_param.param_str);
        shader_addline(ins->ctx->buffer, "tmp0.w = 1.0;\n");

        shader_glsl_append_dst(ins->ctx->buffer, ins);
        shader_glsl_get_write_mask(&ins->dst[0], dst_mask);
        shader_addline(ins->ctx->buffer, "tmp0%s);\n", dst_mask);
        return;
    }

    shader_glsl_scalar_op(ins);
}

static void shader_glsl_cast(const struct wined3d_shader_instruction *ins,
        const char *vector_constructor, const char *scalar_constructor)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src_param;
    unsigned int mask_size;
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);

    if (mask_size > 1)
        shader_addline(buffer, "%s%u(%s));\n", vector_constructor, mask_size, src_param.param_str);
    else
        shader_addline(buffer, "%s(%s));\n", scalar_constructor, src_param.param_str);
}

static void shader_glsl_to_int(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src_param;
    unsigned int mask_size;
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);

    if (mask_size > 1)
        shader_addline(buffer, "mix(mix(ivec%u(max(%s, vec%u(-2147483648.0))), ivec%u(0x7fffffff), greaterThanEqual(%s, vec%u(2147483648.0))), ivec%u(0), isnan(%s)));\n",
                mask_size, src_param.param_str, mask_size, mask_size, src_param.param_str, mask_size, mask_size, src_param.param_str);
    else
        shader_addline(buffer, "mix(mix(int(max(%s, -2147483648.0)), 0x7fffffff, %s >= 2147483648.0), 0, isnan(%s)));\n",
                src_param.param_str, src_param.param_str, src_param.param_str);
}

static void shader_glsl_to_uint(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src_param;
    unsigned int mask_size;
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);

    if (mask_size > 1)
        shader_addline(buffer, "mix(uvec%u(max(%s, vec%u(0.0))), uvec%u(0xffffffffu), greaterThanEqual(%s, vec%u(4294967296.0))));\n",
                mask_size, src_param.param_str, mask_size, mask_size, src_param.param_str, mask_size);
    else
        shader_addline(buffer, "mix(uint(max(%s, 0.0)), 0xffffffffu, %s >= 4294967296.0));\n",
                src_param.param_str, src_param.param_str);
}

/* WINESKIN: NVIDIA's GLSL compiler on OS X 10.9 takes float(floatBitsToInt(x)) and
 * float(floatBitsToUint(x)) of the same x for one value, the one it meets first: after a utof of a
 * register an itof of that register converts its bits as unsigned (-513 becomes 4294966783), and after
 * an itof a utof converts them as signed (~/WineskinTests/perf/tools/itofbug). Shifts, comparisons,
 * divisions and max() of both kinds are kept apart. The integer of an itof gets wined3d_nan_guard (an
 * unset uniform: 0, see shader_glsl_imm_has_nan_bits()) or'ed in, which makes it a value of its own. */
static void shader_glsl_to_float(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src_param;
    unsigned int mask_size;
    DWORD write_mask;

    /* WINESKIN: an itof where wined3d_nan_guard is declared, see above; OpenCL kernels (glsl_cl.h) have
     * no such uniform and another compiler. */
    if (ins->handler_idx != WINED3DSIH_ITOF || ins->ctx->reg_maps->shader_version.major < 4
            || ((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cl_key)
    {
        shader_glsl_cast(ins, "vec", "float");
        return;
    }

    write_mask = shader_glsl_append_dst(buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src_param);

    if (mask_size > 1)
        shader_addline(buffer, "vec%u(%s | wined3d_nan_guard));\n", mask_size, src_param.param_str);
    else
        shader_addline(buffer, "float(%s | wined3d_nan_guard));\n", src_param.param_str);
    // shader_glsl_cast(ins, "vec", "float");
}

/** Process signed comparison opcodes in GLSL. */
static void shader_glsl_compare(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    DWORD write_mask;
    unsigned int mask_size;

    write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);

    if (mask_size > 1) {
        const char *compare;

        switch(ins->handler_idx)
        {
            case WINED3DSIH_SLT: compare = "lessThan"; break;
            case WINED3DSIH_SGE: compare = "greaterThanEqual"; break;
            default: compare = "";
                FIXME("Can't handle opcode %s.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
        }

        shader_addline(ins->ctx->buffer, "vec%d(%s(%s, %s)));\n", mask_size, compare,
                src0_param.param_str, src1_param.param_str);
    } else {
        switch(ins->handler_idx)
        {
            case WINED3DSIH_SLT:
                /* Step(src0, src1) is not suitable here because if src0 == src1 SLT is supposed,
                 * to return 0.0 but step returns 1.0 because step is not < x
                 * An alternative is a bvec compare padded with an unused second component.
                 * step(src1 * -1.0, src0 * -1.0) is not an option because it suffers from the same
                 * issue. Playing with not() is not possible either because not() does not accept
                 * a scalar.
                 */
                shader_addline(ins->ctx->buffer, "(%s < %s) ? 1.0 : 0.0);\n",
                        src0_param.param_str, src1_param.param_str);
                break;
            case WINED3DSIH_SGE:
                /* Here we can use the step() function and safe a conditional */
                shader_addline(ins->ctx->buffer, "step(%s, %s));\n", src1_param.param_str, src0_param.param_str);
                break;
            default:
                FIXME("Can't handle opcode %s.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
        }

    }
}

/* WINESKIN: the temporaries a copy into a typed temporary goes through when its destination is one of its sources:
 * itmp0/itmp1 or utmp0/utmp1 (shader_generate_glsl_declarations()), tmp0/tmp1 for floats. */
static const char *shader_glsl_copy_tmp_prefix(enum wined3d_data_type type)
{
    return type == WINED3D_DATA_INT ? "i" : type == WINED3D_DATA_UINT ? "u" : "";
}

static void shader_glsl_swapc(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct wined3d_shader_dst_param dst[2];
    struct glsl_src_param src[3];
    unsigned int i, j, k;
    char mask_char[6];
    DWORD write_mask;
    BOOL tmp_dst[2];
    enum wined3d_data_type copy_type[2]; /* WINESKIN: see shader_glsl_conditional_move() */

    for (i = 0; i < ins->dst_count; ++i)
    {
        copy_type[i] = shader_glsl_temp_data_type(ins->ctx, &ins->dst[i].reg);
        tmp_dst[i] = FALSE;
        for (j = 0; j < ins->src_count; ++j)
        {
            if (ins->dst[i].reg.idx[0].offset == ins->src[j].reg.idx[0].offset
                    && ins->dst[i].reg.type == ins->src[j].reg.type)
                tmp_dst[i] = TRUE;
        }
    }

    dst[0] = ins->dst[0];
    dst[1] = ins->dst[1];
    for (i = 0; i < 4; ++i)
    {
        for (j = 0; j < ARRAY_SIZE(dst); ++j)
        {
            dst[j].write_mask = ins->dst[j].write_mask & (WINED3DSP_WRITEMASK_0 << i);
            if (tmp_dst[j] && (write_mask = shader_glsl_get_write_mask(&dst[j], mask_char)))
                shader_addline(buffer, "%stmp%u%s = (", shader_glsl_copy_tmp_prefix(copy_type[j]), j, mask_char);
            else if (!(write_mask = shader_glsl_append_dst_ext(buffer, ins, &dst[j], j,
                    copy_type[j] != WINED3D_DATA_FLOAT ? copy_type[j] : dst[j].reg.data_type)))
                continue;

            for (k = 0; k < ARRAY_SIZE(src); ++k)
                shader_glsl_add_src_param_ext(ins->ctx, &ins->src[k], write_mask, &src[k],
                        k && copy_type[j] != WINED3D_DATA_FLOAT ? copy_type[j] : ins->src[k].reg.data_type);

            shader_addline(buffer, "%sbool(%s) ? %s : %s);\n", !j ? "!" : "",
                    src[0].param_str, src[1].param_str, src[2].param_str);
        }
    }

    for (i = 0; i < ARRAY_SIZE(tmp_dst); ++i)
    {
        if (tmp_dst[i])
        {
            shader_glsl_get_write_mask(&ins->dst[i], mask_char);
            shader_glsl_append_dst_ext(buffer, ins, &ins->dst[i], i,
                    copy_type[i] != WINED3D_DATA_FLOAT ? copy_type[i] : ins->dst[i].reg.data_type);
            shader_addline(buffer, "%stmp%u%s);\n", shader_glsl_copy_tmp_prefix(copy_type[i]), i, mask_char);
        }
    }
}

static void shader_glsl_conditional_move(const struct wined3d_shader_instruction *ins)
{
    const char *condition_prefix, *condition_suffix;
    struct wined3d_shader_dst_param dst;
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct glsl_src_param src2_param;
    BOOL temp_destination = FALSE;
    DWORD cmp_channel = 0;
    enum wined3d_data_type copy_type; /* WINESKIN */
    unsigned int i, j;
    char mask_char[6];
    DWORD write_mask;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_CMP:
            condition_prefix = "";
            condition_suffix = " >= 0.0";
            break;

        case WINED3DSIH_CND:
            condition_prefix = "";
            condition_suffix = " > 0.5";
            break;

        case WINED3DSIH_MOVC:
            condition_prefix = "bool(";
            condition_suffix = ")";
            break;

        default:
            FIXME("Unhandled instruction %#x.\n", ins->handler_idx);
            condition_prefix = "<unhandled prefix>";
            condition_suffix = "<unhandled suffix>";
            break;
    }

    /* WINESKIN: a movc into a typed temporary (shader_glsl_temp_data_type()) moves its values in that type. */
    copy_type = ins->handler_idx == WINED3DSIH_MOVC ? shader_glsl_temp_data_type(ins->ctx, &ins->dst[0].reg)
            : WINED3D_DATA_FLOAT;

    if (shader_is_scalar(&ins->dst[0].reg) || shader_is_scalar(&ins->src[0].reg))
    {
        write_mask = shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &ins->dst[0], 0,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : ins->dst[0].reg.data_type);
        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
        shader_glsl_add_src_param_ext(ins->ctx, &ins->src[1], write_mask, &src1_param,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : ins->src[1].reg.data_type);
        shader_glsl_add_src_param_ext(ins->ctx, &ins->src[2], write_mask, &src2_param,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : ins->src[2].reg.data_type);

        shader_addline(ins->ctx->buffer, "%s%s%s ? %s : %s);\n",
                condition_prefix, src0_param.param_str, condition_suffix,
                src1_param.param_str, src2_param.param_str);
        return;
    }

    dst = ins->dst[0];

    /* Splitting the instruction up in multiple lines imposes a problem:
     * The first lines may overwrite source parameters of the following lines.
     * Deal with that by using a temporary destination register if needed.
     * WINESKIN: only when there is more than one line, one for each channel of
     * the condition that a written component reads; a single line reads its
     * sources before it writes. */
    for (i = 0, j = 0; i < 4; ++i)
    {
        DWORD channel_mask = 0, k;

        for (k = 0; k < 4; ++k)
            if (shader_glsl_swizzle_get_component(ins->src[0].swizzle, k) == i)
                channel_mask |= WINED3DSP_WRITEMASK_0 << k;
        if (ins->dst[0].write_mask & channel_mask)
            ++j;
    }
    if (j > 1 && ((ins->src[0].reg.idx[0].offset == dst.reg.idx[0].offset
                && ins->src[0].reg.type == dst.reg.type)
            || (ins->src[1].reg.idx[0].offset == dst.reg.idx[0].offset
                && ins->src[1].reg.type == dst.reg.type)
            || (ins->src[2].reg.idx[0].offset == dst.reg.idx[0].offset
                && ins->src[2].reg.type == dst.reg.type)))
        temp_destination = TRUE;

    /* Cycle through all source0 channels. */
    for (i = 0; i < 4; ++i)
    {
        write_mask = 0;
        /* Find the destination channels which use the current source0 channel. */
        for (j = 0; j < 4; ++j)
        {
            if (shader_glsl_swizzle_get_component(ins->src[0].swizzle, j) == i)
            {
                write_mask |= WINED3DSP_WRITEMASK_0 << j;
                cmp_channel = WINED3DSP_WRITEMASK_0 << j;
            }
        }
        dst.write_mask = ins->dst[0].write_mask & write_mask;

        if (temp_destination)
        {
            if (!(write_mask = shader_glsl_get_write_mask(&dst, mask_char)))
                continue;
            shader_addline(ins->ctx->buffer, "%stmp0%s = (", shader_glsl_copy_tmp_prefix(copy_type), mask_char);
        }
        else if (!(write_mask = shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &dst, 0,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : dst.reg.data_type)))
            continue;

        shader_glsl_add_src_param(ins, &ins->src[0], cmp_channel, &src0_param);
        shader_glsl_add_src_param_ext(ins->ctx, &ins->src[1], write_mask, &src1_param,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : ins->src[1].reg.data_type);
        shader_glsl_add_src_param_ext(ins->ctx, &ins->src[2], write_mask, &src2_param,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : ins->src[2].reg.data_type);

        shader_addline(ins->ctx->buffer, "%s%s%s ? %s : %s);\n",
                condition_prefix, src0_param.param_str, condition_suffix,
                src1_param.param_str, src2_param.param_str);
    }

    if (temp_destination)
    {
        shader_glsl_get_write_mask(&ins->dst[0], mask_char);
        shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &ins->dst[0], 0,
                copy_type != WINED3D_DATA_FLOAT ? copy_type : ins->dst[0].reg.data_type);
        shader_addline(ins->ctx->buffer, "%stmp0%s);\n", shader_glsl_copy_tmp_prefix(copy_type), mask_char);
    }
}

/** Process the CND opcode in GLSL (dst = (src0 > 0.5) ? src1 : src2) */
/* For ps 1.1-1.3, only a single component of src0 is used. For ps 1.4
 * the compare is done per component of src0. */
static void shader_glsl_cnd(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct glsl_src_param src2_param;
    DWORD write_mask;
    DWORD shader_version = WINED3D_SHADER_VERSION(ins->ctx->reg_maps->shader_version.major,
            ins->ctx->reg_maps->shader_version.minor);

    if (shader_version < WINED3D_SHADER_VERSION(1, 4))
    {
        write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
        shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
        shader_glsl_add_src_param(ins, &ins->src[2], write_mask, &src2_param);

        if (ins->coissue && ins->dst->write_mask != WINED3DSP_WRITEMASK_3)
            shader_addline(ins->ctx->buffer, "%s /* COISSUE! */);\n", src1_param.param_str);
        else
            shader_addline(ins->ctx->buffer, "%s > 0.5 ? %s : %s);\n",
                    src0_param.param_str, src1_param.param_str, src2_param.param_str);
        return;
    }

    shader_glsl_conditional_move(ins);
}

/** GLSL code generation for WINED3DSIO_MAD: Multiply the first 2 opcodes, then add the last */
static void shader_glsl_mad(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct glsl_src_param src2_param;
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
    shader_glsl_add_sum_param(ins, 2, write_mask, &src2_param); /* WINESKIN */
    /* WINESKIN: see shader_glsl_guard_inf(). */
    if (shader_glsl_zero_multiply(ins))
    {
        shader_addline(ins->ctx->buffer, "mul%d(%s, %s) + %s);\n", shader_glsl_get_write_mask_size(write_mask),
                src0_param.param_str, src1_param.param_str, src2_param.param_str);
        return;
    }
    shader_addline(ins->ctx->buffer, "(%s * %s) + %s);\n",
            src0_param.param_str, src1_param.param_str, src2_param.param_str);
}

/* Handles transforming all WINED3DSIO_M?x? opcodes for
   Vertex shaders to GLSL codes */
static void shader_glsl_mnxn(const struct wined3d_shader_instruction *ins)
{
    int i;
    int nComponents = 0;
    struct wined3d_shader_dst_param tmp_dst = {{0}};
    struct wined3d_shader_src_param tmp_src[2] = {{{0}}};
    struct wined3d_shader_instruction tmp_ins;

    memset(&tmp_ins, 0, sizeof(tmp_ins));

    /* Set constants for the temporary argument */
    tmp_ins.ctx = ins->ctx;
    tmp_ins.dst_count = 1;
    tmp_ins.dst = &tmp_dst;
    tmp_ins.src_count = 2;
    tmp_ins.src = tmp_src;

    switch(ins->handler_idx)
    {
        case WINED3DSIH_M4x4:
            nComponents = 4;
            tmp_ins.handler_idx = WINED3DSIH_DP4;
            break;
        case WINED3DSIH_M4x3:
            nComponents = 3;
            tmp_ins.handler_idx = WINED3DSIH_DP4;
            break;
        case WINED3DSIH_M3x4:
            nComponents = 4;
            tmp_ins.handler_idx = WINED3DSIH_DP3;
            break;
        case WINED3DSIH_M3x3:
            nComponents = 3;
            tmp_ins.handler_idx = WINED3DSIH_DP3;
            break;
        case WINED3DSIH_M3x2:
            nComponents = 2;
            tmp_ins.handler_idx = WINED3DSIH_DP3;
            break;
        default:
            break;
    }

    tmp_dst = ins->dst[0];
    tmp_src[0] = ins->src[0];
    tmp_src[1] = ins->src[1];
    for (i = 0; i < nComponents; ++i)
    {
        tmp_dst.write_mask = WINED3DSP_WRITEMASK_0 << i;
        shader_glsl_dot(&tmp_ins);
        ++tmp_src[1].reg.idx[0].offset;
    }
}

/**
    The LRP instruction performs a component-wise linear interpolation
    between the second and third operands using the first operand as the
    blend factor.  Equation:  (dst = src2 + src0 * (src1 - src2))
    This is equivalent to mix(src2, src1, src0);
*/
static void shader_glsl_lrp(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct glsl_src_param src2_param;
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);

    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], write_mask, &src1_param);
    shader_glsl_add_src_param(ins, &ins->src[2], write_mask, &src2_param);

    shader_addline(ins->ctx->buffer, "mix(%s, %s, %s));\n",
            src2_param.param_str, src1_param.param_str, src0_param.param_str);
}

/** Process the WINED3DSIO_LIT instruction in GLSL:
 * dst.x = dst.w = 1.0
 * dst.y = (src0.x > 0) ? src0.x
 * dst.z = (src0.x > 0) ? ((src0.y > 0) ? pow(src0.y, src.w) : 0) : 0
 *                                        where src.w is clamped at +- 128
 */
static void shader_glsl_lit(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct glsl_src_param src3_param;
    char dst_mask[6];

    shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_get_write_mask(&ins->dst[0], dst_mask);

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_1, &src1_param);
    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_3, &src3_param);

    /* The sdk specifies the instruction like this
     * dst.x = 1.0;
     * if(src.x > 0.0) dst.y = src.x
     * else dst.y = 0.0.
     * if(src.x > 0.0 && src.y > 0.0) dst.z = pow(src.y, power);
     * else dst.z = 0.0;
     * dst.w = 1.0;
     * (where power = src.w clamped between -128 and 128)
     *
     * Obviously that has quite a few conditionals in it which we don't like. So the first step is this:
     * dst.x = 1.0                                  ... No further explanation needed
     * dst.y = max(src.y, 0.0);                     ... If x < 0.0, use 0.0, otherwise x. Same as the conditional
     * dst.z = x > 0.0 ? pow(max(y, 0.0), p) : 0;   ... 0 ^ power is 0, and otherwise we use y anyway
     * dst.w = 1.0.                                 ... Nothing fancy.
     *
     * So we still have one conditional in there. So do this:
     * dst.z = pow(max(0.0, src.y) * step(0.0, src.x), power);
     *
     * step(0.0, x) will return 1 if src.x > 0.0, and 0 otherwise. So if y is 0 we get pow(0.0 * 1.0, power),
     * which sets dst.z to 0. If y > 0, but x = 0.0, we get pow(y * 0.0, power), which results in 0 too.
     * if both x and y are > 0, we get pow(y * 1.0, power), as it is supposed to.
     *
     * Unfortunately pow(0.0 ^ 0.0) returns NaN on most GPUs, but lit with src.y = 0 and src.w = 0 returns
     * a non-NaN value in dst.z. What we return doesn't matter, as long as it is not NaN. Return 0, which is
     * what all Windows HW drivers and GL_ARB_vertex_program's LIT do.
     */
    shader_addline(ins->ctx->buffer,
            "vec4(1.0, max(%s, 0.0), %s == 0.0 ? 0.0 : "
            "pow(max(0.0, %s) * step(0.0, %s), clamp(%s, -128.0, 128.0)), 1.0)%s);\n",
            src0_param.param_str, src3_param.param_str, src1_param.param_str,
            src0_param.param_str, src3_param.param_str, dst_mask);
}

/** Process the WINED3DSIO_DST instruction in GLSL:
 * dst.x = 1.0
 * dst.y = src0.x * src0.y
 * dst.z = src0.z
 * dst.w = src1.w
 */
static void shader_glsl_dst(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0y_param;
    struct glsl_src_param src0z_param;
    struct glsl_src_param src1y_param;
    struct glsl_src_param src1w_param;
    char dst_mask[6];

    shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_get_write_mask(&ins->dst[0], dst_mask);

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_1, &src0y_param);
    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_2, &src0z_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_1, &src1y_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_3, &src1w_param);

    shader_addline(ins->ctx->buffer, "vec4(1.0, %s * %s, %s, %s))%s;\n",
            src0y_param.param_str, src1y_param.param_str, src0z_param.param_str, src1w_param.param_str, dst_mask);
}

/** Process the WINED3DSIO_SINCOS instruction in GLSL:
 * VS 2.0 requires that specific cosine and sine constants be passed to this instruction so the hardware
 * can handle it.  But, these functions are built-in for GLSL, so we can just ignore the last 2 params.
 *
 * dst.x = cos(src0.?)
 * dst.y = sin(src0.?)
 * dst.z = dst.z
 * dst.w = dst.w
 */
static void shader_glsl_sincos(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    DWORD write_mask;

    if (ins->ctx->reg_maps->shader_version.major < 4)
    {
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);

        write_mask = shader_glsl_append_dst(buffer, ins);
        switch (write_mask)
        {
            case WINED3DSP_WRITEMASK_0:
                shader_addline(buffer, "cos(%s));\n", src0_param.param_str);
                break;

            case WINED3DSP_WRITEMASK_1:
                shader_addline(buffer, "sin(%s));\n", src0_param.param_str);
                break;

            case (WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1):
                shader_addline(buffer, "vec2(cos(%s), sin(%s)));\n",
                        src0_param.param_str, src0_param.param_str);
                break;

            default:
                ERR("Write mask should be .x, .y or .xy\n");
                break;
        }

        return;
    }

    if (ins->dst[0].reg.type != WINED3DSPR_NULL)
    {

        if (ins->dst[1].reg.type != WINED3DSPR_NULL)
        {
            char dst_mask[6];

            write_mask = shader_glsl_get_write_mask(&ins->dst[0], dst_mask);
            shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
            shader_addline(buffer, "tmp0%s = sin(%s);\n", dst_mask, src0_param.param_str);

            write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[1], 1, ins->dst[1].reg.data_type);
            shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
            shader_addline(buffer, "cos(%s));\n", src0_param.param_str);

            shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, ins->dst[0].reg.data_type);
            shader_addline(buffer, "tmp0%s);\n", dst_mask);
        }
        else
        {
            write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, ins->dst[0].reg.data_type);
            shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
            shader_addline(buffer, "sin(%s));\n", src0_param.param_str);
        }
    }
    else if (ins->dst[1].reg.type != WINED3DSPR_NULL)
    {
        write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[1], 1, ins->dst[1].reg.data_type);
        shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);
        shader_addline(buffer, "cos(%s));\n", src0_param.param_str);
    }
}

/* sgn in vs_2_0 has 2 extra parameters(registers for temporary storage) which we don't use
 * here. But those extra parameters require a dedicated function for sgn, since map2gl would
 * generate invalid code
 */
static void shader_glsl_sgn(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_add_src_param(ins, &ins->src[0], write_mask, &src0_param);

    shader_addline(ins->ctx->buffer, "sign(%s));\n", src0_param.param_str);
}

/** Process the WINED3DSIO_LOOP instruction in GLSL:
 * Start a for() loop where src1.y is the initial value of aL,
 *  increment aL by src1.z for a total of src1.x iterations.
 *  Need to use a temporary variable for this operation.
 */
/* FIXME: I don't think nested loops will work correctly this way. */
/* WINESKIN: the loops and switches an instruction is in (struct shader_glsl_ctx_priv's flow), see
 * shader_glsl_switch(). */
static bool shader_glsl_flow_push(struct shader_glsl_ctx_priv *priv, enum shader_glsl_flow_kind kind,
        unsigned int id)
{
    if (priv->flow_depth == ARRAY_SIZE(priv->flow))
    {
        FIXME("Control flow nested too deeply.\n");
        return false;
    }
    memset(&priv->flow[priv->flow_depth], 0, sizeof(priv->flow[priv->flow_depth]));
    priv->flow[priv->flow_depth].kind = kind;
    priv->flow[priv->flow_depth].id = id;
    ++priv->flow_depth;
    return true;
}

/* The depth, counted from 1, of the switch written as a loop that the instruction is directly in; 0 when it
 * is directly in a loop, in a GLSL switch statement or in neither. */
static unsigned int shader_glsl_flow_written_switch(const struct shader_glsl_ctx_priv *priv)
{
    return priv->flow_depth && priv->flow[priv->flow_depth - 1].kind == SHADER_GLSL_FLOW_WRITTEN_SWITCH
            ? priv->flow_depth : 0;
}

/* The depth, counted from 1, of the loop or switch written as a loop that a continue leaves: GLSL switch
 * statements pass it on. */
static unsigned int shader_glsl_flow_continue_target(const struct shader_glsl_ctx_priv *priv)
{
    unsigned int i;

    for (i = priv->flow_depth; i; --i)
    {
        if (priv->flow[i - 1].kind != SHADER_GLSL_FLOW_SWITCH)
            return i;
    }
    return 0;
}

static void shader_glsl_loop(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_shader_parser_state *state = ins->ctx->state;
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    const struct wined3d_shader *shader = ins->ctx->shader;
    const struct wined3d_shader_lconst *constant;
    struct wined3d_string_buffer *reg_name;
    const unsigned int *control_values = NULL;

    shader_glsl_flow_push(priv, SHADER_GLSL_FLOW_LOOP, 0); /* WINESKIN: see shader_glsl_switch() */
    if (ins->ctx->reg_maps->shader_version.major < 4)
    {
        /* Try to hardcode the loop control parameters if possible. Direct3D 9
         * class hardware doesn't support real varying indexing, but Microsoft
         * designed this feature for Shader model 2.x+. If the loop control is
         * known at compile time, the GLSL compiler can unroll the loop, and
         * replace indirect addressing with direct addressing. */
        if (ins->src[1].reg.type == WINED3DSPR_CONSTINT)
        {
            LIST_FOR_EACH_ENTRY(constant, &shader->constantsI, struct wined3d_shader_lconst, entry)
            {
                if (constant->idx == ins->src[1].reg.idx[0].offset)
                {
                    control_values = constant->value;
                    break;
                }
            }
        }

        if (control_values)
        {
            struct wined3d_shader_loop_control loop_control;
            loop_control.count = control_values[0];
            loop_control.start = control_values[1];
            loop_control.step = (int)control_values[2];

            if (loop_control.step > 0)
            {
                shader_addline(buffer, "for (aL%u = %u; aL%u < (%u * %d + %u); aL%u += %d)\n{\n",
                        state->current_loop_depth, loop_control.start,
                        state->current_loop_depth, loop_control.count, loop_control.step, loop_control.start,
                        state->current_loop_depth, loop_control.step);
            }
            else if (loop_control.step < 0)
            {
                shader_addline(buffer, "for (aL%u = %u; aL%u > (%u * %d + %u); aL%u += %d)\n{\n",
                        state->current_loop_depth, loop_control.start,
                        state->current_loop_depth, loop_control.count, loop_control.step, loop_control.start,
                        state->current_loop_depth, loop_control.step);
            }
            else
            {
                shader_addline(buffer, "for (aL%u = %u, tmpInt%u = 0; tmpInt%u < %u; tmpInt%u++)\n{\n",
                        state->current_loop_depth, loop_control.start, state->current_loop_depth,
                        state->current_loop_depth, loop_control.count,
                        state->current_loop_depth);
            }
        }
        else
        {
            reg_name = string_buffer_get(priv->string_buffers);
            shader_glsl_get_register_name(&ins->src[1].reg, ins->src[1].reg.data_type, reg_name, NULL, ins->ctx);

            shader_addline(buffer, "for (tmpInt%u = 0, aL%u = %s.y; tmpInt%u < %s.x; tmpInt%u++, aL%u += %s.z)\n{\n",
                    state->current_loop_depth, state->current_loop_reg, reg_name->buffer,
                    state->current_loop_depth, reg_name->buffer,
                    state->current_loop_depth, state->current_loop_reg, reg_name->buffer);

            string_buffer_release(priv->string_buffers, reg_name);

        }

        ++state->current_loop_reg;
    }
    else
    {
        shader_addline(buffer, "for (;;)\n{\n");
    }

    ++state->current_loop_depth;
}

static void shader_glsl_end(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_shader_parser_state *state = ins->ctx->state;

    shader_addline(ins->ctx->buffer, "}\n");

    if (ins->handler_idx == WINED3DSIH_ENDLOOP)
    {
        --state->current_loop_depth;
        --state->current_loop_reg;
    }

    if (ins->handler_idx == WINED3DSIH_ENDREP)
    {
        --state->current_loop_depth;
    }

    /* WINESKIN: see shader_glsl_switch() */
    if ((ins->handler_idx == WINED3DSIH_ENDLOOP || ins->handler_idx == WINED3DSIH_ENDREP) && priv->flow_depth
            && priv->flow[priv->flow_depth - 1].kind == SHADER_GLSL_FLOW_LOOP)
        --priv->flow_depth;
}

static void shader_glsl_rep(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_shader_parser_state *state = ins->ctx->state;
    const struct wined3d_shader *shader = ins->ctx->shader;
    const struct wined3d_shader_lconst *constant;
    struct glsl_src_param src0_param;
    const unsigned int *control_values = NULL;

    shader_glsl_flow_push(ins->ctx->backend_data, SHADER_GLSL_FLOW_LOOP, 0); /* WINESKIN: see shader_glsl_switch() */

    /* Try to hardcode local values to help the GLSL compiler to unroll and optimize the loop */
    if (ins->src[0].reg.type == WINED3DSPR_CONSTINT)
    {
        LIST_FOR_EACH_ENTRY(constant, &shader->constantsI, struct wined3d_shader_lconst, entry)
        {
            if (constant->idx == ins->src[0].reg.idx[0].offset)
            {
                control_values = constant->value;
                break;
            }
        }
    }

    if (control_values)
    {
        shader_addline(ins->ctx->buffer, "for (tmpInt%d = 0; tmpInt%d < %d; tmpInt%d++) {\n",
                state->current_loop_depth, state->current_loop_depth,
                control_values[0], state->current_loop_depth);
    }
    else
    {
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
        shader_addline(ins->ctx->buffer, "for (tmpInt%d = 0; tmpInt%d < %s; tmpInt%d++) {\n",
                state->current_loop_depth, state->current_loop_depth,
                src0_param.param_str, state->current_loop_depth);
    }

    ++state->current_loop_depth;
}

/* WINESKIN: macOS 10.9's GLSL compiler for the NVIDIA GPU miscompiles a break inside an if in a switch's
 * case: the statements after that if are left out, and the code of a later default is not reached either
 * (vkd3d's test_shader_instructions, nested_switch). A switch with such a break, or with a conditional
 * break (reg_maps->written_switches, shader.c), is therefore written as one pass of if blocks in a
 * do-while loop, one block for each case and the default, in their order:
 *
 *     wswN_fall: execution has entered a block and falls through into the next ones;
 *     the block of a case is entered when its value matches, the default's when no case value does
 *     (wswN_none, declared before the loop once the switch's case values are known);
 *     a break leaves the loop.
 *
 * A continue in such a switch that refers to an enclosing loop sets wswN_cont and leaves the do-while loop
 * with a break, and the switch statements it is in with a break each; after the do-while loop, the
 * enclosing loop is continued, or the enclosing written switch left in the same way. Other switches are
 * GLSL switch statements, as are all switches in OpenCL kernels (glsl_cl.h). */
static void shader_glsl_switch(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct wined3d_string_buffer *none;
    unsigned int id;

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
    id = priv->switch_count++;
    if (priv->cl_key || id >= 64 || !(ins->ctx->reg_maps->written_switches & ((UINT64)1 << id))
            || priv->flow_depth == ARRAY_SIZE(priv->flow))
    {
        shader_glsl_flow_push(priv, SHADER_GLSL_FLOW_SWITCH, id);
        shader_addline(buffer, "switch (%s)\n{\n", src0_param.param_str);
        return;
    }
    shader_glsl_flow_push(priv, SHADER_GLSL_FLOW_WRITTEN_SWITCH, id);
    shader_addline(buffer, "{\n");
    shader_addline(buffer, "uint wsw%u = %s;\n", id, src0_param.param_str);
    shader_addline(buffer, "bool wsw%u_fall = false, wsw%u_cont = false;\n", id, id);
    none = string_buffer_get(priv->string_buffers);
    priv->flow[priv->flow_depth - 1].buffer = buffer;
    priv->flow[priv->flow_depth - 1].none = none;
    priv->flow[priv->flow_depth - 1].none_pos = buffer->content_size;
    shader_addline(buffer, "do\n{\n");
}

/* Closes the open case or default block of the written switch the instruction is directly in. */
static void shader_glsl_close_case(struct shader_glsl_ctx_priv *priv, struct wined3d_string_buffer *buffer)
{
    if (priv->flow[priv->flow_depth - 1].open_case)
        shader_addline(buffer, "}\n");
    priv->flow[priv->flow_depth - 1].open_case = true;
}

/* Inserts "text" into "buffer" at "pos". */
static bool shader_glsl_insert(struct wined3d_string_buffer *buffer, unsigned int pos, const char *text)
{
    unsigned int len = strlen(text);

    while (buffer->content_size + len + 1 > buffer->buffer_size)
    {
        if (!string_buffer_resize(buffer, len))
            return false;
    }
    memmove(buffer->buffer + pos + len, buffer->buffer + pos, buffer->content_size - pos + 1);
    memcpy(buffer->buffer + pos, text, len);
    buffer->content_size += len;
    return true;
}

/* The statement a continue is written as, at the instruction's place in the flow. */
static const char *shader_glsl_continue_statement(struct shader_glsl_ctx_priv *priv, char *statement, size_t size)
{
    unsigned int target, i;

    if (!(target = shader_glsl_flow_continue_target(priv))
            || priv->flow[target - 1].kind != SHADER_GLSL_FLOW_WRITTEN_SWITCH)
        return "continue;";
    for (i = target - 1; i < priv->flow_depth; ++i)
    {
        priv->flow[i].continued = true;
        priv->flow[i].cont_id = priv->flow[target - 1].id;
    }
    snprintf(statement, size, "{ wsw%u_cont = true; break; }", priv->flow[target - 1].id);
    return statement;
}

static void shader_glsl_endswitch(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct wined3d_string_buffer *declaration;
    unsigned int id, cont_id, sw;
    char statement[64];
    bool continued;

    if (!(sw = shader_glsl_flow_written_switch(priv)))
    {
        continued = false;
        cont_id = 0;
        if (priv->flow_depth && priv->flow[priv->flow_depth - 1].kind == SHADER_GLSL_FLOW_SWITCH)
        {
            continued = priv->flow[priv->flow_depth - 1].continued;
            cont_id = priv->flow[priv->flow_depth - 1].cont_id;
            --priv->flow_depth;
        }
        shader_addline(buffer, "}\n");
        if (continued)
            shader_addline(buffer, "if (wsw%u_cont) break;\n", cont_id);
        return;
    }
    id = priv->flow[sw - 1].id;
    continued = priv->flow[sw - 1].continued;
    if (priv->flow[sw - 1].open_case)
        shader_addline(buffer, "}\n");
    shader_addline(buffer, "} while (false);\n");
    if (priv->flow[sw - 1].has_default)
    {
        declaration = string_buffer_get(priv->string_buffers);
        shader_addline(declaration, "bool wsw%u_none = %s;\n", id,
                priv->flow[sw - 1].none->content_size ? priv->flow[sw - 1].none->buffer : "true");
        if (priv->flow[sw - 1].buffer != buffer
                || !shader_glsl_insert(buffer, priv->flow[sw - 1].none_pos, declaration->buffer))
            ERR("Failed to declare the default flag of switch %u.\n", id);
        string_buffer_release(priv->string_buffers, declaration);
    }
    string_buffer_release(priv->string_buffers, priv->flow[sw - 1].none);
    --priv->flow_depth;
    if (continued)
        shader_addline(buffer, "if (wsw%u_cont) %s\n", id,
                shader_glsl_continue_statement(priv, statement, sizeof(statement)));
    shader_addline(buffer, "}\n");
}

static void shader_glsl_case(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;
    struct wined3d_string_buffer *none;
    char label[256];
    unsigned int id;

    /* WINESKIN: a case label is a constant expression, so an immediate one is written as it is, without
     * wined3d_nan_guard (shader_glsl_imm_has_nan_bits()); the switch compares integers, which no float
     * register holds. */
    if (ins->src[0].reg.type == WINED3DSPR_IMMCONST && ins->src[0].reg.immconst_type == WINED3D_IMMCONST_SCALAR
            && !ins->src[0].modifiers)
    {
        snprintf(label, sizeof(label), "%#xu", ins->src[0].reg.u.immconst_data[0]);
    }
    else
    {
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
        snprintf(label, sizeof(label), "%s", src0_param.param_str);
    }

    /* WINESKIN: see shader_glsl_switch() */
    if (shader_glsl_flow_written_switch(priv))
    {
        id = priv->flow[priv->flow_depth - 1].id;
        none = priv->flow[priv->flow_depth - 1].none;
        shader_glsl_close_case(priv, buffer);
        shader_addline(none, "%swsw%u != %s", none->content_size ? " && " : "", id, label);
        shader_addline(buffer, "if (wsw%u_fall || wsw%u == %s)\n{\nwsw%u_fall = true;\n", id, id, label, id);
        return;
    }
    shader_addline(buffer, "case %s:\n", label);
}

static void shader_glsl_default(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    unsigned int id;

    /* WINESKIN: see shader_glsl_switch() */
    if (shader_glsl_flow_written_switch(priv))
    {
        id = priv->flow[priv->flow_depth - 1].id;
        priv->flow[priv->flow_depth - 1].has_default = true;
        shader_glsl_close_case(priv, ins->ctx->buffer);
        shader_addline(ins->ctx->buffer, "if (wsw%u_fall || wsw%u_none)\n{\nwsw%u_fall = true;\n", id, id, id);
        return;
    }
    shader_addline(ins->ctx->buffer, "default:\n");
}

static void shader_glsl_generate_condition(const struct wined3d_shader_instruction *ins)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_shader_src_param *src = &ins->src[0];
    struct glsl_src_param src_param;
    const char *condition;

    /* WINESKIN: see shader_glsl_ctx_priv.last_cmp. */
    if (priv->last_cmp.valid && src->reg.type == WINED3DSPR_TEMP && !src->reg.idx[0].rel_addr
            && src->reg.idx[0].offset == priv->last_cmp.reg && src->modifiers == WINED3DSPSM_NONE
            && (src->swizzle & 3) == priv->last_cmp.component)
    {
        shader_addline(ins->ctx->buffer, "if (%s(%s))\n",
                ins->flags == WINED3D_SHADER_CONDITIONAL_OP_NZ ? "" : "!", priv->last_cmp.expr);
        return;
    }

    condition = ins->flags == WINED3D_SHADER_CONDITIONAL_OP_NZ ? "bool" : "!bool";
    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src_param);
    shader_addline(ins->ctx->buffer, "if (%s(%s))\n", condition, src_param.param_str);
}

static void shader_glsl_if(const struct wined3d_shader_instruction *ins)
{
    shader_glsl_generate_condition(ins);
    shader_addline(ins->ctx->buffer, "{\n");
}

static void shader_glsl_ifc(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0, &src1_param);

    shader_addline(ins->ctx->buffer, "if (%s %s %s) {\n",
            src0_param.param_str, shader_glsl_get_rel_op(ins->flags), src1_param.param_str);
}

static void shader_glsl_else(const struct wined3d_shader_instruction *ins)
{
    shader_addline(ins->ctx->buffer, "} else {\n");
}

static bool shader_glsl_so_stream_used(const struct wined3d_shader *shader, unsigned int stream); /* WINESKIN */

static void shader_glsl_emit(const struct wined3d_shader_instruction *ins)
{
    unsigned int stream = ins->handler_idx == WINED3DSIH_EMIT ? 0 : ins->src[0].reg.idx[0].offset;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;

    /* WINESKIN: streams 1-3, see shader_glsl_generate_so_stream_outputs(). */
    if (stream)
    {
        if (shader_glsl_so_stream_used(ins->ctx->shader, stream))
            shader_addline(ins->ctx->buffer, "setup_gs_output_stream%u(gs_out);\n", stream);
        shader_addline(ins->ctx->buffer, "EmitStreamVertex(%u);\n", stream);
        return;
    }

    /* WINESKIN: the vertices of a draw at a forced sample count go to
     * shader_glsl_generate_tir_gs_functions()'s primitives. */
    if (priv->cur_gs_args && priv->cur_gs_args->forced_samples > 1 && !is_rasterization_disabled(ins->ctx->shader))
    {
        switch (ins->ctx->shader->u.gs.output_type)
        {
            case WINED3D_PT_POINTLIST:
                shader_addline(ins->ctx->buffer, "tir_v0 = gs_out;\ntir_v1 = gs_out;\ntir_v2 = gs_out;\ntir_point();\n");
                break;
            case WINED3D_PT_LINELIST:
            case WINED3D_PT_LINESTRIP:
                shader_addline(ins->ctx->buffer, "tir_v0 = tir_v1;\ntir_v1 = gs_out;\ntir_v2 = gs_out;\n"
                        "if (++tir_count >= 2)\n    tir_line();\n");
                break;
            default:
                shader_addline(ins->ctx->buffer, "tir_v0 = tir_v1;\ntir_v1 = tir_v2;\ntir_v2 = gs_out;\n"
                        "if (++tir_count >= 3)\n    tir_triangle(((tir_count - 3) & 1) != 0);\n");
                break;
        }
        return;
    }

    /* WINESKIN: the triangles of a draw whose geometry shader clamps the
     * depth bias go to shader_glsl_generate_depth_bias_triangles(). */
    if (priv->cur_gs_args && priv->cur_gs_args->depth_bias)
    {
        shader_addline(ins->ctx->buffer, "db_v0 = db_v1;\ndb_v1 = db_v2;\ndb_v2 = gs_out;\n"
                "if (++db_count >= 3)\n    db_triangle(((db_count - 3) & 1) != 0);\n");
        return;
    }

    /* WINESKIN: see shader_glsl_generate_cull_functions(). */
    if (priv->gs_culls)
    {
        shader_addline(ins->ctx->buffer, "cull_vertex();\n");
        return;
    }

    shader_addline(ins->ctx->buffer, "setup_gs_output(gs_out);\n");
    if (!priv->gl_info->supported[ARB_CLIP_CONTROL])
        shader_glsl_fixup_position(ins->ctx->buffer, reg_maps->viewport_array, priv->cur_gs_args && priv->cur_gs_args->frag_z);

    /* WINESKIN: upstream's emit:
    shader_addline(ins->ctx->buffer, "EmitVertex();\n"); */
    /* WINESKIN: a layer pass (gs_compile_args.layer_pass) emits the vertices
     * that go to the layer it attaches. */
    if (priv->cur_gs_args && priv->cur_gs_args->layer_pass && reg_maps->render_target_array)
        shader_addline(ins->ctx->buffer,
                "if (wined3d_layer_value == wined3d_layer_pass) EmitVertex();\n");
    else
        shader_addline(ins->ctx->buffer, "EmitVertex();\n");
}

static void shader_glsl_break(const struct wined3d_shader_instruction *ins)
{
    shader_addline(ins->ctx->buffer, "break;\n");
}

/* FIXME: According to MSDN the compare is done per component. */
static void shader_glsl_breakc(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0, &src1_param);

    shader_addline(ins->ctx->buffer, "if (%s %s %s) break;\n",
            src0_param.param_str, shader_glsl_get_rel_op(ins->flags), src1_param.param_str);
}

static void shader_glsl_conditional_op(const struct wined3d_shader_instruction *ins)
{
    char statement[64];
    const char *op;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_BREAKP:
            op = "break;";
            break;
        case WINED3DSIH_CONTINUEP:
            /* WINESKIN: see shader_glsl_switch() */
            op = shader_glsl_continue_statement(ins->ctx->backend_data, statement, sizeof(statement));
            break;
        case WINED3DSIH_RETP:
            op = "return;";
            break;
        default:
            ERR("Unhandled opcode %#x.\n", ins->handler_idx);
            return;
    }

    shader_glsl_generate_condition(ins);
    if (ins->handler_idx == WINED3DSIH_RETP)
    {
        shader_addline(ins->ctx->buffer, "{\n");
        shader_glsl_generate_shader_epilogue(ins->ctx);
    }
    shader_addline(ins->ctx->buffer, "    %s\n", op);
    if (ins->handler_idx == WINED3DSIH_RETP)
        shader_addline(ins->ctx->buffer, "}\n");
}

static void shader_glsl_continue(const struct wined3d_shader_instruction *ins)
{
    char statement[64];

    /* WINESKIN: see shader_glsl_switch() */
    shader_addline(ins->ctx->buffer, "%s\n",
            shader_glsl_continue_statement(ins->ctx->backend_data, statement, sizeof(statement)));
}

static void shader_glsl_label(const struct wined3d_shader_instruction *ins)
{
    shader_addline(ins->ctx->buffer, "}\n");
    shader_addline(ins->ctx->buffer, "void subroutine%u()\n{\n", ins->src[0].reg.idx[0].offset);

    /* Subroutines appear at the end of the shader. */
    ins->ctx->state->in_subroutine = TRUE;
}

static void shader_glsl_call(const struct wined3d_shader_instruction *ins)
{
    shader_addline(ins->ctx->buffer, "subroutine%u();\n", ins->src[0].reg.idx[0].offset);
}

static void shader_glsl_callnz(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src1_param;

    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0, &src1_param);
    shader_addline(ins->ctx->buffer, "if (%s) subroutine%u();\n",
            src1_param.param_str, ins->src[0].reg.idx[0].offset);
}

static void shader_glsl_ret(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_version *version = &ins->ctx->shader->reg_maps.shader_version;

    if (version->major >= 4 && !ins->ctx->state->in_subroutine)
    {
        const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;

        shader_glsl_generate_shader_epilogue(ins->ctx);
        /* shader_addline(ins->ctx->buffer, "return;\n"); */
        /* WINESKIN: in an OpenCL kernel that loops over thread groups, the thread goes on to its next group */
        shader_addline(ins->ctx->buffer, priv && priv->cl_indirect ? "goto wined3d_next_group;\n" : "return;\n");
    }
}

static void shader_glsl_tex(const struct wined3d_shader_instruction *ins)
{
    DWORD shader_version = WINED3D_SHADER_VERSION(ins->ctx->reg_maps->shader_version.major,
            ins->ctx->reg_maps->shader_version.minor);
    struct glsl_sample_function sample_function;
    DWORD sample_flags = 0;
    unsigned int resource_idx;
    DWORD mask = 0, swizzle;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    enum wined3d_shader_resource_type resource_type;

    /* 1.0-1.4: Use destination register as sampler source.
     * 2.0+: Use provided sampler source. */
    if (shader_version < WINED3D_SHADER_VERSION(2,0))
        resource_idx = ins->dst[0].reg.idx[0].offset;
    else
        resource_idx = ins->src[1].reg.idx[0].offset;

    resource_type = ins->ctx->reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL
            ? pixelshader_get_resource_type(ins->ctx->reg_maps, resource_idx, priv->cur_ps_args->tex_types)
            : ins->ctx->reg_maps->resource_info[resource_idx].type;

    if (shader_version < WINED3D_SHADER_VERSION(1,4))
    {
        /* Projected cube textures don't make a lot of sense, the resulting coordinates stay the same. */
        if ((priv->cur_ps_args->projected & (1u << resource_idx)) && resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_CUBE)
        {
            sample_flags |= WINED3D_GLSL_SAMPLE_PROJECTED;
            mask = WINED3DSP_WRITEMASK_3;
        }
    }
    else if (shader_version < WINED3D_SHADER_VERSION(2,0))
    {
        enum wined3d_shader_src_modifier src_mod = ins->src[0].modifiers;

        if (src_mod == WINED3DSPSM_DZ) {
            sample_flags |= WINED3D_GLSL_SAMPLE_PROJECTED;
            mask = WINED3DSP_WRITEMASK_2;
        } else if (src_mod == WINED3DSPSM_DW) {
            sample_flags |= WINED3D_GLSL_SAMPLE_PROJECTED;
            mask = WINED3DSP_WRITEMASK_3;
        }
    }
    else
    {
        if ((ins->flags & WINED3DSI_TEXLD_PROJECT)
                && resource_type != WINED3D_SHADER_RESOURCE_TEXTURE_CUBE)
        {
            /* ps 2.0 texldp instruction always divides by the fourth component. */
            sample_flags |= WINED3D_GLSL_SAMPLE_PROJECTED;
            mask = WINED3DSP_WRITEMASK_3;
        }
    }

    shader_glsl_get_sample_function(ins->ctx, resource_idx, resource_idx, sample_flags, &sample_function);
    mask |= sample_function.coord_mask;
    sample_function.coord_mask = mask;

    if (shader_version < WINED3D_SHADER_VERSION(2,0)) swizzle = WINED3DSP_NOSWIZZLE;
    else swizzle = ins->src[1].swizzle;

    /* 1.0-1.3: Use destination register as coordinate source.
       1.4+: Use provided coordinate source register. */
    if (shader_version < WINED3D_SHADER_VERSION(1,4))
    {
        char coord_mask[6];
        shader_glsl_write_mask_to_str(mask, coord_mask);
        shader_glsl_gen_sample_code(ins, resource_idx, &sample_function, swizzle, NULL, NULL, NULL, NULL,
                "T%u%s", resource_idx, coord_mask);
    }
    else
    {
        struct glsl_src_param coord_param;
        shader_glsl_add_src_param(ins, &ins->src[0], mask, &coord_param);
        if (ins->flags & WINED3DSI_TEXLD_BIAS)
        {
            struct glsl_src_param bias;
            shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_3, &bias);
            shader_glsl_gen_sample_code(ins, resource_idx, &sample_function, swizzle, NULL, NULL, bias.param_str,
                    NULL, "%s", coord_param.param_str);
        } else {
            shader_glsl_gen_sample_code(ins, resource_idx, &sample_function, swizzle, NULL, NULL, NULL, NULL,
                    "%s", coord_param.param_str);
        }
    }
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

static void shader_glsl_texldd(const struct wined3d_shader_instruction *ins)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct glsl_src_param coord_param, dx_param, dy_param;
    struct glsl_sample_function sample_function;
    DWORD sampler_idx;
    DWORD swizzle = ins->src[1].swizzle;

    if (!shader_glsl_has_core_grad(gl_info) && !gl_info->supported[ARB_SHADER_TEXTURE_LOD])
    {
        FIXME("texldd used, but not supported by hardware. Falling back to regular tex.\n");
        shader_glsl_tex(ins);
        return;
    }

    sampler_idx = ins->src[1].reg.idx[0].offset;

    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, WINED3D_GLSL_SAMPLE_GRAD, &sample_function);
    shader_glsl_add_src_param(ins, &ins->src[0], sample_function.coord_mask, &coord_param);
    shader_glsl_add_src_param(ins, &ins->src[2], sample_function.deriv_mask, &dx_param);
    shader_glsl_add_src_param(ins, &ins->src[3], sample_function.deriv_mask, &dy_param);

    shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, swizzle, dx_param.param_str, dy_param.param_str,
            NULL, NULL, "%s", coord_param.param_str);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

static void shader_glsl_texldl(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_version *shader_version = &ins->ctx->reg_maps->shader_version;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct glsl_src_param coord_param, lod_param;
    struct glsl_sample_function sample_function;
    DWORD swizzle = ins->src[1].swizzle;
    DWORD sampler_idx;

    sampler_idx = ins->src[1].reg.idx[0].offset;

    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, WINED3D_GLSL_SAMPLE_LOD, &sample_function);
    shader_glsl_add_src_param(ins, &ins->src[0], sample_function.coord_mask, &coord_param);

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_3, &lod_param);

    if (shader_version->type == WINED3D_SHADER_TYPE_PIXEL && !shader_glsl_has_core_grad(gl_info)
            && !gl_info->supported[ARB_SHADER_TEXTURE_LOD])
    {
        /* Plain GLSL only supports Lod sampling functions in vertex shaders.
         * However, the NVIDIA drivers allow them in fragment shaders as well,
         * even without the appropriate extension. */
        WARN("Using %s in fragment shader.\n", sample_function.name->buffer);
    }
    shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, swizzle, NULL, NULL, lod_param.param_str, NULL,
            "%s", coord_param.param_str);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

static unsigned int shader_glsl_find_sampler(const struct wined3d_shader_sampler_map *sampler_map,
        unsigned int resource_idx, unsigned int sampler_idx)
{
    struct wined3d_shader_sampler_map_entry *entries = sampler_map->entries;
    unsigned int i;

    for (i = 0; i < sampler_map->count; ++i)
    {
        if (entries[i].resource_idx == resource_idx && entries[i].sampler_idx == sampler_idx)
            return entries[i].bind_idx;
    }

    ERR("No GLSL sampler found for resource %u / sampler %u.\n", resource_idx, sampler_idx);

    return ~0u;
}

/* WINESKIN: the entry of ps_compile_args.nvfp_typed for a buffer view with typed stores. */
static unsigned int shader_glsl_nvfp_typed_format(const struct wined3d_shader_reg_maps *reg_maps,
        const struct ps_compile_args *args, unsigned int uav_idx)
{
    uint64_t mask = reg_maps->nvfp_typed_store_mask;
    unsigned int rank = 0;

    if (uav_idx >= MAX_UNORDERED_ACCESS_VIEWS || !(mask & ((uint64_t)1 << uav_idx)))
        return 0xff;
    for (mask &= ((uint64_t)1 << uav_idx) - 1; mask; mask &= mask - 1)
        ++rank;
    return rank < ARRAY_SIZE(args->nvfp_typed) ? args->nvfp_typed[rank] : 0xff;
}

/* The bytes of an element of such a format. */
static unsigned int shader_glsl_nvfp_typed_bytes(unsigned int format)
{
    if (format & 7)
        return 4 * (format & 7);
    return (format >> 3) <= 9 ? 4 : (format >> 3) <= 13 ? 2 : 1;
}

static void shader_glsl_find_nvfp_typed_formats(const struct wined3d_state *state,
        const struct wined3d_shader *shader, struct ps_compile_args *args)
{
    uint64_t mask = shader->reg_maps.nvfp_typed_store_mask;
    const struct wined3d_unordered_access_view *view;
    unsigned int i, format;

    for (i = 0; mask && i < ARRAY_SIZE(args->nvfp_typed); ++i)
    {
        if (!(view = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][wined3d_bit_scan64(&mask)])
                || view->resource->type != WINED3D_RTYPE_BUFFER)
            continue;
        format = wined3d_nvfp_typed_format(view->format);
        /* The splice's typed stores pack elements of at most four bytes (classes 1 to 16); the translator stores
         * the others (nvfp_shader.c, nvfp_packed_formats[]). */
        args->nvfp_typed[i] = format && (format >> 3) <= 16 ? format : 0xff;
    }
}

/* WINESKIN: the number of sentinel outputs a pixel shader's buffer
 * unordered-access-view writes need on the NVIDIA fast path (one per stored
 * word or returnless atomic, two for a compare-and-store), or -1 when the
 * shader has a buffer write the fast path does not carry (a typed store to a
 * view of a format it doesn't know, an atomic that returns its result, a
 * counter). The fast path applies to a
 * shader only when it carries all of them, so a shader never has some of its
 * writes done and others not. */
static int shader_glsl_nvfp_count_ops(const struct wined3d_shader *shader, const struct ps_compile_args *args)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_frontend *fe = shader->frontend;
    void *fe_data = shader->frontend_data;
    struct wined3d_shader_version version;
    struct wined3d_shader_instruction ins;
    struct wined3d_shader_context ctx;
    const DWORD *ptr;
    int count = 0;

    if (!fe || !fe_data)
        return -1;
    memset(&ctx, 0, sizeof(ctx));
    ctx.shader = shader;
    ctx.reg_maps = reg_maps;
    ins.ctx = &ctx;
    fe->shader_read_header(fe_data, &ptr, &version);
    while (!fe->shader_is_end(fe_data, &ptr))
    {
        const struct wined3d_shader_register *uav = NULL;
        enum WINED3D_SHADER_INSTRUCTION_HANDLER h;
        int need = 0;

        fe->shader_read_instruction(fe_data, &ptr, &ins);
        if ((h = ins.handler_idx) == WINED3DSIH_TABLE_SIZE)
            return -1;
        if (h == WINED3DSIH_STORE_RAW || h == WINED3DSIH_STORE_STRUCTURED)
        {
            uav = &ins.dst[0].reg;
            need = wined3d_popcount(ins.dst[0].write_mask & WINED3DSP_WRITEMASK_ALL);
        }
        else if (WINED3DSIH_ATOMIC_AND <= h && h <= WINED3DSIH_ATOMIC_XOR)
        {
            uav = &ins.dst[0].reg;
            need = h == WINED3DSIH_ATOMIC_CMP_STORE ? 2 : 1;
        }
        else if (h == WINED3DSIH_STORE_UAV_TYPED)
        {
            unsigned int format = shader_glsl_nvfp_typed_format(reg_maps, args, ins.dst[0].reg.idx[0].offset);

            /* A word for each 32-bit channel or a packed element of four bytes, and for a smaller
             * element an AND that clears its bits and an OR that sets them. A store without a view is none. */
            uav = &ins.dst[0].reg;
            if (uav->idx[0].rel_addr || format == 0xff)
                need = -1;
            else if (format)
                need = format & 7 ? format & 7 : shader_glsl_nvfp_typed_bytes(format) == 4 ? 1 : 2;
        }
        else if (h == WINED3DSIH_IMM_ATOMIC_ALLOC || h == WINED3DSIH_IMM_ATOMIC_CONSUME)
        {
            uav = &ins.src[0].reg;
            need = -1;
        }
        else if (WINED3DSIH_IMM_ATOMIC_AND <= h && h <= WINED3DSIH_IMM_ATOMIC_XOR)
        {
            uav = &ins.dst[1].reg;
            need = -1;
        }
        if (!uav || uav->type != WINED3DSPR_UAV || uav->idx[0].offset >= MAX_UNORDERED_ACCESS_VIEWS
                || reg_maps->uav_resource_info[uav->idx[0].offset].type != WINED3D_SHADER_RESOURCE_BUFFER)
            continue;
        if (need < 0)
            return -1;
        count += need;
    }
    return count;
}

/* WINESKIN: the NVIDIA pixel-shader buffer UAV fast path (nv_fastpath.c). The
 * operation is carried to the assembler hook in a fragment output whose .w is
 * NVFP_GLSL_MAGIC | (salt << 12) | (location << 8) | (partner location << 4) |
 * kind; the kinds match enum nvfp_kind there. The salt only varies the
 * generated text; the hook ignores it. The driver keys its program cache on
 * the GLSL text and keeps a program built from a text the hook once refused,
 * so the default salt changes whenever the hook comes to accept or translate
 * differently a text that an earlier build generated.
 * WINESKIN_NV_FASTPATH_SALT=<0-15> replaces the default (a development build
 * bypasses the cache with it). */
#define NVFP_GLSL_MAGIC 0x4e560000u
#define NVFP_GLSL_DEFAULT_SALT 15u
/* The shader tests depth and stencil before it runs (nv_fastpath.c, NVFP_EARLY_TESTS). */
#define NVFP_GLSL_EARLY_TESTS 0x80u

static unsigned int shader_glsl_nvfp_salt(void)
{
    const char *salt_env = getenv("WINESKIN_NV_FASTPATH_SALT");

    return (salt_env ? strtoul(salt_env, NULL, 0) : NVFP_GLSL_DEFAULT_SALT) & 0xfu;
}
enum nvfp_glsl_kind
{
    NVFP_GLSL_STORE = 0,
    NVFP_GLSL_ADD = 1,
    NVFP_GLSL_AND = 2,
    NVFP_GLSL_OR = 3,
    NVFP_GLSL_XOR = 4,
    NVFP_GLSL_UMIN = 5,
    NVFP_GLSL_UMAX = 6,
    NVFP_GLSL_IMIN = 7,
    NVFP_GLSL_IMAX = 8,
    NVFP_GLSL_EXCH = 9,
    NVFP_GLSL_CSWAP = 10,
    NVFP_GLSL_CSWAP_VALUE = 11,
    NVFP_GLSL_FULLBODY = 15,
};

/* True if the fast path is on and this is a buffer unordered access view: its
 * stores and atomics can run through the assembler hook. */
static bool shader_glsl_nvfp_buffer_uav(const struct wined3d_shader_instruction *ins, unsigned int uav_idx)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;

    return priv->nvfp && reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL
            && uav_idx < ARRAY_SIZE(reg_maps->uav_resource_info)
            && reg_maps->uav_resource_info[uav_idx].type == WINED3D_SHADER_RESOURCE_BUFFER;
}

/* Emits one buffer store or atomic as a marked fragment output. word_expr is
 * the element index (of 32-bit words), data_uint_expr the value as a uint.
 * Returns false when no output location is free, leaving the caller to emit its
 * usual (storeless) code. A reference to the view's texels keeps the driver
 * binding the buffer for the draw (the hook needs it resident). */
/* A reference to a view's texels the driver cannot fold away, so it binds the
 * buffer for the draw (the hook's store needs it resident). Bit 31 of
 * nvfp_base.w is zero (wined3d_glsl_set_nvfp_base), so this is zero at run
 * time but not a constant. */
static void shader_glsl_nvfp_view_keep(char *out, size_t size, const struct wined3d_shader_reg_maps *reg_maps,
        const char *prefix, unsigned int uav_idx, bool anchored)
{
    const char *coord = reg_maps->uav_resource_info[uav_idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D
            ? "ivec2(0)" : "0";
    const char *nvfp_prefix = shader_glsl_nvfp_prefix(reg_maps->shader_version.type);

    if (anchored) /* see wined3d_nvfp_anchor_slot() */
    {
        snprintf(out, size, "(nvfp_anchor%u.x & (%snvfp_base[%u].w >> 31u))", uav_idx, nvfp_prefix, uav_idx);
        return;
    }
    switch (reg_maps->uav_resource_info[uav_idx].data_type)
    {
        case WINED3D_DATA_FLOAT:
        case WINED3D_DATA_UNORM:
        case WINED3D_DATA_SNORM:
            snprintf(out, size, "(floatBitsToUint(imageLoad(%s_image%u, %s).x) & (%snvfp_base[%u].w >> 31u))",
                    prefix, uav_idx, coord, nvfp_prefix, uav_idx);
            break;
        case WINED3D_DATA_INT:
            snprintf(out, size, "(uint(imageLoad(%s_image%u, %s).x) & (%snvfp_base[%u].w >> 31u))",
                    prefix, uav_idx, coord, nvfp_prefix, uav_idx);
            break;
        default:
            snprintf(out, size, "(imageLoad(%s_image%u, %s).x & (%snvfp_base[%u].w >> 31u))",
                    prefix, uav_idx, coord, nvfp_prefix, uav_idx);
            break;
    }
}

static bool shader_glsl_nvfp_emit(const struct wined3d_shader_instruction *ins, unsigned int uav_idx,
        const char *word_expr, const char *data_uint_expr, const char *value_uint_expr,
        enum nvfp_glsl_kind kind)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    unsigned int loc, marker, partner = 0;
    char keep[128];

    /* A compare-and-store takes a second output, for the value stored. */
    if (priv->nvfp_next + (value_uint_expr ? 2 : 1) > priv->nvfp_loc_count)
    {
        TRACE_(d3d_nvfp)("no free output for uav %u kind %d.\n", uav_idx, kind);
        return false;
    }
    loc = priv->nvfp_loc[priv->nvfp_next++];
    if (value_uint_expr)
        partner = priv->nvfp_loc[priv->nvfp_next++];
    TRACE_(d3d_nvfp)("emit uav %u kind %d at location %u.\n", uav_idx, kind, loc);

    /* The low byte is the kind, bits 8-11 the output location carrying the
     * operation, bits 12-15 the salt (see nv_fastpath.c). */
    marker = NVFP_GLSL_MAGIC | (unsigned int)kind | (partner << 4) | (loc << 8) | ((priv->nvfp_salt & 0xfu) << 12);
    if (ins->ctx->shader->u.ps.force_early_depth_stencil)
        marker |= NVFP_GLSL_EARLY_TESTS;

    shader_glsl_nvfp_view_keep(keep, sizeof(keep), reg_maps, prefix, uav_idx,
            wined3d_nvfp_anchor_slot(priv->gl_info, reg_maps, uav_idx) != ~0u);

    /* The element index as a word index. An index outside the view, or a view
     * whose address is not known (its size is zero), gives the operation no
     * marker, so the hook skips it, as D3D drops an
     * out-of-bounds unordered-access-view write; the byte offset is formed only
     * for an in-bounds index, so it cannot overflow. An address is a 64-bit
     * number whose high word is zero below 4 GB. */
    shader_addline(buffer, "{\n");
    shader_addline(buffer, "    uint nvfp_word = (%s);\n", word_expr);
    shader_addline(buffer, "    bool nvfp_in = nvfp_word < nvfp_base[%u].z / 4u;\n", uav_idx);
    shader_addline(buffer, "    uint nvfp_lo = nvfp_base[%u].x + (nvfp_in ? nvfp_word * 4u : 0u);\n", uav_idx);
    shader_addline(buffer, "    uint nvfp_hi = nvfp_in ? nvfp_base[%u].y"
            " + (nvfp_lo < nvfp_base[%u].x ? 1u : 0u) : 0u;\n", uav_idx, uav_idx);
    shader_addline(buffer, "    nvfp_s%u = uvec4(nvfp_lo, nvfp_hi, (%s) + %s, nvfp_in ? 0x%08xu : 0u);\n",
            loc, data_uint_expr, keep, marker);
    if (value_uint_expr)
        shader_addline(buffer, "    nvfp_s%u = uvec4(%s, 0u, 0u, 0x%08xu);\n", partner, value_uint_expr,
                NVFP_GLSL_MAGIC | NVFP_GLSL_CSWAP_VALUE | (partner << 8) | ((priv->nvfp_salt & 0xfu) << 12));
    shader_addline(buffer, "}\n");
    return true;
}

/* WINESKIN: a typed store to a buffer view, of the format the variant is
 * made for (ps_compile_args.nvfp_typed), as marked outputs: one for each
 * 32-bit channel, one for a packed element of four bytes, and for a smaller
 * element an AND that clears its bits in their word and an OR that sets them.
 * The conversions are the translator's (nvfp_shader.c, nvfp_packed_formats[]).
 * "index" is the element, "data" a vector of "type". An element outside the
 * view is not stored. */
static void shader_glsl_nvfp_emit_typed_store(const struct wined3d_shader_instruction *ins, unsigned int uav_idx,
        const char *index, const char *data, enum wined3d_data_type data_type)
{
    static const char *const pack[] =
    {
        NULL,
        "nvfp_pack(uvec4(clamp(nvfp_f, 0.0, 1.0) * 255.0 + 0.5), 8)",                  /* R8G8B8A8_UNORM */
        "nvfp_pack(uvec4(ivec4(round(clamp(nvfp_f, -1.0, 1.0) * 127.0))), 8)",         /* R8G8B8A8_SNORM */
        "nvfp_pack(nvfp_d, 8)",                                                        /* R8G8B8A8_[US]INT */
        "packHalf2x16(nvfp_f.xy)",                                                     /* R16G16_FLOAT */
        "nvfp_pack(uvec4(uvec2(clamp(nvfp_f.xy, 0.0, 1.0) * 65535.0 + 0.5), 0u, 0u), 16)", /* R16G16_UNORM */
        "nvfp_pack(uvec4(uvec2(ivec2(round(clamp(nvfp_f.xy, -1.0, 1.0) * 32767.0))), 0u, 0u), 16)", /* R16G16_SNORM */
        "nvfp_pack(uvec4(nvfp_d.xy, 0u, 0u), 16)",                                     /* R16G16_[US]INT */
        "nvfp_pack(uvec4(clamp(nvfp_f, 0.0, 1.0) * vec4(1023.0, 1023.0, 1023.0, 3.0) + 0.5), 10)", /* R10G10B10A2_UNORM */
        "nvfp_pack(nvfp_d, 10)",                                                       /* R10G10B10A2_UINT */
        "packHalf2x16(vec2(nvfp_f.x, 0.0)) & 0xffffu",                                 /* R16_FLOAT */
        "uint(clamp(nvfp_f.x, 0.0, 1.0) * 65535.0 + 0.5)",                             /* R16_UNORM */
        "uint(int(round(clamp(nvfp_f.x, -1.0, 1.0) * 32767.0))) & 0xffffu",            /* R16_SNORM */
        "nvfp_d.x & 0xffffu",                                                          /* R16_[US]INT */
        "uint(clamp(nvfp_f.x, 0.0, 1.0) * 255.0 + 0.5)",                               /* R8_UNORM */
        "uint(int(round(clamp(nvfp_f.x, -1.0, 1.0) * 127.0))) & 0xffu",                /* R8_SNORM */
        "nvfp_d.x & 0xffu",                                                            /* R8_[US]INT */
    };
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    unsigned int format, bytes, class, i;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    bool real = data_type != WINED3D_DATA_INT && data_type != WINED3D_DATA_UINT;
    char word[128], value[64];

    format = shader_glsl_nvfp_typed_format(ins->ctx->reg_maps, priv->cur_ps_args, uav_idx);
    if (!format || format == 0xff)
        return;
    bytes = shader_glsl_nvfp_typed_bytes(format);
    class = format >> 3;

    shader_addline(buffer, "{\n");
    shader_addline(buffer, "    %s nvfp_v = %s(%s);\n", real ? "vec4" : data_type == WINED3D_DATA_INT ? "ivec4" : "uvec4",
            real ? "vec4" : data_type == WINED3D_DATA_INT ? "ivec4" : "uvec4", data);
    shader_addline(buffer, "    vec4 nvfp_f = %s;\n", real ? "nvfp_v" : data_type == WINED3D_DATA_INT
            ? "intBitsToFloat(nvfp_v)" : "uintBitsToFloat(nvfp_v)");
    shader_addline(buffer, "    uvec4 nvfp_d = %s;\n", real ? "floatBitsToUint(nvfp_v)" : "uvec4(nvfp_v)");
    shader_addline(buffer, "    uint nvfp_e = uint(%s);\n", index);
    shader_addline(buffer, "    bool nvfp_ok = nvfp_e < nvfp_base[%u].z / %uu;\n", uav_idx, bytes);
    if (format & 7)
    {
        for (i = 0; i < (format & 7); ++i)
        {
            snprintf(word, sizeof(word), "nvfp_ok ? nvfp_e * %uu + %uu : 0xffffffffu", format & 7, i);
            snprintf(value, sizeof(value), "nvfp_d[%u]", i);
            shader_glsl_nvfp_emit(ins, uav_idx, word, value, NULL, NVFP_GLSL_STORE);
        }
    }
    else
    {
        shader_addline(buffer, "    uint nvfp_p = %s;\n", pack[class]);
        if (bytes == 4)
        {
            shader_glsl_nvfp_emit(ins, uav_idx, "nvfp_ok ? nvfp_e : 0xffffffffu", "nvfp_p", NULL, NVFP_GLSL_STORE);
        }
        else
        {
            shader_addline(buffer, "    uint nvfp_byte = nvfp_ok ? nvfp_e * %uu : 0u;\n", bytes);
            shader_addline(buffer, "    uint nvfp_shift = (nvfp_byte & 3u) * 8u;\n");
            shader_glsl_nvfp_emit(ins, uav_idx, "nvfp_ok ? nvfp_byte / 4u : 0xffffffffu",
                    bytes == 2 ? "~(0xffffu << nvfp_shift)" : "~(0xffu << nvfp_shift)", NULL, NVFP_GLSL_AND);
            shader_glsl_nvfp_emit(ins, uav_idx, "nvfp_ok ? nvfp_byte / 4u : 0xffffffffu",
                    "nvfp_p << nvfp_shift", NULL, NVFP_GLSL_OR);
        }
    }
    shader_addline(buffer, "}\n");
}

/* WINESKIN: a pixel shader the sentinel splice can't carry (an operation that
 * returns a value, a load from a view, a texture view, more operations than
 * free outputs, or flow control the splice leaves out) is drawn with a program
 * the NV_gpu_program5 translator builds from its instructions (nvfp_shader.c)
 * where the translator covers them. wined3d's GLSL for the shader still goes
 * to the driver as the "carrier": an output at a free location carries a
 * marker with the translation's id, for which the assembler hook substitutes
 * the translated body (nv_fastpath.c), and the start of main() reads all the
 * body reads (constant-buffer vectors, view bases, the views' textures and
 * shadows, inputs), so the driver's program declares each of them and wined3d
 * loads them. The carrier's own instructions never run. A uniform's location,
 * and so the body, depends on the whole program, so each program links its
 * own copy of the carrier with an id of its own (shader_glsl_nvfp_carrier_copy())
 * and registers the body resolved to its locations (shader_glsl_nvfp_register()).
 * The driver may assemble a large fragment program while linking it, before
 * the body is registered, so set_glsl_shader_program() links the program a
 * second time with a fresh copy that carries the registered id.
 * A vertex, hull, geometry or domain shader is translated the same way
 * (shader_glsl_nvfp_translate_vs(), shader_glsl_nvfp_translate_hs(),
 * shader_glsl_nvfp_translate_gs(), shader_glsl_nvfp_translate_ds()).
 * WINESKIN_NV_TRANSLATE turns it off (wined3d_glsl_nvfp_translate_enabled()). */
struct glsl_nvfp_program
{
    enum wined3d_shader_type type;
    char *body;
    /* The carrier GLSL; its marker's id is the eight hex digits at
     * carrier_id_offset, zero here and the program's own in each program's
     * copy. */
    char *carrier;
    size_t carrier_id_offset;
    struct wined3d_nvfp_uses uses;
};

/* The translator is on wherever the fast path is (gl_info->nv_fastpath).
 * WINESKIN_NV_TRANSLATE set to 0, off, no, n or false, in any case, turns it
 * off. */
bool wined3d_glsl_nvfp_translate_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        static const char *const off[] = {"0", "off", "no", "n", "false"};
        const char *env = getenv("WINESKIN_NV_TRANSLATE");
        unsigned int i;

        enabled = 1;
        for (i = 0; env && i < ARRAY_SIZE(off); ++i)
            if (!stricmp(env, off[i]))
                enabled = 0;
    }
    return enabled;
}

/* WINESKIN_NV_TRANSLATE set to "all" translates every pixel shader of shader model 4 or later the translator
 * covers, including ones without unordered access views, which draw as wined3d's GLSL does: a test aid that runs
 * the translator's instructions (texture sampling) through the graphics test suites. */
static bool shader_glsl_nvfp_translate_all(void)
{
    static int all = -1;

    if (all < 0)
    {
        const char *env = getenv("WINESKIN_NV_TRANSLATE");

        all = env && !stricmp(env, "all");
    }
    return all;
}

static void shader_glsl_nvfp_free(struct glsl_nvfp_program *program)
{
    if (!program)
        return;
    free(program->body);
    free(program->carrier);
    free(program);
}

static void shader_glsl_nvfp_write_mask(char *out, uint32_t mask)
{
    char *p = out;

    *p++ = '.';
    if (mask & WINED3DSP_WRITEMASK_0) *p++ = 'x';
    if (mask & WINED3DSP_WRITEMASK_1) *p++ = 'y';
    if (mask & WINED3DSP_WRITEMASK_2) *p++ = 'z';
    if (mask & WINED3DSP_WRITEMASK_3) *p++ = 'w';
    *p = 0;
}

/* The body's inputs are temporaries NVI<register> its prologue fills the way
 * shader_glsl_input_pack() fills ps_in[]: a varying is @NVFPVAR<packed index>@,
 * which the assembler hook resolves to the driver's name for it, and the
 * system values are the program's own bindings. The carrier reads the same
 * sources ("keep"). Returns false for an input the prologue doesn't form. */
static bool shader_glsl_nvfp_inputs(const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader,
        const struct ps_compile_args *args, uint32_t input_mask, BOOL frag_z,
        struct wined3d_string_buffer *prologue, struct wined3d_string_buffer *keep)
{
    const struct wined3d_shader_signature *signature = &shader->input_signature;
    const char *input_name = shader_glsl_shader_input_name(gl_info);
    unsigned int r, i;
    char mask[6];

    while (input_mask)
    {
        r = wined3d_bit_scan(&input_mask);
        shader_addline(prologue, "TEMP NVI%u;\nMOV.U NVI%u, {0, 0, 0, 0};\n", r, r);
        for (i = 0; i < signature->element_count; ++i)
        {
            const struct wined3d_shader_signature_element *e = &signature->elements[i];
            unsigned int map;

            if (e->register_idx != r || !(e->mask & WINED3DSP_WRITEMASK_ALL))
                continue;
            map = shader->u.ps.input_reg_map[r];
            shader_glsl_nvfp_write_mask(mask, e->mask & WINED3DSP_WRITEMASK_ALL);
            if (e->sysval_semantic == WINED3D_SV_POSITION && !e->semantic_idx)
            {
                if (shader->u.ps.sample_position && gl_info->supported[ARB_SAMPLE_SHADING])
                    return false;
                shader_addline(prologue, "MOV.F NVI%u%s, fragment.position;\n", r, mask);
                /* WINESKIN: the depth from the clip-space depth over w, see wined3d_shader_frag_z(); the
                 * carrier tags wined3d_frag_z as varying 31 (the inputs are 0 to 30). */
                if (frag_z && (e->mask & WINED3DSP_WRITEMASK_2))
                {
                    shader_addline(prologue, "MUL.F NVI%u.z, @NVFPVARC31@, fragment.position.w;\n", r);
                    shader_addline(keep, "nvfp_keep.x ^= floatBitsToUint(wined3d_frag_z) * 0x%08xu;\n",
                            0x7a5e0001u | (31u << 8));
                }
                if (e->mask & WINED3DSP_WRITEMASK_3)
                    shader_addline(prologue, "RCP.F NVI%u.w, fragment.position.w;\n", r);
                /* WINESKIN: the position has the depth bias too (shader_glsl_nvfp_translate()). */
                if (args->depth_bias && (e->mask & WINED3DSP_WRITEMASK_2))
                    shader_addline(prologue, "ADD.F NVI%u.z, NVI%u.z, NVDB.x;\n", r, r);
                shader_addline(keep, "nvfp_keep ^= floatBitsToUint(gl_FragCoord);\n");
            }
            else if (args->pointsprite && shader_match_semantic(e->semantic_name, WINED3D_DECL_USAGE_TEXCOORD))
            {
                return false;
            }
            else if (e->sysval_semantic == WINED3D_SV_IS_FRONT_FACE)
            {
                /* Front-facing is a positive fragment.facing. */
                shader_addline(prologue, "SGT.S NVI%u%s, fragment.facing.x, {0, 0, 0, 0}.x;\n", r, mask);
                shader_addline(keep, "nvfp_keep.x ^= gl_FrontFacing ? 1u : 0u;\n");
            }
            else if (e->sysval_semantic == WINED3D_SV_PRIMITIVE_ID && args->primitive_id)
            {
                shader_addline(prologue, "MOV.S NVI%u%s, primitive.id.x;\n", r, mask);
                shader_addline(keep, "nvfp_keep.x ^= uint(gl_PrimitiveID);\n");
            }
            else if (e->sysval_semantic == WINED3D_SV_SAMPLE_INDEX)
            {
                if (!gl_info->supported[ARB_SAMPLE_SHADING])
                    return false;
                shader_addline(prologue, "MOV.S NVI%u%s, fragment.sampleid.x;\n", r, mask);
                shader_addline(keep, "nvfp_keep.x ^= uint(gl_SampleID);\n");
            }
            else if ((e->sysval_semantic == WINED3D_SV_RENDER_TARGET_ARRAY_INDEX
                    && !e->semantic_idx && gl_info->supported[ARB_FRAGMENT_LAYER_VIEWPORT])
                    || (e->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX && !e->semantic_idx))
            {
                return false;
            }
            else
            {
                /* The tag names the varying in the driver's program
                 * (nv_fastpath.c, nvfp_resolve_varying()). */
                shader_addline(prologue, "MOV.U NVI%u%s, @NVFPVAR%u@;\n", r, mask, map);
                shader_addline(keep, "nvfp_keep ^= floatBitsToUint(%s%u) * 0x%08xu;\n", input_name, map,
                        0x7a5e0001u | (map << 8));
            }
        }
    }
    return true;
}

/* Replaces every "@NVFPIN<r>@" in text with "NVI<r>", and every
 * "@NVFPEPILOGUE@" with "epilogue". Returns a new string. */
static char *shader_glsl_nvfp_bind_inputs(const char *text, const char *epilogue)
{
    struct wined3d_string_buffer out;
    const char *p = text;
    char *ret;

    if (!string_buffer_init(&out))
        return NULL;
    while (*p)
    {
        const char *at = strchr(p, '@');
        unsigned int r;
        int n = 0;

        if (!at)
        {
            shader_addline(&out, "%s", p);
            break;
        }
        if (at > p)
            shader_addline(&out, "%.*s", (int)(at - p), p);
        p = at;
        if (sscanf(p, "@NVFPIN%u@%n", &r, &n) == 1 && n > 0)
        {
            shader_addline(&out, "NVI%u", r);
            p += n;
        }
        else if (epilogue && !strncmp(p, "@NVFPEPILOGUE@", 14))
        {
            shader_addline(&out, "%s", epilogue);
            p += 14;
        }
        else
        {
            shader_addline(&out, "@");
            ++p;
        }
    }
    ret = strdup(out.buffer);
    string_buffer_free(&out);
    return ret;
}

/* The checks of a translation (shader_glsl_nvfp_translate()) after its body
 * is generated, for a variant whose draws give the texture views in
 * "shadow_mask" linear shadows. Returns false where the translation doesn't
 * apply. */
static bool shader_glsl_nvfp_check(const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader,
        const struct glsl_nvfp_program *program, uint64_t shadow_mask)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    uint64_t mask;
    unsigned int i;

    /* A texture view is reached through a linear shadow, which only views of
     * some layouts get (wined3d_unordered_access_view_gl_nvfp_shadowable());
     * the variant for a draw that binds another view there keeps the GLSL
     * path, which reads the view's texels. */
    if (program->uses.texture_mask & ~shadow_mask)
    {
        TRACE_(d3d_nvfp)("shader %p: texture views %#llx have no shadow.\n", shader,
                (unsigned long long)(program->uses.texture_mask & ~shadow_mask));
        return false;
    }
    /* A view's counter or texture shadow is read through a buffer texture on
     * a unit after the views' (view.c, wined3d_gl_limits_get_uav_texture_unit(),
     * nvfp_prepare_texture_shadow() and
     * wined3d_context_gl_bind_unordered_access_view_textures()). Outside the
     * pixel stage each view the body reaches is a texture the stage reads,
     * which keeps the view resident for the stage's own accesses. */
    mask = program->uses.counter_mask | program->uses.texture_mask;
    if (reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL)
        mask |= program->uses.uav_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        if (((program->uses.counter_mask | program->uses.texture_mask) & ((uint64_t)1 << i))
                && wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps,
                MAX_UNORDERED_ACCESS_VIEWS + i) == ~0u)
        {
            TRACE_(d3d_nvfp)("shader %p: no texture unit for the counter or shadow of view %u.\n", shader, i);
            return false;
        }
        if (reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL
                && wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, i) == ~0u)
        {
            TRACE_(d3d_nvfp)("shader %p: no texture unit for view %u.\n", shader, i);
            return false;
        }
    }
    for (i = 0; i < program->uses.cb_count; ++i)
    {
        unsigned int slot = program->uses.cb[i].slot;

        if (slot >= WINED3D_MAX_CBS || !wined3d_shader_cb_is_uniform(gl_info, reg_maps, slot)
                || program->uses.cb[i].offset >= reg_maps->cb_sizes[slot])
        {
            TRACE_(d3d_nvfp)("shader %p: constant buffer %u is not a uniform array.\n", shader, slot);
            return false;
        }
    }
    return true;
}

/* The start of a carrier's main() that reads what a translation's body reads
 * besides the stage's inputs: constant-buffer vectors, view bases, the views'
 * textures, counters and shadows. A pixel shader's buffer view without a texture
 * unit is read in the uniform block that keeps it resident
 * (wined3d_nvfp_anchor_slot()), which the body reads too (nv_fastpath.c,
 * nvfp_residency_fetches()). */
static void shader_glsl_nvfp_keep_resources(const struct wined3d_gl_info *gl_info, struct wined3d_string_buffer *keep,
        const struct wined3d_shader_reg_maps *reg_maps, const struct glsl_nvfp_program *program)
{
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    const char *nvfp_prefix = shader_glsl_nvfp_prefix(reg_maps->shader_version.type);
    char keep_view[160];
    unsigned int i;
    uint64_t mask;

    shader_addline(keep, "uvec4 nvfp_keep = uvec4(0u);\n");
    for (i = 0; i < program->uses.cb_count; ++i)
        shader_addline(keep, "nvfp_keep ^= %s_cb%u[%u];\n", prefix, program->uses.cb[i].slot,
                program->uses.cb[i].offset);
    mask = program->uses.uav_mask;
    while (mask)
    {
        bool anchored;

        i = wined3d_bit_scan64(&mask);
        anchored = wined3d_nvfp_anchor_slot(gl_info, reg_maps, i) != ~0u;
        shader_glsl_nvfp_view_keep(keep_view, sizeof(keep_view), reg_maps, prefix, i, anchored);
        shader_addline(keep, "nvfp_keep ^= %snvfp_base[%u];\n", nvfp_prefix, i);
        shader_addline(keep, "nvfp_keep.x ^= %s;\n", keep_view);
        if (!anchored && !(program->uses.texture_mask & ((uint64_t)1 << i)))
        {
            /* A read at the view's tag coordinate names the view's texture in
             * the driver's program (nv_fastpath.c, nvfp_resolve_view_texture()). */
            shader_addline(keep, "nvfp_keep ^= uvec4(imageLoad(%s_image%u, %d));\n",
                    prefix, i, (int)(0x7a5e8000u + i));
        }
    }
    /* A buffer shader resource view the body reads (nvfp_srv_load()): a read at the view's tag coordinate,
     * 0x7a5e9000 + its register, names its texture (nv_fastpath.c, NVFP_SRV_TAG). */
    for (i = 0; i < ARRAY_SIZE(program->uses.srv_mask) * 32; ++i)
    {
        enum wined3d_data_type data_type;

        if (!(program->uses.srv_mask[i / 32] & (1u << (i % 32))) || i >= ARRAY_SIZE(reg_maps->resource_info))
            continue;
        data_type = reg_maps->resource_info[i].data_type;
        shader_addline(keep, "nvfp_keep ^= %s(texelFetch(%s_sampler%u, %d));\n",
                data_type == WINED3D_DATA_UINT || data_type == WINED3D_DATA_INT ? "uvec4" : "floatBitsToUint",
                prefix, shader_glsl_find_sampler(&reg_maps->sampler_map, i, WINED3D_SAMPLER_DEFAULT),
                (int)(0x7a5e9000u + i));
    }
    /* A texture the body samples (nvfp_shader.c, nvfp_texture()): a size query at the tag level of detail
     * 0x7a5eb000 + the sampler's bind index, or for a multisample texture a fetch at that coordinate, names its
     * texture (nv_fastpath.c, NVFP_TEX_TAG). The level counts, constant pairs and texture pool parameters it
     * reads are read here too. */
    mask = program->uses.sampler_mask;
    while (mask)
    {
        const struct wined3d_shader_sampler_map_entry *entry;
        enum wined3d_shader_resource_type resource_type;
        enum wined3d_data_type data_type;
        int tag;

        i = wined3d_bit_scan64(&mask);
        if (i >= reg_maps->sampler_map.count)
            continue;
        entry = &reg_maps->sampler_map.entries[i];
        if (entry->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
            continue;
        resource_type = reg_maps->resource_info[entry->resource_idx].type;
        data_type = reg_maps->resource_info[entry->resource_idx].data_type;
        tag = (int)(0x7a5eb000u + entry->bind_idx);
        if (resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMS || resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY)
            shader_addline(keep, "nvfp_keep ^= %s(texelFetch(%s_sampler%u, ivec%u(%d, 0%s), 0));\n",
                    data_type == WINED3D_DATA_UINT || data_type == WINED3D_DATA_INT ? "uvec4" : "floatBitsToUint",
                    prefix, entry->bind_idx, resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMS ? 2 : 3, tag,
                    resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMS ? "" : ", 0");
        else if (resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_1D)
            shader_addline(keep, "nvfp_keep.x ^= uint(textureSize(%s_sampler%u, %d));\n", prefix, entry->bind_idx, tag);
        else
            shader_addline(keep, "nvfp_keep.x ^= uint(textureSize(%s_sampler%u, %d).x);\n", prefix, entry->bind_idx, tag);
    }
    mask = program->uses.levels_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        if (i < reg_maps->sampler_map.count)
            shader_addline(keep, "nvfp_keep.x ^= uint(%s_levels[%u]);\n", prefix, reg_maps->sampler_map.entries[i].bind_idx);
    }
    mask = program->uses.constant_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        if (i < reg_maps->sampler_map.count)
            shader_addline(keep, "nvfp_keep ^= %s_const%u[0] ^ %s_const%u[1];\n", prefix,
                    reg_maps->sampler_map.entries[i].bind_idx, prefix, reg_maps->sampler_map.entries[i].bind_idx);
    }
    mask = program->uses.pool_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        shader_addline(keep, "nvfp_keep ^= floatBitsToUint(%s_pool%u);\n", prefix, i);
    }
    mask = program->uses.counter_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        shader_addline(keep, "nvfp_keep ^= %snvfp_ctr[%u];\n", nvfp_prefix, i);
        shader_addline(keep, "nvfp_keep.x ^= texelFetch(%snvfp_counter%u, 0).x & (%snvfp_ctr[%u].w >> 31u);\n",
                nvfp_prefix, i, nvfp_prefix, i);
    }
    mask = program->uses.texture_mask;
    while (mask)
    {
        i = wined3d_bit_scan64(&mask);
        shader_addline(keep, "nvfp_keep.x ^= texelFetch(%snvfp_shadow%u, %d).x & (%snvfp_base[%u].w >> 31u);\n",
                nvfp_prefix, i, (int)(0x7a5e8000u + i), nvfp_prefix, i);
    }
}

/* Joins a translation's input prologue and body, binding the body's inputs
 * and putting "epilogue" at its ret (shader_glsl_nvfp_bind_inputs()), into
 * program->body. */
static bool shader_glsl_nvfp_set_body(struct glsl_nvfp_program *program, const char *prologue, const char *body,
        const char *epilogue)
{
    size_t size = strlen(prologue) + strlen(body) + 1;
    char *joined;

    if (!(joined = malloc(size)))
        return false;
    strcpy(joined, prologue);
    strcat(joined, body);
    program->body = shader_glsl_nvfp_bind_inputs(joined, epilogue);
    free(joined);
    return !!program->body;
}

/* A geometry shader's body: "prologue", then "body" with each "@NVFPEMIT@"
 * replaced by "epilogue". Returns a new string. */
static char *shader_glsl_nvfp_bind_emits(const char *body, const char *prologue, const char *epilogue)
{
    struct wined3d_string_buffer out;
    const char *p = body, *at;
    char *ret;

    if (!string_buffer_init(&out))
        return NULL;
    shader_addline(&out, "%s", prologue);
    while ((at = strstr(p, "@NVFPEMIT@")))
    {
        shader_addline(&out, "%.*s%s", (int)(at - p), p, epilogue);
        p = at + 10;
    }
    shader_addline(&out, "%s", p);
    ret = strdup(out.buffer);
    string_buffer_free(&out);
    return ret;
}

static const int wined3d_tir_sample_positions[4][16][2];

#define NVFP_GLSL_TIR_TAG(k) (0x7a5ec001u | ((unsigned int)(k) << 8))

/* The coverage of a forced sample count's pattern (log2 "log2_count") in a
 * translated pixel shader, computed as shader_glsl_generate_tir_coverage()'s
 * wined3d_tir_coverage() does, into NVTM.x, with NVTL.x all ones where it is
 * not zero. The snapped vertices and the window position are the carrier's
 * wined3d_tir_e0, wined3d_tir_e1 and wined3d_tir_pos, which it tags with
 * NVFP_GLSL_TIR_TAG(0..2) (nv_fastpath.c, @NVFPTIR<k>@). The edge function is
 * exact in 64 bits: its two products are formed as high and low words. */
static void shader_glsl_nvfp_tir_coverage(struct wined3d_string_buffer *prologue,
        struct wined3d_string_buffer *keep, unsigned int log2_count)
{
    static const char *const edge_start[3] = {"NVTE0.xyxy", "NVTE0.zwzw", "NVTE1.xyxy"};
    unsigned int count = 1u << log2_count, k, j;

    shader_addline(keep, "nvfp_keep ^= uvec4(wined3d_tir_e0) * 0x%08xu;\n", NVFP_GLSL_TIR_TAG(0));
    shader_addline(keep, "nvfp_keep ^= uvec4(wined3d_tir_e1) * 0x%08xu;\n", NVFP_GLSL_TIR_TAG(1));
    shader_addline(keep, "nvfp_keep.xy ^= floatBitsToUint(wined3d_tir_pos) * 0x%08xu;\n", NVFP_GLSL_TIR_TAG(2));

    shader_addline(prologue, "TEMP NVTE0, NVTE1, NVTC, NVTS, NVTQ, NVTR, NVTU, NVTV, NVTW, NVTM, NVTL, NVTK;\n");
    shader_addline(prologue, "TEMP NVTD0, NVTD1, NVTD2, NVTT0, NVTT1, NVTT2;\n");
    shader_addline(prologue, "MOV.U NVTE0, @NVFPTIR0@;\nMOV.U NVTE1, @NVFPTIR1@;\nMOV.U NVTC, {0, 0, 0, 0};\n");
    /* The pixel's centre in 16.8 fixed point. */
    shader_addline(prologue, "FLR.F NVTC.xy, @NVFPTIR2@;\nTRUNC.S NVTC.xy, NVTC;\n"
            "MAD.S NVTC.xy, NVTC, {256, 256, 0, 0}, {128, 128, 0, 0};\n");
    /* Each edge's direction, and whether it is a top or left edge. */
    shader_addline(prologue, "ADD.S NVTD0.xy, NVTE0.zwzw, -NVTE0.xyxy;\n"
            "ADD.S NVTD1.xy, NVTE1.xyxy, -NVTE0.zwzw;\nADD.S NVTD2.xy, NVTE0.xyxy, -NVTE1.xyxy;\n");
    for (j = 0; j < 3; ++j)
        shader_addline(prologue, "SLT.S NVTT%u.x, NVTD%u.yyyy, {0, 0, 0, 0}.x;\n"
                "SEQ.S NVTT%u.y, NVTD%u.yyyy, {0, 0, 0, 0}.x;\nSGT.S NVTT%u.z, NVTD%u.xxxx, {0, 0, 0, 0}.x;\n"
                "AND.U NVTT%u.y, NVTT%u.yyyy, NVTT%u.zzzz;\nOR.U NVTT%u.x, NVTT%u.xxxx, NVTT%u.yyyy;\n",
                j, j, j, j, j, j, j, j, j, j, j, j);
    /* A primitive that covers every sample, a point's square. */
    shader_addline(prologue, "SEQ.S NVTW.x, NVTE1.zzzz, {2, 0, 0, 0}.x;\nSEQ.S NVTW.y, NVTE1.zzzz, {1, 0, 0, 0}.x;\n"
            "OR.U NVTW.z, NVTW.xxxx, NVTW.yyyy;\nNOT.U NVTW.z, NVTW.zzzz;\nMOV.U NVTM.x, {0, 0, 0, 0}.x;\n");
    for (k = 0; k < count; ++k)
    {
        shader_addline(prologue, "ADD.S NVTS.xy, NVTC, {%#x, %#x, 0, 0};\n",
                (unsigned int)(wined3d_tir_sample_positions[log2_count - 1][k][0] * 16),
                (unsigned int)(wined3d_tir_sample_positions[log2_count - 1][k][1] * 16));
        /* The square: e0.xy <= s < e0.xy + 256. */
        shader_addline(prologue, "SGE.S NVTQ.xy, NVTS, NVTE0;\nADD.S NVTR.xy, NVTE0, {256, 256, 0, 0};\n"
                "SLT.S NVTQ.zw, NVTS.xyxy, NVTR.xyxy;\nAND.U NVTQ.x, NVTQ.xxxx, NVTQ.yyyy;\n"
                "AND.U NVTQ.x, NVTQ.xxxx, NVTQ.zzzz;\nAND.U NVTQ.x, NVTQ.xxxx, NVTQ.wwww;\n"
                "AND.U NVTV.y, NVTQ.xxxx, NVTW.yyyy;\nMOV.U NVTV.x, NVTW.zzzz;\n");
        /* The triangle: inside each edge, by the top-left rule on it. */
        for (j = 0; j < 3; ++j)
        {
            shader_addline(prologue, "ADD.S NVTR.xy, NVTS, -%s;\n", edge_start[j]);
            shader_addline(prologue, "MUL.S NVTR.z, NVTD%u.xxxx, NVTR.yyyy;\nMUL.HI.S NVTR.w, NVTD%u.xxxx, NVTR.yyyy;\n"
                    "MUL.S NVTU.z, NVTD%u.yyyy, NVTR.xxxx;\nMUL.HI.S NVTU.w, NVTD%u.yyyy, NVTR.xxxx;\n", j, j, j, j);
            shader_addline(prologue, "SLT.U NVTU.x, NVTR.zzzz, NVTU.zzzz;\nADD.U NVTR.z, NVTR.zzzz, -NVTU.zzzz;\n"
                    "ADD.S NVTR.w, NVTR.wwww, -NVTU.wwww;\nADD.S NVTR.w, NVTR.wwww, NVTU.xxxx;\n");
            shader_addline(prologue, "SGT.S NVTU.x, NVTR.wwww, {0, 0, 0, 0}.x;\nSEQ.S NVTU.y, NVTR.wwww, {0, 0, 0, 0}.x;\n"
                    "SNE.U NVTU.z, NVTR.zzzz, {0, 0, 0, 0}.x;\nAND.U NVTU.w, NVTU.yyyy, NVTU.zzzz;\n"
                    "OR.U NVTU.x, NVTU.xxxx, NVTU.wwww;\nSEQ.U NVTU.z, NVTR.zzzz, {0, 0, 0, 0}.x;\n"
                    "AND.U NVTU.y, NVTU.yyyy, NVTU.zzzz;\nAND.U NVTU.y, NVTU.yyyy, NVTT%u.xxxx;\n"
                    "OR.U NVTU.x, NVTU.xxxx, NVTU.yyyy;\nAND.U NVTV.x, NVTV.xxxx, NVTU.xxxx;\n", j);
        }
        shader_addline(prologue, "OR.U NVTV.x, NVTV.xxxx, NVTV.yyyy;\nOR.U NVTV.x, NVTV.xxxx, NVTW.xxxx;\n"
                "AND.U NVTV.x, NVTV.xxxx, {%#x, 0, 0, 0}.x;\nOR.U NVTM.x, NVTM.xxxx, NVTV.xxxx;\n", 1u << k);
    }
    shader_addline(prologue, "SNE.U NVTL.x, NVTM.xxxx, {0, 0, 0, 0}.x;\n");
}

/* Replaces every "token" in "text" with "value". Returns a new string. */
static char *shader_glsl_nvfp_replace(const char *text, const char *token, const char *value)
{
    struct wined3d_string_buffer out;
    size_t len = strlen(token);
    const char *p = text, *at;
    char *ret;

    if (!string_buffer_init(&out))
        return NULL;
    while ((at = strstr(p, token)))
    {
        shader_addline(&out, "%.*s%s", (int)(at - p), p, value);
        p = at + len;
    }
    shader_addline(&out, "%s", p);
    ret = strdup(out.buffer);
    string_buffer_free(&out);
    return ret;
}

/* Builds the translation and the carrier's GLSL ("keep", ending with the marker
 * written to output "loc") for a shader, or returns NULL where it doesn't apply.
 * With "query" the body adds its covered samples to the active occlusion
 * query's counter, as the carrier does (ps_compile_args.nvfp_query). */
static struct glsl_nvfp_program *shader_glsl_nvfp_translate(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, const struct ps_compile_args *args, unsigned int loc, bool query,
        BOOL frag_z, struct wined3d_string_buffer *keep)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    struct wined3d_string_buffer body, prologue, tail;
    struct wined3d_nvfp_samplers samplers;
    struct glsl_nvfp_program *program;
    bool ok = false;
    unsigned int i;

    /* The translated body writes the outputs itself, so a variant whose
     * epilogue changes them (shader_glsl_generate_ps_epilogue()) is not
     * translated. */
    if (reg_maps->shader_version.major < 4 || args->vp_mode != WINED3D_VP_MODE_SHADER
            || !shader_glsl_use_interface_blocks(gl_info) || args->srgb_correction || args->rt_alpha_swizzle
            || args->rt_uint_unorm
            || args->alpha_test_func + 1 != WINED3D_CMP_ALWAYS || args->coverage_test
            || reg_maps->sample_mask || reg_maps->stencil_ref)
        return NULL;
    if (!(program = calloc(1, sizeof(*program))))
        return NULL;
    program->type = WINED3D_SHADER_TYPE_PIXEL;
    if (!string_buffer_init(&body))
    {
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&prologue))
    {
        string_buffer_free(&body);
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&tail))
    {
        string_buffer_free(&prologue);
        string_buffer_free(&body);
        free(program);
        return NULL;
    }

    samplers.alias = NULL;
    for (i = 0; i < ARRAY_SIZE(args->sampler_alias); ++i)
        if (args->sampler_alias[i])
            samplers.alias = args->sampler_alias;
    samplers.pool_mask = args->pool_mask;
    /* A sample through a minimum or maximum filter is the GLSL's alone (shader_glsl_generate_minmax_functions()). */
    if (!wined3d_nvfp_generate_body(shader, &samplers, &body, &program->uses)
            || (program->uses.sampler_mask & args->minmax_mask))
    {
        TRACE_(d3d_nvfp)("pixel shader %p: not translated.\n", shader);
        goto done;
    }
    if (!shader_glsl_nvfp_check(gl_info, shader, program, args->nvfp_shadow_mask))
        goto done;

    /* At a forced sample count (wined3d_state_forced_samples()) the body
     * computes the coverage of the count's pattern, which is the input
     * coverage; its memory accesses happen only in pixels with coverage, as
     * the shader is not run for others, and it discards those at its end, as
     * the GLSL does (shader_glsl_generate_ps_epilogue()). The translation
     * reads its inputs at the pixel centre, so a shader whose inputs have
     * centroid or sample interpolation, or that runs once a sample, is not
     * translated there. */
    if (args->forced_samples)
    {
        const struct wined3d_shader_signature *signature = &shader->input_signature;
        unsigned int i;

        if (shader->u.ps.sample_position)
            goto done;
        for (i = 0; i < signature->element_count; ++i)
        {
            const struct wined3d_shader_signature_element *e = &signature->elements[i];
            enum wined3d_shader_interpolation_mode mode;

            if (e->register_idx >= 32 || !(program->uses.input_mask & (1u << e->register_idx)))
                continue;
            mode = wined3d_extract_interpolation_mode(shader->u.ps.interpolation_mode,
                    shader->u.ps.input_reg_map[e->register_idx]);
            if (e->sysval_semantic == WINED3D_SV_SAMPLE_INDEX || mode == WINED3DSIM_LINEAR_CENTROID
                    || mode == WINED3DSIM_LINEAR_NOPERSPECTIVE_CENTROID || mode == WINED3DSIM_LINEAR_SAMPLE
                    || mode == WINED3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE)
            {
                TRACE_(d3d_nvfp)("pixel shader %p: input %u at a forced sample count.\n", shader, e->register_idx);
                goto done;
            }
        }
    }
    shader_glsl_nvfp_keep_resources(gl_info, keep, reg_maps, program);
    if (args->forced_samples)
        shader_glsl_nvfp_tir_coverage(&prologue, keep, args->forced_samples);
    /* The geometry shader's depth bias (ps_compile_args.depth_bias): the
     * depth shader_glsl_generate_depth_bias_write() writes, from the bias and
     * depth range in NVDB.xyz, which the carrier tags with
     * NVFP_GLSL_TIR_TAG(3) (nv_fastpath.c, @NVFPTIR3@). */
    if (args->depth_bias)
    {
        shader_addline(keep, "nvfp_keep.xyz ^= floatBitsToUint(wined3d_depth_bias_ps) * 0x%08xu;\n",
                NVFP_GLSL_TIR_TAG(3));
        shader_addline(&prologue, "TEMP NVDB;\nMOV.U NVDB, {0, 0, 0, 0};\nMOV.U NVDB.xyz, @NVFPTIR3@;\n"
                "ADD.F NVDB.w, fragment.position.z, NVDB.x;\nMAX.F NVDB.w, NVDB.w, NVDB.y;\n"
                "MIN.F result.depth.z, NVDB.w, NVDB.z;\n");
    }
    if (!shader_glsl_nvfp_inputs(gl_info, shader, args, program->uses.input_mask, frag_z, &prologue, keep))
    {
        TRACE_(d3d_nvfp)("pixel shader %p: an input the translation doesn't form.\n", shader);
        goto done;
    }
    /* What the program does at its end: at its last instruction, and before each early return (@NVFPPSEND@,
     * nvfp_shader.c). */
    if (args->forced_samples && query)
    {
        /* Each pixel with coverage adds the number of its covered samples
         * less one (wined3d_context_gl_prepare_nvfp_query()). */
        shader_addline(keep, "nvfp_keep ^= nvfp_query;\n");
        shader_addline(&prologue, "LONG TEMP NVTA;\n");
        shader_addline(&tail, "BTC.U NVTK.y, NVTM.xxxx;\nADD.U NVTK.y, NVTK.yyyy, {0xffffffff, 0, 0, 0}.x;\n"
                "SNE.U NVTK.z, @NVFPUNI:nvfp_query@.zzzz, {0, 0, 0, 0}.x;\nAND.U NVTK.z, NVTK.zzzz, NVTL.xxxx;\n"
                "PK64.U NVTA.x, @NVFPUNI:nvfp_query@;\nMOV.U.CC NVTK.w, NVTK.zzzz;\nIF NE.w;\n"
                "ATOM.ADD.U32 NVTK.x, NVTK.yyyy, NVTA.x;\nENDIF;\n");
    }
    if (args->forced_samples)
        shader_addline(&tail, "MOV.U.CC NVTK.x, NVTM.xxxx;\nKIL EQ.x;\n");
    shader_addline(&body, "%s", tail.buffer);
    if (!shader_glsl_nvfp_set_body(program, prologue.buffer, body.buffer, NULL))
        goto done;
    {
        char *replaced;

        replaced = shader_glsl_nvfp_replace(program->body, "@NVFPPSEND@", tail.buffer);
        free(program->body);
        if (!(program->body = replaced))
            goto done;

        replaced = shader_glsl_nvfp_replace(program->body, "@NVFPCOVERAGE@",
                args->forced_samples ? "NVTM" : "fragment.samplemask");
        free(program->body);
        if (!(program->body = replaced))
            goto done;
        replaced = shader_glsl_nvfp_replace(program->body, "@NVFPLIVE@",
                args->forced_samples ? "AND.U NVT2.y, NVT2.y, NVTL.x;" : "");
        free(program->body);
        if (!(program->body = replaced))
            goto done;
    }
    shader_addline(keep, "nvfp_s%u = uvec4(nvfp_keep.x ^ nvfp_keep.y ^ nvfp_keep.z ^ nvfp_keep.w, 0u, "
            "0x00000000u, 0x%08xu);\n", loc, NVFP_GLSL_MAGIC | NVFP_GLSL_FULLBODY);
    TRACE_(d3d_nvfp)("pixel shader %p: translated (%u bytes).\n", shader, (unsigned int)strlen(program->body));
    ok = true;

done:
    string_buffer_free(&prologue);
    string_buffer_free(&body);
    string_buffer_free(&tail);
    if (!ok)
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    return program;
}

/* The tag a vertex or geometry shader's carrier multiplies varying "k" by
 * (shader_glsl_nvfp_translate_vs(); nv_fastpath.c, NVFP_OUT_TAG). */
#define NVFP_GLSL_OUT_TAG(k) (0x7a5e4001u | ((unsigned int)(k) << 8))

/* The instructions that write a vertex or geometry shader's outputs, kept in
 * NVO<register> (nvfp_shader.c), as its GLSL does
 * (shader_glsl_setup_sm3_rasterizer_input() and
 * shader_glsl_setup_sm4_shader_output()): with "rasterizer_setup" the position
 * adjusted by pos_fixup ("fixup") and zero for the varyings before
 * "input_count" the shader doesn't write; the varyings of the registers before
 * "input_count", as @NVFPOUT<register>@ (nv_fastpath.c,
 * nvfp_resolve_output()); and with "point_size" a point size of 1. With
 * "frag_z" the position's clip-space depth also goes to wined3d_frag_z
 * (wined3d_shader_frag_z(), shader_glsl_fixup_position()), @NVFPOUTC31@:
 * the varyings are registers 0 to 30. The
 * position's temporary goes to "prologue", what the carrier reads to "keep".
 * Returns false for an output the translation doesn't form: a system value
 * other than the position (and a geometry shader's primitive id, a varying). */
static bool shader_glsl_nvfp_output_epilogue(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, BOOL rasterizer_setup, unsigned int input_count, BOOL point_size,
        BOOL fixup, BOOL frag_z, struct wined3d_string_buffer *epilogue, struct wined3d_string_buffer *prologue,
        struct wined3d_string_buffer *keep)
{
    const struct wined3d_shader_signature *output_signature = &shader->output_signature;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    bool position = false;
    uint32_t written = 0;
    unsigned int i;
    char mask[6];

    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &output_signature->elements[i];

        if (e->register_idx >= 32 || !(reg_maps->output_registers & (1u << e->register_idx)) || e->stream_idx
                || !(e->mask & WINED3DSP_WRITEMASK_ALL))
            continue;
        if (e->sysval_semantic && (e->sysval_semantic != WINED3D_SV_POSITION || e->semantic_idx)
                && !(e->sysval_semantic == WINED3D_SV_PRIMITIVE_ID
                && reg_maps->shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY))
        {
            TRACE_(d3d_nvfp)("shader %p: system value output %#x.\n", shader, e->sysval_semantic);
            return false;
        }
        /* Source swizzles are positional, so the destination's mask picks
         * the components. */
        shader_glsl_write_mask_to_str(e->mask & WINED3DSP_WRITEMASK_ALL, mask);
        if (rasterizer_setup && e->sysval_semantic == WINED3D_SV_POSITION)
        {
            shader_addline(epilogue, "MOV.F NVP%s, NVO%u;\n", mask, e->register_idx);
            position = true;
        }
        if (e->register_idx < input_count)
        {
            shader_addline(epilogue, "MOV.U @NVFPOUT%u@%s, NVO%u;\n", e->register_idx, mask, e->register_idx);
            written |= 1u << e->register_idx;
        }
    }
    for (i = 0; rasterizer_setup && i < input_count; ++i)
    {
        if (!(written & (1u << i)))
            shader_addline(epilogue, "MOV.U @NVFPOUT%u@, {0, 0, 0, 0};\n", i);
    }
    if (point_size)
        shader_addline(epilogue, "MOV.F result.pointsize.x, {1, 0, 0, 0}.x;\n");
    if (frag_z && input_count >= 32)
        return false;
    if (position)
    {
        if (frag_z)
            shader_addline(epilogue, "MOV.F @NVFPOUTC31@, NVP.z;\n");
        if (fixup)
        {
            shader_addline(epilogue, "MUL.F NVP.y, NVP.y, @NVFPUNI:pos_fixup@.y;\n");
            shader_addline(epilogue, "MAD.F NVP.xy, @NVFPUNI:pos_fixup@.zwzw, NVP.wwww, NVP;\n");
            shader_addline(epilogue, "MAD.F NVP.z, NVP.z, {2, 2, 2, 2}, -NVP.w;\n");
            shader_addline(keep, "nvfp_keep ^= floatBitsToUint(pos_fixup);\n");
        }
        shader_addline(epilogue, "MOV.F result.position, NVP;\n");
        shader_addline(prologue, "TEMP NVP;\nMOV.U NVP, {0, 0, 0, 0};\n");
    }
    return true;
}

/* The end of the start of a vertex or geometry shader's carrier
 * (shader_glsl_nvfp_translate_vs()): a branch no draw takes that writes each
 * varying before "input_count" tagged, and the position as the marker the
 * assembler hook finds the body by. A geometry shader's branch emits the
 * vertex, which keeps the writes in its program. */
static void shader_glsl_nvfp_carrier_branch(struct wined3d_string_buffer *keep, const struct glsl_nvfp_program *program,
        BOOL rasterizer_setup, unsigned int input_count, BOOL frag_z)
{
    uint64_t views = program->uses.uav_mask;
    unsigned int i, first = wined3d_bit_scan64(&views);

    shader_addline(keep, "const uint nvfp_id = 0x00000000u;\n");
    shader_addline(keep, "if ((%snvfp_base[%u].w >> 31u) != 0u)\n{\n", shader_glsl_nvfp_prefix(program->type), first);
    for (i = 0; i < input_count; ++i)
        shader_addline(keep, rasterizer_setup ? "    shader_out.reg%u = uintBitsToFloat(nvfp_keep * 0x%08xu);\n"
                : "    shader_out.reg[%u] = uintBitsToFloat(nvfp_keep * 0x%08xu);\n", i, NVFP_GLSL_OUT_TAG(i));
    if (frag_z) /* shader_glsl_nvfp_output_epilogue() */
        shader_addline(keep, "    wined3d_frag_z = uintBitsToFloat(nvfp_keep.x * 0x%08xu);\n", NVFP_GLSL_OUT_TAG(31));
    shader_addline(keep, "    gl_Position = uintBitsToFloat(nvfp_keep * uvec4(0x%08xu, nvfp_id, 0x%08xu, nvfp_id));\n",
            NVFP_GLSL_MAGIC | NVFP_GLSL_FULLBODY, NVFP_GLSL_MAGIC | NVFP_GLSL_FULLBODY);
    if (program->type == WINED3D_SHADER_TYPE_GEOMETRY)
        shader_addline(keep, "    EmitVertex();\n");
    shader_addline(keep, "    return;\n}\n");
}

/* A vertex shader's translation (see shader_glsl_nvfp_translate()). The body
 * keeps the shader's outputs in temporaries (nvfp_shader.c) and ends, at the
 * shader's ret, with an epilogue that writes them as the GLSL epilogue does
 * (shader_glsl_generate_vs_epilogue(), shader_glsl_nvfp_output_epilogue()).
 * The start of the carrier's main() reads everything the body reads, then has
 * a branch no draw takes, since bit 31 of a view base's .w is never set
 * (wined3d_glsl_set_nvfp_base()). The branch writes each varying as those reads
 * multiplied by NVFP_GLSL_OUT_TAG(varying), which names the varying's output
 * in the driver's program (nv_fastpath.c, nvfp_resolve_output()), and the
 * position as those reads multiplied by {marker, id, marker, id}, by which the
 * assembler hook finds the body registered for the program
 * (nvfp_find_stage_marker()). The rest of the carrier is the shader's own
 * GLSL, which is what runs where the hook substitutes nothing. Returns NULL
 * where the translation doesn't apply: a shader writing system values other
 * than the position, user clip planes, or converted vertex attributes. */
static struct glsl_nvfp_program *shader_glsl_nvfp_translate_vs(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, const struct vs_compile_args *args, struct wined3d_string_buffer *keep)
{
    const struct wined3d_shader_signature *input_signature = &shader->input_signature;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    BOOL rasterizer_setup = args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL;
    struct wined3d_string_buffer body, prologue, epilogue;
    struct wined3d_nvfp_samplers vs_samplers;
    struct glsl_nvfp_program *program;
    unsigned int i, r, input_count;
    uint32_t inputs;
    bool ok = false;
    char mask[6];

    if (reg_maps->shader_version.major < 4 || !shader_glsl_use_interface_blocks(gl_info)
            || args->clip_enabled || args->r11g11b10_map)
        return NULL;
    input_count = args->next_shader_input_count;
    if (rasterizer_setup)
        input_count = min(vec4_varyings(4, gl_info), input_count);
    input_count = min(input_count, 32);

    if (!(program = calloc(1, sizeof(*program))))
        return NULL;
    program->type = WINED3D_SHADER_TYPE_VERTEX;
    if (!string_buffer_init(&body))
    {
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&prologue))
    {
        string_buffer_free(&body);
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&epilogue))
    {
        string_buffer_free(&prologue);
        string_buffer_free(&body);
        free(program);
        return NULL;
    }

    vs_samplers.alias = NULL;
    vs_samplers.pool_mask = args->pool_mask;
    if (!wined3d_nvfp_generate_body(shader, &vs_samplers, &body, &program->uses) || !program->uses.uav_mask
            || (program->uses.sampler_mask & args->minmax_mask))
    {
        TRACE_(d3d_nvfp)("vertex shader %p: not translated.\n", shader);
        goto done;
    }
    if (!shader_glsl_nvfp_check(gl_info, shader, program, args->nvfp_shadow_mask))
        goto done;
    shader_glsl_nvfp_keep_resources(gl_info, keep, reg_maps, program);
    if (!shader_glsl_nvfp_output_epilogue(gl_info, shader, rasterizer_setup, input_count,
            args->point_size && !reg_maps->point_size, rasterizer_setup && !gl_info->supported[ARB_CLIP_CONTROL],
            rasterizer_setup && args->frag_z, &epilogue, &prologue, keep))
        goto done;

    /* The inputs: vertex attributes, named in the driver's program by the
     * tag NVFP_VAR_TAG (nv_fastpath.c, nvfp_resolve_varying()), and the
     * vertex and instance ids as shader_glsl_declare_generic_vertex_attribute()
     * forms them. An attribute the GLSL swizzles (vs_compile_args.swizzle_map)
     * is not formed. */
    if (program->uses.input_mask & args->swizzle_map)
    {
        TRACE_(d3d_nvfp)("vertex shader %p: swizzled inputs %#x.\n", shader,
                (unsigned int)(program->uses.input_mask & args->swizzle_map));
        goto done;
    }
    inputs = program->uses.input_mask;
    while (inputs)
    {
        r = wined3d_bit_scan(&inputs);
        shader_addline(&prologue, "TEMP NVI%u;\nMOV.U NVI%u, {0, 0, 0, 0};\n", r, r);
        for (i = 0; i < input_signature->element_count; ++i)
        {
            const struct wined3d_shader_signature_element *e = &input_signature->elements[i];

            if (e->register_idx != r || !(e->mask & WINED3DSP_WRITEMASK_ALL))
                continue;
            shader_glsl_nvfp_write_mask(mask, e->mask & WINED3DSP_WRITEMASK_ALL);
            if (e->sysval_semantic == WINED3D_SV_VERTEX_ID)
            {
                shader_addline(&prologue, "ADD.S NVI%u.x, vertex.id.x, -@NVFPUNI:base_vertex_id@.x;\n", r);
                shader_addline(keep, "nvfp_keep.x ^= uint(gl_VertexID) ^ uint(base_vertex_id);\n");
            }
            else if (e->sysval_semantic == WINED3D_SV_INSTANCE_ID)
            {
                shader_addline(&prologue, "MOV.S NVI%u.x, vertex.instance.x;\n", r);
                shader_addline(keep, "nvfp_keep.x ^= uint(gl_InstanceID);\n");
            }
            else if (e->sysval_semantic && e->sysval_semantic != WINED3D_SV_POSITION)
            {
                TRACE_(d3d_nvfp)("vertex shader %p: system value input %#x.\n", shader, e->sysval_semantic);
                goto done;
            }
            else if (wined3d_vs_attrib_location(shader, gl_info->limits.vertex_attribs, r)
                    < gl_info->limits.vertex_attribs)
            {
                shader_addline(&prologue, "MOV.U NVI%u%s, @NVFPVAR%u@;\n", r, mask, r);
                shader_addline(keep, "nvfp_keep ^= floatBitsToUint(vs_in%u) * 0x%08xu;\n", r, 0x7a5e0001u | (r << 8));
            }
        }
    }
    if (!shader_glsl_nvfp_set_body(program, prologue.buffer, body.buffer, epilogue.buffer))
        goto done;
    shader_glsl_nvfp_carrier_branch(keep, program, rasterizer_setup, input_count, rasterizer_setup && args->frag_z);
    TRACE_(d3d_nvfp)("vertex shader %p: translated (%u bytes).\n", shader, (unsigned int)strlen(program->body));
    ok = true;

done:
    string_buffer_free(&epilogue);
    string_buffer_free(&prologue);
    string_buffer_free(&body);
    if (!ok)
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    return program;
}

/* A geometry shader's translation (see shader_glsl_nvfp_translate_vs()). The
 * body writes the outputs, as setup_gs_output() and the position adjustment
 * do, at each vertex it emits. An input, register r of vertex v, is
 * @NVFPGSIN<v>_<r>@: the carrier tags register r of the first vertex, which
 * names the register's input in the driver's program (nv_fastpath.c,
 * nvfp_resolve_gs_input()). Returns NULL where the translation doesn't apply:
 * stream output, rasterization off, forced sample counts, layer passes,
 * viewport arrays, texture views without a linear shadow
 * (gs_compile_args.nvfp_shadow_mask), outputs other than the position,
 * varyings and the primitive id. */
static struct glsl_nvfp_program *shader_glsl_nvfp_translate_gs(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, const struct gs_compile_args *args, struct wined3d_string_buffer *keep)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    struct wined3d_string_buffer body, prologue, epilogue;
    struct glsl_nvfp_program *program;
    unsigned int r, input_count;
    uint32_t inputs;
    bool ok = false;

    if (reg_maps->shader_version.major < 4 || !shader_glsl_use_interface_blocks(gl_info) || !shader->function
            || shader->u.gs.so_desc || is_rasterization_disabled(shader) || args->forced_samples > 1
            || args->layer_pass || reg_maps->viewport_array || args->depth_bias)
        return NULL;
    input_count = min(min(vec4_varyings(4, gl_info), args->output_count), 32);

    if (!(program = calloc(1, sizeof(*program))))
        return NULL;
    program->type = WINED3D_SHADER_TYPE_GEOMETRY;
    if (!string_buffer_init(&body))
    {
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&prologue))
    {
        string_buffer_free(&body);
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&epilogue))
    {
        string_buffer_free(&prologue);
        string_buffer_free(&body);
        free(program);
        return NULL;
    }

    if (!wined3d_nvfp_generate_body(shader, NULL, &body, &program->uses) || !program->uses.uav_mask
            || (program->uses.sampler_mask & args->minmax_mask))
    {
        TRACE_(d3d_nvfp)("geometry shader %p: not translated.\n", shader);
        goto done;
    }
    if (!shader_glsl_nvfp_check(gl_info, shader, program, args->nvfp_shadow_mask))
        goto done;
    shader_glsl_nvfp_keep_resources(gl_info, keep, reg_maps, program);
    if (!shader_glsl_nvfp_output_epilogue(gl_info, shader, TRUE, input_count, FALSE,
            !gl_info->supported[ARB_CLIP_CONTROL], args->frag_z, &epilogue, &prologue, keep))
        goto done;
    shader_addline(&epilogue, "EMIT;\n");

    inputs = program->uses.input_mask;
    while (inputs)
    {
        r = wined3d_bit_scan(&inputs);
        shader_addline(keep, "nvfp_keep ^= floatBitsToUint(shader_in[0].reg[%u]) * 0x%08xu;\n",
                r, 0x7a5e0001u | (r << 8));
    }
    if (program->uses.primitive_id)
        shader_addline(keep, "nvfp_keep.x ^= uint(gl_PrimitiveIDIn);\n");
    if (program->uses.invocation_id)
        shader_addline(keep, "nvfp_keep.x ^= uint(gl_InvocationID);\n");
    if (!(program->body = shader_glsl_nvfp_bind_emits(body.buffer, prologue.buffer, epilogue.buffer)))
        goto done;
    shader_glsl_nvfp_carrier_branch(keep, program, TRUE, input_count, args->frag_z);
    TRACE_(d3d_nvfp)("geometry shader %p: translated (%u bytes).\n", shader, (unsigned int)strlen(program->body));
    ok = true;

done:
    string_buffer_free(&epilogue);
    string_buffer_free(&prologue);
    string_buffer_free(&body);
    if (!ok)
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    return program;
}

/* A domain shader's translation (see shader_glsl_nvfp_translate_vs()). The
 * body ends, at the shader's ret, with the outputs written as
 * shader_glsl_generate_ds_epilogue() does. A control point input, register r
 * of control point c, is @NVFPGSIN<c>_<r>@, which the carrier tags on the
 * first control point (nv_fastpath.c, nvfp_resolve_gs_input()). The patch
 * constant registers it reads are temporaries the prologue fills from the
 * user patch constants, which the carrier tags with NVFP_GLSL_PATCH_TAG; the
 * domain location is the program's tessellation coordinate. Returns NULL where
 * the translation doesn't apply: tessellation factors read as patch
 * constants, texture views without a linear shadow
 * (ds_compile_args.nvfp_shadow_mask), outputs other than the position and
 * varyings. */
#define NVFP_GLSL_PATCH_TAG(k) (0x7a5e2001u | ((unsigned int)(k) << 8))
static struct glsl_nvfp_program *shader_glsl_nvfp_translate_ds(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, const struct ds_compile_args *args, struct wined3d_string_buffer *keep)
{
    const struct wined3d_shader_signature *patch_signature = &shader->patch_constant_signature;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    BOOL rasterizer_setup = args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL;
    struct wined3d_string_buffer body, prologue, epilogue;
    unsigned int i, r, input_count, user_constant;
    struct glsl_nvfp_program *program;
    uint32_t mask32;
    bool ok = false;
    char mask[6];

    if (reg_maps->shader_version.major < 4 || !shader_glsl_use_interface_blocks(gl_info))
        return NULL;
    input_count = args->output_count;
    if (rasterizer_setup)
        input_count = min(vec4_varyings(4, gl_info), input_count);
    input_count = min(input_count, 32);

    if (!(program = calloc(1, sizeof(*program))))
        return NULL;
    program->type = WINED3D_SHADER_TYPE_DOMAIN;
    if (!string_buffer_init(&body))
    {
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&prologue))
    {
        string_buffer_free(&body);
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&epilogue))
    {
        string_buffer_free(&prologue);
        string_buffer_free(&body);
        free(program);
        return NULL;
    }

    if (!wined3d_nvfp_generate_body(shader, NULL, &body, &program->uses) || !program->uses.uav_mask
            || (program->uses.sampler_mask & args->minmax_mask))
    {
        TRACE_(d3d_nvfp)("domain shader %p: not translated.\n", shader);
        goto done;
    }
    if (!shader_glsl_nvfp_check(gl_info, shader, program, args->nvfp_shadow_mask))
        goto done;
    shader_glsl_nvfp_keep_resources(gl_info, keep, reg_maps, program);
    if (!shader_glsl_nvfp_output_epilogue(gl_info, shader, rasterizer_setup, input_count, FALSE,
            rasterizer_setup && !gl_info->supported[ARB_CLIP_CONTROL], rasterizer_setup && args->frag_z,
            &epilogue, &prologue, keep))
        goto done;

    mask32 = program->uses.input_mask;
    while (mask32)
    {
        r = wined3d_bit_scan(&mask32);
        if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS)
            shader_addline(keep, "nvfp_keep ^= floatBitsToUint(hs_ds_reg%u[0]) * 0x%08xu;\n", r, 0x7a5e0001u | (r << 8));
        else
            shader_addline(keep, "nvfp_keep ^= floatBitsToUint(shader_in[0].reg[%u]) * 0x%08xu;\n",
                    r, 0x7a5e0001u | (r << 8));
    }
    /* The patch constants, as setup_patch_constant_input() forms vpc[]. */
    mask32 = program->uses.patch_constant_mask;
    while (mask32)
    {
        r = wined3d_bit_scan(&mask32);
        shader_addline(&prologue, "TEMP NVPC%u;\nMOV.U NVPC%u, {0, 0, 0, 0};\n", r, r);
    }
    for (i = 0, user_constant = 0; i < patch_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &patch_signature->elements[i];

        r = e->register_idx;
        if (e->sysval_semantic)
        {
            if (r < 32 && (program->uses.patch_constant_mask & (1u << r)))
            {
                TRACE_(d3d_nvfp)("domain shader %p: tessellation factor %#x read.\n", shader, e->sysval_semantic);
                goto done;
            }
            continue;
        }
        if (r < 32 && (program->uses.patch_constant_mask & (1u << r)) && (e->mask & WINED3DSP_WRITEMASK_ALL))
        {
            shader_glsl_nvfp_write_mask(mask, e->mask & WINED3DSP_WRITEMASK_ALL);
            shader_addline(&prologue, "MOV.U NVPC%u%s, @NVFPPATCH%u@;\n", r, mask, user_constant);
            shader_addline(keep, "nvfp_keep ^= floatBitsToUint(user_patch_constant[%u]) * 0x%08xu;\n",
                    user_constant, NVFP_GLSL_PATCH_TAG(user_constant));
        }
        ++user_constant;
    }
    if (program->uses.primitive_id)
        shader_addline(keep, "nvfp_keep.x ^= uint(gl_PrimitiveID);\n");
    if (program->uses.domain_location)
        shader_addline(keep, "nvfp_keep ^= floatBitsToUint(gl_TessCoord.xyzx);\n");
    if (!shader_glsl_nvfp_set_body(program, prologue.buffer, body.buffer, epilogue.buffer))
        goto done;
    shader_glsl_nvfp_carrier_branch(keep, program, rasterizer_setup, input_count, rasterizer_setup && args->frag_z);
    TRACE_(d3d_nvfp)("domain shader %p: translated (%u bytes).\n", shader, (unsigned int)strlen(program->body));
    ok = true;

done:
    string_buffer_free(&epilogue);
    string_buffer_free(&prologue);
    string_buffer_free(&body);
    if (!ok)
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    return program;
}

static uint32_t shader_glsl_signature_registers(const struct wined3d_shader_signature *signature);

/* A hull shader's translation (see shader_glsl_nvfp_translate_vs(); nvfp_shader.c,
 * nvfp_generate_hull()). The body's control-point phase ends with the outputs
 * written as setup_hs_output() writes them: each register of the output
 * signature to @NVFPOUT<register>@, zero for one the shader doesn't write.
 * Its patch phases write the user patch constants to @NVFPPOUT<constant>@.
 * The start of the carrier's main() ("keep") reads what the body reads, the
 * input control points' registers on the first control point multiplied by
 * NVFP_VAR_TAG(register) and the output control points' on the first output
 * control point by NVFP_GLSL_OCP_TAG(register) (nv_fastpath.c,
 * nvfp_resolve_gs_input()). The end of its main() ("branch") is a branch no
 * draw takes, as a hull shader's barrier() may follow no return; it writes
 * each per-vertex output register as those reads multiplied by
 * NVFP_GLSL_OUT_TAG(register), each user patch constant by
 * NVFP_GLSL_POUT_TAG(constant) (nv_fastpath.c, nvfp_resolve_output()), and
 * the control point's position as the marker. "shadow_mask" is the texture
 * views with a linear shadow (wined3d_context_gl.hs_nvfp_shadow_mask).
 * Returns NULL where the translation doesn't apply: texture views without a
 * shadow, constant buffers that are not uniform arrays
 * (shader_glsl_nvfp_check()), or outputs in interface blocks (without
 * WINED3D_QUIRK_NO_TESS_IO_BLOCKS). */
#define NVFP_GLSL_POUT_TAG(k) (0x7a5e6001u | ((unsigned int)(k) << 8))
#define NVFP_GLSL_OCP_TAG(k) (0x7a5ea001u | ((unsigned int)(k) << 8))
static struct glsl_nvfp_program *shader_glsl_nvfp_translate_hs(const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, uint64_t shadow_mask, struct wined3d_string_buffer *keep,
        struct wined3d_string_buffer *branch)
{
    const struct wined3d_shader_signature *output_signature = &shader->output_signature;
    const struct wined3d_shader_signature *patch_signature = &shader->patch_constant_signature;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    unsigned int i, r, count, user_constants = 0;
    struct wined3d_string_buffer body, epilogue;
    struct glsl_nvfp_program *program;
    uint32_t mask32, registers, written = 0;
    uint64_t views;
    bool ok = false;
    char mask[6];

    if (reg_maps->shader_version.major < 5 || !shader_glsl_use_interface_blocks(gl_info)
            || !(gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS))
        return NULL;
    count = min(shader->limits->packed_output, 32);
    registers = shader_glsl_signature_registers(output_signature) & (count < 32 ? (1u << count) - 1 : ~0u);

    if (!(program = calloc(1, sizeof(*program))))
        return NULL;
    program->type = WINED3D_SHADER_TYPE_HULL;
    if (!string_buffer_init(&body))
    {
        free(program);
        return NULL;
    }
    if (!string_buffer_init(&epilogue))
    {
        string_buffer_free(&body);
        free(program);
        return NULL;
    }

    if (!wined3d_nvfp_generate_body(shader, NULL, &body, &program->uses) || !program->uses.uav_mask)
    {
        TRACE_(d3d_nvfp)("hull shader %p: not translated.\n", shader);
        goto done;
    }
    if (!shader_glsl_nvfp_check(gl_info, shader, program, shadow_mask))
        goto done;
    shader_glsl_nvfp_keep_resources(gl_info, keep, reg_maps, program);

    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &output_signature->elements[i];

        r = e->register_idx;
        if (e->stream_idx || r >= count || !(reg_maps->output_registers & (1u << r))
                || !(e->mask & WINED3DSP_WRITEMASK_ALL))
            continue;
        written |= 1u << r;
        shader_glsl_nvfp_write_mask(mask, e->mask & WINED3DSP_WRITEMASK_ALL);
        shader_addline(&epilogue, "MOV.U @NVFPOUT%u@%s, NVO%u;\n", r, mask, r);
    }
    mask32 = registers & ~written;
    while (mask32)
        shader_addline(&epilogue, "MOV.U @NVFPOUT%u@, {0, 0, 0, 0};\n", wined3d_bit_scan(&mask32));

    mask32 = program->uses.input_mask;
    while (mask32)
    {
        r = wined3d_bit_scan(&mask32);
        shader_addline(keep, "nvfp_keep ^= floatBitsToUint(shader_in[0].reg[%u]) * 0x%08xu;\n",
                r, 0x7a5e0001u | (r << 8));
    }
    mask32 = program->uses.output_cp_mask;
    while (mask32)
    {
        r = wined3d_bit_scan(&mask32);
        if (!(registers & (1u << r)))
        {
            TRACE_(d3d_nvfp)("hull shader %p: output control point register %u is no output.\n", shader, r);
            goto done;
        }
        shader_addline(keep, "nvfp_keep ^= floatBitsToUint(hs_ds_reg%u[0]) * 0x%08xu;\n", r, NVFP_GLSL_OCP_TAG(r));
    }
    if (program->uses.primitive_id)
        shader_addline(keep, "nvfp_keep.x ^= uint(gl_PrimitiveID);\n");
    shader_addline(keep, "nvfp_keep.x ^= uint(gl_InvocationID);\n");

    views = program->uses.uav_mask;
    shader_addline(branch, "const uint nvfp_id = 0x00000000u;\n");
    shader_addline(branch, "if ((hs_nvfp_base[%u].w >> 31u) != 0u)\n{\n", wined3d_bit_scan64(&views));
    mask32 = registers;
    while (mask32)
    {
        r = wined3d_bit_scan(&mask32);
        shader_addline(branch, "    hs_ds_reg%u[gl_InvocationID] = uintBitsToFloat(nvfp_keep * 0x%08xu);\n",
                r, NVFP_GLSL_OUT_TAG(r));
    }
    for (i = 0; i < patch_signature->element_count; ++i)
    {
        if (!patch_signature->elements[i].sysval_semantic)
        {
            shader_addline(branch, "    user_patch_constant[%u] = uintBitsToFloat(nvfp_keep * 0x%08xu);\n",
                    user_constants, NVFP_GLSL_POUT_TAG(user_constants));
            ++user_constants;
        }
    }
    shader_addline(branch, "    gl_out[gl_InvocationID].gl_Position = "
            "uintBitsToFloat(nvfp_keep * uvec4(0x%08xu, nvfp_id, 0x%08xu, nvfp_id));\n}\n",
            NVFP_GLSL_MAGIC | NVFP_GLSL_FULLBODY, NVFP_GLSL_MAGIC | NVFP_GLSL_FULLBODY);

    if (!shader_glsl_nvfp_set_body(program, "", body.buffer, epilogue.buffer))
        goto done;
    TRACE_(d3d_nvfp)("hull shader %p: translated (%u bytes).\n", shader, (unsigned int)strlen(program->body));
    ok = true;

done:
    string_buffer_free(&epilogue);
    string_buffer_free(&body);
    if (!ok)
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    return program;
}

/* The translation a shader's variant "variant_id" carries, or NULL. */
static const struct glsl_nvfp_program *shader_glsl_nvfp_find(const struct wined3d_shader *shader, GLuint variant_id)
{
    const struct glsl_shader_private *shader_data = shader->backend_data;
    unsigned int i;

    if (!shader_data)
        return NULL;
    for (i = 0; i < shader_data->num_gl_shaders; ++i)
    {
        switch (shader->reg_maps.shader_version.type)
        {
            case WINED3D_SHADER_TYPE_PIXEL:
                if (shader_data->gl_shaders.ps[i].id == variant_id)
                    return shader_data->gl_shaders.ps[i].nvfp;
                break;
            case WINED3D_SHADER_TYPE_VERTEX:
                if (shader_data->gl_shaders.vs[i].id == variant_id)
                    return shader_data->gl_shaders.vs[i].nvfp;
                break;
            case WINED3D_SHADER_TYPE_GEOMETRY:
                if (shader_data->gl_shaders.gs[i].id == variant_id)
                    return shader_data->gl_shaders.gs[i].nvfp;
                break;
            case WINED3D_SHADER_TYPE_HULL:
                if (shader_data->gl_shaders.hs[i].id == variant_id)
                    return shader_data->gl_shaders.hs[i].nvfp;
                break;
            case WINED3D_SHADER_TYPE_DOMAIN:
                if (shader_data->gl_shaders.ds[i].id == variant_id)
                    return shader_data->gl_shaders.ds[i].nvfp;
                break;
            default:
                return NULL;
        }
    }
    return NULL;
}

/* A program's own copy of a translation's carrier, with a marker id no other
 * program has, compiled for the program to link in place of the shared
 * variant. An id's high 12 bits are a per-process nonce, so a carrier
 * recorded by an earlier run and compiled ahead from that record
 * (shader_precompile.h) never carries an id this run registers. The copy is
 * compiled directly, outside the precompile cache, which would gain a source
 * per program and run. Returns 0 if it doesn't compile. */
static GLuint shader_glsl_nvfp_carrier_copy(const struct wined3d_gl_info *gl_info,
        const struct glsl_nvfp_program *program, unsigned int *id)
{
    static LONG counter;
    static unsigned int nonce;
    GLint status = GL_FALSE;
    char digits[9], *text;
    const char *src;
    GLuint shader;

    if (!program->carrier)
        return 0;
    if (!nonce)
    {
        LARGE_INTEGER now;

        QueryPerformanceCounter(&now);
        nonce = (((unsigned int)now.QuadPart ^ GetCurrentProcessId() * 2654435761u) & 0xfffu) | 1u;
    }
    *id = (nonce << 20) | ((unsigned int)InterlockedIncrement(&counter) & 0xfffffu);
    if (!(text = strdup(program->carrier)))
        return 0;
    sprintf(digits, "%08x", *id);
    memcpy(text + program->carrier_id_offset, digits, 8);
    shader = GL_EXTCALL(glCreateShader(program->type == WINED3D_SHADER_TYPE_VERTEX ? GL_VERTEX_SHADER
            : program->type == WINED3D_SHADER_TYPE_GEOMETRY ? GL_GEOMETRY_SHADER
            : program->type == WINED3D_SHADER_TYPE_HULL ? GL_TESS_CONTROL_SHADER
            : program->type == WINED3D_SHADER_TYPE_DOMAIN ? GL_TESS_EVALUATION_SHADER : GL_FRAGMENT_SHADER));
    src = text;
    GL_EXTCALL(glShaderSource(shader, 1, &src, NULL));
    GL_EXTCALL(glCompileShader(shader));
    GL_EXTCALL(glGetShaderiv(shader, GL_COMPILE_STATUS, &status));
    free(text);
    if (!status)
    {
        char log[512] = "";

        GL_EXTCALL(glGetShaderInfoLog(shader, sizeof(log), NULL, log));
        WARN_(d3d_nvfp)("Carrier copy %#x did not compile: %s\n", *id, debugstr_a(log));
        GL_EXTCALL(glDeleteShader(shader));
        return 0;
    }
    return shader;
}

/* Resolves a translated body's uniform tokens to the locations the linked
 * program "program_id" gives them: a constant-buffer vector or view base
 * becomes @NVFPC<location>@, and another uniform, @NVFPUNI:<name>@,
 * @NVFPCA<location>@, which the assembler hook checks against the driver's
 * declarations. Returns the resolved body (to be freed with free()), or NULL
 * when the program lacks a uniform the body reads. */
static char *shader_glsl_nvfp_resolve(const struct wined3d_gl_info *gl_info, GLuint program_id,
        const struct glsl_nvfp_program *program)
{
    const char *prefix = shader_glsl_get_prefix(program->type), *nvfp_prefix = shader_glsl_nvfp_prefix(program->type);
    struct { char name[32]; GLint location; } cache[64];
    unsigned int i, cached = 0;
    struct wined3d_string_buffer out;
    char *ret = NULL;
    const char *p;

    if (!string_buffer_init(&out))
        return NULL;

    for (p = program->body; *p;)
    {
        const char *at = strchr(p, '@'), *end;
        GLint location = -1;
        bool any_type = false;
        unsigned int a, b;
        char name[32];
        int n = 0;

        if (!at)
        {
            shader_addline(&out, "%s", p);
            break;
        }
        if (at > p)
            shader_addline(&out, "%.*s", (int)(at - p), p);
        p = at;
        if (sscanf(p, "@NVFPCB%u_%u@%n", &a, &b, &n) == 2 && n)
            snprintf(name, sizeof(name), "%s_cb%u[%u]", prefix, a, b);
        else if (sscanf(p, "@NVFPUAV%u@%n", &a, &n) == 1 && n)
            snprintf(name, sizeof(name), "%snvfp_base[%u]", nvfp_prefix, a);
        else if (sscanf(p, "@NVFPCTR%u@%n", &a, &n) == 1 && n)
            snprintf(name, sizeof(name), "%snvfp_ctr[%u]", nvfp_prefix, a);
        else if (!strncmp(p, "@NVFPUNI:", 9) && (end = strchr(p + 9, '@')) && end - (p + 9) < (int)sizeof(name))
        {
            snprintf(name, sizeof(name), "%.*s", (int)(end - (p + 9)), p + 9);
            n = end + 1 - p;
            any_type = true;
        }
        else
        {
            /* A token the hook resolves (@NVFPVAR..@, @NVFPRESIDENCY@) passes through. */
            end = strchr(p + 1, '@');

            if (!end)
                goto done;
            shader_addline(&out, "%.*s", (int)(end + 1 - p), p);
            p = end + 1;
            continue;
        }
        p += n;
        for (i = 0; i < cached; ++i)
        {
            if (!strcmp(cache[i].name, name))
            {
                location = cache[i].location;
                break;
            }
        }
        if (i == cached)
        {
            location = GL_EXTCALL(glGetUniformLocation(program_id, name));
            if (cached < ARRAY_SIZE(cache))
            {
                strcpy(cache[cached].name, name);
                cache[cached++].location = location;
            }
        }
        if (location < 0)
        {
            TRACE_(d3d_nvfp)("program %u: no location for %s.\n", program_id, name);
            goto done;
        }
        shader_addline(&out, any_type ? "@NVFPCA%d@" : "@NVFPC%d@", location);
    }
    ret = strdup(out.buffer);
done:
    string_buffer_free(&out);
    return ret;
}

/* Registers a body resolved by shader_glsl_nvfp_resolve() under a program's
 * id, for the assembler hook to substitute for the driver's program. Without
 * a registered body the driver's own program, without the shader's view
 * accesses, is used. Returns whether the body is registered. */
static bool shader_glsl_nvfp_register(GLuint program_id, const char *resolved, unsigned int id)
{
    if (!wined3d_nv_fastpath_register_program(id, resolved))
    {
        TRACE_(d3d_nvfp)("program %u: translation %#x not registered.\n", program_id, id);
        return false;
    }
    TRACE_(d3d_nvfp)("program %u: registered translation %#x.\n", program_id, id);
    return true;
}

/* The shader object a program attaches for a stage: its own copy of the
 * carrier (shader_glsl_nvfp_carrier_copy()) where the stage's variant
 * "variant_id" carries a translation, else the variant. */
static GLuint shader_glsl_nvfp_attach_id(const struct wined3d_gl_info *gl_info, struct glsl_shader_prog_link *entry,
        const struct wined3d_shader *shader, GLuint variant_id)
{
    const struct glsl_nvfp_program *nvfp;
    struct glsl_nvfp_stage *stage;

    if (!shader || !gl_info->nv_fastpath || !(nvfp = shader_glsl_nvfp_find(shader, variant_id)))
        return variant_id;
    stage = &entry->nvfp[nvfp->type];
    if (!(stage->shader_id = shader_glsl_nvfp_carrier_copy(gl_info, nvfp, &stage->id)))
        return variant_id;
    return stage->shader_id;
}

/* The translations of a linked program's stages (shader_glsl_nvfp_translate(),
 * shader_glsl_nvfp_translate_vs()), each resolved to the program's uniform
 * locations and registered under the id of the stage's carrier copy. The
 * driver may have assembled the program while linking it, before the bodies
 * were registered, and it keeps what it assembled for a program linked again
 * from the same sources; so the program is linked again with fresh copies,
 * whose new ids make the driver assemble it again, with the bodies
 * registered. The relinked program's locations must be the ones a body was
 * resolved to; a stage where they are not drops its translation and links
 * with the shared variant, which carries no registered id. "shaders" and
 * "variant_ids" are the program's, by shader type. Returns whether the
 * program is linked. */
static bool shader_glsl_nvfp_register_stages(const struct wined3d_gl_info *gl_info,
        struct glsl_shader_prog_link *entry, GLuint program_id,
        const struct wined3d_shader * const *shaders, const GLuint *variant_ids)
{
    char *resolved[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] = {NULL};
    const struct glsl_nvfp_program *nvfp;
    GLint link_status = GL_TRUE;
    bool any = false, dropped = false;
    unsigned int type;

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        struct glsl_nvfp_stage *stage = &entry->nvfp[type];

        if (!stage->shader_id)
            continue;
        nvfp = shader_glsl_nvfp_find(shaders[type], variant_ids[type]);
        resolved[type] = nvfp ? shader_glsl_nvfp_resolve(gl_info, program_id, nvfp) : NULL;
        if (!resolved[type] || !shader_glsl_nvfp_register(program_id, resolved[type], stage->id))
        {
            free(resolved[type]);
            resolved[type] = NULL;
            stage->id = 0;
            continue;
        }
        any = true;
    }
    if (!any)
        return true;

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        struct glsl_nvfp_stage *stage = &entry->nvfp[type];
        unsigned int replacement_id;
        GLuint replacement;

        if (!resolved[type])
            continue;
        nvfp = shader_glsl_nvfp_find(shaders[type], variant_ids[type]);
        if (!(replacement = shader_glsl_nvfp_carrier_copy(gl_info, nvfp, &replacement_id)))
            continue;
        if (!shader_glsl_nvfp_register(program_id, resolved[type], replacement_id))
        {
            GL_EXTCALL(glDeleteShader(replacement));
            continue;
        }
        GL_EXTCALL(glDetachShader(program_id, stage->shader_id));
        GL_EXTCALL(glAttachShader(program_id, replacement));
        wined3d_nv_fastpath_register_program(stage->id, NULL);
        GL_EXTCALL(glDeleteShader(stage->shader_id));
        stage->shader_id = replacement;
        stage->id = replacement_id;
    }
    GL_EXTCALL(glLinkProgram(program_id));
    shader_glsl_validate_link(gl_info, program_id);
    GL_EXTCALL(glGetProgramiv(program_id, GL_LINK_STATUS, &link_status));

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        struct glsl_nvfp_stage *stage = &entry->nvfp[type];
        char *relinked;

        if (!resolved[type])
            continue;
        nvfp = shader_glsl_nvfp_find(shaders[type], variant_ids[type]);
        relinked = link_status ? shader_glsl_nvfp_resolve(gl_info, program_id, nvfp) : NULL;
        if (link_status && (!relinked || strcmp(relinked, resolved[type])))
        {
            WARN_(d3d_nvfp)("Program %u has other uniform locations after relinking; "
                    "dropping translation %#x.\n", program_id, stage->id);
            wined3d_nv_fastpath_register_program(stage->id, NULL);
            GL_EXTCALL(glDetachShader(program_id, stage->shader_id));
            GL_EXTCALL(glAttachShader(program_id, variant_ids[type]));
            GL_EXTCALL(glDeleteShader(stage->shader_id));
            stage->shader_id = 0;
            stage->id = 0;
            dropped = true;
        }
        else if (link_status)
        {
            stage->texture_mask = nvfp->uses.texture_mask;
            stage->texture_write_mask = nvfp->uses.texture_write_mask;
        }
        free(relinked);
        free(resolved[type]);
    }
    if (dropped)
    {
        GL_EXTCALL(glLinkProgram(program_id));
        shader_glsl_validate_link(gl_info, program_id);
        GL_EXTCALL(glGetProgramiv(program_id, GL_LINK_STATUS, &link_status));
    }
    return link_status;
}

/* The locations of each stage's nvfp_base[] and nvfp_ctr[] in a linked
 * program and the vectors uploaded to them (wined3d_glsl_upload_nvfp_bases()):
 * one for each view, or counter, up to the stage's highest. A linked
 * program's uniforms hold zero. */
static void shader_glsl_nvfp_init_locations(const struct wined3d_gl_info *gl_info,
        struct glsl_shader_prog_link *entry, GLuint program_id, const struct wined3d_shader * const *shaders)
{
    unsigned int type;
    char name[32];

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        struct glsl_nvfp_stage *stage = &entry->nvfp[type];

        stage->base_location = stage->ctr_location = -1;
        stage->base_count = stage->ctr_count = 0;
        stage->base_zero = true;
        if (!shaders[type] || !shaders[type]->reg_maps.uav_mask)
            continue;
        snprintf(name, sizeof(name), "%snvfp_base", shader_glsl_nvfp_prefix(type));
        stage->base_location = GL_EXTCALL(glGetUniformLocation(program_id, name));
        snprintf(name, sizeof(name), "%snvfp_ctr", shader_glsl_nvfp_prefix(type));
        stage->ctr_location = GL_EXTCALL(glGetUniformLocation(program_id, name));
        stage->base_count = wined3d_bit_span64(shaders[type]->reg_maps.uav_mask);
        stage->ctr_count = wined3d_bit_span64(shaders[type]->reg_maps.uav_counter_mask);
    }
}

static void shader_glsl_atomic(const struct wined3d_shader_instruction *ins)
{
    const BOOL is_imm_instruction = WINED3DSIH_IMM_ATOMIC_AND <= ins->handler_idx
            && ins->handler_idx <= WINED3DSIH_IMM_ATOMIC_XOR;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct glsl_src_param structure_idx, offset, data, data2;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    enum wined3d_shader_resource_type resource_type;
    struct wined3d_string_buffer *address;
    enum wined3d_data_type data_type;
    unsigned int resource_idx, stride;
    const char *op, *resource;
    DWORD coord_mask;
    BOOL is_tgsm;
    bool nvfp_atomic, type_mismatch = false; /* WINESKIN */

    resource_idx = ins->dst[is_imm_instruction].reg.idx[0].offset;
    is_tgsm = ins->dst[is_imm_instruction].reg.type == WINED3DSPR_GROUPSHAREDMEM;
    if (is_tgsm)
    {
        if (resource_idx >= reg_maps->tgsm_count)
        {
            ERR("Invalid TGSM index %u.\n", resource_idx);
            return;
        }
        resource = "g";
        data_type = WINED3D_DATA_UINT;
        coord_mask = 1;
        stride = reg_maps->tgsm[resource_idx].stride;
    }
    else
    {
        if (resource_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
        {
            ERR("Invalid UAV index %u.\n", resource_idx);
            return;
        }
        resource_type = reg_maps->uav_resource_info[resource_idx].type;
        if (resource_type >= ARRAY_SIZE(resource_type_info))
        {
            ERR("Unexpected resource type %#x.\n", resource_type);
            return;
        }
        resource = "image";
        data_type = reg_maps->uav_resource_info[resource_idx].data_type;
        coord_mask = wined3d_mask_from_size(resource_type_info[resource_type].coord_size);
        stride = reg_maps->uav_resource_info[resource_idx].stride;
    }

    /* WINESKIN: a returnless buffer atomic that goes through the NVIDIA fast
     * path (below) takes a signed or unsigned min/max on a view of either
     * signedness, as the shader bytecode defines it on the bits; the storeless
     * path keeps its type check. */
    nvfp_atomic = !is_tgsm && !is_imm_instruction && shader_glsl_nvfp_buffer_uav(ins, resource_idx);

    switch (ins->handler_idx)
    {
        case WINED3DSIH_ATOMIC_AND:
        case WINED3DSIH_IMM_ATOMIC_AND:
            if (is_tgsm)
                op = "atomicAnd";
            else
                op = "imageAtomicAnd";
            break;
        case WINED3DSIH_ATOMIC_CMP_STORE:
        case WINED3DSIH_IMM_ATOMIC_CMP_EXCH:
            if (is_tgsm)
                op = "atomicCompSwap";
            else
                op = "imageAtomicCompSwap";
            break;
        case WINED3DSIH_ATOMIC_IADD:
        case WINED3DSIH_IMM_ATOMIC_IADD:
            if (is_tgsm)
                op = "atomicAdd";
            else
                op = "imageAtomicAdd";
            break;
        case WINED3DSIH_ATOMIC_IMAX:
        case WINED3DSIH_IMM_ATOMIC_IMAX:
            if (is_tgsm)
                op = "atomicMax";
            else
                op = "imageAtomicMax";
            if (data_type != WINED3D_DATA_INT && !nvfp_atomic)
            {
                FIXME("Unhandled opcode %#x for unsigned integers.\n", ins->handler_idx);
                return;
            }
            type_mismatch = data_type != WINED3D_DATA_INT;
            break;
        case WINED3DSIH_ATOMIC_IMIN:
        case WINED3DSIH_IMM_ATOMIC_IMIN:
            if (is_tgsm)
                op = "atomicMin";
            else
                op = "imageAtomicMin";
            if (data_type != WINED3D_DATA_INT && !nvfp_atomic)
            {
                FIXME("Unhandled opcode %#x for unsigned integers.\n", ins->handler_idx);
                return;
            }
            type_mismatch = data_type != WINED3D_DATA_INT;
            break;
        case WINED3DSIH_ATOMIC_OR:
        case WINED3DSIH_IMM_ATOMIC_OR:
            if (is_tgsm)
                op = "atomicOr";
            else
                op = "imageAtomicOr";
            break;
        case WINED3DSIH_ATOMIC_UMAX:
        case WINED3DSIH_IMM_ATOMIC_UMAX:
            if (is_tgsm)
                op = "atomicMax";
            else
                op = "imageAtomicMax";
            if (data_type != WINED3D_DATA_UINT && !nvfp_atomic)
            {
                FIXME("Unhandled opcode %#x for signed integers.\n", ins->handler_idx);
                return;
            }
            type_mismatch = data_type != WINED3D_DATA_UINT;
            break;
        case WINED3DSIH_ATOMIC_UMIN:
        case WINED3DSIH_IMM_ATOMIC_UMIN:
            if (is_tgsm)
                op = "atomicMin";
            else
                op = "imageAtomicMin";
            if (data_type != WINED3D_DATA_UINT && !nvfp_atomic)
            {
                FIXME("Unhandled opcode %#x for signed integers.\n", ins->handler_idx);
                return;
            }
            type_mismatch = data_type != WINED3D_DATA_UINT;
            break;
        case WINED3DSIH_ATOMIC_XOR:
        case WINED3DSIH_IMM_ATOMIC_XOR:
            if (is_tgsm)
                op = "atomicXor";
            else
                op = "imageAtomicXor";
            break;
        case WINED3DSIH_IMM_ATOMIC_EXCH:
            if (is_tgsm)
                op = "atomicExchange";
            else
                op = "imageAtomicExchange";
            break;
        default:
            ERR("Unhandled opcode %#x.\n", ins->handler_idx);
            return;
    }

    address = string_buffer_get(priv->string_buffers);
    if (stride)
    {
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &structure_idx);
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_1, &offset);
        string_buffer_sprintf(address, "%s * %u + %s / 4", structure_idx.param_str, stride, offset.param_str);
    }
    else
    {
        shader_glsl_add_src_param(ins, &ins->src[0], coord_mask, &offset);
        string_buffer_sprintf(address, "%s", offset.param_str);
        if (is_tgsm || (reg_maps->uav_resource_info[resource_idx].flags & WINED3D_VIEW_BUFFER_RAW))
            shader_addline(address, "/ 4");
    }

    /* WINESKIN: a buffer-UAV atomic that discards its result runs for real
     * through the assembler hook (nv_fastpath.c); one that returns the old
     * value, or a compare-exchange, stays on the storeless path below. */
    if (nvfp_atomic)
    {
        enum nvfp_glsl_kind kind;
        bool mapped = true;

        switch (ins->handler_idx)
        {
            case WINED3DSIH_ATOMIC_IADD: kind = NVFP_GLSL_ADD; break;
            case WINED3DSIH_ATOMIC_AND:  kind = NVFP_GLSL_AND; break;
            case WINED3DSIH_ATOMIC_OR:   kind = NVFP_GLSL_OR; break;
            case WINED3DSIH_ATOMIC_XOR:  kind = NVFP_GLSL_XOR; break;
            case WINED3DSIH_ATOMIC_UMIN: kind = NVFP_GLSL_UMIN; break;
            case WINED3DSIH_ATOMIC_UMAX: kind = NVFP_GLSL_UMAX; break;
            case WINED3DSIH_ATOMIC_IMIN: kind = NVFP_GLSL_IMIN; break;
            case WINED3DSIH_ATOMIC_IMAX: kind = NVFP_GLSL_IMAX; break;
            case WINED3DSIH_ATOMIC_CMP_STORE: kind = NVFP_GLSL_CSWAP; break;
            default: mapped = false; break;
        }
        if (mapped)
        {
            char data_uint[512], value_buf[512], *value_uint = NULL;

            /* For compare-and-store, src[1] is the value compared and src[2]
             * the value stored. */
            shader_glsl_add_src_param_ext(ins->ctx, &ins->src[1], WINED3DSP_WRITEMASK_0, &data, data_type);
            if (data_type == WINED3D_DATA_INT)
                snprintf(data_uint, sizeof(data_uint), "uint(%s)", data.param_str);
            else
                snprintf(data_uint, sizeof(data_uint), "%s", data.param_str);
            if (kind == NVFP_GLSL_CSWAP)
            {
                shader_glsl_add_src_param_ext(ins->ctx, &ins->src[2], WINED3DSP_WRITEMASK_0, &data2, data_type);
                if (data_type == WINED3D_DATA_INT)
                    snprintf(value_buf, sizeof(value_buf), "uint(%s)", data2.param_str);
                else
                    snprintf(value_buf, sizeof(value_buf), "%s", data2.param_str);
                value_uint = value_buf;
            }
            if (shader_glsl_nvfp_emit(ins, resource_idx, address->buffer, data_uint, value_uint, kind))
            {
                string_buffer_release(priv->string_buffers, address);
                return;
            }
        }
        if (type_mismatch)
        {
            FIXME("Unhandled opcode %#x for the view's integer type.\n", ins->handler_idx);
            string_buffer_release(priv->string_buffers, address);
            return;
        }
    }

    if (is_imm_instruction)
        shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &ins->dst[0], 0, data_type);

    if (is_tgsm)
        shader_addline(buffer, "%s(%s_%s%u[%s], ",
                op, shader_glsl_get_prefix(version->type), resource, resource_idx, address->buffer);
    else
        shader_addline(buffer, "%s(%s_%s%u, %s, ",
                op, shader_glsl_get_prefix(version->type), resource, resource_idx, address->buffer);

    shader_glsl_add_src_param_ext(ins->ctx, &ins->src[1], WINED3DSP_WRITEMASK_0, &data, data_type);
    shader_addline(buffer, "%s", data.param_str);
    if (ins->src_count >= 3)
    {
        shader_glsl_add_src_param_ext(ins->ctx, &ins->src[2], WINED3DSP_WRITEMASK_0, &data2, data_type);
        shader_addline(buffer, ", %s", data2.param_str);
    }

    if (is_imm_instruction)
        shader_addline(buffer, ")");
    shader_addline(buffer, ");\n");

    string_buffer_release(priv->string_buffers, address);
}

static void shader_glsl_uav_counter(const struct wined3d_shader_instruction *ins)
{
    const char *prefix = shader_glsl_get_prefix(ins->ctx->reg_maps->shader_version.type);
    const char *op;

    if (ins->handler_idx == WINED3DSIH_IMM_ATOMIC_ALLOC)
        op = "atomicCounterIncrement";
    else
        op = "atomicCounterDecrement";

    shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_addline(ins->ctx->buffer, "%s(%s_counter%u));\n", op, prefix, ins->src[0].reg.idx[0].offset);
}

static void shader_glsl_ld_uav(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    enum wined3d_shader_resource_type resource_type;
    struct glsl_src_param image_coord_param;
    enum wined3d_data_type data_type;
    DWORD coord_mask, write_mask;
    unsigned int uav_idx;
    char dst_swizzle[6];

    uav_idx = ins->src[1].reg.idx[0].offset;
    if (uav_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
    {
        ERR("Invalid UAV index %u.\n", uav_idx);
        return;
    }
    resource_type = reg_maps->uav_resource_info[uav_idx].type;
    if (resource_type >= ARRAY_SIZE(resource_type_info))
    {
        ERR("Unexpected resource type %#x.\n", resource_type);
        resource_type = WINED3D_SHADER_RESOURCE_TEXTURE_2D;
    }
    data_type = reg_maps->uav_resource_info[uav_idx].data_type;
    coord_mask = wined3d_mask_from_size(resource_type_info[resource_type].coord_size);

    write_mask = shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &ins->dst[0], 0, data_type);
    shader_glsl_get_swizzle(&ins->src[1], FALSE, write_mask, dst_swizzle);

    shader_glsl_add_src_param(ins, &ins->src[0], coord_mask, &image_coord_param);
    shader_addline(ins->ctx->buffer, "imageLoad(%s_image%u, %s)%s);\n",
            shader_glsl_get_prefix(version->type), uav_idx, image_coord_param.param_str, dst_swizzle);
}

/* WINESKIN: ld_structured from a resource read as texels of four words (struct wined3d_gl_view): one
 * fetch for the words of a texel, where a fetch a word is four for a vector. The structure is whole
 * texels, so with a constant offset the texels and the components are known here; otherwise the
 * components are chosen from two texels at run time. */
static uint8_t shader_glsl_merged_view(const struct wined3d_shader_context *ctx, unsigned int resource_idx,
        char *name, size_t size);
static unsigned int shader_glsl_merged_element_size(uint8_t kind);
static void shader_glsl_write_merged_load(const struct wined3d_shader_instruction *ins, const char *name,
        uint8_t kind, const char *index, enum wined3d_data_type data_type, DWORD swizzle);

static void shader_glsl_ld_structured_words4(const struct wined3d_shader_instruction *ins,
        const char *prefix, unsigned int bind_idx, unsigned int stride)
{
    const struct wined3d_shader_src_param *src = &ins->src[ins->src_count - 1];
    const struct wined3d_shader_src_param *offset_src = &ins->src[1];
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param structure_idx, offset;
    struct wined3d_shader_dst_param dst;
    unsigned int i, word, first = 0;
    bool constant;

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &structure_idx);
    constant = offset_src->reg.type == WINED3DSPR_IMMCONST && !offset_src->reg.idx[0].rel_addr;
    if (constant)
        first = offset_src->reg.u.immconst_data[0] / 4;
    else
        shader_glsl_add_src_param(ins, offset_src, WINED3DSP_WRITEMASK_0, &offset);

    /* The fetches come before the first write: the destination may be a source. */
    shader_addline(buffer, "{\n");
    if (constant)
    {
        unsigned int last = 0;

        for (i = 0; i < 4; ++i)
        {
            if (ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << i))
                last = max(last, first % 4 + shader_glsl_swizzle_get_component(src->swizzle, i));
        }
        shader_addline(buffer, "uvec4 ld0 = texelFetch(%s_sampler%u, %s * %u + %u);\n",
                prefix, bind_idx, structure_idx.param_str, stride / 4, first / 4);
        if (last >= 4)
            shader_addline(buffer, "uvec4 ld1 = texelFetch(%s_sampler%u, %s * %u + %u);\n",
                    prefix, bind_idx, structure_idx.param_str, stride / 4, first / 4 + 1);
    }
    else
    {
        shader_addline(buffer, "int lda = %s * %u + %s / 4;\n", structure_idx.param_str, stride, offset.param_str);
        shader_addline(buffer, "uvec4 ld0 = texelFetch(%s_sampler%u, lda >> 2);\n", prefix, bind_idx);
        shader_addline(buffer, "uvec4 ld1 = texelFetch(%s_sampler%u, (lda >> 2) + 1);\n", prefix, bind_idx);
        shader_addline(buffer, "uint ldw[8] = uint[8](ld0.x, ld0.y, ld0.z, ld0.w, ld1.x, ld1.y, ld1.z, ld1.w);\n");
    }

    dst = ins->dst[0];
    for (i = 0; i < 4; ++i)
    {
        dst.write_mask = ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << i);
        if (!shader_glsl_append_dst_ext(buffer, ins, &dst, 0, dst.reg.data_type))
            continue;

        word = shader_glsl_swizzle_get_component(src->swizzle, i);
        if (constant)
            shader_addline(buffer, "ld%u.%c);\n", (first % 4 + word) / 4, "xyzw"[(first % 4 + word) % 4]);
        else
            shader_addline(buffer, "ldw[(lda & 3) + %u]);\n", word);
    }
    shader_addline(buffer, "}\n");
}

static void shader_glsl_ld_raw_structured(const struct wined3d_shader_instruction *ins)
{
    const char *prefix = shader_glsl_get_prefix(ins->ctx->reg_maps->shader_version.type);
    const struct wined3d_shader_src_param *src = &ins->src[ins->src_count - 1];
    unsigned int i, swizzle, resource_idx, bind_idx, stride, src_idx = 0;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param structure_idx, offset;
    struct wined3d_string_buffer *address;
    struct wined3d_shader_dst_param dst;
    const char *function, *resource;
    uint8_t merged = WINED3D_MERGED_NONE; /* WINESKIN: see shader_glsl_merged_view() */
    char merged_name[16];

    resource_idx = src->reg.idx[0].offset;
    if (src->reg.type == WINED3DSPR_RESOURCE)
    {
        if (resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
        {
            ERR("Invalid resource index %u.\n", resource_idx);
            return;
        }
        stride = reg_maps->resource_info[resource_idx].stride;
        bind_idx = shader_glsl_find_sampler(&reg_maps->sampler_map, resource_idx, WINED3D_SAMPLER_DEFAULT);
        function = "texelFetch";
        resource = "sampler";
        merged = shader_glsl_merged_view(ins->ctx, resource_idx, merged_name, sizeof(merged_name)); /* WINESKIN */
        /* WINESKIN */
        if (ins->handler_idx == WINED3DSIH_LD_STRUCTURED && !merged
                && wined3d_shader_resource_words4(reg_maps, resource_idx))
        {
            shader_glsl_ld_structured_words4(ins, prefix, bind_idx, stride);
            return;
        }
    }
    else if (src->reg.type == WINED3DSPR_UAV)
    {
        if (resource_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
        {
            ERR("Invalid UAV index %u.\n", resource_idx);
            return;
        }
        stride = reg_maps->uav_resource_info[resource_idx].stride;
        bind_idx = resource_idx;
        function = "imageLoad";
        resource = "image";
    }
    else
    {
        if (resource_idx >= reg_maps->tgsm_count)
        {
            ERR("Invalid TGSM index %u.\n", resource_idx);
            return;
        }
        stride = reg_maps->tgsm[resource_idx].stride;
        bind_idx = resource_idx;
        function = NULL;
        resource = "g";
    }

    address = string_buffer_get(priv->string_buffers);
    if (ins->handler_idx == WINED3DSIH_LD_STRUCTURED)
    {
        shader_glsl_add_src_param(ins, &ins->src[src_idx++], WINED3DSP_WRITEMASK_0, &structure_idx);
        shader_addline(address, "%s * %u + ", structure_idx.param_str, stride);
    }
    shader_glsl_add_src_param(ins, &ins->src[src_idx++], WINED3DSP_WRITEMASK_0, &offset);
    shader_addline(address, "%s / 4", offset.param_str);

    dst = ins->dst[0];
    if (shader_glsl_get_write_mask_size(dst.write_mask) > 1)
    {
        /* The instruction is split into multiple lines. The first lines may
         * overwrite source parameters of the following lines. */
        shader_addline(buffer, "tmp0.x = intBitsToFloat(%s);\n", address->buffer);
        string_buffer_sprintf(address, "floatBitsToInt(tmp0.x)");
    }

    for (i = 0; i < 4; ++i)
    {
        dst.write_mask = ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << i);
        if (!shader_glsl_append_dst_ext(ins->ctx->buffer, ins, &dst, 0, dst.reg.data_type))
            continue;

        swizzle = shader_glsl_swizzle_get_component(src->swizzle, i);
        /* WINESKIN: a view read from the merged buffer texture: its words, zero past its end. */
        if (merged == WINED3D_MERGED_EMPTY)
            shader_addline(buffer, "0u);\n");
        else if (merged)
            shader_addline(buffer, "(uint((%s) + %u) < uint(%s.y) / 4u ? texelFetch(ps_merged, %s.x + (%s) + %u).x : 0u));\n",
                    address->buffer, swizzle, merged_name, merged_name, address->buffer, swizzle);
        else
        if (function)
            shader_addline(buffer, "%s(%s_%s%u, %s + %u).x);\n",
                    function, prefix, resource, bind_idx, address->buffer, swizzle);
        else
            shader_addline(buffer, "%s_%s%u[%s + %u]);\n",
                    prefix, resource, bind_idx, address->buffer, swizzle);
    }

    string_buffer_release(priv->string_buffers, address);
}

static void shader_glsl_store_uav(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    struct glsl_src_param image_coord_param, image_data_param;
    enum wined3d_shader_resource_type resource_type;
    enum wined3d_data_type data_type;
    const char *data_vector;
    unsigned int uav_idx;
    DWORD coord_mask;

    uav_idx = ins->dst[0].reg.idx[0].offset;
    if (uav_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
    {
        ERR("Invalid UAV index %u.\n", uav_idx);
        return;
    }
    resource_type = reg_maps->uav_resource_info[uav_idx].type;
    if (resource_type >= ARRAY_SIZE(resource_type_info))
    {
        ERR("Unexpected resource type %#x.\n", resource_type);
        return;
    }
    data_type = reg_maps->uav_resource_info[uav_idx].data_type;
    coord_mask = wined3d_mask_from_size(resource_type_info[resource_type].coord_size);

    shader_glsl_add_src_param(ins, &ins->src[0], coord_mask, &image_coord_param);
    shader_glsl_add_src_param_ext(ins->ctx, &ins->src[1], WINED3DSP_WRITEMASK_ALL, &image_data_param, data_type);
    /* WINESKIN: see glsl_cs_ps.h. */
    if (((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cs_ps)
    {
        shader_cs_ps_store(ins, uav_idx, image_data_param.param_str);
        return;
    }
    /* WINESKIN: see ps_compile_args.uav_store. */
    if (version->type == WINED3D_SHADER_TYPE_PIXEL && uav_idx == reg_maps->uav_store_idx
            && ((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cur_ps_args->uav_store)
    {
        shader_addline(ins->ctx->buffer, "uav_store(%s, %s);\n",
                image_coord_param.param_str, image_data_param.param_str);
        return;
    }
    /* WINESKIN */
    if (shader_glsl_nvfp_buffer_uav(ins, uav_idx))
    {
        shader_glsl_nvfp_emit_typed_store(ins, uav_idx, image_coord_param.param_str,
                image_data_param.param_str, data_type);
        return;
    }
    /* The data goes in as a vector of the view's type: the shader bytecode
     * may give a typed store a scalar immediate, which the vector constructor
     * replicates. */
    data_vector = data_type == WINED3D_DATA_INT ? "ivec4" : data_type == WINED3D_DATA_UINT ? "uvec4" : "vec4";
    shader_addline(ins->ctx->buffer, "imageStore(%s_image%u, %s, %s(%s));\n",
            shader_glsl_get_prefix(version->type), uav_idx,
            image_coord_param.param_str, data_vector, image_data_param.param_str);
}

static void shader_glsl_store_raw_structured(const struct wined3d_shader_instruction *ins)
{
    const char *prefix = shader_glsl_get_prefix(ins->ctx->reg_maps->shader_version.type);
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param structure_idx, offset, data;
    unsigned int i, resource_idx, stride, src_idx = 0;
    struct wined3d_string_buffer *address;
    DWORD write_mask;
    BOOL is_tgsm;

    resource_idx = ins->dst[0].reg.idx[0].offset;
    is_tgsm = ins->dst[0].reg.type == WINED3DSPR_GROUPSHAREDMEM;
    if (is_tgsm)
    {
        if (resource_idx >= reg_maps->tgsm_count)
        {
            ERR("Invalid TGSM index %u.\n", resource_idx);
            return;
        }
        stride = reg_maps->tgsm[resource_idx].stride;
    }
    else
    {
        if (resource_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
        {
            ERR("Invalid UAV index %u.\n", resource_idx);
            return;
        }
        stride = reg_maps->uav_resource_info[resource_idx].stride;
    }

    address = string_buffer_get(priv->string_buffers);
    if (ins->handler_idx == WINED3DSIH_STORE_STRUCTURED)
    {
        shader_glsl_add_src_param(ins, &ins->src[src_idx++], WINED3DSP_WRITEMASK_0, &structure_idx);
        shader_addline(address, "%s * %u + ", structure_idx.param_str, stride);
    }
    shader_glsl_add_src_param(ins, &ins->src[src_idx++], WINED3DSP_WRITEMASK_0, &offset);
    shader_addline(address, "%s / 4", offset.param_str);

    for (i = 0; i < 4; ++i)
    {
        if (!(write_mask = ins->dst[0].write_mask & (WINED3DSP_WRITEMASK_0 << i)))
            continue;

        shader_glsl_add_src_param(ins, &ins->src[src_idx], write_mask, &data);

        if (is_tgsm)
            shader_addline(buffer, "%s_g%u[%s + %u] = %s;\n",
                    prefix, resource_idx, address->buffer, i, data.param_str);
        else /* WINESKIN */
        {
            char word_expr[512];
            bool done = false;

            if (shader_glsl_nvfp_buffer_uav(ins, resource_idx))
            {
                snprintf(word_expr, sizeof(word_expr), "%s + %u", address->buffer, i);
                done = shader_glsl_nvfp_emit(ins, resource_idx, word_expr, data.param_str, NULL, NVFP_GLSL_STORE);
            }
            if (!done)
                shader_addline(buffer, "imageStore(%s_image%u, %s + %u, uvec4(%s, 0, 0, 0));\n",
                        prefix, resource_idx, address->buffer, i, data.param_str);
        }
    }

    string_buffer_release(priv->string_buffers, address);
}

static void shader_glsl_sync(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    unsigned int sync_flags = ins->flags;

    if (sync_flags & WINED3DSSF_THREAD_GROUP)
    {
        shader_addline(buffer, "barrier();\n");
        sync_flags &= ~(WINED3DSSF_THREAD_GROUP | WINED3DSSF_GROUP_SHARED_MEMORY);
    }

    if (sync_flags & WINED3DSSF_GROUP_SHARED_MEMORY)
    {
        shader_addline(buffer, "memoryBarrierShared();\n");
        sync_flags &= ~WINED3DSSF_GROUP_SHARED_MEMORY;
    }

    if (sync_flags & WINED3DSSF_GLOBAL_UAV)
    {
        shader_addline(buffer, "memoryBarrier();\n");
        sync_flags &= ~WINED3DSSF_GLOBAL_UAV;
    }

    if (sync_flags)
        FIXME("Unhandled sync flags %#x.\n", sync_flags);
}

static const struct wined3d_shader_resource_info *shader_glsl_get_resource_info(
        const struct wined3d_shader_instruction *ins, const struct wined3d_shader_register *reg)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    unsigned int idx = reg->idx[0].offset;

    if (reg->type == WINED3DSPR_RESOURCE)
    {
        if (idx >= ARRAY_SIZE(reg_maps->resource_info))
        {
            ERR("Invalid resource index %u.\n", idx);
            return NULL;
        }
        return &reg_maps->resource_info[idx];
    }

    if (reg->type == WINED3DSPR_UAV)
    {
        if (idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
        {
            ERR("Invalid UAV index %u.\n", idx);
            return NULL;
        }
        return &reg_maps->uav_resource_info[idx];
    }

    FIXME("Unhandled register type %#x.\n", reg->type);
    return NULL;
}

static void shader_glsl_bufinfo(const struct wined3d_shader_instruction *ins)
{
    const char *prefix = shader_glsl_get_prefix(ins->ctx->reg_maps->shader_version.type);
    const struct wined3d_shader_resource_info *resource_info;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    unsigned int resource_idx;
    char dst_swizzle[6], merged_name[16]; /* WINESKIN: merged_name */
    uint8_t merged = WINED3D_MERGED_NONE; /* WINESKIN */
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(buffer, ins);
    shader_glsl_get_swizzle(&ins->src[0], FALSE, write_mask, dst_swizzle);

    if (!(resource_info = shader_glsl_get_resource_info(ins, &ins->src[0].reg)))
        return;
    resource_idx = ins->src[0].reg.idx[0].offset;

    shader_addline(buffer, "ivec2(");
    /* WINESKIN: a view read from the merged buffer texture has its size in bytes in a uniform; as texels of
     * the view's format or as words. */
    if (ins->src[0].reg.type == WINED3DSPR_RESOURCE
            && (merged = shader_glsl_merged_view(ins->ctx, resource_idx, merged_name, sizeof(merged_name))))
    {
        shader_addline(buffer, "(%s.y / %u)", merged_name, shader_glsl_merged_element_size(merged));
    }
    else
    if (ins->src[0].reg.type == WINED3DSPR_RESOURCE)
    {
        unsigned int bind_idx = shader_glsl_find_sampler(&ins->ctx->reg_maps->sampler_map,
                resource_idx, WINED3D_SAMPLER_DEFAULT);
        shader_addline(buffer, "textureSize(%s_sampler%u)", prefix, bind_idx);
    }
    else
    {
        shader_addline(buffer, "imageSize(%s_image%u)", prefix, resource_idx);
    }
    /* WINESKIN: the size of a resource read as texels of four words is in such texels. */
    if (ins->src[0].reg.type == WINED3DSPR_RESOURCE && !merged
            && wined3d_shader_resource_words4(ins->ctx->reg_maps, resource_idx))
        shader_addline(buffer, " / %u", resource_info->stride / 4);
    else
    if (resource_info->stride)
        shader_addline(buffer, " / %u", resource_info->stride);
    else if (resource_info->flags & WINED3D_VIEW_BUFFER_RAW)
        shader_addline(buffer, " * 4");
    shader_addline(buffer, ", %u)%s);\n", resource_info->stride, dst_swizzle);
}

static BOOL is_multisampled(enum wined3d_shader_resource_type resource_type)
{
    return resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMS
            || resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY;
}

static BOOL is_mipmapped(enum wined3d_shader_resource_type resource_type)
{
    return resource_type != WINED3D_SHADER_RESOURCE_BUFFER && !is_multisampled(resource_type);
}

/* WINESKIN: the uniform of a pixel shader's (resource, sampler) pair read as a constant
 * (wined3d_shader_get_sampler_aliases()), "ps_const<n>": [0] holds the bits of the value every read gives,
 * [1] the view's width, height, depth or layers and levels (1, 1, 1, 1; zeroes without a view; see
 * wined3d_glsl_upload_ps_constants()). NULL for a pair with a texture unit. */
static const char *shader_glsl_constant_view(const struct wined3d_shader_context *ctx, unsigned int resource_idx,
        unsigned int sampler_idx, char *name, size_t size)
{
    const struct wined3d_shader_sampler_map *map = &ctx->reg_maps->sampler_map;
    const struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    unsigned int i;

    if (ctx->reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL || !priv->cur_ps_args || priv->cl_key)
        return NULL;
    for (i = 0; i < map->count && i < WINED3D_MAX_SAMPLER_ALIASES; ++i)
    {
        if (map->entries[i].resource_idx != resource_idx || map->entries[i].sampler_idx != sampler_idx)
            continue;
        if (priv->cur_ps_args->sampler_alias[i] != 1 + WINED3D_SAMPLER_ALIAS_CONSTANT)
            return NULL;
        snprintf(name, size, "ps_const%u", map->entries[i].bind_idx);
        return name;
    }
    return NULL;
}

/* WINESKIN: the kind (enum wined3d_merged_kind) of a pixel shader's buffer view read from the merged buffer
 * texture (wined3d_shader_get_sampler_aliases()), "ps_merged", a GL_R32UI buffer texture, and in "name" its
 * uniform as signed integers, "ps_mrg<n>" (the uvec4 "ps_mrgu<n>"): x is the word of the texture where the
 * view's contents start, y their size in bytes (zero without a view; see wined3d_glsl_upload_ps_constants()).
 * WINED3D_MERGED_NONE for another resource. */
static uint8_t shader_glsl_merged_view(const struct wined3d_shader_context *ctx, unsigned int resource_idx,
        char *name, size_t size)
{
    const struct wined3d_shader_sampler_map *map = &ctx->reg_maps->sampler_map;
    const struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    unsigned int i;

    if (ctx->reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL || !priv->cur_ps_args || priv->cl_key)
        return WINED3D_MERGED_NONE;
    for (i = 0; i < map->count && i < WINED3D_MAX_SAMPLER_ALIASES; ++i)
    {
        if (map->entries[i].resource_idx != resource_idx || map->entries[i].sampler_idx != WINED3D_SAMPLER_DEFAULT)
            continue;
        if (priv->cur_ps_args->sampler_alias[i] != 1 + WINED3D_SAMPLER_ALIAS_MERGED)
            return WINED3D_MERGED_NONE;
        snprintf(name, size, "ps_mrg%u", map->entries[i].bind_idx);
        return priv->cur_ps_args->merged_kind[i];
    }
    return WINED3D_MERGED_NONE;
}

/* WINESKIN: the size of an element of a typed view read from the merged buffer texture, in bytes. */
static unsigned int shader_glsl_merged_element_size(uint8_t kind)
{
    static const unsigned int sizes[] = {0, 4, 4, 4, 8, 12, 16, 2, 4, 8, 1, 2, 4};

    return (kind & WINED3D_MERGED_LAYOUT_MASK) < ARRAY_SIZE(sizes) ? sizes[kind & WINED3D_MERGED_LAYOUT_MASK] : 4;
}

/* WINESKIN: the bits of component "c" of an element read from the merged buffer texture, of "bits" bits
 * (16 or 8) at bit "shift" of the GLSL uint expression "word", decoded as "kind" says, as the shader's
 * data type takes them (floats as their bits). */
static void shader_glsl_append_merged_component(struct wined3d_string_buffer *buffer, uint8_t kind,
        const char *word, unsigned int bits, unsigned int shift)
{
    unsigned int max = (1u << bits) - 1;

    switch (kind & WINED3D_MERGED_ENCODING_MASK)
    {
        case WINED3D_MERGED_SINT:
            shader_addline(buffer, "uint(int(%s << %uu) >> %u)", word, 32 - bits - shift, 32 - bits);
            break;
        case WINED3D_MERGED_UNORM:
            shader_addline(buffer, "floatBitsToUint(float((%s >> %uu) & %uu) / %u.0)", word, shift, max, max);
            break;
        case WINED3D_MERGED_SNORM:
            shader_addline(buffer, "floatBitsToUint(max(float(int(%s << %uu) >> %u) / %u.0, -1.0))",
                    word, 32 - bits - shift, 32 - bits, max >> 1);
            break;
        case WINED3D_MERGED_FLOAT:
            shader_addline(buffer, "floatBitsToUint(unpackHalf2x16((%s >> %uu) & 0xffffu).x)", word, shift);
            break;
        default:
            shader_addline(buffer, "((%s >> %uu) & %uu)", word, shift, max);
            break;
    }
}

/* WINESKIN: a typed load (ld) from a view read from the merged buffer texture: element "index" (a GLSL int
 * expression) decoded as "kind" says, zero outside the view, with the resource swizzle. */
static void shader_glsl_write_merged_load(const struct wined3d_shader_instruction *ins, const char *name,
        uint8_t kind, const char *index, enum wined3d_data_type data_type, DWORD swizzle)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    unsigned int layout = kind & WINED3D_MERGED_LAYOUT_MASK, size = shader_glsl_merged_element_size(kind);
    bool norm = layout >= WINED3D_MERGED_16X1 && (kind & WINED3D_MERGED_ENCODING_MASK) >= WINED3D_MERGED_UNORM;
    const char *one = norm || (data_type != WINED3D_DATA_UINT && data_type != WINED3D_DATA_INT) ? "0x3f800000u" : "1u";
    char dst_swizzle[6];

    shader_addline(buffer, "{\n");
    shader_addline(buffer, "int mi = %s;\n", index);
    shader_addline(buffer, "uvec4 mv = uvec4(0u);\n");
    if (layout != WINED3D_MERGED_EMPTY)
    {
        shader_addline(buffer, "if (uint(mi) < uint(%s.y) / %uu)\n{\n", name, size);
        switch (layout)
        {
            case WINED3D_MERGED_32X1:
                shader_addline(buffer, "mv = uvec4(texelFetch(ps_merged, %s.x + mi).x, 0u, 0u, %s);\n", name, one);
                break;
            case WINED3D_MERGED_32X2:
                shader_addline(buffer, "int mw = %s.x + mi * 2;\n", name);
                shader_addline(buffer, "mv = uvec4(texelFetch(ps_merged, mw).x, texelFetch(ps_merged, mw + 1).x, 0u, %s);\n",
                        one);
                break;
            case WINED3D_MERGED_32X3:
                shader_addline(buffer, "int mw = %s.x + mi * 3;\n", name);
                shader_addline(buffer, "mv = uvec4(texelFetch(ps_merged, mw).x, texelFetch(ps_merged, mw + 1).x, "
                        "texelFetch(ps_merged, mw + 2).x, %s);\n", one);
                break;
            case WINED3D_MERGED_32X4:
                shader_addline(buffer, "int mw = %s.x + mi * 4;\n", name);
                shader_addline(buffer, "mv = uvec4(texelFetch(ps_merged, mw).x, texelFetch(ps_merged, mw + 1).x, "
                        "texelFetch(ps_merged, mw + 2).x, texelFetch(ps_merged, mw + 3).x);\n");
                break;
            case WINED3D_MERGED_16X1:
                shader_addline(buffer, "uint mx = texelFetch(ps_merged, %s.x + (mi >> 1)).x >> uint((mi & 1) * 16);\n", name);
                shader_addline(buffer, "mv = uvec4(");
                shader_glsl_append_merged_component(buffer, kind, "mx", 16, 0);
                shader_addline(buffer, ", 0u, 0u, %s);\n", one);
                break;
            case WINED3D_MERGED_16X2:
                shader_addline(buffer, "uint mx = texelFetch(ps_merged, %s.x + mi).x;\n", name);
                shader_addline(buffer, "mv = uvec4(");
                shader_glsl_append_merged_component(buffer, kind, "mx", 16, 0);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "mx", 16, 16);
                shader_addline(buffer, ", 0u, %s);\n", one);
                break;
            case WINED3D_MERGED_16X4:
                shader_addline(buffer, "uint mx = texelFetch(ps_merged, %s.x + mi * 2).x;\n", name);
                shader_addline(buffer, "uint my = texelFetch(ps_merged, %s.x + mi * 2 + 1).x;\n", name);
                shader_addline(buffer, "mv = uvec4(");
                shader_glsl_append_merged_component(buffer, kind, "mx", 16, 0);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "mx", 16, 16);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "my", 16, 0);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "my", 16, 16);
                shader_addline(buffer, ");\n");
                break;
            case WINED3D_MERGED_8X1:
                shader_addline(buffer, "uint mx = texelFetch(ps_merged, %s.x + (mi >> 2)).x >> uint((mi & 3) * 8);\n", name);
                shader_addline(buffer, "mv = uvec4(");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 0);
                shader_addline(buffer, ", 0u, 0u, %s);\n", one);
                break;
            case WINED3D_MERGED_8X2:
                shader_addline(buffer, "uint mx = texelFetch(ps_merged, %s.x + (mi >> 1)).x >> uint((mi & 1) * 16);\n", name);
                shader_addline(buffer, "mv = uvec4(");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 0);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 8);
                shader_addline(buffer, ", 0u, %s);\n", one);
                break;
            case WINED3D_MERGED_8X4:
                shader_addline(buffer, "uint mx = texelFetch(ps_merged, %s.x + mi).x;\n", name);
                shader_addline(buffer, "mv = uvec4(");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 0);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 8);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 16);
                shader_addline(buffer, ", ");
                shader_glsl_append_merged_component(buffer, kind, "mx", 8, 24);
                shader_addline(buffer, ");\n");
                break;
            default:
                break;
        }
        shader_addline(buffer, "}\n");
    }
    shader_glsl_swizzle_to_str(swizzle, FALSE, shader_is_scalar(&ins->dst[0].reg)
            ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);
    shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, data_type);
    if (data_type == WINED3D_DATA_UINT)
        shader_addline(buffer, "mv%s);\n", dst_swizzle);
    else if (data_type == WINED3D_DATA_INT)
        shader_addline(buffer, "ivec4(mv)%s);\n", dst_swizzle);
    else
        shader_addline(buffer, "uintBitsToFloat(mv)%s);\n", dst_swizzle);
    shader_addline(buffer, "}\n");
}

/* WINESKIN: the value of a pair read as a constant, as a vector of its data type. */
static void shader_glsl_append_constant_value(struct wined3d_string_buffer *buffer, const char *name,
        enum wined3d_data_type data_type)
{
    if (data_type == WINED3D_DATA_UINT)
        shader_addline(buffer, "%s[0]", name);
    else if (data_type == WINED3D_DATA_INT)
        shader_addline(buffer, "ivec4(%s[0])", name);
    else
        shader_addline(buffer, "uintBitsToFloat(%s[0])", name);
}

/* WINESKIN: a read of a pair read as a constant: its value, with the resource swizzle, or zero where the
 * GLSL expression "condition" is false. */
static void shader_glsl_write_constant_read(const struct wined3d_shader_instruction *ins, const char *name,
        enum wined3d_data_type data_type, DWORD swizzle, const char *condition)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    char dst_swizzle[6];

    shader_glsl_swizzle_to_str(swizzle, FALSE, shader_is_scalar(&ins->dst[0].reg)
            ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);
    shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, data_type);
    if (condition)
        shader_addline(buffer, "(%s ? ", condition);
    shader_glsl_append_constant_value(buffer, name, data_type);
    if (condition)
        shader_addline(buffer, " : %s(0))", data_type == WINED3D_DATA_UINT ? "uvec4"
                : data_type == WINED3D_DATA_INT ? "ivec4" : "vec4");
    shader_addline(buffer, "%s);\n", dst_swizzle);
}

static void shader_glsl_resinfo(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_version *version = &ins->ctx->reg_maps->shader_version;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    enum wined3d_shader_resource_type resource_type;
    enum wined3d_shader_register_type reg_type;
    unsigned int resource_idx, bind_idx, i;
    enum wined3d_data_type dst_data_type;
    struct glsl_src_param lod_param;
    char const_buffer[32]; /* WINESKIN */
    const char *const_name;
    BOOL supports_mipmaps;
    char dst_swizzle[6];
    DWORD write_mask;

    dst_data_type = ins->dst[0].reg.data_type;
    if (ins->flags == WINED3DSI_RESINFO_UINT)
        dst_data_type = WINED3D_DATA_UINT;
    else if (ins->flags)
        FIXME("Unhandled flags %#x.\n", ins->flags);

    reg_type = ins->src[1].reg.type;
    resource_idx = ins->src[1].reg.idx[0].offset;
    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &lod_param);
    if (reg_type == WINED3DSPR_RESOURCE)
    {
        resource_type = ins->ctx->reg_maps->resource_info[resource_idx].type;
        bind_idx = shader_glsl_find_sampler(&ins->ctx->reg_maps->sampler_map,
                resource_idx, WINED3D_SAMPLER_DEFAULT);
    }
    else
    {
        resource_type = ins->ctx->reg_maps->uav_resource_info[resource_idx].type;
        bind_idx = resource_idx;
    }

    if (resource_type >= ARRAY_SIZE(resource_type_info))
    {
        ERR("Unexpected resource type %#x.\n", resource_type);
        return;
    }

    /* WINESKIN: a pair read as a constant has its sizes and level count in its uniform. */
    if (reg_type == WINED3DSPR_RESOURCE && (const_name = shader_glsl_constant_view(ins->ctx, resource_idx,
            WINED3D_SAMPLER_DEFAULT, const_buffer, sizeof(const_buffer))))
    {
        write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, dst_data_type);
        shader_glsl_get_swizzle(&ins->src[1], FALSE, write_mask, dst_swizzle);
        shader_addline(buffer, "%s(", dst_data_type == WINED3D_DATA_UINT ? "uvec4" : "vec4");
        for (i = 0; i < resource_type_info[resource_type].resinfo_size; ++i)
            shader_addline(buffer, "uint(%s) == 0u ? %s[1].%c : 0u, ", lod_param.param_str, const_name, "xyz"[i]);
        for (; i < 3; ++i)
            shader_addline(buffer, "0u, ");
        shader_addline(buffer, "%s[1].w)%s);\n", const_name, dst_swizzle);
        return;
    }

    write_mask = shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, dst_data_type);
    shader_glsl_get_swizzle(&ins->src[1], FALSE, write_mask, dst_swizzle);

    if (dst_data_type == WINED3D_DATA_UINT)
        shader_addline(buffer, "uvec4(");
    else
        shader_addline(buffer, "vec4(");

    if (reg_type == WINED3DSPR_RESOURCE)
    {
        shader_addline(buffer, "textureSize(%s_sampler%u",
                shader_glsl_get_prefix(version->type), bind_idx);
    }
    else
    {
        shader_addline(buffer, "imageSize(%s_image%u",
                shader_glsl_get_prefix(version->type), bind_idx);
    }

    supports_mipmaps = is_mipmapped(resource_type) && reg_type != WINED3DSPR_UAV;
    if (supports_mipmaps)
        shader_addline(buffer, ", %s", lod_param.param_str);
    shader_addline(buffer, "), ");

    for (i = 0; i < 3 - resource_type_info[resource_type].resinfo_size; ++i)
        shader_addline(buffer, "0, ");

    if (supports_mipmaps)
    {
        if (gl_info->supported[ARB_TEXTURE_QUERY_LEVELS])
        {
            shader_addline(buffer, "textureQueryLevels(%s_sampler%u)",
                    shader_glsl_get_prefix(version->type), bind_idx);
        }
        else
        {
            /* WINESKIN: see shader_glsl_load_level_counts().
            FIXME("textureQueryLevels is not supported, returning 1 level.\n");
            shader_addline(buffer, "1"); */
            shader_addline(buffer, "%s_levels[%u]", shader_glsl_get_prefix(version->type), bind_idx);
        }
    }
    else
    {
        shader_addline(buffer, "1");
    }

    shader_addline(buffer, ")%s);\n", dst_swizzle);
}

/* WINESKIN: the sample count of the resource of a sampler: without textureSamples() (OpenGL 4.5), the
 * uniform of shader_glsl_load_level_counts(), which holds it for a multisample resource. */
static void shader_glsl_append_sample_count(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct wined3d_shader_reg_maps *reg_maps,
        unsigned int resource_idx, unsigned int bind_idx)
{
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);

    /* WINESKIN: a resource declared with one sample is a texture without multisampling. */
    if (!is_multisampled(reg_maps->resource_info[resource_idx].type))
        shader_addline(buffer, "1");
    else if (gl_info->supported[ARB_SHADER_TEXTURE_IMAGE_SAMPLES])
        shader_addline(buffer, "textureSamples(%s_sampler%u)", prefix, bind_idx);
    else if (!gl_info->supported[ARB_TEXTURE_QUERY_LEVELS])
        shader_addline(buffer, "%s_levels[%u]", prefix, bind_idx);
    else
    {
        FIXME("textureSamples() is not supported.\n");
        shader_addline(buffer, "1");
    }
}

static void shader_glsl_sample_info(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    const struct wined3d_shader_dst_param *dst = ins->dst;
    const struct wined3d_shader_src_param *src = ins->src;
    enum wined3d_shader_resource_type resource_type;
    enum wined3d_data_type dst_data_type;
    unsigned int resource_idx, bind_idx;
    char dst_swizzle[6];
    DWORD write_mask;

    dst_data_type = dst->reg.data_type;
    if (ins->flags == WINED3DSI_SAMPLE_INFO_UINT)
        dst_data_type = WINED3D_DATA_UINT;
    else if (ins->flags)
        FIXME("Unhandled flags %#x.\n", ins->flags);

    write_mask = shader_glsl_append_dst_ext(buffer, ins, dst, 0, dst_data_type);
    shader_glsl_get_swizzle(src, FALSE, write_mask, dst_swizzle);

    if (dst_data_type == WINED3D_DATA_UINT)
        shader_addline(buffer, "uvec4(");
    else
        shader_addline(buffer, "vec4(");

    if (src->reg.type == WINED3DSPR_RASTERIZER)
    {
        /* WINESKIN: macOS's gl_NumSamples is 0 for a framebuffer that is not multisampled. */
        if (gl_info->supported[ARB_SAMPLE_SHADING])
        {
            shader_addline(buffer, "max(gl_NumSamples, 1)");
        }
        else
        {
            FIXME("OpenGL implementation does not support ARB_sample_shading.\n");
            shader_addline(buffer, "1");
        }
    }
    else
    {
        resource_idx = src->reg.idx[0].offset;
        resource_type = reg_maps->resource_info[resource_idx].type;
        if (resource_type >= ARRAY_SIZE(resource_type_info))
        {
            ERR("Unexpected resource type %#x.\n", resource_type);
            return;
        }
        bind_idx = shader_glsl_find_sampler(&reg_maps->sampler_map, resource_idx, WINED3D_SAMPLER_DEFAULT);

        shader_glsl_append_sample_count(buffer, gl_info, reg_maps, resource_idx, bind_idx);
    }

    shader_addline(buffer, ", 0, 0, 0)%s);\n", dst_swizzle);
}

/* WINESKIN: sample_pos, the standard sample positions of Direct3D for a resource or the render target
 * of 1, 2, 4, 8 or 16 samples, (0, 0) for another sample count or a sample index past it. */
static void shader_glsl_sample_pos(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    const struct wined3d_shader_src_param *src = ins->src;
    struct glsl_src_param index_param;
    char dst_swizzle[6];
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(buffer, ins);
    shader_glsl_get_swizzle(src, FALSE, write_mask, dst_swizzle);
    shader_glsl_add_src_param(ins, &src[1], WINED3DSP_WRITEMASK_0, &index_param);

    shader_addline(buffer, "vec4(%s_sample_positions[sample_pos_index(int(", prefix);
    if (src->reg.type == WINED3DSPR_RASTERIZER)
    {
        if (gl_info->supported[ARB_SAMPLE_SHADING] && reg_maps->shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
            shader_addline(buffer, "gl_NumSamples");
        else
            shader_addline(buffer, "1");
    }
    else
    {
        shader_glsl_append_sample_count(buffer, gl_info, reg_maps, src->reg.idx[0].offset,
                shader_glsl_find_sampler(&reg_maps->sampler_map, src->reg.idx[0].offset, WINED3D_SAMPLER_DEFAULT));
    }
    shader_addline(buffer, "), int(%s))], 0.0, 0.0)%s);\n", index_param.param_str, dst_swizzle);
}

/* WINESKIN: whether wined3d_tir_eval() evaluates an input of interpolation
 * mode "mode" perspective-correctly. */
static bool shader_glsl_tir_perspective(enum wined3d_shader_interpolation_mode mode)
{
    return mode != WINED3DSIM_LINEAR_NOPERSPECTIVE && mode != WINED3DSIM_LINEAR_NOPERSPECTIVE_CENTROID
            && mode != WINED3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE;
}

static void shader_glsl_interpolate(const struct wined3d_shader_instruction *ins)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data; /* WINESKIN */
    const struct wined3d_shader_src_param *input = &ins->src[0];
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param sample_param;
    char dst_swizzle[6];
    DWORD write_mask;

    write_mask = shader_glsl_append_dst(buffer, ins);
    shader_glsl_get_swizzle(input, FALSE, write_mask, dst_swizzle);

    /* WINESKIN: eval_centroid and eval_snapped too; a snapped offset is in 1/16 pixel, the low 4 bits of
     * each signed component (-8 to 7). */
    /* WINESKIN: with a forced sample count the samples are the forced
     * pattern's, and an input is evaluated away from the pixel centre by
     * wined3d_tir_eval() (shader_glsl_generate_tir_coverage()). */
    if (priv->cur_ps_args && priv->cur_ps_args->forced_samples)
    {
        unsigned int reg = input->reg.idx[0].offset;
        enum wined3d_shader_interpolation_mode mode = wined3d_extract_interpolation_mode(
                ins->ctx->shader->u.ps.interpolation_mode, reg);
        const char *perspective = shader_glsl_tir_perspective(mode) ? "true" : "false";

        if (mode == WINED3DSIM_CONSTANT)
        {
            shader_addline(buffer, "shader_in.reg%u%s);\n", reg, dst_swizzle);
            return;
        }
        if (ins->handler_idx == WINED3DSIH_EVAL_CENTROID)
        {
            shader_addline(buffer, "wined3d_tir_eval(shader_in.reg%u, %u, wined3d_tir_centroid, %s)%s);\n",
                    reg, reg, perspective, dst_swizzle);
            return;
        }
        if (ins->handler_idx == WINED3DSIH_EVAL_SNAPPED)
        {
            shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &sample_param);
            shader_addline(buffer, "wined3d_tir_eval(shader_in.reg%u, %u, vec2(bitfieldExtract(ivec2(%s), 0, 4)) / 16.0, "
                    "%s)%s);\n", reg, reg, sample_param.param_str, perspective, dst_swizzle);
            return;
        }
        shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0, &sample_param);
        shader_addline(buffer, "wined3d_tir_eval(shader_in.reg%u, %u, vec2(wined3d_tir_samples[clamp(int(%s), 0, %u)])"
                " / 16.0, %s)%s);\n", reg, reg, sample_param.param_str,
                (1u << priv->cur_ps_args->forced_samples) - 1, perspective, dst_swizzle);
        return;
    }
    if (ins->handler_idx == WINED3DSIH_EVAL_CENTROID)
    {
        shader_addline(buffer, "interpolateAtCentroid(shader_in.reg%u)%s);\n",
                input->reg.idx[0].offset, dst_swizzle);
        return;
    }
    if (ins->handler_idx == WINED3DSIH_EVAL_SNAPPED)
    {
        shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &sample_param);
        shader_addline(buffer, "interpolateAtOffset(shader_in.reg%u, vec2(bitfieldExtract(ivec2(%s), 0, 4))"
                " / 16.0)%s);\n", input->reg.idx[0].offset, sample_param.param_str, dst_swizzle);
        return;
    }
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0, &sample_param);
    shader_addline(buffer, "interpolateAtSample(shader_in.reg%u, %s)%s);\n",
            input->reg.idx[0].offset, sample_param.param_str, dst_swizzle);
}

static void shader_glsl_ld(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param coord_param, lod_param, sample_param, offset_param;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    unsigned int resource_idx, sampler_idx, sampler_bind_idx;
    struct glsl_sample_function sample_function;
    BOOL has_lod_param, just_add_offset = false;
    DWORD flags = WINED3D_GLSL_SAMPLE_LOAD;
    char const_buffer[32]; /* WINESKIN */
    const char *const_name;
    uint8_t merged; /* WINESKIN */

    resource_idx = ins->src[1].reg.idx[0].offset;
    sampler_idx = WINED3D_SAMPLER_DEFAULT;

    if (resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
    {
        ERR("Invalid resource index %u.\n", resource_idx);
        return;
    }
    has_lod_param = is_mipmapped(reg_maps->resource_info[resource_idx].type);

    /* WINESKIN: a pair read as a constant gives its value at texel 0 of level 0 and of the first layer,
     * zero elsewhere (and without a view). */
    if ((const_name = shader_glsl_constant_view(ins->ctx, resource_idx, sampler_idx, const_buffer, sizeof(const_buffer))))
    {
        struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
        struct wined3d_string_buffer *condition = string_buffer_get(priv->string_buffers);
        int offset_immdata[4] = {ins->texel_offset.u, ins->texel_offset.v, ins->texel_offset.w};
        unsigned int coord_size, offset_size, i;

        shader_glsl_get_coord_size(reg_maps->resource_info[resource_idx].type, &coord_size, &offset_size);
        shader_glsl_add_src_param(ins, &ins->src[0], wined3d_mask_from_size(coord_size), &coord_param);
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_3, &lod_param);
        for (i = offset_size; i < 4; ++i)
            offset_immdata[i] = 0;
        if (coord_size == 1)
        {
            string_buffer_sprintf(condition, "int(%s) + %d == 0", coord_param.param_str, offset_immdata[0]);
        }
        else
        {
            string_buffer_sprintf(condition, "all(equal(ivec%u(%s) + ivec%u(", coord_size, coord_param.param_str, coord_size);
            for (i = 0; i < coord_size; ++i)
                shader_addline(condition, i ? ", %d" : "%d", offset_immdata[i]);
            shader_addline(condition, "), ivec%u(0)))", coord_size);
        }
        shader_addline(condition, " && int(%s) == 0 && %s[1].w != 0u", lod_param.param_str, const_name);
        shader_glsl_write_constant_read(ins, const_name, reg_maps->resource_info[resource_idx].data_type,
                ins->src[1].swizzle, condition->buffer);
        string_buffer_release(priv->string_buffers, condition);
        return;
    }

    /* WINESKIN: a buffer view read from the merged buffer texture, see shader_glsl_merged_view(). */
    if ((merged = shader_glsl_merged_view(ins->ctx, resource_idx, const_buffer, sizeof(const_buffer))))
    {
        struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
        struct wined3d_string_buffer *index = string_buffer_get(priv->string_buffers);

        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0, &coord_param);
        string_buffer_sprintf(index, "int(%s) + %d", coord_param.param_str, ins->texel_offset.u);
        shader_glsl_write_merged_load(ins, const_buffer, merged, index->buffer,
                reg_maps->resource_info[resource_idx].data_type, ins->src[1].swizzle);
        string_buffer_release(priv->string_buffers, index);
        return;
    }

    /* texelFetchOffset() is not defined for BUFFER, TEXTURE_2DMS, and
     * TEXTURE_2DMSARRAY, so for these we just add the texel offset to the
     * coordinates. */
    if (wined3d_shader_instruction_has_texel_offset(ins))
    {
        if (has_lod_param)
            flags |= WINED3D_GLSL_SAMPLE_OFFSET;
        else
            just_add_offset = true;
    }

    shader_glsl_get_sample_function(ins->ctx, resource_idx, sampler_idx, flags, &sample_function);
    shader_glsl_add_src_param(ins, &ins->src[0], sample_function.coord_mask, &coord_param);
    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_3, &lod_param);
    /* WINESKIN: ld2dms has no level of detail. A resource declared with one
     * sample is a texture without multisampling, and is read at its only
     * level. */
    if (ins->handler_idx == WINED3DSIH_LD2DMS)
        strcpy(lod_param.param_str, "0");
    sampler_bind_idx = shader_glsl_find_sampler(&reg_maps->sampler_map, resource_idx, sampler_idx);

    if (just_add_offset)
    {
        shader_glsl_add_offset_immdata_param(ins->ctx, &ins->texel_offset,
                reg_maps->resource_info[resource_idx].type, &offset_param);

        if (is_multisampled(reg_maps->resource_info[resource_idx].type))
        {
            shader_glsl_add_src_param(ins, &ins->src[2], WINED3DSP_WRITEMASK_0, &sample_param);
            shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, ins->src[1].swizzle,
                    NULL, NULL, NULL, NULL, "%s + %s, %s", coord_param.param_str,
                    offset_param.param_str, sample_param.param_str);
        }
        else
        {
            shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, ins->src[1].swizzle,
                    NULL, NULL, has_lod_param ? lod_param.param_str : NULL, NULL,
                    "%s + %s", coord_param.param_str, offset_param.param_str);
        }
    }
    else if (is_multisampled(reg_maps->resource_info[resource_idx].type))
    {
        shader_glsl_add_src_param(ins, &ins->src[2], WINED3DSP_WRITEMASK_0, &sample_param);
        shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, ins->src[1].swizzle,
                NULL, NULL, NULL, &ins->texel_offset, "%s, %s", coord_param.param_str, sample_param.param_str);
    }
    else
    {
        shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, ins->src[1].swizzle,
                NULL, NULL, has_lod_param ? lod_param.param_str : NULL, &ins->texel_offset,
                "%s", coord_param.param_str);
    }
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

/* WINESKIN: writes a sample, sample_b, sample_l or sample_grad through the functions of a sampler map entry
 * whose sampler takes a minimum or maximum (shader_glsl_generate_minmax_functions()); returns false for
 * other entries. An instruction without a level of detail of its own takes the one the coordinates'
 * derivatives give in a pixel shader (textureQueryLOD()'s unclamped one) and level 0 in other stages. */
static bool shader_glsl_sample_minmax(const struct wined3d_shader_instruction *ins, unsigned int resource_idx,
        unsigned int sampler_idx, unsigned int sampler_bind_idx, const struct glsl_sample_function *sample_function,
        const char *coord, const char *lod, const char *dx, const char *dy)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const struct wined3d_shader_sampler_map *map = &reg_maps->sampler_map;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    const char *prefix = shader_glsl_get_prefix(version->type), *lod_swizzle = "";
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    unsigned int i, offset_size = 0;
    bool footprint = false;
    char dst_swizzle[6];

    for (i = 0; i < map->count && i < 32; ++i)
    {
        if (map->entries[i].resource_idx == resource_idx && map->entries[i].sampler_idx == sampler_idx)
            break;
    }
    if (i >= map->count || !shader_glsl_entry_minmax(ins->ctx->backend_data, version, i))
        return false;

    switch (reg_maps->resource_info[resource_idx].type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
            offset_size = 1;
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
            offset_size = 1;
            lod_swizzle = ".x";
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
            offset_size = 2;
            footprint = true;
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
            offset_size = 2;
            lod_swizzle = ".xy";
            footprint = true;
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
            offset_size = 3;
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY:
            lod_swizzle = ".xyz";
            break;
        default:
            break;
    }
    /* A sample with derivatives of a 2D texture takes the anisotropic footprint. */
    if (ins->handler_idx == WINED3DSIH_SAMPLE_LOD || (ins->handler_idx != WINED3DSIH_SAMPLE_GRAD
            && version->type != WINED3D_SHADER_TYPE_PIXEL))
        footprint = false;

    shader_glsl_swizzle_to_str(ins->src[1].swizzle, FALSE, shader_is_scalar(&ins->dst[0].reg)
            ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);
    shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, sample_function->data_type);
    shader_addline(buffer, "%s_minmax%u%s(%s, ", prefix, sampler_bind_idx, footprint ? "_d" : "", coord);
    if (footprint && ins->handler_idx == WINED3DSIH_SAMPLE_GRAD)
        shader_addline(buffer, "%s, %s, ", dx, dy);
    else if (footprint)
        shader_addline(buffer, "dFdx((%s).xy), dFdy((%s).xy), ", coord, coord);
    if (ins->handler_idx == WINED3DSIH_SAMPLE_LOD)
    {
        shader_addline(buffer, "%s", lod);
    }
    else if (ins->handler_idx == WINED3DSIH_SAMPLE_GRAD)
    {
        shader_addline(buffer, "%s_minmax%u_g(%s, %s, %s)", prefix, sampler_bind_idx, coord, dx, dy);
    }
    else
    {
        if (version->type == WINED3D_SHADER_TYPE_PIXEL)
            shader_addline(buffer, "textureQueryLOD(%s_sampler%u, (%s)%s).y", prefix, sampler_bind_idx, coord, lod_swizzle);
        else
            shader_addline(buffer, "0.0");
        if (ins->handler_idx == WINED3DSIH_SAMPLE_B)
            shader_addline(buffer, "%s%s", footprint ? ", " : " + ", lod);
    }
    if (footprint && ins->handler_idx != WINED3DSIH_SAMPLE_B)
        shader_addline(buffer, ", 0.0");
    if (offset_size)
    {
        int offset_immdata[4] = {ins->texel_offset.u, ins->texel_offset.v, ins->texel_offset.w};

        shader_addline(buffer, ", ");
        shader_glsl_append_imm_ivec(buffer, offset_immdata, offset_size);
    }
    shader_addline(buffer, ")%s);\n", dst_swizzle);
    return true;
}

static void shader_glsl_sample(const struct wined3d_shader_instruction *ins)
{
    const char *lod_param_str = NULL, *dx_param_str = NULL, *dy_param_str = NULL;
    struct glsl_src_param coord_param, lod_param, dx_param, dy_param;
    unsigned int resource_idx, sampler_idx, sampler_bind_idx;
    struct glsl_sample_function sample_function;
    char const_buffer[32]; /* WINESKIN */
    const char *const_name;
    DWORD flags = 0;

    if (ins->handler_idx == WINED3DSIH_SAMPLE_GRAD)
        flags |= WINED3D_GLSL_SAMPLE_GRAD;
    if (ins->handler_idx == WINED3DSIH_SAMPLE_LOD)
        flags |= WINED3D_GLSL_SAMPLE_LOD;
    if (wined3d_shader_instruction_has_texel_offset(ins))
        flags |= WINED3D_GLSL_SAMPLE_OFFSET;

    resource_idx = ins->src[1].reg.idx[0].offset;
    sampler_idx = ins->src[2].reg.idx[0].offset;

    /* WINESKIN: a pair read as a constant gives its value wherever it is sampled. */
    if (resource_idx < ARRAY_SIZE(ins->ctx->reg_maps->resource_info) && (const_name = shader_glsl_constant_view(ins->ctx,
            resource_idx, sampler_idx, const_buffer, sizeof(const_buffer))))
    {
        shader_glsl_write_constant_read(ins, const_name, ins->ctx->reg_maps->resource_info[resource_idx].data_type,
                ins->src[1].swizzle, NULL);
        return;
    }

    shader_glsl_get_sample_function(ins->ctx, resource_idx, sampler_idx, flags, &sample_function);
    shader_glsl_add_src_param(ins, &ins->src[0], sample_function.coord_mask, &coord_param);

    switch (ins->handler_idx)
    {
        case WINED3DSIH_SAMPLE:
            break;
        case WINED3DSIH_SAMPLE_B:
            shader_glsl_add_src_param(ins, &ins->src[3], WINED3DSP_WRITEMASK_0, &lod_param);
            lod_param_str = lod_param.param_str;
            break;
        case WINED3DSIH_SAMPLE_GRAD:
            shader_glsl_add_src_param(ins, &ins->src[3], sample_function.deriv_mask, &dx_param);
            shader_glsl_add_src_param(ins, &ins->src[4], sample_function.deriv_mask, &dy_param);
            dx_param_str = dx_param.param_str;
            dy_param_str = dy_param.param_str;
            break;
        case WINED3DSIH_SAMPLE_LOD:
            shader_glsl_add_src_param(ins, &ins->src[3], WINED3DSP_WRITEMASK_0, &lod_param);
            lod_param_str = lod_param.param_str;
            break;
        default:
            ERR("Unhandled opcode %s.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
            break;
    }

    sampler_bind_idx = shader_glsl_find_sampler(&ins->ctx->reg_maps->sampler_map, resource_idx, sampler_idx);
    /* WINESKIN: the sampler's filter is a minimum or maximum (shader_glsl_generate_minmax_functions()) */
    if (shader_glsl_sample_minmax(ins, resource_idx, sampler_idx, sampler_bind_idx, &sample_function,
            coord_param.param_str, lod_param_str, dx_param_str, dy_param_str))
    {
        shader_glsl_release_sample_function(ins->ctx, &sample_function);
        return;
    }
    /* WINESKIN: the sampler reads a texture's copy in an array (texture_pool_gl.c) */
    {
        const struct wined3d_shader_sampler_map *map = &ins->ctx->reg_maps->sampler_map;
        const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
        enum wined3d_shader_type type = ins->ctx->reg_maps->shader_version.type;
        uint32_t pool_mask = shader_glsl_pool_mask(priv, type);
        const char *p = shader_glsl_get_prefix(type);
        unsigned int i;

        for (i = 0; pool_mask && i < map->count && i < WINED3D_MAX_POOL_SAMPLERS; ++i)
        {
            if (map->entries[i].resource_idx != resource_idx || map->entries[i].sampler_idx != sampler_idx
                    || !(pool_mask & (1u << i)))
                continue;
            shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, ins->src[1].swizzle,
                    dx_param_str, dy_param_str, lod_param_str, &ins->texel_offset,
                    "vec3(clamp(%s, 0.5 / %s_pool%u.xy, 1.0 - 0.5 / %s_pool%u.xy) * %s_pool%u.xy"
                    " / vec2(textureSize(%s_sampler%u, 0).xy), %s_pool%u.z)",
                    coord_param.param_str, p, i, p, i, p, i, p, sampler_bind_idx, p, i);
            shader_glsl_release_sample_function(ins->ctx, &sample_function);
            return;
        }
    }
    shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, ins->src[1].swizzle,
            dx_param_str, dy_param_str, lod_param_str, &ins->texel_offset, "%s", coord_param.param_str);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

/* Unless EXT_texture_shadow_lod is available, GLSL doesn't provide a function
 * to sample from level zero with depth comparison for array textures and cube
 * textures. We use textureGrad*() to implement sample_c_lz in that case. */
static void shader_glsl_gen_sample_c_lz_emulation(const struct wined3d_shader_instruction *ins,
        unsigned int sampler_bind_idx, const struct glsl_sample_function *sample_function,
        unsigned int coord_size, const char *coord_param, const char *ref_param)
{
    const struct wined3d_shader_version *version = &ins->ctx->reg_maps->shader_version;
    unsigned int deriv_size = wined3d_popcount(sample_function->deriv_mask);
    const struct wined3d_shader_texel_offset *offset = &ins->texel_offset;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    char dst_swizzle[6];

    WARN("Emitting textureGrad() for sample_c_lz.\n");

    shader_glsl_swizzle_to_str(WINED3DSP_NOSWIZZLE, FALSE, shader_is_scalar(&ins->dst[0].reg) /* WINESKIN */
            ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);
    shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, sample_function->data_type);
    shader_addline(buffer, "vec4(textureGrad%s(%s_sampler%u, vec%u(%s, %s), vec%u(0.0), vec%u(0.0)",
            sample_function->offset_size ? "Offset" : "",
            shader_glsl_get_prefix(version->type), sampler_bind_idx,
            coord_size, coord_param, ref_param, deriv_size, deriv_size);
    if (sample_function->offset_size)
    {
        int offset_immdata[4] = {offset->u, offset->v, offset->w};
        shader_addline(buffer, ", ");
        shader_glsl_append_imm_ivec(buffer, offset_immdata, sample_function->offset_size);
    }
    shader_addline(buffer, "))%s);\n", dst_swizzle);
}

static void shader_glsl_sample_c(const struct wined3d_shader_instruction *ins)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    unsigned int resource_idx, sampler_idx, sampler_bind_idx;
    const struct wined3d_shader_resource_info *resource_info;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct glsl_src_param coord_param, compare_param;
    struct glsl_sample_function sample_function;
    const char *lod_param = NULL;
    unsigned int coord_size;
    DWORD flags = 0;

    if (ins->handler_idx == WINED3DSIH_SAMPLE_C_LZ)
    {
        lod_param = "0";
        flags |= WINED3D_GLSL_SAMPLE_LOD;
    }

    if (wined3d_shader_instruction_has_texel_offset(ins))
        flags |= WINED3D_GLSL_SAMPLE_OFFSET;

    if (!(resource_info = shader_glsl_get_resource_info(ins, &ins->src[1].reg)))
        return;
    resource_idx = ins->src[1].reg.idx[0].offset;
    sampler_idx = ins->src[2].reg.idx[0].offset;

    shader_glsl_get_sample_function(ins->ctx, resource_idx, sampler_idx, flags, &sample_function);
    coord_size = shader_glsl_get_write_mask_size(sample_function.coord_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], sample_function.coord_mask >> 1, &coord_param);
    shader_glsl_add_src_param(ins, &ins->src[3], WINED3DSP_WRITEMASK_0, &compare_param);
    sampler_bind_idx = shader_glsl_find_sampler(&ins->ctx->reg_maps->sampler_map, resource_idx, sampler_idx);
    /* WINESKIN: a cube array shadow sampler takes the reference as an argument of its own, and has only
     * texture() (ARB_texture_cube_map_array): sample_c_lz samples at the level the derivatives select,
     * which is the first one for a pixel's footprint smaller than a texel of it. */
    if (resource_info->type == WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY && !gl_info->supported[EXT_TEXTURE_SHADOW_LOD])
    {
        struct wined3d_string_buffer *buffer = ins->ctx->buffer;
        char dst_swizzle[6];

        if (ins->handler_idx == WINED3DSIH_SAMPLE_C_LZ)
            WARN("Emitting texture() for sample_c_lz on a cube array.\n");
        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_ALL, &coord_param);
        shader_glsl_swizzle_to_str(WINED3DSP_NOSWIZZLE, FALSE, shader_is_scalar(&ins->dst[0].reg)
                ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);
        shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, sample_function.data_type);
        shader_addline(buffer, "vec4(texture(%s_sampler%u, %s, %s))%s);\n",
                shader_glsl_get_prefix(ins->ctx->reg_maps->shader_version.type), sampler_bind_idx,
                coord_param.param_str, compare_param.param_str, dst_swizzle);
    }
    else if (ins->handler_idx == WINED3DSIH_SAMPLE_C_LZ
            && !gl_info->supported[EXT_TEXTURE_SHADOW_LOD]
            && (resource_info->type == WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY
            || resource_info->type == WINED3D_SHADER_RESOURCE_TEXTURE_CUBE))
    {
        shader_glsl_gen_sample_c_lz_emulation(ins, sampler_bind_idx, &sample_function,
                coord_size, coord_param.param_str, compare_param.param_str);
    }
    else
    {
        shader_glsl_gen_sample_code(ins, sampler_bind_idx, &sample_function, WINED3DSP_NOSWIZZLE,
                NULL, NULL, lod_param, &ins->texel_offset, "vec%u(%s, %s)",
                coord_size, coord_param.param_str, compare_param.param_str);
    }
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

static void shader_glsl_gather4(const struct wined3d_shader_instruction *ins)
{
    unsigned int resource_param_idx, resource_idx, sampler_idx, sampler_bind_idx, component_idx;
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct glsl_src_param coord_param, compare_param, offset_param;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    const struct wined3d_shader_resource_info *resource_info;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    unsigned int coord_size, offset_size;
    char const_buffer[32]; /* WINESKIN */
    const char *const_name;
    char dst_swizzle[6];
    BOOL has_offset;

    if (!gl_info->supported[ARB_TEXTURE_GATHER])
    {
        FIXME("OpenGL implementation does not support textureGather.\n");
        return;
    }

    has_offset = ins->handler_idx == WINED3DSIH_GATHER4_PO
            || ins->handler_idx == WINED3DSIH_GATHER4_PO_C
            || wined3d_shader_instruction_has_texel_offset(ins);

    resource_param_idx =
            (ins->handler_idx == WINED3DSIH_GATHER4_PO || ins->handler_idx == WINED3DSIH_GATHER4_PO_C) ? 2 : 1;
    resource_idx = ins->src[resource_param_idx].reg.idx[0].offset;
    sampler_idx = ins->src[resource_param_idx + 1].reg.idx[0].offset;
    component_idx = shader_glsl_swizzle_get_component(ins->src[resource_param_idx + 1].swizzle, 0);
    /* WINESKIN: GLSL's comparing textureGather() has no component: it compares the first one, as NVIDIA
     * GPUs do on Windows whichever component gather4_c names. */
    if (ins->handler_idx == WINED3DSIH_GATHER4_C || ins->handler_idx == WINED3DSIH_GATHER4_PO_C)
        component_idx = 0;
    sampler_bind_idx = shader_glsl_find_sampler(&reg_maps->sampler_map, resource_idx, sampler_idx);

    if (!(resource_info = shader_glsl_get_resource_info(ins, &ins->src[resource_param_idx].reg)))
        return;

    if (resource_info->type >= ARRAY_SIZE(resource_type_info))
    {
        ERR("Unexpected resource type %#x.\n", resource_info->type);
        return;
    }
    shader_glsl_get_coord_size(resource_info->type, &coord_size, &offset_size);

    shader_glsl_swizzle_to_str(ins->src[resource_param_idx].swizzle, FALSE, shader_is_scalar(&ins->dst[0].reg) /* WINESKIN */
            ? WINED3DSP_WRITEMASK_0 : ins->dst[0].write_mask, dst_swizzle);
    /* WINESKIN: a pair read as a constant gathers four copies of its value's component. */
    if (ins->handler_idx != WINED3DSIH_GATHER4_C && ins->handler_idx != WINED3DSIH_GATHER4_PO_C
            && (const_name = shader_glsl_constant_view(ins->ctx, resource_idx, sampler_idx, const_buffer, sizeof(const_buffer))))
    {
        shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, resource_info->data_type);
        shader_addline(buffer, "%s(", resource_info->data_type == WINED3D_DATA_UINT ? "uvec4"
                : resource_info->data_type == WINED3D_DATA_INT ? "ivec4" : "vec4");
        shader_glsl_append_constant_value(buffer, const_name, resource_info->data_type);
        shader_addline(buffer, ".%c)%s);\n", "xyzw"[component_idx & 3], dst_swizzle);
        return;
    }
    shader_glsl_append_dst_ext(buffer, ins, &ins->dst[0], 0, resource_info->data_type);

    shader_glsl_add_src_param(ins, &ins->src[0], wined3d_mask_from_size(coord_size), &coord_param);

    /* WINESKIN: OS X 10.9's GLSL compiler takes only a constant offset in textureGatherOffset(),
     * whatever ARB_gpu_shader5 says. A gather at a whole number of texels' offset gathers the same
     * texels as one at the coordinates moved by that offset (~/WineskinTests/d3d11tools/probe/gather/
     * gatheroff.c), so gather4_po moves the coordinates, by the low 6 bits of each offset component,
     * sign-extended, as Direct3D uses them. */
    if (ins->handler_idx == WINED3DSIH_GATHER4_PO || ins->handler_idx == WINED3DSIH_GATHER4_PO_C)
    {
        shader_glsl_add_src_param(ins, &ins->src[1], wined3d_mask_from_size(offset_size), &offset_param);
        shader_addline(buffer, "textureGather(%s_sampler%u, %s + ", prefix, sampler_bind_idx, coord_param.param_str);
        if (coord_size > offset_size)
            shader_addline(buffer, "vec%u(", coord_size);
        shader_addline(buffer, "vec%u((ivec%u(%s) << 26) >> 26) / vec%u(textureSize(%s_sampler%u, 0)%s)",
                offset_size, offset_size, offset_param.param_str, offset_size, prefix, sampler_bind_idx,
                coord_size > offset_size ? ".xy" : "");
        if (coord_size > offset_size)
            shader_addline(buffer, ", 0.0)");
        if (ins->handler_idx == WINED3DSIH_GATHER4_PO_C)
        {
            shader_glsl_add_src_param(ins, &ins->src[resource_param_idx + 2], WINED3DSP_WRITEMASK_0, &compare_param);
            shader_addline(buffer, ", %s", compare_param.param_str);
        }
        if (component_idx)
            shader_addline(buffer, ", %u", component_idx);
        shader_addline(buffer, ")%s);\n", dst_swizzle);
        return;
    }

    shader_addline(buffer, "textureGather%s(%s_sampler%u, %s",
            has_offset ? "Offset" : "", prefix, sampler_bind_idx, coord_param.param_str);
    if (ins->handler_idx == WINED3DSIH_GATHER4_C || ins->handler_idx == WINED3DSIH_GATHER4_PO_C)
    {
        shader_glsl_add_src_param(ins, &ins->src[resource_param_idx + 2], WINED3DSP_WRITEMASK_0, &compare_param);
        shader_addline(buffer, ", %s", compare_param.param_str);
    }
    if (ins->handler_idx == WINED3DSIH_GATHER4_PO || ins->handler_idx == WINED3DSIH_GATHER4_PO_C)
    {
        shader_glsl_add_src_param(ins, &ins->src[1], wined3d_mask_from_size(offset_size), &offset_param);
        shader_addline(buffer, ", %s", offset_param.param_str);
    }
    else if (has_offset)
    {
        int offset_immdata[4] = {ins->texel_offset.u, ins->texel_offset.v, ins->texel_offset.w};
        shader_addline(buffer, ", ");
        shader_glsl_append_imm_ivec(buffer, offset_immdata, offset_size);
    }
    if (component_idx)
        shader_addline(buffer, ", %u", component_idx);

    shader_addline(buffer, ")%s);\n", dst_swizzle);
}

/* WINESKIN: lod, with ARB_texture_query_lod's textureQueryLOD(), whose x is the level of detail a sample
 * reads (clamped) and y the one it computes (unclamped), as lod's x and y; its resource swizzle selects
 * from (x, y, 0, 0). */
static void shader_glsl_lod(const struct wined3d_shader_instruction *ins)
{
    const struct wined3d_shader_reg_maps *reg_maps = ins->ctx->reg_maps;
    const char *prefix = shader_glsl_get_prefix(reg_maps->shader_version.type);
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    unsigned int resource_idx, sampler_idx, sampler_bind_idx, coord_size;
    const struct wined3d_shader_resource_info *resource_info;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param coord_param;
    char const_buffer[32]; /* WINESKIN */
    const char *const_name;
    char dst_swizzle[6];
    DWORD write_mask;
    unsigned int i;

    if (!priv->gl_info->supported[ARB_TEXTURE_QUERY_LOD])
    {
        FIXME("OpenGL implementation does not support textureQueryLOD().\n");
        return;
    }

    resource_idx = ins->src[1].reg.idx[0].offset;
    sampler_idx = ins->src[2].reg.idx[0].offset;
    sampler_bind_idx = shader_glsl_find_sampler(&reg_maps->sampler_map, resource_idx, sampler_idx);
    if (!(resource_info = shader_glsl_get_resource_info(ins, &ins->src[1].reg)))
        return;

    switch (resource_info->type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
            coord_size = 1;
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
            coord_size = 2;
            break;
        case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBE:
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY:
            coord_size = 3;
            break;
        default:
            FIXME("Unhandled resource type %#x.\n", resource_info->type);
            return;
    }

    write_mask = shader_glsl_append_dst(buffer, ins);
    shader_glsl_swizzle_to_str(ins->src[1].swizzle, FALSE, write_mask, dst_swizzle);
    shader_glsl_add_src_param(ins, &ins->src[0], wined3d_mask_from_size(coord_size), &coord_param);
    /* WINESKIN: a pair read as a constant is one texel of one level: level 0, and the level the coordinates'
     * derivatives give a texture of one texel. */
    if ((const_name = shader_glsl_constant_view(ins->ctx, resource_idx, sampler_idx, const_buffer, sizeof(const_buffer))))
    {
        shader_addline(buffer, "vec4(0.0, log2(max(length(dFdx(%s)), length(dFdy(%s)))), 0.0, 0.0)%s);\n",
                coord_param.param_str, coord_param.param_str, dst_swizzle);
        return;
    }
    /* WINESKIN: the sampler object of a minimum or maximum filter has neither the sampler's bias nor its
     * limits (shader_glsl_generate_minmax_functions()). */
    for (i = 0; i < reg_maps->sampler_map.count && i < 32; ++i)
    {
        if (reg_maps->sampler_map.entries[i].resource_idx == resource_idx
                && reg_maps->sampler_map.entries[i].sampler_idx == sampler_idx)
            break;
    }
    if (i < reg_maps->sampler_map.count && shader_glsl_entry_minmax(priv, &reg_maps->shader_version, i))
    {
        shader_addline(buffer, "vec4(%s_minmax%u_q(textureQueryLOD(%s_sampler%u, %s).y), 0.0, 0.0)%s);\n",
                prefix, sampler_bind_idx, prefix, sampler_bind_idx, coord_param.param_str, dst_swizzle);
        return;
    }
    shader_addline(buffer, "vec4(textureQueryLOD(%s_sampler%u, %s), 0.0, 0.0)%s);\n",
            prefix, sampler_bind_idx, coord_param.param_str, dst_swizzle);
}

static void shader_glsl_texcoord(const struct wined3d_shader_instruction *ins)
{
    /* FIXME: Make this work for more than just 2D textures */
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    DWORD write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);

    if (!(ins->ctx->reg_maps->shader_version.major == 1 && ins->ctx->reg_maps->shader_version.minor == 4))
    {
        char dst_mask[6];

        shader_glsl_get_write_mask(&ins->dst[0], dst_mask);
        shader_addline(buffer, "clamp(ffp_texcoord[%u], 0.0, 1.0)%s);\n",
                ins->dst[0].reg.idx[0].offset, dst_mask);
    }
    else
    {
        enum wined3d_shader_src_modifier src_mod = ins->src[0].modifiers;
        unsigned int reg = ins->src[0].reg.idx[0].offset;
        char dst_swizzle[6];

        shader_glsl_get_swizzle(&ins->src[0], FALSE, write_mask, dst_swizzle);

        if (src_mod == WINED3DSPSM_DZ || src_mod == WINED3DSPSM_DW)
        {
            unsigned int mask_size = shader_glsl_get_write_mask_size(write_mask);
            struct glsl_src_param div_param;
            DWORD src_writemask = src_mod == WINED3DSPSM_DZ ? WINED3DSP_WRITEMASK_2 : WINED3DSP_WRITEMASK_3;

            shader_glsl_add_src_param(ins, &ins->src[0], src_writemask, &div_param);

            if (mask_size > 1)
                shader_addline(buffer, "ffp_texcoord[%u]%s / vec%d(%s));\n", reg, dst_swizzle, mask_size, div_param.param_str);
            else
                shader_addline(buffer, "ffp_texcoord[%u]%s / %s);\n", reg, dst_swizzle, div_param.param_str);
        }
        else
        {
            shader_addline(buffer, "ffp_texcoord[%u]%s);\n", reg, dst_swizzle);
        }
    }
}

/** Process the WINED3DSIO_TEXDP3TEX instruction in GLSL:
 * Take a 3-component dot product of the TexCoord[dstreg] and src,
 * then perform a 1D texture lookup from stage dstregnum, place into dst. */
static void shader_glsl_texdp3tex(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    unsigned int sampler_idx = ins->dst[0].reg.idx[0].offset;
    struct glsl_sample_function sample_function;
    struct glsl_src_param src0_param;
    UINT mask_size;

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);

    /* Do I have to take care about the projected bit? I don't think so, since the dp3 returns only one
     * scalar, and projected sampling would require 4.
     *
     * It is a dependent read - not valid with conditional NP2 textures
     */
    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, 0, &sample_function);
    mask_size = shader_glsl_get_write_mask_size(sample_function.coord_mask);

    switch(mask_size)
    {
        case 1:
            shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL,
                    NULL, "dot(ffp_texcoord[%u].xyz, %s)", sampler_idx, src0_param.param_str);
            break;

        case 2:
            shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL,
                    NULL, "vec2(dot(ffp_texcoord[%u].xyz, %s), 0.0)", sampler_idx, src0_param.param_str);
            break;

        case 3:
            shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL,
                    NULL, "vec3(dot(ffp_texcoord[%u].xyz, %s), 0.0, 0.0)", sampler_idx, src0_param.param_str);
            break;

        default:
            FIXME("Unexpected mask size %u\n", mask_size);
            break;
    }
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

/** Process the WINED3DSIO_TEXDP3 instruction in GLSL:
 * Take a 3-component dot product of the TexCoord[dstreg] and src. */
static void shader_glsl_texdp3(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    unsigned int dstreg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;
    DWORD dst_mask;
    unsigned int mask_size;

    dst_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(dst_mask);
    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);

    if (mask_size > 1) {
        shader_addline(ins->ctx->buffer, "vec%d(dot(T%u.xyz, %s)));\n", mask_size, dstreg, src0_param.param_str);
    } else {
        shader_addline(ins->ctx->buffer, "dot(T%u.xyz, %s));\n", dstreg, src0_param.param_str);
    }
}

/** Process the WINED3DSIO_TEXDEPTH instruction in GLSL:
 * Calculate the depth as dst.x / dst.y   */
static void shader_glsl_texdepth(const struct wined3d_shader_instruction *ins)
{
    struct glsl_dst_param dst_param;

    shader_glsl_add_dst_param(ins, &ins->dst[0], &dst_param);

    /* Tests show that texdepth never returns anything below 0.0, and that r5.y is clamped to 1.0.
     * Negative input is accepted, -0.25 / -0.5 returns 0.5. GL should clamp gl_FragDepth to [0;1], but
     * this doesn't always work, so clamp the results manually. Whether or not the x value is clamped at 1
     * too is irrelevant, since if x = 0, any y value < 1.0 (and > 1.0 is not allowed) results in a result
     * >= 1.0 or < 0.0
     */
    shader_addline(ins->ctx->buffer, "gl_FragDepth = clamp((%s.x / min(%s.y, 1.0)), 0.0, 1.0);\n",
            dst_param.reg_name, dst_param.reg_name);
}

/** Process the WINED3DSIO_TEXM3X2DEPTH instruction in GLSL:
 * Last row of a 3x2 matrix multiply, use the result to calculate the depth:
 * Calculate tmp0.y = TexCoord[dstreg] . src.xyz;  (tmp0.x has already been calculated)
 * depth = (tmp0.y == 0.0) ? 1.0 : tmp0.x / tmp0.y
 */
static void shader_glsl_texm3x2depth(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    unsigned int dstreg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);

    shader_addline(ins->ctx->buffer, "tmp0.y = dot(T%u.xyz, %s);\n", dstreg, src0_param.param_str);
    shader_addline(ins->ctx->buffer, "gl_FragDepth = (tmp0.y == 0.0) ? 1.0 : clamp(tmp0.x / tmp0.y, 0.0, 1.0);\n");
}

/** Process the WINED3DSIO_TEXM3X2PAD instruction in GLSL
 * Calculate the 1st of a 2-row matrix multiplication. */
static void shader_glsl_texm3x2pad(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_src_param src0_param;

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);
    shader_addline(buffer, "tmp0.x = dot(T%u.xyz, %s);\n", reg, src0_param.param_str);
}

/** Process the WINED3DSIO_TEXM3X3PAD instruction in GLSL
 * Calculate the 1st or 2nd row of a 3-row matrix multiplication. */
static void shader_glsl_texm3x3pad(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct wined3d_shader_tex_mx *tex_mx = ins->ctx->tex_mx;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);
    shader_addline(buffer, "tmp0.%c = dot(T%u.xyz, %s);\n", 'x' + tex_mx->current_row, reg, src0_param.param_str);
    tex_mx->texcoord_w[tex_mx->current_row++] = reg;
}

static void shader_glsl_texm3x2tex(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct glsl_sample_function sample_function;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);
    shader_addline(buffer, "tmp0.y = dot(T%u.xyz, %s);\n", reg, src0_param.param_str);

    shader_glsl_get_sample_function(ins->ctx, reg, reg, 0, &sample_function);

    /* Sample the texture using the calculated coordinates */
    shader_glsl_gen_sample_code(ins, reg, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL, NULL, "tmp0.xy");
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

/** Process the WINED3DSIO_TEXM3X3TEX instruction in GLSL
 * Perform the 3rd row of a 3x3 matrix multiply, then sample the texture using the calculated coordinates */
static void shader_glsl_texm3x3tex(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct wined3d_shader_tex_mx *tex_mx = ins->ctx->tex_mx;
    struct glsl_sample_function sample_function;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);
    shader_addline(ins->ctx->buffer, "tmp0.z = dot(T%u.xyz, %s);\n", reg, src0_param.param_str);

    /* Dependent read, not valid with conditional NP2 */
    shader_glsl_get_sample_function(ins->ctx, reg, reg, 0, &sample_function);

    /* Sample the texture using the calculated coordinates */
    shader_glsl_gen_sample_code(ins, reg, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL, NULL, "tmp0.xyz");
    shader_glsl_release_sample_function(ins->ctx, &sample_function);

    tex_mx->current_row = 0;
}

/** Process the WINED3DSIO_TEXM3X3 instruction in GLSL
 * Perform the 3rd row of a 3x3 matrix multiply */
static void shader_glsl_texm3x3(const struct wined3d_shader_instruction *ins)
{
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct wined3d_shader_tex_mx *tex_mx = ins->ctx->tex_mx;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;
    char dst_mask[6];

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);

    shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_glsl_get_write_mask(&ins->dst[0], dst_mask);
    shader_addline(ins->ctx->buffer, "vec4(tmp0.xy, dot(T%u.xyz, %s), 1.0)%s);\n", reg, src0_param.param_str, dst_mask);

    tex_mx->current_row = 0;
}

/* Process the WINED3DSIO_TEXM3X3SPEC instruction in GLSL
 * Perform the final texture lookup based on the previous 2 3x3 matrix multiplies */
static void shader_glsl_texm3x3spec(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct wined3d_shader_tex_mx *tex_mx = ins->ctx->tex_mx;
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct glsl_sample_function sample_function;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    char coord_mask[6];

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], src_mask, &src1_param);

    /* Perform the last matrix multiply operation */
    shader_addline(buffer, "tmp0.z = dot(T%u.xyz, %s);\n", reg, src0_param.param_str);
    /* Reflection calculation */
    shader_addline(buffer, "tmp0.xyz = -reflect((%s), normalize(tmp0.xyz));\n", src1_param.param_str);

    /* Dependent read, not valid with conditional NP2 */
    shader_glsl_get_sample_function(ins->ctx, reg, reg, 0, &sample_function);
    shader_glsl_write_mask_to_str(sample_function.coord_mask, coord_mask);

    /* Sample the texture */
    shader_glsl_gen_sample_code(ins, reg, &sample_function, WINED3DSP_NOSWIZZLE,
            NULL, NULL, NULL, NULL, "tmp0%s", coord_mask);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);

    tex_mx->current_row = 0;
}

/* Process the WINED3DSIO_TEXM3X3VSPEC instruction in GLSL
 * Perform the final texture lookup based on the previous 2 3x3 matrix multiplies */
static void shader_glsl_texm3x3vspec(const struct wined3d_shader_instruction *ins)
{
    struct wined3d_string_buffer *buffer = ins->ctx->buffer;
    struct wined3d_shader_tex_mx *tex_mx = ins->ctx->tex_mx;
    DWORD src_mask = WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1 | WINED3DSP_WRITEMASK_2;
    struct glsl_sample_function sample_function;
    unsigned int reg = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param;
    char coord_mask[6];

    shader_glsl_add_src_param(ins, &ins->src[0], src_mask, &src0_param);

    /* Perform the last matrix multiply operation */
    shader_addline(buffer, "tmp0.z = dot(vec3(T%u), vec3(%s));\n", reg, src0_param.param_str);

    /* Construct the eye-ray vector from w coordinates */
    shader_addline(buffer, "tmp1.xyz = normalize(vec3(ffp_texcoord[%u].w, ffp_texcoord[%u].w, ffp_texcoord[%u].w));\n",
            tex_mx->texcoord_w[0], tex_mx->texcoord_w[1], reg);
    shader_addline(buffer, "tmp0.xyz = -reflect(tmp1.xyz, normalize(tmp0.xyz));\n");

    /* Dependent read, not valid with conditional NP2 */
    shader_glsl_get_sample_function(ins->ctx, reg, reg, 0, &sample_function);
    shader_glsl_write_mask_to_str(sample_function.coord_mask, coord_mask);

    /* Sample the texture using the calculated coordinates */
    shader_glsl_gen_sample_code(ins, reg, &sample_function, WINED3DSP_NOSWIZZLE,
            NULL, NULL, NULL, NULL, "tmp0%s", coord_mask);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);

    tex_mx->current_row = 0;
}

/** Process the WINED3DSIO_TEXBEM instruction in GLSL.
 * Apply a fake bump map transform.
 * texbem is pshader <= 1.3 only, this saves a few version checks
 */
static void shader_glsl_texbem(const struct wined3d_shader_instruction *ins)
{
    const struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    struct glsl_sample_function sample_function;
    struct glsl_src_param coord_param;
    unsigned int sampler_idx;
    DWORD mask;
    char coord_mask[6];

    sampler_idx = ins->dst[0].reg.idx[0].offset;

    /* Dependent read, not valid with conditional NP2 */
    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, 0, &sample_function);
    mask = sample_function.coord_mask;

    shader_glsl_write_mask_to_str(mask, coord_mask);

    /* With projected textures, texbem only divides the static texture coord,
     * not the displacement, so we can't let GL handle this. */
    if (priv->cur_ps_args->projected & (1u << sampler_idx))
        shader_addline(ins->ctx->buffer, "T%u%s /= T%u.w;\n", sampler_idx, coord_mask, sampler_idx);

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &coord_param);

    shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL, NULL,
            "T%u%s + vec4(bumpenv_mat%u * %s, 0.0, 0.0)%s", sampler_idx, coord_mask, sampler_idx,
            coord_param.param_str, coord_mask);

    if (ins->handler_idx == WINED3DSIH_TEXBEML)
    {
        struct glsl_src_param luminance_param;
        struct glsl_dst_param dst_param;

        shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_2, &luminance_param);
        shader_glsl_add_dst_param(ins, &ins->dst[0], &dst_param);

        shader_addline(ins->ctx->buffer, "%s%s *= (%s * bumpenv_lum_scale%u + bumpenv_lum_offset%u);\n",
                dst_param.reg_name, dst_param.mask_str,
                luminance_param.param_str, sampler_idx, sampler_idx);
    }
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

static void shader_glsl_bem(const struct wined3d_shader_instruction *ins)
{
    unsigned int sampler_idx = ins->dst[0].reg.idx[0].offset;
    struct glsl_src_param src0_param, src1_param;

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &src1_param);

    shader_glsl_append_dst(ins->ctx->buffer, ins);
    shader_addline(ins->ctx->buffer, "%s + bumpenv_mat%u * %s);\n",
            src0_param.param_str, sampler_idx, src1_param.param_str);
}

/** Process the WINED3DSIO_TEXREG2AR instruction in GLSL
 * Sample 2D texture at dst using the alpha & red (wx) components of src as texture coordinates */
static void shader_glsl_texreg2ar(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    DWORD sampler_idx = ins->dst[0].reg.idx[0].offset;
    struct glsl_sample_function sample_function;
    struct wined3d_string_buffer *reg_name;

    reg_name = string_buffer_get(priv->string_buffers);
    shader_glsl_get_register_name(&ins->src[0].reg, ins->src[0].reg.data_type, reg_name, NULL, ins->ctx);

    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, 0, &sample_function);
    shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL, NULL,
            "%s.wx", reg_name->buffer);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);

    string_buffer_release(priv->string_buffers, reg_name);
}

/** Process the WINED3DSIO_TEXREG2GB instruction in GLSL
 * Sample 2D texture at dst using the green & blue (yz) components of src as texture coordinates */
static void shader_glsl_texreg2gb(const struct wined3d_shader_instruction *ins)
{
    struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;
    DWORD sampler_idx = ins->dst[0].reg.idx[0].offset;
    struct glsl_sample_function sample_function;
    struct wined3d_string_buffer *reg_name;

    reg_name = string_buffer_get(priv->string_buffers);
    shader_glsl_get_register_name(&ins->src[0].reg, ins->src[0].reg.data_type, reg_name, NULL, ins->ctx);

    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, 0, &sample_function);
    shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL, NULL,
            "%s.yz", reg_name->buffer);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);

    string_buffer_release(priv->string_buffers, reg_name);
}

/** Process the WINED3DSIO_TEXREG2RGB instruction in GLSL
 * Sample texture at dst using the rgb (xyz) components of src as texture coordinates */
static void shader_glsl_texreg2rgb(const struct wined3d_shader_instruction *ins)
{
    DWORD sampler_idx = ins->dst[0].reg.idx[0].offset;
    struct glsl_sample_function sample_function;
    struct glsl_src_param src0_param;

    /* Dependent read, not valid with conditional NP2 */
    shader_glsl_get_sample_function(ins->ctx, sampler_idx, sampler_idx, 0, &sample_function);
    shader_glsl_add_src_param(ins, &ins->src[0], sample_function.coord_mask, &src0_param);

    shader_glsl_gen_sample_code(ins, sampler_idx, &sample_function, WINED3DSP_NOSWIZZLE, NULL, NULL, NULL, NULL,
            "%s", src0_param.param_str);
    shader_glsl_release_sample_function(ins->ctx, &sample_function);
}

/** Process the WINED3DSIO_TEXKILL instruction in GLSL.
 * If any of the first 3 components are < 0, discard this pixel */
static void shader_glsl_texkill(const struct wined3d_shader_instruction *ins)
{
    if (ins->ctx->reg_maps->shader_version.major >= 4)
    {
        shader_glsl_generate_condition(ins);
        shader_addline(ins->ctx->buffer, "    discard;\n");
    }
    else
    {
        struct glsl_dst_param dst_param;

        /* The argument is a destination parameter, and no writemasks are allowed */
        shader_glsl_add_dst_param(ins, &ins->dst[0], &dst_param);

        /* 2.0 shaders compare all 4 components in texkill. */
        if (ins->ctx->reg_maps->shader_version.major >= 2)
            shader_addline(ins->ctx->buffer, "if (any(lessThan(%s.xyzw, vec4(0.0)))) discard;\n", dst_param.reg_name);
        /* 1.x shaders only compare the first 3 components, probably due to
         * the nature of the texkill instruction as a tex* instruction, and
         * phase, which kills all .w components. Even if all 4 components are
         * defined, only the first 3 are used. */
        else
            shader_addline(ins->ctx->buffer, "if (any(lessThan(%s.xyz, vec3(0.0)))) discard;\n", dst_param.reg_name);
    }
}

/** Process the WINED3DSIO_DP2ADD instruction in GLSL.
 * dst = dot2(src0, src1) + src2 */
static void shader_glsl_dp2add(const struct wined3d_shader_instruction *ins)
{
    struct glsl_src_param src0_param;
    struct glsl_src_param src1_param;
    struct glsl_src_param src2_param;
    DWORD write_mask;
    unsigned int mask_size;

    write_mask = shader_glsl_append_dst(ins->ctx->buffer, ins);
    mask_size = shader_glsl_get_write_mask_size(write_mask);

    shader_glsl_add_src_param(ins, &ins->src[0], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &src0_param);
    shader_glsl_add_src_param(ins, &ins->src[1], WINED3DSP_WRITEMASK_0 | WINED3DSP_WRITEMASK_1, &src1_param);
    shader_glsl_add_src_param(ins, &ins->src[2], WINED3DSP_WRITEMASK_0, &src2_param);

    if (mask_size > 1) {
        shader_addline(ins->ctx->buffer, "vec%d(dot(%s, %s) + %s));\n",
                mask_size, src0_param.param_str, src1_param.param_str, src2_param.param_str);
    } else {
        shader_addline(ins->ctx->buffer, "dot(%s, %s) + %s);\n",
                src0_param.param_str, src1_param.param_str, src2_param.param_str);
    }
}

/* WINESKIN: the D3D standard sample positions of the forced sample counts,
 * in sixteenths of a pixel from its centre (y down). */
static const int wined3d_tir_sample_positions[4][16][2] =
{
    {{4, 4}, {-4, -4}},
    {{-2, -6}, {6, -2}, {-6, 2}, {2, 6}},
    {{1, -3}, {-1, 3}, {5, 1}, {-3, -5}, {-5, 5}, {-7, -1}, {3, 7}, {7, -7}},
    {{1, 1}, {-1, -3}, {-3, 2}, {4, -1}, {-5, -2}, {2, 5}, {5, 3}, {3, -5},
     {-2, 6}, {0, -7}, {-4, -6}, {-6, 4}, {-8, 0}, {7, -4}, {6, 7}, {-7, -8}},
};

/* WINESKIN: wined3d_tir_edge(a, b, s): whether 16.8 fixed-point sample "s" is
 * inside edge a -> b of a primitive whose inside is to the edges' positive
 * side, by the top-left rule. The edge function is exact in 64 bits. */
static void shader_glsl_generate_tir_edge(struct wined3d_string_buffer *buffer)
{
    shader_addline(buffer,
            "int wined3d_tir_side(ivec2 a, ivec2 b, ivec2 s)\n"
            "{\n"
            "    ivec2 d = b - a;\n"
            "    int h0, l0, h1, l1;\n"
            "    uint borrow, lo;\n"
            "    imulExtended(d.x, s.y - a.y, h0, l0);\n"
            "    imulExtended(d.y, s.x - a.x, h1, l1);\n"
            "    lo = usubBorrow(uint(l0), uint(l1), borrow);\n"
            "    h0 = h0 - h1 - int(borrow);\n"
            "    return h0 < 0 ? -1 : h0 != 0 || lo != 0u ? 1 : 0;\n"
            "}\n"
            "bool wined3d_tir_edge(ivec2 a, ivec2 b, ivec2 s)\n"
            "{\n"
            "    ivec2 d = b - a;\n"
            "    int side = wined3d_tir_side(a, b, s);\n"
            "    return side > 0 || (side == 0 && (d.y < 0 || (d.y == 0 && d.x > 0)));\n"
            "}\n");
}

/* WINESKIN: target-independent rasterization (wined3d_state_forced_samples()):
 * the pixel shader's coverage of the forced count's standard pattern. A
 * pixel is a candidate when its geometry shader's primitive covers one of
 * the pattern's samples; the coverage is SV_Coverage, picks the centroid
 * (first covered sample, or the centre when all are covered), and a pixel
 * with none is discarded at the end of the shader, so that derivatives stay
 * those of whole quads. wined3d_tir_e0/e1 hold the snapped vertices; e1.z is
 * 1 for a point's square and 2 for a primitive that covers every sample.
 *
 * wined3d_tir_eval(v, r, o, perspective) is input register r, of value v at
 * the pixel centre, at offset o (in pixels) from the centre, from its screen
 * derivatives: v / w and 1 / w (gl_FragCoord.w) are linear in screen space,
 * v itself for a noperspective input. The input pack sets the derivatives
 * (wined3d_tir_ddx, wined3d_tir_ddy) at the start of the shader, in uniform
 * control flow. interpolateAtOffset() of the NVIDIA driver on macOS 10.9
 * applies the offset's x to both axes. */
static void shader_glsl_generate_tir_coverage(struct wined3d_string_buffer *buffer, unsigned int log2_count,
        unsigned int input_count)
{
    unsigned int count = 1u << log2_count, i;

    shader_addline(buffer, "flat in ivec4 wined3d_tir_e0;\nflat in ivec4 wined3d_tir_e1;\n");
    shader_addline(buffer, "noperspective in vec2 wined3d_tir_pos;\n");
    shader_addline(buffer, "uint wined3d_tir_mask;\nvec2 wined3d_tir_centroid;\n");
    shader_addline(buffer, "vec4 wined3d_tir_ddx[%u], wined3d_tir_ddy[%u];\nvec2 wined3d_tir_dw;\n",
            max(input_count, 1), max(input_count, 1));
    shader_addline(buffer, "const ivec2 wined3d_tir_samples[%u] = ivec2[%u](", count, count);
    for (i = 0; i < count; ++i)
        shader_addline(buffer, "%sivec2(%d, %d)", i ? ", " : "", wined3d_tir_sample_positions[log2_count - 1][i][0],
                wined3d_tir_sample_positions[log2_count - 1][i][1]);
    shader_addline(buffer, ");\n");
    shader_glsl_generate_tir_edge(buffer);
    shader_addline(buffer,
            "void wined3d_tir_coverage()\n"
            "{\n"
            "    ivec2 centre = ivec2(floor(wined3d_tir_pos)) * 256 + 128, s;\n"
            "    bool inside;\n"
            "    int k;\n"
            "    wined3d_tir_mask = 0u;\n"
            "    wined3d_tir_centroid = vec2(0.0);\n"
            "    wined3d_tir_dw = vec2(dFdx(gl_FragCoord.w), dFdy(gl_FragCoord.w));\n"
            "    for (k = 0; k < %u; ++k)\n"
            "    {\n"
            "        s = centre + wined3d_tir_samples[k] * 16;\n"
            "        if (wined3d_tir_e1.z == 2)\n"
            "            inside = true;\n"
            "        else if (wined3d_tir_e1.z == 1)\n"
            "            inside = all(greaterThanEqual(s, wined3d_tir_e0.xy)) && all(lessThan(s, wined3d_tir_e0.xy + 256));\n"
            "        else\n"
            "            inside = wined3d_tir_edge(wined3d_tir_e0.xy, wined3d_tir_e0.zw, s)\n"
            "                    && wined3d_tir_edge(wined3d_tir_e0.zw, wined3d_tir_e1.xy, s)\n"
            "                    && wined3d_tir_edge(wined3d_tir_e1.xy, wined3d_tir_e0.xy, s);\n"
            "        if (inside)\n"
            "        {\n"
            "            if (wined3d_tir_mask == 0u)\n"
            "                wined3d_tir_centroid = vec2(wined3d_tir_samples[k]) / 16.0;\n"
            "            wined3d_tir_mask |= 1u << k;\n"
            "        }\n"
            "    }\n"
            "    if (wined3d_tir_mask == %#xu)\n"
            "        wined3d_tir_centroid = vec2(0.0);\n"
            "}\n", count, (1u << count) - 1);
    shader_addline(buffer,
            "vec4 wined3d_tir_eval(vec4 v, int r, vec2 o, bool perspective)\n"
            "{\n"
            "    vec4 d = wined3d_tir_ddx[r] * o.x + wined3d_tir_ddy[r] * o.y;\n"
            "    if (!perspective)\n"
            "        return v + d;\n"
            "    return (v * gl_FragCoord.w + d) / (gl_FragCoord.w + dot(wined3d_tir_dw, o));\n"
            "}\n");
}

static void shader_glsl_input_pack(const struct wined3d_shader *shader, struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_signature *input_signature,
        const struct wined3d_shader_reg_maps *reg_maps,
        const struct ps_compile_args *args, const struct wined3d_gl_info *gl_info, BOOL unroll)
{
    unsigned int i;

    for (i = 0; i < input_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *input = &input_signature->elements[i];
        const char *semantic_name;
        UINT semantic_idx;
        char reg_mask[6];

        /* Unused */
        if (!(reg_maps->input_registers & (1u << input->register_idx)))
            continue;

        semantic_name = input->semantic_name;
        semantic_idx = input->semantic_idx;
        shader_glsl_write_mask_to_str(input->mask, reg_mask);

        if (args->vp_mode == WINED3D_VP_MODE_SHADER)
        {
            /* WINESKIN: a position with sample interpolation is the sample's; reading gl_SamplePosition runs
             * the fragment shader once a sample. */
            if (input->sysval_semantic == WINED3D_SV_POSITION && !semantic_idx && shader->u.ps.sample_position
                    && gl_info->supported[ARB_SAMPLE_SHADING])
            {
                shader_addline(buffer, "ps_in[%u]%s = vec4(floor(vpos.xy) + gl_SamplePosition, vpos.zw)%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
            }
            else if (input->sysval_semantic == WINED3D_SV_POSITION && !semantic_idx)
            {
                shader_addline(buffer, "ps_in[%u]%s = vpos%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
            }
            else if (args->pointsprite && shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_TEXCOORD))
            {
                shader_addline(buffer, "ps_in[%u] = vec4(gl_PointCoord.xy, 0.0, 0.0);\n", input->register_idx);
            }
            else if (input->sysval_semantic == WINED3D_SV_IS_FRONT_FACE)
            {
                shader_addline(buffer, "ps_in[%u]%s = uintBitsToFloat(gl_FrontFacing ? 0xffffffffu : 0u);\n",
                        input->register_idx, reg_mask);
            }
            else if (input->sysval_semantic == WINED3D_SV_PRIMITIVE_ID && args->primitive_id) /* WINESKIN */
            {
                shader_addline(buffer, "ps_in[%u]%s = intBitsToFloat(gl_PrimitiveID%s);\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask,
                        args->uav_store ? " + uav_store_layer.y" : "");
            }
            else if (input->sysval_semantic == WINED3D_SV_SAMPLE_INDEX)
            {
                if (gl_info->supported[ARB_SAMPLE_SHADING])
                    shader_addline(buffer, "ps_in[%u]%s = intBitsToFloat(gl_SampleID);\n",
                            input->register_idx, reg_mask);
                else
                    FIXME("ARB_sample_shading is not supported.\n");
            }
            else if (input->sysval_semantic == WINED3D_SV_RENDER_TARGET_ARRAY_INDEX && !semantic_idx)
            {
                if (gl_info->supported[ARB_FRAGMENT_LAYER_VIEWPORT])
                    shader_addline(buffer, "ps_in[%u]%s = intBitsToFloat(gl_Layer);\n",
                            input->register_idx, reg_mask);
                /* WINESKIN: upstream's branch:
                else
                    FIXME("ARB_fragment_layer_viewport is not supported.\n"); */
                else
                    /* WINESKIN: without the extension (macOS's OpenGL 4.1) the layer is read from
                     * the varying the geometry shader writes for the register; its interpolation
                     * is constant. */
                    shader_addline(buffer, unroll ? "ps_in[%u]%s = %s%u%s;\n" : "ps_in[%u]%s = %s[%u]%s;\n",
                            shader->u.ps.input_reg_map[input->register_idx], reg_mask,
                            shader_glsl_shader_input_name(gl_info),
                            shader->u.ps.input_reg_map[input->register_idx], reg_mask);
            }
            else if (input->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX && !semantic_idx)
            {
                /* WINESKIN: upstream's branch:
                if (gl_info->supported[ARB_VIEWPORT_ARRAY])
                    shader_addline(buffer, "ps_in[%u]%s = intBitsToFloat(gl_ViewportIndex);\n",
                            input->register_idx, reg_mask);
                else
                    FIXME("ARB_viewport_array is not supported.\n"); */
                if (gl_info->supported[ARB_FRAGMENT_LAYER_VIEWPORT])
                    shader_addline(buffer, "ps_in[%u]%s = intBitsToFloat(gl_ViewportIndex);\n",
                            input->register_idx, reg_mask);
                else
                    /* WINESKIN: ARB_viewport_array exposes the geometry
                     * output but not the fragment input. The geometry shader
                     * also writes this register through the flat varying. */
                    shader_addline(buffer, unroll ? "ps_in[%u]%s = %s%u%s;\n" : "ps_in[%u]%s = %s[%u]%s;\n",
                            shader->u.ps.input_reg_map[input->register_idx], reg_mask,
                            shader_glsl_shader_input_name(gl_info),
                            shader->u.ps.input_reg_map[input->register_idx], reg_mask);
            }
            else
            {
                enum wined3d_shader_interpolation_mode mode = wined3d_extract_interpolation_mode(
                        shader->u.ps.interpolation_mode, shader->u.ps.input_reg_map[input->register_idx]);

                if (input->sysval_semantic)
                    FIXME("Unhandled sysval semantic %#x.\n", input->sysval_semantic);
                /* WINESKIN: the derivatives of wined3d_tir_eval() and the
                 * centroid of a forced sample count's coverage
                 * (shader_glsl_generate_tir_coverage()). */
                if (args->forced_samples && unroll && mode != WINED3DSIM_CONSTANT)
                {
                    unsigned int idx = shader->u.ps.input_reg_map[input->register_idx];
                    const char *w = shader_glsl_tir_perspective(mode) ? " * gl_FragCoord.w" : "";

                    shader_addline(buffer, "wined3d_tir_ddx[%u]%s = dFdx(%s%u%s)%s;\n", idx, reg_mask,
                            shader_glsl_shader_input_name(gl_info), idx, w, reg_mask);
                    shader_addline(buffer, "wined3d_tir_ddy[%u]%s = dFdy(%s%u%s)%s;\n", idx, reg_mask,
                            shader_glsl_shader_input_name(gl_info), idx, w, reg_mask);
                }
                if (args->forced_samples && unroll && (mode == WINED3DSIM_LINEAR_CENTROID
                        || mode == WINED3DSIM_LINEAR_NOPERSPECTIVE_CENTROID))
                    shader_addline(buffer, "ps_in[%u]%s = wined3d_tir_eval(%s%u, %u, wined3d_tir_centroid, %s)%s;\n",
                            shader->u.ps.input_reg_map[input->register_idx], reg_mask,
                            shader_glsl_shader_input_name(gl_info), shader->u.ps.input_reg_map[input->register_idx],
                            shader->u.ps.input_reg_map[input->register_idx],
                            shader_glsl_tir_perspective(mode) ? "true" : "false", reg_mask);
                else
                shader_addline(buffer, unroll ? "ps_in[%u]%s = %s%u%s;\n" : "ps_in[%u]%s = %s[%u]%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask,
                        shader_glsl_shader_input_name(gl_info),
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask);
            }
        }
        else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_TEXCOORD))
        {
            if (args->pointsprite)
                shader_addline(buffer, "ps_in[%u] = vec4(gl_PointCoord.xy, 0.0, 0.0);\n",
                        shader->u.ps.input_reg_map[input->register_idx]);
            else if (args->vp_mode == WINED3D_VP_MODE_NONE && args->texcoords_initialized & (1u << semantic_idx))
                shader_addline(buffer, "ps_in[%u]%s = %s[%u]%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask,
                        needs_legacy_glsl_syntax(gl_info)
                        ? "gl_TexCoord" : "ffp_varying_texcoord", semantic_idx, reg_mask);
            else
                shader_addline(buffer, "ps_in[%u]%s = vec4(0.0, 0.0, 0.0, 0.0)%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
        }
        else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_COLOR))
        {
            if (!semantic_idx)
                shader_addline(buffer, "ps_in[%u]%s = vec4(ffp_varying_diffuse)%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
            else if (semantic_idx == 1)
                shader_addline(buffer, "ps_in[%u]%s = vec4(ffp_varying_specular)%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
            else
                shader_addline(buffer, "ps_in[%u]%s = vec4(0.0, 0.0, 0.0, 0.0)%s;\n",
                        shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
        }
        else
        {
            shader_addline(buffer, "ps_in[%u]%s = vec4(0.0, 0.0, 0.0, 0.0)%s;\n",
                    shader->u.ps.input_reg_map[input->register_idx], reg_mask, reg_mask);
        }
    }
}

static void add_glsl_program_entry(struct shader_glsl_priv *priv, struct glsl_shader_prog_link *entry)
{
    struct glsl_program_key key;

    key.vs_id = entry->vs.id;
    key.hs_id = entry->hs.id;
    key.ds_id = entry->ds.id;
    key.gs_id = entry->gs.id;
    key.ps_id = entry->ps.id;
    key.cs_id = entry->cs.id;

    if (wine_rb_put(&priv->program_lookup, &key, &entry->program_lookup_entry) == -1)
    {
        ERR("Failed to insert program entry.\n");
    }
}

static struct glsl_shader_prog_link *get_glsl_program_entry(const struct shader_glsl_priv *priv,
        const struct glsl_program_key *key)
{
    struct wine_rb_entry *entry;

    entry = wine_rb_get(&priv->program_lookup, key);
    return entry ? WINE_RB_ENTRY_VALUE(entry, struct glsl_shader_prog_link, program_lookup_entry) : NULL;
}

/* Context activation is done by the caller. */
static void delete_glsl_program_entry(struct shader_glsl_priv *priv, const struct wined3d_gl_info *gl_info,
        struct glsl_shader_prog_link *entry)
{
    unsigned int i; /* WINESKIN */

    wine_rb_remove(&priv->program_lookup, &entry->program_lookup_entry);

    GL_EXTCALL(glDeleteProgram(entry->id));
    if (entry->so_emu_id) /* WINESKIN */
        GL_EXTCALL(glDeleteProgram(entry->so_emu_id));
    for (i = 0; i < ARRAY_SIZE(entry->nvfp); ++i) /* WINESKIN */
    {
        if (!entry->nvfp[i].shader_id)
            continue;
        GL_EXTCALL(glDeleteShader(entry->nvfp[i].shader_id));
        wined3d_nv_fastpath_register_program(entry->nvfp[i].id, NULL);
    }
    wined3d_cb_uniforms_cleanup(&entry->cb_uniforms); /* WINESKIN */
    wined3d_cb_uniforms_cleanup(&entry->so_emu_cb_uniforms); /* WINESKIN */
    free(entry->minmax_locations); /* WINESKIN */
    if (entry->vs.id)
        list_remove(&entry->vs.shader_entry);
    if (entry->hs.id)
        list_remove(&entry->hs.shader_entry);
    if (entry->ds.id)
        list_remove(&entry->ds.shader_entry);
    if (entry->gs.id)
        list_remove(&entry->gs.shader_entry);
    if (entry->ps.id)
        list_remove(&entry->ps.shader_entry);
    if (entry->cs.id)
        list_remove(&entry->cs.shader_entry);
    free(entry);
}

static void shader_glsl_setup_vs3_output(struct shader_glsl_priv *priv,
        const struct wined3d_gl_info *gl_info, const unsigned int *map,
        const struct wined3d_shader_signature *input_signature,
        const struct wined3d_shader_reg_maps *reg_maps_in,
        const struct wined3d_shader_signature *output_signature,
        const struct wined3d_shader_reg_maps *reg_maps_out)
{
    struct wined3d_string_buffer *destination = string_buffer_get(&priv->string_buffers);
    const char *out_array_name = shader_glsl_shader_output_name(gl_info);
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    unsigned int in_count = vec4_varyings(3, gl_info);
    unsigned int max_varyings = needs_legacy_glsl_syntax(gl_info) ? in_count + 2 : in_count;
    unsigned int in_idx;
    DWORD *set = NULL;
    unsigned int i, j;
    char reg_mask[6];

    set = calloc(max_varyings, sizeof(*set));

    for (i = 0; i < input_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *input = &input_signature->elements[i];

        if (!(reg_maps_in->input_registers & (1u << input->register_idx)))
            continue;

        in_idx = map[input->register_idx];
        /* Declared, but not read register */
        if (in_idx == ~0u)
            continue;
        if (in_idx >= max_varyings)
        {
            FIXME("More input varyings declared than supported, expect issues.\n");
            continue;
        }

        if (in_idx == in_count)
            string_buffer_sprintf(destination, "gl_FrontColor");
        else if (in_idx == in_count + 1)
            string_buffer_sprintf(destination, "gl_FrontSecondaryColor");
        else
            string_buffer_sprintf(destination, "%s[%u]", out_array_name, in_idx);

        if (!set[in_idx])
            set[in_idx] = ~0u;

        for (j = 0; j < output_signature->element_count; ++j)
        {
            const struct wined3d_shader_signature_element *output = &output_signature->elements[j];
            DWORD mask;

            if (!(reg_maps_out->output_registers & (1u << output->register_idx))
                    || input->semantic_idx != output->semantic_idx
                    || strcmp(input->semantic_name, output->semantic_name)
                    || !(mask = input->mask & output->mask))
                continue;

            if (set[in_idx] == ~0u)
                set[in_idx] = 0;
            set[in_idx] |= mask & reg_maps_out->u.output_registers_mask[output->register_idx];
            shader_glsl_write_mask_to_str(mask, reg_mask);

            shader_addline(buffer, "%s%s = outputs[%u]%s;\n",
                    destination->buffer, reg_mask, output->register_idx, reg_mask);
        }
    }

    for (i = 0; i < max_varyings; ++i)
    {
        unsigned int size;

        if (!set[i] || set[i] == WINED3DSP_WRITEMASK_ALL)
            continue;

        if (set[i] == ~0u)
            set[i] = 0;

        size = 0;
        if (!(set[i] & WINED3DSP_WRITEMASK_0))
            reg_mask[size++] = 'x';
        if (!(set[i] & WINED3DSP_WRITEMASK_1))
            reg_mask[size++] = 'y';
        if (!(set[i] & WINED3DSP_WRITEMASK_2))
            reg_mask[size++] = 'z';
        if (!(set[i] & WINED3DSP_WRITEMASK_3))
            reg_mask[size++] = 'w';
        reg_mask[size] = '\0';

        if (i == in_count)
            string_buffer_sprintf(destination, "gl_FrontColor");
        else if (i == in_count + 1)
            string_buffer_sprintf(destination, "gl_FrontSecondaryColor");
        else
            string_buffer_sprintf(destination, "%s[%u]", out_array_name, i);

        if (size == 1)
            shader_addline(buffer, "%s.%s = 0.0;\n", destination->buffer, reg_mask);
        else
            shader_addline(buffer, "%s.%s = vec%u(0.0);\n", destination->buffer, reg_mask, size);
    }

    free(set);
    string_buffer_release(&priv->string_buffers, destination);
}

static void shader_glsl_setup_sm4_shader_output(struct shader_glsl_priv *priv,
        unsigned int input_count, const struct wined3d_shader_signature *output_signature,
        const struct wined3d_shader_reg_maps *reg_maps_out, const char *output_variable_name,
        BOOL rasterizer_setup)
{
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    uint32_t written = 0; /* WINESKIN */
    char reg_mask[6];
    unsigned int i;

    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *output = &output_signature->elements[i];

        if (!(reg_maps_out->output_registers & (1u << output->register_idx)))
            continue;

        if (output->stream_idx)
            continue;

        if (output->register_idx >= input_count)
            continue;

        written |= 1u << output->register_idx; /* WINESKIN */
        shader_glsl_write_mask_to_str(output->mask, reg_mask);

        shader_addline(buffer,
                rasterizer_setup ? "%s.reg%u%s = outputs[%u]%s;\n" : "%s.reg[%u]%s = outputs[%u]%s;\n",
                output_variable_name, output->register_idx, reg_mask, output->register_idx, reg_mask);
    }

    /* WINESKIN: macOS's GLSL linker refuses a program whose fragment shader
     * reads a member of the block that the stage before it never writes. A
     * pixel shader may read an input the stage before it doesn't output;
     * the members the stage doesn't output are zero. */
    if (rasterizer_setup)
    {
        for (i = 0; i < min(input_count, 32); ++i)
        {
            if (!(written & (1u << i)))
                shader_addline(buffer, "%s.reg%u = vec4(0.0);\n", output_variable_name, i);
        }
    }
}

static void shader_glsl_generate_clip_or_cull_distances(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_signature_element *element, DWORD clip_or_cull_distance_mask)
{
    unsigned int i, clip_or_cull_index;
    const char *name;
    char reg_mask[6];

    name = element->sysval_semantic == WINED3D_SV_CLIP_DISTANCE ? "Clip" : "Cull";
    /* Assign consecutive indices starting from 0. */
    clip_or_cull_index = element->semantic_idx ? wined3d_popcount(clip_or_cull_distance_mask & 0xf) : 0;
    for (i = 0; i < 4; ++i)
    {
        if (!(element->mask & (WINED3DSP_WRITEMASK_0 << i)))
            continue;

        shader_glsl_write_mask_to_str(WINED3DSP_WRITEMASK_0 << i, reg_mask);
        shader_addline(buffer, "gl_%sDistance[%u] = outputs[%u]%s;\n",
                name, clip_or_cull_index, element->register_idx, reg_mask);
        ++clip_or_cull_index;
    }
}

/* WINESKIN: the layer a shader's rasterizer setup writes, which a geometry shader's layer pass compares
 * (gs_compile_args.layer_pass), for the setup of a shader with that output. */
static void shader_glsl_declare_layer_value(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_reg_maps *reg_maps)
{
    if (reg_maps->render_target_array)
        shader_addline(buffer, "int wined3d_layer_value;\n");
}

static void shader_glsl_setup_sm3_rasterizer_input(struct shader_glsl_priv *priv,
        const struct wined3d_gl_info *gl_info, const unsigned int *map,
        const struct wined3d_shader_signature *input_signature,
        const struct wined3d_shader_reg_maps *reg_maps_in, unsigned int input_count,
        const struct wined3d_shader_signature *output_signature,
        const struct wined3d_shader_reg_maps *reg_maps_out, BOOL per_vertex_point_size)
{
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    const char *semantic_name;
    unsigned int semantic_idx;
    char reg_mask[6];
    unsigned int i;

    /* First, sort out position and point size system values. */
    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *output = &output_signature->elements[i];

        if (!(reg_maps_out->output_registers & (1u << output->register_idx)))
            continue;

        if (output->stream_idx)
            continue;

        semantic_name = output->semantic_name;
        semantic_idx = output->semantic_idx;
        shader_glsl_write_mask_to_str(output->mask, reg_mask);

        if (output->sysval_semantic == WINED3D_SV_POSITION && !semantic_idx)
        {
            shader_addline(buffer, "gl_Position%s = outputs[%u]%s;\n",
                    reg_mask, output->register_idx, reg_mask);
        }
        else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_PSIZE) && per_vertex_point_size)
        {
            shader_addline(buffer, "gl_PointSize = clamp(outputs[%u].%c, "
                    "ffp_point.size_min, ffp_point.size_max);\n", output->register_idx, reg_mask[1]);
        }
        else if (output->sysval_semantic == WINED3D_SV_RENDER_TARGET_ARRAY_INDEX && !semantic_idx)
        {
            /* WINESKIN: upstream's layer:
            shader_addline(buffer, "gl_Layer = floatBitsToInt(outputs[%u])%s;\n",
                    output->register_idx, reg_mask); */
            /* WINESKIN: the layer is kept for a layer pass (gs_compile_args.layer_pass);
             * see shader_glsl_declare_layer_value(). */
            shader_addline(buffer, "wined3d_layer_value = floatBitsToInt(outputs[%u])%s;\n"
                    "gl_Layer = wined3d_layer_value;\n",
                    output->register_idx, reg_mask);
        }
        else if (output->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX && !semantic_idx)
        {
            shader_addline(buffer, "gl_ViewportIndex = floatBitsToInt(outputs[%u])%s;\n",
                    output->register_idx, reg_mask);
        }
        else if (output->sysval_semantic == WINED3D_SV_CLIP_DISTANCE)
        {
            shader_glsl_generate_clip_or_cull_distances(buffer, output, reg_maps_out->clip_distance_mask);
        }
        else if (output->sysval_semantic == WINED3D_SV_CULL_DISTANCE)
        {
            /* WINESKIN: without ARB_cull_distance (macOS) a geometry shader
             * drops culled primitives: the application's
             * (shader_glsl_gs_has_cull()), or one without a function
             * (d3d_info.cull_gs). */
            if (gl_info->supported[ARB_CULL_DISTANCE])
                shader_glsl_generate_clip_or_cull_distances(buffer, output, reg_maps_out->cull_distance_mask);
        }
        /* WINESKIN: the primitive ID a geometry shader writes reaches the pixel shader as a varying. */
        else if (output->sysval_semantic == WINED3D_SV_PRIMITIVE_ID
                && reg_maps_out->shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY)
        {
        }
        else if (output->sysval_semantic)
        {
            FIXME("Unhandled sysval semantic %#x.\n", output->sysval_semantic);
        }
    }

    /* Then, setup the pixel shader input. */
    if (reg_maps_out->shader_version.major < 4)
        shader_glsl_setup_vs3_output(priv, gl_info, map, input_signature, reg_maps_in,
                output_signature, reg_maps_out);
    else
        shader_glsl_setup_sm4_shader_output(priv, input_count, output_signature, reg_maps_out, "shader_out", TRUE);
}

/* Context activation is done by the caller. */
static GLuint shader_glsl_generate_vs3_rasterizer_input_setup(struct shader_glsl_priv *priv,
        const struct wined3d_shader *vs, const struct wined3d_shader *ps,
        BOOL per_vertex_point_size, BOOL flatshading, const struct wined3d_gl_info *gl_info)
{
    const BOOL legacy_syntax = needs_legacy_glsl_syntax(gl_info);
    DWORD ps_major = ps ? ps->reg_maps.shader_version.major : 0;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    const char *semantic_name;
    UINT semantic_idx;
    char reg_mask[6];
    unsigned int i;
    GLuint ret;

    string_buffer_clear(buffer);

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_addline(buffer, "invariant gl_Position;\n");

    if (per_vertex_point_size)
    {
        shader_addline(buffer, "uniform struct\n{\n");
        shader_addline(buffer, "    float size_min;\n");
        shader_addline(buffer, "    float size_max;\n");
        shader_addline(buffer, "} ffp_point;\n");
    }

    if (ps_major < 3)
    {
        DWORD colors_written_mask[2] = {0};
        DWORD texcoords_written_mask[WINED3D_MAX_FFP_TEXTURES] = {0};

        if (!legacy_syntax)
        {
            declare_out_varying(gl_info, buffer, flatshading, "vec4 ffp_varying_diffuse;\n");
            declare_out_varying(gl_info, buffer, flatshading, "vec4 ffp_varying_specular;\n");
            declare_out_varying(gl_info, buffer, FALSE, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
            declare_out_varying(gl_info, buffer, FALSE, "float ffp_varying_fogcoord;\n");
        }

        shader_addline(buffer, "void setup_vs_output(in vec4 outputs[%u])\n{\n", vs->limits->packed_output);

        for (i = 0; i < vs->output_signature.element_count; ++i)
        {
            const struct wined3d_shader_signature_element *output = &vs->output_signature.elements[i];
            DWORD write_mask;

            if (!(vs->reg_maps.output_registers & (1u << output->register_idx)))
                continue;

            semantic_name = output->semantic_name;
            semantic_idx = output->semantic_idx;
            write_mask = output->mask;
            shader_glsl_write_mask_to_str(write_mask, reg_mask);

            if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_COLOR) && semantic_idx < 2)
            {
                if (legacy_syntax)
                    shader_addline(buffer, "gl_Front%sColor%s = outputs[%u]%s;\n",
                            semantic_idx ? "Secondary" : "", reg_mask, output->register_idx, reg_mask);
                else
                    shader_addline(buffer, "ffp_varying_%s%s = clamp(outputs[%u]%s, 0.0, 1.0);\n",
                            semantic_idx ? "specular" : "diffuse", reg_mask, output->register_idx, reg_mask);

                colors_written_mask[semantic_idx] = write_mask;
            }
            else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_POSITION) && !semantic_idx)
            {
                shader_addline(buffer, "gl_Position%s = outputs[%u]%s;\n",
                        reg_mask, output->register_idx, reg_mask);
            }
            else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_TEXCOORD))
            {
                if (semantic_idx < WINED3D_MAX_FFP_TEXTURES)
                {
                    shader_addline(buffer, "%s[%u]%s = outputs[%u]%s;\n",
                            legacy_syntax ? "gl_TexCoord" : "ffp_varying_texcoord",
                            semantic_idx, reg_mask, output->register_idx, reg_mask);
                    texcoords_written_mask[semantic_idx] = write_mask;
                }
            }
            else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_PSIZE) && per_vertex_point_size)
            {
                shader_addline(buffer, "gl_PointSize = clamp(outputs[%u].%c, "
                        "ffp_point.size_min, ffp_point.size_max);\n", output->register_idx, reg_mask[1]);
            }
            else if (shader_match_semantic(semantic_name, WINED3D_DECL_USAGE_FOG))
            {
                shader_addline(buffer, "%s = outputs[%u].%c;\n",
                        legacy_syntax ? "gl_FogFragCoord" : "ffp_varying_fogcoord",
                        output->register_idx, reg_mask[1]);
            }
        }

        for (i = 0; i < 2; ++i)
        {
            if (colors_written_mask[i] != WINED3DSP_WRITEMASK_ALL)
            {
                shader_glsl_write_mask_to_str(~colors_written_mask[i] & WINED3DSP_WRITEMASK_ALL, reg_mask);
                if (!i)
                    shader_addline(buffer, "%s%s = vec4(1.0)%s;\n",
                            legacy_syntax ? "gl_FrontColor" : "ffp_varying_diffuse",
                            reg_mask, reg_mask);
                else
                    shader_addline(buffer, "%s%s = vec4(0.0)%s;\n",
                            legacy_syntax ? "gl_FrontSecondaryColor" : "ffp_varying_specular",
                            reg_mask, reg_mask);
            }
        }
        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            if (ps && !(ps->reg_maps.texcoord & (1u << i)))
                continue;

            if (texcoords_written_mask[i] != WINED3DSP_WRITEMASK_ALL)
            {
                if (!shader_glsl_full_ffp_varyings(gl_info) && !texcoords_written_mask[i])
                    continue;

                shader_glsl_write_mask_to_str(~texcoords_written_mask[i] & WINED3DSP_WRITEMASK_ALL, reg_mask);
                shader_addline(buffer, "%s[%u]%s = vec4(0.0)%s;\n",
                        legacy_syntax ? "gl_TexCoord" : "ffp_varying_texcoord", i, reg_mask, reg_mask);
            }
        }
    }
    else
    {
        unsigned int in_count = min(vec4_varyings(ps_major, gl_info), ps->limits->packed_input);

        shader_glsl_declare_shader_outputs(gl_info, buffer, in_count, FALSE, NULL);
        shader_glsl_declare_layer_value(buffer, &vs->reg_maps); /* WINESKIN */
        shader_addline(buffer, "void setup_vs_output(in vec4 outputs[%u])\n{\n", vs->limits->packed_output);
        shader_glsl_setup_sm3_rasterizer_input(priv, gl_info, ps->u.ps.input_reg_map, &ps->input_signature,
                &ps->reg_maps, 0, &vs->output_signature, &vs->reg_maps, per_vertex_point_size);
    }

    shader_addline(buffer, "}\n");

    ret = GL_EXTCALL(glCreateShader(GL_VERTEX_SHADER));
    checkGLcall("glCreateShader(GL_VERTEX_SHADER)");
    shader_glsl_compile(gl_info, ret, buffer->buffer);

    return ret;
}

/* WINESKIN: whether stream output records any element of geometry shader stream "stream". */
static bool shader_glsl_so_stream_used(const struct wined3d_shader *shader, unsigned int stream)
{
    const struct wined3d_stream_output_desc *so_desc = shader->u.gs.so_desc;
    unsigned int i;

    if (!so_desc)
        return false;
    for (i = 0; i < so_desc->element_count; ++i)
    {
        if (so_desc->elements[i].stream_idx == stream && so_desc->elements[i].semantic_name)
            return true;
    }
    return false;
}

/* WINESKIN: the outputs of geometry shader streams 1-3 that stream output records: a block
 * "so_stream<n>" for each stream, its members "reg<r>_<first>_<last>" declared in that stream
 * (ARB_gpu_shader5), and setup_gs_output_stream<n>(), which emit_stream calls. Only stream 0 is
 * rasterized. */
static void shader_glsl_generate_so_stream_outputs(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader *shader)
{
    const struct wined3d_stream_output_desc *so_desc = shader->u.gs.so_desc;
    unsigned int i, stream, register_idx, component_idx;
    char str_mask[6];

    for (stream = 1; stream < 4; ++stream)
    {
        if (!shader_glsl_so_stream_used(shader, stream))
            continue;
        shader_addline(buffer, "out so_stream%u\n{\n", stream);
        for (i = 0; i < so_desc->element_count; ++i)
        {
            const struct wined3d_stream_output_element *e = &so_desc->elements[i];

            if (e->stream_idx != stream || !e->semantic_name
                    || !shader_get_stream_output_register_info(shader, e, &register_idx, &component_idx))
                continue;
            shader_addline(buffer, "layout(stream = %u) ", stream);
            if (e->component_count == 1)
                shader_addline(buffer, "float");
            else
                shader_addline(buffer, "vec%u", e->component_count);
            shader_addline(buffer, " reg%u_%u_%u;\n",
                    register_idx, component_idx, component_idx + e->component_count - 1);
        }
        shader_addline(buffer, "} so_stream%u_out;\n", stream);

        shader_addline(buffer, "void setup_gs_output_stream%u(in vec4 outputs[%u])\n{\n",
                stream, shader->limits->packed_output);
        for (i = 0; i < so_desc->element_count; ++i)
        {
            const struct wined3d_stream_output_element *e = &so_desc->elements[i];

            if (e->stream_idx != stream || !e->semantic_name
                    || !shader_get_stream_output_register_info(shader, e, &register_idx, &component_idx))
                continue;
            shader_glsl_write_mask_to_str(wined3d_mask_from_size(e->component_count) << component_idx, str_mask);
            shader_addline(buffer, "so_stream%u_out.reg%u_%u_%u = outputs[%u]%s;\n", stream, register_idx,
                    component_idx, component_idx + e->component_count - 1, register_idx, str_mask);
        }
        shader_addline(buffer, "}\n");
    }
}

static void shader_glsl_generate_stream_output_setup(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader *shader)
{
    const struct wined3d_stream_output_desc *so_desc = shader->u.gs.so_desc;
    unsigned int i, register_idx, component_idx;

    shader_addline(buffer, "out shader_in_out\n{\n");
    for (i = 0; i < so_desc->element_count; ++i)
    {
        const struct wined3d_stream_output_element *e = &so_desc->elements[i];

        if (e->stream_idx) /* WINESKIN: see shader_glsl_generate_so_stream_outputs() */
            continue;
        if (!e->semantic_name)
            continue;
        if (!shader_get_stream_output_register_info(shader, e, &register_idx, &component_idx))
            continue;

        if (component_idx || e->component_count != 4)
        {
            if (e->component_count == 1)
                shader_addline(buffer, "float");
            else
                shader_addline(buffer, "vec%u", e->component_count);

            shader_addline(buffer, " reg%u_%u_%u;\n",
                    register_idx, component_idx, component_idx + e->component_count - 1);
        }
        else
        {
            shader_addline(buffer, "vec4 reg%u;\n", register_idx);
        }
    }
    shader_addline(buffer, "} shader_out;\n");

    shader_addline(buffer, "void setup_gs_output(in vec4 outputs[%u])\n{\n",
            shader->limits->packed_output);
    for (i = 0; i < so_desc->element_count; ++i)
    {
        const struct wined3d_stream_output_element *e = &so_desc->elements[i];

        if (e->stream_idx) /* WINESKIN: see shader_glsl_generate_so_stream_outputs() */
            continue;
        if (!e->semantic_name)
            continue;
        if (!shader_get_stream_output_register_info(shader, e, &register_idx, &component_idx))
            continue;

        if (component_idx || e->component_count != 4)
        {
            DWORD write_mask;
            char str_mask[6];

            write_mask = wined3d_mask_from_size(e->component_count) << component_idx;
            shader_glsl_write_mask_to_str(write_mask, str_mask);
            shader_addline(buffer, "shader_out.reg%u_%u_%u = outputs[%u]%s;\n",
                    register_idx, component_idx, component_idx + e->component_count - 1,
                    register_idx, str_mask);
        }
        else
        {
            shader_addline(buffer, "shader_out.reg%u = outputs[%u];\n", register_idx, register_idx);
        }
    }
    shader_addline(buffer, "}\n");
}

static void shader_glsl_generate_sm4_output_setup(struct shader_glsl_priv *priv,
        const struct wined3d_shader *shader, unsigned int input_count,
        const struct wined3d_gl_info *gl_info, BOOL rasterizer_setup, const uint32_t *interpolation_mode, BOOL frag_z)
{
    const char *prefix = shader_glsl_get_prefix(shader->reg_maps.shader_version.type);
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;

    if (rasterizer_setup)
        input_count = min(vec4_varyings(4, gl_info), input_count);

    if (input_count)
        shader_glsl_declare_shader_outputs(gl_info, buffer, input_count, rasterizer_setup, interpolation_mode);
    if (rasterizer_setup) /* WINESKIN */
        shader_glsl_declare_layer_value(buffer, &shader->reg_maps);
    if (rasterizer_setup && frag_z) /* WINESKIN: see wined3d_shader_frag_z() */
        shader_addline(buffer, "out float wined3d_frag_z;\n");

    shader_addline(buffer, "void setup_%s_output(in vec4 outputs[%u])\n{\n",
            prefix, shader->limits->packed_output);

    if (rasterizer_setup)
        shader_glsl_setup_sm3_rasterizer_input(priv, gl_info, NULL, NULL,
                NULL, input_count, &shader->output_signature, &shader->reg_maps, FALSE);
    else
        shader_glsl_setup_sm4_shader_output(priv, input_count, &shader->output_signature,
                &shader->reg_maps, "shader_out", rasterizer_setup);

    shader_addline(buffer, "}\n");
}

static void shader_glsl_generate_patch_constant_name(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_signature_element *constant, unsigned int *user_constant_idx,
        const char *reg_mask)
{
    if (!constant->sysval_semantic)
    {
        shader_addline(buffer, "user_patch_constant[%u]%s", (*user_constant_idx)++, reg_mask);
        return;
    }

    switch (constant->sysval_semantic)
    {
        case WINED3D_SV_TESS_FACTOR_QUADEDGE:
        case WINED3D_SV_TESS_FACTOR_TRIEDGE:
        case WINED3D_SV_TESS_FACTOR_LINEDET:
        case WINED3D_SV_TESS_FACTOR_LINEDEN:
            shader_addline(buffer, "gl_TessLevelOuter[%u]", constant->semantic_idx);
            break;
        case WINED3D_SV_TESS_FACTOR_QUADINT:
        case WINED3D_SV_TESS_FACTOR_TRIINT:
            shader_addline(buffer, "gl_TessLevelInner[%u]", constant->semantic_idx);
            break;
        default:
            FIXME("Unhandled sysval semantic %#x.\n", constant->sysval_semantic);
            shader_addline(buffer, "vec4(0.0)%s", reg_mask);
    }
}

static void shader_glsl_generate_patch_constant_setup(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_signature *signature, BOOL input_setup)
{
    unsigned int i, register_count, user_constant_index, user_constant_count;

    register_count = user_constant_count = 0;
    for (i = 0; i < signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *constant = &signature->elements[i];
        register_count = max(constant->register_idx + 1, register_count);
        if (!constant->sysval_semantic)
            ++user_constant_count;
    }

    if (user_constant_count)
        shader_addline(buffer, "patch %s vec4 user_patch_constant[%u];\n",
                input_setup ? "in" : "out", user_constant_count);
    if (input_setup)
        shader_addline(buffer, "vec4 vpc[%u];\n", register_count);

    shader_addline(buffer, "void setup_patch_constant_%s()\n{\n", input_setup ? "input" : "output");
    for (i = 0, user_constant_index = 0; i < signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *constant = &signature->elements[i];
        char reg_mask[6];

        shader_glsl_write_mask_to_str(constant->mask, reg_mask);

        if (input_setup)
            shader_addline(buffer, "vpc[%u]%s", constant->register_idx, reg_mask);
        else
            shader_glsl_generate_patch_constant_name(buffer, constant, &user_constant_index, reg_mask);

        shader_addline(buffer, " = ");

        if (input_setup)
            shader_glsl_generate_patch_constant_name(buffer, constant, &user_constant_index, reg_mask);
        else
            shader_addline(buffer, "hs_out[%u]%s", constant->register_idx, reg_mask);

        shader_addline(buffer, ";\n");
    }
    shader_addline(buffer, "}\n");
}

static void shader_glsl_generate_srgb_write_correction(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info)
{
    const char *output = get_fragment_output(gl_info);

    shader_addline(buffer, "tmp0.xyz = pow(%s[0].xyz, vec3(srgb_const0.x));\n", output);
    shader_addline(buffer, "tmp0.xyz = tmp0.xyz * vec3(srgb_const0.y) - vec3(srgb_const0.z);\n");
    shader_addline(buffer, "tmp1.xyz = %s[0].xyz * vec3(srgb_const0.w);\n", output);
    shader_addline(buffer, "bvec3 srgb_compare = lessThan(%s[0].xyz, vec3(srgb_const1.x));\n", output);
    shader_addline(buffer, "%s[0].xyz = mix(tmp0.xyz, tmp1.xyz, vec3(srgb_compare));\n", output);
    shader_addline(buffer, "%s[0] = clamp(%s[0], 0.0, 1.0);\n", output, output);
}

static void shader_glsl_generate_fog_code(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, enum wined3d_ffp_ps_fog_mode mode)
{
    const char *output = get_fragment_output(gl_info);

    switch (mode)
    {
        case WINED3D_FFP_PS_FOG_OFF:
            return;

        case WINED3D_FFP_PS_FOG_LINEAR:
            shader_addline(buffer, "float fog = (ffp_fog.end - ffp_varying_fogcoord) * ffp_fog.scale;\n");
            break;

        case WINED3D_FFP_PS_FOG_EXP:
            shader_addline(buffer, "float fog = exp(-ffp_fog.density * ffp_varying_fogcoord);\n");
            break;

        case WINED3D_FFP_PS_FOG_EXP2:
            shader_addline(buffer, "float fog = exp(-ffp_fog.density * ffp_fog.density"
                    " * ffp_varying_fogcoord * ffp_varying_fogcoord);\n");
            break;

        default:
            ERR("Invalid fog mode %#x.\n", mode);
            return;
    }

    shader_addline(buffer, "%s[0].xyz = mix(ffp_fog.color.xyz, %s[0].xyz, clamp(fog, 0.0, 1.0));\n",
            output, output);
}

static void shader_glsl_generate_alpha_test(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, enum wined3d_cmp_func alpha_func)
{
    /* alpha_func is the PASS condition, not the DISCARD condition. Instead of
     * flipping all the operators here, just negate the comparison below. */
    static const char * const comparison_operator[] =
    {
        "",   /* WINED3D_CMP_NEVER */
        "<",  /* WINED3D_CMP_LESS */
        "==", /* WINED3D_CMP_EQUAL */
        "<=", /* WINED3D_CMP_LESSEQUAL */
        ">",  /* WINED3D_CMP_GREATER */
        "!=", /* WINED3D_CMP_NOTEQUAL */
        ">=", /* WINED3D_CMP_GREATEREQUAL */
        ""    /* WINED3D_CMP_ALWAYS */
    };

    if (alpha_func == WINED3D_CMP_ALWAYS)
        return;

    if (alpha_func != WINED3D_CMP_NEVER)
        shader_addline(buffer, "if (!(%s[0].a %s alpha_test_ref))\n",
                get_fragment_output(gl_info), comparison_operator[alpha_func - WINED3D_CMP_NEVER]);
    shader_addline(buffer, "    discard;\n");
}

static void shader_glsl_generate_colour_key_test(struct wined3d_string_buffer *buffer,
        const char *colour, const char *colour_key_low, const char *colour_key_high)
{
        shader_addline(buffer, "if (all(greaterThanEqual(%s, %s)) && all(lessThan(%s, %s)))\n",
                colour, colour_key_low, colour, colour_key_high);
        shader_addline(buffer, "    discard;\n");
}

static void shader_glsl_enable_extensions(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info)
{
    if (gl_info->supported[ARB_CULL_DISTANCE])
        shader_addline(buffer, "#extension GL_ARB_cull_distance : enable\n");
    if (gl_info->supported[ARB_GPU_SHADER5])
        shader_addline(buffer, "#extension GL_ARB_gpu_shader5 : enable\n");
    if (gl_info->supported[ARB_SHADER_ATOMIC_COUNTERS])
        shader_addline(buffer, "#extension GL_ARB_shader_atomic_counters : enable\n");
    if (gl_info->supported[ARB_SHADER_BIT_ENCODING])
        shader_addline(buffer, "#extension GL_ARB_shader_bit_encoding : enable\n");
    if (gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
        shader_addline(buffer, "#extension GL_ARB_shader_image_load_store : enable\n");
    if (gl_info->supported[ARB_SHADER_IMAGE_SIZE])
        shader_addline(buffer, "#extension GL_ARB_shader_image_size : enable\n");
    if (gl_info->supported[ARB_SHADER_STENCIL_EXPORT])
        shader_addline(buffer, "#extension GL_ARB_shader_stencil_export : enable\n");
    if (gl_info->supported[ARB_SHADER_STORAGE_BUFFER_OBJECT])
        shader_addline(buffer, "#extension GL_ARB_shader_storage_buffer_object : enable\n");
    if (gl_info->supported[ARB_SHADER_TEXTURE_IMAGE_SAMPLES])
        shader_addline(buffer, "#extension GL_ARB_shader_texture_image_samples : enable\n");
    if (gl_info->supported[ARB_SHADING_LANGUAGE_420PACK])
        shader_addline(buffer, "#extension GL_ARB_shading_language_420pack : enable\n");
    if (gl_info->supported[ARB_SHADING_LANGUAGE_PACKING])
        shader_addline(buffer, "#extension GL_ARB_shading_language_packing : enable\n");
    if (gl_info->supported[ARB_TEXTURE_CUBE_MAP_ARRAY])
        shader_addline(buffer, "#extension GL_ARB_texture_cube_map_array : enable\n");
    if (gl_info->supported[ARB_TEXTURE_GATHER])
        shader_addline(buffer, "#extension GL_ARB_texture_gather : enable\n");
    if (gl_info->supported[ARB_TEXTURE_QUERY_LEVELS])
        shader_addline(buffer, "#extension GL_ARB_texture_query_levels : enable\n");
    if (gl_info->supported[ARB_TEXTURE_QUERY_LOD]) /* WINESKIN */
        shader_addline(buffer, "#extension GL_ARB_texture_query_lod : enable\n");
    if (gl_info->supported[ARB_UNIFORM_BUFFER_OBJECT])
        shader_addline(buffer, "#extension GL_ARB_uniform_buffer_object : enable\n");
    if (gl_info->supported[ARB_VIEWPORT_ARRAY])
        shader_addline(buffer, "#extension GL_ARB_viewport_array : enable\n");
    if (gl_info->supported[EXT_GPU_SHADER4])
        shader_addline(buffer, "#extension GL_EXT_gpu_shader4 : enable\n");
    if (gl_info->supported[EXT_SHADER_INTEGER_MIX])
        shader_addline(buffer, "#extension GL_EXT_shader_integer_mix : enable\n");
    if (gl_info->supported[EXT_TEXTURE_ARRAY])
        shader_addline(buffer, "#extension GL_EXT_texture_array : enable\n");
    if (gl_info->supported[EXT_TEXTURE_SHADOW_LOD])
        shader_addline(buffer, "#extension GL_EXT_texture_shadow_lod : enable\n");
}

static void shader_glsl_generate_color_output(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader,
        const struct ps_compile_args *args, struct wined3d_string_buffer_list *string_buffers)
{
    const struct wined3d_shader_signature *output_signature = &shader->output_signature;
    struct wined3d_string_buffer *src, *assignment;
    enum wined3d_data_type dst_data_type;
    const char *swizzle;
    unsigned int i;

    if (output_signature->element_count)
    {
        src = string_buffer_get(string_buffers);
        assignment = string_buffer_get(string_buffers);
        for (i = 0; i < output_signature->element_count; ++i)
        {
            const struct wined3d_shader_signature_element *output = &output_signature->elements[i];

            /* register_idx is set to ~0u for non-color outputs. */
            if (output->register_idx == ~0u)
                continue;
            if ((unsigned int)output->component_type >= ARRAY_SIZE(component_type_info))
            {
                FIXME("Unhandled component type %#x.\n", output->component_type);
                continue;
            }
            dst_data_type = component_type_info[output->component_type].data_type;
            /* WINESKIN: see ps_compile_args.rt_uint_unorm */
            if (dst_data_type == WINED3D_DATA_UINT && output->semantic_idx < WINED3D_MAX_RENDER_TARGETS
                    && (args->rt_uint_unorm >> (output->semantic_idx * 2)) & 3)
            {
                static const char *const maxima[] = {"", "255.0", "65535.0", "vec4(1023.0, 1023.0, 1023.0, 3.0)"};

                string_buffer_sprintf(src, "ps_out[%u]", output->semantic_idx);
                shader_glsl_sprintf_cast(assignment, src->buffer, dst_data_type, WINED3D_DATA_FLOAT, 4);
                shader_addline(buffer, "color_out%u = vec4(%s) / %s;\n", output->semantic_idx, assignment->buffer,
                        maxima[(args->rt_uint_unorm >> (output->semantic_idx * 2)) & 3]);
                continue;
            }
            shader_addline(buffer, "color_out%u = ", output->semantic_idx);
            string_buffer_sprintf(src, "ps_out[%u]", output->semantic_idx);
            shader_glsl_sprintf_cast(assignment, src->buffer, dst_data_type, WINED3D_DATA_FLOAT, 4);
            /* WINESKIN: upstream's swizzle:
            swizzle = args->rt_alpha_swizzle & (1u << output->semantic_idx) ? ".argb" : ""; */
            swizzle = args->rt_alpha_swizzle & (1u << output->semantic_idx) ? ".aaaa" : "";
            shader_addline(buffer, "%s%s;\n", assignment->buffer, swizzle);
        }
        string_buffer_release(string_buffers, src);
        string_buffer_release(string_buffers, assignment);
    }
    else
    {
        uint32_t mask = shader->reg_maps.rt_mask;

        while (mask)
        {
            i = wined3d_bit_scan(&mask);
            /* WINESKIN: upstream's swizzle:
            swizzle = args->rt_alpha_swizzle & (1u << i) ? ".argb" : ""; */
            swizzle = args->rt_alpha_swizzle & (1u << i) ? ".aaaa" : "";
            shader_addline(buffer, "color_out%u = ps_out[%u]%s;\n", i, i, swizzle);
        }
    }
}

/* WINESKIN: the pixel shader whose stores into a texture view are its colour
 * output (ps_compile_args.uav_store). The draw is repeated for each layer of
 * the view with the layer bound as the render target
 * (wined3d_context_gl_draw_uav_store_layers); uav_store_layer.x is that
 * layer, and uav_store_layer.y the ID of the pass's first primitive. A store
 * counts when it names the layer and the texel under the pixel, the last one
 * is written, and a pixel without one is discarded. A shader whose stores
 * all go to the layer of the primitive's ID discards the other primitives
 * first. */
static void shader_glsl_declare_uav_store(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_reg_maps *reg_maps)
{
    const struct wined3d_shader_resource_info *info = &reg_maps->uav_resource_info[reg_maps->uav_store_idx];
    const char *vec;

    switch (info->data_type)
    {
        case WINED3D_DATA_INT: vec = "ivec4"; break;
        case WINED3D_DATA_UINT: vec = "uvec4"; break;
        default: vec = "vec4"; break;
    }
    shader_addline(buffer, "layout(location = 0) out %s uav_store_out;\n", vec);
    shader_addline(buffer, "uniform ivec2 uav_store_layer;\n");
    shader_addline(buffer, "%s uav_store_value;\nbool uav_stored = false;\n", vec);
    if (info->type == WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY)
        shader_addline(buffer, "void uav_store(ivec3 c, %s v)\n{\n"
                "    if (c.xy == ivec2(gl_FragCoord.xy) && c.z == uav_store_layer.x)\n", vec);
    else
        shader_addline(buffer, "void uav_store(ivec2 c, %s v)\n{\n"
                "    if (c == ivec2(gl_FragCoord.xy))\n", vec);
    shader_addline(buffer, "    {\n        uav_store_value = v;\n        uav_stored = true;\n    }\n}\n");
}

static void shader_glsl_generate_ps_epilogue(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, const struct wined3d_shader *shader,
        const struct ps_compile_args *args, struct wined3d_string_buffer_list *string_buffers,
        const struct shader_glsl_ctx_priv *priv)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;

    /* Pixel shaders < 2.0 place the resulting color in R0 implicitly. */
    if (reg_maps->shader_version.major < 2)
        shader_addline(buffer, "%s[0] = R0;\n", get_fragment_output(gl_info));

    if (args->srgb_correction)
        shader_glsl_generate_srgb_write_correction(buffer, gl_info);

    /* SM < 3 does not replace the fog stage. */
    if (reg_maps->shader_version.major < 3)
        shader_glsl_generate_fog_code(buffer, gl_info, args->fog);

    shader_glsl_generate_alpha_test(buffer, gl_info, args->alpha_test_func + 1);

    /* WINESKIN: see struct ps_compile_args. */
    if (args->coverage_test && (reg_maps->rt_mask & 1))
        shader_addline(buffer, "if (%s[0].a < 0.5)\n    discard;\n", get_fragment_output(gl_info));

    /* WINESKIN: see wined3d_context_gl_prepare_nvfp_query(): a pixel with
     * coverage adds the number of its covered samples less one. */
    if (args->forced_samples && priv && priv->nvfp_query)
        shader_addline(buffer, "nvfp_s%u = uvec4(nvfp_query.x, nvfp_query.y, (wined3d_tir_mask != 0u ? "
                "uint(bitCount(wined3d_tir_mask)) - 1u : 0u) + (texelFetch(nvfp_query_counter, 0).x "
                "& (nvfp_query.w >> 31u)), nvfp_query.z != 0u ? 0x%08xu : 0u);\n",
                priv->nvfp_query_loc, priv->nvfp_query_marker);

    /* WINESKIN: see shader_glsl_generate_tir_coverage(). */
    if (args->forced_samples)
        shader_addline(buffer, "if (wined3d_tir_mask == 0u)\n    discard;\n");

    if (reg_maps->sample_mask)
        shader_addline(buffer, "gl_SampleMask[0] = floatBitsToInt(sample_mask);\n");

    if (reg_maps->stencil_ref)
        shader_addline(buffer, "gl_FragStencilRefARB = floatBitsToInt(stencil_ref);\n");

    /* WINESKIN: see shader_glsl_declare_uav_store(). */
    if (args->uav_store)
    {
        shader_addline(buffer, "if (!uav_stored)\n    discard;\nuav_store_out = uav_store_value;\n");
        return;
    }

    if (!use_legacy_fragment_output(gl_info))
        shader_glsl_generate_color_output(buffer, gl_info, shader, args, string_buffers);
}

/* Context activation is done by the caller. */
/* WINESKIN: a new shader object of a type (GL_VERTEX_SHADER, GL_FRAGMENT_SHADER, GL_GEOMETRY_SHADER),
 * or a new program (0). With the multithreaded OpenGL engine of macOS glCreateShader() and
 * glCreateProgram() wait until the engine has run every queued command; a program that makes shaders
 * while it plays (Ghostrunner) waited for the engine at each. The objects are made GLSL_POOL_SIZE at a
 * time, one after the other, when the first has emptied the engine's queue: the others then cost
 * little. They belong to the device's share group. */
static GLuint shader_glsl_create_object(struct shader_glsl_priv *priv, const struct wined3d_gl_info *gl_info,
        GLenum type)
{
    enum glsl_object_pool pool;
    unsigned int i;

    /* WINESKIN: a generator that runs again for an object compiles into it (shader_glsl_regenerate()). */
    if (type && priv->release.restore_id)
        return priv->release.restore_id;

    switch (type)
    {
        case GL_VERTEX_SHADER: pool = GLSL_POOL_VERTEX; break;
        case GL_FRAGMENT_SHADER: pool = GLSL_POOL_FRAGMENT; break;
        case GL_GEOMETRY_SHADER: pool = GLSL_POOL_GEOMETRY; break;
        case 0: pool = GLSL_POOL_PROGRAM; break;
        default: return GL_EXTCALL(glCreateShader(type));
    }
    if (!priv->object_pool_count[pool])
    {
        for (i = 0; i < GLSL_POOL_SIZE; ++i)
        {
            GLuint id = type ? GL_EXTCALL(glCreateShader(type)) : GL_EXTCALL(glCreateProgram());

            if (!id)
                break;
            priv->object_pool[pool][priv->object_pool_count[pool]++] = id;
        }
        checkGLcall("create shader objects");
        if (!priv->object_pool_count[pool])
            return 0;
    }
    return priv->object_pool[pool][--priv->object_pool_count[pool]];
}

/* WINESKIN: deletes the objects shader_glsl_create_object() made ahead. */
static void shader_glsl_free_object_pools(struct shader_glsl_priv *priv, const struct wined3d_gl_info *gl_info)
{
    unsigned int pool;

    for (pool = 0; pool < GLSL_POOL_COUNT; ++pool)
    {
        while (priv->object_pool_count[pool])
        {
            GLuint id = priv->object_pool[pool][--priv->object_pool_count[pool]];

            if (pool == GLSL_POOL_PROGRAM)
                GL_EXTCALL(glDeleteProgram(id));
            else
                GL_EXTCALL(glDeleteShader(id));
        }
    }
}

/* WINESKIN: the pixel shader's own depth test (ps_compile_args.early_z, wined3d_context_gl_find_early_z()):
 * the fragment is discarded when its rasterized depth already fails the depth test against the depth buffer, read
 * from wined3d_early_z_depth at the level and layer in wined3d_early_z.xy, beyond the format's margin in
 * wined3d_early_z.z. "greater" is the direction the shader's depth output moves the depth in, "position" whether
 * the shader has the position input vpos: the depth compared is then the one of the two, vpos.z and
 * gl_FragCoord.z, that fails later (wined3d_shader_frag_z() makes them differ), clamped as a written depth is.
 * In a multisample depth buffer every sample of the pixel must fail. */
static void shader_glsl_generate_early_z_declarations(struct wined3d_string_buffer *buffer, unsigned int early_z)
{
    static const char * const samplers[] = {NULL, "sampler2D", "sampler2DArray", "sampler2DMS", "sampler2DMSArray"};

    shader_addline(buffer, "uniform %s wined3d_early_z_depth;\n", samplers[early_z & WINED3D_EARLY_Z_KIND_MASK]);
    shader_addline(buffer, "uniform vec4 wined3d_early_z;\n");
}

static void shader_glsl_generate_early_z(struct wined3d_string_buffer *buffer, unsigned int early_z,
        bool greater, bool position)
{
    unsigned int kind = early_z & WINED3D_EARLY_Z_KIND_MASK, samples = early_z >> WINED3D_EARLY_Z_SAMPLES_SHIFT;
    bool array = kind == WINED3D_EARLY_Z_2D_ARRAY || kind == WINED3D_EARLY_Z_2D_MS_ARRAY;
    bool ms = kind == WINED3D_EARLY_Z_2D_MS || kind == WINED3D_EARLY_Z_2D_MS_ARRAY;
    const char *coords = array ? "ivec3(gl_FragCoord.xy, int(wined3d_early_z.y))" : "ivec2(gl_FragCoord.xy)";
    const char *op;

    if (greater)
        op = (early_z & WINED3D_EARLY_Z_EQUAL) ? ">=" : ">";
    else
        op = (early_z & WINED3D_EARLY_Z_EQUAL) ? "<=" : "<";

    shader_addline(buffer, "{\n");
    if (position)
        shader_addline(buffer, "float early_z = clamp(%s(gl_FragCoord.z, vpos.z), 0.0, 1.0);\n", greater ? "min" : "max");
    else
        shader_addline(buffer, "float early_z = clamp(gl_FragCoord.z, 0.0, 1.0);\n");
    if (ms)
    {
        shader_addline(buffer, "bool early_z_fail = true;\n");
        shader_addline(buffer, "for (int i = 0; i < %u; ++i)\n", samples);
        shader_addline(buffer, "    if (!(early_z %s texelFetch(wined3d_early_z_depth, %s, i).x %c wined3d_early_z.z))\n",
                op, coords, greater ? '+' : '-');
        shader_addline(buffer, "        early_z_fail = false;\n");
        shader_addline(buffer, "if (early_z_fail)\n    discard;\n");
    }
    else
    {
        shader_addline(buffer, "if (early_z %s texelFetch(wined3d_early_z_depth, %s, int(wined3d_early_z.x)).x %c wined3d_early_z.z)\n",
                op, coords, greater ? '+' : '-');
        shader_addline(buffer, "    discard;\n");
    }
    shader_addline(buffer, "}\n");
}

/* WINESKIN: the fragment's depth with the geometry shader's depth bias
 * (shader_glsl_generate_depth_bias_function()), clamped to the viewport's depth
 * range. */
static void shader_glsl_generate_depth_bias_write(struct wined3d_string_buffer *buffer)
{
    shader_addline(buffer, "gl_FragDepth = clamp(gl_FragCoord.z + wined3d_depth_bias_ps.x, "
            "wined3d_depth_bias_ps.y, wined3d_depth_bias_ps.z);\n");
}

static GLuint shader_glsl_generate_fragment_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, const struct ps_compile_args *args)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    struct wined3d_string_buffer_list *string_buffers = &priv->string_buffers;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    const char *prefix = shader_glsl_get_prefix(version->type);
    BOOL legacy_syntax = needs_legacy_glsl_syntax(gl_info);
    unsigned int i, extra_constants_needed = 0;
    struct wined3d_string_buffer *nvfp_keep = NULL; /* WINESKIN */
    struct shader_glsl_ctx_priv priv_ctx;
    GLuint shader_id;
    uint32_t map;

    if (priv->use_vkd3d)
        return shader_glsl_generate_vkd3d_shader(context_gl, priv, shader, GL_FRAGMENT_SHADER);

    /* WINESKIN: see shader_glsl_nvfp_translate(). */
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;

    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.cur_ps_args = args;
    priv_ctx.string_buffers = string_buffers;

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_glsl_enable_extensions(buffer, gl_info);
    if (gl_info->supported[ARB_CONSERVATIVE_DEPTH])
        shader_addline(buffer, "#extension GL_ARB_conservative_depth : enable\n");
    if (gl_info->supported[ARB_DERIVATIVE_CONTROL])
        shader_addline(buffer, "#extension GL_ARB_derivative_control : enable\n");
    if (shader_glsl_use_explicit_attrib_location(gl_info))
        shader_addline(buffer, "#extension GL_ARB_explicit_attrib_location : enable\n");
    if (gl_info->supported[ARB_FRAGMENT_COORD_CONVENTIONS])
        shader_addline(buffer, "#extension GL_ARB_fragment_coord_conventions : enable\n");
    if (gl_info->supported[ARB_FRAGMENT_LAYER_VIEWPORT])
        shader_addline(buffer, "#extension GL_ARB_fragment_layer_viewport : enable\n");
    if (gl_info->supported[ARB_SAMPLE_SHADING])
        shader_addline(buffer, "#extension GL_ARB_sample_shading : enable\n");
    if (gl_info->supported[ARB_SHADER_TEXTURE_LOD])
        shader_addline(buffer, "#extension GL_ARB_shader_texture_lod : enable\n");

    /* Base Declarations */
    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);

    if (gl_info->supported[ARB_CONSERVATIVE_DEPTH])
    {
        if (shader->u.ps.depth_output == WINED3DSPR_DEPTHOUTGE)
            shader_addline(buffer, "layout (depth_greater) out float gl_FragDepth;\n");
        else if (shader->u.ps.depth_output == WINED3DSPR_DEPTHOUTLE)
            shader_addline(buffer, "layout (depth_less) out float gl_FragDepth;\n");
    }

    if (version->major < 3 || args->vp_mode != WINED3D_VP_MODE_SHADER)
    {
        shader_addline(buffer, "uniform struct\n{\n");
        shader_addline(buffer, "    vec4 color;\n");
        shader_addline(buffer, "    float density;\n");
        shader_addline(buffer, "    float end;\n");
        shader_addline(buffer, "    float scale;\n");
        shader_addline(buffer, "} ffp_fog;\n");

        if (legacy_syntax)
        {
            if (glsl_is_color_reg_read(shader, 0))
                shader_addline(buffer, "vec4 ffp_varying_diffuse;\n");
            if (glsl_is_color_reg_read(shader, 1))
                shader_addline(buffer, "vec4 ffp_varying_specular;\n");
            shader_addline(buffer, "vec4 ffp_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
            shader_addline(buffer, "float ffp_varying_fogcoord;\n");
        }
        else
        {
            if (glsl_is_color_reg_read(shader, 0))
                declare_in_varying(gl_info, buffer, args->flatshading, "vec4 ffp_varying_diffuse;\n");
            if (glsl_is_color_reg_read(shader, 1))
                declare_in_varying(gl_info, buffer, args->flatshading, "vec4 ffp_varying_specular;\n");
            declare_in_varying(gl_info, buffer, FALSE, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
            shader_addline(buffer, "vec4 ffp_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
            declare_in_varying(gl_info, buffer, FALSE, "float ffp_varying_fogcoord;\n");
        }
    }

    if (version->major >= 3)
    {
        unsigned int in_count = min(vec4_varyings(version->major, gl_info), shader->limits->packed_input);

        if (args->vp_mode == WINED3D_VP_MODE_SHADER && reg_maps->input_registers)
            shader_glsl_declare_shader_inputs(gl_info, buffer, in_count,
                    shader->u.ps.interpolation_mode, version->major >= 4);
        shader_addline(buffer, "vec4 %s_in[%u];\n", prefix, in_count);
    }
    if (args->forced_samples) /* WINESKIN */
        shader_glsl_generate_tir_coverage(buffer, args->forced_samples,
                min(vec4_varyings(version->major, gl_info), shader->limits->packed_input));
    if (args->depth_bias) /* WINESKIN: see shader_glsl_generate_depth_bias_write(). */
        shader_addline(buffer, "flat in vec3 wined3d_depth_bias_ps;\n");
    if (args->vp_mode == WINED3D_VP_MODE_SHADER /* WINESKIN */
            && wined3d_shader_frag_z(shader, context_gl->c.d3d_info))
        shader_addline(buffer, "in float wined3d_frag_z;\n");
    if (args->early_z) /* WINESKIN */
        shader_glsl_generate_early_z_declarations(buffer, args->early_z);

    map = reg_maps->bumpmat;
    while (map)
    {
        i = wined3d_bit_scan(&map);
        shader_addline(buffer, "uniform mat2 bumpenv_mat%u;\n", i);

        if (reg_maps->luminanceparams & (1u << i))
        {
            shader_addline(buffer, "uniform float bumpenv_lum_scale%u;\n", i);
            shader_addline(buffer, "uniform float bumpenv_lum_offset%u;\n", i);
            extra_constants_needed++;
        }

        extra_constants_needed++;
    }

    if (args->srgb_correction)
    {
        shader_addline(buffer, "const vec4 srgb_const0 = ");
        shader_glsl_append_imm_vec(buffer, &wined3d_srgb_const[0].x, 4, gl_info);
        shader_addline(buffer, ";\n");
        shader_addline(buffer, "const vec4 srgb_const1 = ");
        shader_glsl_append_imm_vec(buffer, &wined3d_srgb_const[1].x, 4, gl_info);
        shader_addline(buffer, ";\n");
    }
    if (reg_maps->vpos)
    {
        if (gl_info->supported[ARB_FRAGMENT_COORD_CONVENTIONS])
        {
            if (context_gl->c.d3d_info->wined3d_creation_flags & WINED3D_PIXEL_CENTER_INTEGER)
                shader_addline(buffer, "layout(pixel_center_integer) in vec4 gl_FragCoord;\n");
        }
        shader_addline(buffer, "vec4 vpos;\n");
    }

    if (args->alpha_test_func + 1 != WINED3D_CMP_ALWAYS)
        shader_addline(buffer, "uniform float alpha_test_ref;\n");

    if (!use_legacy_fragment_output(gl_info))
    {
        const struct wined3d_shader_signature *output_signature = &shader->output_signature;

        if (args->dual_source_blend)
            shader_addline(buffer, "vec4 ps_out[2];\n");
        else
            shader_addline(buffer, "vec4 ps_out[%u];\n", gl_info->limits.buffers);
        if (args->uav_store) /* WINESKIN */
            shader_glsl_declare_uav_store(buffer, reg_maps);
        else
        if (output_signature->element_count)
        {
            for (i = 0; i < output_signature->element_count; ++i)
            {
                const struct wined3d_shader_signature_element *output = &output_signature->elements[i];

                if (output->register_idx == ~0u)
                    continue;
                if ((unsigned int)output->component_type >= ARRAY_SIZE(component_type_info))
                {
                    FIXME("Unhandled component type %#x.\n", output->component_type);
                    continue;
                }
                if (shader_glsl_use_explicit_attrib_location(gl_info))
                {
                    if (args->dual_source_blend)
                        shader_addline(buffer, "layout(location = 0, index = %u) ", output->semantic_idx);
                    else
                        shader_addline(buffer, "layout(location = %u) ", output->semantic_idx);
                }
                /* WINESKIN: see ps_compile_args.rt_uint_unorm */
                if (component_type_info[output->component_type].data_type == WINED3D_DATA_UINT
                        && output->semantic_idx < WINED3D_MAX_RENDER_TARGETS
                        && (args->rt_uint_unorm >> (output->semantic_idx * 2)) & 3)
                    shader_addline(buffer, "out vec4 color_out%u;\n", output->semantic_idx);
                else
                shader_addline(buffer, "out %s4 color_out%u;\n",
                        component_type_info[output->component_type].glsl_vector_type, output->semantic_idx);
            }
        }
        else
        {
            uint32_t mask = reg_maps->rt_mask;

            while (mask)
            {
                i = wined3d_bit_scan(&mask);
                if (shader_glsl_use_explicit_attrib_location(gl_info))
                {
                    if (args->dual_source_blend)
                        shader_addline(buffer, "layout(location = 0, index = %u) ", i);
                    else
                        shader_addline(buffer, "layout(location = %u) ", i);
                }
                shader_addline(buffer, "out vec4 color_out%u;\n", i);
            }
        }
    }

    /* WINESKIN: the NVIDIA pixel-shader UAV fast path (nv_fastpath.c).
     * A supported store or atomic on an unordered access view is carried to the
     * assembler hook in a fragment output at a location the render targets
     * leave free, plus a per-draw uniform holding each view's GPU address. The
     * outputs and uniform are harmless where no store or atomic uses them. */
    if (gl_info->nv_fastpath && !use_legacy_fragment_output(gl_info)
            && !args->uav_store && !args->dual_source_blend
            && shader_glsl_use_explicit_attrib_location(gl_info))
    {
        bool has_fastpath_uav = false;

        /* A texture view counts where the draw's view gets a shadow
         * (ps_compile_args.nvfp_shadow_mask), which needs the translator. */
        for (i = 0; i < ARRAY_SIZE(reg_maps->uav_resource_info); ++i)
            if (reg_maps->uav_resource_info[i].type == WINED3D_SHADER_RESOURCE_BUFFER
                    || (reg_maps->nvfp_texture_uav_mask & args->nvfp_shadow_mask & ((uint64_t)1 << i)))
                has_fastpath_uav = true;

        if (has_fastpath_uav || args->nvfp_query || shader_glsl_nvfp_translate_all())
        {
            const struct wined3d_shader_signature *os = &shader->output_signature;
            uint32_t used_mask = 0;
            bool unbound_view = false; /* a buffer view that nothing keeps in the draw's submission */
            unsigned int count;
            int ops;

            if (os->element_count)
            {
                for (i = 0; i < os->element_count; ++i)
                    if (os->elements[i].register_idx != ~0u)
                        used_mask |= 1u << os->elements[i].semantic_idx;
            }
            else
            {
                used_mask = reg_maps->rt_mask;
            }

            count = min(gl_info->limits.buffers, ARRAY_SIZE(priv_ctx.nvfp_loc));
            /* A base for each view up to the highest the shader declares: the
             * bases share the stage's uniform storage with the constant buffers
             * (cb_uniforms_gl.c, wined3d_shader_cb_is_uniform()). */
            if (reg_maps->uav_mask)
                shader_addline(buffer, "uniform uvec4 nvfp_base[%u];\n", wined3d_bit_span64(reg_maps->uav_mask));
            for (i = 0; i < MAX_UNORDERED_ACCESS_VIEWS; ++i)
            {
                if (!(reg_maps->uav_mask & ((uint64_t)1 << i)) || reg_maps->uav_resource_info[i].type != WINED3D_SHADER_RESOURCE_BUFFER)
                    continue;
                if (wined3d_nvfp_anchor_slot(gl_info, reg_maps, i) != ~0u)
                    shader_addline(buffer, "layout(std140) uniform block_nvfp_anchor%u { uvec4 nvfp_anchor%u; };\n", i, i);
                else if (wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, i) == ~0u)
                    unbound_view = true;
            }
            if (reg_maps->nvfp_typed_store_mask) /* see shader_glsl_nvfp_emit_typed_store() */
                shader_addline(buffer, "uint nvfp_pack(uvec4 v, uint bits)\n{\n"
                        "    v &= (1u << bits) - 1u;\n"
                        "    return v.x | v.y << bits | (bits == 16u ? 0u : v.z << (2u * bits) | v.w << (3u * bits));\n}\n");
            for (i = 0; i < count; ++i)
            {
                if (used_mask & (1u << i))
                    continue;
                shader_addline(buffer, "layout(location = %u) out uvec4 nvfp_s%u;\n", i, i);
                priv_ctx.nvfp_loc[priv_ctx.nvfp_loc_count++] = i;
            }
            /* WINESKIN: the occlusion query's addition takes the last free
             * location (wined3d_context_gl_prepare_nvfp_query()); its counter
             * is a buffer texture the shader reads so that it is resident. */
            if (args->nvfp_query && priv_ctx.nvfp_loc_count
                    && wined3d_gl_limits_get_uav_texture_unit(&gl_info->limits, reg_maps, WINED3D_NVFP_QUERY_SLOT) != ~0u)
            {
                priv_ctx.nvfp_query = true;
                priv_ctx.nvfp_query_loc = priv_ctx.nvfp_loc[--priv_ctx.nvfp_loc_count];
                priv_ctx.nvfp_query_marker = NVFP_GLSL_MAGIC | 1u /* NVFP_ATOM_ADD */ | (priv_ctx.nvfp_query_loc << 8)
                        | (shader_glsl_nvfp_salt() << 12);
                shader_addline(buffer, "uniform uvec4 nvfp_query;\nuniform usamplerBuffer nvfp_query_counter;\n");
            }
            ops = shader_glsl_nvfp_count_ops(shader, args);
            /* At a forced sample count the splice's accesses would happen in
             * pixels without coverage too, which the shader discards only at
             * its end (shader_glsl_generate_ps_epilogue()); there the
             * translator carries them, or nothing does. The splice carries
             * buffer views only: a texture view the draw gives a shadow
             * (ps_compile_args.nvfp_shadow_mask) takes the translator, which
             * carries the buffer views' operations too. */
            priv_ctx.nvfp = !reg_maps->nvfp_flow_unsafe && ops > 0 && (unsigned int)ops <= priv_ctx.nvfp_loc_count
                    && !args->forced_samples && !unbound_view
                    && !(reg_maps->nvfp_texture_uav_mask & args->nvfp_shadow_mask);
            TRACE_(d3d_nvfp)("pixel shader %p: %d buffer write(s) for %u output(s), fast path %s.\n",
                    shader, ops, priv_ctx.nvfp_loc_count, priv_ctx.nvfp ? "on" : "off");
            /* A shader with its own depth test (ps_compile_args.early_z) has no unordered access views, and
             * stays GLSL. */
            if ((has_fastpath_uav || shader_glsl_nvfp_translate_all()) && !priv_ctx.nvfp && priv_ctx.nvfp_loc_count
                    && wined3d_glsl_nvfp_translate_enabled() && !args->early_z
                    && !priv->nvfp_suppress && (nvfp_keep = string_buffer_get(string_buffers)))
            {
                shader_glsl_nvfp_free(priv->nvfp_pending);
                if (!(priv->nvfp_pending = shader_glsl_nvfp_translate(gl_info, shader, args,
                        priv_ctx.nvfp_loc[0], priv_ctx.nvfp_query, args->vp_mode == WINED3D_VP_MODE_SHADER
                        && wined3d_shader_frag_z(shader, context_gl->c.d3d_info), nvfp_keep)))
                {
                    string_buffer_release(string_buffers, nvfp_keep);
                    nvfp_keep = NULL;
                }
                else
                {
                    uint64_t counters = priv->nvfp_pending->uses.counter_mask;
                    uint64_t shadows = priv->nvfp_pending->uses.texture_mask;

                    /* The counters' bases, up to the highest the translation reads. */
                    if (counters)
                        shader_addline(buffer, "uniform uvec4 nvfp_ctr[%u];\n", wined3d_bit_span64(counters));
                    while (counters)
                        shader_addline(buffer, "uniform usamplerBuffer nvfp_counter%u;\n", wined3d_bit_scan64(&counters));
                    while (shadows)
                        shader_addline(buffer, "uniform usamplerBuffer nvfp_shadow%u;\n", wined3d_bit_scan64(&shadows));
                }
            }
            if (priv_ctx.nvfp)
                priv_ctx.nvfp_salt = shader_glsl_nvfp_salt();
        }
    }

    if (shader->limits->constant_float + extra_constants_needed >= gl_info->limits.glsl_ps_float_constants)
        FIXME("Insufficient uniforms to run this shader.\n");

    /* WINESKIN: the qualifier comes with image load/store, as do the
     * unordered access view writes it orders the tests before. */
    if (shader->u.ps.force_early_depth_stencil && gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE])
        shader_addline(buffer, "layout(early_fragment_tests) in;\n");

    shader_addline(buffer, "void main()\n{\n");

    /* WINESKIN: see shader_glsl_nvfp_translate(). */
    if (nvfp_keep)
    {
        shader_addline(buffer, "%s", nvfp_keep->buffer);
        string_buffer_release(string_buffers, nvfp_keep);
    }

    /* WINESKIN: see shader_glsl_declare_uav_store(). */
    if (args->uav_store && reg_maps->uav_store_mode == WINED3D_UAV_STORE_PRIMITIVE_ID)
        shader_addline(buffer, "if (gl_PrimitiveID + uav_store_layer.y != uav_store_layer.x)\n    discard;\n");

    if (reg_maps->sample_mask)
        shader_addline(buffer, "float sample_mask = uintBitsToFloat(0xffffffffu);\n");

    if (reg_maps->stencil_ref)
        shader_addline(buffer, "float stencil_ref = uintBitsToFloat(0xffffffffu);\n");

    /* Direct3D applications expect integer vPos values, while OpenGL drivers
     * add approximately 0.5. This causes off-by-one problems as spotted by
     * the vPos d3d9 visual test. Unfortunately ATI cards do not add exactly
     * 0.5, but rather something like 0.49999999 or 0.50000001, which still
     * causes precision troubles when we just subtract 0.5.
     *
     * To deal with that, just floor() the position. This will eliminate the
     * fraction on all cards.
     *
     * TODO: Test how this behaves with multisampling.
     *
     * An advantage of floor is that it works even if the driver doesn't add
     * 0.5. It is somewhat questionable if 1.5, 2.5, ... are the proper values
     * to return in gl_FragCoord, even though coordinates specify the pixel
     * centers instead of the pixel corners. This code will behave correctly
     * on drivers that returns integer values. */
    if (reg_maps->vpos)
    {
        if (!gl_info->supported[ARB_FRAGMENT_COORD_CONVENTIONS]
                && (context_gl->c.d3d_info->wined3d_creation_flags & WINED3D_PIXEL_CENTER_INTEGER))
            shader_addline(buffer, "vpos = floor(gl_FragCoord);\n");
        else
            shader_addline(buffer, "vpos = gl_FragCoord;\n");
        shader_addline(buffer, "vpos.w = 1 / vpos.w;\n");
        /* WINESKIN: the depth from the clip-space depth over w, see wined3d_shader_frag_z(). */
        if (args->vp_mode == WINED3D_VP_MODE_SHADER && wined3d_shader_frag_z(shader, context_gl->c.d3d_info))
            shader_addline(buffer, "vpos.z = wined3d_frag_z * gl_FragCoord.w;\n");
    }
    /* WINESKIN: the position input has the bias too. */
    if (args->depth_bias)
    {
        shader_glsl_generate_depth_bias_write(buffer);
        if (reg_maps->vpos)
            shader_addline(buffer, "vpos.z += wined3d_depth_bias_ps.x;\n");
    }
    if (args->early_z) /* WINESKIN */
        shader_glsl_generate_early_z(buffer, args->early_z, shader->u.ps.depth_output == WINED3DSPR_DEPTHOUTGE,
                reg_maps->vpos);

    if (reg_maps->shader_version.major < 3 || args->vp_mode != WINED3D_VP_MODE_SHADER)
    {
        unsigned int i;

        if (legacy_syntax)
        {
            if (glsl_is_color_reg_read(shader, 0))
                shader_addline(buffer, "ffp_varying_diffuse = gl_Color;\n");
            if (glsl_is_color_reg_read(shader, 1))
                shader_addline(buffer, "ffp_varying_specular = gl_SecondaryColor;\n");
        }

        map = reg_maps->texcoord;
        while (map)
        {
            i = wined3d_bit_scan(&map);
            if (args->pointsprite)
                shader_addline(buffer, "ffp_texcoord[%u] = vec4(gl_PointCoord.xy, 0.0, 0.0);\n", i);
            else if (args->texcoords_initialized & (1u << i))
                shader_addline(buffer, "ffp_texcoord[%u] = %s[%u];\n", i,
                        legacy_syntax ? "gl_TexCoord" : "ffp_varying_texcoord", i);
            else
                shader_addline(buffer, "ffp_texcoord[%u] = vec4(0.0);\n", i);
            shader_addline(buffer, "vec4 T%u = ffp_texcoord[%u];\n", i, i);
        }

        if (legacy_syntax)
            shader_addline(buffer, "ffp_varying_fogcoord = gl_FogFragCoord;\n");
    }

    /* WINESKIN: see shader_glsl_generate_tir_coverage(). */
    if (args->forced_samples)
        shader_addline(buffer, "wined3d_tir_coverage();\n");

    /* Pack 3.0 inputs */
    if (reg_maps->shader_version.major >= 3)
        shader_glsl_input_pack(shader, buffer, &shader->input_signature, reg_maps, args, gl_info,
                reg_maps->shader_version.major >= 4);

    /* Base Shader Body */
    if (FAILED(shader_generate_code(shader, buffer, reg_maps, &priv_ctx, NULL, NULL)))
        return 0;

    /* In SM4+ the shader epilogue is generated by the "ret" instruction. */
    if (reg_maps->shader_version.major < 4)
        shader_glsl_generate_ps_epilogue(gl_info, buffer, shader, args, string_buffers, NULL);

    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_FRAGMENT_SHADER); /* WINESKIN */
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

static void shader_glsl_generate_vs_epilogue(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, const struct wined3d_shader *shader,
        const struct vs_compile_args *args)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const BOOL legacy_syntax = needs_legacy_glsl_syntax(gl_info);
    unsigned int i;

    /* Unpack outputs. */
    shader_addline(buffer, "setup_vs_output(vs_out);\n");

    /* The D3DRS_FOGTABLEMODE render state defines if the shader-generated fog coord is used
     * or if the fragment depth is used. If the fragment depth is used(FOGTABLEMODE != NONE),
     * the fog frag coord is thrown away. If the fog frag coord is used, but not written by
     * the shader, it is set to 0.0(fully fogged, since start = 1.0, end = 0.0).
     */
    if (reg_maps->shader_version.major < 3)
    {
        if (args->fog_src == VS_FOG_Z)
            shader_addline(buffer, "%s = gl_Position.z;\n",
                    legacy_syntax ? "gl_FogFragCoord" : "ffp_varying_fogcoord");
        else if (args->fog_src == VS_FOG_W)
            shader_addline(buffer, "%s = gl_Position.w;\n",
                    legacy_syntax ? "gl_FogFragCoord" : "ffp_varying_fogcoord");
        else if (!reg_maps->fog)
        {
            if (reg_maps->output_registers & (1u << (8 + 1)))
                shader_addline(buffer, "%s = ffp_varying_specular.w;\n",
                        legacy_syntax ? "gl_FogFragCoord" : "ffp_varying_fogcoord");
            else
                shader_addline(buffer, "%s = 0.0;\n",
                        legacy_syntax ? "gl_FogFragCoord" : "ffp_varying_fogcoord");
        }
    }

    /* We always store the clipplanes without y inversion. */
    if (args->clip_enabled)
    {
        if (legacy_syntax)
            shader_addline(buffer, "gl_ClipVertex = gl_Position;\n");
        else
            for (i = 0; i < gl_info->limits.user_clip_distances; ++i)
                shader_addline(buffer, "gl_ClipDistance[%u] = dot(gl_Position, clip_planes[%u]);\n", i, i);
    }

    if (args->point_size && !shader->reg_maps.point_size)
    {
        if (reg_maps->shader_version.major >= 4)
            shader_addline(buffer, "gl_PointSize = 1.0;\n");
        else
            shader_addline(buffer, "gl_PointSize = clamp(ffp_point.size, ffp_point.size_min, ffp_point.size_max);\n");
    }

    if (args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL && !gl_info->supported[ARB_CLIP_CONTROL])
        shader_glsl_fixup_position(buffer, FALSE, args->frag_z);
}

/* Context activation is done by the caller. */
static GLuint shader_glsl_generate_vertex_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, const struct vs_compile_args *args)
{
    struct wined3d_string_buffer_list *string_buffers = &priv->string_buffers;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    struct wined3d_string_buffer *nvfp_keep = NULL; /* WINESKIN */
    struct shader_glsl_ctx_priv priv_ctx;
    GLuint shader_id;
    unsigned int i;

    if (priv->use_vkd3d)
        return shader_glsl_generate_vkd3d_shader(context_gl, priv, shader, GL_VERTEX_SHADER);

    /* WINESKIN: see shader_glsl_nvfp_translate_vs(). */
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;

    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.cur_vs_args = args;
    priv_ctx.string_buffers = string_buffers;

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_glsl_enable_extensions(buffer, gl_info);
    if (gl_info->supported[ARB_DRAW_INSTANCED])
        shader_addline(buffer, "#extension GL_ARB_draw_instanced : enable\n");
    if (shader_glsl_use_explicit_attrib_location(gl_info))
        shader_addline(buffer, "#extension GL_ARB_explicit_attrib_location : enable\n");
    if (gl_info->supported[ARB_SHADER_VIEWPORT_LAYER_ARRAY])
        shader_addline(buffer, "#extension GL_ARB_shader_viewport_layer_array : enable\n");

    /* Base Declarations */
    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);

    /* WINESKIN: see shader_glsl_generate_r11g11b10_unpack(). */
    if (args->r11g11b10_map)
        shader_glsl_generate_r11g11b10_unpack(buffer);
    for (i = 0; i < shader->input_signature.element_count; ++i)
        /* WINESKIN: see wined3d_vs_attrib_location and shader_glsl_generate_r11g11b10_unpack(). */
        shader_glsl_declare_generic_vertex_attribute(buffer, gl_info, shader, &shader->input_signature.elements[i],
                !!(args->r11g11b10_map & (1u << shader->input_signature.elements[i].register_idx)));
        // shader_glsl_declare_generic_vertex_attribute(buffer, gl_info, &shader->input_signature.elements[i]);

    if (args->point_size && !shader->reg_maps.point_size && reg_maps->shader_version.major < 4)
    {
        shader_addline(buffer, "uniform struct\n{\n");
        shader_addline(buffer, "    float size;\n");
        shader_addline(buffer, "    float size_min;\n");
        shader_addline(buffer, "    float size_max;\n");
        shader_addline(buffer, "} ffp_point;\n");
    }

    if (!needs_legacy_glsl_syntax(gl_info))
    {
        if (args->clip_enabled)
            shader_addline(buffer, "uniform vec4 clip_planes[%u];\n", gl_info->limits.user_clip_distances);

        if (version->major < 3)
        {
            declare_out_varying(gl_info, buffer, args->flatshading, "vec4 ffp_varying_diffuse;\n");
            declare_out_varying(gl_info, buffer, args->flatshading, "vec4 ffp_varying_specular;\n");
            declare_out_varying(gl_info, buffer, FALSE, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
            declare_out_varying(gl_info, buffer, FALSE, "float ffp_varying_fogcoord;\n");
        }
    }

    if (version->major < 4)
        shader_addline(buffer, "void setup_vs_output(in vec4[%u]);\n", shader->limits->packed_output);

    if (args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL && !gl_info->supported[ARB_CLIP_CONTROL])
        shader_addline(buffer, "uniform vec4 pos_fixup;\n");

    if (reg_maps->shader_version.major >= 4)
        shader_glsl_generate_sm4_output_setup(priv, shader, args->next_shader_input_count,
                gl_info, args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL, args->interpolation_mode, args->frag_z);

    /* WINESKIN: the views' bases, counters and shadows of the NVIDIA fast path's
     * translation (shader_glsl_nvfp_translate_vs()), up to the highest view the
     * shader declares, or the translation reads, as for a pixel shader. */
    if (gl_info->nv_fastpath && reg_maps->uav_mask && wined3d_glsl_nvfp_translate_enabled()
            && !priv->nvfp_suppress && (nvfp_keep = string_buffer_get(string_buffers)))
    {
        if (!(priv->nvfp_pending = shader_glsl_nvfp_translate_vs(gl_info, shader, args, nvfp_keep)))
        {
            string_buffer_release(string_buffers, nvfp_keep);
            nvfp_keep = NULL;
        }
        else
        {
            uint64_t counters = priv->nvfp_pending->uses.counter_mask;
            uint64_t shadows = priv->nvfp_pending->uses.texture_mask;

            shader_addline(buffer, "uniform uvec4 vs_nvfp_base[%u];\n", wined3d_bit_span64(reg_maps->uav_mask));
            if (counters)
                shader_addline(buffer, "uniform uvec4 vs_nvfp_ctr[%u];\n", wined3d_bit_span64(counters));
            while (counters)
                shader_addline(buffer, "uniform usamplerBuffer vs_nvfp_counter%u;\n", wined3d_bit_scan64(&counters));
            while (shadows)
                shader_addline(buffer, "uniform usamplerBuffer vs_nvfp_shadow%u;\n", wined3d_bit_scan64(&shadows));
        }
    }

    shader_addline(buffer, "void main()\n{\n");

    /* WINESKIN: see shader_glsl_nvfp_translate_vs(). */
    if (nvfp_keep)
    {
        shader_addline(buffer, "%s", nvfp_keep->buffer);
        string_buffer_release(string_buffers, nvfp_keep);
    }

    if (reg_maps->input_rel_addressing)
    {
        unsigned int highest_input_register = wined3d_log2i(reg_maps->input_registers);
        shader_addline(buffer, "vec4 vs_in[%u];\n", highest_input_register + 1);
        for (i = 0; i < shader->input_signature.element_count; ++i)
        {
            const struct wined3d_shader_signature_element *e = &shader->input_signature.elements[i];
            shader_addline(buffer, "vs_in[%u] = vs_in%u;\n", e->register_idx, e->register_idx);
        }
    }

    if (FAILED(shader_generate_code(shader, buffer, reg_maps, &priv_ctx, NULL, NULL)))
        return 0;

    /* In SM4+ the shader epilogue is generated by the "ret" instruction. */
    if (reg_maps->shader_version.major < 4)
        shader_glsl_generate_vs_epilogue(gl_info, buffer, shader, args);

    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_VERTEX_SHADER); /* WINESKIN */
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

/* WINESKIN: the registers (below 32) a signature has elements in, for WINED3D_QUIRK_NO_TESS_IO_BLOCKS. */
static uint32_t shader_glsl_signature_registers(const struct wined3d_shader_signature *signature)
{
    uint32_t mask = 0;
    unsigned int i;

    for (i = 0; i < signature->element_count; ++i)
    {
        if (!signature->elements[i].stream_idx && signature->elements[i].register_idx < 32)
            mask |= 1u << signature->elements[i].register_idx;
    }
    return mask;
}

/* WINESKIN: setup_hs_output()'s body with WINED3D_QUIRK_NO_TESS_IO_BLOCKS (see shader_glsl_generate_hull_shader()). */
static void shader_glsl_setup_hs_ds_output(struct wined3d_string_buffer *buffer, const struct wined3d_shader *shader)
{
    const struct wined3d_shader_signature *output_signature = &shader->output_signature;
    unsigned int count = min(shader->limits->packed_output, 32);
    uint32_t written = 0;
    char reg_mask[6];
    unsigned int i;

    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *output = &output_signature->elements[i];

        if (!(shader->reg_maps.output_registers & (1u << output->register_idx)))
            continue;
        if (output->stream_idx || output->register_idx >= count)
            continue;
        written |= 1u << output->register_idx;
        shader_glsl_write_mask_to_str(output->mask, reg_mask);
        shader_addline(buffer, "hs_ds_reg%u[gl_InvocationID]%s = outputs[%u]%s;\n",
                output->register_idx, reg_mask, output->register_idx, reg_mask);
    }
    for (i = 0; i < count; ++i)
    {
        if ((shader_glsl_signature_registers(output_signature) & (1u << i)) && !(written & (1u << i)))
            shader_addline(buffer, "hs_ds_reg%u[gl_InvocationID] = vec4(0.0);\n", i);
    }
}

static void shader_glsl_generate_default_control_point_phase(const struct wined3d_shader *shader,
        struct wined3d_string_buffer *buffer, const struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_gl_info *gl_info)
{
    const struct wined3d_shader_signature *output_signature = &shader->output_signature;
    BOOL no_blocks = !!(gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS); /* WINESKIN */
    uint32_t written = 0; /* WINESKIN */
    char reg_mask[6];
    unsigned int i;

    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *output = &output_signature->elements[i];

        shader_glsl_write_mask_to_str(output->mask, reg_mask);
        if (no_blocks) /* WINESKIN: see shader_glsl_generate_hull_shader() */
        {
            if (output->register_idx >= shader->limits->packed_output)
                continue;
            written |= 1u << output->register_idx;
            shader_addline(buffer, "hs_ds_reg%u[gl_InvocationID]%s = shader_in[gl_InvocationID].reg[%u]%s;\n",
                    output->register_idx, reg_mask, output->register_idx, reg_mask);
            continue;
        }
        shader_addline(buffer, "shader_out[gl_InvocationID].reg[%u]%s = shader_in[gl_InvocationID].reg[%u]%s;\n",
                output->register_idx, reg_mask, output->register_idx, reg_mask);
    }
    if (no_blocks)
    {
        for (i = 0; i < min(shader->limits->packed_output, 32); ++i)
            if ((shader_glsl_signature_registers(output_signature) & (1u << i)) && !(written & (1u << i)))
                shader_addline(buffer, "hs_ds_reg%u[gl_InvocationID] = vec4(0.0);\n", i);
    }
}

static HRESULT shader_glsl_generate_shader_phase(const struct wined3d_shader *shader,
        struct wined3d_string_buffer *buffer, const struct wined3d_shader_reg_maps *reg_maps,
        struct shader_glsl_ctx_priv *priv_ctx, const struct wined3d_shader_phase *phase,
        const char *phase_name, unsigned phase_idx)
{
    unsigned int i;
    HRESULT hr;

    shader_addline(buffer, "void hs_%s_phase%u(%s)\n{\n",
            phase_name, phase_idx, phase->instance_count ? "int phase_instance_id" : "");
    for (i = 0; i < phase->temporary_count; ++i)
        shader_addline(buffer, "vec4 R%u;\n", i);
    hr = shader_generate_code(shader, buffer, reg_maps, priv_ctx, phase->start, phase->end);
    shader_addline(buffer, "}\n");
    return hr;
}

static void shader_glsl_generate_shader_phase_invocation(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_phase *phase, const char *phase_name, unsigned int phase_idx)
{
    if (phase->instance_count)
    {
        shader_addline(buffer, "for (int i = 0; i < %u; ++i)\n{\n", phase->instance_count);
        shader_addline(buffer, "hs_%s_phase%u(i);\n", phase_name, phase_idx);
        shader_addline(buffer, "}\n");
    }
    else
    {
        shader_addline(buffer, "hs_%s_phase%u();\n", phase_name, phase_idx);
    }
}

static GLuint shader_glsl_generate_hull_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, uint64_t nvfp_shadow_mask,
        uint32_t minmax_mask)
{
    struct wined3d_string_buffer_list *string_buffers = &priv->string_buffers;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    struct wined3d_string_buffer *nvfp_keep = NULL, *nvfp_branch = NULL; /* WINESKIN */
    const struct wined3d_hull_shader *hs = &shader->u.hs;
    const struct wined3d_shader_phase *phase;
    struct shader_glsl_ctx_priv priv_ctx;
    GLuint shader_id;
    unsigned int i;

    if (priv->use_vkd3d)
        return shader_glsl_generate_vkd3d_shader(context_gl, priv, shader, GL_TESS_CONTROL_SHADER);

    /* WINESKIN: see shader_glsl_nvfp_translate_hs(). */
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;

    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.string_buffers = string_buffers;
    priv_ctx.hs_minmax_mask = minmax_mask; /* WINESKIN */

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_glsl_enable_extensions(buffer, gl_info);
    shader_addline(buffer, "#extension GL_ARB_tessellation_shader : enable\n");

    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);

    shader_addline(buffer, "layout(vertices = %u) out;\n", hs->output_vertex_count);

    shader_addline(buffer, "in shader_in_out { vec4 reg[%u]; } shader_in[];\n", shader->limits->packed_input);
    /* WINESKIN: with WINED3D_QUIRK_NO_TESS_IO_BLOCKS the linker refuses an input register the vertex shader
     * doesn't write, and a computed register index reads all of them: hs_in_reg() reads the input
     * signature's registers by a computed index, each with a constant one. */
    if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS)
    {
        uint32_t registers = shader_glsl_signature_registers(&shader->input_signature);

        shader_addline(buffer, "vec4 hs_in_reg(int v, int r)\n{\nswitch (r)\n{\ndefault: break;\n");
        for (i = 0; i < min(shader->limits->packed_input, 32); ++i)
            if (registers & (1u << i))
                shader_addline(buffer, "case %u: return shader_in[v].reg[%u];\n", i, i);
        shader_addline(buffer, "}\nreturn vec4(0.0);\n}\n");
    }
    /* WINESKIN: with WINED3D_QUIRK_NO_TESS_IO_BLOCKS the control points go to the domain shader in one plain
       array per register, hs_ds_reg<n>[], for the registers of the output signature, each written (zero for
       an element no phase writes): the linker refuses an input the stage before it doesn't write. Only
       those: all 32 and gl_Position are more than the stage's 128 output components, which macOS runs as
       a draw emulated on the CPU, minutes for a large shader. hs_ds_out_reg() reads a control point's
       register by a computed index. */
    if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS)
    {
        uint32_t registers = shader_glsl_signature_registers(&shader->output_signature);
        unsigned int count = min(shader->limits->packed_output, 32);

        for (i = 0; i < count; ++i)
            if (registers & (1u << i))
                shader_addline(buffer, "out vec4 hs_ds_reg%u[];\n", i);
        shader_addline(buffer, "vec4 hs_ds_out_reg(int v, int r)\n{\nswitch (r)\n{\ndefault: break;\n");
        for (i = 0; i < count; ++i)
            if (registers & (1u << i))
                shader_addline(buffer, "case %u: return hs_ds_reg%u[v];\n", i, i);
        shader_addline(buffer, "}\nreturn vec4(0.0);\n}\n");
    }
    else
    shader_addline(buffer, "out shader_in_out { vec4 reg[%u]; } shader_out[];\n", shader->limits->packed_output);

    shader_glsl_generate_patch_constant_setup(buffer, &shader->patch_constant_signature, FALSE);

    /* WINESKIN: an output written at a computed index (o[r0.x + 1] in a fork phase) goes through hs_dyn and
     * hs_out_set(), which stores it with a constant index: with macOS's NVIDIA driver, a store into hs_out[]
     * at a computed index loses stores of other phases into it (~/WineskinTests/d3d12/probes/sm5-tess.c,
     * hull shader 2). */
    if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS)
    {
        shader_addline(buffer, "vec4 hs_dyn;\n");
        shader_addline(buffer, "void hs_out_set(int i, vec4 v, int mask)\n{\n"
                "bvec4 m = notEqual(ivec4(mask) & ivec4(1, 2, 4, 8), ivec4(0));\nswitch (i)\n{\n");
        for (i = 0; i < shader->limits->packed_output; ++i)
            shader_addline(buffer, "case %u: hs_out[%u] = mix(hs_out[%u], v, m); break;\n", i, i, i);
        shader_addline(buffer, "default: break;\n}\n}\n");
    }

    /* WINESKIN: the views' bases and counters of the NVIDIA fast path's
     * translation (shader_glsl_nvfp_translate_hs()), as for a vertex shader. A variant that computes a
     * minimum or maximum filter is the GLSL's alone (shader_glsl_generate_minmax_functions()). */
    if (gl_info->nv_fastpath && reg_maps->uav_mask && wined3d_glsl_nvfp_translate_enabled() && !minmax_mask
            && !priv->nvfp_suppress && (nvfp_keep = string_buffer_get(string_buffers))
            && (nvfp_branch = string_buffer_get(string_buffers)))
    {
        if (!(priv->nvfp_pending = shader_glsl_nvfp_translate_hs(gl_info, shader, nvfp_shadow_mask,
                nvfp_keep, nvfp_branch)))
        {
            string_buffer_release(string_buffers, nvfp_keep);
            string_buffer_release(string_buffers, nvfp_branch);
            nvfp_keep = nvfp_branch = NULL;
        }
        else
        {
            uint64_t counters = priv->nvfp_pending->uses.counter_mask;
            uint64_t shadows = priv->nvfp_pending->uses.texture_mask;

            shader_addline(buffer, "uniform uvec4 hs_nvfp_base[%u];\n", wined3d_bit_span64(reg_maps->uav_mask));
            if (counters)
                shader_addline(buffer, "uniform uvec4 hs_nvfp_ctr[%u];\n", wined3d_bit_span64(counters));
            while (counters)
                shader_addline(buffer, "uniform usamplerBuffer hs_nvfp_counter%u;\n", wined3d_bit_scan64(&counters));
            while (shadows) /* WINESKIN */
                shader_addline(buffer, "uniform usamplerBuffer hs_nvfp_shadow%u;\n", wined3d_bit_scan64(&shadows));
        }
    }
    else if (nvfp_keep)
    {
        string_buffer_release(string_buffers, nvfp_keep);
        nvfp_keep = NULL;
    }

    if (hs->phases.control_point)
    {
        shader_addline(buffer, "void setup_hs_output(in vec4 outputs[%u])\n{\n",
                shader->limits->packed_output);
        if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS) /* WINESKIN */
            shader_glsl_setup_hs_ds_output(buffer, shader);
        else
        shader_glsl_setup_sm4_shader_output(priv, shader->limits->packed_output, &shader->output_signature,
                &shader->reg_maps, "shader_out[gl_InvocationID]", FALSE);
        shader_addline(buffer, "}\n");
    }

    shader_addline(buffer, "void hs_control_point_phase()\n{\n");
    if ((phase = hs->phases.control_point))
    {
        for (i = 0; i < phase->temporary_count; ++i)
            shader_addline(buffer, "vec4 R%u;\n", i);
        if (FAILED(shader_generate_code(shader, buffer, reg_maps, &priv_ctx, phase->start, phase->end)))
            return 0;
        shader_addline(buffer, "setup_hs_output(hs_out);\n");
    }
    else
    {
        shader_glsl_generate_default_control_point_phase(shader, buffer, reg_maps, gl_info);
    }
    shader_addline(buffer, "}\n");

    for (i = 0; i < hs->phases.fork_count; ++i)
    {
        if (FAILED(shader_glsl_generate_shader_phase(shader, buffer, reg_maps, &priv_ctx,
                &hs->phases.fork[i], "fork", i)))
            return 0;
    }

    for (i = 0; i < hs->phases.join_count; ++i)
    {
        if (FAILED(shader_glsl_generate_shader_phase(shader, buffer, reg_maps, &priv_ctx,
                &hs->phases.join[i], "join", i)))
            return 0;
    }

    shader_addline(buffer, "void main()\n{\n");
    /* WINESKIN: see shader_glsl_nvfp_translate_hs(). */
    if (nvfp_keep)
    {
        shader_addline(buffer, "%s", nvfp_keep->buffer);
        string_buffer_release(string_buffers, nvfp_keep);
    }
    shader_addline(buffer, "hs_control_point_phase();\n");
    if (reg_maps->vocp)
        shader_addline(buffer, "barrier();\n");
    for (i = 0; i < hs->phases.fork_count; ++i)
        shader_glsl_generate_shader_phase_invocation(buffer, &hs->phases.fork[i], "fork", i);
    for (i = 0; i < hs->phases.join_count; ++i)
        shader_glsl_generate_shader_phase_invocation(buffer, &hs->phases.join[i], "join", i);
    shader_addline(buffer, "setup_patch_constant_output();\n");
    if (nvfp_branch) /* WINESKIN */
    {
        shader_addline(buffer, "%s", nvfp_branch->buffer);
        string_buffer_release(string_buffers, nvfp_branch);
    }
    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_TESS_CONTROL_SHADER); /* WINESKIN */
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

static void shader_glsl_generate_ds_epilogue(const struct wined3d_gl_info *gl_info,
        struct wined3d_string_buffer *buffer, const struct wined3d_shader *shader,
        const struct ds_compile_args *args)
{
    shader_addline(buffer, "setup_ds_output(ds_out);\n");

    if (args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL && !gl_info->supported[ARB_CLIP_CONTROL])
        shader_glsl_fixup_position(buffer, FALSE, args->frag_z);
}

static GLuint shader_glsl_generate_domain_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, const struct ds_compile_args *args)
{
    struct wined3d_string_buffer_list *string_buffers = &priv->string_buffers;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    struct wined3d_string_buffer *nvfp_keep = NULL; /* WINESKIN */
    struct shader_glsl_ctx_priv priv_ctx;
    unsigned int i; /* WINESKIN */
    GLuint shader_id;

    if (priv->use_vkd3d)
        return shader_glsl_generate_vkd3d_shader(context_gl, priv, shader, GL_TESS_EVALUATION_SHADER);

    /* WINESKIN: see shader_glsl_nvfp_translate_ds(). */
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;

    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.cur_ds_args = args;
    priv_ctx.string_buffers = string_buffers;

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_glsl_enable_extensions(buffer, gl_info);
    shader_addline(buffer, "#extension GL_ARB_tessellation_shader : enable\n");

    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);

    shader_addline(buffer, "layout(");
    switch (shader->u.ds.tessellator_domain)
    {
        case WINED3D_TESSELLATOR_DOMAIN_LINE:
            shader_addline(buffer, "isolines");
            break;
        case WINED3D_TESSELLATOR_DOMAIN_QUAD:
            shader_addline(buffer, "quads");
            break;
        case WINED3D_TESSELLATOR_DOMAIN_TRIANGLE:
            shader_addline(buffer, "triangles");
            break;
    }
    switch (args->tessellator_output_primitive)
    {
        case WINED3D_TESSELLATOR_OUTPUT_TRIANGLE_CW:
            shader_addline(buffer, ", ccw");
            break;
        case WINED3D_TESSELLATOR_OUTPUT_TRIANGLE_CCW:
            shader_addline(buffer, ", cw");
            break;
        case WINED3D_TESSELLATOR_OUTPUT_POINT:
            shader_addline(buffer, ", point_mode");
            break;
        case WINED3D_TESSELLATOR_OUTPUT_LINE:
            break;
    }
    switch (args->tessellator_partitioning)
    {
        case WINED3D_TESSELLATOR_PARTITIONING_FRACTIONAL_ODD:
            shader_addline(buffer, ", fractional_odd_spacing");
            break;
        case WINED3D_TESSELLATOR_PARTITIONING_FRACTIONAL_EVEN:
            shader_addline(buffer, ", fractional_even_spacing");
            break;
        case WINED3D_TESSELLATOR_PARTITIONING_INTEGER:
        case WINED3D_TESSELLATOR_PARTITIONING_POW2:
            shader_addline(buffer, ", equal_spacing");
            break;
    }
    shader_addline(buffer, ") in;\n");

    /* WINESKIN: see shader_glsl_generate_hull_shader(); the input signature's registers, which the domain
       shader's code reads as hs_ds_reg<n>[v], and hs_ds_in_reg() for a computed register index. */
    if (gl_info->quirks & WINED3D_QUIRK_NO_TESS_IO_BLOCKS)
    {
        uint32_t registers = shader_glsl_signature_registers(&shader->input_signature);

        for (i = 0; i < min(shader->limits->packed_input, 32); ++i)
            if (registers & (1u << i))
                shader_addline(buffer, "in vec4 hs_ds_reg%u[];\n", i);
        shader_addline(buffer, "vec4 hs_ds_in_reg(int v, int r)\n{\nswitch (r)\n{\ndefault: break;\n");
        for (i = 0; i < min(shader->limits->packed_input, 32); ++i)
            if (registers & (1u << i))
                shader_addline(buffer, "case %u: return hs_ds_reg%u[v];\n", i, i);
        shader_addline(buffer, "}\nreturn vec4(0.0);\n}\n");
    }
    else
    shader_addline(buffer, "in shader_in_out { vec4 reg[%u]; } shader_in[];\n", shader->limits->packed_input);

    if (args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL && !gl_info->supported[ARB_CLIP_CONTROL])
        shader_addline(buffer, "uniform vec4 pos_fixup;\n");

    shader_glsl_generate_sm4_output_setup(priv, shader, args->output_count, gl_info,
            args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL, args->interpolation_mode, args->frag_z);
    shader_glsl_generate_patch_constant_setup(buffer, &shader->patch_constant_signature, TRUE);

    /* WINESKIN: the views' bases and counters of the NVIDIA fast path's
     * translation (shader_glsl_nvfp_translate_ds()), as for a vertex shader. */
    if (gl_info->nv_fastpath && reg_maps->uav_mask && wined3d_glsl_nvfp_translate_enabled()
            && !priv->nvfp_suppress && (nvfp_keep = string_buffer_get(string_buffers)))
    {
        if (!(priv->nvfp_pending = shader_glsl_nvfp_translate_ds(gl_info, shader, args, nvfp_keep)))
        {
            string_buffer_release(string_buffers, nvfp_keep);
            nvfp_keep = NULL;
        }
        else
        {
            uint64_t counters = priv->nvfp_pending->uses.counter_mask;
            uint64_t shadows = priv->nvfp_pending->uses.texture_mask;

            shader_addline(buffer, "uniform uvec4 ds_nvfp_base[%u];\n", wined3d_bit_span64(reg_maps->uav_mask));
            if (counters)
                shader_addline(buffer, "uniform uvec4 ds_nvfp_ctr[%u];\n", wined3d_bit_span64(counters));
            while (counters)
                shader_addline(buffer, "uniform usamplerBuffer ds_nvfp_counter%u;\n", wined3d_bit_scan64(&counters));
            while (shadows) /* WINESKIN */
                shader_addline(buffer, "uniform usamplerBuffer ds_nvfp_shadow%u;\n", wined3d_bit_scan64(&shadows));
        }
    }

    shader_addline(buffer, "void main()\n{\n");
    /* WINESKIN: see shader_glsl_nvfp_translate_ds(). */
    if (nvfp_keep)
    {
        shader_addline(buffer, "%s", nvfp_keep->buffer);
        string_buffer_release(string_buffers, nvfp_keep);
    }
    shader_addline(buffer, "setup_patch_constant_input();\n");

    if (FAILED(shader_generate_code(shader, buffer, reg_maps, &priv_ctx, NULL, NULL)))
        return 0;

    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_TESS_EVALUATION_SHADER); /* WINESKIN */
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

/* WINESKIN: the depth bias of a draw whose geometry shader clamps it
 * (wined3d_state_clamps_depth_bias()). wined3d_depth_bias_of(c0, c1, c2, vp,
 * triangle) returns the bias of the triangle of Direct3D clip-space positions
 * c0 to c2 in viewport vp, and the viewport's depth range, which the pixel
 * shader clamps the biased depth to as Direct3D's output merger does
 * (shader_glsl_generate_depth_bias_write()); a line or point has no bias. The
 * bias is Direct3D's, in window space: DepthBias times the depth buffer's unit,
 * which for a floating point format is 2 to the power of the exponent of the
 * triangle's largest absolute depth minus 23, plus SlopeScaledDepthBias times
 * the larger of the depth's slopes in x and y, from the plane through the
 * triangle in clip space, then clamped. A vertex at or behind the eye, and
 * with depth clip a vertex beyond the depth range, counts as the depth range's
 * largest absolute depth. wined3d_depth_bias[0] holds the rasterizer state's
 * DepthBias, SlopeScaledDepthBias and DepthBiasClamp, and the unit of a UNORM
 * depth buffer (zero without a depth buffer); wined3d_depth_bias[1].x is one
 * for a floating point depth buffer, .y one with depth clip.
 * wined3d_depth_bias_vp holds each viewport's half width and height and its
 * depth range (shader_glsl_load_depth_bias()). */
static void shader_glsl_generate_depth_bias_function(struct wined3d_string_buffer *buffer)
{
    shader_addline(buffer, "uniform vec4 wined3d_depth_bias[2];\n");
    shader_addline(buffer, "uniform vec4 wined3d_depth_bias_vp[%u];\n", WINED3D_MAX_VIEWPORTS);
    shader_addline(buffer, "flat out vec3 wined3d_depth_bias_ps;\n");
    shader_addline(buffer, "vec3 wined3d_depth_bias_value;\n");
    shader_addline(buffer,
            "vec3 wined3d_depth_bias_of(vec4 c0, vec4 c1, vec4 c2, int vp_idx, bool triangle)\n"
            "{\n"
            "    vec4 vp = wined3d_depth_bias_vp[clamp(vp_idx, 0, %u)];\n"
            "    vec3 x = vec3(c0.x, c1.x, c2.x), y = vec3(c0.y, c1.y, c2.y);\n"
            "    vec3 z = vec3(c0.z, c1.z, c2.z), w = vec3(c0.w, c1.w, c2.w);\n"
            "    float range = vp.w - vp.z, lo = min(vp.z, vp.w), hi = max(vp.z, vp.w);\n"
            "    float bound = max(abs(lo), abs(hi)), r = wined3d_depth_bias[0].w, zmax = 0.0, bias, det;\n"
            "    int i;\n"
            "    if (!triangle)\n"
            "        return vec3(0.0, lo, hi);\n"
            "    if (wined3d_depth_bias[1].x != 0.0)\n"
            "    {\n"
            "        for (i = 0; i < 3; ++i)\n"
            "            zmax = max(zmax, w[i] > 0.0 ? abs(vp.z + range * z[i] / w[i]) : bound);\n"
            "        if (wined3d_depth_bias[1].y != 0.0)\n"
            "            zmax = min(zmax, bound);\n"
            "        i = (floatBitsToInt(zmax) >> 23) & 0xff;\n"
            "        r = i > 23 ? intBitsToFloat((i - 23) << 23) : 0.0;\n"
            "    }\n"
            "    bias = wined3d_depth_bias[0].x * r;\n"
            "    det = dot(x, cross(y, w));\n"
            "    if (wined3d_depth_bias[0].y != 0.0 && det != 0.0)\n"
            "        bias += wined3d_depth_bias[0].y * max(abs(dot(z, cross(y, w)) / vp.x),\n"
            "                abs(dot(z, cross(w, x)) / vp.y)) * abs(range / det);\n"
            "    if (wined3d_depth_bias[0].z > 0.0)\n"
            "        bias = min(bias, wined3d_depth_bias[0].z);\n"
            "    else\n"
            "        bias = max(bias, wined3d_depth_bias[0].z);\n"
            "    return vec3(bias, lo, hi);\n"
            "}\n", WINED3D_MAX_VIEWPORTS - 1);
}

/* WINESKIN: the depth bias of the primitive a geometry shader without a
 * function passes, of input vertices "vertices" (shader_glsl_generate_depth_bias_function()). */
static void shader_glsl_generate_depth_bias_value(struct wined3d_string_buffer *buffer,
        const struct wined3d_shader *shader, const unsigned int *vertices, unsigned int count)
{
    unsigned int i, pos_reg = ~0u, vp_reg = ~0u;

    for (i = 0; i < shader->output_signature.element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &shader->output_signature.elements[i];

        if (e->stream_idx || e->register_idx >= shader->limits->packed_input || e->semantic_idx)
            continue;
        if (e->sysval_semantic == WINED3D_SV_POSITION)
            pos_reg = e->register_idx;
        else if (e->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX)
            vp_reg = e->register_idx;
    }
    shader_addline(buffer, "wined3d_depth_bias_value = wined3d_depth_bias_of(");
    if (count == 3 && pos_reg != ~0u)
        shader_addline(buffer, "shader_in[%u].reg[%u], shader_in[%u].reg[%u], shader_in[%u].reg[%u], ",
                vertices[0], pos_reg, vertices[1], pos_reg, vertices[2], pos_reg);
    else
        shader_addline(buffer, "vec4(0.0), vec4(0.0), vec4(0.0), ");
    if (vp_reg != ~0u)
        shader_addline(buffer, "floatBitsToInt(shader_in[%u].reg[%u].x), ", vertices[0], vp_reg);
    else
        shader_addline(buffer, "0, ");
    shader_addline(buffer, "%s);\n", count == 3 && pos_reg != ~0u ? "true" : "false");
}

/* WINESKIN: the functions an application's geometry shader emits its
 * triangles with while it clamps the depth bias
 * (wined3d_state_clamps_depth_bias()). The vertices of the strip are in db_v0
 * to db_v2, and each triangle is emitted as a strip of its own, with the
 * triangle's bias (shader_glsl_generate_depth_bias_function()), its first
 * vertex first, which keeps its provoking vertex, and its orientation; the
 * odd triangles of a strip have the opposite order. */
static void shader_glsl_generate_depth_bias_triangles(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader, const struct gs_compile_args *args)
{
    unsigned int i, reg_count = shader->limits->packed_output, pos_reg = ~0u, vp_reg = ~0u;

    for (i = 0; i < shader->output_signature.element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &shader->output_signature.elements[i];

        if (e->stream_idx || e->register_idx >= reg_count || e->semantic_idx)
            continue;
        if (e->sysval_semantic == WINED3D_SV_POSITION)
            pos_reg = e->register_idx;
        else if (e->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX)
            vp_reg = e->register_idx;
    }

    shader_glsl_generate_depth_bias_function(buffer);
    shader_addline(buffer, "vec4 db_v0[%u], db_v1[%u], db_v2[%u];\nint db_count;\n", reg_count, reg_count, reg_count);
    shader_addline(buffer, "void db_emit(vec4 v[%u])\n{\n", reg_count);
    shader_addline(buffer, "setup_gs_output(v);\n");
    if (!gl_info->supported[ARB_CLIP_CONTROL])
        shader_glsl_fixup_position(buffer, shader->reg_maps.viewport_array, args->frag_z);
    shader_addline(buffer, "wined3d_depth_bias_ps = wined3d_depth_bias_value;\n");
    /* A layer pass (gs_compile_args.layer_pass) emits the vertices that go to
     * the layer it attaches, as shader_glsl_emit() does. */
    if (args->layer_pass && shader->reg_maps.render_target_array)
        shader_addline(buffer, "if (wined3d_layer_value == wined3d_layer_pass)\n    EmitVertex();\n}\n");
    else
        shader_addline(buffer, "EmitVertex();\n}\n");

    shader_addline(buffer, "void db_triangle(bool odd)\n{\n");
    if (shader_glsl_gs_has_cull(gl_info, shader))
    {
        shader_addline(buffer, "if ");
        shader_glsl_append_culled(buffer, shader, reg_count, "db_v0", "db_v1", "db_v2");
        shader_addline(buffer, "\n    return;\n");
    }
    shader_addline(buffer, "wined3d_depth_bias_value = wined3d_depth_bias_of(");
    if (pos_reg != ~0u)
        shader_addline(buffer, "db_v0[%u], db_v1[%u], db_v2[%u], ", pos_reg, pos_reg, pos_reg);
    else
        shader_addline(buffer, "vec4(0.0), vec4(0.0), vec4(0.0), ");
    if (vp_reg != ~0u)
        shader_addline(buffer, "floatBitsToInt(db_v0[%u].x), ", vp_reg);
    else
        shader_addline(buffer, "0, ");
    shader_addline(buffer, "%s);\n", pos_reg != ~0u ? "true" : "false");
    shader_addline(buffer,
            "db_emit(db_v0);\n"
            "if (odd)\n"
            "{\n"
            "    db_emit(db_v2);\n"
            "    db_emit(db_v1);\n"
            "}\n"
            "else\n"
            "{\n"
            "    db_emit(db_v1);\n"
            "    db_emit(db_v2);\n"
            "}\n"
            "EndPrimitive();\n"
            "}\n");
}

/* WINESKIN: the functions an application's geometry shader that culls
 * (shader_glsl_gs_has_cull()) emits its primitives with, where those of a
 * forced sample count or a clamped depth bias don't drop them. The vertices of
 * the strip are in cull_v0 to cull_v2; a culled primitive ends the strip OpenGL
 * gets, and the next one that is drawn starts another. The odd triangles of a
 * strip have the opposite orientation: a strip that starts with one gets its
 * first vertex twice, which keeps its orientation and provoking vertex and
 * those of the triangles after it. */
static void shader_glsl_generate_cull_functions(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct wined3d_shader *shader, const struct gs_compile_args *args)
{
    unsigned int reg_count = shader->limits->packed_output, vertices;

    switch (shader->u.gs.output_type)
    {
        case WINED3D_PT_POINTLIST:
            vertices = 1;
            break;
        case WINED3D_PT_LINELIST:
        case WINED3D_PT_LINESTRIP:
            vertices = 2;
            break;
        default:
            vertices = 3;
            break;
    }

    shader_addline(buffer, "vec4 cull_v0[%u], cull_v1[%u], cull_v2[%u];\nint cull_count;\nbool cull_open;\n",
            reg_count, reg_count, reg_count);
    shader_addline(buffer, "void cull_emit(vec4 v[%u])\n{\n", reg_count);
    shader_addline(buffer, "setup_gs_output(v);\n");
    if (!gl_info->supported[ARB_CLIP_CONTROL])
        shader_glsl_fixup_position(buffer, shader->reg_maps.viewport_array, args->frag_z);
    /* A layer pass (gs_compile_args.layer_pass) emits the vertices that go to
     * the layer it attaches, as shader_glsl_emit() does. */
    if (args->layer_pass && shader->reg_maps.render_target_array)
        shader_addline(buffer, "if (wined3d_layer_value == wined3d_layer_pass)\n    EmitVertex();\n}\n");
    else
        shader_addline(buffer, "EmitVertex();\n}\n");

    shader_addline(buffer, "void cull_cut()\n{\n"
            "if (cull_open)\n    EndPrimitive();\n"
            "cull_open = false;\ncull_count = 0;\n}\n");

    shader_addline(buffer, "void cull_vertex()\n{\n");
    shader_addline(buffer, "cull_v0 = cull_v1;\ncull_v1 = cull_v2;\ncull_v2 = gs_out;\n");
    shader_addline(buffer, "if (++cull_count < %u)\n    return;\n", vertices);
    shader_addline(buffer, "if ");
    shader_glsl_append_culled(buffer, shader, reg_count,
            vertices == 3 ? "cull_v0" : "cull_v2", vertices > 1 ? "cull_v1" : "cull_v2", "cull_v2");
    shader_addline(buffer, "\n{\n"
            "    if (cull_open)\n        EndPrimitive();\n"
            "    cull_open = false;\n    return;\n}\n");
    if (vertices == 3)
        shader_addline(buffer, "if (!cull_open)\n{\n"
                "    if ((cull_count & 1) == 0)\n        cull_emit(cull_v0);\n"
                "    cull_emit(cull_v0);\n    cull_emit(cull_v1);\n}\n");
    else if (vertices == 2)
        shader_addline(buffer, "if (!cull_open)\n    cull_emit(cull_v1);\n");
    shader_addline(buffer, "cull_emit(cull_v2);\ncull_open = true;\n}\n");
}

/* WINESKIN: target-independent rasterization (wined3d_state_forced_samples()):
 * the functions a geometry shader rasterizing at a forced sample count emits
 * its primitives with, for the output registers of "shader" (a geometry
 * shader, or the shader before a geometry shader without a function). The
 * vertices are in tir_v0 to tir_v2. Each triangle is snapped to 16.8 fixed
 * point in Direct3D's window space, oriented so that its inside is on the
 * positive side of its edges, and passed flat to the pixel shader
 * (shader_glsl_generate_tir_coverage()). It is emitted grown so that every
 * pixel whose square it touches has its centre covered: each edge moves out
 * by half the pixel's extent along its normal, and a vertex whose mitre would
 * be long is bevelled. The vertices of the grown polygon are affine
 * combinations of the triangle's own in clip space, so every attribute
 * interpolates on the triangle's plane. A point is the pixel-sized square of
 * the Direct3D rules; a line, or a triangle with a vertex at or behind the
 * eye, passes as it is and covers every sample. Returns false for a shader
 * without a position. */
static bool shader_glsl_generate_tir_gs_functions(struct shader_glsl_priv *priv, const struct wined3d_gl_info *gl_info,
        const struct wined3d_shader *shader, const struct gs_compile_args *args, unsigned int reg_count)
{
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    unsigned int i, reg, pos_reg = ~0u, vp_reg = ~0u;
    uint32_t copy_mask = 0, map;

    for (i = 0; i < shader->output_signature.element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &shader->output_signature.elements[i];

        if (e->stream_idx || e->register_idx >= reg_count)
            continue;
        if (e->sysval_semantic == WINED3D_SV_POSITION && !e->semantic_idx)
            pos_reg = e->register_idx;
        else if (e->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX && !e->semantic_idx)
            vp_reg = e->register_idx;
        if (e->sysval_semantic && e->sysval_semantic != WINED3D_SV_POSITION
                && e->sysval_semantic != WINED3D_SV_CLIP_DISTANCE && e->sysval_semantic != WINED3D_SV_CULL_DISTANCE)
            copy_mask |= 1u << e->register_idx;
    }
    if (pos_reg == ~0u)
    {
        WARN("Shader %p writes no position.\n", shader);
        return false;
    }

    shader_addline(buffer, "uniform vec4 tir_viewport[%u];\n", WINED3D_MAX_VIEWPORTS);
    shader_addline(buffer, "flat out ivec4 wined3d_tir_e0;\nflat out ivec4 wined3d_tir_e1;\n");
    shader_addline(buffer, "noperspective out vec2 wined3d_tir_pos;\n");
    shader_addline(buffer, "ivec4 tir_e0, tir_e1;\nvec4 tir_v0[%u], tir_v1[%u], tir_v2[%u];\n",
            reg_count, reg_count, reg_count);
    shader_glsl_generate_tir_edge(buffer);
    /* WINESKIN: see shader_glsl_generate_depth_bias_function(); tir_depth_bias()
     * sets the bias of the primitive tir_emit() emits. */
    if (args->depth_bias)
    {
        shader_glsl_generate_depth_bias_function(buffer);
        shader_addline(buffer, "void tir_depth_bias(vec4 c0, vec4 c1, vec4 c2, bool triangle)\n{\n");
        if (vp_reg != ~0u)
            shader_addline(buffer, "    wined3d_depth_bias_value = wined3d_depth_bias_of(c0, c1, c2, "
                    "floatBitsToInt(tir_v0[%u].x), triangle);\n}\n", vp_reg);
        else
            shader_addline(buffer, "    wined3d_depth_bias_value = wined3d_depth_bias_of(c0, c1, c2, 0, triangle);\n}\n");
    }

    /* One output vertex: q in window space, b the perspective-correct
     * weights of tir_v0 to tir_v2, l the screen-space ones. A point's corner
     * is in b.xy, in clip space, and its registers are tir_v0's. */
    shader_addline(buffer, "void tir_emit(vec2 q, vec3 b, vec3 l, bool point)\n{\n");
    shader_addline(buffer, "    vec4 gs_out[%u];\n", reg_count);
    map = shader->reg_maps.output_registers;
    while (map)
    {
        enum wined3d_shader_interpolation_mode mode;
        char weights;

        reg = wined3d_bit_scan(&map);
        if (reg >= reg_count)
            continue;
        mode = wined3d_extract_interpolation_mode(args->interpolation_mode, reg);
        /* The provoking vertex's value for constant interpolation and the
         * system values other than the position and clip distances. */
        if (reg != pos_reg && (mode == WINED3DSIM_CONSTANT || (copy_mask & (1u << reg))))
        {
            shader_addline(buffer, "    gs_out[%u] = tir_v0[%u];\n", reg, reg);
            continue;
        }
        weights = reg != pos_reg && (mode == WINED3DSIM_LINEAR_NOPERSPECTIVE
                || mode == WINED3DSIM_LINEAR_NOPERSPECTIVE_CENTROID
                || mode == WINED3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE) ? 'l' : 'b';
        if (reg == pos_reg)
            shader_addline(buffer, "    gs_out[%u] = point ? vec4(b.xy, tir_v0[%u].zw) : "
                    "b.x * tir_v0[%u] + b.y * tir_v1[%u] + b.z * tir_v2[%u];\n", reg, reg, reg, reg, reg);
        else
            shader_addline(buffer, "    gs_out[%u] = point ? tir_v0[%u] : "
                    "%c.x * tir_v0[%u] + %c.y * tir_v1[%u] + %c.z * tir_v2[%u];\n",
                    reg, reg, weights, reg, weights, reg, weights, reg);
    }
    shader_addline(buffer, "    setup_gs_output(gs_out);\n");
    if (!gl_info->supported[ARB_CLIP_CONTROL])
        shader_glsl_fixup_position(buffer, shader->reg_maps.viewport_array, args->frag_z);
    shader_addline(buffer, "    gl_PrimitiveID = gl_PrimitiveIDIn;\n");
    shader_addline(buffer, "    wined3d_tir_pos = q;\n    wined3d_tir_e0 = tir_e0;\n    wined3d_tir_e1 = tir_e1;\n");
    if (args->depth_bias) /* WINESKIN */
        shader_addline(buffer, "    wined3d_depth_bias_ps = wined3d_depth_bias_value;\n");
    shader_addline(buffer, "    EmitVertex();\n}\n");

    /* WINESKIN: see shader_glsl_gs_has_cull(); a point or line has its last vertex in the others' place. */
    shader_addline(buffer, "bool tir_culled()\n{\nreturn ");
    if (shader_glsl_gs_has_cull(gl_info, shader))
        shader_glsl_append_culled(buffer, shader, reg_count, "tir_v0", "tir_v1", "tir_v2");
    else
        shader_addline(buffer, "false");
    shader_addline(buffer, ";\n}\n");

    if (vp_reg != ~0u)
        shader_addline(buffer, "vec4 tir_vp()\n{\n    return tir_viewport[clamp(floatBitsToInt(tir_v0[%u].x), 0, %u)];\n}\n",
                vp_reg, WINED3D_MAX_VIEWPORTS - 1);
    else
        shader_addline(buffer, "vec4 tir_vp()\n{\n    return tir_viewport[0];\n}\n");
    shader_addline(buffer,
            "vec2 tir_window(vec4 c, vec4 vp)\n"
            "{\n"
            "    return vp.xy + vec2(1.0 + c.x / c.w, 1.0 - c.y / c.w) * 0.5 * vp.zw;\n"
            "}\n"
            "ivec2 tir_snap(vec2 p)\n"
            "{\n"
            "    return ivec2(round(clamp(p, -2097152.0, 2097152.0) * 256.0));\n"
            "}\n");

    /* A point: the pixel-sized square around it, grown by half a pixel. */
    shader_addline(buffer,
            "void tir_point()\n"
            "{\n"
            "    vec4 vp = tir_vp(), c = tir_v0[%u];\n"
            "    vec2 p = tir_window(c, vp);\n"
            "    int i;\n"
            "    if (!(c.w > 0.0) || tir_culled())\n"
            "        return;\n", pos_reg);
    if (args->depth_bias) /* WINESKIN */
        shader_addline(buffer, "    tir_depth_bias(c, c, c, false);\n");
    shader_addline(buffer,
            "    tir_e0 = ivec4(tir_snap(p - 0.5), 0, 0);\n"
            "    tir_e1 = ivec4(0, 0, 1, 0);\n"
            "    for (i = 0; i < 4; ++i)\n"
            "    {\n"
            "        vec2 q = p + vec2((i & 1) != 0 ? 1.0625 : -1.0625, i >= 2 ? 1.0625 : -1.0625);\n"
            "        vec2 n = vec2((q.x - vp.x) / vp.z * 2.0 - 1.0, 1.0 - (q.y - vp.y) / vp.w * 2.0) * c.w;\n"
            "        tir_emit(q, vec3(n, 0.0), vec3(0.0), true);\n"
            "    }\n"
            "    EndPrimitive();\n"
            "}\n");

    shader_addline(buffer,
            "void tir_line()\n"
            "{\n"
            "    vec4 vp = tir_vp();\n"
            "    if (tir_culled())\n"
            "        return;\n");
    if (args->depth_bias) /* WINESKIN */
        shader_addline(buffer, "    tir_depth_bias(tir_v0[%u], tir_v1[%u], tir_v1[%u], false);\n", pos_reg, pos_reg, pos_reg);
    shader_addline(buffer,
            "    tir_e0 = ivec4(0);\n"
            "    tir_e1 = ivec4(0, 0, 2, 0);\n"
            "    tir_emit(tir_window(tir_v0[%u], vp), vec3(1.0, 0.0, 0.0), vec3(1.0, 0.0, 0.0), false);\n"
            "    tir_emit(tir_window(tir_v1[%u], vp), vec3(0.0, 1.0, 0.0), vec3(0.0, 1.0, 0.0), false);\n"
            "    EndPrimitive();\n"
            "}\n", pos_reg, pos_reg);

    /* A triangle; "odd" swaps the first two vertices, as for the odd
     * triangles of a strip. */
    shader_addline(buffer,
            "void tir_triangle(bool odd)\n"
            "{\n"
            "    vec4 vp = tir_vp(), c[3];\n"
            "    vec2 p[3], q[6], n[3];\n"
            "    ivec2 f[3];\n"
            "    float off[3], a2, s;\n"
            "    vec3 l, b;\n"
            "    int i, count = 0;\n"
            "    bool grow;\n"
            "    if (tir_culled())\n"
            "        return;\n"
            "    c[0] = odd ? tir_v1[%u] : tir_v0[%u];\n"
            "    c[1] = odd ? tir_v0[%u] : tir_v1[%u];\n"
            "    c[2] = tir_v2[%u];\n", pos_reg, pos_reg, pos_reg, pos_reg, pos_reg);
    if (args->depth_bias) /* WINESKIN */
        shader_addline(buffer, "    tir_depth_bias(c[0], c[1], c[2], true);\n");
    shader_addline(buffer,
            "    for (i = 0; i < 3; ++i)\n"
            "    {\n"
            "        p[i] = tir_window(c[i], vp);\n"
            "        f[i] = tir_snap(p[i]);\n"
            "    }\n"
            "    grow = c[0].w > 0.0 && c[1].w > 0.0 && c[2].w > 0.0;\n"
            /* The orientation from the snapped vertices, exactly; a triangle
             * without area covers no sample. */
            "    i = wined3d_tir_side(f[0], f[1], f[2]);\n"
            "    if (i == 0)\n"
            "        return;\n"
            "    tir_e0 = ivec4(f[0], i > 0 ? f[1] : f[2]);\n"
            "    tir_e1 = ivec4(i > 0 ? f[2] : f[1], 0, 0);\n"
            "    a2 = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[1].y - p[0].y) * (p[2].x - p[0].x);\n"
            "    if (grow && a2 != 0.0)\n"
            "    {\n"
            "        s = a2 > 0.0 ? 1.0 : -1.0;\n"
            "        for (i = 0; i < 3; ++i)\n"
            "        {\n"
            "            vec2 d = p[(i + 1) %% 3] - p[i];\n"
            "            n[i] = s * normalize(vec2(d.y, -d.x));\n"
            "            off[i] = 0.5 * (abs(n[i].x) + abs(n[i].y)) + 0.0625;\n"
            "        }\n"
            "        for (i = 0; i < 3; ++i)\n"
            "        {\n"
            "            vec2 n0 = n[(i + 2) %% 3], n1 = n[i], t, bis;\n"
            "            float o0 = off[(i + 2) %% 3], o1 = off[i], det = n0.x * n1.y - n0.y * n1.x;\n"
            "            t = vec2(o0 * n1.y - o1 * n0.y, n0.x * o1 - n1.x * o0) / det;\n"
            "            if (abs(det) > 1.0e-6 && dot(t, t) <= 2.25)\n"
            "            {\n"
            "                q[count++] = p[i] + t;\n"
            "                continue;\n"
            "            }\n"
            "            bis = normalize(n0 + n1);\n"
            "            det = n0.x * bis.y - n0.y * bis.x;\n"
            "            q[count++] = p[i] + vec2(o0 * bis.y - 0.8125 * n0.y, n0.x * 0.8125 - bis.x * o0) / det;\n"
            "            det = bis.x * n1.y - bis.y * n1.x;\n"
            "            q[count++] = p[i] + vec2(0.8125 * n1.y - o1 * bis.y, bis.x * o1 - n1.x * 0.8125) / det;\n"
            "        }\n"
            "        for (i = 0; i < count; ++i)\n"
            "        {\n"
            "            l.y = ((q[i].x - p[0].x) * (p[2].y - p[0].y) - (q[i].y - p[0].y) * (p[2].x - p[0].x)) / a2;\n"
            "            l.z = ((p[1].x - p[0].x) * (q[i].y - p[0].y) - (p[1].y - p[0].y) * (q[i].x - p[0].x)) / a2;\n"
            "            l.x = 1.0 - l.y - l.z;\n"
            "            if (!(dot(l, vec3(1.0 / c[0].w, 1.0 / c[1].w, 1.0 / c[2].w)) > 0.0))\n"
            "                grow = false;\n"
            "        }\n"
            "    }\n"
            "    else\n"
            "    {\n"
            "        grow = false;\n"
            "    }\n"
            "    if (!grow)\n"
            "    {\n"
            "        tir_e1.z = 2;\n"
            "        tir_emit(p[0], odd ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0),\n"
            "                odd ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), false);\n"
            "        tir_emit(p[1], odd ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 1.0, 0.0),\n"
            "                odd ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 1.0, 0.0), false);\n"
            "        tir_emit(p[2], vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, 1.0), false);\n"
            "        EndPrimitive();\n"
            "        return;\n"
            "    }\n"
            /* A convex polygon as a strip: 0, 1, n - 1, 2, n - 2, ... */
            "    for (i = 0; i < count; ++i)\n"
            "    {\n"
            "        int k = (i & 1) != 0 ? (i + 1) / 2 : (count - i / 2) %% count;\n"
            "        l.y = ((q[k].x - p[0].x) * (p[2].y - p[0].y) - (q[k].y - p[0].y) * (p[2].x - p[0].x)) / a2;\n"
            "        l.z = ((p[1].x - p[0].x) * (q[k].y - p[0].y) - (p[1].y - p[0].y) * (q[k].x - p[0].x)) / a2;\n"
            "        l.x = 1.0 - l.y - l.z;\n"
            "        b = l / vec3(c[0].w, c[1].w, c[2].w);\n"
            "        b /= b.x + b.y + b.z;\n"
            "        tir_emit(q[k], odd ? b.yxz : b, odd ? l.yxz : l, false);\n"
            "    }\n"
            "    EndPrimitive();\n"
            "}\n");
    return true;
}

/* WINESKIN: the geometry shader without a function of a vertex or domain
 * shader while the draw rasterizes at a forced sample count (see
 * shader_glsl_generate_tir_gs_functions()). Context activation is done by the
 * caller. */
static GLuint shader_glsl_generate_tir_geometry_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, const struct gs_compile_args *args)
{
    static const unsigned int list[] = {0, 1, 2}, lines_adj[] = {1, 2}, triangles_adj[] = {0, 2, 4};
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    unsigned int count, i, reg, max_vertices;
    const char *input_type, *output_type;
    const unsigned int *vertices;
    uint32_t map;
    GLuint shader_id;

    switch (args->primitive_type)
    {
        case WINED3D_PT_POINTLIST:
            input_type = "points";
            output_type = "triangle_strip";
            vertices = list;
            count = 1;
            max_vertices = 4;
            break;
        case WINED3D_PT_LINELIST:
        case WINED3D_PT_LINESTRIP:
            input_type = "lines";
            output_type = "line_strip";
            vertices = list;
            count = 2;
            max_vertices = 2;
            break;
        case WINED3D_PT_LINELIST_ADJ:
        case WINED3D_PT_LINESTRIP_ADJ:
            input_type = "lines_adjacency";
            output_type = "line_strip";
            vertices = lines_adj;
            count = 2;
            max_vertices = 2;
            break;
        case WINED3D_PT_TRIANGLELIST_ADJ:
        case WINED3D_PT_TRIANGLESTRIP_ADJ:
            input_type = "triangles_adjacency";
            output_type = "triangle_strip";
            vertices = triangles_adj;
            count = 3;
            max_vertices = 6;
            break;
        default:
            input_type = "triangles";
            output_type = "triangle_strip";
            vertices = list;
            count = 3;
            max_vertices = 6;
            break;
    }

    shader_glsl_add_version_declaration(buffer, gl_info);
    shader_glsl_enable_extensions(buffer, gl_info);

    shader_addline(buffer, "layout(%s) in;\n", input_type);
    shader_addline(buffer, "layout(%s, max_vertices = %u) out;\n", output_type, max_vertices);
    shader_addline(buffer, "in shader_in_out { vec4 reg[%u]; } shader_in[];\n", shader->limits->packed_input);
    if (!gl_info->supported[ARB_CLIP_CONTROL])
    {
        shader_addline(buffer, "uniform vec4 pos_fixup");
        if (shader->reg_maps.viewport_array)
            shader_addline(buffer, "[%u]", WINED3D_MAX_VIEWPORTS);
        shader_addline(buffer, ";\n");
    }
    shader_glsl_generate_sm4_output_setup(priv, shader, args->output_count, gl_info, TRUE, args->interpolation_mode,
            args->frag_z);
    if (!shader_glsl_generate_tir_gs_functions(priv, gl_info, shader, args, shader->limits->packed_output))
        return 0;

    shader_addline(buffer, "void main()\n{\n");
    for (i = 0; i < count; ++i)
    {
        map = shader->reg_maps.output_registers;
        while (map)
        {
            reg = wined3d_bit_scan(&map);
            if (reg < shader->limits->packed_input && reg < shader->limits->packed_output)
                shader_addline(buffer, "tir_v%u[%u] = shader_in[%u].reg[%u];\n", i, reg, vertices[i], reg);
        }
    }
    for (i = count; i < 3; ++i)
        shader_addline(buffer, "tir_v%u = tir_v%u;\n", i, i - 1);
    shader_addline(buffer, count == 1 ? "tir_point();\n" : count == 2 ? "tir_line();\n" : "tir_triangle(false);\n");
    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_GEOMETRY_SHADER);
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

static GLuint shader_glsl_generate_layer_geometry_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, const struct gs_compile_args *args)
{
    static const unsigned int list[] = {0, 1, 2}, lines_adj[] = {1, 2}, triangles_adj[] = {0, 2, 4};
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    const char *input_type, *output_type;
    const unsigned int *vertices;
    unsigned int count, i, reg;
    uint32_t map;
    GLuint shader_id;

    /* WINESKIN: see wined3d_state_forced_samples(). */
    if (args->forced_samples > 1)
        return shader_glsl_generate_tir_geometry_shader(context_gl, priv, shader, args);

    switch (args->primitive_type)
    {
        case WINED3D_PT_POINTLIST:
            input_type = "points";
            output_type = "points";
            vertices = list;
            count = 1;
            break;
        case WINED3D_PT_LINELIST:
        case WINED3D_PT_LINESTRIP:
            input_type = "lines";
            output_type = "line_strip";
            vertices = list;
            count = 2;
            break;
        case WINED3D_PT_LINELIST_ADJ:
        case WINED3D_PT_LINESTRIP_ADJ:
            input_type = "lines_adjacency";
            output_type = "line_strip";
            vertices = lines_adj;
            count = 2;
            break;
        case WINED3D_PT_TRIANGLELIST_ADJ:
        case WINED3D_PT_TRIANGLESTRIP_ADJ:
            input_type = "triangles_adjacency";
            output_type = "triangle_strip";
            vertices = triangles_adj;
            count = 3;
            break;
        default:
            if (args->primitive_type != WINED3D_PT_TRIANGLELIST && args->primitive_type != WINED3D_PT_TRIANGLESTRIP
                    && args->primitive_type != WINED3D_PT_TRIANGLEFAN)
                FIXME("Unhandled primitive type %s.\n", debug_d3dprimitivetype(args->primitive_type));
            input_type = "triangles";
            output_type = "triangle_strip";
            vertices = list;
            count = 3;
            break;
    }

    shader_glsl_add_version_declaration(buffer, gl_info);
    shader_glsl_enable_extensions(buffer, gl_info);

    shader_addline(buffer, "layout(%s) in;\n", input_type);
    shader_addline(buffer, "layout(%s, max_vertices = %u) out;\n", output_type, count);
    shader_addline(buffer, "in shader_in_out { vec4 reg[%u]; } shader_in[];\n", shader->limits->packed_input);
    if (args->layer_pass && shader->reg_maps.render_target_array)
        shader_addline(buffer, "uniform int wined3d_layer_pass;\n");
    if (!gl_info->supported[ARB_CLIP_CONTROL])
    {
        shader_addline(buffer, "uniform vec4 pos_fixup");
        if (shader->reg_maps.viewport_array)
            shader_addline(buffer, "[%u]", WINED3D_MAX_VIEWPORTS);
        shader_addline(buffer, ";\n");
    }

    shader_glsl_generate_sm4_output_setup(priv, shader, args->output_count, gl_info, TRUE, args->interpolation_mode,
            args->frag_z);
    if (args->depth_bias) /* WINESKIN */
        shader_glsl_generate_depth_bias_function(buffer);

    shader_addline(buffer, "void main()\n{\n");
    /* WINESKIN: without ARB_cull_distance a primitive whose vertices all have a negative value in one cull
     * distance is dropped here (d3d_info.cull_gs). */
    if (!gl_info->supported[ARB_CULL_DISTANCE])
    {
        const struct wined3d_shader_signature *signature = &shader->output_signature;
        unsigned int e, c;

        for (e = 0; e < signature->element_count; ++e)
        {
            const struct wined3d_shader_signature_element *element = &signature->elements[e];

            if (element->stream_idx || element->sysval_semantic != WINED3D_SV_CULL_DISTANCE
                    || element->register_idx >= shader->limits->packed_input)
                continue;
            for (c = 0; c < 4; ++c)
            {
                if (!(element->mask & (WINED3DSP_WRITEMASK_0 << c)))
                    continue;
                shader_addline(buffer, "if (");
                for (i = 0; i < count; ++i)
                    shader_addline(buffer, "%sshader_in[%u].reg[%u].%c < 0.0", i ? " && " : "",
                            vertices[i], element->register_idx, "xyzw"[c]);
                shader_addline(buffer, ")\n    return;\n");
            }
        }
    }
    shader_addline(buffer, "vec4 gs_out[%u];\n", shader->limits->packed_output);
    /* WINESKIN: see shader_glsl_generate_depth_bias_function(). */
    if (args->depth_bias)
        shader_glsl_generate_depth_bias_value(buffer, shader, vertices, count);
    for (i = 0; i < count; ++i)
    {
        map = shader->reg_maps.output_registers;
        while (map)
        {
            reg = wined3d_bit_scan(&map);
            if (reg < shader->limits->packed_input)
                shader_addline(buffer, "gs_out[%u] = shader_in[%u].reg[%u];\n", reg, vertices[i], reg);
        }
        shader_addline(buffer, "setup_gs_output(gs_out);\n");
        /* A layer pass (gs_compile_args.layer_pass) emits the primitives that
         * go to the layer it attaches: the layer of their first vertex. */
        if (!i && args->layer_pass && shader->reg_maps.render_target_array)
            shader_addline(buffer, "if (wined3d_layer_value != wined3d_layer_pass)\n    return;\n");
        if (args->depth_bias) /* WINESKIN */
            shader_addline(buffer, "wined3d_depth_bias_ps = wined3d_depth_bias_value;\n"
                    "gl_PrimitiveID = gl_PrimitiveIDIn;\n");
        if (!gl_info->supported[ARB_CLIP_CONTROL])
            shader_glsl_fixup_position(buffer, shader->reg_maps.viewport_array, args->frag_z);
        shader_addline(buffer, "EmitVertex();\n");
    }
    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_GEOMETRY_SHADER); /* WINESKIN */
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

/* Context activation is done by the caller. */
static GLuint shader_glsl_generate_geometry_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader, const struct gs_compile_args *args)
{
    struct wined3d_string_buffer_list *string_buffers = &priv->string_buffers;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    struct wined3d_string_buffer *nvfp_keep = NULL; /* WINESKIN */
    const struct wined3d_shader_signature_element *output;
    enum wined3d_primitive_type primitive_type;
    struct shader_glsl_ctx_priv priv_ctx;
    unsigned int max_vertices;
    unsigned int i, j;
    GLuint shader_id;

    if (shader->function && priv->use_vkd3d)
        return shader_glsl_generate_vkd3d_shader(context_gl, priv, shader, GL_GEOMETRY_SHADER);

    /* WINESKIN: see shader_glsl_nvfp_translate_gs(). */
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;

    /* WINESKIN: see wined3d_shader.layer_gs. */
    if (!shader->function && !shader->u.gs.so_desc)
        return shader_glsl_generate_layer_geometry_shader(context_gl, priv, shader, args);

    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.cur_gs_args = args;
    priv_ctx.string_buffers = string_buffers;

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_glsl_enable_extensions(buffer, gl_info);

    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);

    /* WINESKIN: see gs_compile_args.layer_pass. */
    if (args->layer_pass)
        shader_addline(buffer, "uniform int wined3d_layer_pass;\n");

    primitive_type = shader->u.gs.input_type ? shader->u.gs.input_type : args->primitive_type;
    shader_addline(buffer, "layout(%s", glsl_primitive_type_from_d3d(primitive_type));
    if (shader->u.gs.instance_count > 1)
        shader_addline(buffer, ", invocations = %u", shader->u.gs.instance_count);
    shader_addline(buffer, ") in;\n");

    primitive_type = shader->u.gs.output_type ? shader->u.gs.output_type : args->primitive_type;
    if (!(max_vertices = shader->u.gs.vertices_out))
    {
        switch (args->primitive_type)
        {
            case WINED3D_PT_POINTLIST:
                max_vertices = 1;
                break;
            case WINED3D_PT_LINELIST:
                max_vertices = 2;
                break;
            case WINED3D_PT_TRIANGLELIST:
                max_vertices = 3;
                break;
            default:
                FIXME("Unhandled primitive type %s.\n", debug_d3dprimitivetype(args->primitive_type));
                break;
        }
    }
    /* WINESKIN: a geometry shader's output layout is a point list or a strip; the pass-through shader for
     * stream output from a vertex shader emits each list primitive as a strip of its own. */
    switch (primitive_type)
    {
        case WINED3D_PT_LINELIST:
            primitive_type = WINED3D_PT_LINESTRIP;
            break;
        case WINED3D_PT_TRIANGLELIST:
            primitive_type = WINED3D_PT_TRIANGLESTRIP;
            break;
        default:
            break;
    }
    /* WINESKIN: see shader_glsl_generate_tir_gs_functions(); each triangle
     * becomes a polygon of up to six vertices, each point a square. */
    if (args->forced_samples > 1 && shader->function)
    {
        if (primitive_type == WINED3D_PT_TRIANGLESTRIP)
            max_vertices *= 6;
        else if (primitive_type == WINED3D_PT_POINTLIST)
        {
            primitive_type = WINED3D_PT_TRIANGLESTRIP;
            max_vertices *= 4;
        }
    }
    /* WINESKIN: see shader_glsl_generate_depth_bias_triangles(); each
     * triangle becomes a strip of its own. */
    else if (args->depth_bias && shader->function)
    {
        max_vertices *= 3;
    }
    /* WINESKIN: see shader_glsl_generate_cull_functions(). */
    else if (shader->function && shader_glsl_gs_has_cull(gl_info, shader))
    {
        priv_ctx.gs_culls = true;
        if (primitive_type == WINED3D_PT_TRIANGLESTRIP)
            max_vertices = shader_glsl_cull_max_vertices(gl_info, shader, max_vertices);
    }
    shader_addline(buffer, "layout(%s, max_vertices = %u) out;\n",
            glsl_primitive_type_from_d3d(primitive_type), max_vertices);
    shader_addline(buffer, "in shader_in_out { vec4 reg[%u]; } shader_in[];\n", shader->limits->packed_input);

    if (!gl_info->supported[ARB_CLIP_CONTROL])
    {
        shader_addline(buffer, "uniform vec4 pos_fixup");
        if (reg_maps->viewport_array)
            shader_addline(buffer, "[%u]", WINED3D_MAX_VIEWPORTS);
        shader_addline(buffer, ";\n");
    }

    if (is_rasterization_disabled(shader))
    {
        shader_glsl_generate_stream_output_setup(buffer, shader);
    }
    else
    {
        shader_glsl_generate_sm4_output_setup(priv, shader, args->output_count,
                gl_info, TRUE, args->interpolation_mode, args->frag_z);
        /* WINESKIN: see shader_glsl_generate_tir_gs_functions(). */
        if (args->forced_samples > 1 && shader->function)
        {
            if (!shader_glsl_generate_tir_gs_functions(priv, gl_info, shader, args, shader->limits->packed_output))
                return 0;
            shader_addline(buffer, "int tir_count;\n");
        }
        /* WINESKIN: see shader_glsl_generate_depth_bias_triangles(). */
        else if (args->depth_bias && shader->function)
        {
            shader_glsl_generate_depth_bias_triangles(buffer, gl_info, shader, args);
        }
        if (priv_ctx.gs_culls) /* WINESKIN */
            shader_glsl_generate_cull_functions(buffer, gl_info, shader, args);
    }
    shader_glsl_generate_so_stream_outputs(buffer, shader); /* WINESKIN */

    /* WINESKIN: the views' bases and counters of the NVIDIA fast path's
     * translation (shader_glsl_nvfp_translate_gs()), as for a vertex shader. */
    if (gl_info->nv_fastpath && reg_maps->uav_mask && wined3d_glsl_nvfp_translate_enabled()
            && !priv->nvfp_suppress && (nvfp_keep = string_buffer_get(string_buffers)))
    {
        if (!(priv->nvfp_pending = shader_glsl_nvfp_translate_gs(gl_info, shader, args, nvfp_keep)))
        {
            string_buffer_release(string_buffers, nvfp_keep);
            nvfp_keep = NULL;
        }
        else
        {
            uint64_t counters = priv->nvfp_pending->uses.counter_mask;
            uint64_t shadows = priv->nvfp_pending->uses.texture_mask;

            shader_addline(buffer, "uniform uvec4 gs_nvfp_base[%u];\n", wined3d_bit_span64(reg_maps->uav_mask));
            if (counters)
                shader_addline(buffer, "uniform uvec4 gs_nvfp_ctr[%u];\n", wined3d_bit_span64(counters));
            while (counters)
                shader_addline(buffer, "uniform usamplerBuffer gs_nvfp_counter%u;\n", wined3d_bit_scan64(&counters));
            while (shadows) /* WINESKIN */
                shader_addline(buffer, "uniform usamplerBuffer gs_nvfp_shadow%u;\n", wined3d_bit_scan64(&shadows));
        }
    }

    shader_addline(buffer, "void main()\n{\n");
    /* WINESKIN: see shader_glsl_nvfp_translate_gs(). */
    if (nvfp_keep)
    {
        shader_addline(buffer, "%s", nvfp_keep->buffer);
        string_buffer_release(string_buffers, nvfp_keep);
    }
    if (args->forced_samples > 1 && shader->function && !is_rasterization_disabled(shader)) /* WINESKIN */
        shader_addline(buffer, "tir_count = 0;\n");
    else if (args->depth_bias && shader->function) /* WINESKIN */
        shader_addline(buffer, "db_count = 0;\n");
    if (priv_ctx.gs_culls) /* WINESKIN */
        shader_addline(buffer, "cull_count = 0;\ncull_open = false;\n");
    if (shader->function)
    {
        if (FAILED(shader_generate_code(shader, buffer, reg_maps, &priv_ctx, NULL, NULL)))
            return 0;
    }
    else
    {
        for (i = 0; i < max_vertices; ++i)
        {
            for (j = 0; j < shader->output_signature.element_count; ++j)
            {
                output = &shader->output_signature.elements[j];
                shader_addline(buffer, "gs_out[%u] = shader_in[%u].reg[%u];\n",
                        output->register_idx, i, output->register_idx);
            }
            shader_addline(buffer, "setup_gs_output(gs_out);\n");
            /* WINESKIN: see shader_glsl_generate_layer_geometry_shader(). */
            if (!i && args->layer_pass && reg_maps->render_target_array)
                shader_addline(buffer, "if (wined3d_layer_value != wined3d_layer_pass)\n    return;\n");
            if (!gl_info->supported[ARB_CLIP_CONTROL])
                shader_glsl_fixup_position(buffer, FALSE, args->frag_z);
            shader_addline(buffer, "EmitVertex();\n");
        }
    }
    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_GEOMETRY_SHADER); /* WINESKIN */
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

static void shader_glsl_generate_shader_epilogue(const struct wined3d_shader_context *ctx)
{
    const struct shader_glsl_ctx_priv *priv = ctx->backend_data;
    const struct wined3d_gl_info *gl_info = priv->gl_info;
    struct wined3d_string_buffer *buffer = ctx->buffer;
    const struct wined3d_shader *shader = ctx->shader;

    switch (shader->reg_maps.shader_version.type)
    {
        case WINED3D_SHADER_TYPE_PIXEL:
            shader_glsl_generate_ps_epilogue(gl_info, buffer, shader, priv->cur_ps_args, priv->string_buffers, priv);
            break;
        case WINED3D_SHADER_TYPE_VERTEX:
            shader_glsl_generate_vs_epilogue(gl_info, buffer, shader, priv->cur_vs_args);
            break;
        case WINED3D_SHADER_TYPE_DOMAIN:
            shader_glsl_generate_ds_epilogue(gl_info, buffer, shader, priv->cur_ds_args);
            break;
        case WINED3D_SHADER_TYPE_GEOMETRY:
        case WINED3D_SHADER_TYPE_COMPUTE:
            break;
        default:
            FIXME("Unhandled shader type %#x.\n", shader->reg_maps.shader_version.type);
            break;
    }
}

/* Context activation is done by the caller. */
static GLuint shader_glsl_generate_compute_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, const struct wined3d_shader *shader)
{
    const struct wined3d_shader_thread_group_size *thread_group_size = &shader->u.cs.thread_group_size;
    struct wined3d_string_buffer_list *string_buffers = &priv->string_buffers;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    struct shader_glsl_ctx_priv priv_ctx;
    GLuint shader_id;
    unsigned int i;

    if (priv->use_vkd3d)
        return shader_glsl_generate_vkd3d_shader(context_gl, priv, shader, GL_COMPUTE_SHADER);

    memset(&priv_ctx, 0, sizeof(priv_ctx));
    priv_ctx.gl_info = gl_info;
    priv_ctx.string_buffers = string_buffers;

    shader_glsl_add_version_declaration(buffer, gl_info);

    shader_glsl_enable_extensions(buffer, gl_info);
    shader_addline(buffer, "#extension GL_ARB_compute_shader : enable\n");

    shader_generate_glsl_declarations(context_gl, buffer, shader, reg_maps, &priv_ctx);

    for (i = 0; i < reg_maps->tgsm_count; ++i)
    {
        if (reg_maps->tgsm[i].size)
            shader_addline(buffer, "shared uint cs_g%u[%u];\n", i, reg_maps->tgsm[i].size);
    }

    shader_addline(buffer, "layout(local_size_x = %u, local_size_y = %u, local_size_z = %u) in;\n",
            thread_group_size->x, thread_group_size->y, thread_group_size->z);

    shader_addline(buffer, "void main()\n{\n");
    shader_generate_code(shader, buffer, reg_maps, &priv_ctx, NULL, NULL);
    shader_addline(buffer, "}\n");

    shader_id = GL_EXTCALL(glCreateShader(GL_COMPUTE_SHADER));
    TRACE("Compiling shader object %u.\n", shader_id);
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    return shader_id;
}

static GLuint find_glsl_fragment_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct wined3d_shader *shader, const struct ps_compile_args *args)
{
    struct glsl_ps_compiled_shader *gl_shaders, *new_array;
    struct glsl_shader_private *shader_data;
    UINT i;
    DWORD new_size;
    GLuint ret;

    if (!shader->backend_data)
    {
        if (!(shader->backend_data = calloc(1, sizeof(*shader_data))))
        {
            ERR("Failed to allocate backend data.\n");
            return 0;
        }
    }
    shader_data = shader->backend_data;
    gl_shaders = shader_data->gl_shaders.ps;

    /* Usually we have very few GL shaders for each d3d shader(just 1 or maybe 2),
     * so a linear search is more performant than a hashmap or a binary search
     * (cache coherency etc)
     */
    for (i = 0; i < shader_data->num_gl_shaders; ++i)
    {
        if (!memcmp(&gl_shaders[i].args, args, sizeof(*args)))
            return gl_shaders[i].id;
    }

    TRACE("No matching GL shader found for shader %p, compiling a new shader.\n", shader);
    if (shader_data->shader_array_size == shader_data->num_gl_shaders)
    {
        if (shader_data->num_gl_shaders)
        {
            new_size = shader_data->shader_array_size + max(1, shader_data->shader_array_size / 2);
            new_array = realloc(shader_data->gl_shaders.ps, new_size * sizeof(*gl_shaders));
        }
        else
        {
            new_array = malloc(sizeof(*gl_shaders));
            new_size = 1;
        }

        if(!new_array) {
            ERR("Out of memory\n");
            return 0;
        }
        shader_data->gl_shaders.ps = new_array;
        shader_data->shader_array_size = new_size;
        gl_shaders = new_array;
    }

    gl_shaders[shader_data->num_gl_shaders].args = *args;

    string_buffer_clear(&priv->shader_buffer);
    ret = shader_glsl_generate_fragment_shader(context_gl, priv, shader, args);
    /* WINESKIN: see shader_glsl_nvfp_translate(). A carrier that does not
     * compile would leave the shader's programs unlinked; the shader is then
     * generated again without the translation. */
    if (priv->nvfp_pending && ret)
    {
        const struct wined3d_gl_info *gl_info = context_gl->gl_info;
        GLint status = GL_FALSE;

        GL_EXTCALL(glGetShaderiv(ret, GL_COMPILE_STATUS, &status));
        if (!status)
        {
            WARN_(d3d_nvfp)("Carrier for shader %p did not compile; generating it without the translation.\n", shader);
            shader_glsl_nvfp_free(priv->nvfp_pending);
            priv->nvfp_pending = NULL;
            shader_glsl_release_object(gl_info, ret);
            string_buffer_clear(&priv->shader_buffer);
            priv->nvfp_suppress = true;
            ret = shader_glsl_generate_fragment_shader(context_gl, priv, shader, args);
            priv->nvfp_suppress = false;
        }
    }
    if (priv->nvfp_pending && ret)
    {
        char marker[48], *at;

        sprintf(marker, "0x00000000u, 0x%08xu)", NVFP_GLSL_MAGIC | NVFP_GLSL_FULLBODY);
        if ((priv->nvfp_pending->carrier = strdup(priv->shader_buffer.buffer))
                && (at = strstr(priv->nvfp_pending->carrier, marker)))
        {
            priv->nvfp_pending->carrier_id_offset = at + 2 - priv->nvfp_pending->carrier;
        }
        else
        {
            shader_glsl_nvfp_free(priv->nvfp_pending);
            priv->nvfp_pending = NULL;
        }
    }
    gl_shaders[shader_data->num_gl_shaders].nvfp = priv->nvfp_pending; /* WINESKIN */
    priv->nvfp_pending = NULL;
    gl_shaders[shader_data->num_gl_shaders++].id = ret;
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    shader_glsl_track_variant(priv, gl_shaders[shader_data->num_gl_shaders - 1].nvfp ? 0 : ret,
            GL_FRAGMENT_SHADER);

    return ret;
}

/* WINESKIN: whether the vertex, hull, domain or geometry shader object "id" just generated
 * with a translation (priv->nvfp_pending) compiled. A carrier that does not
 * compile would leave the shader's programs unlinked; the caller then
 * generates the shader again without the translation, which this drops. */
static bool shader_glsl_nvfp_carrier_compiled(const struct wined3d_gl_info *gl_info, struct shader_glsl_priv *priv,
        const struct wined3d_shader *shader, GLuint id)
{
    GLint status = GL_FALSE;

    GL_EXTCALL(glGetShaderiv(id, GL_COMPILE_STATUS, &status));
    if (status)
        return true;
    WARN_(d3d_nvfp)("Carrier for shader %p did not compile; generating it without the translation.\n", shader);
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;
    return false;
}

/* WINESKIN: the translation of the vertex, hull, domain or geometry shader object "id" just
 * generated (shader_glsl_nvfp_translate_vs()), with the carrier's source, whose
 * marker id is the eight hex digits after "const uint nvfp_id = 0x"; NULL for
 * a shader without one. */
static struct glsl_nvfp_program *shader_glsl_nvfp_keep_carrier(struct shader_glsl_priv *priv, GLuint id)
{
    static const char marker[] = "const uint nvfp_id = 0x";
    struct glsl_nvfp_program *program = priv->nvfp_pending;
    char *at;

    priv->nvfp_pending = NULL;
    if (!program || !id)
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    if (!(program->carrier = strdup(priv->shader_buffer.buffer)) || !(at = strstr(program->carrier, marker)))
    {
        shader_glsl_nvfp_free(program);
        return NULL;
    }
    program->carrier_id_offset = at + strlen(marker) - program->carrier;
    return program;
}

static BOOL vs_args_equal(const struct vs_compile_args *stored, const struct vs_compile_args *new,
        const DWORD use_map)
{
    if ((stored->swizzle_map & use_map) != new->swizzle_map)
        return FALSE;
    if (stored->r11g11b10_map != new->r11g11b10_map) /* WINESKIN */
        return FALSE;
    if ((stored->clip_enabled) != new->clip_enabled)
        return FALSE;
    if (stored->point_size != new->point_size)
        return FALSE;
    if (stored->flatshading != new->flatshading)
        return FALSE;
    if (stored->next_shader_type != new->next_shader_type)
        return FALSE;
    if (stored->next_shader_input_count != new->next_shader_input_count)
        return FALSE;
    if (stored->frag_z != new->frag_z) /* WINESKIN */
        return FALSE;
    if (stored->fog_src != new->fog_src)
        return FALSE;
    if (stored->nvfp_shadow_mask != new->nvfp_shadow_mask) /* WINESKIN */
        return FALSE;
    if (stored->pool_mask != new->pool_mask) /* WINESKIN */
        return FALSE;
    if (stored->minmax_mask != new->minmax_mask) /* WINESKIN */
        return FALSE;
    if (memcmp(stored->cb_dynamic, new->cb_dynamic, sizeof(new->cb_dynamic))) /* WINESKIN */
        return FALSE;
    return !memcmp(stored->interpolation_mode, new->interpolation_mode, sizeof(new->interpolation_mode));
}

static GLuint find_glsl_vertex_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct wined3d_shader *shader, const struct vs_compile_args *args)
{
    struct glsl_vs_compiled_shader *gl_shaders, *new_array;
    uint32_t use_map = context_gl->c.stream_info.use_map;
    struct glsl_shader_private *shader_data;
    unsigned int i, new_size;
    GLuint ret;

    if (!shader->backend_data)
    {
        if (!(shader->backend_data = calloc(1, sizeof(*shader_data))))
        {
            ERR("Failed to allocate backend data.\n");
            return 0;
        }
    }
    shader_data = shader->backend_data;
    gl_shaders = shader_data->gl_shaders.vs;

    /* Usually we have very few GL shaders for each d3d shader(just 1 or maybe 2),
     * so a linear search is more performant than a hashmap or a binary search
     * (cache coherency etc)
     */
    for (i = 0; i < shader_data->num_gl_shaders; ++i)
    {
        if (vs_args_equal(&gl_shaders[i].args, args, use_map))
            return gl_shaders[i].id;
    }

    TRACE("No matching GL shader found for shader %p, compiling a new shader.\n", shader);

    if (shader_data->shader_array_size == shader_data->num_gl_shaders)
    {
        if (shader_data->num_gl_shaders)
        {
            new_size = shader_data->shader_array_size + max(1, shader_data->shader_array_size / 2);
            new_array = realloc(shader_data->gl_shaders.vs, new_size * sizeof(*gl_shaders));
        }
        else
        {
            new_array = malloc(sizeof(*gl_shaders));
            new_size = 1;
        }

        if(!new_array) {
            ERR("Out of memory\n");
            return 0;
        }
        shader_data->gl_shaders.vs = new_array;
        shader_data->shader_array_size = new_size;
        gl_shaders = new_array;
    }

    gl_shaders[shader_data->num_gl_shaders].args = *args;

    string_buffer_clear(&priv->shader_buffer);
    ret = shader_glsl_generate_vertex_shader(context_gl, priv, shader, args);
    /* WINESKIN: see shader_glsl_nvfp_keep_carrier(). */
    if (priv->nvfp_pending && ret && !shader_glsl_nvfp_carrier_compiled(context_gl->gl_info, priv, shader, ret))
    {
        shader_glsl_release_object(context_gl->gl_info, ret);
        string_buffer_clear(&priv->shader_buffer);
        priv->nvfp_suppress = true;
        ret = shader_glsl_generate_vertex_shader(context_gl, priv, shader, args);
        priv->nvfp_suppress = false;
    }
    gl_shaders[shader_data->num_gl_shaders].nvfp = shader_glsl_nvfp_keep_carrier(priv, ret); /* WINESKIN */
    gl_shaders[shader_data->num_gl_shaders++].id = ret;
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    shader_glsl_track_variant(priv, gl_shaders[shader_data->num_gl_shaders - 1].nvfp ? 0 : ret,
            GL_VERTEX_SHADER);

    return ret;
}

static GLuint find_glsl_hull_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct wined3d_shader *shader, uint64_t nvfp_shadow_mask,
        uint32_t minmax_mask)
{
    struct glsl_hs_compiled_shader *gl_shaders, *new_array;
    struct glsl_shader_private *shader_data;
    unsigned int i, new_size;
    GLuint ret;

    if (!shader->backend_data)
    {
        if (!(shader->backend_data = calloc(1, sizeof(*shader_data))))
        {
            ERR("Failed to allocate backend data.\n");
            return 0;
        }
    }
    shader_data = shader->backend_data;
    gl_shaders = shader_data->gl_shaders.hs;

    /* WINESKIN: a hull shader has a variant for each set of texture views with
     * a linear shadow (wined3d_context_gl.hs_nvfp_shadow_mask) and of sampler map entries with a minimum
     * or maximum filter (wined3d_shader_get_minmax_mask()). */
    for (i = 0; i < shader_data->num_gl_shaders; ++i)
    {
        if (gl_shaders[i].nvfp_shadow_mask == nvfp_shadow_mask && gl_shaders[i].minmax_mask == minmax_mask)
            return gl_shaders[i].id;
    }

    TRACE("No matching GL shader found for shader %p, compiling a new shader.\n", shader);

    if (shader_data->num_gl_shaders)
    {
        new_size = shader_data->shader_array_size + 1;
        new_array = realloc(shader_data->gl_shaders.hs, new_size * sizeof(*new_array));
    }
    else
    {
        new_array = malloc(sizeof(*new_array));
        new_size = 1;
    }
    if (!new_array)
    {
        ERR("Failed to allocate GL shaders array.\n");
        return 0;
    }
    shader_data->gl_shaders.hs = new_array;
    shader_data->shader_array_size = new_size;
    gl_shaders = new_array;

    string_buffer_clear(&priv->shader_buffer);
    ret = shader_glsl_generate_hull_shader(context_gl, priv, shader, nvfp_shadow_mask, minmax_mask);
    /* WINESKIN: see shader_glsl_nvfp_keep_carrier(). */
    if (priv->nvfp_pending && ret && !shader_glsl_nvfp_carrier_compiled(context_gl->gl_info, priv, shader, ret))
    {
        shader_glsl_release_object(context_gl->gl_info, ret);
        string_buffer_clear(&priv->shader_buffer);
        priv->nvfp_suppress = true;
        ret = shader_glsl_generate_hull_shader(context_gl, priv, shader, nvfp_shadow_mask, minmax_mask);
        priv->nvfp_suppress = false;
    }
    gl_shaders[shader_data->num_gl_shaders].nvfp = shader_glsl_nvfp_keep_carrier(priv, ret); /* WINESKIN */
    gl_shaders[shader_data->num_gl_shaders].nvfp_shadow_mask = nvfp_shadow_mask;
    gl_shaders[shader_data->num_gl_shaders].minmax_mask = minmax_mask;
    gl_shaders[shader_data->num_gl_shaders++].id = ret;
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    shader_glsl_track_variant(priv, gl_shaders[shader_data->num_gl_shaders - 1].nvfp ? 0 : ret,
            GL_TESS_CONTROL_SHADER);

    return ret;
}

static GLuint find_glsl_domain_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct wined3d_shader *shader, const struct ds_compile_args *args)
{
    struct glsl_ds_compiled_shader *gl_shaders, *new_array;
    struct glsl_shader_private *shader_data;
    unsigned int i, new_size;
    GLuint ret;

    if (!shader->backend_data)
    {
        if (!(shader->backend_data = calloc(1, sizeof(*shader_data))))
        {
            ERR("Failed to allocate backend data.\n");
            return 0;
        }
    }
    shader_data = shader->backend_data;
    gl_shaders = shader_data->gl_shaders.ds;

    for (i = 0; i < shader_data->num_gl_shaders; ++i)
    {
        if (!memcmp(&gl_shaders[i].args, args, sizeof(*args)))
            return gl_shaders[i].id;
    }

    TRACE("No matching GL shader found for shader %p, compiling a new shader.\n", shader);

    if (shader_data->num_gl_shaders)
    {
        new_size = shader_data->shader_array_size + 1;
        new_array = realloc(shader_data->gl_shaders.ds, new_size * sizeof(*new_array));
    }
    else
    {
        new_array = malloc(sizeof(*new_array));
        new_size = 1;
    }

    if (!new_array)
    {
        ERR("Failed to allocate GL shaders array.\n");
        return 0;
    }
    shader_data->gl_shaders.ds = new_array;
    shader_data->shader_array_size = new_size;
    gl_shaders = new_array;

    string_buffer_clear(&priv->shader_buffer);
    ret = shader_glsl_generate_domain_shader(context_gl, priv, shader, args);
    /* WINESKIN: see shader_glsl_nvfp_keep_carrier(). */
    if (priv->nvfp_pending && ret && !shader_glsl_nvfp_carrier_compiled(context_gl->gl_info, priv, shader, ret))
    {
        shader_glsl_release_object(context_gl->gl_info, ret);
        string_buffer_clear(&priv->shader_buffer);
        priv->nvfp_suppress = true;
        ret = shader_glsl_generate_domain_shader(context_gl, priv, shader, args);
        priv->nvfp_suppress = false;
    }
    gl_shaders[shader_data->num_gl_shaders].nvfp = shader_glsl_nvfp_keep_carrier(priv, ret); /* WINESKIN */
    gl_shaders[shader_data->num_gl_shaders].args = *args;
    gl_shaders[shader_data->num_gl_shaders++].id = ret;
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    shader_glsl_track_variant(priv, gl_shaders[shader_data->num_gl_shaders - 1].nvfp ? 0 : ret,
            GL_TESS_EVALUATION_SHADER);

    return ret;
}

static GLuint find_glsl_geometry_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct wined3d_shader *shader, const struct gs_compile_args *args)
{
    struct glsl_gs_compiled_shader *gl_shaders, *new_array;
    struct glsl_shader_private *shader_data;
    unsigned int i, new_size;
    GLuint ret;

    if (!shader->backend_data)
    {
        if (!(shader->backend_data = calloc(1, sizeof(*shader_data))))
        {
            ERR("Failed to allocate backend data.\n");
            return 0;
        }
    }
    shader_data = shader->backend_data;
    gl_shaders = shader_data->gl_shaders.gs;

    for (i = 0; i < shader_data->num_gl_shaders; ++i)
    {
        if (!memcmp(&gl_shaders[i].args, args, sizeof(*args)))
            return gl_shaders[i].id;
    }

    TRACE("No matching GL shader found for shader %p, compiling a new shader.\n", shader);

    if (shader_data->num_gl_shaders)
    {
        new_size = shader_data->shader_array_size + 1;
        new_array = realloc(shader_data->gl_shaders.gs, new_size * sizeof(*new_array));
    }
    else
    {
        new_array = malloc(sizeof(*new_array));
        new_size = 1;
    }

    if (!new_array)
    {
        ERR("Failed to allocate GL shaders array.\n");
        return 0;
    }
    shader_data->gl_shaders.gs = new_array;
    shader_data->shader_array_size = new_size;
    gl_shaders = new_array;

    string_buffer_clear(&priv->shader_buffer);
    ret = shader_glsl_generate_geometry_shader(context_gl, priv, shader, args);
    /* WINESKIN: see shader_glsl_nvfp_keep_carrier(). */
    if (priv->nvfp_pending && ret && !shader_glsl_nvfp_carrier_compiled(context_gl->gl_info, priv, shader, ret))
    {
        shader_glsl_release_object(context_gl->gl_info, ret);
        string_buffer_clear(&priv->shader_buffer);
        priv->nvfp_suppress = true;
        ret = shader_glsl_generate_geometry_shader(context_gl, priv, shader, args);
        priv->nvfp_suppress = false;
    }
    gl_shaders[shader_data->num_gl_shaders].nvfp = shader_glsl_nvfp_keep_carrier(priv, ret); /* WINESKIN */
    gl_shaders[shader_data->num_gl_shaders].args = *args;
    gl_shaders[shader_data->num_gl_shaders++].id = ret;
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    shader_glsl_track_variant(priv, gl_shaders[shader_data->num_gl_shaders - 1].nvfp ? 0 : ret,
            GL_GEOMETRY_SHADER);

    return ret;
}

/* WINESKIN: see wined3d_glsl_make_shader_room(). Runs the generator of the variant of "shader" whose object is
 * "shared" again, with the variant's arguments, and compiles into that object if the source it generates has the
 * object's hash. Returns whether it compiled; priv->release.generated tells whether priv->shader_buffer holds the
 * generated source. */
static bool shader_glsl_regenerate(const struct wined3d_context_gl *context_gl, struct shader_glsl_priv *priv,
        const struct wined3d_shader *shader, const struct glsl_shared_shader *shared)
{
    const struct glsl_shader_private *data = shader->backend_data;
    GLuint id = shared->id;
    unsigned int i;

    priv->release.generated = priv->release.restored = false;
    if (!data)
        return false;
    priv->release.restore_id = id;
    priv->release.restore_hash = shared->hash;
    /* as a variant without a translation was generated */
    priv->nvfp_suppress = true;
    string_buffer_clear(&priv->shader_buffer);
    for (i = 0; i < data->num_gl_shaders; ++i)
    {
        switch (shader->reg_maps.shader_version.type)
        {
            case WINED3D_SHADER_TYPE_VERTEX:
                if (data->gl_shaders.vs[i].id != id || data->gl_shaders.vs[i].nvfp)
                    continue;
                shader_glsl_generate_vertex_shader(context_gl, priv, shader, &data->gl_shaders.vs[i].args);
                break;
            case WINED3D_SHADER_TYPE_HULL:
                if (data->gl_shaders.hs[i].id != id || data->gl_shaders.hs[i].nvfp)
                    continue;
                shader_glsl_generate_hull_shader(context_gl, priv, shader, data->gl_shaders.hs[i].nvfp_shadow_mask,
                        data->gl_shaders.hs[i].minmax_mask);
                break;
            case WINED3D_SHADER_TYPE_DOMAIN:
                if (data->gl_shaders.ds[i].id != id || data->gl_shaders.ds[i].nvfp)
                    continue;
                shader_glsl_generate_domain_shader(context_gl, priv, shader, &data->gl_shaders.ds[i].args);
                break;
            case WINED3D_SHADER_TYPE_GEOMETRY:
                if (data->gl_shaders.gs[i].id != id || data->gl_shaders.gs[i].nvfp)
                    continue;
                shader_glsl_generate_geometry_shader(context_gl, priv, shader, &data->gl_shaders.gs[i].args);
                break;
            case WINED3D_SHADER_TYPE_PIXEL:
                if (data->gl_shaders.ps[i].id != id || data->gl_shaders.ps[i].nvfp)
                    continue;
                shader_glsl_generate_fragment_shader(context_gl, priv, shader, &data->gl_shaders.ps[i].args);
                break;
            default:
                continue;
        }
        break;
    }
    priv->nvfp_suppress = false;
    shader_glsl_nvfp_free(priv->nvfp_pending);
    priv->nvfp_pending = NULL;
    priv->release.restore_id = 0;
    return priv->release.restored;
}

/* WINESKIN: "id" is about to be attached to a program to link, for "shader" (NULL for none). An object that holds a
 * placeholder's code (wined3d_glsl_make_shader_room()) gets its source back first: the source its variant's
 * generator generates again, if it has the object's hash, or else the shader cache's source of that hash. Returns
 * FALSE when it holds a placeholder's code still: there is no source with its hash, and a program linked from it
 * would not be the one it was before. */
static bool shader_glsl_restore_object(const struct wined3d_context_gl *context_gl, struct shader_glsl_priv *priv,
        const struct wined3d_shader *shader, GLuint id)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    LARGE_INTEGER start, end, frequency;
    struct glsl_shared_shader *shared;
    struct wine_rb_entry *entry;
    const char *from;
    char *source;

    if (!priv->release.enabled || !id || !(entry = wine_rb_get(&priv->shared_by_id, &id)))
        return true;
    shared = WINE_RB_ENTRY_VALUE(entry, struct glsl_shared_shader, id_entry);
    if (!shared->released)
    {
        shader_glsl_object_attached(priv, shared);
        return true;
    }

    QueryPerformanceCounter(&start);
    if (shader && shader_glsl_regenerate(context_gl, priv, shader, shared))
    {
        from = "its generator";
    }
    else if ((source = wined3d_shader_precompile_source(shared->hash)))
    {
        if (shader && priv->release.generated)
            WARN("Shader %p generates another source for shader object %u than it compiled first.\n", shader, id);
        shader_glsl_compile_into(gl_info, id, source);
        free(source);
        from = shader && priv->release.generated ? "the shader cache (its generator's has another hash)"
                : "the shader cache";
    }
    else
    {
        ERR("No source with the hash of shader object %u (shader %p%s).\n", id, shader,
                shader && priv->release.generated ? ", which generates another" : "");
        return false;
    }
    shader_glsl_object_attached(priv, shared);
    ++priv->release.restores;
    checkGLcall("restore shader object");
    if (TRACE_ON(d3d_perf))
    {
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        TRACE_(d3d_perf)("Restored shader object %u from %s in %.2f ms; %u restored, %u hold a placeholder.\n",
                id, from, (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart, priv->release.restores,
                priv->release.released);
    }
    return true;
}

static const char *shader_glsl_ffp_mcs(enum wined3d_material_color_source mcs, const char *material)
{
    switch (mcs)
    {
        case WINED3D_MCS_MATERIAL:
            return material;
        case WINED3D_MCS_COLOR1:
            return "ffp_attrib_diffuse";
        case WINED3D_MCS_COLOR2:
            return "ffp_attrib_specular";
        default:
            ERR("Invalid material color source %#x.\n", mcs);
            return "<invalid>";
    }
}

static void shader_glsl_ffp_vertex_lighting_footer(struct wined3d_string_buffer *buffer,
        const struct wined3d_ffp_vs_settings *settings, unsigned int idx, BOOL legacy_lighting)
{
    shader_addline(buffer, "diffuse += clamp(dot(dir, normal), 0.0, 1.0)"
            " * ffp_light[%u].diffuse.xyz * att;\n", idx);
    if (settings->localviewer)
        shader_addline(buffer, "t = dot(normal, ffp_normalize(dir - ffp_normalize(ec_pos.xyz)));\n");
    else
        shader_addline(buffer, "t = dot(normal, ffp_normalize(dir + vec3(0.0, 0.0, -1.0)));\n");
    if (settings->specular_enable)
        shader_addline(buffer, "if (dot(dir, normal) > 0.0 && t > 0.0%s) specular +="
                " pow(t, ffp_material.shininess) * ffp_light[%u].specular * att;\n",
                legacy_lighting ? " && ffp_material.shininess > 0.0" : "", idx);
}

static void shader_glsl_ffp_vertex_lighting(struct wined3d_string_buffer *buffer,
        const struct wined3d_ffp_vs_settings *settings, BOOL legacy_lighting)
{
    const char *diffuse, *specular, *emissive, *ambient;
    unsigned int i, idx;

    if (!settings->lighting)
    {
        if (settings->diffuse)
            shader_addline(buffer, "ffp_varying_diffuse = ffp_attrib_diffuse;\n");
        else
            shader_addline(buffer, "ffp_varying_diffuse = vec4(1.0);\n");
        shader_addline(buffer, "ffp_varying_specular = ffp_attrib_specular;\n");
        return;
    }

    shader_addline(buffer, "vec3 ambient = ffp_light_ambient;\n");
    shader_addline(buffer, "vec3 diffuse = vec3(0.0);\n");
    shader_addline(buffer, "vec3 dir, dst;\n");
    shader_addline(buffer, "float att, t;\n");

    if (settings->specular_enable)
        shader_addline(buffer, "vec4 specular = vec4(0.0);\n");

    ambient = shader_glsl_ffp_mcs(settings->ambient_source, "ffp_material.ambient");
    diffuse = shader_glsl_ffp_mcs(settings->diffuse_source, "ffp_material.diffuse");
    specular = shader_glsl_ffp_mcs(settings->specular_source, "ffp_material.specular");
    emissive = shader_glsl_ffp_mcs(settings->emissive_source, "ffp_material.emissive");

    idx = 0;
    for (i = 0; i < settings->point_light_count; ++i, ++idx)
    {
        shader_addline(buffer, "dir = ffp_light[%u].position.xyz - ec_pos.xyz;\n", idx);
        shader_addline(buffer, "dst.z = dot(dir, dir);\n");
        shader_addline(buffer, "dst.y = sqrt(dst.z);\n");
        shader_addline(buffer, "dst.x = 1.0;\n");
        if (legacy_lighting)
        {
            shader_addline(buffer, "dst.y = (ffp_light[%u].range - dst.y) / ffp_light[%u].range;\n", idx, idx);
            shader_addline(buffer, "dst.z = dst.y * dst.y;\n");
            shader_addline(buffer, "if (dst.y > 0.0)\n{\n");
        }
        else
        {
            shader_addline(buffer, "if (dst.y <= ffp_light[%u].range)\n{\n", idx);
        }
        shader_addline(buffer, "att = dot(dst.xyz, vec3(ffp_light[%u].c_att,"
                " ffp_light[%u].l_att, ffp_light[%u].q_att));\n", idx, idx, idx);
        if (!legacy_lighting)
            shader_addline(buffer, "att = 1.0 / att;\n");
        shader_addline(buffer, "ambient += ffp_light[%u].ambient.xyz * att;\n", idx);
        if (!settings->normal)
        {
            shader_addline(buffer, "}\n");
            continue;
        }
        shader_addline(buffer, "dir = ffp_normalize(dir);\n");
        shader_glsl_ffp_vertex_lighting_footer(buffer, settings, idx, legacy_lighting);
        shader_addline(buffer, "}\n");
    }

    for (i = 0; i < settings->spot_light_count; ++i, ++idx)
    {
        shader_addline(buffer, "dir = ffp_light[%u].position.xyz - ec_pos.xyz;\n", idx);
        shader_addline(buffer, "dst.z = dot(dir, dir);\n");
        shader_addline(buffer, "dst.y = sqrt(dst.z);\n");
        shader_addline(buffer, "dst.x = 1.0;\n");
        if (legacy_lighting)
        {
            shader_addline(buffer, "dst.y = (ffp_light[%u].range - dst.y) / ffp_light[%u].range;\n", idx, idx);
            shader_addline(buffer, "dst.z = dst.y * dst.y;\n");
            shader_addline(buffer, "if (dst.y > 0.0)\n{\n");
        }
        else
        {
            shader_addline(buffer, "if (dst.y <= ffp_light[%u].range)\n{\n", idx);
        }
        shader_addline(buffer, "dir = ffp_normalize(dir);\n");
        shader_addline(buffer, "t = dot(-dir, ffp_normalize(ffp_light[%u].direction));\n", idx);
        shader_addline(buffer, "if (t > ffp_light[%u].cos_htheta) att = 1.0;\n", idx);
        shader_addline(buffer, "else if (t <= ffp_light[%u].cos_hphi) att = 0.0;\n", idx);
        shader_addline(buffer, "else att = pow((t - ffp_light[%u].cos_hphi)"
                " / (ffp_light[%u].cos_htheta - ffp_light[%u].cos_hphi), ffp_light[%u].falloff);\n",
                idx, idx, idx, idx);
        if (legacy_lighting)
            shader_addline(buffer, "att *= dot(dst.xyz, vec3(ffp_light[%u].c_att,"
                    " ffp_light[%u].l_att, ffp_light[%u].q_att));\n",
                    idx, idx, idx);
        else
            shader_addline(buffer, "att /= dot(dst.xyz, vec3(ffp_light[%u].c_att,"
                    " ffp_light[%u].l_att, ffp_light[%u].q_att));\n",
                    idx, idx, idx);
        shader_addline(buffer, "ambient += ffp_light[%u].ambient.xyz * att;\n", idx);
        if (!settings->normal)
        {
            shader_addline(buffer, "}\n");
            continue;
        }
        shader_glsl_ffp_vertex_lighting_footer(buffer, settings, idx, legacy_lighting);
        shader_addline(buffer, "}\n");
    }

    for (i = 0; i < settings->directional_light_count; ++i, ++idx)
    {
        shader_addline(buffer, "ambient += ffp_light[%u].ambient.xyz;\n", idx);
        if (!settings->normal)
            continue;
        shader_addline(buffer, "att = 1.0;\n");
        shader_addline(buffer, "dir = ffp_normalize(ffp_light[%u].direction.xyz);\n", idx);
        shader_glsl_ffp_vertex_lighting_footer(buffer, settings, idx, legacy_lighting);
    }

    for (i = 0; i < settings->parallel_point_light_count; ++i, ++idx)
    {
        shader_addline(buffer, "ambient += ffp_light[%u].ambient.xyz;\n", idx);
        if (!settings->normal)
            continue;
        shader_addline(buffer, "att = 1.0;\n");
        shader_addline(buffer, "dir = ffp_normalize(ffp_light[%u].position.xyz);\n", idx);
        shader_glsl_ffp_vertex_lighting_footer(buffer, settings, idx, legacy_lighting);
    }

    shader_addline(buffer, "ffp_varying_diffuse.xyz = %s.xyz * ambient + %s.xyz * diffuse + %s.xyz;\n",
            ambient, diffuse, emissive);
    shader_addline(buffer, "ffp_varying_diffuse.w = %s.w;\n", diffuse);
    if (settings->specular_enable)
        shader_addline(buffer, "ffp_varying_specular = %s * specular;\n", specular);
    else
        shader_addline(buffer, "ffp_varying_specular = ffp_attrib_specular;\n");
}

/* Context activation is done by the caller. */
static GLuint shader_glsl_generate_ffp_vertex_shader(struct shader_glsl_priv *priv,
        const struct wined3d_ffp_vs_settings *settings, const struct wined3d_gl_info *gl_info)
{
    static const struct attrib_info
    {
        const char type[6];
        const char name[24];
    }
    attrib_info[] =
    {
        {"vec4", "ffp_attrib_position"},        /* WINED3D_FFP_POSITION */
        {"vec4", "ffp_attrib_blendweight"},     /* WINED3D_FFP_BLENDWEIGHT */
        /* TODO: Indexed vertex blending */
        {"float", ""},                          /* WINED3D_FFP_BLENDINDICES */
        {"vec3", "ffp_attrib_normal"},          /* WINED3D_FFP_NORMAL */
        {"float", "ffp_attrib_psize"},          /* WINED3D_FFP_PSIZE */
        {"vec4", "ffp_attrib_diffuse"},         /* WINED3D_FFP_DIFFUSE */
        {"vec4", "ffp_attrib_specular"},        /* WINED3D_FFP_SPECULAR */
    };
    const BOOL legacy_syntax = needs_legacy_glsl_syntax(gl_info);
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    BOOL output_legacy_fogcoord = legacy_syntax;
    BOOL legacy_lighting = priv->legacy_lighting;
    GLuint shader_obj;
    unsigned int i;

    string_buffer_clear(buffer);

    shader_glsl_add_version_declaration(buffer, gl_info);

    if (shader_glsl_use_explicit_attrib_location(gl_info))
        shader_addline(buffer, "#extension GL_ARB_explicit_attrib_location : enable\n");

    shader_addline(buffer, "invariant gl_Position;\n");

    for (i = 0; i < WINED3D_FFP_ATTRIBS_COUNT; ++i)
    {
        const char *type = i < ARRAY_SIZE(attrib_info) ? attrib_info[i].type : "vec4";

        if (shader_glsl_use_explicit_attrib_location(gl_info))
            shader_addline(buffer, "layout(location = %u) ", i);
        shader_addline(buffer, "%s %s vs_in%u;\n", get_attribute_keyword(gl_info), type, i);
    }
    shader_addline(buffer, "\n");

    shader_addline(buffer, "uniform mat4 ffp_modelview_matrix[%u];\n", MAX_VERTEX_BLENDS);
    shader_addline(buffer, "uniform mat4 ffp_projection_matrix;\n");
    shader_addline(buffer, "uniform mat4 ffp_normal_matrix;\n");
    shader_addline(buffer, "uniform mat4 ffp_texture_matrix[%u];\n", WINED3D_MAX_FFP_TEXTURES);

    shader_addline(buffer, "uniform struct\n{\n");
    shader_addline(buffer, "    vec4 emissive;\n");
    shader_addline(buffer, "    vec4 ambient;\n");
    shader_addline(buffer, "    vec4 diffuse;\n");
    shader_addline(buffer, "    vec4 specular;\n");
    shader_addline(buffer, "    float shininess;\n");
    shader_addline(buffer, "} ffp_material;\n");

    shader_addline(buffer, "uniform vec3 ffp_light_ambient;\n");
    shader_addline(buffer, "uniform struct\n{\n");
    shader_addline(buffer, "    vec4 diffuse;\n");
    shader_addline(buffer, "    vec4 specular;\n");
    shader_addline(buffer, "    vec4 ambient;\n");
    shader_addline(buffer, "    vec4 position;\n");
    shader_addline(buffer, "    vec3 direction;\n");
    shader_addline(buffer, "    float range;\n");
    shader_addline(buffer, "    float falloff;\n");
    shader_addline(buffer, "    float c_att;\n");
    shader_addline(buffer, "    float l_att;\n");
    shader_addline(buffer, "    float q_att;\n");
    shader_addline(buffer, "    float cos_htheta;\n");
    shader_addline(buffer, "    float cos_hphi;\n");
    shader_addline(buffer, "} ffp_light[%u];\n", WINED3D_MAX_ACTIVE_LIGHTS);

    if (settings->point_size)
    {
        shader_addline(buffer, "uniform struct\n{\n");
        shader_addline(buffer, "    float size;\n");
        shader_addline(buffer, "    float size_min;\n");
        shader_addline(buffer, "    float size_max;\n");
        shader_addline(buffer, "    float c_att;\n");
        shader_addline(buffer, "    float l_att;\n");
        shader_addline(buffer, "    float q_att;\n");
        shader_addline(buffer, "} ffp_point;\n");
    }

    if (legacy_syntax)
    {
        shader_addline(buffer, "vec4 ffp_varying_diffuse;\n");
        shader_addline(buffer, "vec4 ffp_varying_specular;\n");
        shader_addline(buffer, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
        shader_addline(buffer, "float ffp_varying_fogcoord;\n");
    }
    else
    {
        if (settings->clipping)
            shader_addline(buffer, "uniform vec4 clip_planes[%u];\n", gl_info->limits.user_clip_distances);

        declare_out_varying(gl_info, buffer, settings->flatshading, "vec4 ffp_varying_diffuse;\n");
        declare_out_varying(gl_info, buffer, settings->flatshading, "vec4 ffp_varying_specular;\n");
        declare_out_varying(gl_info, buffer, FALSE, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
        declare_out_varying(gl_info, buffer, FALSE, "float ffp_varying_fogcoord;\n");
    }

    shader_addline(buffer, "\nvec3 ffp_normalize(vec3 n)\n{\n");
    shader_addline(buffer, "    float lensq = dot(n, n);\n");
    shader_addline(buffer, "    return lensq == 0.0 ? n : (n * inversesqrt(lensq));\n");
    shader_addline(buffer, "}\n");

    shader_addline(buffer, "\nvoid main()\n{\n");
    shader_addline(buffer, "float m;\n");
    shader_addline(buffer, "vec3 r;\n");

    for (i = 0; i < ARRAY_SIZE(attrib_info); ++i)
    {
        if (attrib_info[i].name[0])
            shader_addline(buffer, "%s %s = vs_in%u%s;\n", attrib_info[i].type, attrib_info[i].name,
                    i, settings->swizzle_map & (1u << i) ? ".zyxw" : "");
    }
    for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
    {
        unsigned int coord_idx = settings->texgen[i] & 0x0000ffff;
        if ((settings->texgen[i] & 0xffff0000) == WINED3DTSS_TCI_PASSTHRU
                && settings->texcoords & (1u << i))
            shader_addline(buffer, "vec4 ffp_attrib_texcoord%u = vs_in%u;\n", i, coord_idx + WINED3D_FFP_TEXCOORD0);
    }

    shader_addline(buffer, "ffp_attrib_blendweight[%u] = 1.0;\n", settings->vertexblends);

    if (settings->transformed)
    {
        shader_addline(buffer, "vec4 ec_pos = vec4(ffp_attrib_position.xyz, 1.0);\n");
        shader_addline(buffer, "gl_Position = ffp_projection_matrix * ec_pos;\n");
        shader_addline(buffer, "if (ffp_attrib_position.w != 0.0) gl_Position /= ffp_attrib_position.w;\n");
    }
    else
    {
        for (i = 0; i < settings->vertexblends; ++i)
            shader_addline(buffer, "ffp_attrib_blendweight[%u] -= ffp_attrib_blendweight[%u];\n", settings->vertexblends, i);

        shader_addline(buffer, "vec4 ec_pos = vec4(0.0);\n");
        for (i = 0; i < settings->vertexblends + 1; ++i)
            shader_addline(buffer, "ec_pos += ffp_attrib_blendweight[%u] * (ffp_modelview_matrix[%u] * vec4(ffp_attrib_position.xyz, 1.0));\n", i, i);

        shader_addline(buffer, "gl_Position = ffp_projection_matrix * ec_pos;\n");
        if (settings->clipping)
        {
            if (legacy_syntax)
                shader_addline(buffer, "gl_ClipVertex = ec_pos;\n");
            else
                for (i = 0; i < gl_info->limits.user_clip_distances; ++i)
                    shader_addline(buffer, "gl_ClipDistance[%u] = dot(ec_pos, clip_planes[%u]);\n", i, i);
        }
        shader_addline(buffer, "ec_pos /= ec_pos.w;\n");
    }

    shader_addline(buffer, "vec3 normal = vec3(0.0);\n");
    if (settings->normal)
    {
        if (!settings->vertexblends)
        {
            if (settings->transformed)
                shader_addline(buffer, "normal = ffp_attrib_normal;\n");
            else
                shader_addline(buffer, "normal = mat3(ffp_normal_matrix) * ffp_attrib_normal;\n");
        }
        else
        {
            for (i = 0; i < settings->vertexblends + 1; ++i)
            {
                if (settings->transformed)
                    shader_addline(buffer, "normal += ffp_attrib_blendweight[%u] * ffp_attrib_normal;\n", i);
                else
                    shader_addline(buffer, "normal += ffp_attrib_blendweight[%u] * (mat3(ffp_modelview_matrix[%u]) * ffp_attrib_normal);\n", i, i);
            }
        }

        if (settings->normalize)
            shader_addline(buffer, "normal = ffp_normalize(normal);\n");
    }

    shader_glsl_ffp_vertex_lighting(buffer, settings, legacy_lighting);
    if (legacy_syntax)
    {
        shader_addline(buffer, "gl_FrontColor = ffp_varying_diffuse;\n");
        shader_addline(buffer, "gl_FrontSecondaryColor = ffp_varying_specular;\n");
    }
    else
    {
        shader_addline(buffer, "ffp_varying_diffuse = clamp(ffp_varying_diffuse, 0.0, 1.0);\n");
        shader_addline(buffer, "ffp_varying_specular = clamp(ffp_varying_specular, 0.0, 1.0);\n");
    }

    for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
    {
        struct wined3d_string_buffer *texcoord = string_buffer_get(&priv->string_buffers);
        bool output_texcoord = true;

        if (!settings->transformed)
            shader_addline(texcoord, "ffp_texture_matrix[%u] * ", i);

        switch (settings->texgen[i] & 0xffff0000)
        {
            case WINED3DTSS_TCI_PASSTHRU:
                if (settings->texcoords & (1u << i))
                    shader_addline(texcoord, "ffp_attrib_texcoord%u", i);
                else if (shader_glsl_full_ffp_varyings(gl_info))
                    shader_addline(texcoord, "vec4(0.0)");
                else
                    output_texcoord = false;
                break;

            case WINED3DTSS_TCI_CAMERASPACENORMAL:
                shader_addline(texcoord, "vec4(normal, 1.0)");
                break;

            case WINED3DTSS_TCI_CAMERASPACEPOSITION:
                shader_addline(texcoord, "ec_pos");
                break;

            case WINED3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR:
                shader_addline(texcoord, "vec4(reflect(ffp_normalize(ec_pos.xyz), normal), 1.0)");
                break;

            case WINED3DTSS_TCI_SPHEREMAP:
                shader_addline(buffer, "r = reflect(ffp_normalize(ec_pos.xyz), normal);\n");
                shader_addline(buffer, "m = 2.0 * length(vec3(r.x, r.y, r.z - 1.0));\n");
                shader_addline(texcoord, "vec4(r.x / m + 0.5, r.y / m + 0.5, 0.0, 1.0)");
                break;

            default:
                ERR("Unhandled texgen %#x.\n", settings->texgen[i]);
                break;
        }
        if (output_texcoord)
        {
            shader_addline(buffer, "ffp_varying_texcoord[%u] = %s;\n", i, texcoord->buffer);
            if (legacy_syntax)
                shader_addline(buffer, "gl_TexCoord[%u] = ffp_varying_texcoord[%u];\n", i, i);
        }
        string_buffer_release(&priv->string_buffers, texcoord);
    }

    switch (settings->fog_mode)
    {
        case WINED3D_FFP_VS_FOG_OFF:
            output_legacy_fogcoord = FALSE;
            break;

        case WINED3D_FFP_VS_FOG_FOGCOORD:
            shader_addline(buffer, "ffp_varying_fogcoord = ffp_attrib_specular.w;\n");
            break;

        case WINED3D_FFP_VS_FOG_RANGE:
            shader_addline(buffer, "ffp_varying_fogcoord = length(ec_pos.xyz);\n");
            break;

        case WINED3D_FFP_VS_FOG_DEPTH:
            if (settings->ortho_fog)
            {
                if (gl_info->supported[ARB_CLIP_CONTROL])
                    shader_addline(buffer, "ffp_varying_fogcoord = gl_Position.z;\n");
                else
                    /* Need to undo the [0.0 - 1.0] -> [-1.0 - 1.0] transformation from D3D to GL coordinates. */
                    shader_addline(buffer, "ffp_varying_fogcoord = gl_Position.z * 0.5 + 0.5;\n");
            }
            else if (settings->transformed)
            {
                shader_addline(buffer, "ffp_varying_fogcoord = ec_pos.z;\n");
            }
            else
            {
                shader_addline(buffer, "ffp_varying_fogcoord = abs(ec_pos.z);\n");
            }
            break;

        default:
            ERR("Unhandled fog mode %#x.\n", settings->fog_mode);
            break;
    }
    if (output_legacy_fogcoord)
        shader_addline(buffer, "gl_FogFragCoord = ffp_varying_fogcoord;\n");

    if (settings->point_size)
    {
        shader_addline(buffer, "gl_PointSize = %s / sqrt(ffp_point.c_att"
                " + ffp_point.l_att * length(ec_pos.xyz)"
                " + ffp_point.q_att * dot(ec_pos.xyz, ec_pos.xyz));\n",
                settings->per_vertex_point_size ? "ffp_attrib_psize" : "ffp_point.size");
        shader_addline(buffer, "gl_PointSize = clamp(gl_PointSize, ffp_point.size_min, ffp_point.size_max);\n");
    }

    shader_addline(buffer, "}\n");

    shader_obj = GL_EXTCALL(glCreateShader(GL_VERTEX_SHADER));
    shader_glsl_compile(gl_info, shader_obj, buffer->buffer);

    return shader_obj;
}

static const char *shader_glsl_get_ffp_fragment_op_arg(struct wined3d_string_buffer *buffer,
        unsigned int argnum, unsigned int stage, DWORD arg)
{
    const char *ret;

    if (arg == ARG_UNUSED)
        return "<unused arg>";

    switch (arg & WINED3DTA_SELECTMASK)
    {
        case WINED3DTA_DIFFUSE:
            ret = "ffp_varying_diffuse";
            break;

        case WINED3DTA_CURRENT:
            ret = "ret";
            break;

        case WINED3DTA_TEXTURE:
            switch (stage)
            {
                case 0: ret = "tex0"; break;
                case 1: ret = "tex1"; break;
                case 2: ret = "tex2"; break;
                case 3: ret = "tex3"; break;
                case 4: ret = "tex4"; break;
                case 5: ret = "tex5"; break;
                case 6: ret = "tex6"; break;
                case 7: ret = "tex7"; break;
                default:
                    ret = "<invalid texture>";
                    break;
            }
            break;

        case WINED3DTA_TFACTOR:
            ret = "tex_factor";
            break;

        case WINED3DTA_SPECULAR:
            ret = "ffp_varying_specular";
            break;

        case WINED3DTA_TEMP:
            ret = "temp_reg";
            break;

        case WINED3DTA_CONSTANT:
            switch (stage)
            {
                case 0: ret = "tss_const0"; break;
                case 1: ret = "tss_const1"; break;
                case 2: ret = "tss_const2"; break;
                case 3: ret = "tss_const3"; break;
                case 4: ret = "tss_const4"; break;
                case 5: ret = "tss_const5"; break;
                case 6: ret = "tss_const6"; break;
                case 7: ret = "tss_const7"; break;
                default:
                    ret = "<invalid constant>";
                    break;
            }
            break;

        default:
            return "<unhandled arg>";
    }

    if (arg & WINED3DTA_COMPLEMENT)
    {
        shader_addline(buffer, "arg%u = vec4(1.0) - %s;\n", argnum, ret);
        if (argnum == 0)
            ret = "arg0";
        else if (argnum == 1)
            ret = "arg1";
        else if (argnum == 2)
            ret = "arg2";
    }

    if (arg & WINED3DTA_ALPHAREPLICATE)
    {
        shader_addline(buffer, "arg%u = vec4(%s.w);\n", argnum, ret);
        if (argnum == 0)
            ret = "arg0";
        else if (argnum == 1)
            ret = "arg1";
        else if (argnum == 2)
            ret = "arg2";
    }

    return ret;
}

static void shader_glsl_ffp_fragment_op(struct wined3d_string_buffer *buffer, unsigned int stage, BOOL color,
        BOOL alpha, BOOL tmp_dst, unsigned int op, DWORD dw_arg0, DWORD dw_arg1, DWORD dw_arg2)
{
    const char *dstmask, *dstreg, *arg0, *arg1, *arg2;

    if (color && alpha)
        dstmask = "";
    else if (color)
        dstmask = ".xyz";
    else
        dstmask = ".w";

    dstreg = tmp_dst ? "temp_reg" : "ret";

    arg0 = shader_glsl_get_ffp_fragment_op_arg(buffer, 0, stage, dw_arg0);
    arg1 = shader_glsl_get_ffp_fragment_op_arg(buffer, 1, stage, dw_arg1);
    arg2 = shader_glsl_get_ffp_fragment_op_arg(buffer, 2, stage, dw_arg2);

    switch (op)
    {
        case WINED3D_TOP_DISABLE:
            break;

        case WINED3D_TOP_SELECT_ARG1:
            shader_addline(buffer, "%s%s = %s%s;\n", dstreg, dstmask, arg1, dstmask);
            break;

        case WINED3D_TOP_SELECT_ARG2:
            shader_addline(buffer, "%s%s = %s%s;\n", dstreg, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_MODULATE:
            shader_addline(buffer, "%s%s = %s%s * %s%s;\n", dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_MODULATE_4X:
            shader_addline(buffer, "%s%s = clamp(%s%s * %s%s * 4.0, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_MODULATE_2X:
            shader_addline(buffer, "%s%s = clamp(%s%s * %s%s * 2.0, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_ADD:
            shader_addline(buffer, "%s%s = clamp(%s%s + %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_ADD_SIGNED:
            shader_addline(buffer, "%s%s = clamp(%s%s + (%s - vec4(0.5))%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_ADD_SIGNED_2X:
            shader_addline(buffer, "%s%s = clamp((%s%s + (%s - vec4(0.5))%s) * 2.0, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_SUBTRACT:
            shader_addline(buffer, "%s%s = clamp(%s%s - %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask);
            break;

        case WINED3D_TOP_ADD_SMOOTH:
            shader_addline(buffer, "%s%s = clamp((vec4(1.0) - %s)%s * %s%s + %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask, arg1, dstmask);
            break;

        case WINED3D_TOP_BLEND_DIFFUSE_ALPHA:
            arg0 = shader_glsl_get_ffp_fragment_op_arg(buffer, 0, stage, WINED3DTA_DIFFUSE);
            shader_addline(buffer, "%s%s = mix(%s%s, %s%s, %s.w);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, dstmask, arg0);
            break;

        case WINED3D_TOP_BLEND_TEXTURE_ALPHA:
            arg0 = shader_glsl_get_ffp_fragment_op_arg(buffer, 0, stage, WINED3DTA_TEXTURE);
            shader_addline(buffer, "%s%s = mix(%s%s, %s%s, %s.w);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, dstmask, arg0);
            break;

        case WINED3D_TOP_BLEND_FACTOR_ALPHA:
            arg0 = shader_glsl_get_ffp_fragment_op_arg(buffer, 0, stage, WINED3DTA_TFACTOR);
            shader_addline(buffer, "%s%s = mix(%s%s, %s%s, %s.w);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, dstmask, arg0);
            break;

        case WINED3D_TOP_BLEND_TEXTURE_ALPHA_PM:
            arg0 = shader_glsl_get_ffp_fragment_op_arg(buffer, 0, stage, WINED3DTA_TEXTURE);
            shader_addline(buffer, "%s%s = clamp(%s%s * (1.0 - %s.w) + %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg2, dstmask, arg0, arg1, dstmask);
            break;

        case WINED3D_TOP_BLEND_CURRENT_ALPHA:
            arg0 = shader_glsl_get_ffp_fragment_op_arg(buffer, 0, stage, WINED3DTA_CURRENT);
            shader_addline(buffer, "%s%s = mix(%s%s, %s%s, %s.w);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, dstmask, arg0);
            break;

        case WINED3D_TOP_MODULATE_ALPHA_ADD_COLOR:
            shader_addline(buffer, "%s%s = clamp(%s%s * %s.w + %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, arg1, dstmask);
            break;

        case WINED3D_TOP_MODULATE_COLOR_ADD_ALPHA:
            shader_addline(buffer, "%s%s = clamp(%s%s * %s%s + %s.w, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask, arg1);
            break;

        case WINED3D_TOP_MODULATE_INVALPHA_ADD_COLOR:
            shader_addline(buffer, "%s%s = clamp(%s%s * (1.0 - %s.w) + %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, arg1, dstmask);
            break;
        case WINED3D_TOP_MODULATE_INVCOLOR_ADD_ALPHA:
            shader_addline(buffer, "%s%s = clamp((vec4(1.0) - %s)%s * %s%s + %s.w, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask, arg1);
            break;

        case WINED3D_TOP_BUMPENVMAP:
        case WINED3D_TOP_BUMPENVMAP_LUMINANCE:
            /* These are handled in the first pass, nothing to do. */
            break;

        case WINED3D_TOP_DOTPRODUCT3:
            shader_addline(buffer, "%s%s = vec4(clamp(dot(%s.xyz - 0.5, %s.xyz - 0.5) * 4.0, 0.0, 1.0))%s;\n",
                    dstreg, dstmask, arg1, arg2, dstmask);
            break;

        case WINED3D_TOP_MULTIPLY_ADD:
            shader_addline(buffer, "%s%s = clamp(%s%s * %s%s + %s%s, 0.0, 1.0);\n",
                    dstreg, dstmask, arg1, dstmask, arg2, dstmask, arg0, dstmask);
            break;

        case WINED3D_TOP_LERP:
            /* MSDN isn't quite right here. */
            shader_addline(buffer, "%s%s = mix(%s%s, %s%s, %s%s);\n",
                    dstreg, dstmask, arg2, dstmask, arg1, dstmask, arg0, dstmask);
            break;

        default:
            FIXME("Unhandled operation %#x.\n", op);
            break;
    }
}

/* Context activation is done by the caller. */
static GLuint shader_glsl_generate_ffp_fragment_shader(struct shader_glsl_priv *priv,
        const struct ffp_frag_settings *settings, const struct wined3d_context_gl *context_gl)
{
    struct wined3d_string_buffer *tex_reg_name = string_buffer_get(&priv->string_buffers);
    enum wined3d_cmp_func alpha_test_func = settings->alpha_test_func + 1;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    BYTE lum_map = 0, bump_map = 0, tex_map = 0, tss_const_map = 0;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const BOOL legacy_syntax = needs_legacy_glsl_syntax(gl_info);
    BOOL tempreg_used = FALSE, tfactor_used = FALSE;
    GLuint shader_id;
    DWORD arg0, arg1, arg2;
    unsigned int stage;

    string_buffer_clear(buffer);

    /* Find out which textures are read */
    for (stage = 0; stage < WINED3D_MAX_FFP_TEXTURES; ++stage)
    {
        if (settings->op[stage].cop == WINED3D_TOP_DISABLE)
            break;

        arg0 = settings->op[stage].carg0 & WINED3DTA_SELECTMASK;
        arg1 = settings->op[stage].carg1 & WINED3DTA_SELECTMASK;
        arg2 = settings->op[stage].carg2 & WINED3DTA_SELECTMASK;

        if (arg0 == WINED3DTA_TEXTURE || arg1 == WINED3DTA_TEXTURE || arg2 == WINED3DTA_TEXTURE
                || (stage == 0 && settings->color_key_enabled))
            tex_map |= 1u << stage;
        if (arg0 == WINED3DTA_TFACTOR || arg1 == WINED3DTA_TFACTOR || arg2 == WINED3DTA_TFACTOR)
            tfactor_used = TRUE;
        if (arg0 == WINED3DTA_TEMP || arg1 == WINED3DTA_TEMP || arg2 == WINED3DTA_TEMP)
            tempreg_used = TRUE;
        if (settings->op[stage].tmp_dst)
            tempreg_used = TRUE;
        if (arg0 == WINED3DTA_CONSTANT || arg1 == WINED3DTA_CONSTANT || arg2 == WINED3DTA_CONSTANT)
            tss_const_map |= 1u << stage;

        switch (settings->op[stage].cop)
        {
            case WINED3D_TOP_BUMPENVMAP_LUMINANCE:
                lum_map |= 1u << stage;
                /* fall through */
            case WINED3D_TOP_BUMPENVMAP:
                bump_map |= 1u << stage;
                /* fall through */
            case WINED3D_TOP_BLEND_TEXTURE_ALPHA:
            case WINED3D_TOP_BLEND_TEXTURE_ALPHA_PM:
                tex_map |= 1u << stage;
                break;

            case WINED3D_TOP_BLEND_FACTOR_ALPHA:
                tfactor_used = TRUE;
                break;

            default:
                break;
        }

        if (settings->op[stage].aop == WINED3D_TOP_DISABLE)
            continue;

        arg0 = settings->op[stage].aarg0 & WINED3DTA_SELECTMASK;
        arg1 = settings->op[stage].aarg1 & WINED3DTA_SELECTMASK;
        arg2 = settings->op[stage].aarg2 & WINED3DTA_SELECTMASK;

        if (arg0 == WINED3DTA_TEXTURE || arg1 == WINED3DTA_TEXTURE || arg2 == WINED3DTA_TEXTURE)
            tex_map |= 1u << stage;
        if (arg0 == WINED3DTA_TFACTOR || arg1 == WINED3DTA_TFACTOR || arg2 == WINED3DTA_TFACTOR)
            tfactor_used = TRUE;
        if (arg0 == WINED3DTA_TEMP || arg1 == WINED3DTA_TEMP || arg2 == WINED3DTA_TEMP)
            tempreg_used = TRUE;
        if (arg0 == WINED3DTA_CONSTANT || arg1 == WINED3DTA_CONSTANT || arg2 == WINED3DTA_CONSTANT)
            tss_const_map |= 1u << stage;
    }

    shader_glsl_add_version_declaration(buffer, gl_info);

    if (shader_glsl_use_explicit_attrib_location(gl_info))
        shader_addline(buffer, "#extension GL_ARB_explicit_attrib_location : enable\n");
    if (gl_info->supported[ARB_SHADING_LANGUAGE_420PACK])
        shader_addline(buffer, "#extension GL_ARB_shading_language_420pack : enable\n");

    if (!use_legacy_fragment_output(gl_info))
    {
        shader_addline(buffer, "vec4 ps_out[1];\n");
        if (shader_glsl_use_explicit_attrib_location(gl_info))
            shader_addline(buffer, "layout(location = 0) ");
        shader_addline(buffer, "out vec4 color_out0;\n");
    }

    shader_addline(buffer, "vec4 tmp0, tmp1;\n");
    shader_addline(buffer, "vec4 ret;\n");
    if (tempreg_used || settings->sRGB_write)
        shader_addline(buffer, "vec4 temp_reg = vec4(0.0);\n");
    shader_addline(buffer, "vec4 arg0, arg1, arg2;\n");

    for (stage = 0; stage < WINED3D_MAX_FFP_TEXTURES; ++stage)
    {
        const char *sampler_type;

        if (tss_const_map & (1u << stage))
            shader_addline(buffer, "uniform vec4 tss_const%u;\n", stage);

        if (!(tex_map & (1u << stage)))
            continue;

        switch (settings->op[stage].tex_type)
        {
            case WINED3D_GL_RES_TYPE_TEX_1D:
                sampler_type = "1D";
                break;
            case WINED3D_GL_RES_TYPE_TEX_2D:
                sampler_type = "2D";
                break;
            case WINED3D_GL_RES_TYPE_TEX_3D:
                sampler_type = "3D";
                break;
            case WINED3D_GL_RES_TYPE_TEX_CUBE:
                sampler_type = "Cube";
                break;
            default:
                FIXME("Unhandled sampler type %#x.\n", settings->op[stage].tex_type);
                sampler_type = NULL;
                break;
        }
        if (sampler_type)
        {
            if (shader_glsl_use_layout_binding_qualifier(gl_info))
                shader_glsl_append_sampler_binding_qualifier(buffer, &context_gl->c, NULL, stage);
            shader_addline(buffer, "uniform sampler%s ps_sampler%u;\n", sampler_type, stage);
        }

        shader_addline(buffer, "vec4 tex%u;\n", stage);

        if (!(bump_map & (1u << stage)))
            continue;
        shader_addline(buffer, "uniform mat2 bumpenv_mat%u;\n", stage);

        if (!(lum_map & (1u << stage)))
            continue;
        shader_addline(buffer, "uniform float bumpenv_lum_scale%u;\n", stage);
        shader_addline(buffer, "uniform float bumpenv_lum_offset%u;\n", stage);
    }
    if (tfactor_used)
        shader_addline(buffer, "uniform vec4 tex_factor;\n");
    if (settings->color_key_enabled)
        shader_addline(buffer, "uniform vec4 color_key[2];\n");
    shader_addline(buffer, "uniform vec4 specular_enable;\n");

    if (settings->sRGB_write)
    {
        shader_addline(buffer, "const vec4 srgb_const0 = ");
        shader_glsl_append_imm_vec(buffer, &wined3d_srgb_const[0].x, 4, gl_info);
        shader_addline(buffer, ";\n");
        shader_addline(buffer, "const vec4 srgb_const1 = ");
        shader_glsl_append_imm_vec(buffer, &wined3d_srgb_const[1].x, 4, gl_info);
        shader_addline(buffer, ";\n");
    }

    shader_addline(buffer, "uniform struct\n{\n");
    shader_addline(buffer, "    vec4 color;\n");
    shader_addline(buffer, "    float density;\n");
    shader_addline(buffer, "    float end;\n");
    shader_addline(buffer, "    float scale;\n");
    shader_addline(buffer, "} ffp_fog;\n");

    if (alpha_test_func != WINED3D_CMP_ALWAYS)
        shader_addline(buffer, "uniform float alpha_test_ref;\n");

    if (legacy_syntax)
    {
        shader_addline(buffer, "vec4 ffp_varying_diffuse;\n");
        shader_addline(buffer, "vec4 ffp_varying_specular;\n");
        shader_addline(buffer, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
        shader_addline(buffer, "vec4 ffp_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
        shader_addline(buffer, "float ffp_varying_fogcoord;\n");
    }
    else
    {
        declare_in_varying(gl_info, buffer, settings->flatshading, "vec4 ffp_varying_diffuse;\n");
        declare_in_varying(gl_info, buffer, settings->flatshading, "vec4 ffp_varying_specular;\n");
        declare_in_varying(gl_info, buffer, FALSE, "vec4 ffp_varying_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
        shader_addline(buffer, "vec4 ffp_texcoord[%u];\n", WINED3D_MAX_FFP_TEXTURES);
        declare_in_varying(gl_info, buffer, FALSE, "float ffp_varying_fogcoord;\n");
    }

    shader_addline(buffer, "void main()\n{\n");

    if (legacy_syntax)
    {
        shader_addline(buffer, "ffp_varying_diffuse = gl_Color;\n");
        shader_addline(buffer, "ffp_varying_specular = gl_SecondaryColor;\n");
    }

    for (stage = 0; stage < WINED3D_MAX_FFP_TEXTURES; ++stage)
    {
        if (tex_map & (1u << stage))
        {
            if (settings->pointsprite)
                shader_addline(buffer, "ffp_texcoord[%u] = vec4(gl_PointCoord.xy, 0.0, 0.0);\n", stage);
            else if (settings->texcoords_initialized & (1u << stage))
                shader_addline(buffer, "ffp_texcoord[%u] = %s[%u];\n",
                        stage, legacy_syntax ? "gl_TexCoord" : "ffp_varying_texcoord", stage);
            else
                shader_addline(buffer, "ffp_texcoord[%u] = vec4(0.0);\n", stage);
        }
    }

    if (legacy_syntax && settings->fog != WINED3D_FFP_PS_FOG_OFF)
        shader_addline(buffer, "ffp_varying_fogcoord = gl_FogFragCoord;\n");

    /* Generate texture sampling instructions */
    for (stage = 0; stage < WINED3D_MAX_FFP_TEXTURES && settings->op[stage].cop != WINED3D_TOP_DISABLE; ++stage)
    {
        const char *texture_function, *coord_mask;
        BOOL proj = settings->op[stage].projected;

        if (!(tex_map & (1u << stage)))
            continue;

        if (settings->op[stage].tex_type == WINED3D_GL_RES_TYPE_TEX_CUBE)
            proj = FALSE;

        switch (settings->op[stage].tex_type)
        {
            case WINED3D_GL_RES_TYPE_TEX_1D:
                texture_function = "texture1D";
                coord_mask = "x";
                break;
            case WINED3D_GL_RES_TYPE_TEX_2D:
                texture_function = "texture2D";
                coord_mask = "xy";
                break;
            case WINED3D_GL_RES_TYPE_TEX_3D:
                texture_function = "texture3D";
                coord_mask = "xyz";
                break;
            case WINED3D_GL_RES_TYPE_TEX_CUBE:
                texture_function = "textureCube";
                coord_mask = "xyz";
                break;
            default:
                FIXME("Unhandled texture type %#x.\n", settings->op[stage].tex_type);
                texture_function = "";
                coord_mask = "xyzw";
                proj = FALSE;
                break;
        }
        if (!legacy_syntax)
            texture_function = "texture";

        if (stage > 0
                && (settings->op[stage - 1].cop == WINED3D_TOP_BUMPENVMAP
                || settings->op[stage - 1].cop == WINED3D_TOP_BUMPENVMAP_LUMINANCE))
        {
            shader_addline(buffer, "ret.xy = bumpenv_mat%u * tex%u.xy;\n", stage - 1, stage - 1);

            /* With projective textures, texbem only divides the static
             * texture coordinate, not the displacement, so multiply the
             * displacement with the dividing parameter before passing it to
             * TXP. */
            if (settings->op[stage].projected)
            {
                shader_addline(buffer, "ret.xy = (ret.xy * ffp_texcoord[%u].w) + ffp_texcoord[%u].xy;\n",
                        stage, stage);
                shader_addline(buffer, "ret.zw = ffp_texcoord[%u].ww;\n", stage);
            }
            else
            {
                shader_addline(buffer, "ret = ffp_texcoord[%u] + ret.xyxy;\n", stage);
            }

            shader_addline(buffer, "tex%u = %s%s(ps_sampler%u, ret.%s%s);\n",
                    stage, texture_function, proj ? "Proj" : "", stage, coord_mask, proj ? "w" : "");

            if (settings->op[stage - 1].cop == WINED3D_TOP_BUMPENVMAP_LUMINANCE)
                shader_addline(buffer, "tex%u *= clamp(tex%u.z * bumpenv_lum_scale%u + bumpenv_lum_offset%u, 0.0, 1.0);\n",
                        stage, stage - 1, stage - 1, stage - 1);
        }
        else
        {
            shader_addline(buffer, "tex%u = %s%s(ps_sampler%u, ffp_texcoord[%u].%s%s);\n",
                    stage, texture_function, proj ? "Proj" : "", stage, stage, coord_mask, proj ? "w" : "");
        }

        string_buffer_sprintf(tex_reg_name, "tex%u", stage);
        shader_glsl_color_correction_ext(buffer, tex_reg_name->buffer, WINED3DSP_WRITEMASK_ALL,
                settings->op[stage].color_fixup);
    }

    if (settings->color_key_enabled)
        shader_glsl_generate_colour_key_test(buffer, "tex0", "color_key[0]", "color_key[1]");

    shader_addline(buffer, "ret = ffp_varying_diffuse;\n");

    /* Generate the main shader */
    for (stage = 0; stage < WINED3D_MAX_FFP_TEXTURES; ++stage)
    {
        BOOL op_equal;

        if (settings->op[stage].cop == WINED3D_TOP_DISABLE)
            break;

        if (settings->op[stage].cop == WINED3D_TOP_SELECT_ARG1
                && settings->op[stage].aop == WINED3D_TOP_SELECT_ARG1)
            op_equal = settings->op[stage].carg1 == settings->op[stage].aarg1;
        else if (settings->op[stage].cop == WINED3D_TOP_SELECT_ARG1
                && settings->op[stage].aop == WINED3D_TOP_SELECT_ARG2)
            op_equal = settings->op[stage].carg1 == settings->op[stage].aarg2;
        else if (settings->op[stage].cop == WINED3D_TOP_SELECT_ARG2
                && settings->op[stage].aop == WINED3D_TOP_SELECT_ARG1)
            op_equal = settings->op[stage].carg2 == settings->op[stage].aarg1;
        else if (settings->op[stage].cop == WINED3D_TOP_SELECT_ARG2
                && settings->op[stage].aop == WINED3D_TOP_SELECT_ARG2)
            op_equal = settings->op[stage].carg2 == settings->op[stage].aarg2;
        else
            op_equal = settings->op[stage].aop == settings->op[stage].cop
                    && settings->op[stage].carg0 == settings->op[stage].aarg0
                    && settings->op[stage].carg1 == settings->op[stage].aarg1
                    && settings->op[stage].carg2 == settings->op[stage].aarg2;

        if (settings->op[stage].aop == WINED3D_TOP_DISABLE)
        {
            shader_glsl_ffp_fragment_op(buffer, stage, TRUE, FALSE, settings->op[stage].tmp_dst,
                    settings->op[stage].cop, settings->op[stage].carg0,
                    settings->op[stage].carg1, settings->op[stage].carg2);
        }
        else if (op_equal)
        {
            shader_glsl_ffp_fragment_op(buffer, stage, TRUE, TRUE, settings->op[stage].tmp_dst,
                    settings->op[stage].cop, settings->op[stage].carg0,
                    settings->op[stage].carg1, settings->op[stage].carg2);
        }
        else if (settings->op[stage].cop != WINED3D_TOP_BUMPENVMAP
                && settings->op[stage].cop != WINED3D_TOP_BUMPENVMAP_LUMINANCE)
        {
            shader_glsl_ffp_fragment_op(buffer, stage, TRUE, FALSE, settings->op[stage].tmp_dst,
                    settings->op[stage].cop, settings->op[stage].carg0,
                    settings->op[stage].carg1, settings->op[stage].carg2);
            shader_glsl_ffp_fragment_op(buffer, stage, FALSE, TRUE, settings->op[stage].tmp_dst,
                    settings->op[stage].aop, settings->op[stage].aarg0,
                    settings->op[stage].aarg1, settings->op[stage].aarg2);
        }
    }

    shader_addline(buffer, "%s[0] = ffp_varying_specular * specular_enable + ret;\n",
            get_fragment_output(gl_info));

    if (settings->sRGB_write)
        shader_glsl_generate_srgb_write_correction(buffer, gl_info);

    shader_glsl_generate_fog_code(buffer, gl_info, settings->fog);

    shader_glsl_generate_alpha_test(buffer, gl_info, alpha_test_func);
    /* WINESKIN: see wined3d_rendertarget_view_alpha_swizzle(). */
    if (!use_legacy_fragment_output(gl_info))
        shader_addline(buffer, "color_out0 = ps_out[0]%s;\n", settings->rt_alpha_swizzle ? ".aaaa" : "");

    shader_addline(buffer, "}\n");

    shader_id = shader_glsl_create_object(priv, gl_info, GL_FRAGMENT_SHADER); /* WINESKIN */
    shader_glsl_compile(gl_info, shader_id, buffer->buffer);

    string_buffer_release(&priv->string_buffers, tex_reg_name);
    return shader_id;
}

static struct glsl_ffp_vertex_shader *shader_glsl_find_ffp_vertex_shader(struct shader_glsl_priv *priv,
        const struct wined3d_gl_info *gl_info, const struct wined3d_ffp_vs_settings *settings)
{
    struct glsl_ffp_vertex_shader *shader;
    const struct wine_rb_entry *entry;

    if ((entry = wine_rb_get(&priv->ffp_vertex_shaders, settings)))
        return WINE_RB_ENTRY_VALUE(entry, struct glsl_ffp_vertex_shader, desc.entry);

    if (!(shader = malloc(sizeof(*shader))))
        return NULL;

    shader->desc.settings = *settings;
    shader->id = shader_glsl_generate_ffp_vertex_shader(priv, settings, gl_info);
    list_init(&shader->linked_programs);
    if (wine_rb_put(&priv->ffp_vertex_shaders, &shader->desc.settings, &shader->desc.entry) == -1)
        ERR("Failed to insert ffp vertex shader.\n");

    return shader;
}

static struct glsl_ffp_fragment_shader *shader_glsl_find_ffp_fragment_shader(struct shader_glsl_priv *priv,
        const struct ffp_frag_settings *args, const struct wined3d_context_gl *context_gl)
{
    struct glsl_ffp_fragment_shader *glsl_desc;
    const struct ffp_frag_desc *desc;

    if ((desc = find_ffp_frag_shader(&priv->ffp_fragment_shaders, args)))
        return CONTAINING_RECORD(desc, struct glsl_ffp_fragment_shader, entry);

    if (!(glsl_desc = malloc(sizeof(*glsl_desc))))
        return NULL;

    glsl_desc->entry.settings = *args;
    glsl_desc->id = shader_glsl_generate_ffp_fragment_shader(priv, args, context_gl);
    list_init(&glsl_desc->linked_programs);
    add_ffp_frag_shader(&priv->ffp_fragment_shaders, &glsl_desc->entry);

    return glsl_desc;
}


static void shader_glsl_init_vs_uniform_locations(const struct wined3d_gl_info *gl_info,
        // struct shader_glsl_priv *priv, GLuint program_id, struct glsl_vs_program *vs, unsigned int vs_c_count)
        struct shader_glsl_priv *priv, GLuint program_id, struct glsl_vs_program *vs, unsigned int vs_c_count,
        uint32_t vs_pool_mask) /* WINESKIN: texture_pool_gl.c */
{
    unsigned int i;
    struct wined3d_string_buffer *name = string_buffer_get(&priv->string_buffers);

    /* WINESKIN: texture_pool_gl.c */
    for (i = 0; i < WINED3D_MAX_POOL_SAMPLERS; ++i)
    {
        vs->pool_location[i] = -1;
        if (!(vs_pool_mask & (1u << i)))
            continue;
        string_buffer_sprintf(name, "vs_pool%u", i);
        vs->pool_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    memset(vs->pool_value, 0, sizeof(vs->pool_value));

    for (i = 0; i < vs_c_count; ++i)
    {
        string_buffer_sprintf(name, "vs_c[%u]", i);
        vs->uniform_f_locations[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    memset(&vs->uniform_f_locations[vs_c_count], 0xff, (WINED3D_MAX_VS_CONSTS_F - vs_c_count) * sizeof(GLuint));

    for (i = 0; i < WINED3D_MAX_CONSTS_I; ++i)
    {
        string_buffer_sprintf(name, "vs_i[%u]", i);
        vs->uniform_i_locations[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }

    for (i = 0; i < WINED3D_MAX_CONSTS_B; ++i)
    {
        string_buffer_sprintf(name, "vs_b[%u]", i);
        vs->uniform_b_locations[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }

    vs->pos_fixup_location = GL_EXTCALL(glGetUniformLocation(program_id, "pos_fixup"));
    vs->base_vertex_id_location = GL_EXTCALL(glGetUniformLocation(program_id, "base_vertex_id"));

    for (i = 0; i < MAX_VERTEX_BLENDS; ++i)
    {
        string_buffer_sprintf(name, "ffp_modelview_matrix[%u]", i);
        vs->modelview_matrix_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    vs->projection_matrix_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_projection_matrix"));
    vs->normal_matrix_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_normal_matrix"));
    for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
    {
        string_buffer_sprintf(name, "ffp_texture_matrix[%u]", i);
        vs->texture_matrix_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    vs->material_ambient_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_material.ambient"));
    vs->material_diffuse_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_material.diffuse"));
    vs->material_specular_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_material.specular"));
    vs->material_emissive_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_material.emissive"));
    vs->material_shininess_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_material.shininess"));
    vs->light_ambient_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_light_ambient"));
    for (i = 0; i < WINED3D_MAX_ACTIVE_LIGHTS; ++i)
    {
        string_buffer_sprintf(name, "ffp_light[%u].diffuse", i);
        vs->light_location[i].diffuse = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].specular", i);
        vs->light_location[i].specular = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].ambient", i);
        vs->light_location[i].ambient = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].position", i);
        vs->light_location[i].position = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].direction", i);
        vs->light_location[i].direction = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].range", i);
        vs->light_location[i].range = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].falloff", i);
        vs->light_location[i].falloff = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].c_att", i);
        vs->light_location[i].c_att = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].l_att", i);
        vs->light_location[i].l_att = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].q_att", i);
        vs->light_location[i].q_att = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].cos_htheta", i);
        vs->light_location[i].cos_htheta = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "ffp_light[%u].cos_hphi", i);
        vs->light_location[i].cos_hphi = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    vs->pointsize_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_point.size"));
    vs->pointsize_min_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_point.size_min"));
    vs->pointsize_max_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_point.size_max"));
    vs->pointsize_c_att_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_point.c_att"));
    vs->pointsize_l_att_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_point.l_att"));
    vs->pointsize_q_att_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_point.q_att"));
    vs->clip_planes_location = GL_EXTCALL(glGetUniformLocation(program_id, "clip_planes"));

    string_buffer_release(&priv->string_buffers, name);
}

static void shader_glsl_init_ds_uniform_locations(const struct wined3d_gl_info *gl_info,
        struct shader_glsl_priv *priv, GLuint program_id, struct glsl_ds_program *ds)
{
    ds->pos_fixup_location = GL_EXTCALL(glGetUniformLocation(program_id, "pos_fixup"));
}

static void shader_glsl_init_gs_uniform_locations(const struct wined3d_gl_info *gl_info,
        struct shader_glsl_priv *priv, GLuint program_id, struct glsl_gs_program *gs)
{
    gs->pos_fixup_location = GL_EXTCALL(glGetUniformLocation(program_id, "pos_fixup"));
    gs->layer_pass_location = GL_EXTCALL(glGetUniformLocation(program_id, "wined3d_layer_pass")); /* WINESKIN */
    gs->tir_viewport_location = GL_EXTCALL(glGetUniformLocation(program_id, "tir_viewport")); /* WINESKIN */
    gs->depth_bias_location = GL_EXTCALL(glGetUniformLocation(program_id, "wined3d_depth_bias")); /* WINESKIN */
    gs->depth_bias_vp_location = GL_EXTCALL(glGetUniformLocation(program_id, "wined3d_depth_bias_vp")); /* WINESKIN */
}

static void shader_glsl_init_ps_uniform_locations(const struct wined3d_gl_info *gl_info,
        // struct shader_glsl_priv *priv, GLuint program_id, struct glsl_ps_program *ps, unsigned int ps_c_count)
        struct shader_glsl_priv *priv, GLuint program_id, struct glsl_ps_program *ps, unsigned int ps_c_count,
        uint32_t ps_pool_mask) /* WINESKIN: texture_pool_gl.c */
{
    unsigned int i;
    struct wined3d_string_buffer *name = string_buffer_get(&priv->string_buffers);

    for (i = 0; i < ps_c_count; ++i)
    {
        string_buffer_sprintf(name, "ps_c[%u]", i);
        ps->uniform_f_locations[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    memset(&ps->uniform_f_locations[ps_c_count], 0xff, (WINED3D_MAX_PS_CONSTS_F - ps_c_count) * sizeof(GLuint));

    /* WINESKIN: texture_pool_gl.c */
    for (i = 0; i < WINED3D_MAX_POOL_SAMPLERS; ++i)
    {
        ps->pool_location[i] = -1;
        if (!(ps_pool_mask & (1u << i)))
            continue;
        string_buffer_sprintf(name, "ps_pool%u", i);
        ps->pool_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }
    memset(ps->pool_value, 0, sizeof(ps->pool_value));

    for (i = 0; i < WINED3D_MAX_CONSTS_I; ++i)
    {
        string_buffer_sprintf(name, "ps_i[%u]", i);
        ps->uniform_i_locations[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }

    for (i = 0; i < WINED3D_MAX_CONSTS_B; ++i)
    {
        string_buffer_sprintf(name, "ps_b[%u]", i);
        ps->uniform_b_locations[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }

    for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
    {
        string_buffer_sprintf(name, "bumpenv_mat%u", i);
        ps->bumpenv_mat_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "bumpenv_lum_scale%u", i);
        ps->bumpenv_lum_scale_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "bumpenv_lum_offset%u", i);
        ps->bumpenv_lum_offset_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
        string_buffer_sprintf(name, "tss_const%u", i);
        ps->tss_constant_location[i] = GL_EXTCALL(glGetUniformLocation(program_id, name->buffer));
    }

    ps->tex_factor_location = GL_EXTCALL(glGetUniformLocation(program_id, "tex_factor"));
    ps->specular_enable_location = GL_EXTCALL(glGetUniformLocation(program_id, "specular_enable"));

    ps->fog_color_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_fog.color"));
    ps->fog_density_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_fog.density"));
    ps->fog_end_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_fog.end"));
    ps->fog_scale_location = GL_EXTCALL(glGetUniformLocation(program_id, "ffp_fog.scale"));

    ps->alpha_test_ref_location = GL_EXTCALL(glGetUniformLocation(program_id, "alpha_test_ref"));

    ps->color_key_location = GL_EXTCALL(glGetUniformLocation(program_id, "color_key"));
    ps->uav_store_layer_location = GL_EXTCALL(glGetUniformLocation(program_id, "uav_store_layer")); /* WINESKIN */

    string_buffer_release(&priv->string_buffers, name);
}

static HRESULT shader_glsl_compile_compute_shader(struct shader_glsl_priv *priv,
        const struct wined3d_context_gl *context_gl, struct wined3d_shader *shader)
{
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_string_buffer *buffer = &priv->shader_buffer;
    struct glsl_cs_compiled_shader *gl_shaders;
    struct glsl_shader_private *shader_data;
    struct glsl_shader_prog_link *entry;
    GLuint shader_id, program_id;
    unsigned int i; /* WINESKIN */

    if (!(entry = malloc(sizeof(*entry))))
    {
        ERR("Out of memory.\n");
        return E_OUTOFMEMORY;
    }

    if (!(shader->backend_data = calloc(1, sizeof(*shader_data))))
    {
        ERR("Failed to allocate backend data.\n");
        free(entry);
        return E_OUTOFMEMORY;
    }
    shader_data = shader->backend_data;

    if (!(shader_data->gl_shaders.cs = malloc(sizeof(*gl_shaders))))
    {
        ERR("Failed to allocate GL shader array.\n");
        free(entry);
        free(shader->backend_data);
        shader->backend_data = NULL;
        return E_OUTOFMEMORY;
    }
    shader_data->shader_array_size = 1;
    gl_shaders = shader_data->gl_shaders.cs;

    TRACE("Compiling compute shader %p.\n", shader);

    string_buffer_clear(buffer);
    shader_id = shader_glsl_generate_compute_shader(context_gl, priv, shader);
    gl_shaders[shader_data->num_gl_shaders++].id = shader_id;

    program_id = GL_EXTCALL(glCreateProgram());
    TRACE("Created new GLSL shader program %u.\n", program_id);

    entry->id = program_id;
    entry->vs.id = 0;
    entry->hs.id = 0;
    entry->ds.id = 0;
    entry->gs.id = 0;
    entry->ps.id = 0;
    entry->cs.id = shader_id;
    entry->constant_version = 0;
    entry->shader_controlled_clip_distances = 0;
    entry->so_emu_id = 0; /* WINESKIN */
    entry->minmax_locations = NULL; /* WINESKIN */
    memset(entry->nvfp, 0, sizeof(entry->nvfp)); /* WINESKIN */
    for (i = 0; i < ARRAY_SIZE(entry->nvfp); ++i) /* WINESKIN */
        entry->nvfp[i].base_location = entry->nvfp[i].ctr_location = -1;
    memset(&entry->cb_uniforms, 0, sizeof(entry->cb_uniforms)); /* WINESKIN */
    memset(&entry->so_emu_cb_uniforms, 0, sizeof(entry->so_emu_cb_uniforms)); /* WINESKIN */
    add_glsl_program_entry(priv, entry);

    TRACE("Attaching GLSL shader object %u to program %u.\n", shader_id, program_id);
    GL_EXTCALL(glAttachShader(program_id, shader_id));
    checkGLcall("glAttachShader");

    list_add_head(&shader->linked_programs, &entry->cs.shader_entry);

    TRACE("Linking GLSL shader program %u.\n", program_id);
    GL_EXTCALL(glLinkProgram(program_id));
    shader_glsl_validate_link(gl_info, program_id);

    GL_EXTCALL(glUseProgram(program_id));
    checkGLcall("glUseProgram");
    shader_glsl_load_program_resources(context_gl, priv, program_id, shader);
    shader_glsl_load_images(gl_info, priv, program_id, &shader->reg_maps);

    entry->constant_update_mask = 0;

    GL_EXTCALL(glUseProgram(ctx_data->glsl_program ? ctx_data->glsl_program->id : 0));
    checkGLcall("glUseProgram");
    return WINED3D_OK;
}

static GLuint find_glsl_compute_shader(const struct wined3d_context_gl *context_gl,
        struct shader_glsl_priv *priv, struct wined3d_shader *shader)
{
    struct glsl_shader_private *shader_data;

    if (!shader->backend_data)
    {
        WARN("Failed to find GLSL program for compute shader %p.\n", shader);
        if (FAILED(shader_glsl_compile_compute_shader(priv, context_gl, shader)))
        {
            ERR("Failed to compile compute shader %p.\n", shader);
            return 0;
        }
    }
    shader_data = shader->backend_data;
    return shader_data->gl_shaders.cs[0].id;
}

/* Context activation is done by the caller. */
static void set_glsl_compute_shader_program(const struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state, struct shader_glsl_priv *priv, struct glsl_context_data *ctx_data)
{
    struct glsl_shader_prog_link *entry;
    struct wined3d_shader *shader;
    struct glsl_program_key key;
    GLuint cs_id;

    if (!(context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_COMPUTE)))
        return;

    if (!(shader = state->shader[WINED3D_SHADER_TYPE_COMPUTE]))
    {
        WARN("Compute shader is NULL.\n");
        ctx_data->glsl_program = NULL;
        return;
    }

    cs_id = find_glsl_compute_shader(context_gl, priv, shader);
    memset(&key, 0, sizeof(key));
    key.cs_id = cs_id;
    if (!(entry = get_glsl_program_entry(priv, &key)))
        ERR("Failed to find GLSL program for compute shader %p.\n", shader);
    ctx_data->glsl_program = entry;
}

/* WINESKIN: without textureQueryLevels() (OpenGL 4.3), the number of levels
 * resinfo returns for a resource is the uniform "<stage>_levels[sampler]",
 * loaded for each draw of a program that reads it from the level count of
 * the view bound to that sampler; for a multisample resource it holds the
 * sample count, which sample_info and sample_pos read without textureSamples()
 * (OpenGL 4.5). */
static void shader_glsl_init_level_count_locations(const struct wined3d_gl_info *gl_info,
        struct glsl_shader_prog_link *entry)
{
    unsigned int i;
    char name[16];

    entry->uses_levels = false;
    for (i = 0; i < WINED3D_SHADER_TYPE_COUNT; ++i)
    {
        entry->levels_location[i] = -1;
        if (gl_info->supported[ARB_TEXTURE_QUERY_LEVELS] || i == WINED3D_SHADER_TYPE_COMPUTE)
            continue;
        snprintf(name, sizeof(name), "%s_levels", shader_glsl_get_prefix(i));
        if ((entry->levels_location[i] = GL_EXTCALL(glGetUniformLocation(entry->id, name))) != -1)
            entry->uses_levels = true;
    }
}

static void shader_glsl_load_level_counts(const struct wined3d_context_gl *context_gl,
        const struct glsl_shader_prog_link *entry, const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_shader_sampler_map_entry *map_entry;
    const struct wined3d_shader_resource_view *view;
    GLint levels[WINED3D_MAX_COMBINED_SAMPLERS];
    const struct wined3d_shader *shader;
    unsigned int i, j, count;

    for (i = 0; i < WINED3D_SHADER_TYPE_COUNT; ++i)
    {
        if (entry->levels_location[i] == -1 || !(shader = state->shader[i]))
            continue;
        count = min(shader->reg_maps.sampler_map.count, ARRAY_SIZE(levels));
        memset(levels, 0, count * sizeof(*levels));
        for (j = 0; j < count; ++j)
        {
            map_entry = &shader->reg_maps.sampler_map.entries[j];
            if (map_entry->bind_idx < count && (view = state->shader_resource_view[i][map_entry->resource_idx])
                    && view->resource->type != WINED3D_RTYPE_BUFFER)
                levels[map_entry->bind_idx] = view->resource->multisample_type
                        ? wined3d_resource_get_sample_count(view->resource) : view->desc.u.texture.level_count;
        }
        GL_EXTCALL(glUniform1iv(entry->levels_location[i], count, levels));
    }
    checkGLcall("load level counts");
}

/* WINESKIN: a fragment shader that writes nothing, for programs of draws
 * without a pixel shader (Direct3D 10's depth-only draws). macOS's core
 * profile fails every draw of a program that has no fragment shader with
 * GL_INVALID_OPERATION ("Program does not contain fragment shader"), which
 * leaves depth prepasses and shadow maps empty. With "depth_bias", one that
 * writes only the biased depth (shader_glsl_generate_depth_bias_write()). */
static GLuint shader_glsl_get_empty_fragment_shader(struct shader_glsl_priv *priv,
        const struct wined3d_gl_info *gl_info, bool depth_bias)
{
    GLuint *id = depth_bias ? &priv->empty_depth_bias_ps_id : &priv->empty_ps_id;
    struct wined3d_string_buffer *buffer;

    if (*id)
        return *id;

    buffer = string_buffer_get(&priv->string_buffers);
    shader_glsl_add_version_declaration(buffer, gl_info);
    if (depth_bias)
    {
        shader_addline(buffer, "flat in vec3 wined3d_depth_bias_ps;\n");
        shader_addline(buffer, "void main()\n{\n");
        shader_glsl_generate_depth_bias_write(buffer);
        shader_addline(buffer, "}\n");
    }
    else
    {
        shader_addline(buffer, "void main()\n{\n}\n");
    }
    *id = GL_EXTCALL(glCreateShader(GL_FRAGMENT_SHADER));
    shader_glsl_compile(gl_info, *id, buffer->buffer);
    string_buffer_release(&priv->string_buffers, buffer);
    return *id;
}

/* Context activation is done by the caller. */
static void set_glsl_shader_program(const struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        struct shader_glsl_priv *priv, struct glsl_context_data *ctx_data)
{
    const struct wined3d_d3d_info *d3d_info = context_gl->c.d3d_info;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_shader *pre_rasterization_shader;
    struct wined3d_shader *hshader, *dshader, *gshader;
    struct glsl_shader_prog_link *entry = NULL;
    struct wined3d_shader *vshader = NULL;
    struct wined3d_shader *pshader = NULL;
    GLuint reorder_shader_id = 0;
    struct glsl_program_key key;
    uint32_t attribs_map;
    GLuint program_id;
    LONGLONG hitch_start; /* WINESKIN: see hitch_log.c */
    bool restored = true; /* WINESKIN: see shader_glsl_restore_object() */
    unsigned int i;
    GLuint vs_id = 0;
    GLuint hs_id = 0;
    GLuint ds_id = 0;
    GLuint gs_id = 0;
    GLuint ps_id = 0;
    struct list *ps_list, *vs_list;
    struct wined3d_string_buffer *tmp_name;

    if (!(context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_VERTEX)) && ctx_data->glsl_program)
    {
        vs_id = ctx_data->glsl_program->vs.id;
        vs_list = &ctx_data->glsl_program->vs.shader_entry;

        if (use_vs(state) || d3d_info->ffp_hlsl)
            vshader = state->shader[WINED3D_SHADER_TYPE_VERTEX];
    }
    else if (use_vs(state) || d3d_info->ffp_hlsl)
    {
        struct vs_compile_args vs_compile_args;

        vshader = state->shader[WINED3D_SHADER_TYPE_VERTEX];

        find_vs_compile_args(state, vshader, &vs_compile_args, &context_gl->c);
        vs_compile_args.nvfp_shadow_mask = context_gl->vs_nvfp_shadow_mask; /* WINESKIN: nv_fastpath.c */
        vs_compile_args.pool_mask = context_gl->vs_pool_mask; /* WINESKIN: texture_pool_gl.c */
        vs_compile_args.minmax_mask = ctx_data->minmax_mask[WINED3D_SHADER_TYPE_VERTEX]; /* WINESKIN */
        memcpy(vs_compile_args.cb_dynamic, context_gl->cb_dynamic[WINED3D_SHADER_TYPE_VERTEX],
                sizeof(vs_compile_args.cb_dynamic)); /* WINESKIN: cb_uniforms_gl.c */
        vs_id = find_glsl_vertex_shader(context_gl, priv, vshader, &vs_compile_args);
        vs_list = &vshader->linked_programs;
    }
    else if (priv->vertex_pipe == &glsl_vertex_pipe)
    {
        struct glsl_ffp_vertex_shader *ffp_shader;
        struct wined3d_ffp_vs_settings settings;

        wined3d_ffp_get_vs_settings(state, &context_gl->c.stream_info, d3d_info, &settings);
        ffp_shader = shader_glsl_find_ffp_vertex_shader(priv, gl_info, &settings);
        vs_id = ffp_shader->id;
        vs_list = &ffp_shader->linked_programs;
    }

    hshader = state->shader[WINED3D_SHADER_TYPE_HULL];
    if (!(context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_HULL)) && ctx_data->glsl_program)
        hs_id = ctx_data->glsl_program->hs.id;
    else if (hshader)
        hs_id = find_glsl_hull_shader(context_gl, priv, hshader, context_gl->hs_nvfp_shadow_mask,
                ctx_data->minmax_mask[WINED3D_SHADER_TYPE_HULL]); /* WINESKIN */

    dshader = state->shader[WINED3D_SHADER_TYPE_DOMAIN];
    if (!(context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_DOMAIN)) && ctx_data->glsl_program)
    {
        ds_id = ctx_data->glsl_program->ds.id;
    }
    else if (dshader)
    {
        struct ds_compile_args args;

        find_ds_compile_args(state, dshader, &args, &context_gl->c);
        args.nvfp_shadow_mask = context_gl->ds_nvfp_shadow_mask; /* WINESKIN: nv_fastpath.c */
        args.minmax_mask = ctx_data->minmax_mask[WINED3D_SHADER_TYPE_DOMAIN]; /* WINESKIN */
        ds_id = find_glsl_domain_shader(context_gl, priv, dshader, &args);
    }

    gshader = state->shader[WINED3D_SHADER_TYPE_GEOMETRY];
    if (!(context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_GEOMETRY)) && ctx_data->glsl_program)
    {
        gs_id = ctx_data->glsl_program->gs.id;
    }
    else if (gshader)
    {
        struct gs_compile_args args;

        find_gs_compile_args(state, gshader, &args, &context_gl->c);
        args.layer_pass = context_gl->layered_mip_mode; /* WINESKIN */
        args.nvfp_shadow_mask = context_gl->gs_nvfp_shadow_mask; /* WINESKIN: nv_fastpath.c */
        args.minmax_mask = ctx_data->minmax_mask[WINED3D_SHADER_TYPE_GEOMETRY]; /* WINESKIN */
        gs_id = find_glsl_geometry_shader(context_gl, priv, gshader, &args);
    }

    /* A pixel shader is not used when rasterization is disabled. */
    if (is_rasterization_disabled(gshader))
    {
        ps_id = 0;
        ps_list = NULL;
    }
    else if (!(context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_PIXEL)) && ctx_data->glsl_program)
    {
        ps_id = ctx_data->glsl_program->ps.id;
        ps_list = &ctx_data->glsl_program->ps.shader_entry;

        if (use_ps(state))
            pshader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    }
    else if (use_ps(state))
    {
        struct ps_compile_args ps_compile_args;
        pshader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
        find_ps_compile_args(state, pshader, context_gl->c.stream_info.position_transformed,
                &ps_compile_args, &context_gl->c);
        shader_glsl_find_ps_sampler_aliases(context_gl, state, pshader, &ps_compile_args); /* WINESKIN */
        ps_compile_args.pool_mask = context_gl->ps_pool_mask; /* WINESKIN: texture_pool_gl.c */
        ps_compile_args.minmax_mask = ctx_data->minmax_mask[WINED3D_SHADER_TYPE_PIXEL]; /* WINESKIN */
        memcpy(ps_compile_args.cb_dynamic, context_gl->cb_dynamic[WINED3D_SHADER_TYPE_PIXEL],
                sizeof(ps_compile_args.cb_dynamic)); /* WINESKIN: cb_uniforms_gl.c */
        ps_compile_args.nvfp_shadow_mask = context_gl->ps_nvfp_shadow_mask; /* WINESKIN: nv_fastpath.c */
        ps_compile_args.nvfp_query = context_gl->nvfp_query; /* WINESKIN */
        ps_compile_args.early_z = context_gl->ps_early_z; /* WINESKIN: see wined3d_context_gl_find_early_z() */
        if (gl_info->nv_fastpath) /* WINESKIN */
            shader_glsl_find_nvfp_typed_formats(state, pshader, &ps_compile_args);
        ps_id = find_glsl_fragment_shader(context_gl, priv, pshader, &ps_compile_args);
        ps_list = &pshader->linked_programs;
    }
    else if (priv->fragment_pipe == &glsl_fragment_pipe
            && !(vshader && vshader->reg_maps.shader_version.major >= 4))
    {
        struct glsl_ffp_fragment_shader *ffp_shader;
        struct ffp_frag_settings settings;

        wined3d_ffp_get_fs_settings(state, d3d_info, &settings);
        ffp_shader = shader_glsl_find_ffp_fragment_shader(priv, &settings, context_gl);
        ps_id = ffp_shader->id;
        ps_list = &ffp_shader->linked_programs;
    }

    key.vs_id = vs_id;
    key.hs_id = hs_id;
    key.ds_id = ds_id;
    key.gs_id = gs_id;
    key.ps_id = ps_id;
    key.cs_id = 0;
    if ((!vs_id && !hs_id && !ds_id && !gs_id && !ps_id) || (entry = get_glsl_program_entry(priv, &key)))
    {
        ctx_data->glsl_program = entry;
        return;
    }

    /* If we get to this point, then no matching program exists, so we create one */
    hitch_start = wined3d_hitch_log_on ? wined3d_hitch_begin() : 0; /* WINESKIN: see hitch_log.c */
    program_id = shader_glsl_create_object(priv, gl_info, 0); /* WINESKIN */
    TRACE("Created new GLSL shader program %u.\n", program_id);

    /* Create the entry */
    entry = malloc(sizeof(*entry));
    entry->id = program_id;
    entry->draw_serial = entry->draws = 0; /* WINESKIN */
    entry->vs.id = vs_id;
    entry->hs.id = hs_id;
    entry->ds.id = ds_id;
    entry->gs.id = gs_id;
    entry->ps.id = ps_id;
    entry->cs.id = 0;
    entry->constant_version = 0;
    entry->shader_controlled_clip_distances = 0;
    entry->so_emu_id = 0; /* WINESKIN */
    memset(entry->nvfp, 0, sizeof(entry->nvfp)); /* WINESKIN */
    for (i = 0; i < ARRAY_SIZE(entry->nvfp); ++i) /* WINESKIN */
        entry->nvfp[i].base_location = entry->nvfp[i].ctr_location = -1;
    entry->so_emu_state = 0; /* WINESKIN */
    entry->minmax_locations = NULL; /* WINESKIN */
    memset(&entry->cb_uniforms, 0, sizeof(entry->cb_uniforms)); /* WINESKIN */
    memset(&entry->so_emu_cb_uniforms, 0, sizeof(entry->so_emu_cb_uniforms)); /* WINESKIN */
    /* WINESKIN: for tests, see wined3d_glsl_make_shader_room() */
    if (priv->release.always)
        shader_glsl_release_objects(gl_info, priv, ~0u);

    /* Add the hash table entry */
    add_glsl_program_entry(priv, entry);

    /* Set the current program */
    ctx_data->glsl_program = entry;

    /* Attach GLSL vshader */
    if (vs_id)
    {
        /* WINESKIN: see shader_glsl_nvfp_attach_id(). */
        GLuint attach_id;

        if (!shader_glsl_restore_object(context_gl, priv, vshader, vs_id)) /* WINESKIN */
            restored = false;
        attach_id = shader_glsl_nvfp_attach_id(gl_info, entry, vshader, vs_id);

        TRACE("Attaching GLSL shader object %u to program %u.\n", attach_id, program_id);
        GL_EXTCALL(glAttachShader(program_id, attach_id));
        checkGLcall("glAttachShader");

        list_add_head(vs_list, &entry->vs.shader_entry);
    }

    if (vshader)
    {
        attribs_map = vshader->reg_maps.input_registers;
        if (vshader->reg_maps.shader_version.major < 4)
        {
            reorder_shader_id = shader_glsl_generate_vs3_rasterizer_input_setup(priv, vshader, pshader,
                    state->primitive_type == WINED3D_PT_POINTLIST && vshader->reg_maps.point_size,
                    d3d_info->emulated_flatshading && state->extra_vs_args.flat_shading, gl_info);
            TRACE("Attaching GLSL shader object %u to program %u.\n", reorder_shader_id, program_id);
            GL_EXTCALL(glAttachShader(program_id, reorder_shader_id));
            checkGLcall("glAttachShader");
            /* Flag the reorder function for deletion, it will be freed
             * automatically when the program is destroyed. */
            /* GL_EXTCALL(glDeleteShader(reorder_shader_id)); */
            shader_glsl_release_object(gl_info, reorder_shader_id); /* WINESKIN */
        }
    }
    else
    {
        attribs_map = (1u << WINED3D_FFP_ATTRIBS_COUNT) - 1;
    }

    if (!shader_glsl_use_explicit_attrib_location(gl_info))
    {
        /* Bind vertex attributes to a corresponding index number to match
         * the same index numbers as ARB_vertex_programs (makes loading
         * vertex attributes simpler). With this method, we can use the
         * exact same code to load the attributes later for both ARB and
         * GLSL shaders.
         *
         * We have to do this here because we need to know the Program ID
         * in order to make the bindings work, and it has to be done prior
         * to linking the GLSL program. */
        tmp_name = string_buffer_get(&priv->string_buffers);
        while (attribs_map)
        {
            /* WINESKIN: see wined3d_vs_attrib_location.
            i = wined3d_bit_scan(&attribs_map);
            string_buffer_sprintf(tmp_name, "vs_in%u", i);
            GL_EXTCALL(glBindAttribLocation(program_id, i, tmp_name->buffer));
            if (vshader && vshader->reg_maps.shader_version.major >= 4)
            {
                string_buffer_sprintf(tmp_name, "vs_in_uint%u", i);
                GL_EXTCALL(glBindAttribLocation(program_id, i, tmp_name->buffer));
                string_buffer_sprintf(tmp_name, "vs_in_int%u", i);
                GL_EXTCALL(glBindAttribLocation(program_id, i, tmp_name->buffer));
            }
            (WINESKIN) */
            unsigned int location;

            i = wined3d_bit_scan(&attribs_map);
            location = wined3d_vs_attrib_location(vshader, gl_info->limits.vertex_attribs, i);
            if (location >= gl_info->limits.vertex_attribs)
                continue;
            string_buffer_sprintf(tmp_name, "vs_in%u", i);
            GL_EXTCALL(glBindAttribLocation(program_id, location, tmp_name->buffer));
            if (vshader && vshader->reg_maps.shader_version.major >= 4)
            {
                string_buffer_sprintf(tmp_name, "vs_in_uint%u", i);
                GL_EXTCALL(glBindAttribLocation(program_id, location, tmp_name->buffer));
                string_buffer_sprintf(tmp_name, "vs_in_int%u", i);
                GL_EXTCALL(glBindAttribLocation(program_id, location, tmp_name->buffer));
            }
        }
        checkGLcall("glBindAttribLocation");

        if (!use_legacy_fragment_output(gl_info))
        {
            for (i = 0; i < WINED3D_MAX_RENDER_TARGETS; ++i)
            {
                string_buffer_sprintf(tmp_name, "color_out%u", i);
                if (state->blend_state && state->blend_state->dual_source)
                    GL_EXTCALL(glBindFragDataLocationIndexed(program_id, 0, i, tmp_name->buffer));
                else
                    GL_EXTCALL(glBindFragDataLocation(program_id, i, tmp_name->buffer));
                checkGLcall("glBindFragDataLocation");
            }
        }
        string_buffer_release(&priv->string_buffers, tmp_name);
    }

    if (hshader)
    {
        /* WINESKIN: see shader_glsl_nvfp_attach_id(). */
        GLuint attach_id;

        if (!shader_glsl_restore_object(context_gl, priv, hshader, hs_id)) /* WINESKIN */
            restored = false;
        attach_id = shader_glsl_nvfp_attach_id(gl_info, entry, hshader, hs_id);

        TRACE("Attaching GLSL tessellation control shader object %u to program %u.\n", attach_id, program_id);
        GL_EXTCALL(glAttachShader(program_id, attach_id));
        checkGLcall("glAttachShader");

        list_add_head(&hshader->linked_programs, &entry->hs.shader_entry);
    }

    if (dshader)
    {
        /* WINESKIN: see shader_glsl_nvfp_attach_id(). */
        GLuint attach_id;

        if (!shader_glsl_restore_object(context_gl, priv, dshader, ds_id)) /* WINESKIN */
            restored = false;
        attach_id = shader_glsl_nvfp_attach_id(gl_info, entry, dshader, ds_id);

        TRACE("Attaching GLSL tessellation evaluation shader object %u to program %u.\n", attach_id, program_id);
        GL_EXTCALL(glAttachShader(program_id, attach_id));
        checkGLcall("glAttachShader");

        list_add_head(&dshader->linked_programs, &entry->ds.shader_entry);
    }

    if (gshader)
    {
        /* WINESKIN: see shader_glsl_nvfp_attach_id(). */
        GLuint attach_id;

        if (!shader_glsl_restore_object(context_gl, priv, gshader, gs_id)) /* WINESKIN */
            restored = false;
        attach_id = shader_glsl_nvfp_attach_id(gl_info, entry, gshader, gs_id);

        TRACE("Attaching GLSL geometry shader object %u to program %u.\n", attach_id, program_id);
        GL_EXTCALL(glAttachShader(program_id, attach_id));
        checkGLcall("glAttachShader");

        shader_glsl_init_transform_feedback(context_gl, priv, program_id, gshader);

        list_add_head(&gshader->linked_programs, &entry->gs.shader_entry);
    }

    /* Attach GLSL pshader */
    if (ps_id)
    {
        /* WINESKIN: see shader_glsl_nvfp_attach_id(). */
        GLuint attach_id;

        if (!shader_glsl_restore_object(context_gl, priv, pshader, ps_id)) /* WINESKIN */
            restored = false;
        attach_id = shader_glsl_nvfp_attach_id(gl_info, entry, pshader, ps_id);

        TRACE("Attaching GLSL shader object %u to program %u.\n", attach_id, program_id);
        GL_EXTCALL(glAttachShader(program_id, attach_id));
        checkGLcall("glAttachShader");

        list_add_head(ps_list, &entry->ps.shader_entry);
    }
    /* WINESKIN: see shader_glsl_get_empty_fragment_shader(). */
    else if (!gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] && (vs_id || gs_id || ds_id))
    {
        GLuint empty_id = shader_glsl_get_empty_fragment_shader(priv, gl_info, context_gl->depth_bias_gs);

        if (!shader_glsl_restore_object(context_gl, priv, NULL, empty_id))
            restored = false;
        GL_EXTCALL(glAttachShader(program_id, empty_id));
        checkGLcall("glAttachShader");
    }

    /* Link the program */
    shader_glsl_dump_program(program_id, vs_id, hs_id, ds_id, gs_id, ps_id); /* WINESKIN */
    TRACE("Linking GLSL shader program %u.\n", program_id);
    GL_EXTCALL(glLinkProgram(program_id));
    shader_glsl_validate_link(gl_info, program_id);
    /* WINESKIN: a draw with a program that failed to link (a fragment shader with more samplers than the
     * driver's 16 texture units, for one) is an error to OpenGL, and macOS's multithreaded OpenGL engine calls
     * a null pointer for it: the fault ends the OpenGL call it happens in and leaves the engine's queue locked,
     * so the next call that waits for the engine never returns. Such draws are skipped. */
    {
        GLint link_status = GL_TRUE;

        GL_EXTCALL(glGetProgramiv(program_id, GL_LINK_STATUS, &link_status));
        if ((entry->link_failed = !link_status))
            ERR("Program %u did not link; draws with it are skipped.\n", program_id);
        /* WINESKIN: see shader_glsl_restore_object() */
        if (!restored && !entry->link_failed)
        {
            ERR("Program %u is linked from a shader object without its source; draws with it are skipped.\n",
                    program_id);
            entry->link_failed = true;
        }
    }
    /* WINESKIN: see shader_glsl_nvfp_register_stages(). */
    if (!entry->link_failed && (entry->nvfp[WINED3D_SHADER_TYPE_VERTEX].shader_id
            || entry->nvfp[WINED3D_SHADER_TYPE_HULL].shader_id
            || entry->nvfp[WINED3D_SHADER_TYPE_DOMAIN].shader_id || entry->nvfp[WINED3D_SHADER_TYPE_GEOMETRY].shader_id
            || entry->nvfp[WINED3D_SHADER_TYPE_PIXEL].shader_id))
    {
        const struct wined3d_shader *stage_shaders[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] = {NULL};
        GLuint variant_ids[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] = {0};

        stage_shaders[WINED3D_SHADER_TYPE_VERTEX] = vshader;
        stage_shaders[WINED3D_SHADER_TYPE_HULL] = hshader;
        stage_shaders[WINED3D_SHADER_TYPE_DOMAIN] = dshader;
        stage_shaders[WINED3D_SHADER_TYPE_GEOMETRY] = gshader;
        stage_shaders[WINED3D_SHADER_TYPE_PIXEL] = pshader;
        variant_ids[WINED3D_SHADER_TYPE_VERTEX] = vs_id;
        variant_ids[WINED3D_SHADER_TYPE_HULL] = hs_id;
        variant_ids[WINED3D_SHADER_TYPE_DOMAIN] = ds_id;
        variant_ids[WINED3D_SHADER_TYPE_GEOMETRY] = gs_id;
        variant_ids[WINED3D_SHADER_TYPE_PIXEL] = ps_id;
        if ((entry->link_failed = !shader_glsl_nvfp_register_stages(gl_info, entry, program_id,
                stage_shaders, variant_ids)))
            ERR("Translated program %u did not relink; draws with it are skipped.\n", program_id);
    }
    if (hitch_start) /* WINESKIN: see hitch_log.c */
        wined3d_hitch_end(WINED3D_HITCH_PROGRAM, hitch_start, program_id);
    shader_glsl_init_level_count_locations(gl_info, entry); /* WINESKIN */
    /* WINESKIN: see shader_precompile.h. */
    if (!hs_id && !ds_id)
    {
        const struct wined3d_rendertarget_view *view = state->fb.render_targets[0]
                ? state->fb.render_targets[0] : state->fb.depth_stencil;

        wined3d_shader_precompile_program(vs_id, gs_id, ps_id ? ps_id
                : context_gl->depth_bias_gs ? priv->empty_depth_bias_ps_id : priv->empty_ps_id, reorder_shader_id,
                view ? view->resource->multisample_type : 0, state->primitive_type);
    }
    /* WINESKIN */
    {
        const struct wined3d_shader *cb_shaders[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] = {NULL};

        cb_shaders[WINED3D_SHADER_TYPE_VERTEX] = vshader;
        cb_shaders[WINED3D_SHADER_TYPE_HULL] = hshader;
        cb_shaders[WINED3D_SHADER_TYPE_DOMAIN] = dshader;
        cb_shaders[WINED3D_SHADER_TYPE_GEOMETRY] = gshader;
        cb_shaders[WINED3D_SHADER_TYPE_PIXEL] = pshader;
        wined3d_cb_uniforms_init(&entry->cb_uniforms, gl_info, program_id, cb_shaders,
                (const uint16_t (*)[WINED3D_MAX_CBS + 1])context_gl->cb_dynamic);
    }

    shader_glsl_init_vs_uniform_locations(gl_info, priv, program_id, &entry->vs,
            vshader ? vshader->limits->constant_float : 0, vshader ? context_gl->vs_pool_mask : 0); /* WINESKIN */
    shader_glsl_init_ds_uniform_locations(gl_info, priv, program_id, &entry->ds);
    shader_glsl_init_gs_uniform_locations(gl_info, priv, program_id, &entry->gs);
    /* WINESKIN: with the samplers that read texture copies (texture_pool_gl.c) */
    // shader_glsl_init_ps_uniform_locations(gl_info, priv, program_id, &entry->ps,
    //         pshader ? pshader->limits->constant_float : 0);
    shader_glsl_init_ps_uniform_locations(gl_info, priv, program_id, &entry->ps,
            pshader ? pshader->limits->constant_float : 0, pshader ? context_gl->ps_pool_mask : 0); /* WINESKIN */
    if (gl_info->nv_fastpath) /* WINESKIN: see shader_glsl_nvfp_init_locations() */
    {
        const struct wined3d_shader *stage_shaders[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] = {NULL};

        stage_shaders[WINED3D_SHADER_TYPE_VERTEX] = vshader;
        stage_shaders[WINED3D_SHADER_TYPE_HULL] = hshader;
        stage_shaders[WINED3D_SHADER_TYPE_DOMAIN] = dshader;
        stage_shaders[WINED3D_SHADER_TYPE_GEOMETRY] = gshader;
        stage_shaders[WINED3D_SHADER_TYPE_PIXEL] = pshader;
        shader_glsl_nvfp_init_locations(gl_info, entry, program_id, stage_shaders);
    }
    entry->nvfp_query_location = gl_info->nv_fastpath /* WINESKIN */
            ? GL_EXTCALL(glGetUniformLocation(program_id, "nvfp_query")) : -1;
    /* WINESKIN: see wined3d_glsl_upload_early_z(). */
    entry->ps.early_z_location = pshader && pshader->u.ps.depth_output
            ? GL_EXTCALL(glGetUniformLocation(program_id, "wined3d_early_z")) : -1;
    memset(entry->ps.early_z_value, 0, sizeof(entry->ps.early_z_value));
    checkGLcall("find glsl program uniform locations");

    pre_rasterization_shader = gshader ? gshader : dshader ? dshader : vshader;
    if (pre_rasterization_shader && pre_rasterization_shader->reg_maps.shader_version.major >= 4)
    {
        unsigned int clip_distance_count = wined3d_popcount(pre_rasterization_shader->reg_maps.clip_distance_mask);
        entry->shader_controlled_clip_distances = 1;
        entry->clip_distance_mask = wined3d_mask_from_size(clip_distance_count);
    }

    if (needs_legacy_glsl_syntax(gl_info))
    {
        if (pshader && pshader->reg_maps.shader_version.major >= 3
                && pshader->u.ps.declared_in_count > vec4_varyings(3, gl_info))
        {
            TRACE("Shader %d needs vertex color clamping disabled.\n", program_id);
            entry->vs.vertex_color_clamp = GL_FALSE;
        }
        else
        {
            entry->vs.vertex_color_clamp = GL_FIXED_ONLY_ARB;
        }
    }
    else
    {
        /* With core profile we never change vertex_color_clamp from
         * GL_FIXED_ONLY_MODE (which is also the initial value) so we never call
         * glClampColorARB(). */
        entry->vs.vertex_color_clamp = GL_FIXED_ONLY_ARB;
    }

    /* Set the shader to allow uniform loading on it */
    /* WINESKIN: see link_failed. */
    // GL_EXTCALL(glUseProgram(program_id));
    GL_EXTCALL(glUseProgram(entry->link_failed ? 0 : program_id));
    checkGLcall("glUseProgram");

    entry->constant_update_mask = 0;
    if (vshader)
    {
        entry->constant_update_mask |= WINED3D_SHADER_CONST_VS_F;
        if (vshader->reg_maps.integer_constants)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_VS_I;
        if (vshader->reg_maps.boolean_constants)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_VS_B;
        if (entry->vs.pos_fixup_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_POS_FIXUP;
        if (entry->vs.base_vertex_id_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_BASE_VERTEX_ID;

        shader_glsl_load_program_resources(context_gl, priv, program_id, vshader);
        /* WINESKIN: the views every graphics stage reads (shader_glsl_declare_image_emulation()). */
        shader_glsl_load_images(gl_info, priv, program_id, &vshader->reg_maps);
    }
    else
    {
        entry->constant_update_mask |= WINED3D_SHADER_CONST_FFP_MODELVIEW
                | WINED3D_SHADER_CONST_FFP_PROJ | WINED3D_SHADER_CONST_FFP_LIGHTS;

        for (i = 1; i < MAX_VERTEX_BLENDS; ++i)
        {
            if (entry->vs.modelview_matrix_location[i] != -1)
            {
                entry->constant_update_mask |= WINED3D_SHADER_CONST_FFP_VERTEXBLEND;
                break;
            }
        }

        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            if (entry->vs.texture_matrix_location[i] != -1)
            {
                entry->constant_update_mask |= WINED3D_SHADER_CONST_FFP_TEXMATRIX;
                break;
            }
        }
        if (entry->vs.material_ambient_location != -1 || entry->vs.material_diffuse_location != -1
                || entry->vs.material_specular_location != -1
                || entry->vs.material_emissive_location != -1
                || entry->vs.material_shininess_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_FFP_MATERIAL;
    }
    if (entry->vs.clip_planes_location != -1)
        entry->constant_update_mask |= WINED3D_SHADER_CONST_VS_CLIP_PLANES;
    if (entry->vs.pointsize_min_location != -1)
        entry->constant_update_mask |= WINED3D_SHADER_CONST_VS_POINTSIZE;

    if (hshader)
    {
        shader_glsl_load_program_resources(context_gl, priv, program_id, hshader);
        shader_glsl_load_images(gl_info, priv, program_id, &hshader->reg_maps); /* WINESKIN */
    }

    if (dshader)
    {
        if (entry->ds.pos_fixup_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_POS_FIXUP;

        shader_glsl_load_program_resources(context_gl, priv, program_id, dshader);
        shader_glsl_load_images(gl_info, priv, program_id, &dshader->reg_maps); /* WINESKIN */
    }

    if (gshader)
    {
        if (entry->gs.pos_fixup_location != -1 || entry->gs.tir_viewport_location != -1 /* WINESKIN */
                || entry->gs.depth_bias_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_POS_FIXUP;

        shader_glsl_load_program_resources(context_gl, priv, program_id, gshader);
        shader_glsl_load_images(gl_info, priv, program_id, &gshader->reg_maps); /* WINESKIN */
    }

    if (ps_id)
    {
        if (pshader)
        {
            entry->constant_update_mask |= WINED3D_SHADER_CONST_PS_F;
            if (pshader->reg_maps.integer_constants)
                entry->constant_update_mask |= WINED3D_SHADER_CONST_PS_I;
            if (pshader->reg_maps.boolean_constants)
                entry->constant_update_mask |= WINED3D_SHADER_CONST_PS_B;

            shader_glsl_load_program_resources(context_gl, priv, program_id, pshader);
            shader_glsl_load_aliased_samplers(context_gl, priv, program_id, state, pshader); /* WINESKIN */
            shader_glsl_init_ps_constant_locations(context_gl, priv, entry, state, pshader); /* WINESKIN */
            shader_glsl_load_images(gl_info, priv, program_id, &pshader->reg_maps);
            /* WINESKIN: with its sampler uniforms set, a program whose
             * samplers of different types share a unit fails validation,
             * and every draw with it is an invalid operation. */
            if (WARN_ON(d3d_shader))
            {
                GLint valid = GL_TRUE;

                GL_EXTCALL(glValidateProgram(program_id));
                GL_EXTCALL(glGetProgramiv(program_id, GL_VALIDATE_STATUS, &valid));
                if (!valid)
                {
                    WARN("Program %u (pixel shader %p) fails validation:\n", program_id, pshader);
                    print_glsl_info_log(gl_info, program_id, TRUE);
                }
            }
        }
        else
        {
            entry->constant_update_mask |= WINED3D_SHADER_CONST_FFP_PS;

            shader_glsl_load_samplers(&context_gl->c, priv, program_id, NULL);
        }

        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            if (entry->ps.bumpenv_mat_location[i] != -1)
            {
                entry->constant_update_mask |= WINED3D_SHADER_CONST_PS_BUMP_ENV;
                break;
            }
        }

        if (entry->ps.fog_color_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_PS_FOG;
        if (entry->ps.alpha_test_ref_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_PS_ALPHA_TEST;
        if (entry->ps.color_key_location != -1)
            entry->constant_update_mask |= WINED3D_SHADER_CONST_FFP_COLOR_KEY;
    }
}

static void shader_glsl_precompile(void *shader_priv, struct wined3d_shader *shader)
{
    struct wined3d_device *device = shader->device;
    struct wined3d_context *context;

    if (shader->reg_maps.shader_version.type == WINED3D_SHADER_TYPE_COMPUTE)
    {
        /* WINESKIN: without ARB_compute_shader a compute shader runs on
         * OpenCL, with kernels built at its first dispatch (glsl_cl.h). */
        if (!wined3d_adapter_gl_const(device->adapter)->gl_info.supported[ARB_COMPUTE_SHADER])
            return;
        context = context_acquire(device, NULL, 0);
        shader_glsl_compile_compute_shader(shader_priv, wined3d_context_gl(context), shader);
        context_release(context);
    }
}

/* Context activation is done by the caller. */
static void shader_glsl_update_graphics_program(struct shader_glsl_priv *priv,
        struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *glsl_program;
    GLenum current_vertex_color_clamp;
    GLuint program_id, prev_id;

    priv->vertex_pipe->vp_apply_draw_state(&context_gl->c, state);
    priv->fragment_pipe->fp_apply_draw_state(&context_gl->c, state);

    prev_id = ctx_data->glsl_program ? ctx_data->glsl_program->id : 0;
    set_glsl_shader_program(context_gl, state, priv, ctx_data);
    glsl_program = ctx_data->glsl_program;

    context_gl->glsl_program_failed = glsl_program && glsl_program->link_failed; /* WINESKIN */
    if (glsl_program)
    {
        /* WINESKIN: see link_failed. */
        // program_id = glsl_program->id;
        program_id = glsl_program->link_failed ? 0 : glsl_program->id;
        current_vertex_color_clamp = glsl_program->vs.vertex_color_clamp;
        if (glsl_program->shader_controlled_clip_distances)
            wined3d_context_gl_enable_clip_distances(context_gl, glsl_program->clip_distance_mask);
        else if (context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_VERTEX))
            wined3d_context_gl_enable_clip_distances(context_gl, state->extra_vs_args.clip_planes);
    }
    else
    {
        program_id = 0;
        current_vertex_color_clamp = GL_FIXED_ONLY_ARB;
    }

    if (ctx_data->vertex_color_clamp != current_vertex_color_clamp)
    {
        ctx_data->vertex_color_clamp = current_vertex_color_clamp;
        if (gl_info->supported[ARB_COLOR_BUFFER_FLOAT])
        {
            GL_EXTCALL(glClampColorARB(GL_CLAMP_VERTEX_COLOR_ARB, current_vertex_color_clamp));
            checkGLcall("glClampColorARB");
        }
        else
        {
            FIXME("Vertex color clamp needs to be changed, but extension not supported.\n");
        }
    }

    TRACE("Using GLSL program %u.\n", program_id);

    if (prev_id != program_id)
    {
        GL_EXTCALL(glUseProgram(program_id));
        checkGLcall("glUseProgram");

        if (glsl_program)
            context_gl->c.constant_update_mask |= glsl_program->constant_update_mask;
    }

    context_gl->c.shader_update_mask |= (1u << WINED3D_SHADER_TYPE_COMPUTE);
}

static void shader_glsl_update_legacy_states(struct wined3d_context_gl *context_gl, const struct wined3d_state *state);

/* WINESKIN: see shader_glsl_declare_uav_store(). */
void wined3d_glsl_set_uav_store_layer(struct wined3d_context_gl *context_gl, int layer, int first_primitive)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *program;

    if (context_gl->c.device->shader_backend != &glsl_shader_backend || !ctx_data
            || !(program = ctx_data->glsl_program) || program->ps.uav_store_layer_location == -1)
        return;
    GL_EXTCALL(glUniform2i(program->ps.uav_store_layer_location, layer, first_primitive));
    checkGLcall("glUniform2i");
}

/* WINESKIN: the layer the current program's geometry shader emits primitives for
 * (gs_compile_args.layer_pass). */
void wined3d_glsl_set_layer_pass(struct wined3d_context_gl *context_gl, int layer)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *program;

    if (ctx_data && (program = ctx_data->glsl_program) && program->gs.layer_pass_location != -1)
    {
        GL_EXTCALL(glUniform1i(program->gs.layer_pass_location, layer));
        checkGLcall("set layered mip pass");
    }
}

/* WINESKIN: the NVIDIA fast path's view bases (nv_fastpath.c): each
 * unordered access view's GPU address and size go to the nvfp_base[] uniform
 * of the draw's pixel shader, for the address arithmetic of its stores and
 * atomics (shader_glsl_nvfp_emit(), nvfp_shader.c). All of a draw's bases are
 * cleared before the views are bound, so a view that is not bound or whose
 * address does not resolve has size zero: neither a translated shader nor the
 * splice's GLSL (shader_glsl_nvfp_emit()) accesses anything outside a view's size. */
void wined3d_glsl_clear_nvfp_bases(struct wined3d_context_gl *context_gl)
{
    unsigned int i, k;

    /* Only the bases recorded since the last clear can be other than zero. */
    for (k = 0; k < ARRAY_SIZE(context_gl->nvfp_base_set); ++k)
    {
        while (context_gl->nvfp_base_set[k])
        {
            i = k * MAX_UNORDERED_ACCESS_VIEWS + wined3d_bit_scan64(&context_gl->nvfp_base_set[k]);
            memset(context_gl->nvfp_base[i], 0, sizeof(context_gl->nvfp_base[i]));
        }
    }
}

static void wined3d_glsl_mark_nvfp_base(struct wined3d_context_gl *context_gl, unsigned int idx)
{
    context_gl->nvfp_base_set[idx / MAX_UNORDERED_ACCESS_VIEWS] |= (uint64_t)1 << (idx % MAX_UNORDERED_ACCESS_VIEWS);
}

/* WINESKIN: records one view's base address and size for the NVIDIA fast
 * path; the values are uploaded to the draw's program by
 * wined3d_glsl_upload_nvfp_bases() once it is selected. "w" describes the
 * view: for a buffer view, the number of 32-bit channels of a typed view's
 * format in bits 0-2 or a packed format's class in bits 3-7 (view.c,
 * nvfp_packed_format_class()); for a texture view's linear shadow, width - 1
 * in bits 0-13, height - 1 in bits 14-27 and the base-2 logarithm of the
 * channel count in bits 28-29 (nvfp_shader.c, nvfp_texel()). Bit 31 is zero,
 * which the shaders' residency references rely on. */
void wined3d_glsl_set_nvfp_base(struct wined3d_context_gl *context_gl,
        unsigned int idx, UINT64 va, UINT64 size, unsigned int w)
{
    if (idx >= ARRAY_SIZE(context_gl->nvfp_base))
        return;
    context_gl->nvfp_base[idx][0] = (GLuint)va;
    context_gl->nvfp_base[idx][1] = (GLuint)(va >> 32);
    context_gl->nvfp_base[idx][2] = size > 0xffffffffu ? 0xffffffffu : (GLuint)size;
    context_gl->nvfp_base[idx][3] = w & 0x7fffffffu;
    wined3d_glsl_mark_nvfp_base(context_gl, idx);
}

/* WINESKIN: gives base "dst" the value of base "src" (view.c, a view that
 * shares another one's linear shadow). */
void wined3d_glsl_copy_nvfp_base(struct wined3d_context_gl *context_gl, unsigned int dst, unsigned int src)
{
    if (dst >= ARRAY_SIZE(context_gl->nvfp_base) || src >= ARRAY_SIZE(context_gl->nvfp_base))
        return;
    memcpy(context_gl->nvfp_base[dst], context_gl->nvfp_base[src], sizeof(context_gl->nvfp_base[dst]));
    wined3d_glsl_mark_nvfp_base(context_gl, dst);
}

static bool wined3d_glsl_nvfp_bases_zero(const struct wined3d_context_gl *context_gl,
        unsigned int start, unsigned int count)
{
    unsigned int i;

    for (i = start; i < start + count; ++i)
    {
        if (context_gl->nvfp_base[i][0] | context_gl->nvfp_base[i][1]
                | context_gl->nvfp_base[i][2] | context_gl->nvfp_base[i][3])
            return false;
    }
    return true;
}

/* WINESKIN: uploads the recorded view bases to the nvfp_base[] uniform of
 * each stage of the program selected for the draw (nv_fastpath.c,
 * shader_glsl_nvfp_emit(), and the translations), and the counter bases,
 * entries MAX_UNORDERED_ACCESS_VIEWS and on, to its nvfp_ctr[] uniform
 * (shader_glsl_nvfp_translate()); each up to the highest view, or counter, of
 * the stage's shader. The views are the draw's, which every stage shares.
 * Called after the program is chosen for every draw, also one without views,
 * whose bases are all zero: a program keeps its uniforms between draws, and
 * the views of an earlier draw may have been freed since. Zeros are not
 * uploaded again to a stage that holds them. */
/* WINESKIN: the values and sizes of the draw's pixel shader's sampler map entries read as constants
 * (shader_glsl_constant_view()), into the program selected for the draw. */
void wined3d_glsl_upload_ps_constants(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_shader_sampler_map_entry *e;
    struct wined3d_shader_resource_view *view;
    struct glsl_shader_prog_link *program;
    uint32_t mask, data[8];
    unsigned int i;

    if (context_gl->c.device->shader_backend != &glsl_shader_backend || !ctx_data
            || !(program = ctx_data->glsl_program) || !shader || !gl_info->gl_ops.ext.p_glProgramUniform4uiv)
        return;
    if (program->ps.merged_mask) /* WINESKIN: see shader_glsl_merged_view() */
    {
        unsigned int words[WINED3D_MAX_SAMPLER_ALIASES], sizes[WINED3D_MAX_SAMPLER_ALIASES];

        wined3d_context_gl_merged_layout(context_gl, shader, state, words, sizes, NULL);
        mask = program->ps.merged_mask;
        while (mask)
        {
            i = wined3d_bit_scan(&mask);
            memset(data, 0, sizeof(data));
            data[0] = words[i];
            data[1] = sizes[i];
            GL_EXTCALL(glProgramUniform4uiv(program->id, program->ps.merged_location[i], 1, data));
        }
    }
    if (!(mask = program->ps.const_mask))
    {
        checkGLcall("upload ps constants");
        return;
    }
    while (mask)
    {
        i = wined3d_bit_scan(&mask);
        if (i >= shader->reg_maps.sampler_map.count)
            continue;
        e = &shader->reg_maps.sampler_map.entries[i];
        memset(data, 0, sizeof(data));
        if (e->resource_idx < ARRAY_SIZE(shader->reg_maps.resource_info)
                && (view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][e->resource_idx])
                && wined3d_shader_resource_view_gl_constant(view,
                shader->reg_maps.resource_info[e->resource_idx].data_type, data))
            data[4] = data[5] = data[6] = data[7] = 1;
        GL_EXTCALL(glProgramUniform4uiv(program->id, program->ps.const_location[i], 2, data));
    }
    checkGLcall("upload ps constants");
}

/* WINESKIN: the level and layer of the depth view and the margin of its format, for the own depth test of the
 * pixel shader of the program selected for the draw (shader_glsl_generate_early_z()). */
void wined3d_glsl_upload_early_z(struct wined3d_context_gl *context_gl, const float *value)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *program;

    if (context_gl->c.device->shader_backend != &glsl_shader_backend || !ctx_data
            || !(program = ctx_data->glsl_program) || program->ps.early_z_location == -1
            || !memcmp(program->ps.early_z_value, value, sizeof(program->ps.early_z_value)))
        return;
    GL_EXTCALL(glUniform4fv(program->ps.early_z_location, 1, value));
    checkGLcall("upload early depth test");
    memcpy(program->ps.early_z_value, value, sizeof(program->ps.early_z_value));
}

void wined3d_glsl_upload_nvfp_bases(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *program;
    unsigned int base_count, ctr_count, type;
    bool zero;

    if (!gl_info->nv_fastpath || context_gl->c.device->shader_backend != &glsl_shader_backend || !ctx_data)
        return;
    if (!(program = ctx_data->glsl_program))
        return;
    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        struct glsl_nvfp_stage *stage = &program->nvfp[type];

        if (stage->base_location == -1 && stage->ctr_location == -1)
            continue;
        base_count = stage->base_location == -1 ? 0 : stage->base_count;
        ctr_count = stage->ctr_location == -1 ? 0 : stage->ctr_count;
        zero = wined3d_glsl_nvfp_bases_zero(context_gl, 0, base_count)
                && wined3d_glsl_nvfp_bases_zero(context_gl, MAX_UNORDERED_ACCESS_VIEWS, ctr_count);
        if (zero && stage->base_zero)
            continue;
        TRACE_(d3d_nvfp)("program %u stage %u location %d: bases %08x:%08x/%#x %08x:%08x/%#x.\n", program->id,
                type, stage->base_location, context_gl->nvfp_base[0][1], context_gl->nvfp_base[0][0],
                context_gl->nvfp_base[0][2], context_gl->nvfp_base[1][1], context_gl->nvfp_base[1][0],
                context_gl->nvfp_base[1][2]);
        /* The program is named explicitly, so the upload does not depend on which
         * program is bound; wined3d loads the unsigned-integer setters only as
         * glProgramUniform4uiv and the EXT_gpu_shader4 glUniform4uivEXT. */
        if (gl_info->gl_ops.ext.p_glProgramUniform4uiv)
        {
            if (base_count)
                GL_EXTCALL(glProgramUniform4uiv(program->id, stage->base_location,
                        base_count, &context_gl->nvfp_base[0][0]));
            if (ctr_count)
                GL_EXTCALL(glProgramUniform4uiv(program->id, stage->ctr_location,
                        ctr_count, &context_gl->nvfp_base[MAX_UNORDERED_ACCESS_VIEWS][0]));
        }
        else if (gl_info->gl_ops.ext.p_glUniform4uivEXT)
        {
            if (base_count)
                GL_EXTCALL(glUniform4uivEXT(stage->base_location, base_count, &context_gl->nvfp_base[0][0]));
            if (ctr_count)
                GL_EXTCALL(glUniform4uivEXT(stage->ctr_location, ctr_count,
                        &context_gl->nvfp_base[MAX_UNORDERED_ACCESS_VIEWS][0]));
        }
        else
        {
            WARN_(d3d_nvfp)("No unsigned-integer uniform setter is loaded.\n");
            return;
        }
        stage->base_zero = zero;
    }
    /* WINESKIN: the active occlusion query's counter, for a draw that counts
     * its samples (wined3d_context_gl_prepare_nvfp_query()). */
    if (context_gl->nvfp_query && program->nvfp_query_location != -1 && context_gl->active_occlusion_query
            && gl_info->gl_ops.ext.p_glProgramUniform4uiv)
    {
        UINT64 va = context_gl->active_occlusion_query->nvfp_counter.va;
        GLuint value[4] = {(GLuint)va, (GLuint)(va >> 32), !!va, 0};

        GL_EXTCALL(glProgramUniform4uiv(program->id, program->nvfp_query_location, 1, value));
        wined3d_context_gl_bind_nvfp_query(context_gl, state->shader[WINED3D_SHADER_TYPE_PIXEL]);
    }
    checkGLcall("upload nvfp_base");
}

/* WINESKIN: whether the stage "type" of the program selected for the draw
 * runs a translation (shader_glsl_nvfp_translate()): its body is registered
 * and the assembler hook did not refuse it the last time the driver assembled
 * the program. The driver assembles a program at its first draw or while
 * linking it; until then the translation counts as used. The hook is asked
 * until it has used the translation once. */
static bool wined3d_glsl_nvfp_stage_active(struct glsl_shader_prog_link *program, enum wined3d_shader_type type)
{
    struct glsl_nvfp_stage *stage = &program->nvfp[type];

    if (!stage->id)
        return false;
    if (stage->state <= 0)
        stage->state = wined3d_nv_fastpath_program_state(stage->id);
    return stage->state >= 0;
}

/* WINESKIN: whether a stage of the program selected for the draw runs a
 * translation that reaches texture views (wined3d_glsl_nvfp_stage_active()). */
bool wined3d_glsl_nvfp_program_active(struct wined3d_context_gl *context_gl)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    struct glsl_shader_prog_link *program;
    unsigned int type;

    if (!ctx_data || !(program = ctx_data->glsl_program))
        return false;
    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        if (program->nvfp[type].texture_mask && wined3d_glsl_nvfp_stage_active(program, type))
            return true;
    }
    return false;
}

/* WINESKIN: the texture views the translation of stage "type" of the program
 * selected for the draw reaches through linear shadows (*mask) and of them
 * those it writes (*write_mask), both zero for a stage without a translation
 * in use (view.c, wined3d_context_gl_prepare_nvfp_texture_uavs()). */
void wined3d_glsl_nvfp_texture_views(struct wined3d_context_gl *context_gl, enum wined3d_shader_type type,
        uint64_t *mask, uint64_t *write_mask)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    struct glsl_shader_prog_link *program;

    *mask = *write_mask = 0;
    if (!ctx_data || !(program = ctx_data->glsl_program) || type >= WINED3D_SHADER_TYPE_GRAPHICS_COUNT
            || !program->nvfp[type].texture_mask || !wined3d_glsl_nvfp_stage_active(program, type))
        return;
    *mask = program->nvfp[type].texture_mask;
    *write_mask = program->nvfp[type].texture_write_mask;
}

/* WINESKIN: the uniforms of one stage's samplers that read texture copies (texture_pool_gl.c). */
static void shader_glsl_load_stage_pool(const struct wined3d_gl_info *gl_info, const struct wined3d_state *state,
        enum wined3d_shader_type type, uint32_t mask, const GLint *locations, float (*values)[4])
{
    float params[4];
    unsigned int i;

    while (mask)
    {
        i = wined3d_bit_scan(&mask);
        if (locations[i] == -1 || !wined3d_texture_pool_get_params(state, type, i, params)
                || !memcmp(params, values[i], sizeof(params)))
            continue;
        GL_EXTCALL(glUniform4fv(locations[i], 1, params));
        memcpy(values[i], params, sizeof(params));
    }
}

/* WINESKIN: the uniforms of the samplers that read texture copies, for the program in use and the state's
 * bindings (texture_pool_gl.c). Context activation is done by the caller. */
void wined3d_glsl_load_pool(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    const struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *program;

    if (context_gl->c.device->shader_backend != &glsl_shader_backend || !ctx_data
            || !(program = ctx_data->glsl_program))
        return;
    shader_glsl_load_stage_pool(gl_info, state, WINED3D_SHADER_TYPE_PIXEL, context_gl->ps_pool_mask,
            program->ps.pool_location, program->ps.pool_value);
    shader_glsl_load_stage_pool(gl_info, state, WINED3D_SHADER_TYPE_VERTEX, context_gl->vs_pool_mask,
            program->vs.pool_location, program->vs.pool_value);
    checkGLcall("load texture pool uniforms");
}

/* WINESKIN: the NVIDIA driver of OS X 10.9 cannot take some number of draws, between 129 and 256, that
 * use one program with the same uniform values in the commands it submits to the GPU at a time: small
 * draws fit that many into a submission, the GPU's channel then takes an error ("NVDA(OpenGL): Channel
 * exception! ... DMA Engine Error (FIFO Error 8)") and every later call that waits for the GPU hangs.
 * Psychonauts 2 draws its first level's interface that way, some 890 rectangles of four vertices with
 * one pair of shaders and nothing loaded in between, a few other draws among them; it hung there on
 * every run. Flushing every 128 draws survives, every 256 does not; flushing after other kinds of
 * draws, after uploads or after a number of textures does not help. Draws that load uniforms for
 * themselves come by the thousand in other programs (The Witness, Sable, Abzu) and do no harm.
 *
 * "loaded" says that the draw loaded uniforms of the program. A draw that did not, with a program that
 * WINED3D_PROGRAM_DRAWS_MAX such draws have used since it last loaded any, the last flush made here and
 * the last buffer swap, flushes the queued commands first. */
#define WINED3D_PROGRAM_DRAWS_MAX 100

static void shader_glsl_count_program_draw(struct wined3d_context_gl *context_gl,
        struct glsl_shader_prog_link *program, bool loaded)
{
    if (!program)
        return;
    if (loaded || program->draw_serial != context_gl->program_draw_serial)
    {
        program->draw_serial = context_gl->program_draw_serial;
        program->draws = 0;
        if (loaded)
        {
            wined3d_op_ring_note(WINED3D_OP_RING_PROGRAM_DRAW, program->id, 0, 1, 0); /* see op_ring.c */
            return;
        }
    }
    if (++program->draws <= WINED3D_PROGRAM_DRAWS_MAX)
    {
        wined3d_op_ring_note(WINED3D_OP_RING_PROGRAM_DRAW, program->id, program->draws, 0, 0);
        return;
    }

    TRACE_(d3d_perf)("Flushing after %u draws with one program.\n", WINED3D_PROGRAM_DRAWS_MAX);
    context_gl->gl_info->gl_ops.gl.p_glFlush();
    program->draw_serial = ++context_gl->program_draw_serial;
    program->draws = 1;
    wined3d_op_ring_note(WINED3D_OP_RING_PROGRAM_DRAW, program->id, program->draws, 0, 1);
}

/* WINESKIN: which sampler map entries of the state's graphics shaders are sampled
 * with a minimum or maximum filter the shader computes follows the shaders and the samplers bound: a stage
 * whose entries changed selects its shader's variant again. It runs for each draw while such a sampler is
 * alive (wined3d_minmax_sampler_count) or the last draw's program computed one. */
static void shader_glsl_update_minmax(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    static const enum wined3d_shader_type types[] =
    {
        WINED3D_SHADER_TYPE_VERTEX, WINED3D_SHADER_TYPE_HULL, WINED3D_SHADER_TYPE_DOMAIN,
        WINED3D_SHADER_TYPE_GEOMETRY, WINED3D_SHADER_TYPE_PIXEL,
    };
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_shader *shader;
    bool minmax = false;
    unsigned int i;
    uint32_t mask;

    for (i = 0; i < ARRAY_SIZE(types); ++i)
    {
        mask = (shader = state->shader[types[i]]) ? wined3d_shader_get_minmax_mask(shader, state) : 0;
        if (mask != ctx_data->minmax_mask[types[i]])
        {
            ctx_data->minmax_mask[types[i]] = mask;
            context_gl->c.shader_update_mask |= 1u << types[i];
        }
        if (mask)
            minmax = true;
    }
    ctx_data->minmax = minmax;
}

/* WINESKIN: loads the uniforms of the selected program's minimum and maximum filters
 * (shader_glsl_generate_minmax_functions()) from the samplers and views bound. Context activation is done by
 * the caller. */
static void shader_glsl_load_minmax(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    struct glsl_shader_prog_link *program = ctx_data->glsl_program;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_shader_sampler_map_entry *entry;
    const struct wined3d_shader_resource_view *view;
    const struct wined3d_sampler_desc *desc;
    const struct wined3d_shader *shader;
    unsigned int type, i;
    uint32_t mask;
    char name[32];
    float p[8];

    if (!program)
        return;
    if (!program->minmax_locations)
    {
        if (!(program->minmax_locations = malloc(WINED3D_SHADER_TYPE_GRAPHICS_COUNT * sizeof(*program->minmax_locations))))
            return;
        for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
        {
            shader = state->shader[type];
            for (i = 0; i < 32; ++i)
            {
                program->minmax_locations[type][i] = -1;
                if (!(ctx_data->minmax_mask[type] & (1u << i)) || !shader)
                    continue;
                snprintf(name, sizeof(name), "%s_minmax%u_p", shader_glsl_get_prefix(type),
                        shader->reg_maps.sampler_map.entries[i].bind_idx);
                program->minmax_locations[type][i] = GL_EXTCALL(glGetUniformLocation(program->id, name));
            }
        }
    }

    for (type = 0; type < WINED3D_SHADER_TYPE_GRAPHICS_COUNT; ++type)
    {
        if (!(mask = ctx_data->minmax_mask[type]) || !(shader = state->shader[type]))
            continue;
        while (mask)
        {
            i = wined3d_bit_scan(&mask);
            entry = &shader->reg_maps.sampler_map.entries[i];
            if (program->minmax_locations[type][i] == -1 || !state->sampler[type][entry->sampler_idx])
                continue;
            desc = &state->sampler[type][entry->sampler_idx]->desc;
            p[0] = desc->lod_bias;
            p[1] = desc->min_lod;
            p[2] = desc->max_lod;
            p[3] = desc->reduction_mode == WINED3D_FILTER_REDUCTION_MINIMUM ? -1.0f : 1.0f;
            p[4] = desc->mag_filter != WINED3D_TEXF_POINT;
            p[5] = desc->min_filter != WINED3D_TEXF_POINT;
            p[6] = desc->mip_filter == WINED3D_TEXF_LINEAR;
            p[7] = max(desc->max_anisotropy, 1u);
            /* The view's lowest level of detail, counted from its first level. */
            if ((view = state->shader_resource_view[type][entry->resource_idx])
                    && view->resource->type != WINED3D_RTYPE_BUFFER)
                p[1] = max(p[1], view->min_lod - view->desc.u.texture.level_idx);
            GL_EXTCALL(glUniform4fv(program->minmax_locations[type][i], 2, p));
        }
    }
    checkGLcall("load minimum and maximum filter uniforms");
}

static void shader_glsl_apply_draw_state(void *shader_priv, struct wined3d_context *context,
        const struct wined3d_state *state)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct shader_glsl_priv *priv = shader_priv;
    bool uniforms_loaded; /* WINESKIN */

    shader_glsl_update_legacy_states(context_gl, state);

    /* WINESKIN: sRGB writes follow the render target view as well as the
     * pixel shader: without ARB_texture_view, sRGB and other views of a
     * texture draw to the same sRGB attachment (srgb_view_internal). Code
     * that sets GL_FRAMEBUFFER_SRGB for itself invalidates the pixel shader.
    if (context_gl->gl_info->supported[ARB_FRAMEBUFFER_SRGB]
            && (context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_PIXEL)))
        state_srgbwrite(&context_gl->c, state, STATE_RENDER(WINED3D_RS_SRGBWRITEENABLE));
    (WINESKIN) */
    if (context_gl->gl_info->supported[ARB_FRAMEBUFFER_SRGB])
    {
        struct glsl_context_data *ctx_data = context->shader_backend_data;
        BOOL srgb_write = needs_srgb_write(context->d3d_info, state, &state->fb);

        if ((context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_PIXEL))
                || srgb_write != ctx_data->srgb_write)
        {
            state_srgbwrite(&context_gl->c, state, STATE_RENDER(WINED3D_RS_SRGBWRITEENABLE));
            ctx_data->srgb_write = srgb_write;
        }
    }

    /* WINESKIN: see shader_glsl_update_minmax() */
    if (wined3d_minmax_sampler_count || ((struct glsl_context_data *)context->shader_backend_data)->minmax)
        shader_glsl_update_minmax(context_gl, state);

    if (context->shader_update_mask & ~(1u << WINED3D_SHADER_TYPE_COMPUTE))
        shader_glsl_update_graphics_program(priv, context_gl, state);

    uniforms_loaded = !!context->constant_update_mask; /* WINESKIN */
    if (context->constant_update_mask)
        shader_glsl_load_constants(priv, context, state);
    /* WINESKIN: see shader_glsl_load_minmax() */
    if (((struct glsl_context_data *)context->shader_backend_data)->minmax)
        shader_glsl_load_minmax(context_gl, state);

    /* WINESKIN */
    {
        const struct glsl_context_data *ctx_data = context->shader_backend_data;

        if (ctx_data->glsl_program && ctx_data->glsl_program->uses_levels)
            shader_glsl_load_level_counts(context_gl, ctx_data->glsl_program, state);
        if (ctx_data->glsl_program && ctx_data->glsl_program->cb_uniforms.count
                && wined3d_cb_uniforms_load(&ctx_data->glsl_program->cb_uniforms, context_gl,
                    ctx_data->glsl_program->id, state))
            uniforms_loaded = true;
        wined3d_cb_uniforms_update_blocks(ctx_data->glsl_program ? &ctx_data->glsl_program->cb_uniforms : NULL,
                context_gl, state);
        shader_glsl_count_program_draw(context_gl, ctx_data->glsl_program, uniforms_loaded);
    }
}

static void shader_glsl_update_compute_program(struct shader_glsl_priv *priv,
        struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    GLuint program_id, prev_id;

    prev_id = ctx_data->glsl_program ? ctx_data->glsl_program->id : 0;
    set_glsl_compute_shader_program(context_gl, state, priv, ctx_data);
    program_id = ctx_data->glsl_program ? ctx_data->glsl_program->id : 0;

    TRACE("Using GLSL program %u.\n", program_id);

    if (prev_id != program_id)
    {
        GL_EXTCALL(glUseProgram(program_id));
        checkGLcall("glUseProgram");
    }

    context_gl->c.shader_update_mask |= (1u << WINED3D_SHADER_TYPE_PIXEL)
            | (1u << WINED3D_SHADER_TYPE_VERTEX)
            | (1u << WINED3D_SHADER_TYPE_GEOMETRY)
            | (1u << WINED3D_SHADER_TYPE_HULL)
            | (1u << WINED3D_SHADER_TYPE_DOMAIN);
}

static void shader_glsl_apply_compute_state(void *shader_priv, struct wined3d_context *context,
        const struct wined3d_state *state)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct shader_glsl_priv *priv = shader_priv;

    if (context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_COMPUTE))
        shader_glsl_update_compute_program(priv, context_gl, state);
}

/* "context" is not necessarily the currently active context. */
static void shader_glsl_invalidate_current_program(struct wined3d_context *context)
{
    struct glsl_context_data *ctx_data = context->shader_backend_data;

    ctx_data->glsl_program = NULL;
    context->shader_update_mask = (1u << WINED3D_SHADER_TYPE_PIXEL)
            | (1u << WINED3D_SHADER_TYPE_VERTEX)
            | (1u << WINED3D_SHADER_TYPE_GEOMETRY)
            | (1u << WINED3D_SHADER_TYPE_HULL)
            | (1u << WINED3D_SHADER_TYPE_DOMAIN)
            | (1u << WINED3D_SHADER_TYPE_COMPUTE);
}

/* Context activation is done by the caller. */
static void shader_glsl_disable(void *shader_priv, struct wined3d_context *context)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct glsl_context_data *ctx_data = context->shader_backend_data;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct shader_glsl_priv *priv = shader_priv;

    shader_glsl_invalidate_current_program(context);
    GL_EXTCALL(glUseProgram(0));
    checkGLcall("glUseProgram");

    priv->vertex_pipe->vp_disable(context);
    priv->fragment_pipe->fp_disable(context);

    if (needs_legacy_glsl_syntax(gl_info) && gl_info->supported[ARB_COLOR_BUFFER_FLOAT])
    {
        ctx_data->vertex_color_clamp = GL_FIXED_ONLY_ARB;
        GL_EXTCALL(glClampColorARB(GL_CLAMP_VERTEX_COLOR_ARB, GL_FIXED_ONLY_ARB));
        checkGLcall("glClampColorARB");
    }
}

static void shader_glsl_invalidate_contexts_program(struct wined3d_device *device,
        const struct glsl_shader_prog_link *program)
{
    const struct glsl_context_data *ctx_data;
    struct wined3d_context *context;
    unsigned int i;

    for (i = 0; i < device->context_count; ++i)
    {
        context = device->contexts[i];
        ctx_data = context->shader_backend_data;

        if (ctx_data->glsl_program == program)
            shader_glsl_invalidate_current_program(context);
    }
}

static void shader_glsl_destroy(struct wined3d_shader *shader)
{
    struct glsl_shader_private *shader_data = shader->backend_data;
    struct wined3d_device *device = shader->device;
    struct shader_glsl_priv *priv = device->shader_priv;
    const struct wined3d_gl_info *gl_info;
    const struct list *linked_programs;
    struct wined3d_context *context;

    /* WINESKIN: a compute shader's OpenCL kernels. */
    if (shader_data)
    {
        unsigned int i;

        for (i = 0; i < shader_data->cl_kernel_count; ++i)
        {
            wined3d_cl_release_kernel(shader_data->cl_kernels[i].handle);
            free(shader_data->cl_kernels[i].bindings);
        }
        free(shader_data->cl_kernels);
        shader_data->cl_kernels = NULL;
        shader_data->cl_kernel_count = 0;
        shader_cs_ps_destroy(device, shader_data); /* WINESKIN: see glsl_cs_ps.h */
    }

    if (!shader_data || !shader_data->num_gl_shaders)
    {
        free(shader_data);
        shader->backend_data = NULL;
        return;
    }

    context = context_acquire(device, NULL, 0);
    gl_info = wined3d_context_gl(context)->gl_info;

    TRACE("Deleting linked programs.\n");
    linked_programs = &shader->linked_programs;
    /* WINESKIN: the shader objects of a shader no program was linked for are
     * deleted too: such a shader holds a use of the objects it shares (struct
     * glsl_shared_shader). */
    /* if (!list_empty(linked_programs)) */
    {
        struct glsl_shader_prog_link *entry, *entry2;
        UINT i;

        switch (shader->reg_maps.shader_version.type)
        {
            case WINED3D_SHADER_TYPE_PIXEL:
            {
                struct glsl_ps_compiled_shader *gl_shaders = shader_data->gl_shaders.ps;

                for (i = 0; i < shader_data->num_gl_shaders; ++i)
                {
                    TRACE("Deleting pixel shader %u.\n", gl_shaders[i].id);
                    /* GL_EXTCALL(glDeleteShader(gl_shaders[i].id)); */
                    shader_glsl_release_object(gl_info, gl_shaders[i].id); /* WINESKIN */
                    checkGLcall("glDeleteShader");
                    shader_glsl_nvfp_free(gl_shaders[i].nvfp); /* WINESKIN */
                }
                free(shader_data->gl_shaders.ps);

                LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, linked_programs,
                        struct glsl_shader_prog_link, ps.shader_entry)
                {
                    shader_glsl_invalidate_contexts_program(device, entry);
                    delete_glsl_program_entry(priv, gl_info, entry);
                }

                break;
            }

            case WINED3D_SHADER_TYPE_VERTEX:
            {
                struct glsl_vs_compiled_shader *gl_shaders = shader_data->gl_shaders.vs;

                for (i = 0; i < shader_data->num_gl_shaders; ++i)
                {
                    TRACE("Deleting vertex shader %u.\n", gl_shaders[i].id);
                    /* GL_EXTCALL(glDeleteShader(gl_shaders[i].id)); */
                    shader_glsl_release_object(gl_info, gl_shaders[i].id); /* WINESKIN */
                    shader_glsl_nvfp_free(gl_shaders[i].nvfp); /* WINESKIN */
                    checkGLcall("glDeleteShader");
                }
                free(shader_data->gl_shaders.vs);

                LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, linked_programs,
                        struct glsl_shader_prog_link, vs.shader_entry)
                {
                    shader_glsl_invalidate_contexts_program(device, entry);
                    delete_glsl_program_entry(priv, gl_info, entry);
                }

                break;
            }

            case WINED3D_SHADER_TYPE_HULL:
            {
                struct glsl_hs_compiled_shader *gl_shaders = shader_data->gl_shaders.hs;

                for (i = 0; i < shader_data->num_gl_shaders; ++i)
                {
                    TRACE("Deleting hull shader %u.\n", gl_shaders[i].id);
                    /* GL_EXTCALL(glDeleteShader(gl_shaders[i].id)); */
                    shader_glsl_release_object(gl_info, gl_shaders[i].id); /* WINESKIN */
                    shader_glsl_nvfp_free(gl_shaders[i].nvfp); /* WINESKIN */
                    checkGLcall("glDeleteShader");
                }
                free(shader_data->gl_shaders.hs);

                LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, linked_programs,
                        struct glsl_shader_prog_link, hs.shader_entry)
                {
                    shader_glsl_invalidate_contexts_program(device, entry);
                    delete_glsl_program_entry(priv, gl_info, entry);
                }

                break;
            }

            case WINED3D_SHADER_TYPE_DOMAIN:
            {
                struct glsl_ds_compiled_shader *gl_shaders = shader_data->gl_shaders.ds;

                for (i = 0; i < shader_data->num_gl_shaders; ++i)
                {
                    TRACE("Deleting domain shader %u.\n", gl_shaders[i].id);
                    /* GL_EXTCALL(glDeleteShader(gl_shaders[i].id)); */
                    shader_glsl_release_object(gl_info, gl_shaders[i].id); /* WINESKIN */
                    shader_glsl_nvfp_free(gl_shaders[i].nvfp); /* WINESKIN */
                    checkGLcall("glDeleteShader");
                }
                free(shader_data->gl_shaders.ds);

                LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, linked_programs,
                        struct glsl_shader_prog_link, ds.shader_entry)
                {
                    shader_glsl_invalidate_contexts_program(device, entry);
                    delete_glsl_program_entry(priv, gl_info, entry);
                }

                break;
            }

            case WINED3D_SHADER_TYPE_GEOMETRY:
            {
                struct glsl_gs_compiled_shader *gl_shaders = shader_data->gl_shaders.gs;

                for (i = 0; i < shader_data->num_gl_shaders; ++i)
                {
                    TRACE("Deleting geometry shader %u.\n", gl_shaders[i].id);
                    /* GL_EXTCALL(glDeleteShader(gl_shaders[i].id)); */
                    shader_glsl_release_object(gl_info, gl_shaders[i].id); /* WINESKIN */
                    shader_glsl_nvfp_free(gl_shaders[i].nvfp); /* WINESKIN */
                    checkGLcall("glDeleteShader");
                }
                free(shader_data->gl_shaders.gs);

                LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, linked_programs,
                        struct glsl_shader_prog_link, gs.shader_entry)
                {
                    shader_glsl_invalidate_contexts_program(device, entry);
                    delete_glsl_program_entry(priv, gl_info, entry);
                }

                break;
            }

            case WINED3D_SHADER_TYPE_COMPUTE:
            {
                struct glsl_cs_compiled_shader *gl_shaders = shader_data->gl_shaders.cs;

                for (i = 0; i < shader_data->num_gl_shaders; ++i)
                {
                    TRACE("Deleting compute shader %u.\n", gl_shaders[i].id);
                    /* GL_EXTCALL(glDeleteShader(gl_shaders[i].id)); */
                    shader_glsl_release_object(gl_info, gl_shaders[i].id); /* WINESKIN */
                    checkGLcall("glDeleteShader");
                }
                free(shader_data->gl_shaders.cs);

                LIST_FOR_EACH_ENTRY_SAFE(entry, entry2, linked_programs,
                        struct glsl_shader_prog_link, cs.shader_entry)
                {
                    shader_glsl_invalidate_contexts_program(device, entry);
                    delete_glsl_program_entry(priv, gl_info, entry);
                }

                break;
            }

            default:
                ERR("Unhandled shader type %#x.\n", shader->reg_maps.shader_version.type);
                break;
        }
    }

    free(shader->backend_data);
    shader->backend_data = NULL;

    context_release(context);
}

static int glsl_program_key_compare(const void *key, const struct wine_rb_entry *entry)
{
    const struct glsl_program_key *k = key;
    const struct glsl_shader_prog_link *prog = WINE_RB_ENTRY_VALUE(entry,
            const struct glsl_shader_prog_link, program_lookup_entry);
    int ret;

    if ((ret = wined3d_uint32_compare(k->vs_id, prog->vs.id)))
        return ret;
    if ((ret = wined3d_uint32_compare(k->ps_id, prog->ps.id)))
        return ret;
    if ((ret = wined3d_uint32_compare(k->gs_id, prog->gs.id)))
        return ret;
    if ((ret = wined3d_uint32_compare(k->hs_id, prog->hs.id)))
        return ret;
    if ((ret = wined3d_uint32_compare(k->ds_id, prog->ds.id)))
        return ret;
    if ((ret = wined3d_uint32_compare(k->cs_id, prog->cs.id)))
        return ret;

    return 0;
}

static BOOL constant_heap_init(struct constant_heap *heap, unsigned int constant_count)
{
    SIZE_T size = (constant_count + 1) * sizeof(*heap->entries)
            + constant_count * sizeof(*heap->contained)
            + constant_count * sizeof(*heap->positions);
    void *mem;

    if (!(mem = malloc(size)))
    {
        ERR("Failed to allocate memory\n");
        return FALSE;
    }

    heap->entries = mem;
    heap->entries[1].version = 0;
    heap->contained = (BOOL *)(heap->entries + constant_count + 1);
    memset(heap->contained, 0, constant_count * sizeof(*heap->contained));
    heap->positions = (unsigned int *)(heap->contained + constant_count);
    heap->size = 1;

    return TRUE;
}

static void constant_free(struct constant_heap *heap)
{
    free(heap->entries);
}

static HRESULT shader_glsl_alloc(struct wined3d_device *device, const struct wined3d_vertex_pipe_ops *vertex_pipe,
        const struct wined3d_fragment_pipe_ops *fragment_pipe)
{
    SIZE_T stack_size = wined3d_log2i(max(WINED3D_MAX_VS_CONSTS_F, WINED3D_MAX_PS_CONSTS_F)) + 1;
    void *vertex_priv, *fragment_priv;
    struct shader_glsl_priv *priv;

    if (!(priv = calloc(1, sizeof(*priv))))
        return E_OUTOFMEMORY;

    if (wined3d_settings.shader_backend == WINED3D_SHADER_BACKEND_GLSL_VKD3D)
    {
        TRACE("Using %s.\n", vkd3d_shader_get_version(NULL, NULL));
        priv->use_vkd3d = true;
    }

    string_buffer_list_init(&priv->string_buffers);

    if (!(vertex_priv = vertex_pipe->vp_alloc(&glsl_shader_backend, priv)))
    {
        ERR("Failed to initialize vertex pipe.\n");
        free(priv);
        return E_FAIL;
    }

    if (!(fragment_priv = fragment_pipe->alloc_private(&glsl_shader_backend, priv)))
    {
        ERR("Failed to initialize fragment pipe.\n");
        vertex_pipe->vp_free(device, NULL);
        free(priv);
        return E_FAIL;
    }

    if (!string_buffer_init(&priv->shader_buffer))
    {
        ERR("Failed to initialize shader buffer.\n");
        goto fail;
    }

    if (!(priv->stack = calloc(stack_size, sizeof(*priv->stack))))
    {
        ERR("Failed to allocate memory.\n");
        goto fail;
    }

    if (!constant_heap_init(&priv->vconst_heap, WINED3D_MAX_VS_CONSTS_F))
    {
        ERR("Failed to initialize vertex shader constant heap\n");
        goto fail;
    }

    if (!constant_heap_init(&priv->pconst_heap, WINED3D_MAX_PS_CONSTS_F))
    {
        ERR("Failed to initialize pixel shader constant heap\n");
        goto fail;
    }

    wine_rb_init(&priv->program_lookup, glsl_program_key_compare);
    /* WINESKIN: see struct glsl_shared_shader */
    wine_rb_init(&priv->shared_by_hash, glsl_shared_shader_compare_hash);
    wine_rb_init(&priv->shared_by_id, glsl_shared_shader_compare_id);
    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    list_init(&priv->release.idle);
#ifndef _WIN64
    if (!(priv->release.enabled = !getenv("WINESKIN_NO_SHADER_RELEASE")))
        TRACE_(d3d_perf)("Shader objects keep their code (WINESKIN_NO_SHADER_RELEASE).\n");
    priv->release.always = priv->release.enabled && getenv("WINESKIN_SHADER_RELEASE_ALWAYS");
    /* a small stack: it is address space too */
    if (!(priv->release.stop = CreateEventW(NULL, TRUE, FALSE, NULL))
            || !(priv->release.thread = CreateThread(NULL, 0x10000, shader_glsl_space_thread, priv,
            STACK_SIZE_PARAM_IS_A_RESERVATION, NULL)))
        ERR("Failed to watch the address space, error %lu.\n", GetLastError());
#endif

    priv->next_constant_version = 1;
    priv->vertex_pipe = vertex_pipe;
    priv->fragment_pipe = fragment_pipe;
    priv->legacy_lighting = device->wined3d->flags & WINED3D_LEGACY_FFP_LIGHTING;

    device->vertex_priv = vertex_priv;
    device->fragment_priv = fragment_priv;
    device->shader_priv = priv;

    return WINED3D_OK;

fail:
    constant_free(&priv->pconst_heap);
    constant_free(&priv->vconst_heap);
    free(priv->stack);
    string_buffer_free(&priv->shader_buffer);
    fragment_pipe->free_private(device, NULL);
    vertex_pipe->vp_free(device, NULL);
    free(priv);
    return E_OUTOFMEMORY;
}

/* Context activation is done by the caller. */
static void shader_glsl_free(struct wined3d_device *device, struct wined3d_context *context)
{
    struct shader_glsl_priv *priv = device->shader_priv;

    /* WINESKIN: see wined3d_glsl_make_shader_room() */
    if (priv->release.thread)
    {
        SetEvent(priv->release.stop);
        WaitForSingleObject(priv->release.thread, INFINITE);
        CloseHandle(priv->release.thread);
    }
    if (priv->release.stop)
        CloseHandle(priv->release.stop);
    wined3d_shader_precompile_stop(); /* WINESKIN */
    if (context) shader_glsl_free_object_pools(priv, wined3d_context_gl(context)->gl_info); /* WINESKIN */
    wine_rb_destroy(&priv->program_lookup, NULL, NULL);
    /* WINESKIN: see struct glsl_shared_shader */
    wine_rb_destroy(&priv->shared_by_id, NULL, NULL);
    wine_rb_destroy(&priv->shared_by_hash, glsl_shared_shader_free, NULL);
    constant_free(&priv->pconst_heap);
    constant_free(&priv->vconst_heap);
    free(priv->stack);
    string_buffer_list_cleanup(&priv->string_buffers);
    string_buffer_free(&priv->shader_buffer);
    priv->fragment_pipe->free_private(device, context);
    priv->vertex_pipe->vp_free(device, context);

    free(device->shader_priv);
    device->shader_priv = NULL;
}

static BOOL shader_glsl_allocate_context_data(struct wined3d_context *context)
{
    struct glsl_context_data *ctx_data;

    if (!(ctx_data = calloc(1, sizeof(*ctx_data))))
        return FALSE;
    ctx_data->vertex_color_clamp = GL_FIXED_ONLY_ARB;
    context->shader_backend_data = ctx_data;
    return TRUE;
}

/* WINESKIN: the stream output program of the current program (so_emu_gl.c),
 * built the first time it is asked for; 0 if it can't be. */
GLuint wined3d_glsl_so_emu_program(struct wined3d_context_gl *context_gl, const struct wined3d_state *state,
        unsigned int *components, GLint *scale_location)
{
    const struct wined3d_shader *vshader = state->shader[WINED3D_SHADER_TYPE_VERTEX];
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;
    struct shader_glsl_priv *priv = context_gl->c.device->shader_priv;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_shader_prog_link *entry;
    GLuint id;

    if (!(entry = ctx_data->glsl_program) || !vshader || !entry->vs.id)
        return 0;
    if (!entry->so_emu_state)
    {
        entry->so_emu_state = 2;
        /* Uniforms of the draw's program other than buffers, samplers and
         * immediate constants would have to be loaded here too. */
        if (entry->hs.id || entry->ds.id || entry->vs.base_vertex_id_location != -1 || entry->uses_levels)
            return 0;
        if (!shader_glsl_restore_object(context_gl, priv, vshader, entry->vs.id)) /* WINESKIN */
            return 0;
        if (!(id = wined3d_so_emu_build_program(context_gl, entry->vs.id, vshader,
                state->shader[WINED3D_SHADER_TYPE_GEOMETRY], state->primitive_type,
                &entry->so_emu_components, &entry->so_emu_scale_location)))
            return 0;
        GL_EXTCALL(glUseProgram(id));
        shader_glsl_load_program_resources(context_gl, priv, id, vshader);
        GL_EXTCALL(glUseProgram(entry->id));
        checkGLcall("stream output program resources");
        /* WINESKIN */
        {
            const struct wined3d_shader *cb_shaders[WINED3D_SHADER_TYPE_GRAPHICS_COUNT] = {NULL};

            cb_shaders[WINED3D_SHADER_TYPE_VERTEX] = vshader;
            wined3d_cb_uniforms_init(&entry->so_emu_cb_uniforms, gl_info, id, cb_shaders,
                    (const uint16_t (*)[WINED3D_MAX_CBS + 1])context_gl->cb_dynamic);
        }
        entry->so_emu_id = id;
        entry->so_emu_state = 1;
    }
    if (entry->so_emu_state != 1)
        return 0;
    if (entry->so_emu_cb_uniforms.count) /* WINESKIN: see cb_uniforms_gl.c */
        wined3d_cb_uniforms_load(&entry->so_emu_cb_uniforms, context_gl, entry->so_emu_id, state);
    wined3d_cb_uniforms_update_blocks(&entry->so_emu_cb_uniforms, context_gl, state); /* WINESKIN */
    *components = entry->so_emu_components;
    *scale_location = entry->so_emu_scale_location;
    return entry->so_emu_id;
}

/* WINESKIN: the program wined3d has made current for the draw. */
GLuint wined3d_glsl_so_emu_restore_program(struct wined3d_context_gl *context_gl)
{
    struct glsl_context_data *ctx_data = context_gl->c.shader_backend_data;

    return ctx_data->glsl_program ? ctx_data->glsl_program->id : 0;
}

static void shader_glsl_free_context_data(struct wined3d_context *context)
{
    free(context->shader_backend_data);
}

static void shader_glsl_init_context_state(struct wined3d_context *context)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;

    gl_info->gl_ops.gl.p_glEnable(GL_PROGRAM_POINT_SIZE);
    checkGLcall("GL_PROGRAM_POINT_SIZE");
}

static unsigned int shader_glsl_get_shader_model(const struct wined3d_gl_info *gl_info)
{
    /* WINESKIN: integer mix() is declared by the shaders themselves where
     * EXT_shader_integer_mix is missing (shader_glsl_declare_missing_builtins). */
    BOOL shader_model_4 = gl_info->glsl_version >= MAKEDWORD_VERSION(1, 50)
            && gl_info->supported[ARB_SHADER_BIT_ENCODING]
            && gl_info->supported[ARB_TEXTURE_SWIZZLE];
            // && gl_info->supported[EXT_SHADER_INTEGER_MIX]; (WINESKIN)

    if (shader_model_4
            && gl_info->supported[ARB_COMPUTE_SHADER]
            && gl_info->supported[ARB_CULL_DISTANCE]
            && gl_info->supported[ARB_DERIVATIVE_CONTROL]
            && gl_info->supported[ARB_GPU_SHADER5]
            && gl_info->supported[ARB_SHADER_ATOMIC_COUNTERS]
            && gl_info->supported[ARB_SHADER_IMAGE_LOAD_STORE]
            && gl_info->supported[ARB_SHADER_IMAGE_SIZE]
            && gl_info->supported[ARB_SHADING_LANGUAGE_PACKING]
            && gl_info->supported[ARB_TESSELLATION_SHADER]
            && gl_info->supported[ARB_TEXTURE_GATHER]
            && gl_info->supported[ARB_TRANSFORM_FEEDBACK3])
        return 5;

    /* WINESKIN: macOS's OpenGL 4.1 has the shader model 5 graphics pipeline
     * (OpenGL 4.0) but no compute shaders, unordered access views or atomic
     * counters. Shader model 5 vertex, hull, domain, geometry and pixel shaders
     * that use none of those translate. Compute shaders run on OpenCL
     * (cl_compute.c, glsl_cl.h). */
    if (shader_model_4
            && gl_info->supported[ARB_GPU_SHADER5]
            && gl_info->supported[ARB_TESSELLATION_SHADER]
            && gl_info->supported[ARB_TEXTURE_GATHER]
            && gl_info->supported[ARB_TRANSFORM_FEEDBACK3])
        return 5;

    if (shader_model_4)
        return 4;

    /* Support for texldd and texldl instructions in pixel shaders is required
     * for SM3. */
    if (shader_glsl_has_core_grad(gl_info) || gl_info->supported[ARB_SHADER_TEXTURE_LOD])
        return 3;

    return 2;
}

static void shader_glsl_get_caps(const struct wined3d_adapter *adapter, struct shader_caps *caps)
{
    const struct wined3d_gl_info *gl_info = &wined3d_adapter_gl_const(adapter)->gl_info;
    unsigned int shader_model = shader_glsl_get_shader_model(gl_info);

    TRACE("Shader model %u.\n", shader_model);

    memset(caps, 0, sizeof(*caps));

    caps->vs_version = min(wined3d_settings.max_sm_vs, shader_model);
    caps->hs_version = min(wined3d_settings.max_sm_hs, shader_model);
    caps->ds_version = min(wined3d_settings.max_sm_ds, shader_model);
    caps->gs_version = min(wined3d_settings.max_sm_gs, shader_model);
    caps->ps_version = min(wined3d_settings.max_sm_ps, shader_model);
    caps->cs_version = min(wined3d_settings.max_sm_cs, shader_model);

    caps->vs_version = gl_info->supported[ARB_VERTEX_SHADER] ? caps->vs_version : 0;
    caps->ps_version = gl_info->supported[ARB_FRAGMENT_SHADER] ? caps->ps_version : 0;

    caps->vs_uniform_count = min(WINED3D_MAX_VS_CONSTS_F, gl_info->limits.glsl_vs_float_constants);
    caps->ps_uniform_count = min(WINED3D_MAX_PS_CONSTS_F, gl_info->limits.glsl_ps_float_constants);
    caps->varying_count = gl_info->limits.glsl_varyings;

    /* FIXME: The following line is card dependent. -8.0 to 8.0 is the
     * Direct3D minimum requirement.
     *
     * Both GL_ARB_fragment_program and GLSL require a "maximum representable magnitude"
     * of colors to be 2^10, and 2^32 for other floats. Should we use 1024 here?
     *
     * The problem is that the refrast clamps temporary results in the shader to
     * [-MaxValue;+MaxValue]. If the card's max value is bigger than the one we advertize here,
     * then applications may miss the clamping behavior. On the other hand, if it is smaller,
     * the shader will generate incorrect results too. Unfortunately, GL deliberately doesn't
     * offer a way to query this.
     */
    if (shader_model >= 4)
        caps->ps_1x_max_value = FLT_MAX;
    else
        caps->ps_1x_max_value = 1024.0f;

    /* Ideally we'd only set caps like sRGB writes here if supported by both
     * the shader backend and the fragment pipe, but we can get called before
     * shader_glsl_alloc(). */
    if (needs_interpolation_qualifiers_for_shader_outputs(gl_info))
        caps->wined3d_caps |= WINED3D_SHADER_CAP_OUTPUT_INTERPOLATION;
    if (shader_glsl_full_ffp_varyings(gl_info))
        caps->wined3d_caps |= WINED3D_SHADER_CAP_FULL_FFP_VARYINGS;
}

static BOOL shader_glsl_color_fixup_supported(struct color_fixup_desc fixup)
{
    /* We support everything except YUV conversions. */
    return !is_complex_fixup(fixup);
}

#include "glsl_cl.h" /* WINESKIN */
#include "glsl_cs_ps.h" /* WINESKIN */

static const SHADER_HANDLER shader_glsl_instruction_handler_table[WINED3DSIH_TABLE_SIZE] =
{
    /* WINED3DSIH_ABS                              */ shader_glsl_map2gl,
    /* WINED3DSIH_ADD                              */ shader_glsl_binop,
    /* WINED3DSIH_AND                              */ shader_glsl_binop,
    /* WINED3DSIH_ATOMIC_AND                       */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_CMP_STORE                 */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_IADD                      */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_IMAX                      */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_IMIN                      */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_OR                        */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_UMAX                      */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_UMIN                      */ shader_glsl_atomic,
    /* WINED3DSIH_ATOMIC_XOR                       */ shader_glsl_atomic,
    /* WINED3DSIH_BEM                              */ shader_glsl_bem,
    /* WINED3DSIH_BFI                              */ shader_glsl_bitwise_op,
    /* WINED3DSIH_BFREV                            */ shader_glsl_map2gl,
    /* WINED3DSIH_BREAK                            */ shader_glsl_break,
    /* WINED3DSIH_BREAKC                           */ shader_glsl_breakc,
    /* WINED3DSIH_BREAKP                           */ shader_glsl_conditional_op,
    /* WINED3DSIH_BUFINFO                          */ shader_glsl_bufinfo,
    /* WINED3DSIH_CALL                             */ shader_glsl_call,
    /* WINED3DSIH_CALLNZ                           */ shader_glsl_callnz,
    /* WINED3DSIH_CASE                             */ shader_glsl_case,
    /* WINED3DSIH_CMP                              */ shader_glsl_conditional_move,
    /* WINED3DSIH_CND                              */ shader_glsl_cnd,
    /* WINED3DSIH_CONTINUE                         */ shader_glsl_continue,
    /* WINED3DSIH_CONTINUEP                        */ shader_glsl_conditional_op,
    /* WINED3DSIH_COUNTBITS                        */ shader_glsl_map2gl,
    /* WINED3DSIH_CRS                              */ shader_glsl_cross,
    /* WINED3DSIH_CUT                              */ shader_glsl_cut,
    /* WINED3DSIH_CUT_STREAM                       */ shader_glsl_cut,
    /* WINED3DSIH_DCL                              */ shader_glsl_nop,
    /* WINED3DSIH_DCL_CONSTANT_BUFFER              */ shader_glsl_nop,
    /* WINED3DSIH_DCL_FUNCTION_BODY                */ NULL,
    /* WINED3DSIH_DCL_FUNCTION_TABLE               */ NULL,
    /* WINED3DSIH_DCL_GLOBAL_FLAGS                 */ shader_glsl_nop,
    /* WINED3DSIH_DCL_GS_INSTANCES                 */ shader_glsl_nop,
    /* WINED3DSIH_DCL_HS_FORK_PHASE_INSTANCE_COUNT */ shader_glsl_nop,
    /* WINED3DSIH_DCL_HS_JOIN_PHASE_INSTANCE_COUNT */ shader_glsl_nop,
    /* WINED3DSIH_DCL_HS_MAX_TESSFACTOR            */ shader_glsl_nop,
    /* WINED3DSIH_DCL_IMMEDIATE_CONSTANT_BUFFER    */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INDEX_RANGE                  */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INDEXABLE_TEMP               */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT                        */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_CONTROL_POINT_COUNT    */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_PRIMITIVE              */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_PS                     */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_PS_SGV                 */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_PS_SIV                 */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_SGV                    */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INPUT_SIV                    */ shader_glsl_nop,
    /* WINED3DSIH_DCL_INTERFACE                    */ NULL,
    /* WINED3DSIH_DCL_OUTPUT                       */ shader_glsl_nop,
    /* WINED3DSIH_DCL_OUTPUT_CONTROL_POINT_COUNT   */ shader_glsl_nop,
    /* WINED3DSIH_DCL_OUTPUT_SIV                   */ shader_glsl_nop,
    /* WINED3DSIH_DCL_OUTPUT_TOPOLOGY              */ shader_glsl_nop,
    /* WINED3DSIH_DCL_RESOURCE_RAW                 */ shader_glsl_nop,
    /* WINED3DSIH_DCL_RESOURCE_STRUCTURED          */ shader_glsl_nop,
    /* WINED3DSIH_DCL_SAMPLER                      */ shader_glsl_nop,
    /* WINED3DSIH_DCL_STREAM                       */ shader_glsl_nop, /* WINESKIN */
    /* WINED3DSIH_DCL_TEMPS                        */ shader_glsl_nop,
    /* WINED3DSIH_DCL_TESSELLATOR_DOMAIN           */ shader_glsl_nop,
    /* WINED3DSIH_DCL_TESSELLATOR_OUTPUT_PRIMITIVE */ shader_glsl_nop,
    /* WINED3DSIH_DCL_TESSELLATOR_PARTITIONING     */ shader_glsl_nop,
    /* WINED3DSIH_DCL_TGSM_RAW                     */ shader_glsl_nop,
    /* WINED3DSIH_DCL_TGSM_STRUCTURED              */ shader_glsl_nop,
    /* WINED3DSIH_DCL_THREAD_GROUP                 */ shader_glsl_nop,
    /* WINED3DSIH_DCL_UAV_RAW                      */ shader_glsl_nop,
    /* WINED3DSIH_DCL_UAV_STRUCTURED               */ shader_glsl_nop,
    /* WINED3DSIH_DCL_UAV_TYPED                    */ shader_glsl_nop,
    /* WINED3DSIH_DCL_VERTICES_OUT                 */ shader_glsl_nop,
    /* WINED3DSIH_DEF                              */ shader_glsl_nop,
    /* WINED3DSIH_DEFAULT                          */ shader_glsl_default,
    /* WINED3DSIH_DEFB                             */ shader_glsl_nop,
    /* WINED3DSIH_DEFI                             */ shader_glsl_nop,
    /* WINED3DSIH_DIV                              */ shader_glsl_binop,
    /* WINED3DSIH_DP2                              */ shader_glsl_dot,
    /* WINED3DSIH_DP2ADD                           */ shader_glsl_dp2add,
    /* WINED3DSIH_DP3                              */ shader_glsl_dot,
    /* WINED3DSIH_DP4                              */ shader_glsl_dot,
    /* WINED3DSIH_DST                              */ shader_glsl_dst,
    /* WINED3DSIH_DSX                              */ shader_glsl_map2gl,
    /* WINED3DSIH_DSX_COARSE                       */ shader_glsl_map2gl,
    /* WINED3DSIH_DSX_FINE                         */ shader_glsl_map2gl,
    /* WINED3DSIH_DSY                              */ shader_glsl_map2gl,
    /* WINED3DSIH_DSY_COARSE                       */ shader_glsl_map2gl,
    /* WINED3DSIH_DSY_FINE                         */ shader_glsl_map2gl,
    /* WINED3DSIH_ELSE                             */ shader_glsl_else,
    /* WINED3DSIH_EMIT                             */ shader_glsl_emit,
    /* WINED3DSIH_EMIT_STREAM                      */ shader_glsl_emit,
    /* WINED3DSIH_ENDIF                            */ shader_glsl_end,
    /* WINED3DSIH_ENDLOOP                          */ shader_glsl_end,
    /* WINED3DSIH_ENDREP                           */ shader_glsl_end,
    /* WINED3DSIH_ENDSWITCH                        */ shader_glsl_endswitch, /* WINESKIN */
    /* WINED3DSIH_EQ                               */ shader_glsl_relop,
    /* WINED3DSIH_EVAL_CENTROID                    */ shader_glsl_interpolate, /* WINESKIN */
    /* WINED3DSIH_EVAL_SAMPLE_INDEX                */ shader_glsl_interpolate,
    /* WINED3DSIH_EVAL_SNAPPED                     */ shader_glsl_interpolate, /* WINESKIN */
    /* WINED3DSIH_EXP                              */ shader_glsl_scalar_op,
    /* WINED3DSIH_EXPP                             */ shader_glsl_expp,
    /* WINED3DSIH_F16TOF32                         */ shader_glsl_float16,
    /* WINED3DSIH_F32TOF16                         */ shader_glsl_float16,
    /* WINED3DSIH_FCALL                            */ NULL,
    /* WINED3DSIH_FIRSTBIT_HI                      */ shader_glsl_map2gl,
    /* WINED3DSIH_FIRSTBIT_LO                      */ shader_glsl_map2gl,
    /* WINED3DSIH_FIRSTBIT_SHI                     */ shader_glsl_map2gl,
    /* WINED3DSIH_FRC                              */ shader_glsl_map2gl,
    /* WINED3DSIH_FTOI                             */ shader_glsl_to_int,
    /* WINED3DSIH_FTOU                             */ shader_glsl_to_uint,
    /* WINED3DSIH_GATHER4                          */ shader_glsl_gather4,
    /* WINED3DSIH_GATHER4_C                        */ shader_glsl_gather4,
    /* WINED3DSIH_GATHER4_PO                       */ shader_glsl_gather4,
    /* WINED3DSIH_GATHER4_PO_C                     */ shader_glsl_gather4,
    /* WINED3DSIH_GE                               */ shader_glsl_relop,
    /* WINED3DSIH_HS_CONTROL_POINT_PHASE           */ shader_glsl_nop,
    /* WINED3DSIH_HS_DECLS                         */ shader_glsl_nop,
    /* WINED3DSIH_HS_FORK_PHASE                    */ shader_glsl_nop,
    /* WINED3DSIH_HS_JOIN_PHASE                    */ shader_glsl_nop,
    /* WINED3DSIH_IADD                             */ shader_glsl_binop,
    /* WINED3DSIH_IBFE                             */ shader_glsl_bitwise_op,
    /* WINED3DSIH_IEQ                              */ shader_glsl_relop,
    /* WINED3DSIH_IF                               */ shader_glsl_if,
    /* WINED3DSIH_IFC                              */ shader_glsl_ifc,
    /* WINED3DSIH_IGE                              */ shader_glsl_relop,
    /* WINED3DSIH_ILT                              */ shader_glsl_relop,
    /* WINED3DSIH_IMAD                             */ shader_glsl_mad,
    /* WINED3DSIH_IMAX                             */ shader_glsl_map2gl,
    /* WINED3DSIH_IMIN                             */ shader_glsl_map2gl,
    /* WINED3DSIH_IMM_ATOMIC_ALLOC                 */ shader_glsl_uav_counter,
    /* WINED3DSIH_IMM_ATOMIC_AND                   */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_CMP_EXCH              */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_CONSUME               */ shader_glsl_uav_counter,
    /* WINED3DSIH_IMM_ATOMIC_EXCH                  */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_IADD                  */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_IMAX                  */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_IMIN                  */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_OR                    */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_UMAX                  */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_UMIN                  */ shader_glsl_atomic,
    /* WINED3DSIH_IMM_ATOMIC_XOR                   */ shader_glsl_atomic,
    /* WINED3DSIH_IMUL                             */ shader_glsl_mul_extended,
    /* WINED3DSIH_INE                              */ shader_glsl_relop,
    /* WINED3DSIH_INEG                             */ shader_glsl_unary_op,
    /* WINED3DSIH_ISHL                             */ shader_glsl_binop,
    /* WINED3DSIH_ISHR                             */ shader_glsl_binop,
    /* WINED3DSIH_ITOF                             */ shader_glsl_to_float,
    /* WINED3DSIH_LABEL                            */ shader_glsl_label,
    /* WINED3DSIH_LD                               */ shader_glsl_ld,
    /* WINED3DSIH_LD2DMS                           */ shader_glsl_ld,
    /* WINED3DSIH_LD_RAW                           */ shader_glsl_ld_raw_structured,
    /* WINED3DSIH_LD_STRUCTURED                    */ shader_glsl_ld_raw_structured,
    /* WINED3DSIH_LD_UAV_TYPED                     */ shader_glsl_ld_uav,
    /* WINED3DSIH_LIT                              */ shader_glsl_lit,
    /* WINED3DSIH_LOD                              */ shader_glsl_lod, /* WINESKIN */
    /* WINED3DSIH_LOG                              */ shader_glsl_scalar_op,
    /* WINED3DSIH_LOGP                             */ shader_glsl_scalar_op,
    /* WINED3DSIH_LOOP                             */ shader_glsl_loop,
    /* WINED3DSIH_LRP                              */ shader_glsl_lrp,
    /* WINED3DSIH_LT                               */ shader_glsl_relop,
    /* WINED3DSIH_M3x2                             */ shader_glsl_mnxn,
    /* WINED3DSIH_M3x3                             */ shader_glsl_mnxn,
    /* WINED3DSIH_M3x4                             */ shader_glsl_mnxn,
    /* WINED3DSIH_M4x3                             */ shader_glsl_mnxn,
    /* WINED3DSIH_M4x4                             */ shader_glsl_mnxn,
    /* WINED3DSIH_MAD                              */ shader_glsl_mad,
    /* WINED3DSIH_MAX                              */ shader_glsl_map2gl,
    /* WINED3DSIH_MIN                              */ shader_glsl_map2gl,
    /* WINED3DSIH_MOV                              */ shader_glsl_mov,
    /* WINED3DSIH_MOVA                             */ shader_glsl_mov,
    /* WINED3DSIH_MOVC                             */ shader_glsl_conditional_move,
    /* WINED3DSIH_MUL                              */ shader_glsl_binop,
    /* WINED3DSIH_NE                               */ shader_glsl_relop,
    /* WINED3DSIH_NOP                              */ shader_glsl_nop,
    /* WINED3DSIH_NOT                              */ shader_glsl_unary_op,
    /* WINED3DSIH_NRM                              */ shader_glsl_nrm,
    /* WINED3DSIH_OR                               */ shader_glsl_binop,
    /* WINED3DSIH_PHASE                            */ shader_glsl_nop,
    /* WINED3DSIH_POW                              */ shader_glsl_pow,
    /* WINED3DSIH_RCP                              */ shader_glsl_scalar_op,
    /* WINED3DSIH_REP                              */ shader_glsl_rep,
    /* WINED3DSIH_RESINFO                          */ shader_glsl_resinfo,
    /* WINED3DSIH_RET                              */ shader_glsl_ret,
    /* WINED3DSIH_RETP                             */ shader_glsl_conditional_op,
    /* WINED3DSIH_ROUND_NE                         */ shader_glsl_map2gl,
    /* WINED3DSIH_ROUND_NI                         */ shader_glsl_map2gl,
    /* WINED3DSIH_ROUND_PI                         */ shader_glsl_map2gl,
    /* WINED3DSIH_ROUND_Z                          */ shader_glsl_map2gl,
    /* WINED3DSIH_RSQ                              */ shader_glsl_scalar_op,
    /* WINED3DSIH_SAMPLE                           */ shader_glsl_sample,
    /* WINED3DSIH_SAMPLE_B                         */ shader_glsl_sample,
    /* WINED3DSIH_SAMPLE_C                         */ shader_glsl_sample_c,
    /* WINED3DSIH_SAMPLE_C_LZ                      */ shader_glsl_sample_c,
    /* WINED3DSIH_SAMPLE_GRAD                      */ shader_glsl_sample,
    /* WINED3DSIH_SAMPLE_INFO                      */ shader_glsl_sample_info,
    /* WINED3DSIH_SAMPLE_LOD                       */ shader_glsl_sample,
    /* WINED3DSIH_SAMPLE_POS                       */ shader_glsl_sample_pos, /* WINESKIN */
    /* WINED3DSIH_SETP                             */ NULL,
    /* WINED3DSIH_SGE                              */ shader_glsl_compare,
    /* WINED3DSIH_SGN                              */ shader_glsl_sgn,
    /* WINED3DSIH_SINCOS                           */ shader_glsl_sincos,
    /* WINED3DSIH_SLT                              */ shader_glsl_compare,
    /* WINED3DSIH_SQRT                             */ shader_glsl_map2gl,
    /* WINED3DSIH_STORE_RAW                        */ shader_glsl_store_raw_structured,
    /* WINED3DSIH_STORE_STRUCTURED                 */ shader_glsl_store_raw_structured,
    /* WINED3DSIH_STORE_UAV_TYPED                  */ shader_glsl_store_uav,
    /* WINED3DSIH_SUB                              */ shader_glsl_binop,
    /* WINED3DSIH_SWAPC                            */ shader_glsl_swapc,
    /* WINED3DSIH_SWITCH                           */ shader_glsl_switch,
    /* WINED3DSIH_SYNC                             */ shader_glsl_sync,
    /* WINED3DSIH_TEX                              */ shader_glsl_tex,
    /* WINED3DSIH_TEXBEM                           */ shader_glsl_texbem,
    /* WINED3DSIH_TEXBEML                          */ shader_glsl_texbem,
    /* WINED3DSIH_TEXCOORD                         */ shader_glsl_texcoord,
    /* WINED3DSIH_TEXDEPTH                         */ shader_glsl_texdepth,
    /* WINED3DSIH_TEXDP3                           */ shader_glsl_texdp3,
    /* WINED3DSIH_TEXDP3TEX                        */ shader_glsl_texdp3tex,
    /* WINED3DSIH_TEXKILL                          */ shader_glsl_texkill,
    /* WINED3DSIH_TEXLDD                           */ shader_glsl_texldd,
    /* WINED3DSIH_TEXLDL                           */ shader_glsl_texldl,
    /* WINED3DSIH_TEXM3x2DEPTH                     */ shader_glsl_texm3x2depth,
    /* WINED3DSIH_TEXM3x2PAD                       */ shader_glsl_texm3x2pad,
    /* WINED3DSIH_TEXM3x2TEX                       */ shader_glsl_texm3x2tex,
    /* WINED3DSIH_TEXM3x3                          */ shader_glsl_texm3x3,
    /* WINED3DSIH_TEXM3x3DIFF                      */ NULL,
    /* WINED3DSIH_TEXM3x3PAD                       */ shader_glsl_texm3x3pad,
    /* WINED3DSIH_TEXM3x3SPEC                      */ shader_glsl_texm3x3spec,
    /* WINED3DSIH_TEXM3x3TEX                       */ shader_glsl_texm3x3tex,
    /* WINED3DSIH_TEXM3x3VSPEC                     */ shader_glsl_texm3x3vspec,
    /* WINED3DSIH_TEXREG2AR                        */ shader_glsl_texreg2ar,
    /* WINED3DSIH_TEXREG2GB                        */ shader_glsl_texreg2gb,
    /* WINED3DSIH_TEXREG2RGB                       */ shader_glsl_texreg2rgb,
    /* WINED3DSIH_UBFE                             */ shader_glsl_bitwise_op,
    /* WINED3DSIH_UDIV                             */ shader_glsl_udiv,
    /* WINED3DSIH_UGE                              */ shader_glsl_relop,
    /* WINED3DSIH_ULT                              */ shader_glsl_relop,
    /* WINED3DSIH_UMAX                             */ shader_glsl_map2gl,
    /* WINED3DSIH_UMIN                             */ shader_glsl_map2gl,
    /* WINED3DSIH_UMUL                             */ shader_glsl_mul_extended,
    /* WINED3DSIH_USHR                             */ shader_glsl_binop,
    /* WINED3DSIH_UTOF                             */ shader_glsl_to_float,
    /* WINED3DSIH_XOR                              */ shader_glsl_binop,
};

static void shader_glsl_handle_instruction(const struct wined3d_shader_instruction *ins) {
    SHADER_HANDLER hw_fct;

    /* Select handler */
    hw_fct = shader_glsl_instruction_handler_table[ins->handler_idx];
    /* WINESKIN: the OpenCL dialect has handlers of its own (glsl_cl.h). */
    if (((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cl_key)
    {
        SHADER_HANDLER cl_fct = shader_cl_get_handler(ins->handler_idx);

        if (cl_fct)
            hw_fct = cl_fct;
    }

    /* Unhandled opcode */
    if (!hw_fct)
    {
        FIXME("Backend can't handle opcode %s.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
        return;
    }
    /* WINESKIN: with typed temporaries, an instruction that doesn't depend on the sign works on unsigned values
     * (wined3d_shader_instruction_sign_agnostic()). */
    if (ins->ctx->reg_maps->temp_types && !((const struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->cl_key
            && wined3d_shader_instruction_sign_agnostic(ins->handler_idx)
            && ins->dst_count <= 2 && ins->src_count <= 4)
    {
        struct wined3d_shader_instruction unsigned_ins = *ins;
        struct wined3d_shader_dst_param dst[2];
        struct wined3d_shader_src_param src[4];
        unsigned int i;

        for (i = 0; i < ins->dst_count; ++i)
        {
            dst[i] = ins->dst[i];
            if (dst[i].reg.data_type == WINED3D_DATA_INT)
                dst[i].reg.data_type = WINED3D_DATA_UINT;
        }
        for (i = 0; i < ins->src_count; ++i)
        {
            src[i] = ins->src[i];
            if (src[i].reg.data_type == WINED3D_DATA_INT)
                src[i].reg.data_type = WINED3D_DATA_UINT;
        }
        unsigned_ins.dst = dst;
        unsigned_ins.src = src;
        ((struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->constant_ins = shader_glsl_computes_constant(ins);
        hw_fct(&unsigned_ins);
    }
    else
    {
        ((struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->constant_ins = shader_glsl_computes_constant(ins);
        hw_fct(ins);
    }
    ((struct shader_glsl_ctx_priv *)ins->ctx->backend_data)->constant_ins = false;

    shader_glsl_add_instruction_modifiers(ins);
    /* WINESKIN: see shader_glsl_ctx_priv.last_cmp; a comparison is the condition of the next instruction only. */
    {
        struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;

        if (!priv->last_cmp.set)
            priv->last_cmp.valid = false;
        priv->last_cmp.set = false;
    }

    /* WINESKIN: see shader_glsl_generate_hull_shader(). */
    {
        struct shader_glsl_ctx_priv *priv = ins->ctx->backend_data;

        if (priv->hs_dyn_pending)
        {
            shader_addline(ins->ctx->buffer, "hs_out_set(%s, hs_dyn, %u);\n",
                    priv->hs_dyn_index, ins->dst_count ? ins->dst[0].write_mask : WINED3DSP_WRITEMASK_ALL);
            priv->hs_dyn_pending = false;
        }
    }
}

static uint64_t shader_glsl_shader_compile(struct wined3d_context *context, const struct wined3d_shader_desc *shader_desc,
        enum wined3d_shader_type shader_type)
{
    ERR("Not implemented.\n");
    return 0;
}

const struct wined3d_shader_backend_ops glsl_shader_backend =
{
    shader_glsl_handle_instruction,
    shader_glsl_precompile,
    shader_glsl_apply_draw_state,
    shader_glsl_apply_compute_state,
    shader_glsl_disable,
    shader_glsl_update_float_vertex_constants,
    shader_glsl_update_float_pixel_constants,
    shader_glsl_destroy,
    shader_glsl_alloc,
    shader_glsl_free,
    shader_glsl_allocate_context_data,
    shader_glsl_free_context_data,
    shader_glsl_init_context_state,
    shader_glsl_get_caps,
    shader_glsl_color_fixup_supported,
    shader_glsl_shader_compile,
};

static void glsl_vertex_pipe_vp_apply_draw_state(struct wined3d_context *context, const struct wined3d_state *state) {}

static void glsl_vertex_pipe_vp_disable(const struct wined3d_context *context) {}

static void glsl_vertex_pipe_vp_get_caps(const struct wined3d_adapter *adapter, struct wined3d_vertex_caps *caps)
{
    const struct wined3d_gl_info *gl_info = &wined3d_adapter_gl_const(adapter)->gl_info;

    memset(caps, 0, sizeof(*caps));

    caps->emulated_flatshading = !needs_legacy_glsl_syntax(gl_info);
    caps->max_active_lights = WINED3D_MAX_ACTIVE_LIGHTS;
    caps->max_vertex_blend_matrices = MAX_VERTEX_BLENDS;
    caps->max_vertex_blend_matrix_index = 0;
    caps->vertex_processing_caps = WINED3DVTXPCAPS_TEXGEN
            | WINED3DVTXPCAPS_MATERIALSOURCE7
            | WINED3DVTXPCAPS_VERTEXFOG
            | WINED3DVTXPCAPS_DIRECTIONALLIGHTS
            | WINED3DVTXPCAPS_POSITIONALLIGHTS
            | WINED3DVTXPCAPS_LOCALVIEWER
            | WINED3DVTXPCAPS_TEXGEN_SPHEREMAP;
    caps->fvf_caps = WINED3DFVFCAPS_PSIZE | 8; /* 8 texture coordinates. */
    caps->max_user_clip_planes = gl_info->limits.user_clip_distances;
    caps->raster_caps = WINED3DPRASTERCAPS_FOGRANGE;
}

static unsigned int glsl_vertex_pipe_vp_get_emul_mask(const struct wined3d_adapter *adapter)
{
    if (wined3d_adapter_gl_const(adapter)->gl_info.supported[WINED3D_GL_LEGACY_CONTEXT])
        return GL_EXT_EMUL_ARB_MULTITEXTURE;
    return 0;
}

static void *glsl_vertex_pipe_vp_alloc(const struct wined3d_shader_backend_ops *shader_backend, void *shader_priv)
{
    struct shader_glsl_priv *priv;

    if (shader_backend == &glsl_shader_backend)
    {
        priv = shader_priv;
        wine_rb_init(&priv->ffp_vertex_shaders, wined3d_ffp_vertex_program_key_compare);
        return priv;
    }

    FIXME("GLSL vertex pipe without GLSL shader backend not implemented.\n");

    return NULL;
}

static void shader_glsl_free_ffp_vertex_shader(struct wine_rb_entry *entry, void *param)
{
    struct glsl_ffp_vertex_shader *shader = WINE_RB_ENTRY_VALUE(entry,
            struct glsl_ffp_vertex_shader, desc.entry);
    struct glsl_shader_prog_link *program, *program2;
    struct glsl_ffp_destroy_ctx *ctx = param;
    const struct wined3d_gl_info *gl_info;

    gl_info = ctx->context_gl->gl_info;
    LIST_FOR_EACH_ENTRY_SAFE(program, program2, &shader->linked_programs,
            struct glsl_shader_prog_link, vs.shader_entry)
    {
        delete_glsl_program_entry(ctx->priv, gl_info, program);
    }
    /* GL_EXTCALL(glDeleteShader(shader->id)); */
    shader_glsl_release_object(gl_info, shader->id); /* WINESKIN */
    free(shader);
}

/* Context activation is done by the caller. */
static void glsl_vertex_pipe_vp_free(struct wined3d_device *device, struct wined3d_context *context)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct shader_glsl_priv *priv = device->vertex_priv;
    struct glsl_ffp_destroy_ctx ctx;

    ctx.priv = priv;
    ctx.context_gl = context_gl;
    wine_rb_destroy(&priv->ffp_vertex_shaders, shader_glsl_free_ffp_vertex_shader, &ctx);
}

static void glsl_vertex_pipe_vdecl(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    BOOL transformed = context->stream_info.position_transformed;
    BOOL wasrhw = context->last_was_rhw;

    context->last_was_rhw = transformed;

    /* If the vertex declaration contains a transformed position attribute,
     * the draw uses the fixed function vertex pipeline regardless of any
     * vertex shader set by the application. */
    if (transformed != wasrhw
            || context->stream_info.swizzle_map != context->last_swizzle_map)
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_VERTEX;

    context->last_swizzle_map = context->stream_info.swizzle_map;

    if (!use_vs(state))
    {
        /* Because of args->tex_transform. */
        if (use_ps(state)
                && state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps.shader_version.major == 1
                && state->shader[WINED3D_SHADER_TYPE_PIXEL]->reg_maps.shader_version.minor <= 3)
            context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
    }
}

static void glsl_vertex_pipe_vs(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_VERTEX;
    /* Different vertex shaders potentially require a different vertex attributes setup. */
    if (!isStateDirty(context, STATE_VDECL))
        context_apply_state(context, state, STATE_VDECL);
}

static void glsl_vertex_pipe_hs(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    /* In Direct3D tessellator options (e.g. output primitive type, primitive
     * winding) are defined in Hull Shaders, while in GLSL those are
     * specified in Tessellation Evaluation Shaders. */
    context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_DOMAIN;

    if (state->shader[WINED3D_SHADER_TYPE_VERTEX])
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_VERTEX;
}

static void glsl_vertex_pipe_geometry_shader(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    struct glsl_context_data *ctx_data = context->shader_backend_data;
    BOOL rasterization_disabled;

    rasterization_disabled = is_rasterization_disabled(state->shader[WINED3D_SHADER_TYPE_GEOMETRY]);
    if (ctx_data->rasterization_disabled != rasterization_disabled)
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
    ctx_data->rasterization_disabled = rasterization_disabled;

    if (state->shader[WINED3D_SHADER_TYPE_DOMAIN])
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_DOMAIN;
    else if (state->shader[WINED3D_SHADER_TYPE_VERTEX]
            && state->shader[WINED3D_SHADER_TYPE_VERTEX]->reg_maps.shader_version.major >= 4)
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_VERTEX;
}

static void glsl_vertex_pipe_pixel_shader(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    if (state->shader[WINED3D_SHADER_TYPE_GEOMETRY])
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_GEOMETRY;
    else if (state->shader[WINED3D_SHADER_TYPE_DOMAIN])
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_DOMAIN;
    else if (state->shader[WINED3D_SHADER_TYPE_VERTEX]
            && state->shader[WINED3D_SHADER_TYPE_VERTEX]->reg_maps.shader_version.major >= 4)
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_VERTEX;
}

static void glsl_vertex_pipe_viewport(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    context->constant_update_mask |= WINED3D_SHADER_CONST_POS_FIXUP | WINED3D_SHADER_CONST_FFP_PROJ;
}

static const struct wined3d_state_entry_template glsl_vertex_pipe_vp_states[] =
{
    {STATE_VDECL,                                                {STATE_VDECL,                                                glsl_vertex_pipe_vdecl }, WINED3D_GL_EXT_NONE          },
    {STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX),                   {STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX),                   glsl_vertex_pipe_vs    }, WINED3D_GL_EXT_NONE          },
    {STATE_SHADER(WINED3D_SHADER_TYPE_HULL),                     {STATE_SHADER(WINED3D_SHADER_TYPE_HULL),                     glsl_vertex_pipe_hs    }, WINED3D_GL_EXT_NONE          },
    {STATE_SHADER(WINED3D_SHADER_TYPE_GEOMETRY),                 {STATE_SHADER(WINED3D_SHADER_TYPE_GEOMETRY),                 glsl_vertex_pipe_geometry_shader}, WINED3D_GL_EXT_NONE },
    {STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL),                    {STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL),                    glsl_vertex_pipe_pixel_shader}, WINED3D_GL_EXT_NONE    },
    {STATE_VIEWPORT,                                             {STATE_VIEWPORT,                                             glsl_vertex_pipe_viewport}, WINED3D_GL_EXT_NONE        },
    /* Fog */
    {STATE_RENDER(WINED3D_RS_AMBIENTMATERIALSOURCE),             {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_COLORVERTEX),                       {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_DIFFUSEMATERIALSOURCE),             {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_EMISSIVEMATERIALSOURCE),            {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_FOGENABLE),                         {STATE_RENDER(WINED3D_RS_FOGENABLE),                         state_nop              }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_FOGVERTEXMODE),                     {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_LIGHTING),                          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_LOCALVIEWER),                       {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_NORMALIZENORMALS),                  {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_RANGEFOGENABLE),                    {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_SPECULARENABLE),                    {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_SPECULARMATERIALSOURCE),            {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_RENDER(WINED3D_RS_VERTEXBLEND),                       {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_TEXCOORD_INDEX),          {STATE_RENDER(WINED3D_RS_FOGENABLE),                         NULL                   }, WINED3D_GL_EXT_NONE          },
    {0 /* Terminate */,                                          {0,                                                          NULL                   }, WINED3D_GL_EXT_NONE          },
};

/* TODO:
 *   - Implement vertex tweening. */
const struct wined3d_vertex_pipe_ops glsl_vertex_pipe =
{
    .vp_apply_draw_state = glsl_vertex_pipe_vp_apply_draw_state,
    .vp_disable = glsl_vertex_pipe_vp_disable,
    .vp_get_caps = glsl_vertex_pipe_vp_get_caps,
    .vp_get_emul_mask = glsl_vertex_pipe_vp_get_emul_mask,
    .vp_alloc = glsl_vertex_pipe_vp_alloc,
    .vp_free = glsl_vertex_pipe_vp_free,
    .vp_states = glsl_vertex_pipe_vp_states,
};

static void glsl_fragment_pipe_apply_draw_state(struct wined3d_context *context, const struct wined3d_state *state)
{
    /* Nothing to do. */
}

static void glsl_fragment_pipe_disable(const struct wined3d_context *context)
{
}

static void glsl_fragment_pipe_get_caps(const struct wined3d_adapter *adapter, struct fragment_caps *caps)
{
    const struct wined3d_gl_info *gl_info = &wined3d_adapter_gl_const(adapter)->gl_info;

    memset(caps, 0, sizeof(*caps));
    caps->PrimitiveMiscCaps = WINED3DPMISCCAPS_TSSARGTEMP
            | WINED3DPMISCCAPS_PERSTAGECONSTANT;
    caps->TextureOpCaps = WINED3DTEXOPCAPS_DISABLE
            | WINED3DTEXOPCAPS_SELECTARG1
            | WINED3DTEXOPCAPS_SELECTARG2
            | WINED3DTEXOPCAPS_MODULATE4X
            | WINED3DTEXOPCAPS_MODULATE2X
            | WINED3DTEXOPCAPS_MODULATE
            | WINED3DTEXOPCAPS_ADDSIGNED2X
            | WINED3DTEXOPCAPS_ADDSIGNED
            | WINED3DTEXOPCAPS_ADD
            | WINED3DTEXOPCAPS_SUBTRACT
            | WINED3DTEXOPCAPS_ADDSMOOTH
            | WINED3DTEXOPCAPS_BLENDCURRENTALPHA
            | WINED3DTEXOPCAPS_BLENDFACTORALPHA
            | WINED3DTEXOPCAPS_BLENDTEXTUREALPHA
            | WINED3DTEXOPCAPS_BLENDDIFFUSEALPHA
            | WINED3DTEXOPCAPS_BLENDTEXTUREALPHAPM
            | WINED3DTEXOPCAPS_MODULATEALPHA_ADDCOLOR
            | WINED3DTEXOPCAPS_MODULATECOLOR_ADDALPHA
            | WINED3DTEXOPCAPS_MODULATEINVCOLOR_ADDALPHA
            | WINED3DTEXOPCAPS_MODULATEINVALPHA_ADDCOLOR
            | WINED3DTEXOPCAPS_DOTPRODUCT3
            | WINED3DTEXOPCAPS_MULTIPLYADD
            | WINED3DTEXOPCAPS_LERP
            | WINED3DTEXOPCAPS_BUMPENVMAP
            | WINED3DTEXOPCAPS_BUMPENVMAPLUMINANCE;
    caps->max_blend_stages = WINED3D_MAX_FFP_TEXTURES;
    caps->max_textures = min(gl_info->limits.samplers[WINED3D_SHADER_TYPE_PIXEL], WINED3D_MAX_FFP_TEXTURES);
}

static unsigned int glsl_fragment_pipe_get_emul_mask(const struct wined3d_adapter *adapter)
{
    if (wined3d_adapter_gl_const(adapter)->gl_info.supported[WINED3D_GL_LEGACY_CONTEXT])
        return GL_EXT_EMUL_ARB_MULTITEXTURE;
    return 0;
}

static void *glsl_fragment_pipe_alloc(const struct wined3d_shader_backend_ops *shader_backend, void *shader_priv)
{
    struct shader_glsl_priv *priv;

    if (shader_backend == &glsl_shader_backend)
    {
        priv = shader_priv;
        wine_rb_init(&priv->ffp_fragment_shaders, wined3d_ffp_frag_program_key_compare);
        return priv;
    }

    FIXME("GLSL fragment pipe without GLSL shader backend not implemented.\n");

    return NULL;
}

static void shader_glsl_free_ffp_fragment_shader(struct wine_rb_entry *entry, void *param)
{
    struct glsl_ffp_fragment_shader *shader = WINE_RB_ENTRY_VALUE(entry,
            struct glsl_ffp_fragment_shader, entry.entry);
    struct glsl_shader_prog_link *program, *program2;
    struct glsl_ffp_destroy_ctx *ctx = param;
    const struct wined3d_gl_info *gl_info;

    gl_info = ctx->context_gl->gl_info;
    LIST_FOR_EACH_ENTRY_SAFE(program, program2, &shader->linked_programs,
            struct glsl_shader_prog_link, ps.shader_entry)
    {
        delete_glsl_program_entry(ctx->priv, gl_info, program);
    }
    /* GL_EXTCALL(glDeleteShader(shader->id)); */
    shader_glsl_release_object(gl_info, shader->id); /* WINESKIN */
    free(shader);
}

/* Context activation is done by the caller. */
static void glsl_fragment_pipe_free(struct wined3d_device *device, struct wined3d_context *context)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct shader_glsl_priv *priv = device->fragment_priv;
    struct glsl_ffp_destroy_ctx ctx;

    ctx.priv = priv;
    ctx.context_gl = context_gl;
    wine_rb_destroy(&priv->ffp_fragment_shaders, shader_glsl_free_ffp_fragment_shader, &ctx);
}

static void glsl_fragment_pipe_shader(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
}

static void glsl_fragment_pipe_vdecl(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    const struct wined3d_gl_info *gl_info = wined3d_context_gl(context)->gl_info;

    /* Because of settings->texcoords_initialized and args->texcoords_initialized. */
    if (!shader_glsl_full_ffp_varyings(gl_info))
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
}

static void glsl_fragment_pipe_vs(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    const struct wined3d_gl_info *gl_info = wined3d_context_gl(context)->gl_info;

    /* Because of settings->texcoords_initialized and args->texcoords_initialized. */
    if (!shader_glsl_full_ffp_varyings(gl_info))
        context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
}

static void glsl_fragment_pipe_tex_transform(struct wined3d_context *context,
        const struct wined3d_state *state, DWORD state_id)
{
    /* Because of args->tex_transform. */
    context->shader_update_mask |= 1u << WINED3D_SHADER_TYPE_PIXEL;
}

static void glsl_fragment_pipe_alpha_test_func(struct wined3d_context_gl *context_gl,
        const struct wined3d_state *state)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_ffp_ps_constants *constants;
    struct wined3d_buffer *buffer;
    GLfloat ref;
    GLint func;

    if ((func = wined3d_gl_compare_func(state->extra_ps_args.alpha_func)))
    {
        if ((buffer = context_gl->c.device->push_constants[WINED3D_PUSH_CONSTANTS_PS_FFP]))
            ref = (constants = wined3d_buffer_load_sysmem(buffer, &context_gl->c))->alpha_test_ref;
        else
            ref = 0.0f;
        gl_info->gl_ops.gl.p_glAlphaFunc(func, ref);
        checkGLcall("glAlphaFunc");
    }
}

static const struct wined3d_state_entry_template glsl_fragment_pipe_state_template[] =
{
    {STATE_VDECL,                                               {STATE_VDECL,                                                glsl_fragment_pipe_vdecl               }, WINED3D_GL_EXT_NONE },
    {STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX),                  {STATE_SHADER(WINED3D_SHADER_TYPE_VERTEX),                   glsl_fragment_pipe_vs                  }, WINED3D_GL_EXT_NONE },
    {STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL),                   {STATE_SHADER(WINED3D_SHADER_TYPE_PIXEL),                    glsl_fragment_pipe_shader              }, WINED3D_GL_EXT_NONE },
    {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                   {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    state_nop                              }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_ALPHA_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_ALPHA_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_ALPHA_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_ALPHA_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_COLOR_ARG0),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_COLOR_ARG1),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_COLOR_ARG2),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_COLOR_OP),               {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7, WINED3D_TSS_RESULT_ARG),             {STATE_RENDER(WINED3D_RS_COLORKEYENABLE),                    NULL                                   }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(0,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(0, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(1,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(1, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(2,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(2, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(3,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(3, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(4,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(4, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(5,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(5, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(6,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(6, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {STATE_TEXTURESTAGE(7,WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), {STATE_TEXTURESTAGE(7, WINED3D_TSS_TEXTURE_TRANSFORM_FLAGS), glsl_fragment_pipe_tex_transform       }, WINED3D_GL_EXT_NONE },
    {0 /* Terminate */,                                         {0,                                                          0                                      }, WINED3D_GL_EXT_NONE },
};

static BOOL glsl_fragment_pipe_alloc_context_data(struct wined3d_context *context)
{
    return TRUE;
}

static void glsl_fragment_pipe_free_context_data(struct wined3d_context *context)
{
}

const struct wined3d_fragment_pipe_ops glsl_fragment_pipe =
{
    .fp_apply_draw_state = glsl_fragment_pipe_apply_draw_state,
    .fp_disable = glsl_fragment_pipe_disable,
    .get_caps = glsl_fragment_pipe_get_caps,
    .get_emul_mask = glsl_fragment_pipe_get_emul_mask,
    .alloc_private = glsl_fragment_pipe_alloc,
    .free_private = glsl_fragment_pipe_free,
    .allocate_context_data = glsl_fragment_pipe_alloc_context_data,
    .free_context_data = glsl_fragment_pipe_free_context_data,
    .color_fixup_supported = shader_glsl_color_fixup_supported,
    .states = glsl_fragment_pipe_state_template,
};

static void shader_glsl_update_legacy_states(struct wined3d_context_gl *context_gl, const struct wined3d_state *state)
{
    if (!context_gl->gl_info->supported[WINED3D_GLSL_130]
            && (context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_PIXEL)))
        state_shademode(&context_gl->c, state, STATE_RENDER(WINED3D_RS_SHADEMODE));

    if (!context_gl->gl_info->supported[WINED3D_GL_LEGACY_CONTEXT])
        return;

    if (context_gl->c.shader_update_mask & (1u << WINED3D_SHADER_TYPE_PIXEL))
        glsl_fragment_pipe_alpha_test_func(context_gl, state);

    if (context_gl->c.constant_update_mask & WINED3D_SHADER_CONST_PS_ALPHA_TEST)
        glsl_fragment_pipe_alpha_test_func(context_gl, state);
}

struct glsl_blitter_args
{
    GLenum texture_type;
    struct color_fixup_desc fixup;
    unsigned short use_colour_key;
};

struct glsl_blitter_program
{
    struct wine_rb_entry entry;
    struct glsl_blitter_args args;
    GLuint id;
};

struct wined3d_glsl_blitter
{
    struct wined3d_blitter blitter;
    struct wined3d_string_buffer_list string_buffers;
    struct wine_rb_tree programs;
    GLuint palette_texture;
};

static int glsl_blitter_args_compare(const void *key, const struct wine_rb_entry *entry)
{
    const struct glsl_blitter_args *a = key;
    const struct glsl_blitter_args *b = &WINE_RB_ENTRY_VALUE(entry, const struct glsl_blitter_program, entry)->args;

    return memcmp(a, b, sizeof(*a));
}

/* Context activation is done by the caller. */
static void glsl_free_blitter_program(struct wine_rb_entry *entry, void *ctx)
{
    struct glsl_blitter_program *program = WINE_RB_ENTRY_VALUE(entry, struct glsl_blitter_program, entry);
    struct wined3d_context_gl *context_gl = ctx;
    const struct wined3d_gl_info *gl_info;

    gl_info = context_gl->gl_info;
    GL_EXTCALL(glDeleteProgram(program->id));
    checkGLcall("glDeleteProgram()");
    free(program);
}

/* Context activation is done by the caller. */
static void glsl_blitter_destroy(struct wined3d_blitter *blitter, struct wined3d_context *context)
{
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_glsl_blitter *glsl_blitter;
    struct wined3d_blitter *next;

    if ((next = blitter->next))
        next->ops->blitter_destroy(next, context);

    glsl_blitter = CONTAINING_RECORD(blitter, struct wined3d_glsl_blitter, blitter);

    if (glsl_blitter->palette_texture)
        gl_info->gl_ops.gl.p_glDeleteTextures(1, &glsl_blitter->palette_texture);

    wine_rb_destroy(&glsl_blitter->programs, glsl_free_blitter_program, context_gl);
    string_buffer_list_cleanup(&glsl_blitter->string_buffers);

    free(glsl_blitter);
}

static void glsl_blitter_generate_p8_shader(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct glsl_blitter_args *args,
        const char *output, const char *tex_type, const char *swizzle)
{
    shader_addline(buffer, "uniform sampler1D sampler_palette;\n");
    shader_addline(buffer, "\nvoid main()\n{\n");
    /* The alpha-component contains the palette index. */
    shader_addline(buffer, "    float index = texture%s(sampler, out_texcoord.%s).%c;\n",
            needs_legacy_glsl_syntax(gl_info) ? tex_type : "", swizzle,
            gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] ? 'w' : 'x');
    /* Scale the index by 255/256 and add a bias of 0.5 in order to sample in
     * the middle. */
    shader_addline(buffer, "    index = (index * 255.0 + 0.5) / 256.0;\n");
    shader_addline(buffer, "    %s = texture%s(sampler_palette, index);\n",
            output, needs_legacy_glsl_syntax(gl_info) ? "1D" : "");
    if (args->use_colour_key)
        shader_glsl_generate_colour_key_test(buffer, output, "colour_key.low", "colour_key.high");
    shader_addline(buffer, "}\n");
}

static void gen_packed_yuv_read(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct glsl_blitter_args *args,
        const char *tex_type)
{
    enum complex_fixup complex_fixup = get_complex_fixup(args->fixup);
    char chroma, luminance;
    const char *tex;

    /* The YUY2 and UYVY formats contain two pixels packed into a 32 bit
     * macropixel, giving effectively 16 bits per pixel. The color consists of
     * a luminance(Y) and two chroma(U and V) values. Each macropixel has two
     * luminance values, one for each single pixel it contains, and one U and
     * one V value shared between both pixels.
     *
     * The data is loaded into an A8L8 texture. With YUY2, the luminance
     * component contains the luminance and alpha the chroma. With UYVY it is
     * vice versa. Thus take the format into account when generating the read
     * swizzles
     *
     * Reading the Y value is straightforward - just sample the texture. The
     * hardware takes care of filtering in the horizontal and vertical
     * direction.
     *
     * Reading the U and V values is harder. We have to avoid filtering
     * horizontally, because that would mix the U and V values of one pixel or
     * two adjacent pixels.  Thus floor the texture coordinate and add 0.5 to
     * get an unfiltered read, regardless of the filtering setting. Vertical
     * filtering works automatically though - the U and V values of two rows
     * are mixed nicely.
     *
     * Apart of avoiding filtering issues, the code has to know which value it
     * just read, and where it can find the other one. To determine this, it
     * checks if it sampled an even or odd pixel, and shifts the 2nd read
     * accordingly.
     *
     * Handling horizontal filtering of U and V values requires reading a 2nd
     * pair of pixels, extracting U and V and mixing them. This is not
     * implemented yet.
     *
     * An alternative implementation idea is to load the texture as A8R8G8B8
     * texture, with width / 2. This way one read gives all 3 values, finding
     * U and V is easy in an unfiltered situation. Finding the luminance on
     * the other hand requires finding out if it is an odd or even pixel. The
     * real drawback of this approach is filtering. This would have to be
     * emulated completely in the shader, reading up two 2 packed pixels in up
     * to 2 rows and interpolating both horizontally and vertically. Beyond
     * that it would require adjustments to the texture handling code to deal
     * with the width scaling. */

    if (complex_fixup == COMPLEX_FIXUP_UYVY)
    {
        chroma = 'x';
        luminance = gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] ? 'w' : 'y';
    }
    else
    {
        chroma = gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] ? 'w' : 'y';
        luminance = 'x';
    }

    tex = needs_legacy_glsl_syntax(gl_info) ? tex_type : "";

    /* First we have to read the chroma values. This means we need at least
     * two pixels (no filtering), or 4 pixels (with filtering). To get the
     * unmodified chroma, we have to rid ourselves of the filtering when we
     * sample the texture. */
    shader_addline(buffer, "    texcoord.xy = out_texcoord.xy;\n");
    /* We must not allow filtering between pixel x and x+1, this would mix U
     * and V. Vertical filtering is ok. However, bear in mind that the pixel
     * center is at 0.5, so add 0.5. */
    shader_addline(buffer, "    texcoord.x = (floor(texcoord.x * size.x) + 0.5) / size.x;\n");
    shader_addline(buffer, "    luminance = texture%s(sampler, texcoord.xy).%c;\n", tex, chroma);

    /* Multiply the x coordinate by 0.5 and get the fraction. This gives 0.25
     * and 0.75 for the even and odd pixels respectively. */
    /* Put the value into either of the chroma values. */
    shader_addline(buffer, "    bool even = fract(texcoord.x * size.x * 0.5) < 0.5;\n");
    shader_addline(buffer, "    if (even)\n");
    shader_addline(buffer, "        chroma.y = luminance;\n");
    shader_addline(buffer, "    else\n");
    shader_addline(buffer, "        chroma.x = luminance;\n");

    /* Sample pixel 2. If we read an even pixel, sample the pixel right to the
     * current one. Otherwise, sample the left pixel. */
    shader_addline(buffer, "    texcoord.x += even ? 1.0 / size.x : -1.0 / size.x;\n");
    shader_addline(buffer, "    luminance = texture%s(sampler, texcoord.xy).%c;\n", tex, chroma);

    /* Put the value into the other chroma. */
    shader_addline(buffer, "    if (even)\n");
    shader_addline(buffer, "        chroma.x = luminance;\n");
    shader_addline(buffer, "    else\n");
    shader_addline(buffer, "        chroma.y = luminance;\n");

    /* TODO: If filtering is enabled, sample a 2nd pair of pixels left or right of
     * the current one and lerp the two U and V values. */

    /* This gives the correctly filtered luminance value. */
    shader_addline(buffer, "    luminance = texture%s(sampler, out_texcoord.xy).%c;\n", tex, luminance);
}

static void gen_yv12_read(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const char *tex_type)
{
    char component = gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] ? 'w' : 'x';
    const char *tex = needs_legacy_glsl_syntax(gl_info) ? tex_type : "";

    /* YV12 surfaces contain a WxH sized luminance plane, followed by a
     * (W/2)x(H/2) V and a (W/2)x(H/2) U plane, each with 8 bit per pixel. So
     * the effective bitdepth is 12 bits per pixel. Since the U and V planes
     * have only half the pitch of the luminance plane, the packing into the
     * gl texture is a bit unfortunate. If the whole texture is interpreted as
     * luminance data it looks approximately like this:
     *
     *        +----------------------------------+----
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        |                                  |   2
     *        |            LUMINANCE             |   -
     *        |                                  |   3
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        +----------------+-----------------+----
     *        |                |                 |
     *        |  V even rows   |  V odd rows     |
     *        |                |                 |   1
     *        +----------------+------------------   -
     *        |                |                 |   3
     *        |  U even rows   |  U odd rows     |
     *        |                |                 |
     *        +----------------+-----------------+----
     *        |                |                 |
     *        |     0.5        |       0.5       |
     *
     * So it appears as if there are 4 chroma images, but in fact the odd rows
     * in the chroma images are in the same row as the even ones. So it is
     * kinda tricky to read. */

    /* First sample the chroma values. */
    shader_addline(buffer, "    texcoord.xy = out_texcoord.xy;\n");
    /* The chroma planes have only half the width. */
    shader_addline(buffer, "    texcoord.x *= 0.5;\n");

    /* The first value is between 2/3 and 5/6 of the texture's height, so
     * scale+bias the coordinate. Also read the right side of the image when
     * reading odd lines.
     *
     * Don't forget to clamp the y values in into the range, otherwise we'll
     * get filtering bleeding. */

    /* Read odd lines from the right side (add 0.5 to the x coordinate). Keep
     * in mind that each line of the chroma plane corresponds to 2 lines of the
     * resulting image. */
    shader_addline(buffer, "    if (fract(texcoord.y * size.y * 0.25) >= 0.5)\n");
    shader_addline(buffer, "        texcoord.x += 0.5;\n");

    /* Clamp, keep the half pixel origin in mind. */
    shader_addline(buffer, "    texcoord.y = clamp(2.0 / 3.0 + texcoord.y / 6.0, "
            "2.0 / 3.0 + 0.5 / size.y, 5.0 / 6.0 - 0.5 / size.y);\n");

    shader_addline(buffer, "    chroma.x = texture%s(sampler, texcoord.xy).%c;\n", tex, component);

    /* The other chroma value is 1/6th of the texture lower, from 5/6th to
     * 6/6th No need to clamp because we're just reusing the already clamped
     * value from above. */
    shader_addline(buffer, "    texcoord.y += 1.0 / 6.0;\n");
    shader_addline(buffer, "    chroma.y = texture%s(sampler, texcoord.xy).%c;\n", tex, component);

    /* Sample the luminance value. It is in the top 2/3rd of the texture, so
     * scale the y coordinate.  Clamp the y coordinate to prevent the chroma
     * values from bleeding into the sampled luminance values due to
     * filtering. */
    shader_addline(buffer, "    texcoord.xy = out_texcoord.xy;\n");
    /* Multiply the y coordinate by 2/3 and clamp it. */
    shader_addline(buffer, "    texcoord.y = min(texcoord.y * 2.0 / 3.0, 2.0 / 3.0 - 0.5 / size.y);\n");
    shader_addline(buffer, "    luminance = texture%s(sampler, texcoord.xy).%c;\n", tex, component);
}

static void gen_nv12_read(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const char *tex_type)
{
    char component = gl_info->supported[WINED3D_GL_LEGACY_CONTEXT] ? 'w' : 'x';
    const char *tex = needs_legacy_glsl_syntax(gl_info) ? tex_type : "";

    /* NV12 surfaces contain a WxH sized luminance plane, followed by a
     * (W/2)x(H/2) sized plane where each component is an UV pair. So the
     * effective bitdepth is 12 bits per pixel. If the whole texture is
     * interpreted as luminance data it looks approximately like this:
     *
     *        +----------------------------------+----
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        |                                  |   2
     *        |            LUMINANCE             |   -
     *        |                                  |   3
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        |                                  |
     *        +----------------------------------+----
     *        |UVUVUVUVUVUVUVUVUVUVUVUVUVUVUVUVUV|
     *        |UVUVUVUVUVUVUVUVUVUVUVUVUVUVUVUVUV|
     *        |                                  |   1
     *        |                                  |   -
     *        |                                  |   3
     *        |                                  |
     *        |                                  |
     *        +----------------------------------+---- */

    /* First sample the chroma values. */
    shader_addline(buffer, "    texcoord.xy = out_texcoord.xy;\n");
    /* We only have half the number of chroma pixels. */
    shader_addline(buffer, "    texcoord.x *= 0.5;\n");
    shader_addline(buffer, "    texcoord.y = (texcoord.y + 2.0) / 3.0;\n");

    /* We must not allow filtering horizontally, this would mix U and V.
     * Vertical filtering is ok. However, bear in mind that the pixel center
     * is at 0.5, so add 0.5. */

    /* Convert to non-normalised coordinates so we can find the individual
     * pixel. */
    shader_addline(buffer, "    texcoord.x = floor(texcoord.x * size.x);\n");
    /* Multiply by 2 since chroma components are stored in UV pixel pairs, add
     * 0.5 to hit the center of the pixel. Then convert back to normalised
     * coordinates. */
    shader_addline(buffer, "    texcoord.x = (texcoord.x * 2.0 + 0.5) / size.x;\n");
    /* Clamp, keep the half pixel origin in mind. */
    shader_addline(buffer, "    texcoord.y = max(texcoord.y, 2.0 / 3.0 + 0.5 / size.y);\n");

    shader_addline(buffer, "    chroma.y = texture%s(sampler, texcoord.xy).%c;\n", tex, component);
    /* Add 1.0 / size.x to sample the adjacent texel. */
    shader_addline(buffer, "    texcoord.x += 1.0 / size.x;\n");
    shader_addline(buffer, "    chroma.x = texture%s(sampler, texcoord.xy).%c;\n", tex, component);

    /* Sample the luminance value. It is in the top 2/3rd of the texture, so
     * scale the y coordinate. Clamp the y coordinate to prevent the chroma
     * values from bleeding into the sampled luminance values due to
     * filtering. */
    shader_addline(buffer, "    texcoord.xy = out_texcoord.xy;\n");
    /* Multiply the y coordinate by 2/3 and clamp it. */
    shader_addline(buffer, "    texcoord.y = min(texcoord.y * 2.0 / 3.0, 2.0 / 3.0 - 0.5 / size.y);\n");
    shader_addline(buffer, "    luminance = texture%s(sampler, texcoord.xy).%c;\n", tex, component);
}

static void glsl_blitter_generate_yuv_shader(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct glsl_blitter_args *args,
        const char *output, const char *tex_type, const char *swizzle)
{
    enum complex_fixup complex_fixup = get_complex_fixup(args->fixup);

    /* Drivers disagree on whether the Y'CbCr components should be interpreted
     * as being in the [0,255] range (NVidia, but this is configurable) or the
     * reduced [16,235]/[16,240] range (AMD, WARP).
     * The game Locoland plays back video inside a black frame, the background
     * of which only matches the frame if the reduced range is used, so we side
     * with the reduced range here. */

    shader_addline(buffer, "const vec4 yuv_coef = vec4(1.596, -0.392, -0.813, 2.017);\n");
    shader_addline(buffer, "float luminance;\n");
    shader_addline(buffer, "vec2 texcoord;\n");
    shader_addline(buffer, "vec2 chroma;\n");
    shader_addline(buffer, "uniform vec2 size;\n");

    shader_addline(buffer, "\nvoid main()\n{\n");

    switch (complex_fixup)
    {
        case COMPLEX_FIXUP_UYVY:
        case COMPLEX_FIXUP_YUY2:
            gen_packed_yuv_read(buffer, gl_info, args, tex_type);
            break;

        case COMPLEX_FIXUP_YV12:
            gen_yv12_read(buffer, gl_info, tex_type);
            break;

        case COMPLEX_FIXUP_NV12:
            gen_nv12_read(buffer, gl_info, tex_type);
            break;

        case COMPLEX_FIXUP_YUV:
            /* With APPLE_rgb_422, things are much simpler. The only thing we
             * have to do here is Y'CbCr to RGB conversion. */
            shader_addline(buffer, "    vec3 yuv = vec3(texture%s(sampler, out_texcoord.xy));\n",
                    needs_legacy_glsl_syntax(gl_info) ? tex_type : "");
            shader_addline(buffer, "    luminance = yuv.y;\n");
            shader_addline(buffer, "    chroma = yuv.xz;\n");
            break;

        default:
            FIXME("Unsupported fixup %#x.\n", complex_fixup);
            string_buffer_free(buffer);
            return;
    }

    /* Calculate the final result. Formula is taken from
     * http://www.fourcc.org/fccyvrgb.php. Note that the chroma
     * ranges from -0.5 to 0.5. */
    shader_addline(buffer, "\n    chroma.xy -= 0.5;\n");
    shader_addline(buffer, "    luminance = (luminance - 0.063) * 1.164;\n");

    shader_addline(buffer, "    %s.x = luminance + chroma.x * yuv_coef.x;\n", output);
    shader_addline(buffer, "    %s.y = luminance + chroma.y * yuv_coef.y + chroma.x * yuv_coef.z;\n", output);
    shader_addline(buffer, "    %s.z = luminance + chroma.y * yuv_coef.w;\n", output);
    if (args->use_colour_key)
        shader_glsl_generate_colour_key_test(buffer, output, "colour_key.low", "colour_key.high");

    shader_addline(buffer, "}\n");
}

static void glsl_blitter_generate_plain_shader(struct wined3d_string_buffer *buffer,
        const struct wined3d_gl_info *gl_info, const struct glsl_blitter_args *args,
        const char *output, const char *tex_type, const char *swizzle)
{
    shader_addline(buffer, "\nvoid main()\n{\n");
    shader_addline(buffer, "    %s = texture%s(sampler, out_texcoord.%s);\n",
            output, needs_legacy_glsl_syntax(gl_info) ? tex_type : "", swizzle);
    shader_glsl_color_correction_ext(buffer, output, WINED3DSP_WRITEMASK_ALL, args->fixup);
    if (args->use_colour_key)
        shader_glsl_generate_colour_key_test(buffer, output, "colour_key.low", "colour_key.high");
    shader_addline(buffer, "}\n");
}

/* Context activation is done by the caller. */
static GLuint glsl_blitter_generate_program(struct wined3d_glsl_blitter *blitter,
        const struct wined3d_gl_info *gl_info, const struct glsl_blitter_args *args)
{
    static const struct
    {
        GLenum texture_target;
        const char texture_type[7];
        const char texcoord_swizzle[4];
    }
    texture_data[] =
    {
        {GL_TEXTURE_2D, "2D", "xy"},
        {GL_TEXTURE_CUBE_MAP, "Cube", "xyz"},
    };
    static const char vshader_main[] =
        "\n"
        "void main()\n"
        "{\n"
        "    gl_Position = vec4(pos, 0.0, 1.0);\n"
        "    out_texcoord = texcoord;\n"
        "}\n";
    enum complex_fixup complex_fixup = get_complex_fixup(args->fixup);
    struct wined3d_string_buffer *buffer, *output;
    GLuint program, vshader_id, fshader_id;
    const char *tex_type = NULL, *swizzle = NULL, *ptr;
    unsigned int i;
    GLint loc;

    for (i = 0; i < ARRAY_SIZE(texture_data); ++i)
    {
        if (args->texture_type == texture_data[i].texture_target)
        {
            tex_type = texture_data[i].texture_type;
            swizzle = texture_data[i].texcoord_swizzle;
            break;
        }
    }
    if (i == ARRAY_SIZE(texture_data))
    {
        FIXME("Unsupported texture type %#x.\n", args->texture_type);
        return 0;
    }

    program = GL_EXTCALL(glCreateProgram());

    vshader_id = GL_EXTCALL(glCreateShader(GL_VERTEX_SHADER));

    buffer = string_buffer_get(&blitter->string_buffers);
    shader_glsl_add_version_declaration(buffer, gl_info);
    shader_addline(buffer, "%s vec2 pos;\n", get_attribute_keyword(gl_info));
    shader_addline(buffer, "%s vec3 texcoord;\n", get_attribute_keyword(gl_info));
    declare_out_varying(gl_info, buffer, FALSE, "vec3 out_texcoord;\n");
    shader_addline(buffer, vshader_main);

    ptr = buffer->buffer;
    GL_EXTCALL(glShaderSource(vshader_id, 1, &ptr, NULL));
    GL_EXTCALL(glAttachShader(program, vshader_id));
    /* GL_EXTCALL(glDeleteShader(vshader_id)); */
    shader_glsl_release_object(gl_info, vshader_id); /* WINESKIN */

    fshader_id = GL_EXTCALL(glCreateShader(GL_FRAGMENT_SHADER));

    string_buffer_clear(buffer);
    shader_glsl_add_version_declaration(buffer, gl_info);
    shader_addline(buffer, "uniform sampler%s sampler;\n", tex_type);
    if (args->use_colour_key)
    {
        shader_addline(buffer, "uniform struct\n{\n");
        shader_addline(buffer, "    vec4 low, high;\n");
        shader_addline(buffer, "} colour_key;\n");
    }
    declare_in_varying(gl_info, buffer, FALSE, "vec3 out_texcoord;\n");
    /* TODO: Declare the out variable with the correct type (and put it in the
     * blitter args). */
    if (!use_legacy_fragment_output(gl_info))
        shader_addline(buffer, "out vec4 ps_out[1];\n");

    output = string_buffer_get(&blitter->string_buffers);
    string_buffer_sprintf(output, "%s[0]", get_fragment_output(gl_info));

    switch (complex_fixup)
    {
        case COMPLEX_FIXUP_P8:
            glsl_blitter_generate_p8_shader(buffer, gl_info, args, output->buffer, tex_type, swizzle);
            break;
        case COMPLEX_FIXUP_YUY2:
        case COMPLEX_FIXUP_UYVY:
        case COMPLEX_FIXUP_YV12:
        case COMPLEX_FIXUP_NV12:
        case COMPLEX_FIXUP_YUV:
            glsl_blitter_generate_yuv_shader(buffer, gl_info, args, output->buffer, tex_type, swizzle);
            break;
        case COMPLEX_FIXUP_NONE:
            glsl_blitter_generate_plain_shader(buffer, gl_info, args, output->buffer, tex_type, swizzle);
    }

    string_buffer_release(&blitter->string_buffers, output);

    ptr = buffer->buffer;
    GL_EXTCALL(glShaderSource(fshader_id, 1, &ptr, NULL));
    string_buffer_release(&blitter->string_buffers, buffer);
    GL_EXTCALL(glAttachShader(program, fshader_id));
    /* GL_EXTCALL(glDeleteShader(fshader_id)); */
    shader_glsl_release_object(gl_info, fshader_id); /* WINESKIN */

    GL_EXTCALL(glBindAttribLocation(program, 0, "pos"));
    GL_EXTCALL(glBindAttribLocation(program, 1, "texcoord"));

    if (!use_legacy_fragment_output(gl_info))
        GL_EXTCALL(glBindFragDataLocation(program, 0, "ps_out"));

    GL_EXTCALL(glCompileShader(vshader_id));
    print_glsl_info_log(gl_info, vshader_id, FALSE);
    GL_EXTCALL(glCompileShader(fshader_id));
    print_glsl_info_log(gl_info, fshader_id, FALSE);
    GL_EXTCALL(glLinkProgram(program));
    shader_glsl_validate_link(gl_info, program);

    GL_EXTCALL(glUseProgram(program));
    loc = GL_EXTCALL(glGetUniformLocation(program, "sampler"));
    GL_EXTCALL(glUniform1i(loc, 0));
    if (complex_fixup == COMPLEX_FIXUP_P8)
    {
        loc = GL_EXTCALL(glGetUniformLocation(program, "sampler_palette"));
        GL_EXTCALL(glUniform1i(loc, 1));
    }

    return program;
}

/* Context activation is done by the caller. */
static void glsl_blitter_upload_palette(struct wined3d_glsl_blitter *blitter,
        struct wined3d_context_gl *context_gl, const struct wined3d_texture_gl *texture_gl)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    const struct wined3d_palette *palette;

    palette = texture_gl->t.swapchain ? texture_gl->t.swapchain->palette : NULL;

    if (!blitter->palette_texture)
        gl_info->gl_ops.gl.p_glGenTextures(1, &blitter->palette_texture);

    wined3d_context_gl_active_texture(context_gl, gl_info, 1);
    gl_info->gl_ops.gl.p_glBindTexture(GL_TEXTURE_1D, blitter->palette_texture);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl_info->gl_ops.gl.p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);

    GL_EXTCALL(glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0));
    checkGLcall("glBindBuffer");

    if (palette)
    {
        gl_info->gl_ops.gl.p_glTexImage1D(GL_TEXTURE_1D, 0, GL_RGB, 256, 0, GL_BGRA,
                GL_UNSIGNED_INT_8_8_8_8_REV, palette->colors);
    }
    else
    {
        static const DWORD black;

        FIXME("P8 texture loaded without a palette.\n");
        gl_info->gl_ops.gl.p_glTexImage1D(GL_TEXTURE_1D, 0, GL_RGB, 1, 0, GL_BGRA,
                GL_UNSIGNED_INT_8_8_8_8_REV, &black);
    }

    wined3d_context_gl_active_texture(context_gl, gl_info, 0);
}

/* Context activation is done by the caller. */
static struct glsl_blitter_program *glsl_blitter_get_program(struct wined3d_glsl_blitter *blitter,
        struct wined3d_context_gl *context_gl, const struct wined3d_texture_gl *texture_gl, BOOL use_colour_key)
{
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct glsl_blitter_program *program;
    struct glsl_blitter_args args;
    struct wine_rb_entry *entry;

    memset(&args, 0, sizeof(args));
    args.texture_type = texture_gl->target;
    args.fixup = texture_gl->t.resource.format->color_fixup;
    args.use_colour_key = use_colour_key;

    if ((entry = wine_rb_get(&blitter->programs, &args)))
        return WINE_RB_ENTRY_VALUE(entry, struct glsl_blitter_program, entry);

    if (!(program = malloc(sizeof(*program))))
    {
        ERR("Failed to allocate blitter program memory.\n");
        return NULL;
    }

    program->args = args;
    if (!(program->id = glsl_blitter_generate_program(blitter, gl_info, &args)))
    {
        WARN("Failed to generate blitter program.\n");
        free(program);
        return NULL;
    }

    if (wine_rb_put(&blitter->programs, &program->args, &program->entry) == -1)
    {
        ERR("Failed to store blitter program.\n");
        GL_EXTCALL(glDeleteProgram(program->id));
        free(program);
        return NULL;
    }

    return program;
}

static BOOL glsl_blitter_supported(enum wined3d_blit_op blit_op, const struct wined3d_context *context,
        const struct wined3d_texture_gl *src_texture, DWORD src_location,
        const struct wined3d_texture_gl *dst_texture, DWORD dst_location)
{
    const struct wined3d_resource *src_resource = &src_texture->t.resource;
    const struct wined3d_resource *dst_resource = &dst_texture->t.resource;
    const struct wined3d_format *src_format = src_resource->format;
    const struct wined3d_format *dst_format = dst_resource->format;
    bool src_ds, dst_ds;
    BOOL decompress;

    if (blit_op == WINED3D_BLIT_OP_RAW_BLIT && dst_format->id == src_format->id)
    {
        src_ds = src_format->depth_size || src_format->stencil_size;
        dst_ds = dst_format->depth_size || dst_format->stencil_size;
        /* We could in principle support raw depth/stencil <-> colour blits as
         * well in some cases, but note that typeless formats like e.g.
         * R16_TYPELESS may use a normalised GL format for depth/stencil
         * resources, and a floating-point format for colour resources, */
        if (src_ds && dst_ds)
            blit_op = WINED3D_BLIT_OP_DEPTH_BLIT;
        else if (!src_ds && !dst_ds)
            blit_op = WINED3D_BLIT_OP_COLOR_BLIT;
    }

    if (blit_op != WINED3D_BLIT_OP_COLOR_BLIT && blit_op != WINED3D_BLIT_OP_COLOR_BLIT_CKEY
            && blit_op != WINED3D_BLIT_OP_COLOR_BLIT_ALPHATEST)
    {
        TRACE("Unsupported blit_op %#x.\n", blit_op);
        return FALSE;
    }

    if (src_resource->type != WINED3D_RTYPE_TEXTURE_2D)
        return FALSE;

    if (src_texture->target == GL_TEXTURE_2D_MULTISAMPLE
            || src_texture->target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY)
    {
        TRACE("Multi-sample source textures not supported.\n");
        return FALSE;
    }

    if (!(dst_resource->access & WINED3D_RESOURCE_ACCESS_GPU))
    {
        TRACE("Destination resource does not have GPU access.\n");
        return FALSE;
    }

    /* We don't necessarily want to blit from resources without
     * WINED3D_RESOURCE_ACCESS_GPU, but that may be the only way to decompress
     * compressed textures. */
    decompress = (src_format->attrs & WINED3D_FORMAT_ATTR_COMPRESSED)
            && !(dst_format->attrs & WINED3D_FORMAT_ATTR_COMPRESSED);
    if (!decompress && !(src_resource->access & WINED3D_RESOURCE_ACCESS_GPU))
    {
        TRACE("Source resource does not have GPU access.\n");
        return FALSE;
    }

    if (!is_identity_fixup(dst_format->color_fixup)
            && (dst_format->id != src_format->id || dst_location != WINED3D_LOCATION_DRAWABLE))
    {
        TRACE("Destination fixups are not supported.\n");
        return FALSE;
    }

    if (!((dst_format->caps[WINED3D_GL_RES_TYPE_TEX_2D] & WINED3D_FORMAT_CAP_FBO_ATTACHABLE)
            || (dst_resource->bind_flags & WINED3D_BIND_RENDER_TARGET)))
    {
        TRACE("Destination texture is not FBO attachable.\n");
        return FALSE;
    }

    TRACE("Returning supported.\n");
    return TRUE;
}

static DWORD glsl_blitter_blit(struct wined3d_blitter *blitter, enum wined3d_blit_op op,
        struct wined3d_context *context, struct wined3d_texture *src_texture, unsigned int src_sub_resource_idx,
        DWORD src_location, const RECT *src_rect, struct wined3d_texture *dst_texture,
        unsigned int dst_sub_resource_idx, DWORD dst_location, const RECT *dst_rect,
        const struct wined3d_color_key *colour_key, enum wined3d_texture_filter_type filter,
        const struct wined3d_format *resolve_format)
{
    struct wined3d_texture_gl *src_texture_gl = wined3d_texture_gl(src_texture);
    struct wined3d_texture_gl *dst_texture_gl = wined3d_texture_gl(dst_texture);
    struct wined3d_context_gl *context_gl = wined3d_context_gl(context);
    struct wined3d_device *device = dst_texture->resource.device;
    const struct wined3d_gl_info *gl_info = context_gl->gl_info;
    struct wined3d_texture *staging_texture = NULL;
    struct wined3d_glsl_blitter *glsl_blitter;
    struct wined3d_color_key alpha_test_key;
    struct glsl_blitter_program *program;
    struct wined3d_blitter *next;
    unsigned int src_level;
    GLint location;
    RECT d;

    TRACE("blitter %p, op %#x, context %p, src_texture %p, src_sub_resource_idx %u, src_location %s, "
            "src_rect %s, dst_texture %p, dst_sub_resource_idx %u, dst_location %s, dst_rect %s, "
            "colour_key %p, filter %s, resolve format %p.\n",
            blitter, op, context, src_texture, src_sub_resource_idx, wined3d_debug_location(src_location),
            wine_dbgstr_rect(src_rect), dst_texture, dst_sub_resource_idx, wined3d_debug_location(dst_location),
            wine_dbgstr_rect(dst_rect), colour_key, debug_d3dtexturefiltertype(filter), resolve_format);

    if (!glsl_blitter_supported(op, context, src_texture_gl, src_location, dst_texture_gl, dst_location))
    {
        if (!(next = blitter->next))
        {
            ERR("No blitter to handle blit op %#x.\n", op);
            return dst_location;
        }

        TRACE("Forwarding to blitter %p.\n", next);
        return next->ops->blitter_blit(next, op, context, src_texture, src_sub_resource_idx, src_location,
                src_rect, dst_texture, dst_sub_resource_idx, dst_location, dst_rect, colour_key, filter,
                resolve_format);
    }

    glsl_blitter = CONTAINING_RECORD(blitter, struct wined3d_glsl_blitter, blitter);

    if (!(src_texture->resource.access & WINED3D_RESOURCE_ACCESS_GPU))
    {
        struct wined3d_resource_desc desc;
        struct wined3d_box upload_box;
        HRESULT hr;

        TRACE("Source texture is not GPU accessible, creating a staging texture.\n");

        src_level = src_sub_resource_idx % src_texture->level_count;
        desc.resource_type = WINED3D_RTYPE_TEXTURE_2D;
        desc.format = src_texture->resource.format->id;
        desc.multisample_type = src_texture->resource.multisample_type;
        desc.multisample_quality = src_texture->resource.multisample_quality;
        desc.usage = WINED3DUSAGE_CS;
        desc.bind_flags = 0;
        desc.access = WINED3D_RESOURCE_ACCESS_GPU;
        desc.width = wined3d_texture_get_level_width(src_texture, src_level);
        desc.height = wined3d_texture_get_level_height(src_texture, src_level);
        desc.depth = 1;
        desc.size = 0;

        if (FAILED(hr = wined3d_texture_create(device, &desc, 1, 1, 0,
                NULL, NULL, &wined3d_null_parent_ops, &staging_texture)))
        {
            ERR("Failed to create staging texture, hr %#lx.\n", hr);
            return dst_location;
        }

        wined3d_box_set(&upload_box, 0, 0, desc.width, desc.height, 0, desc.depth);
        wined3d_texture_upload_from_texture(staging_texture, 0, 0, 0, 0,
                src_texture, src_sub_resource_idx, &upload_box);

        src_texture = staging_texture;
        src_texture_gl = wined3d_texture_gl(src_texture);
        src_sub_resource_idx = 0;
    }
    else
    {
        wined3d_texture_load(src_texture, context, FALSE);
    }

    if (wined3d_texture_is_full_rect(dst_texture, dst_sub_resource_idx % dst_texture->level_count, dst_rect))
        wined3d_texture_prepare_location(dst_texture, dst_sub_resource_idx, context, dst_location);
    else
        wined3d_texture_load_location(dst_texture, dst_sub_resource_idx, context, dst_location);

    context_gl_apply_texture_draw_state(context_gl, dst_texture, dst_sub_resource_idx, dst_location);
    wined3d_context_gl_apply_blit_state(context_gl, device);

    if (dst_location == WINED3D_LOCATION_DRAWABLE)
    {
        d = *dst_rect;
        wined3d_texture_translate_drawable_coords(dst_texture, context_gl->window, &d);
        dst_rect = &d;
    }

    if (op == WINED3D_BLIT_OP_COLOR_BLIT_ALPHATEST)
    {
        const struct wined3d_format *f = src_texture->resource.format;

        alpha_test_key.color_space_low_value = 0;
        alpha_test_key.color_space_high_value = ~(wined3d_mask_from_size(f->alpha_size) << f->alpha_offset);
        colour_key = &alpha_test_key;
    }
    else if (op != WINED3D_BLIT_OP_COLOR_BLIT_CKEY)
    {
        colour_key = NULL;
    }

    if (!(program = glsl_blitter_get_program(glsl_blitter, context_gl, src_texture_gl, !!colour_key)))
    {
        ERR("Failed to get blitter program.\n");
        return dst_location;
    }
    GL_EXTCALL(glUseProgram(program->id));
    switch (get_complex_fixup(program->args.fixup))
    {
        case COMPLEX_FIXUP_P8:
            glsl_blitter_upload_palette(glsl_blitter, context_gl, src_texture_gl);
            break;

        case COMPLEX_FIXUP_YUY2:
        case COMPLEX_FIXUP_UYVY:
        case COMPLEX_FIXUP_YV12:
        case COMPLEX_FIXUP_NV12:
        case COMPLEX_FIXUP_YUV:
            src_level = src_sub_resource_idx % src_texture->level_count;
            location = GL_EXTCALL(glGetUniformLocation(program->id, "size"));
            GL_EXTCALL(glUniform2f(location, wined3d_texture_get_level_width(src_texture, src_level),
                    wined3d_texture_get_level_height(src_texture, src_level)));
            break;

        default:
            break;
    }
    if (colour_key)
    {
        struct wined3d_color float_key[2];

        wined3d_format_get_float_color_key(src_texture->resource.format, colour_key, float_key);
        location = GL_EXTCALL(glGetUniformLocation(program->id, "colour_key.low"));
        GL_EXTCALL(glUniform4fv(location, 1, &float_key[0].r));
        location = GL_EXTCALL(glGetUniformLocation(program->id, "colour_key.high"));
        GL_EXTCALL(glUniform4fv(location, 1, &float_key[1].r));
    }
    wined3d_op_ring_note(WINED3D_OP_RING_BLIT, program->id, dst_rect->right - dst_rect->left, /* WINESKIN */
            dst_rect->bottom - dst_rect->top, dst_texture->resource.format->id);
    wined3d_context_gl_draw_shaded_quad(context_gl, src_texture_gl, src_sub_resource_idx, src_rect, dst_rect, filter);
    GL_EXTCALL(glUseProgram(0));

    if (dst_texture->swapchain && (dst_texture->swapchain->front_buffer == dst_texture))
        gl_info->gl_ops.gl.p_glFlush();

    if (staging_texture)
        wined3d_texture_decref(staging_texture);

    return dst_location;
}

static void glsl_blitter_clear(struct wined3d_blitter *blitter, struct wined3d_device *device,
        unsigned int rt_count, const struct wined3d_fb_state *fb, unsigned int rect_count, const RECT *clear_rects,
        const RECT *draw_rect, uint32_t flags, const struct wined3d_color *color, float depth, unsigned int stencil)
{
    struct wined3d_blitter *next;

    if ((next = blitter->next))
        next->ops->blitter_clear(next, device, rt_count, fb, rect_count,
                clear_rects, draw_rect, flags, color, depth, stencil);
}

static const struct wined3d_blitter_ops glsl_blitter_ops =
{
    glsl_blitter_destroy,
    glsl_blitter_clear,
    glsl_blitter_blit,
};

struct wined3d_blitter *wined3d_glsl_blitter_create(struct wined3d_blitter **next,
        const struct wined3d_device *device)
{
    const struct wined3d_gl_info *gl_info = &wined3d_adapter_gl(device->adapter)->gl_info;
    struct wined3d_glsl_blitter *blitter;

    if (device->shader_backend != &glsl_shader_backend)
        return NULL;

    if (!gl_info->supported[ARB_VERTEX_SHADER] || !gl_info->supported[ARB_FRAGMENT_SHADER])
        return NULL;

    if (!(blitter = malloc(sizeof(*blitter))))
    {
        ERR("Failed to allocate blitter.\n");
        return NULL;
    }

    TRACE("Created blitter %p.\n", blitter);

    blitter->blitter.ops = &glsl_blitter_ops;
    blitter->blitter.next = *next;
    string_buffer_list_init(&blitter->string_buffers);
    wine_rb_init(&blitter->programs, glsl_blitter_args_compare);
    blitter->palette_texture = 0;
    *next = &blitter->blitter;

    return *next;
}
