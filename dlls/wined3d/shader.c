/*
 * Copyright 2002-2003 Jason Edmeades
 * Copyright 2002-2003 Raphael Junqueira
 * Copyright 2004 Christian Costa
 * Copyright 2005 Oliver Stieber
 * Copyright 2006 Ivan Gyurdiev
 * Copyright 2007-2008, 2013 Stefan Dösinger for CodeWeavers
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

#include <stdio.h>
#include <string.h>

#include "wined3d_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(d3d_shader);

const struct wined3d_vec4 wined3d_srgb_const[] =
{
    /* pow, mul_high, sub_high, mul_low */
    {0.41666f, 1.055f, 0.055f, 12.92f},
    /* cmp */
    {0.0031308f, 0.0f, 0.0f, 0.0f},
};

static const char * const shader_opcode_names[] =
{
    /* WINED3DSIH_ABS                              */ "abs",
    /* WINED3DSIH_ADD                              */ "add",
    /* WINED3DSIH_AND                              */ "and",
    /* WINED3DSIH_ATOMIC_AND                       */ "atomic_and",
    /* WINED3DSIH_ATOMIC_CMP_STORE                 */ "atomic_cmp_store",
    /* WINED3DSIH_ATOMIC_IADD                      */ "atomic_iadd",
    /* WINED3DSIH_ATOMIC_IMAX                      */ "atomic_imax",
    /* WINED3DSIH_ATOMIC_IMIN                      */ "atomic_imin",
    /* WINED3DSIH_ATOMIC_OR                        */ "atomic_or",
    /* WINED3DSIH_ATOMIC_UMAX                      */ "atomic_umax",
    /* WINED3DSIH_ATOMIC_UMIN                      */ "atomic_umin",
    /* WINED3DSIH_ATOMIC_XOR                       */ "atomic_xor",
    /* WINED3DSIH_BEM                              */ "bem",
    /* WINED3DSIH_BFI                              */ "bfi",
    /* WINED3DSIH_BFREV                            */ "bfrev",
    /* WINED3DSIH_BREAK                            */ "break",
    /* WINED3DSIH_BREAKC                           */ "breakc",
    /* WINED3DSIH_BREAKP                           */ "breakp",
    /* WINED3DSIH_BUFINFO                          */ "bufinfo",
    /* WINED3DSIH_CALL                             */ "call",
    /* WINED3DSIH_CALLNZ                           */ "callnz",
    /* WINED3DSIH_CASE                             */ "case",
    /* WINED3DSIH_CMP                              */ "cmp",
    /* WINED3DSIH_CND                              */ "cnd",
    /* WINED3DSIH_CONTINUE                         */ "continue",
    /* WINED3DSIH_CONTINUEP                        */ "continuec",
    /* WINED3DSIH_COUNTBITS                        */ "countbits",
    /* WINED3DSIH_CRS                              */ "crs",
    /* WINED3DSIH_CUT                              */ "cut",
    /* WINED3DSIH_CUT_STREAM                       */ "cut_stream",
    /* WINED3DSIH_DCL                              */ "dcl",
    /* WINED3DSIH_DCL_CONSTANT_BUFFER              */ "dcl_constantBuffer",
    /* WINED3DSIH_DCL_FUNCTION_BODY                */ "dcl_function_body",
    /* WINED3DSIH_DCL_FUNCTION_TABLE               */ "dcl_function_table",
    /* WINED3DSIH_DCL_GLOBAL_FLAGS                 */ "dcl_globalFlags",
    /* WINED3DSIH_DCL_GS_INSTANCES                 */ "dcl_gs_instances",
    /* WINED3DSIH_DCL_HS_FORK_PHASE_INSTANCE_COUNT */ "dcl_hs_fork_phase_instance_count",
    /* WINED3DSIH_DCL_HS_JOIN_PHASE_INSTANCE_COUNT */ "dcl_hs_join_phase_instance_count",
    /* WINED3DSIH_DCL_HS_MAX_TESSFACTOR            */ "dcl_hs_max_tessfactor",
    /* WINED3DSIH_DCL_IMMEDIATE_CONSTANT_BUFFER    */ "dcl_immediateConstantBuffer",
    /* WINED3DSIH_DCL_INDEX_RANGE                  */ "dcl_index_range",
    /* WINED3DSIH_DCL_INDEXABLE_TEMP               */ "dcl_indexableTemp",
    /* WINED3DSIH_DCL_INPUT                        */ "dcl_input",
    /* WINED3DSIH_DCL_INPUT_CONTROL_POINT_COUNT    */ "dcl_input_control_point_count",
    /* WINED3DSIH_DCL_INPUT_PRIMITIVE              */ "dcl_inputPrimitive",
    /* WINED3DSIH_DCL_INPUT_PS                     */ "dcl_input_ps",
    /* WINED3DSIH_DCL_INPUT_PS_SGV                 */ "dcl_input_ps_sgv",
    /* WINED3DSIH_DCL_INPUT_PS_SIV                 */ "dcl_input_ps_siv",
    /* WINED3DSIH_DCL_INPUT_SGV                    */ "dcl_input_sgv",
    /* WINED3DSIH_DCL_INPUT_SIV                    */ "dcl_input_siv",
    /* WINED3DSIH_DCL_INTERFACE                    */ "dcl_interface",
    /* WINED3DSIH_DCL_OUTPUT                       */ "dcl_output",
    /* WINED3DSIH_DCL_OUTPUT_CONTROL_POINT_COUNT   */ "dcl_output_control_point_count",
    /* WINED3DSIH_DCL_OUTPUT_SIV                   */ "dcl_output_siv",
    /* WINED3DSIH_DCL_OUTPUT_TOPOLOGY              */ "dcl_outputTopology",
    /* WINED3DSIH_DCL_RESOURCE_RAW                 */ "dcl_resource_raw",
    /* WINED3DSIH_DCL_RESOURCE_STRUCTURED          */ "dcl_resource_structured",
    /* WINED3DSIH_DCL_SAMPLER                      */ "dcl_sampler",
    /* WINED3DSIH_DCL_STREAM                       */ "dcl_stream",
    /* WINED3DSIH_DCL_TEMPS                        */ "dcl_temps",
    /* WINED3DSIH_DCL_TESSELLATOR_DOMAIN           */ "dcl_tessellator_domain",
    /* WINED3DSIH_DCL_TESSELLATOR_OUTPUT_PRIMITIVE */ "dcl_tessellator_output_primitive",
    /* WINED3DSIH_DCL_TESSELLATOR_PARTITIONING     */ "dcl_tessellator_partitioning",
    /* WINED3DSIH_DCL_TGSM_RAW                     */ "dcl_tgsm_raw",
    /* WINED3DSIH_DCL_TGSM_STRUCTURED              */ "dcl_tgsm_structured",
    /* WINED3DSIH_DCL_THREAD_GROUP                 */ "dcl_thread_group",
    /* WINED3DSIH_DCL_UAV_RAW                      */ "dcl_uav_raw",
    /* WINED3DSIH_DCL_UAV_STRUCTURED               */ "dcl_uav_structured",
    /* WINED3DSIH_DCL_UAV_TYPED                    */ "dcl_uav_typed",
    /* WINED3DSIH_DCL_VERTICES_OUT                 */ "dcl_maxOutputVertexCount",
    /* WINED3DSIH_DEF                              */ "def",
    /* WINED3DSIH_DEFAULT                          */ "default",
    /* WINED3DSIH_DEFB                             */ "defb",
    /* WINED3DSIH_DEFI                             */ "defi",
    /* WINED3DSIH_DIV                              */ "div",
    /* WINED3DSIH_DP2                              */ "dp2",
    /* WINED3DSIH_DP2ADD                           */ "dp2add",
    /* WINED3DSIH_DP3                              */ "dp3",
    /* WINED3DSIH_DP4                              */ "dp4",
    /* WINED3DSIH_DST                              */ "dst",
    /* WINED3DSIH_DSX                              */ "dsx",
    /* WINED3DSIH_DSX_COARSE                       */ "deriv_rtx_coarse",
    /* WINED3DSIH_DSX_FINE                         */ "deriv_rtx_fine",
    /* WINED3DSIH_DSY                              */ "dsy",
    /* WINED3DSIH_DSY_COARSE                       */ "deriv_rty_coarse",
    /* WINED3DSIH_DSY_FINE                         */ "deriv_rty_fine",
    /* WINED3DSIH_ELSE                             */ "else",
    /* WINED3DSIH_EMIT                             */ "emit",
    /* WINED3DSIH_EMIT_STREAM                      */ "emit_stream",
    /* WINED3DSIH_ENDIF                            */ "endif",
    /* WINED3DSIH_ENDLOOP                          */ "endloop",
    /* WINED3DSIH_ENDREP                           */ "endrep",
    /* WINED3DSIH_ENDSWITCH                        */ "endswitch",
    /* WINED3DSIH_EQ                               */ "eq",
    /* WINED3DSIH_EVAL_CENTROID                    */ "eval_centroid",
    /* WINED3DSIH_EVAL_SAMPLE_INDEX                */ "eval_sample_index",
    /* WINED3DSIH_EVAL_SNAPPED                     */ "eval_snapped", /* WINESKIN */
    /* WINED3DSIH_EXP                              */ "exp",
    /* WINED3DSIH_EXPP                             */ "expp",
    /* WINED3DSIH_F16TOF32                         */ "f16tof32",
    /* WINED3DSIH_F32TOF16                         */ "f32tof16",
    /* WINED3DSIH_FCALL                            */ "fcall",
    /* WINED3DSIH_FIRSTBIT_HI                      */ "firstbit_hi",
    /* WINED3DSIH_FIRSTBIT_LO                      */ "firstbit_lo",
    /* WINED3DSIH_FIRSTBIT_SHI                     */ "firstbit_shi",
    /* WINED3DSIH_FRC                              */ "frc",
    /* WINED3DSIH_FTOI                             */ "ftoi",
    /* WINED3DSIH_FTOU                             */ "ftou",
    /* WINED3DSIH_GATHER4                          */ "gather4",
    /* WINED3DSIH_GATHER4_C                        */ "gather4_c",
    /* WINED3DSIH_GATHER4_PO                       */ "gather4_po",
    /* WINED3DSIH_GATHER4_PO_C                     */ "gather4_po_c",
    /* WINED3DSIH_GE                               */ "ge",
    /* WINED3DSIH_HS_CONTROL_POINT_PHASE           */ "hs_control_point_phase",
    /* WINED3DSIH_HS_DECLS                         */ "hs_decls",
    /* WINED3DSIH_HS_FORK_PHASE                    */ "hs_fork_phase",
    /* WINED3DSIH_HS_JOIN_PHASE                    */ "hs_join_phase",
    /* WINED3DSIH_IADD                             */ "iadd",
    /* WINED3DSIH_IBFE                             */ "ibfe",
    /* WINED3DSIH_IEQ                              */ "ieq",
    /* WINED3DSIH_IF                               */ "if",
    /* WINED3DSIH_IFC                              */ "ifc",
    /* WINED3DSIH_IGE                              */ "ige",
    /* WINED3DSIH_ILT                              */ "ilt",
    /* WINED3DSIH_IMAD                             */ "imad",
    /* WINED3DSIH_IMAX                             */ "imax",
    /* WINED3DSIH_IMIN                             */ "imin",
    /* WINED3DSIH_IMM_ATOMIC_ALLOC                 */ "imm_atomic_alloc",
    /* WINED3DSIH_IMM_ATOMIC_AND                   */ "imm_atomic_and",
    /* WINED3DSIH_IMM_ATOMIC_CMP_EXCH              */ "imm_atomic_cmp_exch",
    /* WINED3DSIH_IMM_ATOMIC_CONSUME               */ "imm_atomic_consume",
    /* WINED3DSIH_IMM_ATOMIC_EXCH                  */ "imm_atomic_exch",
    /* WINED3DSIH_IMM_ATOMIC_IADD                  */ "imm_atomic_iadd",
    /* WINED3DSIH_IMM_ATOMIC_IMAX                  */ "imm_atomic_imax",
    /* WINED3DSIH_IMM_ATOMIC_IMIN                  */ "imm_atomic_imin",
    /* WINED3DSIH_IMM_ATOMIC_OR                    */ "imm_atomic_or",
    /* WINED3DSIH_IMM_ATOMIC_UMAX                  */ "imm_atomic_umax",
    /* WINED3DSIH_IMM_ATOMIC_UMIN                  */ "imm_atomic_umin",
    /* WINED3DSIH_IMM_ATOMIC_XOR                   */ "imm_atomic_xor",
    /* WINED3DSIH_IMUL                             */ "imul",
    /* WINED3DSIH_INE                              */ "ine",
    /* WINED3DSIH_INEG                             */ "ineg",
    /* WINED3DSIH_ISHL                             */ "ishl",
    /* WINED3DSIH_ISHR                             */ "ishr",
    /* WINED3DSIH_ITOF                             */ "itof",
    /* WINED3DSIH_LABEL                            */ "label",
    /* WINED3DSIH_LD                               */ "ld",
    /* WINED3DSIH_LD2DMS                           */ "ld2dms",
    /* WINED3DSIH_LD_RAW                           */ "ld_raw",
    /* WINED3DSIH_LD_STRUCTURED                    */ "ld_structured",
    /* WINED3DSIH_LD_UAV_TYPED                     */ "ld_uav_typed",
    /* WINED3DSIH_LIT                              */ "lit",
    /* WINED3DSIH_LOD                              */ "lod",
    /* WINED3DSIH_LOG                              */ "log",
    /* WINED3DSIH_LOGP                             */ "logp",
    /* WINED3DSIH_LOOP                             */ "loop",
    /* WINED3DSIH_LRP                              */ "lrp",
    /* WINED3DSIH_LT                               */ "lt",
    /* WINED3DSIH_M3x2                             */ "m3x2",
    /* WINED3DSIH_M3x3                             */ "m3x3",
    /* WINED3DSIH_M3x4                             */ "m3x4",
    /* WINED3DSIH_M4x3                             */ "m4x3",
    /* WINED3DSIH_M4x4                             */ "m4x4",
    /* WINED3DSIH_MAD                              */ "mad",
    /* WINED3DSIH_MAX                              */ "max",
    /* WINED3DSIH_MIN                              */ "min",
    /* WINED3DSIH_MOV                              */ "mov",
    /* WINED3DSIH_MOVA                             */ "mova",
    /* WINED3DSIH_MOVC                             */ "movc",
    /* WINED3DSIH_MUL                              */ "mul",
    /* WINED3DSIH_NE                               */ "ne",
    /* WINED3DSIH_NOP                              */ "nop",
    /* WINED3DSIH_NOT                              */ "not",
    /* WINED3DSIH_NRM                              */ "nrm",
    /* WINED3DSIH_OR                               */ "or",
    /* WINED3DSIH_PHASE                            */ "phase",
    /* WINED3DSIH_POW                              */ "pow",
    /* WINED3DSIH_RCP                              */ "rcp",
    /* WINED3DSIH_REP                              */ "rep",
    /* WINED3DSIH_RESINFO                          */ "resinfo",
    /* WINED3DSIH_RET                              */ "ret",
    /* WINED3DSIH_RETP                             */ "retp",
    /* WINED3DSIH_ROUND_NE                         */ "round_ne",
    /* WINED3DSIH_ROUND_NI                         */ "round_ni",
    /* WINED3DSIH_ROUND_PI                         */ "round_pi",
    /* WINED3DSIH_ROUND_Z                          */ "round_z",
    /* WINED3DSIH_RSQ                              */ "rsq",
    /* WINED3DSIH_SAMPLE                           */ "sample",
    /* WINED3DSIH_SAMPLE_B                         */ "sample_b",
    /* WINED3DSIH_SAMPLE_C                         */ "sample_c",
    /* WINED3DSIH_SAMPLE_C_LZ                      */ "sample_c_lz",
    /* WINED3DSIH_SAMPLE_GRAD                      */ "sample_d",
    /* WINED3DSIH_SAMPLE_INFO                      */ "sample_info",
    /* WINED3DSIH_SAMPLE_LOD                       */ "sample_l",
    /* WINED3DSIH_SAMPLE_POS                       */ "sample_pos",
    /* WINED3DSIH_SETP                             */ "setp",
    /* WINED3DSIH_SGE                              */ "sge",
    /* WINED3DSIH_SGN                              */ "sgn",
    /* WINED3DSIH_SINCOS                           */ "sincos",
    /* WINED3DSIH_SLT                              */ "slt",
    /* WINED3DSIH_SQRT                             */ "sqrt",
    /* WINED3DSIH_STORE_RAW                        */ "store_raw",
    /* WINED3DSIH_STORE_STRUCTURED                 */ "store_structured",
    /* WINED3DSIH_STORE_UAV_TYPED                  */ "store_uav_typed",
    /* WINED3DSIH_SUB                              */ "sub",
    /* WINED3DSIH_SWAPC                            */ "swapc",
    /* WINED3DSIH_SWITCH                           */ "switch",
    /* WINED3DSIH_SYNC                             */ "sync",
    /* WINED3DSIH_TEX                              */ "texld",
    /* WINED3DSIH_TEXBEM                           */ "texbem",
    /* WINED3DSIH_TEXBEML                          */ "texbeml",
    /* WINED3DSIH_TEXCOORD                         */ "texcrd",
    /* WINED3DSIH_TEXDEPTH                         */ "texdepth",
    /* WINED3DSIH_TEXDP3                           */ "texdp3",
    /* WINED3DSIH_TEXDP3TEX                        */ "texdp3tex",
    /* WINED3DSIH_TEXKILL                          */ "texkill",
    /* WINED3DSIH_TEXLDD                           */ "texldd",
    /* WINED3DSIH_TEXLDL                           */ "texldl",
    /* WINED3DSIH_TEXM3x2DEPTH                     */ "texm3x2depth",
    /* WINED3DSIH_TEXM3x2PAD                       */ "texm3x2pad",
    /* WINED3DSIH_TEXM3x2TEX                       */ "texm3x2tex",
    /* WINED3DSIH_TEXM3x3                          */ "texm3x3",
    /* WINED3DSIH_TEXM3x3DIFF                      */ "texm3x3diff",
    /* WINED3DSIH_TEXM3x3PAD                       */ "texm3x3pad",
    /* WINED3DSIH_TEXM3x3SPEC                      */ "texm3x3spec",
    /* WINED3DSIH_TEXM3x3TEX                       */ "texm3x3tex",
    /* WINED3DSIH_TEXM3x3VSPEC                     */ "texm3x3vspec",
    /* WINED3DSIH_TEXREG2AR                        */ "texreg2ar",
    /* WINED3DSIH_TEXREG2GB                        */ "texreg2gb",
    /* WINED3DSIH_TEXREG2RGB                       */ "texreg2rgb",
    /* WINED3DSIH_UBFE                             */ "ubfe",
    /* WINED3DSIH_UDIV                             */ "udiv",
    /* WINED3DSIH_UGE                              */ "uge",
    /* WINED3DSIH_ULT                              */ "ult",
    /* WINED3DSIH_UMAX                             */ "umax",
    /* WINED3DSIH_UMIN                             */ "umin",
    /* WINED3DSIH_UMUL                             */ "umul",
    /* WINED3DSIH_USHR                             */ "ushr",
    /* WINED3DSIH_UTOF                             */ "utof",
    /* WINED3DSIH_XOR                              */ "xor",
};

static const char * const semantic_names[] =
{
    /* WINED3D_DECL_USAGE_POSITION      */ "SV_POSITION",
    /* WINED3D_DECL_USAGE_BLEND_WEIGHT  */ "BLENDWEIGHT",
    /* WINED3D_DECL_USAGE_BLEND_INDICES */ "BLENDINDICES",
    /* WINED3D_DECL_USAGE_NORMAL        */ "NORMAL",
    /* WINED3D_DECL_USAGE_PSIZE         */ "PSIZE",
    /* WINED3D_DECL_USAGE_TEXCOORD      */ "TEXCOORD",
    /* WINED3D_DECL_USAGE_TANGENT       */ "TANGENT",
    /* WINED3D_DECL_USAGE_BINORMAL      */ "BINORMAL",
    /* WINED3D_DECL_USAGE_TESS_FACTOR   */ "TESSFACTOR",
    /* WINED3D_DECL_USAGE_POSITIONT     */ "POSITIONT",
    /* WINED3D_DECL_USAGE_COLOR         */ "COLOR",
    /* WINED3D_DECL_USAGE_FOG           */ "FOG",
    /* WINED3D_DECL_USAGE_DEPTH         */ "DEPTH",
    /* WINED3D_DECL_USAGE_SAMPLE        */ "SAMPLE",
};

const char *debug_d3dshaderinstructionhandler(enum WINED3D_SHADER_INSTRUCTION_HANDLER handler_idx)
{
    if (handler_idx >= ARRAY_SIZE(shader_opcode_names))
        return wine_dbg_sprintf("UNRECOGNIZED(%#x)", handler_idx);

    return shader_opcode_names[handler_idx];
}

enum vkd3d_shader_visibility vkd3d_shader_visibility_from_wined3d(enum wined3d_shader_type shader_type)
{
    switch (shader_type)
    {
        case WINED3D_SHADER_TYPE_VERTEX:
            return VKD3D_SHADER_VISIBILITY_VERTEX;
        case WINED3D_SHADER_TYPE_HULL:
            return VKD3D_SHADER_VISIBILITY_HULL;
        case WINED3D_SHADER_TYPE_DOMAIN:
            return VKD3D_SHADER_VISIBILITY_DOMAIN;
        case WINED3D_SHADER_TYPE_GEOMETRY:
            return VKD3D_SHADER_VISIBILITY_GEOMETRY;
        case WINED3D_SHADER_TYPE_PIXEL:
            return VKD3D_SHADER_VISIBILITY_PIXEL;
        case WINED3D_SHADER_TYPE_COMPUTE:
            return VKD3D_SHADER_VISIBILITY_COMPUTE;
        default:
            ERR("Invalid shader type %s.\n", debug_shader_type(shader_type));
            return VKD3D_SHADER_VISIBILITY_ALL;
    }
}

static const char *shader_semantic_name_from_usage(enum wined3d_decl_usage usage)
{
    if (usage >= ARRAY_SIZE(semantic_names))
    {
        FIXME("Unrecognized usage %#x.\n", usage);
        return "UNRECOGNIZED";
    }

    return semantic_names[usage];
}

static enum wined3d_decl_usage shader_usage_from_semantic_name(const char *name)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(semantic_names); ++i)
    {
        if (!strcmp(name, semantic_names[i]))
            return i;
    }

    return ~0U;
}

static enum wined3d_sysval_semantic shader_sysval_semantic_from_usage(enum wined3d_decl_usage usage)
{
    switch (usage)
    {
        case WINED3D_DECL_USAGE_POSITION:
            return WINED3D_SV_POSITION;
        default:
            return 0;
    }
}

BOOL shader_match_semantic(const char *semantic_name, enum wined3d_decl_usage usage)
{
    return !strcmp(semantic_name, shader_semantic_name_from_usage(usage));
}

static void shader_signature_from_semantic(struct wined3d_shader_signature_element *e,
        const struct wined3d_shader_semantic *s)
{
    e->semantic_name = shader_semantic_name_from_usage(s->usage);
    e->semantic_idx = s->usage_idx;
    e->stream_idx = 0;
    e->sysval_semantic = shader_sysval_semantic_from_usage(s->usage);
    e->component_type = WINED3D_TYPE_FLOAT;
    e->register_idx = s->reg.reg.idx[0].offset;
    e->mask = s->reg.write_mask;
}

static void shader_signature_from_usage(struct wined3d_shader_signature_element *e,
        enum wined3d_decl_usage usage, UINT usage_idx, UINT reg_idx, DWORD write_mask)
{
    e->semantic_name = shader_semantic_name_from_usage(usage);
    e->semantic_idx = usage_idx;
    e->stream_idx = 0;
    e->sysval_semantic = shader_sysval_semantic_from_usage(usage);
    e->component_type = WINED3D_TYPE_FLOAT;
    e->register_idx = reg_idx;
    e->mask = write_mask;
}

static const struct wined3d_shader_frontend *shader_select_frontend(enum vkd3d_shader_source_type source_type)
{
    switch (source_type)
    {
        case VKD3D_SHADER_SOURCE_D3D_BYTECODE:
            return &sm1_shader_frontend;

        case VKD3D_SHADER_SOURCE_DXBC_TPF:
            return &sm4_shader_frontend;

        default:
            WARN("Invalid source type %#x specified.\n", source_type);
            return NULL;
    }
}

void string_buffer_clear(struct wined3d_string_buffer *buffer)
{
    buffer->buffer[0] = '\0';
    buffer->content_size = 0;
}

BOOL string_buffer_init(struct wined3d_string_buffer *buffer)
{
    buffer->buffer_size = 32;
    if (!(buffer->buffer = malloc(buffer->buffer_size)))
    {
        ERR("Failed to allocate shader buffer memory.\n");
        return FALSE;
    }

    string_buffer_clear(buffer);
    return TRUE;
}

void string_buffer_free(struct wined3d_string_buffer *buffer)
{
    free(buffer->buffer);
}

BOOL string_buffer_resize(struct wined3d_string_buffer *buffer, int rc)
{
    char *new_buffer;
    unsigned int new_buffer_size = buffer->buffer_size * 2;

    while (rc > 0 && (unsigned int)rc >= new_buffer_size - buffer->content_size)
        new_buffer_size *= 2;
    if (!(new_buffer = realloc(buffer->buffer, new_buffer_size)))
    {
        ERR("Failed to grow buffer.\n");
        buffer->buffer[buffer->content_size] = '\0';
        return FALSE;
    }
    buffer->buffer = new_buffer;
    buffer->buffer_size = new_buffer_size;
    return TRUE;
}

int shader_vaddline(struct wined3d_string_buffer *buffer, const char *format, va_list args)
{
    unsigned int rem;
    int rc;

    rem = buffer->buffer_size - buffer->content_size;
    rc = vsnprintf(&buffer->buffer[buffer->content_size], rem, format, args);
    if (rc < 0 /* C89 */ || (unsigned int)rc >= rem /* C99 */)
        return rc;

    buffer->content_size += rc;
    return 0;
}

int shader_addline(struct wined3d_string_buffer *buffer, const char *format, ...)
{
    va_list args;
    int ret;

    for (;;)
    {
        va_start(args, format);
        ret = shader_vaddline(buffer, format, args);
        va_end(args);
        if (!ret)
            return ret;
        if (!string_buffer_resize(buffer, ret))
            return -1;
    }
}

struct wined3d_string_buffer *string_buffer_get(struct wined3d_string_buffer_list *list)
{
    struct wined3d_string_buffer *buffer;

    if (list_empty(&list->list))
    {
        buffer = malloc(sizeof(*buffer));
        if (!buffer || !string_buffer_init(buffer))
        {
            ERR("Couldn't allocate buffer for temporary string.\n");
            free(buffer);
            return NULL;
        }
    }
    else
    {
        buffer = LIST_ENTRY(list_head(&list->list), struct wined3d_string_buffer, entry);
        list_remove(&buffer->entry);
    }
    string_buffer_clear(buffer);
    return buffer;
}

static int string_buffer_vsprintf(struct wined3d_string_buffer *buffer, const char *format, va_list args)
{
    if (!buffer)
        return 0;
    string_buffer_clear(buffer);
    return shader_vaddline(buffer, format, args);
}

void string_buffer_sprintf(struct wined3d_string_buffer *buffer, const char *format, ...)
{
    va_list args;
    int ret;

    for (;;)
    {
        va_start(args, format);
        ret = string_buffer_vsprintf(buffer, format, args);
        va_end(args);
        if (!ret)
            return;
        if (!string_buffer_resize(buffer, ret))
            return;
    }
}

void string_buffer_release(struct wined3d_string_buffer_list *list, struct wined3d_string_buffer *buffer)
{
    if (!buffer)
        return;
    list_add_head(&list->list, &buffer->entry);
}

void string_buffer_list_init(struct wined3d_string_buffer_list *list)
{
    list_init(&list->list);
}

void string_buffer_list_cleanup(struct wined3d_string_buffer_list *list)
{
    struct wined3d_string_buffer *buffer, *buffer_next;

    LIST_FOR_EACH_ENTRY_SAFE(buffer, buffer_next, &list->list, struct wined3d_string_buffer, entry)
    {
        string_buffer_free(buffer);
        free(buffer);
    }
    list_init(&list->list);
}

static void shader_delete_constant_list(struct list *clist)
{
    struct wined3d_shader_lconst *constant, *constant_next;

    LIST_FOR_EACH_ENTRY_SAFE(constant, constant_next, clist, struct wined3d_shader_lconst, entry)
        free(constant);
    list_init(clist);
}

static void shader_set_limits(struct wined3d_shader *shader)
{
    static const struct limits_entry
    {
        unsigned int min_version;
        unsigned int max_version;
        struct wined3d_shader_limits limits;
    }
    vs_limits[] =
    {
        /* min_version, max_version, sampler, constant_int, constant_float, constant_bool, packed_output, packed_input */
        {WINED3D_SHADER_VERSION(1, 0), WINED3D_SHADER_VERSION(1, 1), { 0,  0, 256,  0, 12,  0}},
        {WINED3D_SHADER_VERSION(2, 0), WINED3D_SHADER_VERSION(2, 1), { 0, 16, 256, 16, 12,  0}},
        /* DX10 cards on Windows advertise a D3D9 constant limit of 256
         * even though they are capable of supporting much more (GL
         * drivers advertise 1024). d3d9.dll and d3d8.dll clamp the
         * wined3d-advertised maximum. Clamp the constant limit for <= 3.0
         * shaders to 256. */
        {WINED3D_SHADER_VERSION(3, 0), WINED3D_SHADER_VERSION(3, 0), { 4, 16, 256, 16, 12,  0}},
        {WINED3D_SHADER_VERSION(4, 0), WINED3D_SHADER_VERSION(4, 0), {16,  0,   0,  0, 16,  0}},
        {WINED3D_SHADER_VERSION(4, 1), WINED3D_SHADER_VERSION(5, 0), {16,  0,   0,  0, 32,  0}},
        {0}
    },
    hs_limits[] =
    {
        /* min_version, max_version, sampler, constant_int, constant_float, constant_bool, packed_output, packet_input */
        {WINED3D_SHADER_VERSION(5, 0), WINED3D_SHADER_VERSION(5, 0), {16,  0,   0,  0, 32, 32}},
    },
    ds_limits[] =
    {
        /* min_version, max_version, sampler, constant_int, constant_float, constant_bool, packed_output, packet_input */
        {WINED3D_SHADER_VERSION(5, 0), WINED3D_SHADER_VERSION(5, 0), {16,  0,   0,  0, 32, 32}},
    },
    gs_limits[] =
    {
        /* min_version, max_version, sampler, constant_int, constant_float, constant_bool, packed_output, packed_input */
        {WINED3D_SHADER_VERSION(4, 0), WINED3D_SHADER_VERSION(4, 0), {16,  0,   0,  0, 32, 16}},
        {WINED3D_SHADER_VERSION(4, 1), WINED3D_SHADER_VERSION(5, 0), {16,  0,   0,  0, 32, 32}},
        {0}
    },
    ps_limits[] =
    {
        /* min_version, max_version, sampler, constant_int, constant_float, constant_bool, packed_output, packed_input */
        {WINED3D_SHADER_VERSION(1, 0), WINED3D_SHADER_VERSION(1, 3), { 4,  0,   8,  0,  0,  0}},
        {WINED3D_SHADER_VERSION(1, 4), WINED3D_SHADER_VERSION(1, 4), { 6,  0,   8,  0,  0,  0}},
        {WINED3D_SHADER_VERSION(2, 0), WINED3D_SHADER_VERSION(2, 0), {16,  0,  32,  0,  0,  0}},
        {WINED3D_SHADER_VERSION(2, 1), WINED3D_SHADER_VERSION(2, 1), {16, 16,  32, 16,  0,  0}},
        {WINED3D_SHADER_VERSION(3, 0), WINED3D_SHADER_VERSION(3, 0), {16, 16, 224, 16,  0, 10}},
        {WINED3D_SHADER_VERSION(4, 0), WINED3D_SHADER_VERSION(5, 0), {16,  0,   0,  0,  0, 32}},
        {0}
    },
    cs_limits[] =
    {
        /* min_version, max_version, sampler, constant_int, constant_float, constant_bool, packed_output, packed_input */
        {WINED3D_SHADER_VERSION(5, 0), WINED3D_SHADER_VERSION(5, 0), {16,  0,   0,  0,  0,  0}},
    };
    const struct limits_entry *limits_array;
    DWORD shader_version = WINED3D_SHADER_VERSION(shader->reg_maps.shader_version.major,
            shader->reg_maps.shader_version.minor);
    int i = 0;

    switch (shader->reg_maps.shader_version.type)
    {
        default:
            FIXME("Unexpected shader type %u found.\n", shader->reg_maps.shader_version.type);
            /* Fall-through. */
        case WINED3D_SHADER_TYPE_VERTEX:
            limits_array = vs_limits;
            break;
        case WINED3D_SHADER_TYPE_HULL:
            limits_array = hs_limits;
            break;
        case WINED3D_SHADER_TYPE_DOMAIN:
            limits_array = ds_limits;
            break;
        case WINED3D_SHADER_TYPE_GEOMETRY:
            limits_array = gs_limits;
            break;
        case WINED3D_SHADER_TYPE_PIXEL:
            limits_array = ps_limits;
            break;
        case WINED3D_SHADER_TYPE_COMPUTE:
            limits_array = cs_limits;
            break;
    }

    while (limits_array[i].min_version && limits_array[i].min_version <= shader_version)
    {
        if (shader_version <= limits_array[i].max_version)
        {
            shader->limits = &limits_array[i].limits;
            break;
        }
        ++i;
    }
    if (!shader->limits)
    {
        FIXME("Unexpected shader version \"%u.%u\" (shader type %u).\n",
                shader->reg_maps.shader_version.major,
                shader->reg_maps.shader_version.minor,
                shader->reg_maps.shader_version.type);
        shader->limits = &limits_array[max(0, i - 1)].limits;
    }
}

/* WINESKIN: records the input registers an operand reads (wined3d_vs_attrib_location). */
static void shader_record_input_operand(struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_register *reg)
{
    if (reg->type != WINED3DSPR_INPUT)
        return;
    if (reg->idx[0].rel_addr || reg->idx[0].offset >= 32)
        reg_maps->input_registers_read = ~0u;
    else
        reg_maps->input_registers_read |= 1u << reg->idx[0].offset;
}

/* WINESKIN: an index absent from a register has offset ~0u and an unset rel_addr. */
static void shader_record_input_read(struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_register *reg, BOOL operand)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(reg->idx); ++i)
    {
        if (reg->idx[i].offset != ~0u && reg->idx[i].rel_addr)
            shader_record_input_operand(reg_maps, &reg->idx[i].rel_addr->reg);
    }
    if (operand)
        shader_record_input_operand(reg_maps, reg);
}

/* WINESKIN: the components of an input register a source operand reads (wined3d_shader_reg_maps.input_components):
 * those its swizzle selects, all of every input register for relative addressing. */
static void shader_record_input_components(struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_src_param *src)
{
    unsigned int i, components = 0;

    if (src->reg.type != WINED3DSPR_INPUT)
        return;
    if (src->reg.idx[0].rel_addr)
    {
        memset(reg_maps->input_components, 0xf, sizeof(reg_maps->input_components));
        return;
    }
    if (src->reg.idx[0].offset >= ARRAY_SIZE(reg_maps->input_components))
        return;
    for (i = 0; i < 4; ++i)
        components |= 1u << ((src->swizzle >> (2 * i)) & 3);
    reg_maps->input_components[src->reg.idx[0].offset] |= components;
}

/* WINESKIN: see struct wined3d_shader_indexable_temp. */
static void shader_record_indexable_temp_write(struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_dst_param *dst)
{
    const struct wined3d_shader_register *reg = &dst->reg;
    struct wined3d_shader_indexable_temp *temp;

    if (reg->type != WINED3DSPR_IDXTEMP)
        return;
    LIST_FOR_EACH_ENTRY(temp, &reg_maps->indexable_temps, struct wined3d_shader_indexable_temp, entry)
    {
        if (temp->register_idx != reg->idx[0].offset)
            continue;
        temp->written_mask |= dst->write_mask & WINED3DSP_WRITEMASK_ALL;
        if (reg->idx[1].rel_addr || reg->idx[1].offset >= temp->register_size)
            temp->indexed_writes = true;
    }
}

static BOOL shader_record_register_usage(struct wined3d_shader *shader, struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_register *reg, enum wined3d_shader_type shader_type, unsigned int constf_size)
{
    switch (reg->type)
    {
        case WINED3DSPR_TEXTURE: /* WINED3DSPR_ADDR */
            if (shader_type == WINED3D_SHADER_TYPE_PIXEL)
                reg_maps->texcoord |= 1u << reg->idx[0].offset;
            else
                reg_maps->address |= 1u << reg->idx[0].offset;
            break;

        case WINED3DSPR_TEMP:
            reg_maps->temporary |= 1u << reg->idx[0].offset;
            break;

        case WINED3DSPR_INPUT:
            if (reg->idx[0].rel_addr)
                reg_maps->input_rel_addressing = 1;
            if (shader_type == WINED3D_SHADER_TYPE_PIXEL)
            {
                /* If relative addressing is used, we must assume that all
                 * registers are used. Even if it is a construct like v3[aL],
                 * we can't assume that v0, v1 and v2 aren't read because aL
                 * can be negative. */
                if (reg->idx[0].rel_addr)
                    shader->u.ps.input_reg_used = ~0u;
                else
                    shader->u.ps.input_reg_used |= 1u << reg->idx[0].offset;
            }
            else
            {
                reg_maps->input_registers |= 1u << reg->idx[0].offset;
            }
            break;

        case WINED3DSPR_RASTOUT:
            if (reg->idx[0].offset == 1)
                reg_maps->fog = 1;
            if (reg->idx[0].offset == 2)
                reg_maps->point_size = 1;
            break;

        case WINED3DSPR_MISCTYPE:
            if (shader_type == WINED3D_SHADER_TYPE_PIXEL)
            {
                if (!reg->idx[0].offset)
                    reg_maps->vpos = 1;
                else if (reg->idx[0].offset == 1)
                    reg_maps->usesfacing = 1;
            }
            break;

        case WINED3DSPR_CONST:
            if (reg->idx[0].rel_addr)
            {
                if (reg->idx[0].offset < reg_maps->min_rel_offset)
                    reg_maps->min_rel_offset = reg->idx[0].offset;
                if (reg->idx[0].offset > reg_maps->max_rel_offset)
                    reg_maps->max_rel_offset = reg->idx[0].offset;
                reg_maps->usesrelconstF = TRUE;
            }
            else
            {
                if (reg->idx[0].offset >= min(shader->limits->constant_float, constf_size))
                {
                    WARN("Shader using float constant %u which is not supported.\n", reg->idx[0].offset);
                    return FALSE;
                }
                else
                {
                    wined3d_insert_bits(reg_maps->constf, reg->idx[0].offset, 1, 0x1);
                }
            }
            break;

        case WINED3DSPR_CONSTINT:
            if (reg->idx[0].offset >= shader->limits->constant_int)
            {
                WARN("Shader using integer constant %u which is not supported.\n", reg->idx[0].offset);
                return FALSE;
            }
            else
            {
                reg_maps->integer_constants |= (1u << reg->idx[0].offset);
            }
            break;

        case WINED3DSPR_CONSTBOOL:
            if (reg->idx[0].offset >= shader->limits->constant_bool)
            {
                WARN("Shader using bool constant %u which is not supported.\n", reg->idx[0].offset);
                return FALSE;
            }
            else
            {
                reg_maps->boolean_constants |= (1u << reg->idx[0].offset);
            }
            break;

        case WINED3DSPR_COLOROUT:
            reg_maps->rt_mask |= (1u << reg->idx[0].offset);
            break;

        case WINED3DSPR_OUTCONTROLPOINT:
            reg_maps->vocp = 1;
            break;

        case WINED3DSPR_SAMPLEMASK:
            reg_maps->sample_mask = 1;
            break;

        case WINED3DSPR_STENCILREF:
            reg_maps->stencil_ref = 1;
            break;

        /* WINESKIN: a constant buffer read at a computed index is indexed dynamically, whatever its
         * declaration says (cb_uniforms_gl.c): a compiler may declare it immediately indexed (Chromium's
         * gradient shaders, which pick a gradient interval's scale and bias by index). */
        case WINED3DSPR_CONSTBUFFER:
            if (reg->idx[1].rel_addr && reg->idx[0].offset < WINED3D_MAX_CBS)
                wined3d_bitmap_set(&reg_maps->cb_dynamic_map, reg->idx[0].offset);
            break;

        default:
            TRACE("Not recording register of type %#x and [%#x][%#x].\n",
                    reg->type, reg->idx[0].offset, reg->idx[1].offset);
            break;
    }
    return TRUE;
}

static void shader_record_sample(struct wined3d_shader_reg_maps *reg_maps,
        unsigned int resource_idx, unsigned int sampler_idx, unsigned int bind_idx)
{
    struct wined3d_shader_sampler_map_entry *entries, *entry;
    struct wined3d_shader_sampler_map *map;
    unsigned int i;

    map = &reg_maps->sampler_map;
    entries = map->entries;
    for (i = 0; i < map->count; ++i)
    {
        if (entries[i].resource_idx == resource_idx && entries[i].sampler_idx == sampler_idx)
            return;
    }

    if (!map->size)
    {
        if (!(entries = calloc(4, sizeof(*entries))))
        {
            ERR("Failed to allocate sampler map entries.\n");
            return;
        }
        map->size = 4;
        map->entries = entries;
    }
    else if (map->count == map->size)
    {
        size_t new_size = map->size * 2;

        if (sizeof(*entries) * new_size <= sizeof(*entries) * map->size
                || !(entries = realloc(entries, sizeof(*entries) * new_size)))
        {
            ERR("Failed to resize sampler map entries.\n");
            return;
        }
        map->size = new_size;
        map->entries = entries;
    }

    entry = &entries[map->count++];
    entry->resource_idx = resource_idx;
    entry->sampler_idx = sampler_idx;
    entry->bind_idx = bind_idx;
    entry->not_plain = 0; /* WINESKIN */
}

/* WINESKIN: see struct wined3d_shader_sampler_map_entry */
static void shader_mark_sample_not_plain(struct wined3d_shader_reg_maps *reg_maps,
        unsigned int resource_idx, unsigned int sampler_idx)
{
    struct wined3d_shader_sampler_map *map = &reg_maps->sampler_map;
    unsigned int i;

    for (i = 0; i < map->count; ++i)
    {
        if (map->entries[i].resource_idx == resource_idx && map->entries[i].sampler_idx == sampler_idx)
            map->entries[i].not_plain = 1;
    }
}

static unsigned int get_instr_extra_regcount(enum WINED3D_SHADER_INSTRUCTION_HANDLER instr, unsigned int param)
{
    switch (instr)
    {
        case WINED3DSIH_M4x4:
        case WINED3DSIH_M3x4:
            return param == 1 ? 3 : 0;

        case WINED3DSIH_M4x3:
        case WINED3DSIH_M3x3:
            return param == 1 ? 2 : 0;

        case WINED3DSIH_M3x2:
            return param == 1 ? 1 : 0;

        default:
            return 0;
    }
}

static HRESULT shader_reg_maps_add_tgsm(struct wined3d_shader_reg_maps *reg_maps,
        unsigned int register_idx, unsigned int size, unsigned int stride)
{
    struct wined3d_shader_tgsm *tgsm;

    if (register_idx >= MAX_TGSM_REGISTERS)
    {
        ERR("Invalid TGSM register index %u.\n", register_idx);
        return S_OK;
    }
    if (reg_maps->shader_version.type != WINED3D_SHADER_TYPE_COMPUTE)
    {
        FIXME("TGSM declarations are allowed only in compute shaders.\n");
        return S_OK;
    }

    if (!wined3d_array_reserve((void **)&reg_maps->tgsm, &reg_maps->tgsm_capacity,
            register_idx + 1, sizeof(*reg_maps->tgsm)))
        return E_OUTOFMEMORY;

    reg_maps->tgsm_count = max(register_idx + 1, reg_maps->tgsm_count);
    tgsm = &reg_maps->tgsm[register_idx];
    tgsm->size = size;
    tgsm->stride = stride;
    return S_OK;
}

static HRESULT shader_record_shader_phase(struct wined3d_shader *shader,
        struct wined3d_shader_phase **current_phase, const struct wined3d_shader_instruction *ins,
        const DWORD *current_instruction_ptr, const DWORD *previous_instruction_ptr)
{
    struct wined3d_shader_phase *phase;

    if ((phase = *current_phase))
    {
        phase->end = previous_instruction_ptr;
        *current_phase = NULL;
    }

    if (shader->reg_maps.shader_version.type != WINED3D_SHADER_TYPE_HULL)
    {
        ERR("Unexpected shader type %s.\n", debug_shader_type(shader->reg_maps.shader_version.type));
        return E_FAIL;
    }

    switch (ins->handler_idx)
    {
        case WINED3DSIH_HS_CONTROL_POINT_PHASE:
            if (shader->u.hs.phases.control_point)
            {
                FIXME("Multiple control point phases.\n");
                free(shader->u.hs.phases.control_point);
            }
            if (!(shader->u.hs.phases.control_point = calloc(1, sizeof(*shader->u.hs.phases.control_point))))
                return E_OUTOFMEMORY;
            phase = shader->u.hs.phases.control_point;
            break;
        case WINED3DSIH_HS_FORK_PHASE:
            if (!wined3d_array_reserve((void **)&shader->u.hs.phases.fork,
                    &shader->u.hs.phases.fork_size, shader->u.hs.phases.fork_count + 1,
                    sizeof(*shader->u.hs.phases.fork)))
                return E_OUTOFMEMORY;
            phase = &shader->u.hs.phases.fork[shader->u.hs.phases.fork_count++];
            break;
        case WINED3DSIH_HS_JOIN_PHASE:
            if (!wined3d_array_reserve((void **)&shader->u.hs.phases.join,
                    &shader->u.hs.phases.join_size, shader->u.hs.phases.join_count + 1,
                    sizeof(*shader->u.hs.phases.join)))
                return E_OUTOFMEMORY;
            phase = &shader->u.hs.phases.join[shader->u.hs.phases.join_count++];
            break;
        default:
            ERR("Unexpected opcode %s.\n", debug_d3dshaderinstructionhandler(ins->handler_idx));
            return E_FAIL;
    }

    phase->start = current_instruction_ptr;
    *current_phase = phase;

    return WINED3D_OK;
}

static HRESULT shader_calculate_clip_or_cull_distance_mask(
        const struct wined3d_shader_signature_element *e, unsigned int *mask)
{
    /* Clip and cull distances are packed in 4 component registers. 0 and 1 are
     * the only allowed semantic indices.
     */
    if (e->semantic_idx >= WINED3D_MAX_CLIP_DISTANCES / 4)
    {
        *mask = 0;
        WARN("Invalid clip/cull distance index %u.\n", e->semantic_idx);
        return WINED3DERR_INVALIDCALL;
    }

    *mask = (e->mask & WINED3DSP_WRITEMASK_ALL) << (4 * e->semantic_idx);
    return WINED3D_OK;
}

static void wined3d_insert_interpolation_mode(uint32_t *packed_interpolation_mode,
        unsigned int register_idx, enum wined3d_shader_interpolation_mode mode)
{
    if (mode > WINED3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE)
        FIXME("Unexpected interpolation mode %#x.\n", mode);

    wined3d_insert_bits(packed_interpolation_mode,
            register_idx * WINED3D_PACKED_INTERPOLATION_BIT_COUNT, WINED3D_PACKED_INTERPOLATION_BIT_COUNT, mode);
}

static HRESULT shader_scan_output_signature(struct wined3d_shader *shader)
{
    const struct wined3d_shader_signature *output_signature = &shader->output_signature;
    struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    unsigned int i;
    HRESULT hr;

    for (i = 0; i < output_signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &output_signature->elements[i];
        unsigned int mask;

        reg_maps->output_registers |= 1u << e->register_idx;
        if (e->sysval_semantic == WINED3D_SV_CLIP_DISTANCE)
        {
            if (FAILED(hr = shader_calculate_clip_or_cull_distance_mask(e, &mask)))
                return hr;
            reg_maps->clip_distance_mask |= mask;
        }
        else if (e->sysval_semantic == WINED3D_SV_CULL_DISTANCE)
        {
            if (FAILED(hr = shader_calculate_clip_or_cull_distance_mask(e, &mask)))
                return hr;
            reg_maps->cull_distance_mask |= mask;
        }
        else if (e->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX)
        {
            reg_maps->viewport_array = 1;
        }
        else if (e->sysval_semantic == WINED3D_SV_RENDER_TARGET_ARRAY_INDEX) /* WINESKIN */
        {
            reg_maps->render_target_array = 1;
        }
    }

    return WINED3D_OK;
}

/* Note that this does not count the loop register as an address register. */
/* WINESKIN: follows what a pixel shader's first temporary registers hold as
 * far as moves of constants and of the primitive ID tell, to learn which
 * layers the shader's stores into a texture view go to
 * (wined3d_shader_reg_maps.uav_store_mode). What is known is dropped wherever
 * control flow joins. */
struct uav_store_tracker
{
    uint8_t kinds[64 * 4];
    uint32_t values[64 * 4];
    unsigned int primitive_id_register;
    bool failed;
};

static void uav_store_tracker_source(const struct uav_store_tracker *tracker,
        const struct wined3d_shader_src_param *src, unsigned int component, uint8_t *kind, uint32_t *value)
{
    unsigned int src_component = (src->swizzle >> (2 * component)) & 3;
    unsigned int idx;

    *kind = WINED3D_UAV_STORE_ANY;
    *value = 0;
    if (src->modifiers)
        return;
    switch (src->reg.type)
    {
        case WINED3DSPR_IMMCONST:
            *kind = WINED3D_UAV_STORE_CONST;
            *value = src->reg.u.immconst_data[src->reg.immconst_type == WINED3D_IMMCONST_SCALAR ? 0 : src_component];
            break;

        case WINED3DSPR_PRIMID:
            *kind = WINED3D_UAV_STORE_PRIMITIVE_ID;
            break;

        case WINED3DSPR_INPUT:
            if (!src->reg.idx[0].rel_addr && src->reg.idx[0].offset == tracker->primitive_id_register)
                *kind = WINED3D_UAV_STORE_PRIMITIVE_ID;
            break;

        case WINED3DSPR_TEMP:
            if ((idx = src->reg.idx[0].offset * 4 + src_component) < ARRAY_SIZE(tracker->kinds)
                    && tracker->kinds[idx] != WINED3D_UAV_STORE_NONE)
            {
                *kind = tracker->kinds[idx];
                *value = tracker->values[idx];
            }
            break;

        default:
            break;
    }
}

/* WINESKIN: typed temporaries. A temporary register of a shader of model 4 or later (except hull shaders,
 * whose phases declare their own) gets the GLSL type its instructions use most, float, int or uint
 * (wined3d_shader_reg_maps.temp_types), so that they read and write it without bit casts. Signed operands of
 * instructions that don't depend on the sign count as unsigned (wined3d_shader_instruction_sign_agnostic()). Copies (mov, movc,
 * swapc) take the type of the register they write, so they don't count. A register that an instruction with a
 * destination modifier writes, or a copy with a source modifier, or one of another data type, stays a float, and so does a
 * register a branch tests (if, breakc, continuec, retc, callnz, discard): NVIDIA's GLSL compiler on 10.9 drops the
 * writes of an if's branch, when an if inside it breaks out of a loop, if the outer condition is an integer comparison held
 * in a uint or int variable, and gets it right when the condition is a float's bits (vkd3d's return.shader_test, an early
 * return inside a nested if; ~/WineskinTests/lisde-sky/retglsl2.c). Apple's GLSL compiler
 * spends time quadratic in a program's operations, and each cast is one: an emulator's shaders of 26,000
 * integer statements took minutes to link. Off with WINESKIN_NO_INT_TEMPS=1. */
enum temp_vote {TEMP_VOTE_FLOAT, TEMP_VOTE_INT, TEMP_VOTE_UINT};

static bool shader_int_temps_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0)
    {
        const char *e = getenv("WINESKIN_NO_INT_TEMPS");

        enabled = !(e && *e && *e != '0');
    }
    return enabled;
}

static void shader_vote_temp_type(struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_register *reg, bool force_float, bool sign_agnostic)
{
    int *votes;
    unsigned int idx;

    if (reg->type != WINED3DSPR_TEMP || reg->idx[0].rel_addr || (idx = reg->idx[0].offset) >= reg_maps->temp_vote_count)
        return;
    votes = &reg_maps->temp_votes[idx * 3];
    if (votes[TEMP_VOTE_FLOAT] == INT_MAX)
        return;
    if (force_float)
    {
        votes[TEMP_VOTE_FLOAT] = INT_MAX;
        return;
    }
    switch (reg->data_type)
    {
        case WINED3D_DATA_INT:
            ++votes[sign_agnostic ? TEMP_VOTE_UINT : TEMP_VOTE_INT];
            break;
        case WINED3D_DATA_UINT:
            ++votes[TEMP_VOTE_UINT];
            break;
        case WINED3D_DATA_FLOAT:
        case WINED3D_DATA_UNORM:
        case WINED3D_DATA_SNORM:
            ++votes[TEMP_VOTE_FLOAT];
            break;
        default:
            votes[TEMP_VOTE_FLOAT] = INT_MAX;
            break;
    }
}

static void shader_track_temp_types(struct wined3d_shader_reg_maps *reg_maps, const struct wined3d_shader_instruction *ins)
{
    bool sign_agnostic = wined3d_shader_instruction_sign_agnostic(ins->handler_idx);
    unsigned int i;

    if (ins->handler_idx == WINED3DSIH_DCL_TEMPS)
    {
        if (!reg_maps->temp_votes && ins->declaration.count
                && (reg_maps->temp_votes = calloc(ins->declaration.count * 3, sizeof(*reg_maps->temp_votes))))
            reg_maps->temp_vote_count = ins->declaration.count;
        return;
    }
    if (!reg_maps->temp_votes)
        return;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_IF:
        case WINED3DSIH_IFC:
        case WINED3DSIH_BREAKC:
        case WINED3DSIH_BREAKP:
        case WINED3DSIH_CONTINUEP:
        case WINED3DSIH_RETP:
        case WINED3DSIH_CALLNZ:
        case WINED3DSIH_TEXKILL:
            for (i = 0; i < ins->src_count; ++i)
                shader_vote_temp_type(reg_maps, &ins->src[i].reg, true, false);
            return;
        default:
            break;
    }
    for (i = 0; i < ins->src_count; ++i)
    {
        /* The values a copy moves take the type of its destination; a movc's condition is read as it is. */
        if ((ins->handler_idx == WINED3DSIH_MOV || ins->handler_idx == WINED3DSIH_SWAPC
                || (ins->handler_idx == WINED3DSIH_MOVC && i)))
            continue;
        shader_vote_temp_type(reg_maps, &ins->src[i].reg, false, sign_agnostic);
    }
    if (ins->handler_idx == WINED3DSIH_MOV || ins->handler_idx == WINED3DSIH_MOVC || ins->handler_idx == WINED3DSIH_SWAPC)
    {
        bool float_copy = false;

        /* A copy with a modifier is float arithmetic: a destination modifier saturates a float, and a source
         * modifier negates a float or takes its absolute value, which an integer operation on the register's
         * bits does not give (Sable writes "mov r3.xyw, -cb0[0].xyy" into a register its comparisons make
         * unsigned). */
        for (i = 0; i < ins->src_count; ++i)
            if (ins->src[i].modifiers && (ins->handler_idx == WINED3DSIH_MOV || i))
                float_copy = true;
        for (i = 0; i < ins->dst_count; ++i)
            if (ins->dst[i].modifiers || float_copy)
                shader_vote_temp_type(reg_maps, &ins->dst[i].reg, true, false);
        return;
    }
    /* A "precise" result goes through a float temporary whose bits the register takes in its type
     * (shader_glsl_add_instruction_modifiers()); a destination modifier keeps the register a float. */
    for (i = 0; i < ins->dst_count; ++i)
        shader_vote_temp_type(reg_maps, &ins->dst[i].reg, !!ins->dst[i].modifiers, sign_agnostic);
}

/* WINESKIN: whether source "src_idx" of an instruction is a constant that a sum of one to three components adds, and
 * which. NVIDIA's GLSL compiler on 10.9 joins such sums of products by constants into one multiply-add of four
 * components with both sets of constants, and loses or exchanges some of the added ones: a vector written in pieces
 * ("o0.x = r1.y * 0.9 + 0.1; o0.y = r1.x * 0.7 + 0.2; ...", which code compiled for shader model 6 is full of) is
 * wrong in up to three of four random programs of some shapes, a vector written by one instruction in none. With the added constants in
 * uniforms, whose values the compiler can't see, none is wrong (~/WineskinTests/twostep: madall.c, madrule.c). */
bool wined3d_shader_sum_constant(const struct wined3d_shader *shader, const struct wined3d_shader_instruction *ins,
        unsigned int src_idx, struct wined3d_shader_sum_constant *constant)
{
    const struct wined3d_shader_src_param *src;
    const struct wined3d_shader_lconst *lconst;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_ADD:
        case WINED3DSIH_SUB:
            break;
        case WINED3DSIH_MAD:
            if (src_idx != 2)
                return false;
            break;
        default:
            return false;
    }
    if (!ins->dst_count || src_idx >= ins->src_count
            || (ins->dst[0].write_mask & WINED3DSP_WRITEMASK_ALL) == WINED3DSP_WRITEMASK_ALL)
        return false;

    src = &ins->src[src_idx];
    memset(constant, 0, sizeof(*constant));
    if (src->reg.type == WINED3DSPR_IMMCONST && src->reg.data_type == WINED3D_DATA_FLOAT)
    {
        constant->scalar = src->reg.immconst_type == WINED3D_IMMCONST_SCALAR;
        memcpy(constant->value, src->reg.u.immconst_data,
                (constant->scalar ? 1 : 4) * sizeof(*constant->value));
    }
    else if (src->reg.type == WINED3DSPR_CONST && !src->reg.idx[0].rel_addr)
    {
        LIST_FOR_EACH_ENTRY(lconst, &shader->constantsF, struct wined3d_shader_lconst, entry)
        {
            if (lconst->idx == src->reg.idx[0].offset)
                break;
        }
        if (&lconst->entry == &shader->constantsF)
            return false;
        memcpy(constant->value, lconst->value, sizeof(constant->value));
    }
    else
    {
        return false;
    }
    /* adding 0 is no sum to the compiler */
    return constant->value[0] || constant->value[1] || constant->value[2] || constant->value[3];
}

/* WINESKIN: the most uniforms a shader's sums take. Shaders before version 4 have their constants in uniforms, of which a
 * program's vertex and fragment shader should not have more than 512 together (cb_uniforms_gl.c). */
#define MAX_SUM_CONSTANTS       48
#define MAX_SUM_CONSTANTS_SM3   16

static void shader_track_sum_constants(const struct wined3d_shader *shader, struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_instruction *ins)
{
    struct wined3d_shader_sum_constant constant;
    unsigned int i, j;

    for (i = 0; i < min(ins->src_count, 3); ++i)
    {
        if (!wined3d_shader_sum_constant(shader, ins, i, &constant))
            continue;
        for (j = 0; j < reg_maps->sum_constant_count; ++j)
        {
            if (!memcmp(&reg_maps->sum_constants[j], &constant, sizeof(constant)))
                break;
        }
        if (j < reg_maps->sum_constant_count)
            continue;
        if (j >= (reg_maps->shader_version.major < 4 ? MAX_SUM_CONSTANTS_SM3 : MAX_SUM_CONSTANTS)
                || !wined3d_array_reserve((void **)&reg_maps->sum_constants, &reg_maps->sum_constants_size, j + 1,
                sizeof(*reg_maps->sum_constants)))
        {
            reg_maps->sum_constants_left_out = true;
            continue;
        }
        reg_maps->sum_constants[reg_maps->sum_constant_count++] = constant;
    }
}

/* WINESKIN: turns the votes into wined3d_shader_reg_maps.temp_types. */
static void shader_finish_temp_types(struct wined3d_shader_reg_maps *reg_maps)
{
    unsigned int i;

    if (!reg_maps->temp_votes)
        return;
    for (i = 0; i < reg_maps->temp_vote_count; ++i)
    {
        const int *votes = &reg_maps->temp_votes[i * 3];
        enum wined3d_data_type type;

        if (votes[TEMP_VOTE_FLOAT] == INT_MAX
                || (votes[TEMP_VOTE_FLOAT] >= votes[TEMP_VOTE_INT] && votes[TEMP_VOTE_FLOAT] >= votes[TEMP_VOTE_UINT]))
            continue;
        type = votes[TEMP_VOTE_INT] >= votes[TEMP_VOTE_UINT] ? WINED3D_DATA_INT : WINED3D_DATA_UINT;
        if (!reg_maps->temp_types && !(reg_maps->temp_types = calloc(reg_maps->temp_vote_count,
                sizeof(*reg_maps->temp_types))))
            break;
        reg_maps->temp_types[i] = type;
    }
    free(reg_maps->temp_votes);
    reg_maps->temp_votes = NULL;
}

/* WINESKIN: the control flow an instruction is in, innermost last, for the switches the GLSL backend
 * writes as a loop (wined3d_shader_reg_maps.written_switches): those that a break inside an if, or a
 * conditional break, leaves. */
struct switch_break_tracker
{
    enum {SWITCH_TRACK_IF, SWITCH_TRACK_LOOP, SWITCH_TRACK_SWITCH} kinds[32];
    unsigned int switches[32];
    unsigned int depth, switch_count;
};

static void shader_track_switch_breaks(struct switch_break_tracker *tracker,
        struct wined3d_shader_reg_maps *reg_maps, const struct wined3d_shader_instruction *ins)
{
    unsigned int i;

    switch (ins->handler_idx)
    {
        case WINED3DSIH_IF:
        case WINED3DSIH_IFC:
        case WINED3DSIH_LOOP:
        case WINED3DSIH_REP:
        case WINED3DSIH_SWITCH:
            if (tracker->depth < ARRAY_SIZE(tracker->kinds))
            {
                tracker->kinds[tracker->depth] = ins->handler_idx == WINED3DSIH_SWITCH ? SWITCH_TRACK_SWITCH
                        : ins->handler_idx == WINED3DSIH_IF || ins->handler_idx == WINED3DSIH_IFC
                        ? SWITCH_TRACK_IF : SWITCH_TRACK_LOOP;
                tracker->switches[tracker->depth] = tracker->switch_count;
            }
            ++tracker->depth;
            if (ins->handler_idx == WINED3DSIH_SWITCH)
                ++tracker->switch_count;
            break;

        case WINED3DSIH_ENDIF:
        case WINED3DSIH_ENDLOOP:
        case WINED3DSIH_ENDREP:
        case WINED3DSIH_ENDSWITCH:
            if (tracker->depth)
                --tracker->depth;
            break;

        case WINED3DSIH_BREAK:
        case WINED3DSIH_BREAKC:
        case WINED3DSIH_BREAKP:
            for (i = min(tracker->depth, ARRAY_SIZE(tracker->kinds)); i; --i)
            {
                if (tracker->kinds[i - 1] == SWITCH_TRACK_LOOP)
                    break;
                if (tracker->kinds[i - 1] == SWITCH_TRACK_SWITCH)
                {
                    if ((ins->handler_idx != WINED3DSIH_BREAK || i < tracker->depth) && tracker->switches[i - 1] < 64)
                        reg_maps->written_switches |= (UINT64)1 << tracker->switches[i - 1];
                    break;
                }
            }
            break;

        default:
            break;
    }
}

/* WINESKIN: the 2D texture views of typed loads and stores and atomics
 * (wined3d_shader_reg_maps.nvfp_texture_uav_mask). An atomic that returns
 * its result has the view in dst[1]; imm_atomic_consume, in that range of
 * opcodes, has one destination and a counter of a buffer view. */
static void shader_track_nvfp_texture_uav(struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_instruction *ins)
{
    unsigned int idx;

    if (WINED3DSIH_ATOMIC_AND <= ins->handler_idx && ins->handler_idx <= WINED3DSIH_ATOMIC_XOR)
    {
        idx = ins->dst[0].reg.idx[0].offset;
        if (!ins->dst[0].reg.idx[0].rel_addr && idx < MAX_UNORDERED_ACCESS_VIEWS
                && reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
            reg_maps->nvfp_texture_uav_mask |= (uint64_t)1 << idx;
    }
    else if (WINED3DSIH_IMM_ATOMIC_AND <= ins->handler_idx && ins->handler_idx <= WINED3DSIH_IMM_ATOMIC_XOR
            && ins->handler_idx != WINED3DSIH_IMM_ATOMIC_CONSUME)
    {
        idx = ins->dst[1].reg.idx[0].offset;
        if (!ins->dst[1].reg.idx[0].rel_addr && idx < MAX_UNORDERED_ACCESS_VIEWS
                && reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
            reg_maps->nvfp_texture_uav_mask |= (uint64_t)1 << idx;
    }
    else if (ins->handler_idx == WINED3DSIH_STORE_UAV_TYPED)
    {
        idx = ins->dst[0].reg.idx[0].offset;
        if (!ins->dst[0].reg.idx[0].rel_addr && idx < MAX_UNORDERED_ACCESS_VIEWS)
        {
            if (reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
                reg_maps->nvfp_texture_uav_mask |= (uint64_t)1 << idx;
            else if (reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_BUFFER)
                reg_maps->nvfp_typed_store_mask |= (uint64_t)1 << idx;
        }
    }
    else if (ins->handler_idx == WINED3DSIH_LD_UAV_TYPED)
    {
        idx = ins->src[1].reg.idx[0].offset;
        if (!ins->src[1].reg.idx[0].rel_addr && idx < MAX_UNORDERED_ACCESS_VIEWS
                && reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
            reg_maps->nvfp_texture_uav_mask |= (uint64_t)1 << idx;
    }
}

static void shader_track_uav_store(struct uav_store_tracker *tracker, struct wined3d_shader_reg_maps *reg_maps,
        const struct wined3d_shader_instruction *ins)
{
    unsigned int i, c, idx;
    uint32_t value[4];
    uint8_t kind[4];

    shader_track_nvfp_texture_uav(reg_maps, ins);

    switch (ins->handler_idx)
    {
        case WINED3DSIH_DCL_INPUT_PS_SGV:
            if (ins->declaration.register_semantic.sysval_semantic == WINED3D_SIV_PRIMITIVE_ID)
            {
                tracker->primitive_id_register = ins->declaration.register_semantic.reg.reg.idx[0].offset;
                reg_maps->primitive_id_input = 1;
            }
            return;

        case WINED3DSIH_CALL:
        case WINED3DSIH_CALLNZ:
        case WINED3DSIH_CASE:
        case WINED3DSIH_DEFAULT:
        case WINED3DSIH_ELSE:
        case WINED3DSIH_ENDIF:
        case WINED3DSIH_ENDLOOP:
        case WINED3DSIH_ENDREP:
        case WINED3DSIH_ENDSWITCH:
        case WINED3DSIH_LABEL:
        case WINED3DSIH_LOOP:
        case WINED3DSIH_REP:
            memset(tracker->kinds, 0, sizeof(tracker->kinds));
            return;

        case WINED3DSIH_STORE_UAV_TYPED:
            idx = ins->dst[0].reg.idx[0].offset;
            if (idx >= MAX_UNORDERED_ACCESS_VIEWS || tracker->failed)
                return;
            if (reg_maps->uav_store_mode != WINED3D_UAV_STORE_NONE && reg_maps->uav_store_idx != idx)
            {
                /* Stores into more than one view. */
                tracker->failed = true;
                reg_maps->uav_store_mode = WINED3D_UAV_STORE_NONE;
                return;
            }
            if (reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
            {
                kind[0] = WINED3D_UAV_STORE_CONST;
                value[0] = 0;
            }
            else if (reg_maps->uav_resource_info[idx].type == WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY)
            {
                uav_store_tracker_source(tracker, &ins->src[0], 2, &kind[0], &value[0]);
                if (kind[0] == WINED3D_UAV_STORE_CONST && value[0] >= 32)
                    kind[0] = WINED3D_UAV_STORE_ANY;
            }
            else
            {
                tracker->failed = true;
                reg_maps->uav_store_mode = WINED3D_UAV_STORE_NONE;
                return;
            }
            if (reg_maps->uav_store_mode != WINED3D_UAV_STORE_NONE && reg_maps->uav_store_mode != kind[0])
                kind[0] = WINED3D_UAV_STORE_ANY;
            reg_maps->uav_store_mode = kind[0];
            reg_maps->uav_store_idx = idx;
            if (kind[0] == WINED3D_UAV_STORE_CONST)
                reg_maps->uav_store_layers |= 1u << value[0];
            return;

        default:
            break;
    }

    for (i = 0; i < ins->dst_count; ++i)
    {
        const struct wined3d_shader_dst_param *dst = &ins->dst[i];

        if (dst->reg.type != WINED3DSPR_TEMP || dst->reg.idx[0].offset >= ARRAY_SIZE(tracker->kinds) / 4)
            continue;
        for (c = 0; c < 4; ++c)
        {
            kind[c] = WINED3D_UAV_STORE_ANY;
            value[c] = 0;
            if (ins->handler_idx == WINED3DSIH_MOV && !dst->modifiers && (dst->write_mask & (1u << c)))
                uav_store_tracker_source(tracker, &ins->src[0], c, &kind[c], &value[c]);
        }
        for (c = 0; c < 4; ++c)
        {
            if (!(dst->write_mask & (1u << c)))
                continue;
            tracker->kinds[dst->reg.idx[0].offset * 4 + c] = kind[c];
            tracker->values[dst->reg.idx[0].offset * 4 + c] = value[c];
        }
    }
}

static HRESULT shader_get_registers_used(struct wined3d_shader *shader, DWORD constf_size)
{
    struct wined3d_shader_signature_element input_signature_elements[max(MAX_ATTRIBS, MAX_REG_INPUT)];
    struct wined3d_shader_signature_element output_signature_elements[MAX_REG_OUTPUT];
    struct wined3d_shader_signature *output_signature = &shader->output_signature;
    struct wined3d_shader_signature *input_signature = &shader->input_signature;
    struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_frontend *fe = shader->frontend;
    unsigned int cur_loop_depth = 0, max_loop_depth = 0;
    /* WINESKIN: the typed views stored to so far, and those loaded from in the current outermost loop. */
    uint64_t uav_stored = 0, uav_loop_loaded = 0;
    struct wined3d_shader_version shader_version;
    struct wined3d_shader_phase *phase = NULL;
    const DWORD *ptr, *prev_ins, *current_ins;
    void *fe_data = shader->frontend_data;
    struct uav_store_tracker uav_stores; /* WINESKIN */
    struct switch_break_tracker switch_breaks; /* WINESKIN */
    unsigned int i;
    HRESULT hr;

    memset(&uav_stores, 0, sizeof(uav_stores)); /* WINESKIN */
    memset(&switch_breaks, 0, sizeof(switch_breaks)); /* WINESKIN */
    uav_stores.primitive_id_register = ~0u;
    memset(reg_maps, 0, sizeof(*reg_maps));
    memset(input_signature_elements, 0, sizeof(input_signature_elements));
    memset(output_signature_elements, 0, sizeof(output_signature_elements));
    reg_maps->min_rel_offset = ~0U;
    list_init(&reg_maps->indexable_temps);

    fe->shader_read_header(fe_data, &ptr, &shader_version);
    prev_ins = current_ins = ptr;
    reg_maps->shader_version = shader_version;

    shader_set_limits(shader);

    if (!(reg_maps->constf = calloc(((min(shader->limits->constant_float, constf_size) + 31) / 32),
            sizeof(*reg_maps->constf))))
    {
        ERR("Failed to allocate constant map memory.\n");
        return E_OUTOFMEMORY;
    }

    while (!fe->shader_is_end(fe_data, &ptr))
    {
        struct wined3d_shader_instruction ins;

        current_ins = ptr;
        /* Fetch opcode. */
        fe->shader_read_instruction(fe_data, &ptr, &ins);

        /* Unhandled opcode, and its parameters. */
        if (ins.handler_idx == WINED3DSIH_TABLE_SIZE)
        {
            WARN("Encountered unrecognised or invalid instruction.\n");
            return WINED3DERR_INVALIDCALL;
        }

        if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL && shader_version.major >= 5) /* WINESKIN */
            shader_track_uav_store(&uav_stores, reg_maps, &ins);
        else if (shader_version.major >= 5) /* WINESKIN */
            shader_track_nvfp_texture_uav(reg_maps, &ins);
        if (shader_version.major >= 4) /* WINESKIN */
            shader_track_switch_breaks(&switch_breaks, reg_maps, &ins);
        if (shader_version.major >= 4 && shader_version.type != WINED3D_SHADER_TYPE_HULL
                && shader_int_temps_enabled()) /* WINESKIN */
            shader_track_temp_types(reg_maps, &ins);
        shader_track_sum_constants(shader, reg_maps, &ins); /* WINESKIN */

        /* Handle declarations. */
        if (ins.handler_idx == WINED3DSIH_DCL
                || ins.handler_idx == WINED3DSIH_DCL_UAV_TYPED)
        {
            struct wined3d_shader_semantic *semantic = &ins.declaration.semantic;
            unsigned int reg_idx = semantic->reg.reg.idx[0].offset;

            switch (semantic->reg.reg.type)
            {
                /* Mark input registers used. */
                case WINED3DSPR_INPUT:
                    if (reg_idx >= MAX_REG_INPUT)
                    {
                        ERR("Invalid input register index %u.\n", reg_idx);
                        break;
                    }
                    if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL && shader_version.major == 3
                            && semantic->usage == WINED3D_DECL_USAGE_POSITION && !semantic->usage_idx)
                        return WINED3DERR_INVALIDCALL;
                    reg_maps->input_registers |= 1u << reg_idx;
                    shader_signature_from_semantic(&input_signature_elements[reg_idx], semantic);
                    break;

                /* Vertex shader: mark 3.0 output registers used, save token. */
                case WINED3DSPR_OUTPUT:
                    if (reg_idx >= MAX_REG_OUTPUT)
                    {
                        ERR("Invalid output register index %u.\n", reg_idx);
                        break;
                    }
                    reg_maps->output_registers |= 1u << reg_idx;
                    shader_signature_from_semantic(&output_signature_elements[reg_idx], semantic);
                    if (semantic->usage == WINED3D_DECL_USAGE_FOG)
                        reg_maps->fog = 1;
                    if (semantic->usage == WINED3D_DECL_USAGE_PSIZE)
                        reg_maps->point_size = 1;
                    break;

                case WINED3DSPR_SAMPLER:
                    shader_record_sample(reg_maps, reg_idx, reg_idx, reg_idx);
                case WINED3DSPR_RESOURCE:
                    if (reg_idx >= ARRAY_SIZE(reg_maps->resource_info))
                    {
                        ERR("Invalid resource index %u.\n", reg_idx);
                        break;
                    }
                    reg_maps->resource_info[reg_idx].type = semantic->resource_type;
                    if (semantic->resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMS && semantic->sample_count == 1)
                        reg_maps->resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_TEXTURE_2D;
                    if (semantic->resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2DMSARRAY && semantic->sample_count == 1)
                        reg_maps->resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY;
                    reg_maps->resource_info[reg_idx].data_type = semantic->resource_data_type;
                    wined3d_bitmap_set(reg_maps->resource_map, reg_idx);
                    break;

                case WINED3DSPR_UAV:
                    if (reg_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
                    {
                        ERR("Invalid UAV resource index %u.\n", reg_idx);
                        break;
                    }
                    reg_maps->uav_resource_info[reg_idx].type = semantic->resource_type;
                    reg_maps->uav_resource_info[reg_idx].data_type = semantic->resource_data_type;
                    if (semantic->resource_type) /* WINESKIN */
                        reg_maps->uav_mask |= (uint64_t)1 << reg_idx;
                    if (ins.flags)
                        FIXME("Ignoring typed UAV flags %#x.\n", ins.flags);
                    break;

                default:
                    TRACE("Not recording DCL register type %#x.\n", semantic->reg.reg.type);
                    break;
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_CONSTANT_BUFFER)
        {
            struct wined3d_shader_register *reg = &ins.declaration.src.reg;
            if (reg->idx[0].offset >= WINED3D_MAX_CBS)
            {
                ERR("Invalid CB index %u.\n", reg->idx[0].offset);
            }
            else
            {
                reg_maps->cb_sizes[reg->idx[0].offset] = reg->idx[1].offset;
                wined3d_bitmap_set(&reg_maps->cb_map, reg->idx[0].offset);
                if (ins.flags & WINED3DSI_INDEXED_DYNAMIC) /* WINESKIN: see cb_uniforms_gl.c */
                    wined3d_bitmap_set(&reg_maps->cb_dynamic_map, reg->idx[0].offset);
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_GLOBAL_FLAGS)
        {
            if (ins.flags & WINED3DSGF_FORCE_EARLY_DEPTH_STENCIL)
            {
                if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
                    shader->u.ps.force_early_depth_stencil = TRUE;
                else
                    FIXME("Invalid instruction %#x for shader type %#x.\n",
                            ins.handler_idx, shader_version.type);
            }
            else
            {
                WARN("Ignoring global flags %#x.\n", ins.flags);
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_GS_INSTANCES)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY)
                shader->u.gs.instance_count = ins.declaration.count;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n",
                        ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_HS_FORK_PHASE_INSTANCE_COUNT
                || ins.handler_idx == WINED3DSIH_DCL_HS_JOIN_PHASE_INSTANCE_COUNT)
        {
            if (phase)
                phase->instance_count = ins.declaration.count;
            else
                FIXME("Instruction %s outside of shader phase.\n",
                        debug_d3dshaderinstructionhandler(ins.handler_idx));
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_IMMEDIATE_CONSTANT_BUFFER)
        {
            if (reg_maps->icb)
                FIXME("Multiple immediate constant buffers.\n");
            reg_maps->icb = ins.declaration.icb;
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_INDEXABLE_TEMP)
        {
            /* WINESKIN: a hull shader phase's indexable temporaries are the shader's: the phases run one
             * after another, and an x# declared by more than one of them is declared once, at the largest
             * size. */
            struct wined3d_shader_indexable_temp *reg, *existing = NULL;

            LIST_FOR_EACH_ENTRY(reg, &reg_maps->indexable_temps, struct wined3d_shader_indexable_temp, entry)
            {
                if (reg->register_idx == ins.declaration.indexable_temp.register_idx)
                    existing = reg;
            }
            if (existing)
            {
                existing->register_size = max(existing->register_size, ins.declaration.indexable_temp.register_size);
                existing->component_count = max(existing->component_count,
                        ins.declaration.indexable_temp.component_count);
            }
            else
            {
                if (!(reg = malloc(sizeof(*reg))))
                    return E_OUTOFMEMORY;

                *reg = ins.declaration.indexable_temp;
                reg->written_mask = 0;
                reg->indexed_writes = false;
                list_add_tail(&reg_maps->indexable_temps, &reg->entry);
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_INPUT_PRIMITIVE)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY)
                shader->u.gs.input_type = ins.declaration.primitive_type.type;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n",
                        ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_INPUT_PS)
        {
            unsigned int reg_idx = ins.declaration.dst.reg.idx[0].offset;
            if (reg_idx >= MAX_REG_INPUT)
            {
                ERR("Invalid register index %u.\n", reg_idx);
                break;
            }
            if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
                wined3d_insert_interpolation_mode(shader->u.ps.interpolation_mode, reg_idx, ins.flags);
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n",
                        ins.handler_idx, shader_version.type);
        }
        /* WINESKIN: system values a pixel shader reads from a varying (the render target or viewport
         * array index without ARB_fragment_layer_viewport, the primitive ID a geometry shader writes)
         * are integers: constant interpolation. */
        else if ((ins.handler_idx == WINED3DSIH_DCL_INPUT_PS_SGV || ins.handler_idx == WINED3DSIH_DCL_INPUT_PS_SIV)
                && shader_version.type == WINED3D_SHADER_TYPE_PIXEL
                && (ins.declaration.register_semantic.sysval_semantic == WINED3D_SIV_RENDER_TARGET_ARRAY_INDEX
                || ins.declaration.register_semantic.sysval_semantic == WINED3D_SIV_VIEWPORT_ARRAY_INDEX
                || ins.declaration.register_semantic.sysval_semantic == WINED3D_SIV_PRIMITIVE_ID)
                && ins.declaration.register_semantic.reg.reg.idx[0].offset < MAX_REG_INPUT)
        {
            wined3d_insert_interpolation_mode(shader->u.ps.interpolation_mode,
                    ins.declaration.register_semantic.reg.reg.idx[0].offset, WINED3DSIM_CONSTANT);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_INPUT_PS_SIV && shader_version.type == WINED3D_SHADER_TYPE_PIXEL
                && ins.declaration.register_semantic.sysval_semantic == WINED3D_SIV_POSITION
                && (ins.flags == WINED3DSIM_LINEAR_SAMPLE || ins.flags == WINED3DSIM_LINEAR_NOPERSPECTIVE_SAMPLE))
        {
            shader->u.ps.sample_position = TRUE; /* WINESKIN */
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_OUTPUT)
        {
            if (ins.declaration.dst.reg.type == WINED3DSPR_DEPTHOUT
                    || ins.declaration.dst.reg.type == WINED3DSPR_DEPTHOUTGE
                    || ins.declaration.dst.reg.type == WINED3DSPR_DEPTHOUTLE)
            {
                if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
                    shader->u.ps.depth_output = ins.declaration.dst.reg.type;
                else
                    FIXME("Invalid instruction %#x for shader type %#x.\n",
                            ins.handler_idx, shader_version.type);
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_OUTPUT_CONTROL_POINT_COUNT)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_HULL)
                shader->u.hs.output_vertex_count = ins.declaration.count;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n", ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_OUTPUT_TOPOLOGY)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY)
                shader->u.gs.output_type = ins.declaration.primitive_type.type;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n",
                        ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_RESOURCE_RAW)
        {
            unsigned int reg_idx = ins.declaration.dst.reg.idx[0].offset;
            if (reg_idx >= ARRAY_SIZE(reg_maps->resource_info))
            {
                ERR("Invalid resource index %u.\n", reg_idx);
                break;
            }
            reg_maps->resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_BUFFER;
            reg_maps->resource_info[reg_idx].data_type = WINED3D_DATA_UINT;
            reg_maps->resource_info[reg_idx].flags = WINED3D_VIEW_BUFFER_RAW;
            wined3d_bitmap_set(reg_maps->resource_map, reg_idx);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_RESOURCE_STRUCTURED)
        {
            unsigned int reg_idx = ins.declaration.structured_resource.reg.reg.idx[0].offset;
            if (reg_idx >= ARRAY_SIZE(reg_maps->resource_info))
            {
                ERR("Invalid resource index %u.\n", reg_idx);
                break;
            }
            reg_maps->resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_BUFFER;
            reg_maps->resource_info[reg_idx].data_type = WINED3D_DATA_UINT;
            reg_maps->resource_info[reg_idx].flags = 0;
            reg_maps->resource_info[reg_idx].stride = ins.declaration.structured_resource.byte_stride / 4;
            wined3d_bitmap_set(reg_maps->resource_map, reg_idx);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_SAMPLER)
        {
            if (ins.flags & WINED3DSI_SAMPLER_COMPARISON_MODE)
                reg_maps->sampler_comparison_mode |= (1u << ins.declaration.dst.reg.idx[0].offset);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_TEMPS)
        {
            if (phase)
                phase->temporary_count = ins.declaration.count;
            else
                reg_maps->temporary_count = ins.declaration.count;
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_TESSELLATOR_DOMAIN)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_DOMAIN)
                shader->u.ds.tessellator_domain = ins.declaration.tessellator_domain;
            else if (shader_version.type != WINED3D_SHADER_TYPE_HULL)
                FIXME("Invalid instruction %#x for shader type %#x.\n", ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_TESSELLATOR_OUTPUT_PRIMITIVE)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_HULL)
                shader->u.hs.tessellator_output_primitive = ins.declaration.tessellator_output_primitive;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n", ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_TESSELLATOR_PARTITIONING)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_HULL)
                shader->u.hs.tessellator_partitioning = ins.declaration.tessellator_partitioning;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n", ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_TGSM_RAW)
        {
            if (FAILED(hr = shader_reg_maps_add_tgsm(reg_maps, ins.declaration.tgsm_raw.reg.reg.idx[0].offset,
                    ins.declaration.tgsm_raw.byte_count / 4, 0)))
                return hr;
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_TGSM_STRUCTURED)
        {
            unsigned int stride = ins.declaration.tgsm_structured.byte_stride / 4;
            unsigned int size = stride * ins.declaration.tgsm_structured.structure_count;
            if (FAILED(hr = shader_reg_maps_add_tgsm(reg_maps,
                    ins.declaration.tgsm_structured.reg.reg.idx[0].offset, size, stride)))
                return hr;
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_THREAD_GROUP)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_COMPUTE)
            {
                shader->u.cs.thread_group_size = ins.declaration.thread_group_size;
            }
            else
            {
                FIXME("Invalid instruction %#x for shader type %#x.\n",
                        ins.handler_idx, shader_version.type);
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_UAV_RAW)
        {
            unsigned int reg_idx = ins.declaration.dst.reg.idx[0].offset;
            if (reg_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
            {
                ERR("Invalid UAV resource index %u.\n", reg_idx);
                break;
            }
            if (ins.flags)
                FIXME("Ignoring raw UAV flags %#x.\n", ins.flags);
            reg_maps->uav_resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_BUFFER;
            reg_maps->uav_resource_info[reg_idx].data_type = WINED3D_DATA_UINT;
            reg_maps->uav_resource_info[reg_idx].flags = WINED3D_VIEW_BUFFER_RAW;
            reg_maps->uav_mask |= (uint64_t)1 << reg_idx; /* WINESKIN */
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_UAV_STRUCTURED)
        {
            unsigned int reg_idx = ins.declaration.structured_resource.reg.reg.idx[0].offset;
            if (reg_idx >= ARRAY_SIZE(reg_maps->uav_resource_info))
            {
                ERR("Invalid UAV resource index %u.\n", reg_idx);
                break;
            }
            if (ins.flags)
                FIXME("Ignoring structured UAV flags %#x.\n", ins.flags);
            reg_maps->uav_resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_BUFFER;
            reg_maps->uav_resource_info[reg_idx].data_type = WINED3D_DATA_UINT;
            reg_maps->uav_resource_info[reg_idx].flags = 0;
            reg_maps->uav_resource_info[reg_idx].stride = ins.declaration.structured_resource.byte_stride / 4;
            reg_maps->uav_mask |= (uint64_t)1 << reg_idx; /* WINESKIN */
        }
        else if (ins.handler_idx == WINED3DSIH_DCL_VERTICES_OUT)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_GEOMETRY)
                shader->u.gs.vertices_out = ins.declaration.count;
            else
                FIXME("Invalid instruction %#x for shader type %#x.\n",
                        ins.handler_idx, shader_version.type);
        }
        else if (ins.handler_idx == WINED3DSIH_DEF)
        {
            struct wined3d_shader_lconst *lconst;
            float *value;

            if (!(lconst = malloc(sizeof(*lconst))))
                return E_OUTOFMEMORY;

            lconst->idx = ins.dst[0].reg.idx[0].offset;
            memcpy(lconst->value, ins.src[0].reg.u.immconst_data, 4 * sizeof(DWORD));
            value = (float *)lconst->value;

            /* In pixel shader 1.X shaders, the constants are clamped between [-1;1] */
            if (shader_version.major == 1 && shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
            {
                if (value[0] < -1.0f) value[0] = -1.0f;
                else if (value[0] > 1.0f) value[0] = 1.0f;
                if (value[1] < -1.0f) value[1] = -1.0f;
                else if (value[1] > 1.0f) value[1] = 1.0f;
                if (value[2] < -1.0f) value[2] = -1.0f;
                else if (value[2] > 1.0f) value[2] = 1.0f;
                if (value[3] < -1.0f) value[3] = -1.0f;
                else if (value[3] > 1.0f) value[3] = 1.0f;
            }

            list_add_head(&shader->constantsF, &lconst->entry);

            if (isinf(value[0]) || isnan(value[0]) || isinf(value[1]) || isnan(value[1])
                    || isinf(value[2]) || isnan(value[2]) || isinf(value[3]) || isnan(value[3]))
            {
                shader->lconst_inf_or_nan = TRUE;
            }
        }
        else if (ins.handler_idx == WINED3DSIH_DEFI)
        {
            struct wined3d_shader_lconst *lconst;

            if (!(lconst = malloc(sizeof(*lconst))))
                return E_OUTOFMEMORY;

            lconst->idx = ins.dst[0].reg.idx[0].offset;
            memcpy(lconst->value, ins.src[0].reg.u.immconst_data, 4 * sizeof(DWORD));

            list_add_head(&shader->constantsI, &lconst->entry);
            reg_maps->local_int_consts |= (1u << lconst->idx);
        }
        else if (ins.handler_idx == WINED3DSIH_DEFB)
        {
            struct wined3d_shader_lconst *lconst;

            if (!(lconst = malloc(sizeof(*lconst))))
                return E_OUTOFMEMORY;

            lconst->idx = ins.dst[0].reg.idx[0].offset;
            memcpy(lconst->value, ins.src[0].reg.u.immconst_data, sizeof(DWORD));

            list_add_head(&shader->constantsB, &lconst->entry);
            reg_maps->local_bool_consts |= (1u << lconst->idx);
        }
        /* Handle shader phases. */
        else if (ins.handler_idx == WINED3DSIH_HS_CONTROL_POINT_PHASE
                || ins.handler_idx == WINED3DSIH_HS_FORK_PHASE
                || ins.handler_idx == WINED3DSIH_HS_JOIN_PHASE)
        {
            if (FAILED(hr = shader_record_shader_phase(shader, &phase, &ins, current_ins, prev_ins)))
                return hr;
        }
        /* For subroutine prototypes. */
        else if (ins.handler_idx == WINED3DSIH_LABEL)
        {
            reg_maps->labels |= 1u << ins.src[0].reg.idx[0].offset;
        }
        /* Set texture, address, temporary registers. */
        else
        {
            BOOL color0_mov = FALSE;
            unsigned int i;

            /* This will loop over all the registers and try to
             * make a bitmask of the ones we're interested in.
             *
             * Relative addressing tokens are ignored, but that's
             * okay, since we'll catch any address registers when
             * they are initialized (required by spec). */
            for (i = 0; i < ins.dst_count; ++i)
            {
                if (!shader_record_register_usage(shader, reg_maps, &ins.dst[i].reg,
                        shader_version.type, constf_size))
                    return WINED3DERR_INVALIDCALL;
                shader_record_input_read(reg_maps, &ins.dst[i].reg, FALSE); /* WINESKIN */
                shader_record_indexable_temp_write(reg_maps, &ins.dst[i]); /* WINESKIN */

                if (shader_version.type == WINED3D_SHADER_TYPE_VERTEX)
                {
                    UINT idx = ins.dst[i].reg.idx[0].offset;

                    switch (ins.dst[i].reg.type)
                    {
                        case WINED3DSPR_RASTOUT:
                            if (shader_version.major >= 3)
                                break;
                            switch (idx)
                            {
                                case 0: /* oPos */
                                    reg_maps->output_registers |= 1u << 10;
                                    shader_signature_from_usage(&output_signature_elements[10],
                                            WINED3D_DECL_USAGE_POSITION, 0, 10, WINED3DSP_WRITEMASK_ALL);
                                    break;

                                case 1: /* oFog */
                                    reg_maps->output_registers |= 1u << 11;
                                    shader_signature_from_usage(&output_signature_elements[11],
                                            WINED3D_DECL_USAGE_FOG, 0, 11, WINED3DSP_WRITEMASK_0);
                                    break;

                                case 2: /* oPts */
                                    reg_maps->output_registers |= 1u << 11;
                                    shader_signature_from_usage(&output_signature_elements[12],
                                            WINED3D_DECL_USAGE_PSIZE, 0, 11, WINED3DSP_WRITEMASK_1);
                                    break;
                            }
                            break;

                        case WINED3DSPR_ATTROUT:
                            if (shader_version.major >= 3)
                                break;
                            if (idx < 2)
                            {
                                idx += 8;
                                if (reg_maps->output_registers & (1u << idx))
                                {
                                    output_signature_elements[idx].mask |= ins.dst[i].write_mask;
                                }
                                else
                                {
                                    reg_maps->output_registers |= 1u << idx;
                                    shader_signature_from_usage(&output_signature_elements[idx],
                                            WINED3D_DECL_USAGE_COLOR, idx - 8, idx, ins.dst[i].write_mask);
                                }
                            }
                            break;

                        case WINED3DSPR_TEXCRDOUT: /* WINED3DSPR_OUTPUT */
                            if (shader_version.major >= 3)
                            {
                                if (idx >= ARRAY_SIZE(reg_maps->u.output_registers_mask))
                                {
                                    WARN("Invalid output register index %u.\n", idx);
                                    break;
                                }
                                reg_maps->u.output_registers_mask[idx] |= ins.dst[i].write_mask;
                                break;
                            }
                            if (idx >= ARRAY_SIZE(reg_maps->u.texcoord_mask))
                            {
                                WARN("Invalid texcoord index %u.\n", idx);
                                break;
                            }
                            reg_maps->u.texcoord_mask[idx] |= ins.dst[i].write_mask;
                            if (reg_maps->output_registers & (1u << idx))
                            {
                                output_signature_elements[idx].mask |= ins.dst[i].write_mask;
                            }
                            else
                            {
                                reg_maps->output_registers |= 1u << idx;
                                shader_signature_from_usage(&output_signature_elements[idx],
                                        WINED3D_DECL_USAGE_TEXCOORD, idx, idx, ins.dst[i].write_mask);
                            }
                            break;

                        default:
                            break;
                    }
                }

                if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
                {
                    if (ins.dst[i].reg.type == WINED3DSPR_COLOROUT && !ins.dst[i].reg.idx[0].offset)
                    {
                        /* Many 2.0 and 3.0 pixel shaders end with a MOV from a temp register to
                         * COLOROUT 0. If we know this in advance, the ARB shader backend can skip
                         * the mov and perform the sRGB write correction from the source register.
                         *
                         * However, if the mov is only partial, we can't do this, and if the write
                         * comes from an instruction other than MOV it is hard to do as well. If
                         * COLOROUT 0 is overwritten partially later, the marker is dropped again. */
                        shader->u.ps.color0_mov = FALSE;
                        if (ins.handler_idx == WINED3DSIH_MOV
                                && ins.dst[i].write_mask == WINED3DSP_WRITEMASK_ALL)
                        {
                            /* Used later when the source register is read. */
                            color0_mov = TRUE;
                        }
                    }
                    /* Also drop the MOV marker if the source register is overwritten prior to the shader
                     * end
                     */
                    else if (ins.dst[i].reg.type == WINED3DSPR_TEMP
                            && ins.dst[i].reg.idx[0].offset == shader->u.ps.color0_reg)
                    {
                        shader->u.ps.color0_mov = FALSE;
                    }
                }

                /* Declare 1.x samplers implicitly, based on the destination reg. number. */
                if (shader_version.major == 1
                        && (ins.handler_idx == WINED3DSIH_TEX
                            || ins.handler_idx == WINED3DSIH_TEXBEM
                            || ins.handler_idx == WINED3DSIH_TEXBEML
                            || ins.handler_idx == WINED3DSIH_TEXDP3TEX
                            || ins.handler_idx == WINED3DSIH_TEXM3x2TEX
                            || ins.handler_idx == WINED3DSIH_TEXM3x3SPEC
                            || ins.handler_idx == WINED3DSIH_TEXM3x3TEX
                            || ins.handler_idx == WINED3DSIH_TEXM3x3VSPEC
                            || ins.handler_idx == WINED3DSIH_TEXREG2AR
                            || ins.handler_idx == WINED3DSIH_TEXREG2GB
                            || ins.handler_idx == WINED3DSIH_TEXREG2RGB))
                {
                    unsigned int reg_idx = ins.dst[i].reg.idx[0].offset;

                    if (reg_idx >= ARRAY_SIZE(reg_maps->resource_info))
                    {
                        WARN("Invalid 1.x sampler index %u.\n", reg_idx);
                        continue;
                    }

                    TRACE("Setting fake 2D resource for 1.x pixelshader.\n");
                    reg_maps->resource_info[reg_idx].type = WINED3D_SHADER_RESOURCE_TEXTURE_2D;
                    reg_maps->resource_info[reg_idx].data_type = WINED3D_DATA_FLOAT;
                    shader_record_sample(reg_maps, reg_idx, reg_idx, reg_idx);
                    wined3d_bitmap_set(reg_maps->resource_map, reg_idx);

                    /* texbem is only valid with < 1.4 pixel shaders */
                    if (ins.handler_idx == WINED3DSIH_TEXBEM
                            || ins.handler_idx == WINED3DSIH_TEXBEML)
                    {
                        reg_maps->bumpmat |= 1u << reg_idx;
                        if (ins.handler_idx == WINED3DSIH_TEXBEML)
                        {
                            reg_maps->luminanceparams |= 1u << reg_idx;
                        }
                    }
                }
                else if (ins.handler_idx == WINED3DSIH_BEM)
                {
                    reg_maps->bumpmat |= 1u << ins.dst[i].reg.idx[0].offset;
                }
            }

            if (ins.handler_idx == WINED3DSIH_IMM_ATOMIC_ALLOC || ins.handler_idx == WINED3DSIH_IMM_ATOMIC_CONSUME)
            {
                unsigned int reg_idx = ins.src[0].reg.idx[0].offset;
                if (reg_idx >= MAX_UNORDERED_ACCESS_VIEWS)
                {
                    ERR("Invalid UAV index %u.\n", reg_idx);
                    break;
                }
                reg_maps->uav_counter_mask |= (uint64_t)1 << reg_idx;
            }
            else if ((WINED3DSIH_ATOMIC_AND <= ins.handler_idx && ins.handler_idx <= WINED3DSIH_ATOMIC_XOR)
                    || (WINED3DSIH_IMM_ATOMIC_AND <= ins.handler_idx && ins.handler_idx <= WINED3DSIH_IMM_ATOMIC_XOR)
                    || (ins.handler_idx == WINED3DSIH_BUFINFO && ins.src[0].reg.type == WINED3DSPR_UAV)
                    || ins.handler_idx == WINED3DSIH_LD_UAV_TYPED
                    || (ins.handler_idx == WINED3DSIH_LD_RAW && ins.src[1].reg.type == WINED3DSPR_UAV)
                    || (ins.handler_idx == WINED3DSIH_LD_STRUCTURED && ins.src[2].reg.type == WINED3DSPR_UAV))
            {
                const struct wined3d_shader_register *reg;

                if (ins.handler_idx == WINED3DSIH_LD_UAV_TYPED || ins.handler_idx == WINED3DSIH_LD_RAW)
                    reg = &ins.src[1].reg;
                else if (ins.handler_idx == WINED3DSIH_LD_STRUCTURED)
                    reg = &ins.src[2].reg;
                else if (WINED3DSIH_ATOMIC_AND <= ins.handler_idx && ins.handler_idx <= WINED3DSIH_ATOMIC_XOR)
                    reg = &ins.dst[0].reg;
                else if (ins.handler_idx == WINED3DSIH_BUFINFO)
                    reg = &ins.src[0].reg;
                else
                    reg = &ins.dst[1].reg;

                if (reg->type == WINED3DSPR_UAV)
                {
                    if (reg->idx[0].offset >= MAX_UNORDERED_ACCESS_VIEWS)
                    {
                        ERR("Invalid UAV index %u.\n", reg->idx[0].offset);
                        break;
                    }
                    reg_maps->uav_read_mask |= (uint64_t)1 << reg->idx[0].offset;
                    /* WINESKIN */
                    if ((WINED3DSIH_ATOMIC_AND <= ins.handler_idx && ins.handler_idx <= WINED3DSIH_ATOMIC_XOR)
                            || (WINED3DSIH_IMM_ATOMIC_AND <= ins.handler_idx && ins.handler_idx <= WINED3DSIH_IMM_ATOMIC_XOR))
                        reg_maps->uav_atomic_mask |= (uint64_t)1 << reg->idx[0].offset;
                    else if (ins.handler_idx == WINED3DSIH_LD_UAV_TYPED
                            && reg_maps->uav_resource_info[reg->idx[0].offset].type > WINED3D_SHADER_RESOURCE_BUFFER)
                    {
                        reg_maps->uav_load_after_store_mask |= uav_stored & ((uint64_t)1 << reg->idx[0].offset);
                        if (cur_loop_depth)
                            uav_loop_loaded |= (uint64_t)1 << reg->idx[0].offset;
                    }
                }
            }
            /* WINESKIN */
            else if (ins.handler_idx == WINED3DSIH_STORE_UAV_TYPED)
            {
                if (ins.dst[0].reg.type == WINED3DSPR_UAV && ins.dst[0].reg.idx[0].offset < MAX_UNORDERED_ACCESS_VIEWS)
                {
                    uav_stored |= (uint64_t)1 << ins.dst[0].reg.idx[0].offset;
                    reg_maps->uav_load_after_store_mask |= uav_loop_loaded
                            & ((uint64_t)1 << ins.dst[0].reg.idx[0].offset);
                }
            }
            else if (ins.handler_idx == WINED3DSIH_NRM)
            {
                reg_maps->usesnrm = 1;
            }
            else if (ins.handler_idx == WINED3DSIH_DSY
                    || ins.handler_idx == WINED3DSIH_DSY_COARSE
                    || ins.handler_idx == WINED3DSIH_DSY_FINE)
            {
                reg_maps->usesdsy = 1;
            }
            else if (ins.handler_idx == WINED3DSIH_DSX
                    || ins.handler_idx == WINED3DSIH_DSX_COARSE
                    || ins.handler_idx == WINED3DSIH_DSX_FINE)
            {
                reg_maps->usesdsx = 1;
            }
            else if (ins.handler_idx == WINED3DSIH_TEXLDD) reg_maps->usestexldd = 1;
            else if (ins.handler_idx == WINED3DSIH_TEXLDL) reg_maps->usestexldl = 1;
            else if (ins.handler_idx == WINED3DSIH_MOVA) reg_maps->usesmova = 1;
            else if (ins.handler_idx == WINED3DSIH_IFC) reg_maps->usesifc = 1;
            else if (ins.handler_idx == WINED3DSIH_CALL) reg_maps->usescall = 1;
            else if (ins.handler_idx == WINED3DSIH_POW) reg_maps->usespow = 1;
            else if (ins.handler_idx == WINED3DSIH_LOOP
                    || ins.handler_idx == WINED3DSIH_REP)
            {
                ++cur_loop_depth;
                if (cur_loop_depth > max_loop_depth)
                    max_loop_depth = cur_loop_depth;
                reg_maps->nvfp_flow_unsafe = 1; /* WINESKIN */
            }
            else if (ins.handler_idx == WINED3DSIH_TEXKILL) /* WINESKIN: discard */
                reg_maps->nvfp_flow_unsafe = 1;
            else if (ins.handler_idx == WINED3DSIH_ENDLOOP
                    || ins.handler_idx == WINED3DSIH_ENDREP)
            {
                if (!--cur_loop_depth) /* WINESKIN */
                    uav_loop_loaded = 0;
            }
            else if (ins.handler_idx == WINED3DSIH_GATHER4
                    || ins.handler_idx == WINED3DSIH_GATHER4_C
                    || ins.handler_idx == WINED3DSIH_LOD /* WINESKIN */
                    || ins.handler_idx == WINED3DSIH_SAMPLE
                    || ins.handler_idx == WINED3DSIH_SAMPLE_B
                    || ins.handler_idx == WINED3DSIH_SAMPLE_C
                    || ins.handler_idx == WINED3DSIH_SAMPLE_C_LZ
                    || ins.handler_idx == WINED3DSIH_SAMPLE_GRAD
                    || ins.handler_idx == WINED3DSIH_SAMPLE_LOD)
            {
                shader_record_sample(reg_maps, ins.src[1].reg.idx[0].offset,
                        ins.src[2].reg.idx[0].offset, reg_maps->sampler_map.count);
                /* WINESKIN: see struct wined3d_shader_sampler_map_entry */
                if ((ins.handler_idx != WINED3DSIH_SAMPLE && ins.handler_idx != WINED3DSIH_SAMPLE_B
                        && ins.handler_idx != WINED3DSIH_SAMPLE_LOD) || wined3d_shader_instruction_has_texel_offset(&ins))
                    shader_mark_sample_not_plain(reg_maps, ins.src[1].reg.idx[0].offset, ins.src[2].reg.idx[0].offset);
            }
            else if (ins.handler_idx == WINED3DSIH_GATHER4_PO
                    || ins.handler_idx == WINED3DSIH_GATHER4_PO_C)
            {
                shader_record_sample(reg_maps, ins.src[2].reg.idx[0].offset,
                        ins.src[3].reg.idx[0].offset, reg_maps->sampler_map.count);
                shader_mark_sample_not_plain(reg_maps, ins.src[2].reg.idx[0].offset,
                        ins.src[3].reg.idx[0].offset); /* WINESKIN */
            }
            else if ((ins.handler_idx == WINED3DSIH_BUFINFO && ins.src[0].reg.type == WINED3DSPR_RESOURCE)
                    || (ins.handler_idx == WINED3DSIH_SAMPLE_INFO && ins.src[0].reg.type == WINED3DSPR_RESOURCE))
            {
                shader_record_sample(reg_maps, ins.src[0].reg.idx[0].offset,
                        WINED3D_SAMPLER_DEFAULT, reg_maps->sampler_map.count);
            }
            else if (ins.handler_idx == WINED3DSIH_SAMPLE_POS) /* WINESKIN */
            {
                reg_maps->sample_pos = 1;
                if (ins.src[0].reg.type == WINED3DSPR_RESOURCE)
                    shader_record_sample(reg_maps, ins.src[0].reg.idx[0].offset,
                            WINED3D_SAMPLER_DEFAULT, reg_maps->sampler_map.count);
            }
            else if (ins.handler_idx == WINED3DSIH_LD
                    || ins.handler_idx == WINED3DSIH_LD2DMS
                    || (ins.handler_idx == WINED3DSIH_LD_RAW && ins.src[1].reg.type == WINED3DSPR_RESOURCE)
                    || (ins.handler_idx == WINED3DSIH_RESINFO && ins.src[1].reg.type == WINED3DSPR_RESOURCE))
            {
                shader_record_sample(reg_maps, ins.src[1].reg.idx[0].offset,
                        WINED3D_SAMPLER_DEFAULT, reg_maps->sampler_map.count);
            }
            else if (ins.handler_idx == WINED3DSIH_LD_STRUCTURED
                    && ins.src[2].reg.type == WINED3DSPR_RESOURCE)
            {
                shader_record_sample(reg_maps, ins.src[2].reg.idx[0].offset,
                        WINED3D_SAMPLER_DEFAULT, reg_maps->sampler_map.count);
            }

            if (ins.predicate)
                if (!shader_record_register_usage(shader, reg_maps, &ins.predicate->reg,
                        shader_version.type, constf_size))
                    return WINED3DERR_INVALIDCALL;
            if (ins.predicate) /* WINESKIN */
                shader_record_input_read(reg_maps, &ins.predicate->reg, TRUE);

            for (i = 0; i < ins.src_count; ++i)
            {
                unsigned int count = get_instr_extra_regcount(ins.handler_idx, i);
                struct wined3d_shader_register reg = ins.src[i].reg;

                if (!shader_record_register_usage(shader, reg_maps, &ins.src[i].reg,
                        shader_version.type, constf_size))
                    return WINED3DERR_INVALIDCALL;
                shader_record_input_read(reg_maps, &ins.src[i].reg, TRUE); /* WINESKIN */
                shader_record_input_components(reg_maps, &ins.src[i]); /* WINESKIN */
                while (count)
                {
                    ++reg.idx[0].offset;
                    if (!shader_record_register_usage(shader, reg_maps, &reg,
                            shader_version.type, constf_size))
                        return WINED3DERR_INVALIDCALL;
                    shader_record_input_read(reg_maps, &reg, TRUE); /* WINESKIN */
                    --count;
                }

                if (color0_mov)
                {
                    if (ins.src[i].reg.type == WINED3DSPR_TEMP
                            && ins.src[i].swizzle == WINED3DSP_NOSWIZZLE)
                    {
                        shader->u.ps.color0_mov = TRUE;
                        shader->u.ps.color0_reg = ins.src[i].reg.idx[0].offset;
                    }
                }
            }
        }

        prev_ins = current_ins;
    }
    reg_maps->loop_depth = max_loop_depth;

    if (phase)
    {
        phase->end = prev_ins;
        phase = NULL;
    }

    /* PS before 2.0 don't have explicit color outputs. Instead the value of
     * R0 is written to the render target. */
    if (shader_version.major < 2 && shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
        reg_maps->rt_mask |= (1u << 0);

    if (input_signature->elements)
    {
        for (i = 0; i < input_signature->element_count; ++i)
        {
            if (shader_version.type == WINED3D_SHADER_TYPE_VERTEX)
            {
                if (input_signature->elements[i].register_idx >= ARRAY_SIZE(shader->u.vs.attributes))
                {
                    WARN("Invalid input signature register index %u.\n", input_signature->elements[i].register_idx);
                    return WINED3DERR_INVALIDCALL;
                }
            }
            else if (shader_version.type == WINED3D_SHADER_TYPE_PIXEL)
            {
                if (input_signature->elements[i].sysval_semantic == WINED3D_SV_POSITION)
                {
                    reg_maps->vpos = 1;
                    /* WINESKIN */
                    if (input_signature->elements[i].register_idx >= ARRAY_SIZE(reg_maps->input_components)
                            || (reg_maps->input_components[input_signature->elements[i].register_idx] & 0x4))
                        reg_maps->vpos_z = 1;
                }
                else if (input_signature->elements[i].sysval_semantic == WINED3D_SV_IS_FRONT_FACE)
                    reg_maps->usesfacing = 1;
            }
            reg_maps->input_registers |= 1u << input_signature->elements[i].register_idx;
        }
    }
    else if (!input_signature->elements && reg_maps->input_registers)
    {
        unsigned int count = wined3d_popcount(reg_maps->input_registers);
        struct wined3d_shader_signature_element *e;
        unsigned int i;

        if (!(input_signature->elements = calloc(count, sizeof(*input_signature->elements))))
            return E_OUTOFMEMORY;
        input_signature->element_count = count;

        e = input_signature->elements;
        for (i = 0; i < ARRAY_SIZE(input_signature_elements); ++i)
        {
            if (!(reg_maps->input_registers & (1u << i)))
                continue;
            input_signature_elements[i].register_idx = i;
            *e++ = input_signature_elements[i];
        }
    }

    if (output_signature->elements)
    {
        if (FAILED(hr = shader_scan_output_signature(shader)))
            return hr;
    }
    else if (reg_maps->output_registers)
    {
        struct wined3d_shader_signature_element *e;
        unsigned int count = 0;

        for (i = 0; i < ARRAY_SIZE(output_signature_elements); ++i)
        {
            if (output_signature_elements[i].semantic_name)
                ++count;
        }

        if (!(output_signature->elements = calloc(count, sizeof(*output_signature->elements))))
            return E_OUTOFMEMORY;
        output_signature->element_count = count;

        e = output_signature->elements;
        for (i = 0; i < ARRAY_SIZE(output_signature_elements); ++i)
        {
            if (output_signature_elements[i].semantic_name)
                *e++ = output_signature_elements[i];
        }
    }

    shader_finish_temp_types(reg_maps); /* WINESKIN */
    return WINED3D_OK;
}

static void shader_cleanup_reg_maps(struct wined3d_shader_reg_maps *reg_maps)
{
    struct wined3d_shader_indexable_temp *reg, *reg_next;

    free(reg_maps->constf);
    free(reg_maps->sampler_map.entries);
    free(reg_maps->temp_types); /* WINESKIN */
    free(reg_maps->temp_votes);
    free(reg_maps->sum_constants); /* WINESKIN */

    LIST_FOR_EACH_ENTRY_SAFE(reg, reg_next, &reg_maps->indexable_temps, struct wined3d_shader_indexable_temp, entry)
        free(reg);
    list_init(&reg_maps->indexable_temps);

    free(reg_maps->tgsm);
}

unsigned int shader_find_free_input_register(const struct wined3d_shader_reg_maps *reg_maps, unsigned int max)
{
    DWORD map = 1u << max;
    map |= map - 1;
    map &= reg_maps->shader_version.major < 3 ? ~reg_maps->texcoord : ~reg_maps->input_registers;

    return wined3d_log2i(map);
}

/* Shared code in order to generate the bulk of the shader string. */
HRESULT shader_generate_code(const struct wined3d_shader *shader, struct wined3d_string_buffer *buffer,
        const struct wined3d_shader_reg_maps *reg_maps, void *backend_ctx,
        const DWORD *start, const DWORD *end)
{
    struct wined3d_device *device = shader->device;
    const struct wined3d_shader_frontend *fe = shader->frontend;
    void *fe_data = shader->frontend_data;
    struct wined3d_shader_version shader_version;
    struct wined3d_shader_parser_state state;
    struct wined3d_shader_instruction ins;
    struct wined3d_shader_tex_mx tex_mx;
    struct wined3d_shader_context ctx;
    const DWORD *ptr;

    /* Initialize current parsing state. */
    tex_mx.current_row = 0;
    state.current_loop_depth = 0;
    state.current_loop_reg = 0;
    state.in_subroutine = FALSE;

    ctx.shader = shader;
    ctx.reg_maps = reg_maps;
    ctx.buffer = buffer;
    ctx.tex_mx = &tex_mx;
    ctx.state = &state;
    ctx.backend_data = backend_ctx;
    ins.ctx = &ctx;

    fe->shader_read_header(fe_data, &ptr, &shader_version);
    if (start)
        ptr = start;

    while (!fe->shader_is_end(fe_data, &ptr) && ptr != end)
    {
        /* Read opcode. */
        fe->shader_read_instruction(fe_data, &ptr, &ins);

        /* Unknown opcode and its parameters. */
        if (ins.handler_idx == WINED3DSIH_TABLE_SIZE)
        {
            WARN("Encountered unrecognised or invalid instruction.\n");
            return WINED3DERR_INVALIDCALL;
        }

        if (ins.predicate)
            FIXME("Predicates not implemented.\n");

        /* Call appropriate function for output target */
        device->shader_backend->shader_handle_instruction(&ins);
    }

    return WINED3D_OK;
}

static void shader_cleanup(struct wined3d_shader *shader)
{
    if (shader->reg_maps.shader_version.type == WINED3D_SHADER_TYPE_HULL)
    {
        free(shader->u.hs.phases.control_point);
        free(shader->u.hs.phases.fork);
        free(shader->u.hs.phases.join);
    }

    free(shader->patch_constant_signature.elements);
    free(shader->output_signature.elements);
    free(shader->input_signature.elements);
    shader->device->shader_backend->shader_destroy(shader);
    shader_cleanup_reg_maps(&shader->reg_maps);
    free(shader->byte_code);
    shader_delete_constant_list(&shader->constantsF);
    shader_delete_constant_list(&shader->constantsB);
    shader_delete_constant_list(&shader->constantsI);
    list_remove(&shader->shader_list_entry);

    if (shader->frontend && shader->frontend_data)
        shader->frontend->shader_free(shader->frontend_data);
}

struct shader_none_priv
{
    const struct wined3d_vertex_pipe_ops *vertex_pipe;
    const struct wined3d_fragment_pipe_ops *fragment_pipe;
};

static void shader_none_handle_instruction(const struct wined3d_shader_instruction *ins) {}
static void shader_none_precompile(void *shader_priv, struct wined3d_shader *shader) {}
static void shader_none_apply_compute_state(void *shader_priv, struct wined3d_context *context,
        const struct wined3d_state *state) {}
static void shader_none_update_float_vertex_constants(struct wined3d_device *device, UINT start, UINT count) {}
static void shader_none_update_float_pixel_constants(struct wined3d_device *device, UINT start, UINT count) {}
static void shader_none_destroy(struct wined3d_shader *shader) {}
static void shader_none_free_context_data(struct wined3d_context *context) {}
static void shader_none_init_context_state(struct wined3d_context *context) {}

/* Context activation is done by the caller. */
static void shader_none_apply_draw_state(void *shader_priv, struct wined3d_context *context,
        const struct wined3d_state *state)
{
    struct shader_none_priv *priv = shader_priv;

    priv->vertex_pipe->vp_apply_draw_state(context, state);
    priv->fragment_pipe->fp_apply_draw_state(context, state);
}

/* Context activation is done by the caller. */
static void shader_none_disable(void *shader_priv, struct wined3d_context *context)
{
    struct shader_none_priv *priv = shader_priv;

    priv->vertex_pipe->vp_disable(context);
    priv->fragment_pipe->fp_disable(context);

    context->shader_update_mask = (1u << WINED3D_SHADER_TYPE_PIXEL)
            | (1u << WINED3D_SHADER_TYPE_VERTEX)
            | (1u << WINED3D_SHADER_TYPE_GEOMETRY)
            | (1u << WINED3D_SHADER_TYPE_HULL)
            | (1u << WINED3D_SHADER_TYPE_DOMAIN)
            | (1u << WINED3D_SHADER_TYPE_COMPUTE);
}

static HRESULT shader_none_alloc(struct wined3d_device *device, const struct wined3d_vertex_pipe_ops *vertex_pipe,
        const struct wined3d_fragment_pipe_ops *fragment_pipe)
{
    void *vertex_priv, *fragment_priv;
    struct shader_none_priv *priv;

    if (!(priv = malloc(sizeof(*priv))))
        return E_OUTOFMEMORY;

    if (!(vertex_priv = vertex_pipe->vp_alloc(&none_shader_backend, priv)))
    {
        ERR("Failed to initialize vertex pipe.\n");
        free(priv);
        return E_FAIL;
    }

    if (!(fragment_priv = fragment_pipe->alloc_private(&none_shader_backend, priv)))
    {
        ERR("Failed to initialize fragment pipe.\n");
        vertex_pipe->vp_free(device, NULL);
        free(priv);
        return E_FAIL;
    }

    priv->vertex_pipe = vertex_pipe;
    priv->fragment_pipe = fragment_pipe;

    device->vertex_priv = vertex_priv;
    device->fragment_priv = fragment_priv;
    device->shader_priv = priv;

    return WINED3D_OK;
}

static void shader_none_free(struct wined3d_device *device, struct wined3d_context *context)
{
    struct shader_none_priv *priv = device->shader_priv;

    priv->fragment_pipe->free_private(device, context);
    priv->vertex_pipe->vp_free(device, context);
    free(priv);
}

static BOOL shader_none_allocate_context_data(struct wined3d_context *context)
{
    return TRUE;
}

static void shader_none_get_caps(const struct wined3d_adapter *adapter, struct shader_caps *caps)
{
    /* Set the shader caps to 0 for the none shader backend */
    memset(caps, 0, sizeof(*caps));
}

static BOOL shader_none_color_fixup_supported(struct color_fixup_desc fixup)
{
    /* We "support" every possible fixup, since we don't support any shader
     * model, and will never have to actually sample a texture. */
    return TRUE;
}

static uint64_t shader_none_shader_compile(struct wined3d_context *context, const struct wined3d_shader_desc *shader_desc,
        enum wined3d_shader_type shader_type)
{
    return 0;
}

const struct wined3d_shader_backend_ops none_shader_backend =
{
    shader_none_handle_instruction,
    shader_none_precompile,
    shader_none_apply_draw_state,
    shader_none_apply_compute_state,
    shader_none_disable,
    shader_none_update_float_vertex_constants,
    shader_none_update_float_pixel_constants,
    shader_none_destroy,
    shader_none_alloc,
    shader_none_free,
    shader_none_allocate_context_data,
    shader_none_free_context_data,
    shader_none_init_context_state,
    shader_none_get_caps,
    shader_none_color_fixup_supported,
    shader_none_shader_compile,
};

static unsigned int shader_max_version_from_feature_level(enum wined3d_feature_level level)
{
    switch (level)
    {
        case WINED3D_FEATURE_LEVEL_11_1:
        case WINED3D_FEATURE_LEVEL_11:
            return 5;
        case WINED3D_FEATURE_LEVEL_10_1:
        case WINED3D_FEATURE_LEVEL_10:
            return 4;
        case WINED3D_FEATURE_LEVEL_9_3:
            return 3;
        case WINED3D_FEATURE_LEVEL_9_2:
        case WINED3D_FEATURE_LEVEL_9_1:
            return 2;
        default:
            return 1;
    }
}

static struct wined3d_shader_signature_element *shader_find_signature_element(const struct wined3d_shader_signature *s,
        unsigned int stream_idx, const char *semantic_name, unsigned int semantic_idx)
{
    struct wined3d_shader_signature_element *e = s->elements;
    unsigned int i;

    for (i = 0; i < s->element_count; ++i)
    {
        if (e[i].stream_idx == stream_idx
                && !stricmp(e[i].semantic_name, semantic_name)
                && e[i].semantic_idx == semantic_idx)
            return &e[i];
    }

    return NULL;
}

BOOL shader_get_stream_output_register_info(const struct wined3d_shader *shader,
        const struct wined3d_stream_output_element *so_element, unsigned int *register_idx, unsigned int *component_idx)
{
    const struct wined3d_shader_signature_element *output;
    unsigned int idx;

    if (!(output = shader_find_signature_element(&shader->output_signature,
            so_element->stream_idx, so_element->semantic_name, so_element->semantic_idx)))
        return FALSE;

    for (idx = 0; idx < 4; ++idx)
    {
        if (output->mask & (1u << idx))
            break;
    }
    idx += so_element->component_idx;

    *register_idx = output->register_idx;
    *component_idx = idx;
    return TRUE;
}

static HRESULT geometry_shader_init_so_desc(struct wined3d_geometry_shader *gs, struct wined3d_device *device,
        const struct wined3d_stream_output_desc *so_desc)
{
    struct wined3d_so_desc_entry *s;
    struct wine_rb_entry *entry;
    unsigned int i;
    size_t size;
    char *name;

    if ((entry = wine_rb_get(&device->so_descs, so_desc)))
    {
        gs->so_desc = &WINE_RB_ENTRY_VALUE(entry, struct wined3d_so_desc_entry, entry)->desc;
        return WINED3D_OK;
    }

    size = FIELD_OFFSET(struct wined3d_so_desc_entry, elements[so_desc->element_count]);
    for (i = 0; i < so_desc->element_count; ++i)
    {
        const char *n = so_desc->elements[i].semantic_name;

        if (n)
            size += strlen(n) + 1;
    }
    if (!(s = malloc(size)))
        return E_OUTOFMEMORY;

    s->desc = *so_desc;

    memcpy(s->elements, so_desc->elements, so_desc->element_count * sizeof(*s->elements));
    s->desc.elements = s->elements;

    name = (char *)&s->elements[s->desc.element_count];
    for (i = 0; i < so_desc->element_count; ++i)
    {
        struct wined3d_stream_output_element *e = &s->elements[i];

        if (!e->semantic_name)
            continue;

        size = strlen(e->semantic_name) + 1;
        memcpy(name, e->semantic_name, size);
        e->semantic_name = name;
        name += size;
    }

    if (wine_rb_put(&device->so_descs, &s->desc, &s->entry) == -1)
    {
        free(s);
        return E_FAIL;
    }
    gs->so_desc = &s->desc;

    return WINED3D_OK;
}

static HRESULT geometry_shader_init_stream_output(struct wined3d_shader *shader,
        const struct wined3d_stream_output_desc *so_desc)
{
    const struct wined3d_shader_frontend *fe = shader->frontend;
    const struct wined3d_shader_signature_element *output;
    unsigned int i, component_idx, register_idx, mask;
    struct wined3d_shader_version shader_version;
    const DWORD *ptr;
    void *fe_data;
    HRESULT hr;

    if (!so_desc)
        return WINED3D_OK;

    if (!(fe_data = fe->shader_init(shader->function, shader->functionLength, &shader->output_signature)))
    {
        WARN("Failed to initialise frontend data.\n");
        return WINED3DERR_INVALIDCALL;
    }
    fe->shader_read_header(fe_data, &ptr, &shader_version);
    fe->shader_free(fe_data);

    switch (shader_version.type)
    {
        case WINED3D_SHADER_TYPE_VERTEX:
        case WINED3D_SHADER_TYPE_DOMAIN:
            shader->function = NULL;
            shader->functionLength = 0;
            break;
        case WINED3D_SHADER_TYPE_GEOMETRY:
            break;
        default:
            WARN("Wrong shader type %s.\n", debug_shader_type(shader_version.type));
            return E_INVALIDARG;
    }

    if (!shader->function)
    {
        shader->reg_maps.shader_version = shader_version;
        shader->reg_maps.shader_version.type = WINED3D_SHADER_TYPE_GEOMETRY;
        shader_set_limits(shader);
        if (FAILED(hr = shader_scan_output_signature(shader)))
            return hr;
    }

    for (i = 0; i < so_desc->element_count; ++i)
    {
        const struct wined3d_stream_output_element *e = &so_desc->elements[i];

        if (!e->semantic_name)
            continue;
        if (!(output = shader_find_signature_element(&shader->output_signature,
                e->stream_idx, e->semantic_name, e->semantic_idx))
                || !shader_get_stream_output_register_info(shader, e, &register_idx, &component_idx))
        {
            WARN("Failed to find output signature element for stream output entry.\n");
            return E_INVALIDARG;
        }

        mask = wined3d_mask_from_size(e->component_count) << component_idx;
        if ((output->mask & 0xff & mask) != mask)
        {
            WARN("Invalid component range %u-%u (mask %#x), output mask %#x.\n",
                    component_idx, e->component_count, mask, output->mask & 0xff);
            return E_INVALIDARG;
        }
    }

    if (FAILED(hr = geometry_shader_init_so_desc(&shader->u.gs, shader->device, so_desc)))
    {
        WARN("Failed to initialise stream output description, hr %#lx.\n", hr);
        return hr;
    }

    return WINED3D_OK;
}

static void shader_trace(const void *code, size_t size, enum vkd3d_shader_source_type source_type)
{
    struct vkd3d_shader_compile_info info = {.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
    struct vkd3d_shader_code d3d_asm;
    const char *ptr, *end, *line;
    char *messages;
    int ret;

    static const struct vkd3d_shader_compile_option compile_options[] =
    {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_6},
    };

    info.source.code = code;
    info.source.size = size;
    info.source_type = source_type;
    info.target_type = VKD3D_SHADER_TARGET_D3D_ASM;
    info.options = compile_options;
    info.option_count = ARRAY_SIZE(compile_options);
    info.log_level = VKD3D_SHADER_LOG_WARNING;

    ret = vkd3d_shader_compile(&info, &d3d_asm, &messages);
    if (messages && *messages && FIXME_ON(d3d_shader))
    {
        FIXME("Shader log:\n");
        ptr = messages;
        end = ptr + strlen(ptr);
        while ((line = wined3d_get_line(&ptr, end)))
            FIXME("    %.*s", (int)(ptr - line), line);
        FIXME("\n");
    }
    vkd3d_shader_free_messages(messages);

    if (ret < 0)
    {
        ERR("Failed to disassemble, ret %d.\n", ret);
        return;
    }

    ptr = d3d_asm.code;
    end = ptr + d3d_asm.size;
    while ((line = wined3d_get_line(&ptr, end)))
        TRACE("    %.*s", (int)(ptr - line), line);
    TRACE("\n");

    vkd3d_shader_free_shader_code(&d3d_asm);
}

static HRESULT shader_set_function(struct wined3d_shader *shader, const struct wined3d_shader_desc *desc,
        enum wined3d_shader_type type, const struct wined3d_stream_output_desc *so_desc, unsigned int float_const_count)
{
    const struct wined3d_d3d_info *d3d_info = &shader->device->adapter->d3d_info;
    struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_version *version = &reg_maps->shader_version;
    unsigned int highest_reg_used = 0, num_regs_used = 0;
    const struct wined3d_shader_frontend *fe;
    unsigned int backend_version;
    HRESULT hr;

    TRACE("shader %p, byte_code %p, size %#Ix, type %s, float_const_count %u.\n",
            shader, desc->byte_code, desc->byte_code_size, debug_shader_type(type), float_const_count);

    if (!desc->byte_code)
        return WINED3DERR_INVALIDCALL;

    if (desc->byte_code_size == ~(size_t)0)
    {
        struct wined3d_shader_version shader_version;
        const struct wined3d_shader_frontend *fe;
        struct wined3d_shader_instruction ins;
        const DWORD *ptr;
        void *fe_data;

        shader->source_type = VKD3D_SHADER_SOURCE_D3D_BYTECODE;
        if (!(shader->frontend = shader_select_frontend(shader->source_type)))
        {
            FIXME("Unable to find frontend for shader.\n");
            return WINED3DERR_INVALIDCALL;
        }

        fe = shader->frontend;
        if (!(fe_data = fe->shader_init(desc->byte_code, desc->byte_code_size, &shader->output_signature)))
        {
            WARN("Failed to initialise frontend data.\n");
            return WINED3DERR_INVALIDCALL;
        }

        fe->shader_read_header(fe_data, &ptr, &shader_version);
        while (!fe->shader_is_end(fe_data, &ptr))
            fe->shader_read_instruction(fe_data, &ptr, &ins);

        fe->shader_free(fe_data);

        shader->byte_code_size = (ptr - desc->byte_code) * sizeof(*ptr);

        if (!(shader->byte_code = malloc(shader->byte_code_size)))
            return E_OUTOFMEMORY;
        memcpy(shader->byte_code, desc->byte_code, shader->byte_code_size);

        shader->function = shader->byte_code;
        shader->functionLength = shader->byte_code_size;
    }
    else
    {
        unsigned int max_version;

        if (!(shader->byte_code = malloc(desc->byte_code_size)))
            return E_OUTOFMEMORY;
        memcpy(shader->byte_code, desc->byte_code, desc->byte_code_size);
        shader->byte_code_size = desc->byte_code_size;

        max_version = shader_max_version_from_feature_level(shader->device->cs->c.state->feature_level);
        if (FAILED(hr = wined3d_shader_extract_from_dxbc(shader, max_version, &shader->source_type)))
            return hr;

        if (!(shader->frontend = shader_select_frontend(shader->source_type)))
        {
            FIXME("Unable to find frontend for shader.\n");
            return WINED3DERR_INVALIDCALL;
        }
    }

    if (TRACE_ON(d3d_shader))
    {
        if (shader->source_type == VKD3D_SHADER_SOURCE_D3D_BYTECODE)
            shader_trace(shader->function, shader->functionLength, shader->source_type);
        else
            shader_trace(shader->byte_code, shader->byte_code_size, shader->source_type);
    }

    if (type == WINED3D_SHADER_TYPE_GEOMETRY)
    {
        if (FAILED(hr = geometry_shader_init_stream_output(shader, so_desc)))
            return hr;
        if (!shader->function)
            return S_OK;
    }

    fe = shader->frontend;
    if (!(shader->frontend_data = fe->shader_init(shader->function,
            shader->functionLength, &shader->output_signature)))
    {
        FIXME("Failed to initialize frontend.\n");
        return WINED3DERR_INVALIDCALL;
    }

    if (FAILED(hr = shader_get_registers_used(shader, float_const_count)))
        return hr;

    shader->load_local_constsF = shader->lconst_inf_or_nan;

    if (version->type != type)
    {
        WARN("Wrong shader type %s.\n", debug_shader_type(reg_maps->shader_version.type));
        return WINED3DERR_INVALIDCALL;
    }
    if (!shader->is_ffp_vs && !shader->is_ffp_ps
            && version->major > shader_max_version_from_feature_level(shader->device->cs->c.state->feature_level))
    {
        WARN("Shader version %u not supported by this device.\n", version->major);
        return WINED3DERR_INVALIDCALL;
    }
    switch (type)
    {
        case WINED3D_SHADER_TYPE_VERTEX:
            for (unsigned int i = 0; i < shader->input_signature.element_count; ++i)
            {
                const struct wined3d_shader_signature_element *input = &shader->input_signature.elements[i];

                if (!(reg_maps->input_registers & (1u << input->register_idx)) || !input->semantic_name)
                    continue;

                shader->u.vs.attributes[input->register_idx].usage =
                        shader_usage_from_semantic_name(input->semantic_name);
                shader->u.vs.attributes[input->register_idx].usage_idx = input->semantic_idx;
            }

            if (reg_maps->usesrelconstF && !list_empty(&shader->constantsF))
                shader->load_local_constsF = TRUE;

            backend_version = d3d_info->limits.vs_version;
            break;

        case WINED3D_SHADER_TYPE_HULL:
            backend_version = d3d_info->limits.hs_version;
            break;
        case WINED3D_SHADER_TYPE_DOMAIN:
            backend_version = d3d_info->limits.ds_version;
            break;
        case WINED3D_SHADER_TYPE_GEOMETRY:
            backend_version = d3d_info->limits.gs_version;
            break;
        case WINED3D_SHADER_TYPE_PIXEL:
            for (unsigned int i = 0; i < MAX_REG_INPUT; ++i)
            {
                if (shader->u.ps.input_reg_used & (1u << i))
                {
                    ++num_regs_used;
                    highest_reg_used = i;
                }
            }

            /* Don't do any register mapping magic if it is not needed,
             * or if we can't achieve anything anyway. */
            if (highest_reg_used < (d3d_info->limits.varying_count / 4)
                    || num_regs_used > (d3d_info->limits.varying_count / 4)
                    || shader->reg_maps.shader_version.major >= 4)
            {
                if (num_regs_used > (d3d_info->limits.varying_count / 4))
                {
                    /* This happens with relative addressing. The input mapper
                     * function warns about this if the higher registers are
                     * declared too, so don't write a FIXME here. */
                    WARN("More varying registers used than supported.\n");
                }

                for (unsigned int i = 0; i < MAX_REG_INPUT; ++i)
                    shader->u.ps.input_reg_map[i] = i;

                shader->u.ps.declared_in_count = highest_reg_used + 1;
            }
            else
            {
                shader->u.ps.declared_in_count = 0;
                for (unsigned int i = 0; i < MAX_REG_INPUT; ++i)
                {
                    if (shader->u.ps.input_reg_used & (1u << i))
                        shader->u.ps.input_reg_map[i] = shader->u.ps.declared_in_count++;
                    else
                        shader->u.ps.input_reg_map[i] = ~0u;
                }
            }

            backend_version = d3d_info->limits.ps_version;
            break;
        case WINED3D_SHADER_TYPE_COMPUTE:
            backend_version = d3d_info->limits.cs_version;
            break;
        default:
            FIXME("No backend version-checking for this shader type.\n");
            backend_version = 0;
    }
    if (version->major > backend_version)
    {
        WARN("Shader version %u.%u not supported by the current shader backend.\n",
                version->major, version->minor);
        return WINED3DERR_INVALIDCALL;
    }

    return WINED3D_OK;
}

ULONG CDECL wined3d_shader_incref(struct wined3d_shader *shader)
{
    unsigned int refcount = InterlockedIncrement(&shader->ref);

    TRACE("%p increasing refcount to %u.\n", shader, refcount);

    return refcount;
}

static void wined3d_shader_init_object(void *object)
{
    struct wined3d_shader *shader = object;
    struct wined3d_device *device = shader->device;

    TRACE("shader %p.\n", shader);

    list_add_head(&device->shaders, &shader->shader_list_entry);

    if (shader->is_ffp_vs)
    {
        struct wined3d_ffp_vs_settings *settings = shader->byte_code;
        struct wined3d_shader_desc desc;

        if (!ffp_hlsl_compile_vs(settings, &desc, device))
            return;
        free(settings);
        if (FAILED(shader_set_function(shader, &desc, WINED3D_SHADER_TYPE_VERTEX, NULL,
                device->adapter->d3d_info.limits.vs_uniform_count)))
        {
            shader_cleanup(shader);
            return;
        }
    }

    if (shader->is_ffp_ps)
    {
        struct ffp_frag_settings *settings = shader->byte_code;
        struct wined3d_shader_desc desc;

        if (!ffp_hlsl_compile_ps(settings, &desc))
            return;
        free(settings);
        if (FAILED(shader_set_function(shader, &desc, WINED3D_SHADER_TYPE_PIXEL, NULL,
                device->adapter->d3d_info.limits.ps_uniform_count)))
        {
            shader_cleanup(shader);
            return;
        }
    }

    device->shader_backend->shader_precompile(device->shader_priv, shader);
}

static void wined3d_shader_destroy_object(void *object)
{
    struct wined3d_shader *shader = object;

    TRACE("object %p.\n", object);

    /* WINESKIN: the command stream made the shader's tir_gs and owns it
     * (wined3d_shader_get_tir_gs()). */
    if (shader->tir_gs)
    {
        shader_cleanup(shader->tir_gs);
        free(shader->tir_gs);
    }
    shader_cleanup(object);
    free(object);
}

ULONG CDECL wined3d_shader_decref(struct wined3d_shader *shader)
{
    unsigned int refcount = InterlockedDecrement(&shader->ref);

    TRACE("%p decreasing refcount to %u.\n", shader, refcount);

    if (!refcount)
    {
        wined3d_mutex_lock();
        shader->parent_ops->wined3d_object_destroyed(shader->parent);
        if (shader->layer_gs) /* WINESKIN */
            wined3d_shader_decref(shader->layer_gs);
        wined3d_cs_destroy_object(shader->device->cs, wined3d_shader_destroy_object, shader);
        wined3d_mutex_unlock();
    }

    return refcount;
}

void * CDECL wined3d_shader_get_parent(const struct wined3d_shader *shader)
{
    TRACE("shader %p.\n", shader);

    return shader->parent;
}

HRESULT CDECL wined3d_shader_get_byte_code(const struct wined3d_shader *shader,
        void *byte_code, UINT *byte_code_size)
{
    TRACE("shader %p, byte_code %p, byte_code_size %p.\n", shader, byte_code, byte_code_size);

    if (!byte_code)
    {
        *byte_code_size = shader->byte_code_size;
        return WINED3D_OK;
    }

    if (*byte_code_size < shader->byte_code_size)
    {
        /* MSDN claims (for d3d8 at least) that if *byte_code_size is smaller
         * than the required size we should write the required size and
         * return D3DERR_MOREDATA. That's not actually true. */
        return WINED3DERR_INVALIDCALL;
    }

    memcpy(byte_code, shader->byte_code, shader->byte_code_size);

    return WINED3D_OK;
}

/* Set local constants for d3d8 shaders. */
HRESULT CDECL wined3d_shader_set_local_constants_float(struct wined3d_shader *shader,
        UINT start_idx, const float *src_data, UINT count)
{
    UINT end_idx = start_idx + count;
    UINT i;

    TRACE("shader %p, start_idx %u, src_data %p, count %u.\n", shader, start_idx, src_data, count);

    if (end_idx > shader->limits->constant_float)
    {
        WARN("end_idx %u > float constants limit %u.\n",
                end_idx, shader->limits->constant_float);
        end_idx = shader->limits->constant_float;
    }

    for (i = start_idx; i < end_idx; ++i)
    {
        struct wined3d_shader_lconst *lconst;
        float *value;

        if (!(lconst = malloc(sizeof(*lconst))))
            return E_OUTOFMEMORY;

        lconst->idx = i;
        value = (float *)lconst->value;
        memcpy(value, src_data + (i - start_idx) * 4 /* 4 components */, 4 * sizeof(float));
        list_add_head(&shader->constantsF, &lconst->entry);

        if (isinf(value[0]) || isnan(value[0]) || isinf(value[1]) || isnan(value[1])
                || isinf(value[2]) || isnan(value[2]) || isinf(value[3]) || isnan(value[3]))
        {
            shader->lconst_inf_or_nan = TRUE;
        }
    }

    return WINED3D_OK;
}

static void init_interpolation_compile_args(uint32_t *interpolation_args,
        const struct wined3d_shader *pixel_shader, const struct wined3d_d3d_info *d3d_info)
{
    if (!d3d_info->shader_output_interpolation || !pixel_shader
            || pixel_shader->reg_maps.shader_version.major < 4)
    {
        memset(interpolation_args, 0, sizeof(pixel_shader->u.ps.interpolation_mode));
        return;
    }

    memcpy(interpolation_args, pixel_shader->u.ps.interpolation_mode,
            sizeof(pixel_shader->u.ps.interpolation_mode));
}

/* WINESKIN: whether the stage before the rasterizer gives "pixel_shader" its clip-space depth, for the depth
 * its position input holds (shader_glsl_fixup_position(), glsl_shader.c). Without clip control the vertex
 * stage maps Direct3D's depth range onto OpenGL's (z * 2 - w), and a depth near 0, where reversed-Z
 * projections put far geometry, is -1 plus little: below ~3e-8 the fragment's depth is 0, and at 1e-7 it is
 * off by 40 % (~/WineskinTests/lisde-sky/fragz.c), while Direct3D gives it to float precision. Unreal's sky
 * turns the pixel's position into a view direction through its depth: with a depth of 0 the direction is
 * not a number, and whole triangles of the sky dome take the sun's colour (Life is Strange: Double
 * Exposure). The depth the pixel shader reads is then that varying, interpolated with perspective, times
 * gl_FragCoord.w (1 / w): the clip-space depth over w, as Direct3D's. Only for pixel shaders of model 4 or
 * later that read the depth of their position (wined3d_shader_reg_maps.vpos_z). The stage before declares
 * wined3d's 31 vec4 varyings (d3d_info.limits.varying_count, 124 components: OpenGL's 128 fragment input
 * components less 4), and this float, as the depth bias's vec3, fits in the 4. */
bool wined3d_shader_frag_z(const struct wined3d_shader *pixel_shader, const struct wined3d_d3d_info *d3d_info)
{
    return pixel_shader && pixel_shader->reg_maps.vpos_z && pixel_shader->reg_maps.shader_version.major >= 4
            && !d3d_info->clip_control;
}

void find_vs_compile_args(const struct wined3d_state *state, const struct wined3d_shader *shader,
        struct vs_compile_args *args, const struct wined3d_context *context)
{
    const struct wined3d_shader *geometry_shader = state->shader[WINED3D_SHADER_TYPE_GEOMETRY];
    const struct wined3d_shader *pixel_shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_shader *hull_shader = state->shader[WINED3D_SHADER_TYPE_HULL];
    const struct wined3d_d3d_info *d3d_info = context->d3d_info;
    WORD swizzle_map = context->stream_info.swizzle_map;

    if (state->extra_vs_args.pixel_fog)
    {
        if (state->extra_vs_args.ortho_fog)
        {
            /* Fog source is vertex output Z.
             *
             * However, if drawing RHW (which means we are using an HLSL
             * replacement shader, since we got here), and depth testing is
             * disabled, primitives are not supposed to be clipped by the
             * viewport. We handle this in the vertex shader by essentially
             * flushing output Z to zero.
             *
             * Fog needs to still read from the original Z, however. In this
             * case we read from oFog, which contains the original Z. */

            if (state->vertex_declaration->position_transformed)
                args->fog_src = VS_FOG_COORD;
            else
                args->fog_src = VS_FOG_Z;
        }
        else
        {
            args->fog_src = VS_FOG_W;
        }
    }
    else
    {
        args->fog_src = VS_FOG_COORD;
    }

    args->clip_enabled = !!state->extra_vs_args.clip_planes;
    args->point_size = state->primitive_type == WINED3D_PT_POINTLIST;
    args->next_shader_type = hull_shader ? WINED3D_SHADER_TYPE_HULL
            : geometry_shader ? WINED3D_SHADER_TYPE_GEOMETRY : WINED3D_SHADER_TYPE_PIXEL;
    args->frag_z = args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL /* WINESKIN */
            && wined3d_shader_frag_z(pixel_shader, d3d_info);
    if (shader->reg_maps.shader_version.major >= 4)
        args->next_shader_input_count = hull_shader ? hull_shader->limits->packed_input
                : geometry_shader ? geometry_shader->limits->packed_input
                : pixel_shader ? pixel_shader->limits->packed_input : 0;
    else
        args->next_shader_input_count = 0;
    args->swizzle_map = swizzle_map;
    args->r11g11b10_map = context->stream_info.r11g11b10_map; /* WINESKIN */
    args->nvfp_shadow_mask = 0; /* WINESKIN: see wined3d_context_gl.vs_nvfp_shadow_mask */
    args->minmax_mask = 0; /* WINESKIN: see ps_compile_args.minmax_mask */
    if (d3d_info->emulated_flatshading)
        args->flatshading = state->extra_vs_args.flat_shading;
    else
        args->flatshading = 0;

    init_interpolation_compile_args(args->interpolation_mode,
            args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL ? pixel_shader : NULL, d3d_info);
}

static BOOL match_usage(BYTE usage1, BYTE usage_idx1, BYTE usage2, BYTE usage_idx2)
{
    if (usage_idx1 != usage_idx2)
        return FALSE;
    if (usage1 == usage2)
        return TRUE;
    if (usage1 == WINED3D_DECL_USAGE_POSITION && usage2 == WINED3D_DECL_USAGE_POSITIONT)
        return TRUE;
    if (usage2 == WINED3D_DECL_USAGE_POSITION && usage1 == WINED3D_DECL_USAGE_POSITIONT)
        return TRUE;

    return FALSE;
}

bool vshader_get_input(const struct wined3d_shader *shader,
        uint8_t usage_req, uint8_t usage_idx_req, unsigned int *regnum)
{
    uint32_t map = shader->reg_maps.input_registers & 0xffff;
    unsigned int i;

    while (map)
    {
        i = wined3d_bit_scan(&map);
        if (match_usage(shader->u.vs.attributes[i].usage,
                shader->u.vs.attributes[i].usage_idx, usage_req, usage_idx_req))
        {
            *regnum = i;
            return true;
        }
    }

    return false;
}

static void shader_init(struct wined3d_shader *shader, struct wined3d_device *device,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    shader->ref = 1;
    shader->device = device;
    shader->parent = parent;
    shader->parent_ops = parent_ops;

    list_init(&shader->linked_programs);
    list_init(&shader->constantsF);
    list_init(&shader->constantsB);
    list_init(&shader->constantsI);
    shader->lconst_inf_or_nan = FALSE;
    list_init(&shader->reg_maps.indexable_temps);
    list_init(&shader->shader_list_entry);
}

static HRESULT vertex_shader_init(struct wined3d_shader *shader, struct wined3d_device *device,
        const struct wined3d_shader_desc *desc, void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    shader_init(shader, device, parent, parent_ops);

    if (FAILED(hr = shader_set_function(shader, desc,
            WINED3D_SHADER_TYPE_VERTEX, NULL, device->adapter->d3d_info.limits.vs_uniform_count)))
    {
        shader_cleanup(shader);
        return hr;
    }

    return WINED3D_OK;
}

static HRESULT geometry_shader_init(struct wined3d_shader *shader, struct wined3d_device *device,
        const struct wined3d_shader_desc *desc, const struct wined3d_stream_output_desc *so_desc,
        void *parent, const struct wined3d_parent_ops *parent_ops)
{
    HRESULT hr;

    shader_init(shader, device, parent, parent_ops);

    if (FAILED(hr = shader_set_function(shader, desc, WINED3D_SHADER_TYPE_GEOMETRY, so_desc, 0)))
        goto fail;

    return WINED3D_OK;

fail:
    shader_cleanup(shader);
    return hr;
}

void find_ds_compile_args(const struct wined3d_state *state, const struct wined3d_shader *shader,
        struct ds_compile_args *args, const struct wined3d_context *context)
{
    const struct wined3d_shader *geometry_shader = state->shader[WINED3D_SHADER_TYPE_GEOMETRY];
    const struct wined3d_shader *pixel_shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_shader *hull_shader = state->shader[WINED3D_SHADER_TYPE_HULL];

    args->tessellator_output_primitive = hull_shader->u.hs.tessellator_output_primitive;
    args->tessellator_partitioning = hull_shader->u.hs.tessellator_partitioning;

    args->output_count = geometry_shader ? geometry_shader->limits->packed_input
            : pixel_shader ? pixel_shader->limits->packed_input : shader->limits->packed_output;
    args->next_shader_type = geometry_shader ? WINED3D_SHADER_TYPE_GEOMETRY : WINED3D_SHADER_TYPE_PIXEL;
    args->frag_z = args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL /* WINESKIN */
            && wined3d_shader_frag_z(pixel_shader, context->d3d_info);

    init_interpolation_compile_args(args->interpolation_mode,
            args->next_shader_type == WINED3D_SHADER_TYPE_PIXEL ? pixel_shader : NULL, context->d3d_info);

    args->padding = 0;
    args->minmax_mask = 0; /* WINESKIN */
    args->minmax_padding = 0;
    args->nvfp_shadow_mask = 0; /* WINESKIN: see wined3d_context_gl.ds_nvfp_shadow_mask */
}

void find_gs_compile_args(const struct wined3d_state *state, const struct wined3d_shader *shader,
        struct gs_compile_args *args, const struct wined3d_context *context)
{
    const struct wined3d_shader *pixel_shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];

    args->output_count = pixel_shader ? pixel_shader->limits->packed_input : shader->limits->packed_output;

    if (!(args->primitive_type = shader->u.gs.input_type))
        args->primitive_type = state->primitive_type;

    /* WINESKIN: a geometry shader wined3d makes (wined3d_shader.layer_gs, or the pass-through shader
     * for stream output) after a domain shader takes the tessellator's primitives. */
    if (!shader->function && state->shader[WINED3D_SHADER_TYPE_HULL])
    {
        switch (state->shader[WINED3D_SHADER_TYPE_HULL]->u.hs.tessellator_output_primitive)
        {
            case WINED3D_TESSELLATOR_OUTPUT_POINT:
                args->primitive_type = WINED3D_PT_POINTLIST;
                break;
            case WINED3D_TESSELLATOR_OUTPUT_LINE:
                args->primitive_type = WINED3D_PT_LINELIST;
                break;
            default:
                args->primitive_type = WINED3D_PT_TRIANGLELIST;
                break;
        }
    }

    init_interpolation_compile_args(args->interpolation_mode, pixel_shader, context->d3d_info);
    args->layer_pass = false; /* WINESKIN: see gs_compile_args.layer_pass. */
    args->forced_samples = wined3d_state_forced_samples(state, context->d3d_info); /* WINESKIN */
    args->depth_bias = wined3d_state_depth_bias_gs(state, context->d3d_info); /* WINESKIN */
    /* WINESKIN: a stream-output shader that disables rasterization feeds no pixel shader. */
    args->frag_z = !is_rasterization_disabled(shader) && wined3d_shader_frag_z(pixel_shader, context->d3d_info);
    args->minmax_mask = 0; /* WINESKIN */
    args->nvfp_shadow_mask = 0; /* WINESKIN: see wined3d_context_gl.gs_nvfp_shadow_mask */
}

/* WINESKIN: reports, once a shader, the (resource, sampler) pairs that read another pair's texture for lack
 * of texture units. */
static void shader_report_wrong_aliases(const struct wined3d_shader *shader, unsigned int count,
        unsigned int unit_count, uint64_t wrong, const uint8_t *alias)
{
    static const struct wined3d_shader *reported[256];
    static unsigned int reported_count;
    const struct wined3d_shader_sampler_map_entry *e;
    char text[512];
    unsigned int i, len = 0;

    if (!wrong || !FIXME_ON(d3d_shader))
        return;
    for (i = 0; i < reported_count; ++i)
    {
        if (reported[i] == shader)
            return;
    }
    if (reported_count < ARRAY_SIZE(reported))
        reported[reported_count++] = shader;
    for (i = 0; i < count && len < sizeof(text) - 32; ++i)
    {
        if (!(wrong & (1ull << i)))
            continue;
        e = &shader->reg_maps.sampler_map.entries[i];
        len += snprintf(text + len, sizeof(text) - len, " t%u/s%d->t%u", e->resource_idx,
                e->sampler_idx == WINED3D_SAMPLER_DEFAULT ? -1 : (int)e->sampler_idx,
                shader->reg_maps.sampler_map.entries[alias[i]].resource_idx);
    }
    FIXME("Shader %p (%08x) samples %u (texture, sampler) pairs with %u texture units; these read another texture:%s.\n",
            shader, wined3d_shader_byte_code_hash(shader), count, unit_count, text);
}

/* WINESKIN: a (resource, sampler) pair of a pixel shader that reads one value whatever its coordinates:
 * one with a view of a single texel read as it is stored (wined3d_shader_resource_view_gl_constant()), or
 * without a view (Direct3D reads zeroes), and a sampler that neither compares nor has a border colour. */
static bool shader_sampler_entry_constant(const struct wined3d_shader *shader, const struct wined3d_state *state,
        const struct wined3d_shader_sampler_map_entry *e)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    struct wined3d_shader_resource_view *view;
    const struct wined3d_sampler *sampler;
    uint32_t value[4];

    if (reg_maps->shader_version.type != WINED3D_SHADER_TYPE_PIXEL
            || e->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
        return false;
    switch (reg_maps->resource_info[e->resource_idx].type)
    {
        case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
        case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
        case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
        case WINED3D_SHADER_RESOURCE_TEXTURE_CUBE:
            break;
        default:
            return false;
    }
    if (e->sampler_idx != WINED3D_SAMPLER_DEFAULT)
    {
        if (reg_maps->sampler_comparison_mode & (1u << e->sampler_idx))
            return false;
        if ((sampler = state->sampler[WINED3D_SHADER_TYPE_PIXEL][e->sampler_idx])
                && (sampler->desc.address_u == WINED3D_TADDRESS_BORDER
                || sampler->desc.address_v == WINED3D_TADDRESS_BORDER
                || sampler->desc.address_w == WINED3D_TADDRESS_BORDER))
            return false;
    }
    if (!(view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][e->resource_idx]))
        return true;
    return wined3d_shader_resource_view_gl_constant(view, reg_maps->resource_info[e->resource_idx].data_type, value);
}

/* WINESKIN: a shader model 4+ shader may sample more (resource, sampler)
 * pairs than a stage has texture units (16 on macOS). Pairs that are bound to
 * the same view and sampler, or that have no view, read the same thing, so
 * they can share a unit; which do depends on the state of each draw.
 *
 * For such a shader, alias[i] receives the sampler map entry that entry i
 * shares its unit with (i itself for the first of its kind), and the function
 * returns true. Entries that own a unit take the stage's units in order
 * (wined3d_sampler_alias_unit()). Entries that read one value
 * (shader_sampler_entry_constant()) take none: their alias is
 * WINED3D_SAMPLER_ALIAS_CONSTANT, and the shader reads their value from a
 * uniform. Buffer views take one unit between them where that leaves fewer
 * entries reading another's texture: their alias is
 * WINED3D_SAMPLER_ALIAS_MERGED, and the shader reads them from one buffer
 * texture after the units of the entries that own one (see
 * wined3d_shader_merged_kind()). When more than "unit_count" entries are left,
 * the last of them that have an earlier entry of their sampler type share that
 * entry's unit and read its texture. */
static unsigned int shader_get_sampler_aliases(const struct wined3d_shader *shader, const struct wined3d_state *state,
        unsigned int unit_count, uint8_t *alias, bool merge, uint64_t *wrong_mask, unsigned int *owners)
{
    enum wined3d_shader_type type = shader->reg_maps.shader_version.type;
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_sampler_map_entry *e, *o;
    const struct wined3d_shader_resource_view *view, *other;
    unsigned int count = reg_maps->sampler_map.count;
    unsigned int i, j, fallback, owner_count = 0;
    bool same_type, e_shadow, o_shadow;
    uint64_t wrong = 0;

    for (i = 0; i < count; ++i)
    {
        e = &reg_maps->sampler_map.entries[i];
        alias[i] = i;
        if (e->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
        {
            ++owner_count;
            continue;
        }
        if (merge && wined3d_shader_merged_kind(shader, state, i) != WINED3D_MERGED_NONE)
        {
            alias[i] = WINED3D_SAMPLER_ALIAS_MERGED;
            continue;
        }
        if (shader_sampler_entry_constant(shader, state, e))
        {
            alias[i] = WINED3D_SAMPLER_ALIAS_CONSTANT;
            continue;
        }
        view = state->shader_resource_view[type][e->resource_idx];
        e_shadow = e->sampler_idx != WINED3D_SAMPLER_DEFAULT
                && (reg_maps->sampler_comparison_mode & (1u << e->sampler_idx));
        fallback = ~0u;

        for (j = 0; j < i; ++j)
        {
            o = &reg_maps->sampler_map.entries[j];
            if (alias[j] != j || o->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
                continue;
            o_shadow = o->sampler_idx != WINED3D_SAMPLER_DEFAULT
                    && (reg_maps->sampler_comparison_mode & (1u << o->sampler_idx));
            same_type = reg_maps->resource_info[e->resource_idx].type == reg_maps->resource_info[o->resource_idx].type
                    && reg_maps->resource_info[e->resource_idx].data_type
                    == reg_maps->resource_info[o->resource_idx].data_type
                    && e_shadow == o_shadow;
            if (!same_type)
                continue;

            if (fallback == ~0u)
                fallback = j;

            other = state->shader_resource_view[type][o->resource_idx];
            if (!view || !other)
            {
                if (view || other)
                    continue;
                break;
            }
            if (view != other && (view->resource != other->resource || view->format != other->format
                    || memcmp(&view->desc, &other->desc, sizeof(view->desc))))
                continue;
            if (e->sampler_idx == o->sampler_idx)
                break;
            if (e->sampler_idx == WINED3D_SAMPLER_DEFAULT || o->sampler_idx == WINED3D_SAMPLER_DEFAULT)
                continue;
            if (state->sampler[type][e->sampler_idx] == state->sampler[type][o->sampler_idx])
                break;
        }

        if (j < i)
        {
            alias[i] = j;
        }
        else if (owner_count >= unit_count && fallback != ~0u)
        {
            wrong |= 1ull << i;
            alias[i] = fallback;
        }
        else
        {
            ++owner_count;
        }
    }

    /* An entry without an earlier entry of its sampler type takes a unit whatever the count. While
     * there are more owners than units, the last owner that has an earlier owner of its type gives its
     * unit up and reads that owner's texture, and so do the entries that shared its unit. */
    for (i = count; owner_count > unit_count && i-- > 1;)
    {
        e = &reg_maps->sampler_map.entries[i];
        if (alias[i] != i || e->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
            continue;
        e_shadow = e->sampler_idx != WINED3D_SAMPLER_DEFAULT
                && (reg_maps->sampler_comparison_mode & (1u << e->sampler_idx));
        for (j = 0; j < i; ++j)
        {
            o = &reg_maps->sampler_map.entries[j];
            if (alias[j] != j || o->resource_idx >= ARRAY_SIZE(reg_maps->resource_info))
                continue;
            o_shadow = o->sampler_idx != WINED3D_SAMPLER_DEFAULT
                    && (reg_maps->sampler_comparison_mode & (1u << o->sampler_idx));
            if (reg_maps->resource_info[e->resource_idx].type == reg_maps->resource_info[o->resource_idx].type
                    && reg_maps->resource_info[e->resource_idx].data_type
                    == reg_maps->resource_info[o->resource_idx].data_type
                    && e_shadow == o_shadow)
                break;
        }
        if (j == i)
            continue;
        for (fallback = i; fallback < count; ++fallback)
        {
            if (alias[fallback] == i)
            {
                alias[fallback] = j;
                wrong |= 1ull << fallback;
            }
        }
        --owner_count;
    }
    *wrong_mask = wrong;
    *owners = owner_count;
    for (i = 0; wrong; ++i)
        wrong &= wrong - 1;
    return i + (owner_count > unit_count ? owner_count - unit_count : 0);
}

/* WINESKIN: the sampler map entries of "shader" (the first 32) that the state samples with a minimum or
 * maximum filter the shader has to compute (wined3d_sampler_emulates_minmax()), as a mask: float textures
 * of one sample sampled without comparison. */
uint32_t wined3d_shader_get_minmax_mask(const struct wined3d_shader *shader, const struct wined3d_state *state)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    enum wined3d_shader_type type = reg_maps->shader_version.type;
    const struct wined3d_shader_sampler_map_entry *entry;
    const struct wined3d_shader_resource_info *info;
    const struct wined3d_sampler *sampler;
    unsigned int i, count;
    uint32_t mask = 0;

    if (reg_maps->shader_version.major < 4)
        return 0;
    count = min(reg_maps->sampler_map.count, 32);
    for (i = 0; i < count; ++i)
    {
        entry = &reg_maps->sampler_map.entries[i];
        if (entry->sampler_idx >= MAX_SAMPLER_OBJECTS || entry->resource_idx >= ARRAY_SIZE(reg_maps->resource_info)
                || !(sampler = state->sampler[type][entry->sampler_idx]) || !wined3d_sampler_emulates_minmax(sampler)
                || (reg_maps->sampler_comparison_mode & (1u << entry->sampler_idx)))
            continue;
        info = &reg_maps->resource_info[entry->resource_idx];
        if (info->data_type != WINED3D_DATA_FLOAT && info->data_type != WINED3D_DATA_UNORM
                && info->data_type != WINED3D_DATA_SNORM)
            continue;
        switch (info->type)
        {
            case WINED3D_SHADER_RESOURCE_TEXTURE_1D:
            case WINED3D_SHADER_RESOURCE_TEXTURE_1DARRAY:
            case WINED3D_SHADER_RESOURCE_TEXTURE_2D:
            case WINED3D_SHADER_RESOURCE_TEXTURE_2DARRAY:
            case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
            case WINED3D_SHADER_RESOURCE_TEXTURE_CUBE:
            case WINED3D_SHADER_RESOURCE_TEXTURE_CUBEARRAY:
                mask |= 1u << i;
                break;
            default:
                break;
        }
    }
    return mask;
}

bool wined3d_shader_get_sampler_aliases(const struct wined3d_shader *shader, const struct wined3d_state *state,
        unsigned int unit_count, uint8_t *alias)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    unsigned int count = reg_maps->sampler_map.count, wrong, merged_wrong, owners, merged_owners, i, buffers = 0;
    uint8_t merged[WINED3D_MAX_SAMPLER_ALIASES];
    uint64_t wrong_mask, merged_mask;

    if (count <= unit_count || count > WINED3D_MAX_SAMPLER_ALIASES || reg_maps->shader_version.major < 4)
        return false;

    wrong = shader_get_sampler_aliases(shader, state, unit_count, alias, false, &wrong_mask, &owners);
    if (wrong && unit_count > 1)
    {
        for (i = 0; i < count; ++i)
        {
            if (wined3d_shader_merged_kind(shader, state, i) != WINED3D_MERGED_NONE)
                ++buffers;
        }
        if (buffers > 1)
        {
            merged_wrong = shader_get_sampler_aliases(shader, state, unit_count - 1, merged, true,
                    &merged_mask, &merged_owners);
            if (merged_wrong < wrong)
            {
                memcpy(alias, merged, count);
                wrong = merged_wrong;
                wrong_mask = merged_mask;
                owners = merged_owners;
                --unit_count;
            }
        }
    }

    shader_report_wrong_aliases(shader, count, unit_count, wrong_mask, alias);
    if (owners > unit_count)
    {
        static unsigned int once;

        if (!once++)
            FIXME("Shader %p needs %u texture units for samplers of different types; the stage has %u.\n",
                    shader, owners, unit_count);
    }

    return true;
}

/* WINESKIN: how buffer view format "id" decodes from the merged buffer texture's words: a
 * wined3d_merged_kind, WINED3D_MERGED_NONE for a format it can't decode. */
static uint8_t merged_kind_from_format(enum wined3d_format_id id)
{
    switch (id)
    {
        case WINED3DFMT_R32_TYPELESS: case WINED3DFMT_R32_UINT: case WINED3DFMT_R32_SINT: case WINED3DFMT_R32_FLOAT:
            return WINED3D_MERGED_32X1;
        case WINED3DFMT_R32G32_TYPELESS: case WINED3DFMT_R32G32_UINT: case WINED3DFMT_R32G32_SINT:
        case WINED3DFMT_R32G32_FLOAT:
            return WINED3D_MERGED_32X2;
        case WINED3DFMT_R32G32B32_TYPELESS: case WINED3DFMT_R32G32B32_UINT: case WINED3DFMT_R32G32B32_SINT:
        case WINED3DFMT_R32G32B32_FLOAT:
            return WINED3D_MERGED_32X3;
        case WINED3DFMT_R32G32B32A32_TYPELESS: case WINED3DFMT_R32G32B32A32_UINT: case WINED3DFMT_R32G32B32A32_SINT:
        case WINED3DFMT_R32G32B32A32_FLOAT:
            return WINED3D_MERGED_32X4;
        case WINED3DFMT_R16_UINT: return WINED3D_MERGED_16X1 | WINED3D_MERGED_UINT;
        case WINED3DFMT_R16_SINT: return WINED3D_MERGED_16X1 | WINED3D_MERGED_SINT;
        case WINED3DFMT_R16_UNORM: return WINED3D_MERGED_16X1 | WINED3D_MERGED_UNORM;
        case WINED3DFMT_R16_SNORM: return WINED3D_MERGED_16X1 | WINED3D_MERGED_SNORM;
        case WINED3DFMT_R16_FLOAT: return WINED3D_MERGED_16X1 | WINED3D_MERGED_FLOAT;
        case WINED3DFMT_R16G16_UINT: return WINED3D_MERGED_16X2 | WINED3D_MERGED_UINT;
        case WINED3DFMT_R16G16_SINT: return WINED3D_MERGED_16X2 | WINED3D_MERGED_SINT;
        case WINED3DFMT_R16G16_UNORM: return WINED3D_MERGED_16X2 | WINED3D_MERGED_UNORM;
        case WINED3DFMT_R16G16_SNORM: return WINED3D_MERGED_16X2 | WINED3D_MERGED_SNORM;
        case WINED3DFMT_R16G16_FLOAT: return WINED3D_MERGED_16X2 | WINED3D_MERGED_FLOAT;
        case WINED3DFMT_R16G16B16A16_UINT: return WINED3D_MERGED_16X4 | WINED3D_MERGED_UINT;
        case WINED3DFMT_R16G16B16A16_SINT: return WINED3D_MERGED_16X4 | WINED3D_MERGED_SINT;
        case WINED3DFMT_R16G16B16A16_UNORM: return WINED3D_MERGED_16X4 | WINED3D_MERGED_UNORM;
        case WINED3DFMT_R16G16B16A16_SNORM: return WINED3D_MERGED_16X4 | WINED3D_MERGED_SNORM;
        case WINED3DFMT_R16G16B16A16_FLOAT: return WINED3D_MERGED_16X4 | WINED3D_MERGED_FLOAT;
        case WINED3DFMT_R8_UINT: return WINED3D_MERGED_8X1 | WINED3D_MERGED_UINT;
        case WINED3DFMT_R8_SINT: return WINED3D_MERGED_8X1 | WINED3D_MERGED_SINT;
        case WINED3DFMT_R8_UNORM: return WINED3D_MERGED_8X1 | WINED3D_MERGED_UNORM;
        case WINED3DFMT_R8_SNORM: return WINED3D_MERGED_8X1 | WINED3D_MERGED_SNORM;
        case WINED3DFMT_R8G8_UINT: return WINED3D_MERGED_8X2 | WINED3D_MERGED_UINT;
        case WINED3DFMT_R8G8_SINT: return WINED3D_MERGED_8X2 | WINED3D_MERGED_SINT;
        case WINED3DFMT_R8G8_UNORM: return WINED3D_MERGED_8X2 | WINED3D_MERGED_UNORM;
        case WINED3DFMT_R8G8_SNORM: return WINED3D_MERGED_8X2 | WINED3D_MERGED_SNORM;
        case WINED3DFMT_R8G8B8A8_UINT: return WINED3D_MERGED_8X4 | WINED3D_MERGED_UINT;
        case WINED3DFMT_R8G8B8A8_SINT: return WINED3D_MERGED_8X4 | WINED3D_MERGED_SINT;
        case WINED3DFMT_R8G8B8A8_UNORM: return WINED3D_MERGED_8X4 | WINED3D_MERGED_UNORM;
        case WINED3DFMT_R8G8B8A8_SNORM: return WINED3D_MERGED_8X4 | WINED3D_MERGED_SNORM;
        default:
            return WINED3D_MERGED_NONE;
    }
}

/* WINESKIN: whether pixel shader sampler map entry "idx" can be read from the merged buffer texture
 * (wined3d_shader_get_sampler_aliases()), and how: a buffer view the shader reads by words (raw or
 * structured) or by typed loads of a format whose elements decode from words, or no view at all
 * (every read gives zero). WINED3D_MERGED_NONE for any other entry. */
uint8_t wined3d_shader_merged_kind(const struct wined3d_shader *shader, const struct wined3d_state *state,
        unsigned int idx)
{
    const struct wined3d_shader_reg_maps *reg_maps = &shader->reg_maps;
    const struct wined3d_shader_sampler_map_entry *e = &reg_maps->sampler_map.entries[idx];
    const struct wined3d_shader_resource_info *info;
    const struct wined3d_shader_resource_view *view;

    if (e->resource_idx >= ARRAY_SIZE(reg_maps->resource_info) || e->sampler_idx != WINED3D_SAMPLER_DEFAULT)
        return WINED3D_MERGED_NONE;
    info = &reg_maps->resource_info[e->resource_idx];
    if (info->type != WINED3D_SHADER_RESOURCE_BUFFER)
        return WINED3D_MERGED_NONE;
    if (!(view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][e->resource_idx]))
        return WINED3D_MERGED_EMPTY;
    if (view->resource->type != WINED3D_RTYPE_BUFFER)
        return WINED3D_MERGED_NONE;
    if ((info->flags & WINED3D_VIEW_BUFFER_RAW) || info->stride)
        return WINED3D_MERGED_WORDS;
    return merged_kind_from_format(view->format->id);
}

/* WINESKIN: the stage's texture unit of sampler map entry "idx", which owns
 * one (alias[idx] == idx). */
unsigned int wined3d_sampler_alias_unit(const uint8_t *alias, unsigned int idx)
{
    unsigned int i, unit = 0;

    for (i = 0; i < idx; ++i)
    {
        if (alias[i] == i)
            ++unit;
    }
    return unit;
}

/* WINESKIN: whether a draw's pixel shader writes a texture through an
 * unordered access view by drawing into it: OpenGL without images has no
 * other way, and it takes a draw without render targets or depth buffer, and
 * a shader whose stores go to one view of a 2D texture
 * (wined3d_shader_reg_maps.uav_store_mode). Each store reaches the texel
 * under the pixel being shaded only. */
bool wined3d_state_uses_uav_store(const struct wined3d_state *state, const struct wined3d_d3d_info *d3d_info)
{
    const struct wined3d_shader *shader = state->shader[WINED3D_SHADER_TYPE_PIXEL];
    const struct wined3d_unordered_access_view *view;
    unsigned int i;

    if (!d3d_info->uav_store_targets || !shader || shader->reg_maps.uav_store_mode == WINED3D_UAV_STORE_NONE)
        return false;
    if (state->fb.depth_stencil)
        return false;
    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
    {
        if (state->fb.render_targets[i])
            return false;
    }
    view = state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][shader->reg_maps.uav_store_idx];
    return view && view->resource->type == WINED3D_RTYPE_TEXTURE_2D;
}

/* WINESKIN: whether a draw has alpha to coverage enabled with one sample per pixel (struct ps_compile_args'
 * coverage_test). */
bool wined3d_state_uses_coverage_test(const struct wined3d_state *state)
{
    const struct wined3d_rendertarget_view *view;

    if (!state->blend_state || !state->blend_state->desc.alpha_to_coverage)
        return false;
    if (!(view = state->fb.render_targets[0]) && !(view = state->fb.depth_stencil))
        return false;
    return wined3d_resource_get_sample_count(view->resource) <= 1;
}

/* WINESKIN: target-independent rasterization. With a forced sample count
 * above one and a render target bound, a pixel is a candidate for the pixel
 * shader when a primitive covers a sample of the count's standard pattern,
 * whatever the targets' sample counts. OpenGL 4.1 rasterizes at the
 * framebuffer's sample count, so a geometry shader grows each primitive by
 * half a pixel diagonal and passes its snapped edges, and the pixel shader
 * computes the coverage of the pattern and keeps only the covered pixels
 * (shader_glsl_generate_tir_geometry_shader(), shader_glsl_generate_tir_coverage()).
 * A draw with neither render target nor depth buffer but unordered access
 * views rasterizes at the count the same way where d3d_info allows it
 * (wined3d_d3d_info.uav_only_forced_samples): the NVIDIA fast path draws it
 * into a throwaway target. Returns the forced sample count, or 0 when
 * rasterization is OpenGL's own. */
unsigned int wined3d_state_forced_samples(const struct wined3d_state *state, const struct wined3d_d3d_info *d3d_info)
{
    const struct wined3d_rasterizer_state *r = state->rasterizer_state;
    const struct wined3d_shader *gs = state->app_geometry_shader;
    unsigned int i;

    if (!d3d_info->tir_gs || !r || r->desc.forced_sample_count <= 1)
        return 0;
    /* An application's geometry shader emits up to six vertices for each of
     * its triangles and four for each point, within OpenGL's least limits
     * (256 vertices, 1024 components); one with stream output keeps its own
     * primitives. */
    if (gs)
    {
        unsigned int vertices = gs->u.gs.vertices_out, components;

        if (!gs->function || gs->u.gs.so_desc)
            return 0;
        if (gs->u.gs.output_type == WINED3D_PT_POINTLIST)
            vertices *= 4;
        else if (gs->u.gs.output_type == WINED3D_PT_TRIANGLELIST || gs->u.gs.output_type == WINED3D_PT_TRIANGLESTRIP)
            vertices *= 6;
        components = 4 * wined3d_popcount(gs->reg_maps.output_registers) + 10;
        if (vertices > 256 || vertices * components > 1024)
            return 0;
    }
    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
    {
        if (state->fb.render_targets[i])
            return r->desc.forced_sample_count;
    }
    if (d3d_info->uav_only_forced_samples && !state->fb.depth_stencil)
    {
        for (i = 0; i < ARRAY_SIZE(state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS]); ++i)
        {
            if (state->unordered_access_view[WINED3D_PIPELINE_GRAPHICS][i])
                return r->desc.forced_sample_count;
        }
    }
    return 0;
}

/* WINESKIN: the geometry shader without a function that carries a vertex or
 * domain shader's primitives for target-independent rasterization
 * (wined3d_state_forced_samples()) and for a clamped depth bias
 * (wined3d_state_clamps_depth_bias()): its layer_gs if it has one, otherwise a
 * shader made the first time it is needed, on the command stream, from the
 * shader's own bytecode. */
struct wined3d_shader *wined3d_shader_get_tir_gs(struct wined3d_shader *shader)
{
    static const struct wined3d_stream_output_desc so_desc;
    struct wined3d_shader_desc desc;
    struct wined3d_shader *object;

    if (shader->layer_gs)
        return shader->layer_gs;
    if (shader->tir_gs || shader->reg_maps.shader_version.major < 4 || !shader->byte_code)
        return shader->tir_gs;

    if (!(object = calloc(1, sizeof(*object))))
        return NULL;
    shader_init(object, shader->device, NULL, &wined3d_null_parent_ops);
    desc.byte_code = shader->byte_code;
    desc.byte_code_size = shader->byte_code_size;
    if (FAILED(shader_set_function(object, &desc, WINED3D_SHADER_TYPE_GEOMETRY, &so_desc, 0)) || object->function)
    {
        WARN("Failed to create a geometry shader for target-independent rasterization of shader %p.\n", shader);
        shader_cleanup(object);
        free(object);
        return NULL;
    }
    object->u.gs.so_desc = NULL;
    wined3d_shader_init_object(object);

    TRACE("Created geometry shader %p for target-independent rasterization of shader %p.\n", object, shader);
    return shader->tir_gs = object;
}

/* WINESKIN: Direct3D 10 and later clamp each primitive's depth bias to the
 * rasterizer state's DepthBiasClamp; OpenGL 4.1 has no polygon offset clamp.
 * While the clamp can change the bias of a draw of triangles, a geometry
 * shader computes the bias of each triangle in window space as Direct3D does,
 * clamps it and passes it flat to the pixel shader, and the pixel shader adds
 * it to the fragment's depth; the polygon offset is off for those draws
 * (shader_glsl_generate_depth_bias_function(), depthbias() in ffp_gl.c).
 * Without a geometry shader of the application's, that geometry shader is the
 * one without a function of the last shader before it
 * (wined3d_shader_get_tir_gs()); an application's geometry shader that emits
 * triangles, without stream output, emits each of them as a triangle of its
 * own, within OpenGL's least limits (256 vertices, 1024 components), and one
 * beyond them keeps the polygon offset, unclamped. The clamp can change the
 * bias when it has the sign of the depth bias or of the slope-scaled depth
 * bias; otherwise the polygon offset, which computes the same bias, applies
 * it. Lines and points have no depth bias in Direct3D, and the polygon offset
 * leaves them as they are. A pixel shader that the NVIDIA fast path
 * translates applies the bias in its translation (shader_glsl_nvfp_translate()).
 * A draw without a depth buffer keeps the polygon offset: no depth it writes
 * is kept, and the bias reaches only the pixel shader's position input. An
 * application's geometry shader with unordered access views keeps it too: the
 * fast path's translation of such a shader emits its primitives as they are. */
bool wined3d_state_clamps_depth_bias(const struct wined3d_state *state, const struct wined3d_d3d_info *d3d_info)
{
    const struct wined3d_shader *hs = state->shader[WINED3D_SHADER_TYPE_HULL], *gs = state->app_geometry_shader;
    const struct wined3d_rasterizer_state *r = state->rasterizer_state;
    unsigned int vertices, components;

    if (!d3d_info->depth_bias_gs || !r || (d3d_info->wined3d_creation_flags & WINED3D_LEGACY_DEPTH_BIAS))
        return false;
    if (r->desc.depth_bias_clamp > 0.0f)
    {
        if (!(r->desc.depth_bias > 0.0f) && !(r->desc.scale_bias > 0.0f))
            return false;
    }
    else if (r->desc.depth_bias_clamp < 0.0f)
    {
        if (!(r->desc.depth_bias < 0.0f) && !(r->desc.scale_bias < 0.0f))
            return false;
    }
    else
    {
        return false;
    }
    if (!state->fb.depth_stencil)
        return false;

    if (gs)
    {
        if (!gs->function || gs->u.gs.so_desc || gs->reg_maps.uav_mask
                || (gs->u.gs.output_type != WINED3D_PT_TRIANGLESTRIP
                && gs->u.gs.output_type != WINED3D_PT_TRIANGLELIST))
            return false;
        vertices = gs->u.gs.vertices_out * 3;
        components = 4 * wined3d_popcount(gs->reg_maps.output_registers) + 10;
        return vertices <= 256 && vertices * components <= 1024;
    }
    if (hs)
        return hs->u.hs.tessellator_output_primitive == WINED3D_TESSELLATOR_OUTPUT_TRIANGLE_CW
                || hs->u.hs.tessellator_output_primitive == WINED3D_TESSELLATOR_OUTPUT_TRIANGLE_CCW;
    switch (state->primitive_type)
    {
        case WINED3D_PT_POINTLIST:
        case WINED3D_PT_LINELIST:
        case WINED3D_PT_LINESTRIP:
        case WINED3D_PT_LINELIST_ADJ:
        case WINED3D_PT_LINESTRIP_ADJ:
            return false;
        default:
            return true;
    }
}

/* WINESKIN: whether the draw's geometry shader clamps the depth bias
 * (wined3d_state_clamps_depth_bias()): the application's, or the one without
 * a function that the command stream binds without it. */
bool wined3d_state_depth_bias_gs(const struct wined3d_state *state, const struct wined3d_d3d_info *d3d_info)
{
    const struct wined3d_shader *gs = state->shader[WINED3D_SHADER_TYPE_GEOMETRY];

    return gs && !gs->u.gs.so_desc && (gs->function || !state->app_geometry_shader)
            && wined3d_state_clamps_depth_bias(state, d3d_info);
}

/* WINESKIN: whether a pixel shader has an unsigned integer output for render target "idx". */
static bool wined3d_shader_writes_uint_target(const struct wined3d_shader *shader, unsigned int idx)
{
    const struct wined3d_shader_signature *signature = &shader->output_signature;
    unsigned int i;

    for (i = 0; i < signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &signature->elements[i];

        if (e->register_idx != ~0u && e->semantic_idx == idx && e->component_type == WINED3D_TYPE_UINT)
            return true;
    }
    return false;
}

void find_ps_compile_args(const struct wined3d_state *state, const struct wined3d_shader *shader,
        BOOL position_transformed, struct ps_compile_args *args, const struct wined3d_context *context)
{
    const struct wined3d_d3d_info *d3d_info = context->d3d_info;
    struct wined3d_shader_resource_view *view;
    struct wined3d_texture *texture;
    unsigned int i;

    memset(args, 0, sizeof(*args)); /* FIXME: Make sure all bits are set. */
    if (!d3d_info->srgb_write_control && needs_srgb_write(d3d_info, state, &state->fb))
    {
        static unsigned int warned = 0;

        args->srgb_correction = 1;
        if (state->blend_state && state->blend_state->desc.rt[0].enable && !warned++)
            WARN("Blending into a sRGB render target with no GL_ARB_framebuffer_sRGB "
                    "support, expect rendering artifacts.\n");
    }

    if (shader->reg_maps.shader_version.major == 1
            && shader->reg_maps.shader_version.minor <= 3)
    {
        for (i = 0; i < shader->limits->sampler; ++i)
        {
            if (state->extra_ps_args.texture_transform_flags[i] & WINED3D_TTFF_PROJECTED)
                args->projected |= (1u << i);
        }
    }
    if (shader->reg_maps.shader_version.major == 1
            && shader->reg_maps.shader_version.minor <= 4)
    {
        for (i = 0; i < shader->limits->sampler; ++i)
        {
            enum wined3d_shader_tex_types type = WINED3D_SHADER_TEX_2D;

            if (!shader->reg_maps.resource_info[i].type)
                continue;

            /* Treat unbound textures as 2D. The dummy texture will provide
             * the proper sample value. The tex_types bitmap defaults to
             * 2D because of the memset. */
            if (!(view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][i]))
                continue;
            texture = texture_from_resource(view->resource);

            switch (texture->resource.type)
            {
                case WINED3D_RTYPE_NONE:
                case WINED3D_RTYPE_BUFFER:
                case WINED3D_RTYPE_TEXTURE_1D:
                    assert(0);

                case WINED3D_RTYPE_TEXTURE_2D:
                    if (texture->resource.usage & WINED3DUSAGE_LEGACY_CUBEMAP)
                        type = WINED3D_SHADER_TEX_CUBE;
                    break;

                case WINED3D_RTYPE_TEXTURE_3D:
                    type = WINED3D_SHADER_TEX_3D;
                    break;
            }

            args->tex_types |= (type << (i * WINED3D_PSARGS_TEXTYPE_SHIFT));
        }
    }
    else if (shader->reg_maps.shader_version.major <= 3)
    {
        for (i = 0; i < shader->limits->sampler; ++i)
        {
            enum wined3d_shader_resource_type resource_type;
            enum wined3d_shader_tex_types tex_type;

            if (!(resource_type = shader->reg_maps.resource_info[i].type))
                continue;

            switch (resource_type)
            {
                case WINED3D_SHADER_RESOURCE_TEXTURE_3D:
                    tex_type = WINED3D_SHADER_TEX_3D;
                    break;
                case WINED3D_SHADER_RESOURCE_TEXTURE_CUBE:
                    tex_type = WINED3D_SHADER_TEX_CUBE;
                    break;
                default:
                    tex_type = WINED3D_SHADER_TEX_2D;
                    break;
            }

            if ((view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][i]))
            {
                texture = texture_from_resource(view->resource);
                /* Star Wars: The Old Republic uses mismatched samplers for rendering water. */
                if (texture->resource.type == WINED3D_RTYPE_TEXTURE_2D
                        && resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_3D
                        && !(texture->resource.usage & WINED3DUSAGE_LEGACY_CUBEMAP))
                    tex_type = WINED3D_SHADER_TEX_2D;
                else if (texture->resource.type == WINED3D_RTYPE_TEXTURE_3D
                        && resource_type == WINED3D_SHADER_RESOURCE_TEXTURE_2D)
                    tex_type = WINED3D_SHADER_TEX_3D;
            }
            args->tex_types |= tex_type << i * WINED3D_PSARGS_TEXTYPE_SHIFT;
        }
    }

    if (shader->reg_maps.shader_version.major >= 4)
    {
        /* In SM4+ we use dcl_sampler in order to determine if we should use shadow sampler. */
        args->shadow = 0;
        for (i = 0 ; i < WINED3D_MAX_FRAGMENT_SAMPLERS; ++i)
            args->color_fixup[i] = COLOR_FIXUP_IDENTITY;
    }
    else
    {
        for (i = 0; i < WINED3D_MAX_FRAGMENT_SAMPLERS; ++i)
        {
            if (!shader->reg_maps.resource_info[i].type)
                continue;

            if (!(view = state->shader_resource_view[WINED3D_SHADER_TYPE_PIXEL][i]))
            {
                args->color_fixup[i] = COLOR_FIXUP_IDENTITY;
                continue;
            }
            texture = texture_from_resource(view->resource);

            if (can_use_texture_swizzle(d3d_info, texture->resource.format))
                args->color_fixup[i] = COLOR_FIXUP_IDENTITY;
            else
                args->color_fixup[i] = texture->resource.format->color_fixup;

            if (texture->resource.format_attrs & WINED3D_FORMAT_ATTR_SHADOW)
                args->shadow |= 1u << i;
        }
    }

    if (shader->reg_maps.shader_version.major >= 3)
    {
        if (position_transformed)
            args->vp_mode = WINED3D_VP_MODE_NONE;
        else if (use_vs(state))
            args->vp_mode = WINED3D_VP_MODE_SHADER;
        else
            args->vp_mode = WINED3D_VP_MODE_FF;
        args->fog = WINED3D_FFP_PS_FOG_OFF;
    }
    else
    {
        args->vp_mode = WINED3D_VP_MODE_SHADER;
        if (state->extra_ps_args.fog_enable)
        {
            switch (state->extra_ps_args.fog_mode)
            {
                case WINED3D_FOG_NONE:
                case WINED3D_FOG_LINEAR: args->fog = WINED3D_FFP_PS_FOG_LINEAR; break;
                case WINED3D_FOG_EXP:    args->fog = WINED3D_FFP_PS_FOG_EXP;    break;
                case WINED3D_FOG_EXP2:   args->fog = WINED3D_FFP_PS_FOG_EXP2;   break;
            }
        }
        else
        {
            args->fog = WINED3D_FFP_PS_FOG_OFF;
        }
    }

    if (!d3d_info->full_ffp_varyings)
    {
        const struct wined3d_shader *vs = state->shader[WINED3D_SHADER_TYPE_VERTEX];

        args->texcoords_initialized = 0;
        for (i = 0; i < WINED3D_MAX_FFP_TEXTURES; ++i)
        {
            if (vs)
            {
                if (state->shader[WINED3D_SHADER_TYPE_VERTEX]->reg_maps.output_registers & (1u << i))
                    args->texcoords_initialized |= 1u << i;
            }
            else
            {
                const struct wined3d_stream_info *si = &context->stream_info;
                unsigned int coord_idx = state->extra_ps_args.texcoord_index[i];

                if (((state->extra_ps_args.texcoord_index[i] >> WINED3D_FFP_TCI_SHIFT) & WINED3D_FFP_TCI_MASK)
                        || (coord_idx < WINED3D_MAX_FFP_TEXTURES && (si->use_map & (1u << (WINED3D_FFP_TEXCOORD0 + coord_idx)))))
                    args->texcoords_initialized |= 1u << i;
            }
        }
    }
    else
    {
        args->texcoords_initialized = wined3d_mask_from_size(WINED3D_MAX_FFP_TEXTURES);
    }

    args->pointsprite = state->extra_ps_args.point_sprite
            && state->primitive_type == WINED3D_PT_POINTLIST;

    if (d3d_info->ffp_alpha_test)
        args->alpha_test_func = WINED3D_CMP_ALWAYS - 1;
    else
        args->alpha_test_func = state->extra_ps_args.alpha_func - 1;

    if (d3d_info->emulated_flatshading)
        args->flatshading = state->extra_ps_args.flat_shading;

    for (i = 0; i < ARRAY_SIZE(state->fb.render_targets); ++i)
    {
        struct wined3d_rendertarget_view *rtv = state->fb.render_targets[i];
        if (rtv && rtv->format->id == WINED3DFMT_A8_UNORM && !is_identity_fixup(rtv->format->color_fixup))
            args->rt_alpha_swizzle |= 1u << i;
        /* WINESKIN: see wined3d_rendertarget_view.uint_unorm */
        if (rtv && rtv->uint_unorm && shader && wined3d_shader_writes_uint_target(shader, i))
            args->rt_uint_unorm |= rtv->uint_unorm << (i * 2);
    }

    args->dual_source_blend = state->blend_state && state->blend_state->dual_source;

    args->coverage_test = wined3d_state_uses_coverage_test(state); /* WINESKIN */
    args->uav_store = wined3d_state_uses_uav_store(state, d3d_info); /* WINESKIN */
    args->forced_samples = wined3d_log2i(wined3d_state_forced_samples(state, d3d_info) | 1); /* WINESKIN */
    args->forced_sample_one = state->rasterizer_state /* WINESKIN */
            && state->rasterizer_state->desc.forced_sample_count == 1;
    args->primitive_id = shader->reg_maps.primitive_id_input && (!state->shader[WINED3D_SHADER_TYPE_GEOMETRY]
            || !state->shader[WINED3D_SHADER_TYPE_GEOMETRY]->function); /* WINESKIN */
    /* WINESKIN: a depth the shader writes replaces the biased one. */
    args->depth_bias = !shader->u.ps.depth_output && wined3d_state_depth_bias_gs(state, d3d_info);
}

static HRESULT pixel_shader_init(struct wined3d_shader *shader, struct wined3d_device *device,
        const struct wined3d_shader_desc *desc, void *parent, const struct wined3d_parent_ops *parent_ops)
{
    const struct wined3d_d3d_info *d3d_info = &device->adapter->d3d_info;
    HRESULT hr;

    shader_init(shader, device, parent, parent_ops);

    if (FAILED(hr = shader_set_function(shader, desc,
            WINED3D_SHADER_TYPE_PIXEL, NULL, d3d_info->limits.ps_uniform_count)))
    {
        shader_cleanup(shader);
        return hr;
    }

    return WINED3D_OK;
}

enum wined3d_shader_resource_type pixelshader_get_resource_type(const struct wined3d_shader_reg_maps *reg_maps,
        unsigned int resource_idx, DWORD tex_types)
{
    static enum wined3d_shader_resource_type shader_resource_type_from_shader_tex_types[] =
    {
        WINED3D_SHADER_RESOURCE_TEXTURE_2D,     /* WINED3D_SHADER_TEX_2D     */
        WINED3D_SHADER_RESOURCE_TEXTURE_3D,     /* WINED3D_SHADER_TEX_3D     */
        WINED3D_SHADER_RESOURCE_TEXTURE_CUBE,   /* WINED3D_SHADER_TEX_CUBE   */
    };

    unsigned int idx;

    if (reg_maps->shader_version.major > 3)
        return reg_maps->resource_info[resource_idx].type;

    if (!reg_maps->resource_info[resource_idx].type)
        return 0;

    idx = (tex_types >> resource_idx * WINED3D_PSARGS_TEXTYPE_SHIFT) & WINED3D_PSARGS_TEXTYPE_MASK;
    assert(idx < ARRAY_SIZE(shader_resource_type_from_shader_tex_types));
    return shader_resource_type_from_shader_tex_types[idx];
}

HRESULT CDECL wined3d_shader_create_cs(struct wined3d_device *device, const struct wined3d_shader_desc *desc,
        void *parent, const struct wined3d_parent_ops *parent_ops, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;
    HRESULT hr;

    TRACE("device %p, desc %p, parent %p, parent_ops %p, shader %p.\n",
            device, desc, parent, parent_ops, shader);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    shader_init(object, device, parent, parent_ops);

    if (FAILED(hr = shader_set_function(object, desc, WINED3D_SHADER_TYPE_COMPUTE, NULL, 0)))
    {
        shader_cleanup(object);
        free(object);
        return hr;
    }

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created compute shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

/* WINESKIN: see wined3d_shader.layer_gs. The stream output description
 * only makes shader_set_function() take the shader's output signature for a
 * geometry shader without a function; the layer_gs has no stream output. */
static void wined3d_shader_create_layer_gs(struct wined3d_shader *shader, const struct wined3d_shader_desc *desc)
{
    static const struct wined3d_stream_output_desc so_desc;
    const struct wined3d_shader_signature *signature = &shader->output_signature;
    struct wined3d_device *device = shader->device;
    struct wined3d_shader *object;
    unsigned int i;

    if ((!device->adapter->d3d_info.layer_gs && !device->adapter->d3d_info.cull_gs)
            || shader->reg_maps.shader_version.major < 4)
        return;

    for (i = 0; i < signature->element_count; ++i)
    {
        const struct wined3d_shader_signature_element *e = &signature->elements[i];

        if (!e->stream_idx && device->adapter->d3d_info.layer_gs
                && (e->sysval_semantic == WINED3D_SV_RENDER_TARGET_ARRAY_INDEX
                || e->sysval_semantic == WINED3D_SV_VIEWPORT_ARRAY_INDEX))
            break;
        /* WINESKIN: and for cull distances, see d3d_info.cull_gs. */
        if (!e->stream_idx && device->adapter->d3d_info.cull_gs && e->sysval_semantic == WINED3D_SV_CULL_DISTANCE)
            break;
    }
    if (i == signature->element_count)
        return;

    if (!(object = calloc(1, sizeof(*object))))
        return;

    shader_init(object, device, NULL, &wined3d_null_parent_ops);
    if (FAILED(shader_set_function(object, desc, WINED3D_SHADER_TYPE_GEOMETRY, &so_desc, 0)) || object->function)
    {
        WARN("Failed to create a geometry shader for the layer of shader %p.\n", shader);
        shader_cleanup(object);
        free(object);
        return;
    }
    object->u.gs.so_desc = NULL;

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created geometry shader %p for the layer of shader %p.\n", object, shader);
    shader->layer_gs = object;
}

HRESULT CDECL wined3d_shader_create_ds(struct wined3d_device *device, const struct wined3d_shader_desc *desc,
        void *parent, const struct wined3d_parent_ops *parent_ops, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;
    HRESULT hr;

    TRACE("device %p, desc %p, parent %p, parent_ops %p, shader %p.\n",
            device, desc, parent, parent_ops, shader);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    shader_init(object, device, parent, parent_ops);

    if (FAILED(hr = shader_set_function(object, desc, WINED3D_SHADER_TYPE_DOMAIN, NULL, 0)))
    {
        shader_cleanup(object);
        free(object);
        return hr;
    }

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);
    wined3d_shader_create_layer_gs(object, desc); /* WINESKIN */

    TRACE("Created domain shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

HRESULT CDECL wined3d_shader_create_gs(struct wined3d_device *device, const struct wined3d_shader_desc *desc,
        const struct wined3d_stream_output_desc *so_desc, void *parent,
        const struct wined3d_parent_ops *parent_ops, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;
    HRESULT hr;

    TRACE("device %p, desc %p, so_desc %p, parent %p, parent_ops %p, shader %p.\n",
            device, desc, so_desc, parent, parent_ops, shader);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = geometry_shader_init(object, device, desc, so_desc, parent, parent_ops)))
    {
        WARN("Failed to initialize geometry shader, hr %#lx.\n", hr);
        free(object);
        return hr;
    }

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created geometry shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

HRESULT CDECL wined3d_shader_create_hs(struct wined3d_device *device, const struct wined3d_shader_desc *desc,
        void *parent, const struct wined3d_parent_ops *parent_ops, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;
    HRESULT hr;

    TRACE("device %p, desc %p, parent %p, parent_ops %p, shader %p.\n",
            device, desc, parent, parent_ops, shader);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    shader_init(object, device, parent, parent_ops);

    if (FAILED(hr = shader_set_function(object, desc, WINED3D_SHADER_TYPE_HULL, NULL, 0)))
    {
        shader_cleanup(object);
        free(object);
        return hr;
    }

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created hull shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

HRESULT CDECL wined3d_shader_create_ps(struct wined3d_device *device, const struct wined3d_shader_desc *desc,
        void *parent, const struct wined3d_parent_ops *parent_ops, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;
    HRESULT hr;

    TRACE("device %p, desc %p, parent %p, parent_ops %p, shader %p.\n",
            device, desc, parent, parent_ops, shader);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = pixel_shader_init(object, device, desc, parent, parent_ops)))
    {
        WARN("Failed to initialize pixel shader, hr %#lx.\n", hr);
        free(object);
        return hr;
    }

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created pixel shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

HRESULT CDECL wined3d_shader_create_vs(struct wined3d_device *device, const struct wined3d_shader_desc *desc,
        void *parent, const struct wined3d_parent_ops *parent_ops, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;
    HRESULT hr;

    TRACE("device %p, desc %p, parent %p, parent_ops %p, shader %p.\n",
            device, desc, parent, parent_ops, shader);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = vertex_shader_init(object, device, desc, parent, parent_ops)))
    {
        WARN("Failed to initialize vertex shader, hr %#lx.\n", hr);
        free(object);
        return hr;
    }

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);
    wined3d_shader_create_layer_gs(object, desc); /* WINESKIN */

    TRACE("Created vertex shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

HRESULT wined3d_shader_create_ffp_vs(struct wined3d_device *device,
        const struct wined3d_ffp_vs_settings *settings, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    shader_init(object, device, NULL, &wined3d_null_parent_ops);
    object->is_ffp_vs = true;
    if (!(object->byte_code = malloc(sizeof(*settings))))
    {
        free(object);
        return E_OUTOFMEMORY;
    }
    memcpy(object->byte_code, settings, sizeof(*settings));

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created FFP vertex shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}

HRESULT wined3d_shader_create_ffp_ps(struct wined3d_device *device,
        const struct ffp_frag_settings *settings, struct wined3d_shader **shader)
{
    struct wined3d_shader *object;

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    shader_init(object, device, NULL, &wined3d_null_parent_ops);
    object->is_ffp_ps = true;
    if (!(object->byte_code = malloc(sizeof(*settings))))
    {
        free(object);
        return E_OUTOFMEMORY;
    }
    memcpy(object->byte_code, settings, sizeof(*settings));

    wined3d_cs_init_object(device->cs, wined3d_shader_init_object, object);

    TRACE("Created FFP pixel shader %p.\n", object);
    *shader = object;

    return WINED3D_OK;
}
